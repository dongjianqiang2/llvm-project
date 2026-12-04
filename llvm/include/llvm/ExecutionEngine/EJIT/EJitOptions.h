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
  /// Keep dimension arguments live; specialize only authorized load results.
  bool preserveDimensions = false;
  bool enableVersionHashes = false;
#if defined(EJIT_SRE_PGO_BRANCH_AUDIT) && defined(EJIT_DIAG_ENABLE)
  /// Build-option-gated runtime sampling. This reuses the temporary
  /// instrumented tier but does not require profile-guided optimization.
  bool enableProfileAudit = true;
#else
  bool enableProfileAudit = false;
#endif
};

/// The worker compiles for every attached peer. Preserve the original digest
/// for ordinary mode; diagnostic collection does not affect compatibility.
inline uint64_t sharedCompilePolicyFingerprint(uint64_t Functions,
                                               uint64_t Lifecycles,
                                               const Config &Cfg) {
  const uint64_t Legacy = Functions * 0x9e3779b97f4a7c15ULL ^ Lifecycles;
  constexpr uint64_t PreservedTag = 0x505245535F44494DULL; // "PRES_DIM"
  return Cfg.preserveDimensions ? Legacy ^ PreservedTag : Legacy;
}

} // namespace ejit
} // namespace llvm

#endif
