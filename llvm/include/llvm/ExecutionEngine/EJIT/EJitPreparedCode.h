//===-- EJitPreparedCode.h - Final IR identity and owner-side emission
//------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_EXECUTIONENGINE_EJIT_EJITPREPAREDCODE_H
#define LLVM_EXECUTIONENGINE_EJIT_EJITPREPAREDCODE_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ExecutionEngine/EJIT/EJitProfileMerge.h"
#include "llvm/ExecutionEngine/EJIT/EJitFrozenValues.h"
#include "llvm/ExecutionEngine/Orc/ThreadSafeModule.h"
#include "llvm/Support/Error.h"
#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace llvm {
class Module;
namespace orc {
class LLJIT;
}
namespace ejit {
struct EJitCompileRequest;
struct EJitSharedTaskPoolState;
struct SpecializationContext;

/// All effective bindings, including backend-synthesized libcalls. The caller
/// must resolve these before preparing IR; this path has no process fallback.
struct EJitCodeBinding {
  std::string name;
  uint64_t address = 0;
  bool callable = false;
  bool operator==(const EJitCodeBinding &Other) const;
};

struct EJitPipelineStats {
  uint64_t candidate = 0;
  uint64_t final = 0;
  uint64_t ordinary = 0;
  uint64_t independentPrepared = 0;
};

/// Stable fingerprint of the exact resolved binding set. The result is
/// independent of registration order and excludes symbols that the module did
/// not actually reference. It is used as an identity scope component only;
/// the full binding list remains in the exact identity comparison.
uint64_t EJitBindingGeneration(ArrayRef<EJitCodeBinding> Bindings);

/// Logical cell/TRP values and lifecycle versions deliberately do not belong
/// here. Policy must describe the final target/ABI/pipeline settings; source
/// is the digest of the original bitcode, not just its filename.
struct EJitCodeIdentityScope {
  std::array<uint8_t, 32> source{};
  std::string entry;
  std::string compilerPolicy;
  uint64_t bindingGeneration = 0;
  bool operator==(const EJitCodeIdentityScope &Other) const;
};

/// A read-only explanation of the first exact-identity difference. This is
/// computed from identities already retained by the candidate directory or
/// emitter; it never changes their equality or sharing decisions.
struct EJitIdentityDiagnostic {
  EJitFrozenComparison frozen;
  enum class Kind : uint8_t {
    Equal,
    SourceMismatch,
    EntryMismatch,
    PolicyMismatch,
    BindingNameMismatch,
    BindingAddressMismatch,
    BindingCallableMismatch,
    BindingCountMismatch,
    BindingGenerationMismatch,
    SchemaNameMismatch,
    SchemaFuncHashMismatch,
    SchemaNameHashMismatch,
    SchemaCounterCountMismatch,
    SchemaIcSiteCountMismatch,
    SchemaMemSiteCountMismatch,
    SchemaScalarSiteCountMismatch,
    SchemaCountMismatch,
    PrefixIRMismatch,
    IRMismatch,
  };

  static constexpr uint32_t MaxExcerptBytes = 512;
  static constexpr uint32_t MaxValueBytes = 128;

  Kind kind = Kind::Equal;
  std::string field;
  std::string lhsValue;
  std::string rhsValue;
  bool valuesTruncated = false;
  uint64_t firstDiffOffset = 0;
  uint64_t firstDiffLine = 0;
  std::string lhsExcerpt;
  std::string rhsExcerpt;
  bool excerptsTruncated = false;

  StringRef reasonToken() const;
};

/// Explanations are opt-in. Excerpts are centered around the first IR
/// difference and clamped to MaxExcerptBytes for each side.
struct EJitIdentityDiagnosticOptions {
  bool explain = false;
  uint32_t excerptBytes = 0;
};

struct EJitCandidateLimits {
  uint32_t maxGroups = 4096;
  uint64_t maxIdentityBytes = 24 * 1024 * 1024;
  uint64_t maxModuleBytes = 1024 * 1024;
};
struct EJitCandidateResult {
  uint64_t groupId = 0;
  bool existing = false;
  uint64_t relatedGroupId = 0;
  std::optional<EJitIdentityDiagnostic> diagnostic;
};

class EJitCandidateDirectory {
public:
  using BucketHash = uint64_t (*)(ArrayRef<uint8_t>);
  explicit EJitCandidateDirectory(EJitCandidateLimits Limits = {},
                                  BucketHash Hash = nullptr);
  ~EJitCandidateDirectory();
  Expected<EJitCandidateResult> classify(const Module &CommonPrefix,
                                         EJitCodeIdentityScope Scope,
                                         ArrayRef<EJitCodeBinding> Bindings,
                                         ArrayRef<PgoFunctionSchema> Schema,
                                         EJitIdentityDiagnosticOptions Diag = {});
  uint32_t groupCount() const;
  uint64_t identityBytes() const;

private:
  friend class EJitCandidateCapture;
  Expected<EJitCandidateResult>
  classifyCanonical(std::string CanonicalIR, EJitCodeIdentityScope Scope,
                    ArrayRef<EJitCodeBinding> Bindings,
                    ArrayRef<PgoFunctionSchema> Schema,
                    EJitIdentityDiagnosticOptions Diag = {},
                    const EJitFrozenSnapshot *Frozen = nullptr);
  struct Impl;
  std::unique_ptr<Impl> P;
};

class EJitCandidateCapture {
public:
  EJitCandidateCapture(EJitCandidateDirectory &Directory,
                       EJitCodeIdentityScope Scope,
                       ArrayRef<EJitCodeBinding> Bindings,
                       EJitIdentityDiagnosticOptions Diag = {});
  ~EJitCandidateCapture();
  /// Serialize the real optimized prefix before any PGO instrumentation.
  void capturePrefix(const Module &CommonPrefix);
  /// Add schema extracted from this same module after IR instrumentation.
  void complete(ArrayRef<PgoFunctionSchema> Schema);
  bool prefixCaptured() const { return PrefixCaptured; }
  bool completed() const { return Completed; }
  EJitFrozenSnapshot frozen;
  Expected<EJitCandidateResult> takeResult();

private:
  EJitCandidateDirectory &Directory;
  EJitCodeIdentityScope Scope;
  std::vector<EJitCodeBinding> Bindings;
  EJitIdentityDiagnosticOptions Diag;
  std::string CanonicalIR;
  std::optional<EJitCandidateResult> Result;
  Error Failure = Error::success();
  bool PrefixCaptured = false;
  bool Completed = false;
};

struct EJitPreparedCodeLimits {
  uint64_t maxModuleBytes = 1024 * 1024;
  uint64_t maxDefinedDataBytes = 1024 * 1024;
  // Input bound for ONE identity, not a cumulative directory budget.
  uint64_t maxIdentityBytes = 48 * 1024 * 1024;
  uint32_t maxCodeObjects = 4096;
  uint32_t maxIRNodes = 262144;
};

/// Before optimization, convert one exactly registered data definition to an
/// external declaration. True means converted; retain the binding for
/// resolution and identity. False means absent, already declared (resolve
/// normally), or an unqualified local (do not bind). Invalid registrations,
/// including callable bindings, fail without changing IR.
Expected<bool> EJitExternalizeBoundData(Module &M, const EJitCodeBinding &B);

/// Full comparison material, never a proof based on digest alone. Kept
/// separate so an audit can use the same exact comparator without emitting.
class EJitFinalCodeIdentity {
public:
  ArrayRef<uint8_t> digest() const { return digest_; }
  StringRef canonicalIR() const { return ir_; }
  uint64_t storageBytes() const;
  bool equals(const EJitFinalCodeIdentity &Other) const;

private:
  friend class EJitPreparedCode;
  friend class EJitPreparedCodeEmitter;
  EJitCodeIdentityScope scope_;
  std::vector<EJitCodeBinding> bindings_;
  std::string ir_;
  std::array<uint8_t, 32> digest_{};
};

/// Owns a final, already-optimized module. Only its comparison clone is
/// normalized. No mutable module accessor: emission must see precisely the IR
/// whose identity was checked. Creation rejects independent mutable/private
/// address-observable state rather than silently merging it.
/// Errors distinguish operation_not_supported (independent code required),
/// no_buffer_space (stop new work, do not evade budgets by compiling
/// separately) and invalid_argument (bad input/binding). All remain cold-path
/// failures.
class EJitPreparedCode {
public:
  static Expected<std::unique_ptr<EJitPreparedCode>>
  create(orc::ThreadSafeModule FinalModule, EJitCodeIdentityScope Scope,
         ArrayRef<EJitCodeBinding> Bindings,
         const EJitPreparedCodeLimits &Limits = {},
         orc::ThreadSafeModule *IndependentModule = nullptr);
  const EJitFinalCodeIdentity &identity() const { return identity_; }

private:
  friend class EJitPreparedCodeEmitter;
  explicit EJitPreparedCode(orc::ThreadSafeModule M) : module_(std::move(M)) {}
  orc::ThreadSafeModule module_;
  EJitFinalCodeIdentity identity_;
};

/// Owner-only backend boundary. Logical admission, PGO, publication and
/// wrapper filling remain the responsibility of the driver and shared pool.
///
/// LLJIT must outlive this object and all users of its code. Successful
/// physical JITDylibs remain owned by LLJIT until shutdown, never by a logical
/// cache key. Calls are serialized by the compile owner. No lock/refcount on
/// execution.
class EJitPreparedCodeEmitter {
public:
  struct LinkedCode {
    uint64_t codeId = 0;
    void *fn = nullptr;
    bool reused = false;
  };
  struct Stats {
    uint64_t codeObjects = 0; // lifetime: LLJIT retains the physical code
    uint64_t reused = 0;
    uint64_t identityBytes = 0; // live comparison material only
    uint64_t failed = 0;
    uint64_t capacityRejected = 0;
  };

  /// Bucket hash is injectable for collision tests only; exact identity is
  /// always compared. OwnerEpoch must be nonzero and unique within this LLJIT.
  using BucketHash = uint64_t (*)(ArrayRef<uint8_t>);
  EJitPreparedCodeEmitter(orc::LLJIT &J, uint64_t OwnerEpoch,
                          EJitPreparedCodeLimits Limits = {},
                          BucketHash Hash = nullptr);
  ~EJitPreparedCodeEmitter();

  /// Optimize before calling prepare, then link here exactly once. This uses
  /// IRCompileLayer directly, not IRTransformLayer: no post-identity IR passes.
  /// The pointer is LINKED, not a publication/execute-permission certificate.
  /// On SRE it may still be RW/NX. The existing codeReady/flush/range and peer
  /// preparation path must succeed before any logical cache/icache publication.
  Expected<LinkedCode> link(std::unique_ptr<EJitPreparedCode> Prepared,
                            const SpecializationContext *HashCtx = nullptr,
                            const EJitCompileRequest *Window = nullptr);
  /// Owner only. Direct group hits bypass link() and must attach their
  /// own window too. Unscoped links remain comparable until shutdown.
  Error retainWindow(uint64_t CodeId, const EJitCompileRequest &Window);
  /// Forget only comparison material, never published code or sample state.
  void retireStaleWindows(const EJitSharedTaskPoolState &State);
  bool hasLinkedIdentity(uint64_t CodeId) const;
#ifdef EJIT_SRE_TASKPOOL_TESTING
  void failNextWindowAllocationForTest() { FailNextWindowAllocation = true; }
#endif
  /// Owner-only diagnostic after a settled reuse decision. No object is
  /// emitted.
  void recordVersionReuse(EJitPreparedCode &Prepared,
                          const SpecializationContext &Ctx, uint64_t CodeId,
                          void *Fn);
  Stats stats() const;

  /// Exact full-identity compare of the object already stored under \p CodeId
  /// against \p Other: scope, effective bindings, canonical IR and digest, the
  /// same comparator link() uses - never a digest-only proof. Sharing decisions
  /// for a representative group use this instead of trusting a hash. Returns
  /// false for an unknown codeId. Audit query only: emits nothing, claims
  /// nothing and consumes no budget.
  bool linkedIdentityEquals(uint64_t CodeId,
                            const EJitFinalCodeIdentity &Other) const;

  /// On-demand explanation for a final exact-identity comparison. Unknown
  /// CodeIds return std::nullopt. The query retains no comparison material.
  std::optional<EJitIdentityDiagnostic>
  explainLinkedIdentity(uint64_t CodeId, const EJitFinalCodeIdentity &Other,
                        uint32_t ExcerptBytes = 0) const;

private:
  bool FailNextWindowAllocation = false;
  struct Impl;
  std::unique_ptr<Impl> P;
};

} // namespace ejit
} // namespace llvm

#endif
