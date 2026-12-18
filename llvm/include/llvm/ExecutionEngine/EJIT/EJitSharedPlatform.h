//===-- EJitSharedPlatform.h - Cross-core shared taskpool platform seam ---===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
//  Platform seam for the cross-core shared taskpool.
//
//  Two host-overridable / platform-injected primitives live here so the rest of
//  the shared taskpool never names a platform symbol directly:
//
//   * EJIT_SHARED_SECTION: the section attribute that places the single shared
//     state blob into inter-core shared memory. The build overrides it via
//     -D'EJIT_SHARED_SECTION=__attribute__((section(".xxxxx")))'. The default
//     is empty so host / unit-test builds use ordinary static storage (a single
//     process already shares one address space, which is exactly what the
//     deterministic multi-core simulation needs).
//
//   * EJitCoreId::current(): the identity of the core running the call. Real
//     cross-core builds (EJIT_SRE_SHARED_TASKPOOL_PLATFORM) bind it to a
//     declared-only platform symbol with NO weak fallback, so a missing
//     platform implementation is a link error rather than a silently-wrong
//     constant. Host builds use a per-thread settable value so a single test
//     process can simulate many cores deterministically, without any real
//     thread.
//
//  This header pulls in no STL and no <atomic>; it is safe in freestanding
//  builds.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_EXECUTIONENGINE_EJIT_EJITSHAREDPLATFORM_H
#define LLVM_EXECUTIONENGINE_EJIT_EJITSHAREDPLATFORM_H

#include <cstdint>

//===----------------------------------------------------------------------===//
// Shared-section placement attribute (overridable by the build).
//===----------------------------------------------------------------------===//
#ifndef EJIT_SHARED_SECTION
#define EJIT_SHARED_SECTION
#endif

namespace llvm {
namespace ejit {

//===----------------------------------------------------------------------===//
// Shared-state ABI identity. Stored as separate fixed-width scalar fields and
// always compared by value (never byte-parsed), so the same definition is valid
// on little- and big-endian targets.
//===----------------------------------------------------------------------===//

/// Magic word stamped into the shared state header. Distinct, non-symmetric
/// value so a partially-zeroed or foreign blob is rejected.
constexpr uint32_t kEJitSharedAbiMagic = 0x456A5370u; // "EjSp"

/// Shared ABI. Bump on a layout or protocol change; peers must match the
/// owner's ABI, generation and registration fingerprint before resolving an
/// entry.
///
/// Published code and counters use separate page ranges. On a fixed RX
/// pool, each core prepares executable pages and makes only the counter
/// pages writable. NO_RECLAIM readers validate publication with publishSeq;
/// an inline-cache drain invalidates fills that raced it. PGO control and
/// admission are shared even when a particular build doesn't enable PGO.
///
/// Dump payloads stay on the worker; only capture metadata is shared. The
/// v18 queue borrows bound-pointer descriptors, never pointee bytes or
/// ownership. Each queued request and published slot carries its exact
/// attempt token; the shared blob keeps bounded live and completed attempts.
/// Tier-1 dispatch counts and quota closure are tied to each published attempt.
/// Peer commands use incarnation-bound mailbox leases. v26 combines this
/// protocol with the consolidated spec5 pool layout. v27 tags the exact
/// published Tier-1 attempt that needs a representative dispatch reply.
/// v28 routes cold peer admission through the worker queue without a reply.
/// v29 also routes representative sampling progress and Tier-2 claims to the
/// worker, using the published slot's exact quota instead of per-call replies.
/// v30 expands live request storage and adds pressure diagnostics. All cores
/// must agree on both this ABI and the configured request-attempt capacity.
/// v31 retains deferred sampling admissions and indexes live requests by
/// function for exact-identity coalescing without a global hot-miss scan.
/// v32 remembers exact candidate-budget rejections without retaining a borrow.
/// v33 shares the T1 sampling interval and per-publish sampling phase.
constexpr uint32_t kEJitSharedAbiVersion = 33u;

/// Sentinel "no core" id. Out of any plausible core-id range.
constexpr uint32_t kEJitInvalidCoreId = 0xFFFFFFFFu;

//===----------------------------------------------------------------------===//
// EJitCoreId: injectable current-core identity.
//===----------------------------------------------------------------------===//
class EJitCoreId {
public:
  /// Identity of the core executing this call.
  static uint32_t current();

#ifdef EJIT_SRE_SHARED_TASKPOOL_PLATFORM
  // Private BSS at the same VA on each core. This is a placement hint only:
  // sharing or aliasing the word cannot grant exclusive counter access.
  static inline uint32_t profileCore = 0;
#endif

#ifndef EJIT_SRE_SHARED_TASKPOOL_PLATFORM
  /// Host/unit-test only: set the simulated current-core id for the calling
  /// thread. Lets one process deterministically model many cores with no real
  /// thread. Unavailable in a real platform build (which uses the declared-only
  /// platform symbol).
  static void setCurrentForTest(uint32_t coreId);

  /// Host/unit-test only: restore the default simulated core id (0).
  static void resetForTest();
#endif
};

} // namespace ejit
} // namespace llvm

#endif // LLVM_EXECUTIONENGINE_EJIT_EJITSHAREDPLATFORM_H
