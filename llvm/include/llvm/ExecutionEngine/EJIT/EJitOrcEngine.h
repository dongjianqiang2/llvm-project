//===-- EJitOrcEngine.h - OrcJIT Engine Wrapper ---------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_EXECUTIONENGINE_EJIT_EJITORCENGINE_H
#define LLVM_EXECUTIONENGINE_EJIT_EJITORCENGINE_H

#include "llvm/ADT/StringRef.h"
#include "llvm/ExecutionEngine/EJIT/EJitBoundPtr.h"
#include "llvm/ExecutionEngine/EJIT/EJitOptions.h"
#include "llvm/ExecutionEngine/EJIT/EJitProfileMerge.h"
#include "llvm/ExecutionEngine/EJIT/EJitPreparedCode.h"
#ifdef EJIT_SRE_PGO_BRANCH_AUDIT
#include "llvm/ExecutionEngine/EJIT/EJitBranchProfile.h"
#endif
#include "llvm/ExecutionEngine/Orc/LLJIT.h"
#include "llvm/Support/Error.h"
#include <memory>
#include <string>
#include <vector>

#ifdef EJIT_SRE_CODE_POOL
#include "llvm/ExecutionEngine/EJIT/EJitCodePool.h"
#endif

namespace llvm {
class Module;

namespace ejit {
class EJitCandidateCapture;

#ifdef EJIT_SRE_CODE_POOL
struct EJitTieredCodePoolStats {
  EJitCodePoolManager::Stats total;
  EJitCodePoolManager::Stats near;
  EJitCodePoolManager::Stats far;
};
#endif

class PeriodArrayRegistry;
class EJitRuntimeState;
struct EJitSharedTaskPoolState;
struct EJitAsanCapture;
struct EJitVpFunctionInfo; // defined in EJitOptimizer.h (value-profile capture)
enum class CompileTier : uint8_t;

namespace detail {
/// Validate before changing target metadata. Only the SRE AArch64 BE GNU/ELF
/// producer to bare-metal ELF transition is allowed beyond exact matches.
Error normalizeJitModuleTarget(Module &M, const Triple &Target,
                               const DataLayout &Layout);
#ifdef EJIT_DUMP_SUPPORT
/// Render one function definition without the rest of its specialization
/// module. Exposed for focused dump-path testing; callers should use the
/// ejit_dump_* APIs.
bool renderDumpFunctionIR(const Module &M, StringRef fnName, std::string &out);
void renderDumpModuleIR(const Module &M, std::string &out);
/// Return whether a filtered dump should capture this compilation tier.
/// Instrumented Tier-1 is temporary and must never replace a final dump.
bool shouldCaptureDump(CompileTier tier, StringRef filter, StringRef fnName);
#endif
} // namespace detail

/// Set a function-name filter for JIT IR+ASM diagnostic capture. When non-
/// empty, the engine captures (saves in memory) the post-optimization IR and
/// emitted assembly for both the matching entry function and its complete
/// specialization module, the next time it is compiled. "*" matches every
/// specialization. With staged PGO, temporary Instrumented code is skipped and
/// the final Tier-2 code is captured. Empty/null disables further capture
/// (already-captured entries are retained). Use printDumped() for the entry-only
/// view and printDumpedModule() for the complete module.
void setDumpFuncFilter(const std::string &name);

enum class DumpFormat : uint32_t { IR = 1, Assembly = 2, Both = 3 };
/// Select capture work as well as stored text. IR-only skips diagnostic ASM
/// codegen; ASM-only skips IR text rendering. Does not affect file dumps.
void setDumpFuncFilter(const std::string &name, DumpFormat format);

/// Bind the optional shared taskpool dump state. In a shared-taskpool build
/// this lets any core set the dump filter and discover which worker core owns
/// the latest capture. Full IR/ASM payloads remain in the worker-local dump
/// store. Passing nullptr disables shared filter and ownership metadata.
void setDumpSharedState(EJitSharedTaskPoolState *state);

/// Print the saved IR+ASM for \p name (or all saved entries when \p name is
/// null/empty) through EJIT_DIAG, one line per IR/ASM line. Names with no
/// saved capture are reported as missing. Paired with setDumpFuncFilter():
/// capture at compile time, print selectively later.
/// Returns true when a local payload was printed or matching remote-owner
/// metadata was found.
bool printDumped(const char *name);
/// Select already-saved text without regenerating either representation.
bool printDumped(const char *name, DumpFormat format);

/// Print the complete specialization module captured for \p name (or every
/// saved module when \p name is null/empty). Payloads are worker-local; unlike
/// printDumped(), this function does not consult cross-core metadata.
bool printDumpedModule(const char *name);

/// Compile tier for online PGO (EJIT_ONLINE_PGO.md §3). Baseline is the
/// existing no-PGO pipeline; the other two are opt-in via Config::enablePgo.
enum class CompileTier : uint8_t {
  Baseline = 0,     ///< No PGO: specialize + opt pipeline (current behavior).
  Instrumented = 1, ///< Tier-1: specialize + PGOInstrumentationGen + Lowering.
  PGOUse = 2, ///< Tier-2: specialize + PGOInstrumentationUse(profile) + opts.
};

struct EJitFoldSnapshot;
struct PgoCounterLayout;
struct SpecializationContext {
  /// Override the init-selected optimizer for an explicitly traditional entry.
  bool traditionalVersion = false;
  std::string fnName;
  uint64_t cacheKey = 0;
  std::string diagnosticSource;
  uint32_t diagnosticGeneration = 0;
  SmallVector<uint32_t, 4> diagnosticVersions;
  mutable std::shared_ptr<EJitFoldSnapshot> foldSnapshot;
  mutable uint64_t diagnosticSnapshotEpoch = 0;
#ifdef EJIT_ASAN
  EJitAsanCapture *asanCapture = nullptr;
  /// The ASAN-mode flag (set from config_.enableAsan / ejit_init_asan).
  /// Compiles insert the entry stub for the capture's bound records AND
  /// stay annotation-blind: period_const and bound-pointee folds are
  /// suppressed so the version computes from real loads and annotation
  /// errors cannot corrupt business results (dimension substitution is
  /// not annotation-driven and still folds).
  bool asanMode = false;
#endif
  struct DimInfo {
    std::string periodName;
    uint8_t cellIdx;
  };
  SmallVector<DimInfo, 4> dimensions;
  /// Borrowed bound-pointer views. This vector is used only during the
  /// compile callback and never owns or frees the pointed-to objects.
  SmallVector<EJitBoundPointerView, kEJitMaxBoundPointers> boundPointers;
  OptimizationLevel optLevel = OptimizationLevel::L2;
  /// PGO tier (Baseline when PGO is disabled or for the first compile).
  CompileTier tier = CompileTier::Baseline;
  /// Sampling identity is distinct from request-attempt and cache identities.
  /// It is zero for Baseline and legacy callers that have not joined a group.
  uint64_t samplingSessionId = 0;
  /// Optional owner-only capture at the real pre-instrumentation prefix.
  EJitCandidateCapture *candidateCapture = nullptr;
  /// Only the real Tier-1 driver consumes the additional counter slices.
  PgoCounterLayout *counterLayout = nullptr;
  /// Frozen representative profile retained through the whole Tier-2 transform.
  /// profileData/scalarValueSites below are compatibility views copied from it.
  EJitFrozenProfileBundle profileBundle;
  bool valueProfileSnapshotComplete = false;
  /// Tier-2 indexed profile buffer (synthesized from Tier-1 counters by
  /// EJitProfileMerge before loadBitcode). Empty for Baseline/Instrumented.
  /// Owned by the context; lives through the JIT transform that consumes it.
  std::string profileData;
  /// Scalar/loop-bound specialization side table (EJIT_VALUE_PROFILE.md §7):
  /// filled by the Tier-2 merge with the top-1 dominant value per qualifying
  /// site (min samples + confidence thresholds applied by the driver). Empty
  /// for Baseline/Instrumented and when value profiling is not built.
  std::vector<PgoScalarSite> scalarValueSites;
#ifdef EJIT_SRE_PGO_BRANCH_AUDIT
  /// Runtime hit snapshot from the temporary Instrumented tier. Populated by
  /// the compile driver before the final compile starts.
  std::vector<EJitPeriodConstLoadSite> periodConstLoadSites;
  /// Platform timestamp distance from Tier-1 counter capture to the Tier-2
  /// snapshot. SRE uses cycle counter ticks; hosts use steady-clock ns.
  uint64_t periodConstSampleCycles = 0;
  /// True when profile data is collected for diagnostics only. The optimizer
  /// restores weights for reporting but must publish ordinary Baseline code.
  bool profileAuditOnly = false;
#endif
};

/// Wraps an LLJIT instance with EmbeddedJIT-specific configuration:
/// custom memory manager and IR transform layer for the JIT pipeline.
class EJitOrcEngine {
public:
  EJitOrcEngine();
  ~EJitOrcEngine();

  /// Create a configured engine. Thread-safe to call once.
  static Expected<std::unique_ptr<EJitOrcEngine>>
  Create(const Config &config, PeriodArrayRegistry &periodReg,
         EJitRuntimeState &runtimeState);

  /// Load a bitcode module into a per-specialization JITDylib identified
  /// by cacheKey. Each specialization gets its own JITDylib so symbols
  /// from the same TU bitcode can be defined multiple times without conflict.
  Error loadBitcodeModule(StringRef bitcodeData, uint64_t cacheKey,
                          const std::string &origFnName);

  /// Emit an already optimized, non-shareable Tier-2 module in an isolated
  /// specialization JITDylib. Does not run the optimizer again.
  Error loadOptimizedModule(orc::ThreadSafeModule Module, uint64_t cacheKey,
                            const std::string &origFnName);

  /// Look up a compiled function symbol in the specialization JITDylib
  /// identified by cacheKey.
  Expected<void *> lookup(uint64_t cacheKey, const std::string &name);

  Expected<EJitCandidateResult> classifyCandidate(
      StringRef Bitcode, SpecializationContext Ctx,
      EJitCandidateDirectory &Directory, const EJitCodeIdentityScope &Scope);
  /// Owner-side final-code preparation for representative sharing. Runs the
  /// REAL specialization pipeline (the same EJitOptimizer::runPipeline the ORC
  /// transform layer runs, with the engine's active context) on this request's
  /// bitcode and returns the final module plus its effective bindings as an
  /// EJitPreparedCode, WITHOUT linking anything. The caller compares the
  /// returned identity with the generation's physical object and only then
  /// emits or reuses. Returns an error (never a partial object) when the module
  /// cannot be shared or a referenced external symbol has no effective binding.
  /// On a sharing-eligibility rejection, IndependentModule receives the final
  /// IR for loadOptimizedModule; invalid modules and budget failures do not.
  Expected<std::unique_ptr<EJitPreparedCode>>
  prepareFinalCode(StringRef bitcodeData, uint64_t cacheKey,
                   const std::string &origFnName,
                   const EJitCodeIdentityScope &Scope,
                   orc::ThreadSafeModule *IndependentModule = nullptr);

  using PipelineStats = EJitPipelineStats;
  PipelineStats pipelineStats() const;

  /// The owner-side prepared-code emitter of this engine, created on first use
  /// and owned by the engine (so it is destroyed before the LLJIT it links
  /// into). Null while no LLJIT exists. The representative's own Tier-2 and
  /// every validated member go through this ONE emitter, so the reported
  /// physical-object count is the real one and never a per-call replica.
  EJitPreparedCodeEmitter *preparedEmitter();
  /// Read-only emitter statistics (real physical objects / reuses / bytes).
  EJitPreparedCodeEmitter::Stats preparedEmitterStats() const;

  /// Set the active specialization context (used during compilation).
  void setActiveContext(const SpecializationContext *ctx);
  const SpecializationContext *getActiveContext() const;

  /// PGO: PGOFuncNames captured by the last Tier-1 compile (the suffix of each
  /// __profc_<name> that captureCounterGlobals forced external). The compile
  /// driver looks up __profc_/__profd_ by these names after a Tier-1 compile to
  /// capture counter addresses for Tier-2 profile synthesis (§5.2).
  ArrayRef<std::string> getLastCounterNames() const;

  /// Value profile: function table captured by the last Tier-1 compile (see
  /// EJitOptimizer::getLastVpFunctions). Empty unless the Tier-1 compile ran
  /// with EJIT_SRE_PGO_VALUE_PROFILE.
  ArrayRef<EJitVpFunctionInfo> getLastVpFunctions() const;

#if defined(EJIT_SRE_PGO_BRANCH_AUDIT) && defined(EJIT_DIAG_ENABLE)
  ArrayRef<EJitPeriodConstLoadSite> getLastPeriodConstLoadSites() const;
#endif

  /// Print completed per-entry period_const benefit samples, sorted by average
  /// runtime-active sites per specialization.
  bool printPeriodConstRanking() const;

  /// Register a user-defined external symbol (function or global) that the
  /// JIT can resolve when compiling bitcode modules. Required for bare-metal
  /// environments where dynamic symbol lookup is unavailable.
  void addUserSymbol(const std::string &name, void *addr);

#ifdef EJIT_SRE_CODE_POOL
  /// Snapshot of the SRE code-pool statistics (pool / sealed counts, used /
  /// wasted bytes, enable_ex invocations) for diagnostics and tests. Returns a
  /// zeroed snapshot if no pool is active. Available only with
  /// EJIT_SRE_CODE_POOL.

  /// Snapshot aggregate and placement-specific statistics. Tier-1 uses the
  /// far dynamic pool; final Baseline/Tier-2 code uses the near fixed pool.
  EJitTieredCodePoolStats getTieredCodePoolStats() const;

  /// Resolve a compiled function pointer to its real, finalized executable
  /// range + owning code pool (for cross-core 4K execute-permission
  /// preparation). Returns false if \p FnPtr is not pool-backed code with a
  /// recorded finalized range. Available only with EJIT_SRE_CODE_POOL.
  bool findCodeRange(const void *FnPtr, EJitCompiledCodeInfo &Out) const;
  bool isCodeReady(const void *FnPtr) const;
  Error flushPendingCode();
#endif

private:
  Error loadNormalizedModule(orc::ThreadSafeModule Module, uint64_t cacheKey,
                             const std::string &origFnName, bool Optimized);
  struct Impl;
  std::unique_ptr<Impl> P;
};

} // namespace ejit
} // namespace llvm

#endif
