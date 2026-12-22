//===-- EJitOptions.h - EmbeddedJIT Configuration -------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_EXECUTIONENGINE_EJIT_EJITOPTIONS_H
#define LLVM_EXECUTIONENGINE_EJIT_EJITOPTIONS_H

#include <cstddef>
#include <cstdint>
#include <string>

namespace llvm {
namespace ejit {

/// Off  — no JIT compilation; the wrapper falls through to AOT on every call.
/// Async — enqueue to a background worker; the first call falls through to
///         AOT and subsequent calls hit the cache.
enum class CompileMode { Off = 0, Async = 2 };
enum class OptimizationLevel { L1 = 1, L2 = 2, L3 = 3 };

struct Config {
  CompileMode compileMode = CompileMode::Async;
  OptimizationLevel optLevel = OptimizationLevel::L2;
  /// If true, skip the constructor-based registration path and use the
  /// static registry table (__ejit_registry_*[]).  For bare-metal where
  /// global constructors are unavailable, or for testing.
  bool forceStaticRegistry = false;
  /// If non-empty, dump JIT-optimized LLVM IR (.ll) to this directory.
  /// One file per specialization, named <funcName>_<cacheKey>.ll.
  std::string dumpJITDir;
  /// Online PGO opt-in (EJIT_ONLINE_PGO.md). Off => the JIT pipeline is
  /// unchanged (Baseline only, no instrumentation, no Tier-2). On => Tier-1
  /// instrumentation + lazy Tier-2 PGOUse recompile. The footprint cost
  /// (~640 KB stripped runtime, P0-1) is incurred whenever the PGO component
  /// libs are linked, regardless of this flag; this flag only gates behavior.
  bool enablePgo = false;
  /// Representative-PGO group sharing (V1, default OFF). When on, the compile
  /// driver groups the cells of one candidate identity, elects ONE legal
  /// representative per group generation, keeps non-representatives on their
  /// AOT fallback until the group's immutable profile bundle is published, and
  /// lets a member reuse the group's physical Tier-2 only after the emitter's
  /// exact final-identity compare. Requires enablePgo (Async + normal online
  /// PGO). Profile audit diagnostics may remain enabled alongside PGO; with
  /// PGO off, the opt-in is rejected before any group/queue side effect.
  bool enableRepresentativeSharing = false;
  /// No-progress bound in ejit_taskpool_trace_now units (host nanoseconds,
  /// SRE cycle counter ticks). Deployments must configure their clock scale.
  uint64_t representativeIdleTimeoutTicks = 5000000000ULL;
  /// Number of new sampling rounds allowed after timeout of the first round.
  uint32_t representativeMaxReelections = 2;
  /// Failed member final transforms may retry this many times after the first.
  uint32_t representativeMaxFinalRetries = 2;
  /// Keep dimension arguments live; specialize only authorized load results.
  bool preserveDimensions = false;
  bool enableVersionHashes = false;
#if defined(EJIT_SRE_PGO_BRANCH_AUDIT) && defined(EJIT_DIAG_ENABLE)
  /// Build-option-gated runtime sampling. This reuses the temporary
  /// instrumented tier but does not require profile-guided optimization.
  /// With enablePgo, diagnostics accompany normal PGOUse, not audit-only mode.
  bool enableProfileAudit = true;
#else
  bool enableProfileAudit = false;
#endif
  /// EJIT-DSAN use gate (EJIT_DSAN_CHECK.md). The build knob compiles the
  /// feature in; ejit_init_dsan() turns it on for the boot — the worker
  /// probe, the full-scope drift scan, and the entry stubs together. Plain
  /// ejit_init() leaves it compiled-in but inert, and the mode claims
  /// priority over online-PGO/audit stages (no tier versions compile). A
  /// build without the feature never sets it (ejit_init_dsan returns
  /// EJIT_ERR_DISABLED). The mode is read at compile time only; emitted
  /// stubs stay for the boot.
  bool enableDsan = false;
};

/// The worker compiles for every attached peer. Distinguish baseline,
/// audit-only and online PGO; worker-local hash capture is not a policy.
inline uint64_t sharedCompilePolicyFingerprint(uint64_t Functions,
                                               uint64_t Lifecycles,
                                               const Config &Cfg) {
  const uint64_t Legacy = Functions * 0x9e3779b97f4a7c15ULL ^ Lifecycles;
  constexpr uint64_t PreservedTag = 0x505245535F44494DULL; // "PRES_DIM"
  const auto Preserved =
      Cfg.preserveDimensions || Cfg.enableRepresentativeSharing;
  constexpr uint64_t OnlinePgoTag = 0x50474F5F4F4E4C4EULL;
  constexpr uint64_t AuditOnlyTag = 0x50474F5F41554454ULL;
  const uint64_t Profile = Cfg.enablePgo ? OnlinePgoTag
                                         : (Cfg.enableProfileAudit ? AuditOnlyTag : 0);
  constexpr uint64_t DsanTag = 0x4453414E5F44454DULL; // "DSAN_DEM"
  return Legacy ^ Profile ^ (Preserved ? PreservedTag : 0) ^
         (Cfg.enableRepresentativeSharing ? 0x5245505F53484152ULL : 0) ^
         (Cfg.enableDsan ? DsanTag : 0);
}

} // namespace ejit
} // namespace llvm

#endif
