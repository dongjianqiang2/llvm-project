//===-- EJitSharedTaskPool.cpp - Cross-core shared single-worker facade ---===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
//  Implements owner election and the producer/consumer paths over the POD
//  EJitSharedTaskPoolState. Uses ONLY EJitAtomic (acquire/release) — no
//  std::thread / std::mutex / std::condition_variable, no STL containers in the
//  shared data path. The result cache is a fixed-capacity POD table.
//
//===----------------------------------------------------------------------===//

#include "llvm/ExecutionEngine/EJIT/EJitSharedTaskPool.h"
#include "EJitCodePoolCounters.h"
#include "llvm/ADT/SmallVector.h"
#ifdef EJIT_SRE_PGO_VALUE_PROFILE
#include "llvm/ExecutionEngine/EJIT/EJitVpCollector.h"
#endif
#include "llvm/ExecutionEngine/EJIT/EJitDiag.h"
#include "llvm/ExecutionEngine/EJIT/EJitModuleLoader.h"
#include "llvm/ExecutionEngine/EJIT/EJitSharedPlatform.h"
#include "llvm/ExecutionEngine/EJIT/EJitStats.h"
#include "llvm/Support/Compiler.h"
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>

// Compile-time guard: if EJIT_ICACHE_FUNC_SLOTS ever falls below
// EJIT_SRE_TASKPOOL_MAX_FUNC_INDEX (defined in EJitSharedTaskPoolState.h,
// included above; kEJitMaxFuncIndex mirrors it), funcIndex >=
// EJIT_ICACHE_FUNC_SLOTS silently drops icacheFill and the inline cache misses
// for those functions. Caught at LLVMEJIT compile time in every build (debug
// AND release - static_assert is a C++11 compile-time check, not a runtime
// macro). Compare the two macros directly so this TU keeps its intentionally
// light include set (the unit test target compiles it with LLVMSupport only).
static_assert(
    EJIT_ICACHE_FUNC_SLOTS >= EJIT_SRE_TASKPOOL_MAX_FUNC_INDEX,
    "EJIT_ICACHE_FUNC_SLOTS must be >= EJIT_SRE_TASKPOOL_MAX_FUNC_INDEX; "
    "otherwise icacheFill silently drops high-funcIndex entries.");

// icacheLinearize indexes with shifts (idx = idx * D + instanceId), so D must
// be a power of 2 — a non-pow2 D would corrupt the row-major stride silently.
static_assert((EJIT_ICACHE_DIM_SIZE & (EJIT_ICACHE_DIM_SIZE - 1)) == 0,
              "EJIT_ICACHE_DIM_SIZE must be a power of 2 "
              "(the icache hit path uses shift-based indexing).");

// The AOT wrapper emits [D]^numDims slot arrays up to EJIT_ICACHE_MAX_DIMS;
// the shared cache identity stores dims up to kEJitSharedMaxDims. A drift
// between the two would let the AOT emit 5+ dim wrappers whose identity the
// runtime truncates — silently serving the wrong specialization.
static_assert(EJIT_ICACHE_MAX_DIMS == llvm::ejit::kEJitSharedMaxDims,
              "EJIT_ICACHE_MAX_DIMS (AOT wrapper dim cap) must equal "
              "kEJitSharedMaxDims (shared cache identity cap).");

using namespace llvm;
using namespace llvm::ejit;

#ifndef EJIT_SRE_TASKPOOL_WORKER_THROTTLE_MULT
#define EJIT_SRE_TASKPOOL_WORKER_THROTTLE_MULT 1u
#endif

#ifndef EJIT_SRE_TASKPOOL_WORKER_THROTTLE_DELAY_TICKS
#define EJIT_SRE_TASKPOOL_WORKER_THROTTLE_DELAY_TICKS 100u
#endif

namespace {

// Compiler reordering barrier used as a portable idle relax (no platform
// symbol, no arch-specific instruction in this layer).
inline void cpuRelax() { __asm__ __volatile__("" ::: "memory"); }

void requestAttemptLock(EJitSharedTaskPoolState *State) {
  uint32_t Expected = 0;
  while (!State->attemptLock.compareExchange(Expected, 1)) {
    Expected = 0;
    cpuRelax();
  }
}

void requestAttemptUnlock(EJitSharedTaskPoolState *State) {
  State->attemptLock.storeRelease(0);
}

// Publication state never carries borrowed pointers. The opt-in logical
// attempt record retains its own descriptor copy until the last compiler read
// is acknowledged; the publish request itself is safe to keep or retry.
EJitCompileRequest requestForPublication(const EJitCompileRequest &Req) {
  EJitCompileRequest Published = Req;
  Published.boundCount = 0;
  for (EJitBoundPtrDescriptor &Bound : Published.boundPointers)
    Bound = {};
  return Published;
}

// Fixed worker core (build policy, spec §11.4): CMake
// EJIT_SRE_SHARED_TASKPOOL_WORKER_CORE pins the single shared worker to ONE
// designated core. When set, ONLY that core may win the owner election - it
// alone runs the Uninitialized->Initializing CAS, builds the engine, and
// creates the worker task (SRE tasks run on the core that creates them).
// Every other core, on observing Uninitialized, does NOT attempt the CAS; it
// waits for the designated core with the same bounded yield protocol as the
// Initializing case, then attaches as a peer. kEJitInvalidCoreId means "no
// fixed core": the open election, byte-for-byte unchanged.
#ifdef EJIT_SRE_SHARED_TASKPOOL_WORKER_CORE
static_assert(EJIT_SRE_SHARED_TASKPOOL_WORKER_CORE != kEJitInvalidCoreId,
              "the fixed worker core id collides with the kEJitInvalidCoreId "
              "sentinel (CMake rejects this; this catches a raw -D compile)");
constexpr uint32_t kEJitFixedWorkerCore = EJIT_SRE_SHARED_TASKPOOL_WORKER_CORE;
#else
constexpr uint32_t kEJitFixedWorkerCore = kEJitInvalidCoreId;
#endif

//===----------------------------------------------------------------------===//
// Reader/writer locking directly on the shared bucket fields.
//
// EJIT_SRE_TASKPOOL_NO_RECLAIM changes the READER discipline to a load-only
// seqlock (no per-hit RMW on the shared readers line). This is memory-safe ONLY
// because in that build a published fnPtr is never physically freed (the code
// pool never reclaims; the taskpool releaser is never installed), so a hit that
// hands back a pointer without a read token can never dangle. The writer still
// takes writeFlag for writer/writer exclusion and additionally bumps a
// monotonic per-bucket publishSeq (odd while writing, even when done) that the
// reader uses to detect and discard a read that raced a publish. The default
// (token) build is unchanged: publishSeq is never touched.
//
// The observed-dispatch admission commit does NOT take this writer lock (ABI
// v22): it uses the separate leaf observationLock below, which the load-only
// reader never reads, so granting a dispatch cannot invalidate a concurrent
// lookup. writeFlag/publishSeq remain reserved for real publishes/cancels.
//===----------------------------------------------------------------------===//
bool bucketTryRead(EJitSharedCacheBucket &b) {
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
  // Load-only: never touch the shared readers line. The seqlock validity check
  // (bucketSeqBegin/bucketSeqStable) provides consistency; here we only refuse
  // to start reading while a writer is mid-publish.
  return b.writeFlag.loadAcquire() == 0;
#else
  if (b.writeFlag.loadAcquire() != 0)
    return false;
  b.readers.fetchAdd(1);
  if (b.writeFlag.loadAcquire() != 0) {
    b.readers.fetchSub(1);
    return false;
  }
  return true;
#endif
}
void bucketReadRelease(EJitSharedCacheBucket &b) {
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
  (void)b; // no token was taken.
#else
  b.readers.fetchSub(1);
#endif
}
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
// Seqlock begin: snapshot the publish sequence. Returns false if a publish is
// in progress (odd), so the caller cleanly falls back rather than reading a
// slot mid-overwrite.
static inline bool bucketSeqBegin(EJitSharedCacheBucket &b, uint32_t &seq) {
  seq = b.publishSeq.loadAcquire();
  return (seq & 1u) == 0;
}
// Seqlock end: the read is consistent iff the sequence is unchanged (no publish
// to this bucket happened during the scan + fnPtr load). The compiler barrier
// keeps the guarded field loads from being reordered across this check.
static inline bool bucketSeqStable(EJitSharedCacheBucket &b, uint32_t seq0) {
  asm volatile("" ::: "memory");
  return b.publishSeq.loadAcquire() == seq0;
}
#endif
void bucketWrite(EJitSharedCacheBucket &b, bool pgoClearExclusive = false) {
  // PGO (§6 shared trigger): after a cacheLookupSeq (seqlock read) on this
  // bucket, the writeFlag CAS loop below can livelock on aarch64: the prior
  // acquire loads in the seqlock read leave the subsequent CAS unable to make
  // forward progress with the target's exclusive monitor sequence. The PGO
  // path therefore uses an atomic exchange for the writer word in NO_RECLAIM.
  // Unlike the former direct store, exchange remains an indivisible lock
  // acquisition and preserves writer/writer exclusion. Its target lowering and
  // forward progress are platform properties that must be checked on the SRE
  // board; readers remain load-only in this build, so no reader drain is needed
  // after the writer is acquired.
  if (pgoClearExclusive) {
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
    while (b.writeFlag.exchange(1) != 0)
      cpuRelax();
    b.publishSeq.fetchAdd(1);
    return;
#endif
    // (non-NO_RECLAIM: fall through to the normal CAS path below)
  }
  uint32_t expected = 0;
  while (!b.writeFlag.compareExchange(expected, 1))
    expected = 0;
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
  b.publishSeq.fetchAdd(1);
#endif
  while (b.readers.loadAcquire() != 0)
    cpuRelax();
}
void bucketWriteRelease(EJitSharedCacheBucket &b) {
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
  // Leave the even (stable) phase after all slot fields are published.
  b.publishSeq.fetchAdd(1);
#endif
  b.writeFlag.storeRelease(0);
}

//===----------------------------------------------------------------------===//
// Observation exclusion for the observed Tier-1 dispatch contract (ABI v25).
//
// The bucket writer lock cannot serialize the admission commit: taking it sets
// writeFlag (and, in NO_RECLAIM, bumps publishSeq), which either drains readers
// or invalidates a load-only lookup. observationLock is a separate word that
// seqlock readers never read, so an admitted dispatch invalidates no lookup. It
// serializes the observation identity of one bucket:
//
//   * admission (admitObservedT1Dispatch): identity re-check + count CAS +
//     quotaEnd freeze as ONE critical section;
//   * cachePublish: the target-slot identity/observation writes through
//     state=Ready;
//   * cancelRequestAttempt / cacheDropPending / cacheStage{BatchRequest,
//     Pending}: every reset or rewrite of a slot's identity/observation fields;
//   * enqueueTier2FromLookup: the coherent count/quotaEnd read.
//
// Lock order: bucket writeFlag -> observationLock. observationLock is a LEAF: a
// holder does not wait for the worker or acquire an earlier lock. Token
// readers additionally hold their bucket read lease.
//===----------------------------------------------------------------------===//
void bucketObservationLock(EJitSharedCacheBucket &b) {
  uint32_t expected = 0;
  while (!b.observationLock.compareExchange(expected, 1)) {
    expected = 0;
    cpuRelax();
  }
}
void bucketObservationUnlock(EJitSharedCacheBucket &b) {
  b.observationLock.storeRelease(0);
}

constexpr uint32_t kReady = static_cast<uint32_t>(EJitSharedInitState::Ready);

static bool slotIdentityMatches(const EJitSharedCacheSlot &s,
                                uint32_t funcIndex, const EJitDimPair *dims,
                                uint32_t numDims) {
  if (s.funcIndex != funcIndex || s.numDims != numDims)
    return false;
  for (uint32_t i = 0; i < numDims; ++i)
    if (s.dims[i].dimType != dims[i].dimType ||
        s.dims[i].instanceId != dims[i].instanceId)
      return false;
  return true;
}

static bool slotVersionsMatch(const EJitSharedCacheSlot &Slot,
                              const uint32_t *Versions, uint32_t NumDims) {
  for (uint32_t I = 0; I < NumDims; ++I)
    if (Slot.versions[I] != Versions[I])
      return false;
  return true;
}

/// Mixing constant shared by hashIdentity() and every unrolled fixed-dimension
/// lookup (cacheLookupNd / cacheLookupSeqNd). Kept here so the NO_RECLAIM
/// fixed-dimension seqlock specializations defined above the generic
/// cacheLookupNd block can also reference it.
constexpr uint64_t kHashMul = 0x9e3779b97f4a7c15ULL;

inline void markPostPublishSeen(EJitSharedCacheSlot &Slot) {
#ifdef EJIT_STATS_ENABLE
  if (Slot.postPublishSeen.loadRelaxed() != 0)
    return;
  Slot.postPublishSeen.storeRelaxed(1);
#else
  (void)Slot;
#endif
}

// Per-function inline-cache slot registry (multi-version direct-indexed). Each
// entry records the wrapper's per-function @__ejit_icache_fn_<name> global base
// (a uintptr_t cell, or a [D]^numDims array of them for a multi-version entry)
// plus its dimensionality, registered by name at ejit_auto_register /
// .ejit_group time via ejit_register_icache_slot (which calls
// ejitIcacheRegisterSlot). The wrapper reads the cell directly (a GEP by the
// ejit_dim arg values + one load + null-check + indirect call) with NO
// ejit_icache_try call and NO per-call guards. icacheFill writes the
// specialization pointer through the cell at [i0][i1]... (linearized from dims)
// on a successful resolve; icacheDrainAll writes every cell back to its empty
// value on a period toggle (the &MissFn sentinel for sentinel-form tables, 0
// for guarded ones); icacheTry (test/diagnostic only) reads them.
//
// The REGISTRY is core-private (default BSS); the CELLS it points at are not.
// With EJIT_ICACHE_SECTION set @__ejit_icache_fn_<name> is one shared object,
// so every core registers the same base and a drain on any core reaches every
// core's partition. These bookkeeping words are rebuilt identically at each
// core's own registration and never read cross-core.
//
// Cell accesses therefore go through the atomic wrapper -- a fill on one core
// can race a drain on another. Relaxed is the right order (single-location
// coherence on one naturally-aligned word) and lowers to the same ldr/str on
// AArch64. The AOT probe's load is likewise relaxed, so the cache is race-free
// in the C++ model at zero code-size cost.
struct EJitIcacheSlotReg {
  uintptr_t *base;
  uint32_t numDims;
  // Non-null for SENTINEL-form slots: the wrapper's cell table is defined
  // pre-filled with this MissFn pointer and the probe BLRs the cell without a
  // null guard, so every value ever stored into a cell must be callable.
  // icacheDrainAll and icacheFill's retract write this back instead of 0.
  // Null for guarded slots (3D/4D, timing): their empty value stays 0.
  const void *missFn;
};
EJitIcacheSlotReg gIcacheSlots[EJIT_ICACHE_FUNC_SLOTS];

// A cell viewed as the atomic it is: EJitAtomic<uintptr_t> is a standard-layout
// wrapper over exactly one pointer-sized word, so this overlay on the AOT array
// is layout-identical and only changes which builtin performs the access.
//
// Formally this is a strict-aliasing violation -- the AOT global is declared as
// an array of pointer-sized words, not of EJitAtomicUPtr -- so it rests on the
// compiler assumption every other shared-memory overlay here rests on: the
// access is through a standard-layout type of identical size and alignment, and
// __atomic_* builtins lower to plain LDR/STR on the same address the wrapper
// would have used. LLVM and GCC both accept this; a compiler that did not would
// break the shared blob overlays long before it broke this one. Kept as an
// overlay rather than changing the AOT type because the wrapper's global must
// stay a plain [D]^numDims array of pointers for the probe's GEP.
inline EJitAtomicUPtr &icacheCell(uintptr_t *base, uintptr_t idx) {
  return reinterpret_cast<EJitAtomicUPtr *>(base)[idx];
}

// Cells in a [D]^numDims array. numDims is capped at registration.
inline uintptr_t icacheCellCount(uint32_t numDims) {
  uintptr_t n = 1;
  for (uint32_t i = 0; i < numDims; ++i)
    n *= EJIT_ICACHE_DIM_SIZE;
  return n;
}

// True when every instance id fits the table's per-dim bound. The taskpool
// accepts ids up to MAX_INSTANCES (256) and a period array up to
// MAX_PERIOD_ARR_SIZE (100), against a D of 16, so an ordinary application can
// present an id with no cell; indexing anyway walks off the wrapper's global.
// EJitWrapperGen emits no probe unless it can prove the bound.
static bool icacheDimsInRange(const EJitDimPair *dims, uint32_t numDims) {
  for (uint32_t i = 0; i < numDims; ++i)
    if (dims[i].instanceId >= EJIT_ICACHE_DIM_SIZE)
      return false;
  return true;
}

// Linearize the dim identity to a flat cell index, row-major, dim0 = leftmost
// ejit_dim param (MUST match the AOT [D]^numDims array declaration order). D is
// EJIT_ICACHE_DIM_SIZE (power-of-2). numDims=0 -> idx 0 (the scalar cell).
// Callers must have passed icacheDimsInRange first.
static uintptr_t icacheLinearize(const EJitDimPair *dims, uint32_t numDims) {
  uintptr_t idx = 0;
  for (uint32_t i = 0; i < numDims; ++i)
    idx = idx * EJIT_ICACHE_DIM_SIZE + dims[i].instanceId;
  return idx;
}

} // namespace

EJitIcacheRegResult llvm::ejit::ejitIcacheRegisterSlot(
    uint32_t funcIndex, void *base, uint32_t numDims, const void *missFn) {
  if (!base)
    return EJitIcacheRegResult::Invalid;
  // numDims sizes the array the drain walks, so an out-of-cap value writes far
  // past the wrapper's global. The AOT pass never emits one, but numDims also
  // arrives from a uint64 registry field and the public C ABI -- don't trust
  // it.
  if (numDims > EJIT_ICACHE_MAX_DIMS)
    return EJitIcacheRegResult::Invalid;
  // Checked LAST so malformed data is still reported as malformed. Running out
  // of slots while the function registry holds 4096 is expected and degrades.
  if (funcIndex >= EJIT_ICACHE_FUNC_SLOTS)
    return EJitIcacheRegResult::CapacityMiss;
  gIcacheSlots[funcIndex].base = reinterpret_cast<uintptr_t *>(base);
  gIcacheSlots[funcIndex].numDims = numDims;
  gIcacheSlots[funcIndex].missFn = missFn;
  // Sentinel deployment check: a branchless probe BLRs whatever its cell
  // holds, so a table whose definition-time &MissFn initializer never made it
  // into the placed image -- a linker script that maps the shared section
  // NOLOAD/zero instead of carrying its initialized data -- crashes on the
  // function's first call, and nothing downstream can catch that. Compare
  // cell[0] (the scalar, or [0]...[0] of the splat) against the registered
  // sentinel and say it loudly here, where the mis-deployment is still
  // attributable. Bounded output: once per function per core.
  if (missFn && icacheCell(reinterpret_cast<uintptr_t *>(base), 0)
                       .loadRelaxed() !=
                   reinterpret_cast<uintptr_t>(missFn)) {
    EJIT_DIAG("icache slot %u: sentinel-form cell[0]=%p != &MissFn=%p -- the "
              "image did not place the table's initializer (shared section "
              "mapped NOLOAD/zero?); the branchless wrapper will crash on "
              "the first call to this function",
              funcIndex,
              (void *)icacheCell(reinterpret_cast<uintptr_t *>(base), 0)
                  .loadRelaxed(),
              missFn);
  }
  return EJitIcacheRegResult::Ok;
}

void llvm::ejit::ejitIcacheClearAll() {
  // Unregister every slot: nulling base makes all probes miss
  // (icacheTry/icacheFill see no base and bail), which is the "empty" state. We
  // do NOT dereference the base pointers here: in tests the slots are stack
  // locals that may already be destroyed by the time a later test clears (e.g.
  // if an ASSERT returned early and skipped the prior test's end-clear), so
  // dereferencing would be a use-after-free -- which is why this stays distinct
  // from icacheDrainAll(), which DOES write through every base. Production
  // never calls this.
  for (uint32_t f = 0; f < EJIT_ICACHE_FUNC_SLOTS; ++f) {
    gIcacheSlots[f].base = nullptr;
    gIcacheSlots[f].numDims = 0;
    gIcacheSlots[f].missFn = nullptr;
  }
}

void llvm::ejit::ejitDumpIcacheSlots(const EJitModuleLoader *loader) {
  EJIT_DIAG_RAW("=== gIcacheSlots dump (%u slots) ===",
                (unsigned)EJIT_ICACHE_FUNC_SLOTS);
  uint32_t registered = 0;
  uint32_t filled = 0;
  for (uint32_t f = 0; f < EJIT_ICACHE_FUNC_SLOTS; ++f) {
    EJitIcacheSlotReg &reg = gIcacheSlots[f];
    if (!reg.base)
      continue;
    if (reg.numDims > EJIT_ICACHE_MAX_DIMS)
      continue; // defence in depth: never walk past a mis-sized array
    registered++;
    // A sentinel-form table's empty value is &MissFn, so "filled" must exclude
    // it explicitly.
    const uintptr_t empty = reinterpret_cast<uintptr_t>(reg.missFn);
    // cell[0] is the [0]...[0] identity (or the scalar cell for 0-dim). It is
    // NOT representative: an application that only ever uses instance id 1
    // leaves cell[0] at its empty value forever, so the old cell[0]-only check
    // reported "nothing filled" while the identities in use were populated.
    // Walk every cell instead (at most EJIT_ICACHE_DIM_SIZE^4 per slot; this
    // is a diagnostic path).
    uintptr_t occupied = 0;
    for (uintptr_t i = 0, cells = icacheCellCount(reg.numDims); i < cells;
         ++i) {
      const uintptr_t c = icacheCell(reg.base, i).loadRelaxed();
      if (c != 0 && c != empty)
        ++occupied;
    }
    if (occupied != 0)
      filled++;
    // The slot index IS the funcIndex (a static_assert above guarantees
    // EJIT_ICACHE_FUNC_SLOTS >= EJIT_SRE_TASKPOOL_MAX_FUNC_INDEX), so a
    // loader resolves the function name: "<unknown>" when the registry
    // holds no name for it, "?" when no loader was handed in (unit tests /
    // runtime not yet initialized).
    const char *name = "?";
    if (loader) {
      const std::string &s = loader->getFuncNameByFuncIdx(f);
      name = s.empty() ? "<unknown>" : s.c_str();
    }
    (void)name; // consumed by EJIT_DIAG_RAW only; silence DIAG-off builds
    const uintptr_t c0 = icacheCell(reg.base, 0).loadRelaxed();
    // The state describes the WHOLE table: any filled cell wins; only when
    // nothing is filled does the empty form matter, and cell[0] tells which
    // one it is (0 = guarded, &MissFn = sentinel).
    const char *state = occupied != 0 ? "(filled)"
                        : c0 == 0    ? "(empty)"
                                     : "(sentinel)";
    EJIT_DIAG_RAW("  [%2u] %.24s base=%p numDims=%u cells=%llu filled=%llu "
                  "cell[0]=%p %s",
                  f, name, (void *)reg.base, reg.numDims,
                  (unsigned long long)icacheCellCount(reg.numDims),
                  (unsigned long long)occupied, (void *)c0, state);
    ejitDiagPrintThrottle();
  }
  EJIT_DIAG_RAW("=== icache slots: %u registered, %u with any cell filled ===",
                registered, filled);
  // Both counters are consumed by the RAW macro above only; silence
  // DIAG-off builds (same for `name` inside the loop).
  (void)registered;
  (void)filled;
}

void EJitSharedTaskPool::icacheDrainAll(const char *reason) {
  if (!state_) {
    EJIT_DIAG("icacheDrain SKIP (%s): no shared state bound",
              reason ? reason : "unspecified");
    return;
  }
  // Stamp the drain with the generation it belongs to. setInstanceEnabled()
  // does not require Ready, so a peer drain can still be walking cells when the
  // owner shuts down and a new owner claims the blob. That (re)initialization
  // discards the in-flight count wholesale, so a straggler must NOT decrement
  // afterwards: its increment is already gone, and subtracting again wraps the
  // counter to UINT32_MAX -- after which icacheBeginResolve() refuses every
  // token forever and no later drain can repair it, since each one is +1 then
  // -1.
  const uint32_t gen = state_->generation.loadAcquire();
  // Announce the drain BEFORE touching a cell and retire the sequence AFTER the
  // last one. Together these bracket the whole window: a fill can only be
  // accepted if it saw drainsInFlight == 0 at both ends AND an unchanged
  // sequence, which is possible only when no drain overlapped its resolve.
  // Announcing first is what stops a fill from slipping into a cell this drain
  // has already passed but has not yet accounted for.
  state_->icacheDrainsInFlight.fetchAdd(1);
  // Nothing has been cached since the last drain emptied the table, so there is
  // nothing to zero. Skip the walk -- but still bump the sequence below,
  // because a resolve in flight right now must still be told a drain happened.
  //
  // This is the bring-up case and it dominates: N cores x one ejit_activate per
  // instance, every one of them walking every cell of every registered slot to
  // write 0 over 0. Correctness does not depend on the flag; see icacheArmed.
  const bool armed = state_->icacheArmed.loadAcquire() != 0;
  // Counted only under EJIT_DIAG_ENABLE: reading every cell back to see whether
  // it held anything doubles the drain's memory traffic, and with diagnostics
  // off EJIT_DIAG discards its arguments unevaluated, so these would be dead.
#ifdef EJIT_DIAG_ENABLE
  uint32_t walkedSlots = 0;
  uint64_t clearedCells = 0;
#endif
  for (uint32_t f = 0; armed && f < EJIT_ICACHE_FUNC_SLOTS; ++f) {
    const EJitIcacheSlotReg &reg = gIcacheSlots[f];
    if (!reg.base)
      continue;
    if (reg.numDims > EJIT_ICACHE_MAX_DIMS)
      continue; // defence in depth: never walk past a mis-sized array
    // Sentinel-form slots drain to &MissFn (their branchless probe BLRs the
    // cell unconditionally, so 0 would be a crash, not a miss); guarded slots
    // keep the historical 0.
    const uintptr_t empty = reinterpret_cast<uintptr_t>(reg.missFn);
    const uintptr_t cells = icacheCellCount(reg.numDims);
#ifdef EJIT_DIAG_ENABLE
    ++walkedSlots;
#endif
    for (uintptr_t c = 0; c < cells; ++c) {
#ifdef EJIT_DIAG_ENABLE
      if (icacheCell(reg.base, c).loadRelaxed() != empty)
        ++clearedCells;
#endif
      icacheCell(reg.base, c).storeRelaxed(empty);
    }
  }
  // Only after a real walk: a skip cleared nothing, and clearing the flag it
  // just read as 0 would be a no-op anyway. A fill that armed DURING the walk
  // retracts itself (a drain was in flight for its whole store), so dropping
  // the flag here cannot strand a cell.
  if (armed)
    state_->icacheArmed.storeRelease(0);
  const uint32_t seq = state_->icacheDrainSeq.fetchAdd(1) + 1u;
  // Zeroing cells of a generation we no longer belong to is harmless -- an
  // empty cell only costs a miss -- but the accounting is not.
  ejitIcacheRetireDrain(state_, gen);
  // A drain that actually emptied a cell is the event worth seeing on a board:
  // it is what explains a hot core suddenly missing. A drain that cleared
  // NOTHING invalidated nothing, and at bring-up those dominate -- N cores each
  // calling ejit_activate per instance, every one walking a table that is still
  // cold. Logging those at INFO buries the run in lines reporting a non-event,
  // so they go to VERBOSE; the sequence still moves, so a fill retraction can
  // still be traced by raising the level.
  //
  // `gen` is in the line because a drain that started under a generation the
  // blob has since left retires nothing, and that is otherwise invisible.
#ifdef EJIT_DIAG_ENABLE
  if (clearedCells != 0) {
    EJIT_DIAG("icacheDrain OK (%s): core=%u gen=%u slots=%u cellsCleared=%llu "
              "seq=%u",
              reason ? reason : "unspecified", EJitCoreId::current(), gen,
              walkedSlots, static_cast<unsigned long long>(clearedCells), seq);
  } else {
    EJIT_DIAG_VERBOSE("icacheDrain OK (%s): core=%u gen=%u slots=%u "
                      "cellsCleared=0 seq=%u (nothing was cached)",
                      reason ? reason : "unspecified", EJitCoreId::current(),
                      gen, walkedSlots, seq);
  }
#else
  (void)reason;
  (void)gen;
  (void)seq;
#endif
}

void llvm::ejit::ejitIcacheRetireDrain(EJitSharedTaskPoolState *st,
                                       uint32_t gen) {
  if (!st)
    return;
  // Our increment was discarded with the previous generation's count.
  if (st->generation.loadAcquire() != gen) {
    EJIT_DIAG("icacheDrain retire SKIP: started under gen=%u, blob is now "
              "gen=%u -- the re-init already discarded this increment",
              gen, st->generation.loadAcquire());
    return;
  }
  // Saturating even so: the generation check closes the interleaving this
  // guards against, and this closes any other.
  uint32_t cur = st->icacheDrainsInFlight.loadAcquire();
  while (cur != 0 && !st->icacheDrainsInFlight.compareExchange(cur, cur - 1))
    ;
}

uint32_t EJitSharedTaskPool::icacheDrainSeq() const {
  return state_ ? state_->icacheDrainSeq.loadAcquire() : 0;
}

uint64_t EJitSharedTaskPool::icacheBeginResolve() {
  if (!state_)
    return kEJitIcacheNoResolve;
  const uint32_t seq = state_->icacheDrainSeq.loadAcquire();
  // A drain already running has an unknown reach: it may have passed this
  // identity's cell or not. Refuse the token rather than guess.
  if (state_->icacheDrainsInFlight.loadAcquire() != 0)
    return kEJitIcacheNoResolve;
  return kEJitIcacheResolveValid | seq;
}

//===----------------------------------------------------------------------===//
// Switch controller helpers (§5.1) over shared arrays.
//===----------------------------------------------------------------------===//
bool EJitSharedTaskPool::isInstanceEnabled(uint32_t dimType,
                                           uint32_t instanceId) const {
  if (dimType >= kEJitSharedDimTypes || instanceId >= kEJitSharedInstances)
    return false;
  return state_->enabled[dimType][instanceId].loadRelaxed() != 0;
}

bool EJitSharedTaskPool::isInstanceActive(uint32_t dimType,
                                          uint32_t instanceId) const {
  // Public read counterpart of setInstanceEnabled. The compile gate
  // (compileCold) and ejit_is_active consult THIS shared bit, not an
  // owner-private copy, so producer (activate) and worker (compile) see the
  // same cross-core fact.
  return isInstanceEnabled(dimType, instanceId);
}

uint32_t EJitSharedTaskPool::instanceVersion(uint32_t dimType,
                                             uint32_t instanceId) const {
  if (dimType >= kEJitSharedDimTypes || instanceId >= kEJitSharedInstances)
    return 0;
  return state_->version[dimType][instanceId].loadAcquire();
}

//===----------------------------------------------------------------------===//
// Per-function inline cache (multi-version direct-indexed).
//
// The production hit path does NOT call icacheTry: the ejit_entry wrapper reads
// the shared @__ejit_icache_fn_<name> table directly (GEP into the [D]^numDims
// array by the ejit_dim arg values + one load + null check + indirect call, no
// call, no per-call guards). icacheTry models that probe in unit tests.
// icacheFill writes the specialization pointer through the cell at
// [i0][i1]... (linearized from dims) on a successful resolve, and
// icacheDrainAll zeroes every cell on a period toggle - so a cell holds the
// specialization for its identity under the CURRENT period values, and stops
// answering the moment those change. Lifetime is safe because JIT code is never
// freed in production; the safety gate auto-disables the cache if a releaser is
// wired (no HP-scan retire). The code-sharing gate retains the cross-core
// pointer discipline of resolveMatchedSlot (relevant to icacheTry in non-shared
// test builds; the wrapper's inline probe is only enabled under
// EJIT_SRE_SHARED_CODE_POINTERS, where the gate is compile-time true).
//===----------------------------------------------------------------------===//
#ifdef EJIT_SRE_TASKPOOL_TESTING
bool EJitSharedTaskPool::icacheTry(uint32_t funcIndex, const EJitDimPair *dims,
                                   uint32_t numDims, void **outFn) {
  if (!outFn)
    return false;
  *outFn = nullptr;
  // Safety gate: auto-disable while a releaser is wired ANYWHERE (no HP-scan
  // retire, so freeing code + a cached fnPtr = UAF). Shared, because the table
  // is: a peer's releaser has to close this core's probe too. Production wires
  // no releaser, so this never trips and the cache is unconditionally safe.
  if (!icacheReclamationSafeShared())
    return false;
  if (!state_ || funcIndex >= EJIT_ICACHE_FUNC_SLOTS)
    return false;
  EJitIcacheSlotReg &reg = gIcacheSlots[funcIndex];
  // Unregistered function, or shape mismatch (caller's numDims != registered):
  // miss.
  if (!reg.base || numDims != reg.numDims)
    return false;
  // The cache is only meaningful once the pool is Ready.
  if (state_->initState.loadAcquire() != kReady)
    return false;
  // Cross-core fnPtr gate (compile-time, mirrors resolveMatchedSlot): a
  // non-owner core may only read a cached pointer when code sharing is
  // platform-validated.
  uint32_t self = EJitCoreId::current();
  uint32_t owner = state_->ownerCoreId.loadRelaxed();
#if defined(EJIT_SRE_SHARED_CODE_POINTERS)
  constexpr bool mayReadPtr = true;
#else
  bool mayReadPtr = (self == owner);
#endif
  if (!mayReadPtr)
    return false;
  if (!icacheDimsInRange(dims, numDims))
    return false;
  // Read this identity's cell. Relaxed is enough, and is what the AOT probe
  // emits: the cell holds a self-contained pointer, the caller's indirect call
  // depends on the value loaded (data dependency), and the only cross-core
  // write is a drain storing the slot's empty value -- which yields a miss
  // (the sentinel IS MissFn), never a bad pointer.
  uintptr_t idx = icacheLinearize(dims, numDims);
  uintptr_t p = icacheCell(reg.base, idx).loadRelaxed();
  if (p == 0 || p == reinterpret_cast<uintptr_t>(reg.missFn))
    return false;
  *outFn = reinterpret_cast<void *>(p);
  return true;
}
#endif

//===----------------------------------------------------------------------===//
// Per-core L0 dispatch cache
//
// A direct-mapped table in core-private memory, in front of the bucket lookup.
// A hit is a key compare plus one read of the shared dispatchEpoch: no atomics,
// no scan, no cache-line ownership transfer.
//
// Invalidation is coarse on purpose -- any epoch bump retires every core's
// whole table. Publishes cluster in warm-up and then stop, so the epoch is
// stable in steady state and entries only miss while warming.
//===----------------------------------------------------------------------===//
EJitL0Entry llvm::ejit::gEJitL0[kEJitL0Slots];
const void *llvm::ejit::gEJitL0State = nullptr;

void EJitSharedTaskPool::retireDispatchCache() {
  if (!state_)
    return;
  state_->dispatchEpoch.fetchAdd(1);
  // The inline cache answers the same (identity -> fnPtr) question with no
  // epoch of its own, so the events that retire the L0 must empty it outright.
  icacheDrainAll("retire-dispatch-cache");
}

void EJitSharedTaskPool::l0Fill(uint32_t funcIndex, void *fnPtr,
                                const EJitDimPair *dims, uint32_t numDims) {
  if (!icacheReclamationSafeShared() || !state_ || !fnPtr)
    return;
  // PGO hotness is counted in resolveMatchedSlot(). An L0 hit bypasses that
  // path, so caching here would prevent the Tier-2 threshold from being
  // reached. PGO-off behavior and its steady-state L0 hot path are unchanged.
  if (state_->pgoEnabled.loadAcquire())
    return;
  if (numDims > kEJitSharedMaxDims)
    return;
  if (state_->initState.loadAcquire() != kReady)
    return;
#if !defined(EJIT_SRE_SHARED_CODE_POINTERS)
  if (EJitCoreId::current() != state_->ownerCoreId.loadRelaxed())
    return;
#endif
  gEJitL0State = state_;
  EJitL0Entry &e = gEJitL0[ejitL0Index(funcIndex, dims, numDims)];

  // Read the epoch BEFORE publishing, so a bump racing the fill leaves a stale
  // epoch (a miss), never a fresh epoch on a stale pointer.
  const uint32_t epoch = state_->dispatchEpoch.loadAcquire();

  // Seqlock writer: odd while the payload is inconsistent.
  e.seq = e.seq + 1u;
  std::atomic_signal_fence(std::memory_order_release);

  e.fn = fnPtr;
  e.core = EJitCoreId::current();
  e.funcIndex = funcIndex;
  e.numDims = numDims;
  for (uint32_t i = 0; i < numDims; ++i)
    e.dims[i] = dims[i];
  e.epoch = epoch;

  std::atomic_signal_fence(std::memory_order_release);
  e.seq = e.seq + 1u;
}

// One-shot diagnostics for icacheFill's decline paths: the fill runs on every
// successful resolve, so an unconditional log would emit millions of lines.
// Core-private .bss, compiled out when EJIT_DIAG_ENABLE is off.
namespace {
enum EJitIcacheFillReject {
  kFillRejectReclaim = 0,
  kFillRejectArgs,
  kFillRejectUnregistered,
  kFillRejectDimRange,
  kFillRejectRacedDrain,
  kFillRejectRetracted,
  kFillRejectScalarShared,
  kFillRejectCount
};
bool gIcacheFillRejectLogged[kFillRejectCount];
bool gIcacheFillOkLogged;

} // namespace

void EJitSharedTaskPool::icacheFill(uint32_t funcIndex, void *fnPtr,
                                    const EJitDimPair *dims, uint32_t numDims,
                                    uint64_t token) {
#ifndef EJIT_SRE_SHARED_CODE_POINTERS
  // A default-on wrapper can also be linked to a private-code runtime.
  // Leave its slots at their miss value: peers cannot call private code.
  return;
#endif
  if (!icacheReclamationSafeShared()) {
    if (!gIcacheFillRejectLogged[kFillRejectReclaim]) {
      gIcacheFillRejectLogged[kFillRejectReclaim] = true;
      EJIT_DIAG("icacheFill DECLINE func=%u: a releaser is wired, so the cache "
                "is disabled to avoid handing out freed code",
                funcIndex);
    }
    return;
  }
  // NO blanket icacheCrossCoreExecutable() gate here, deliberately -- but see
  // the numDims == 0 case below, which is not covered by the argument.
  //
  // Cells are addressed by dim identity, and the deployment contract is that
  // cores drive DISJOINT ejit_guard instance indices. A core therefore only
  // ever reads cells it filled itself, and it filled them after resolving
  // through the taskpool -- which is where it did whatever per-core execute
  // preparation the platform needs (4K seal / prepareCodeFn_). So the pointer
  // it loads is always code it has already prepared, which is the guarantee a
  // per-core .bss table used to give structurally.
  //
  // Gating every shape on icacheCrossCoreExecutable() instead disables the
  // cache in the SRE configuration: every peer has its own page mappings
  // to prepare. An ordinary hosted pool may not require that step.
  //
  // What such a gate would protect against is two cores sharing a dim identity,
  // where the second loads a pointer only the first has sealed. For a
  // dimensioned entry that is a violation of the disjointness contract, and it
  // cannot be detected from here: a cell carries no record of which core wrote
  // it, and adding one puts a per-core gate back on a probe whose whole point
  // is not having one.
  if (!state_ || !fnPtr || funcIndex >= EJIT_ICACHE_FUNC_SLOTS) {
    if (!gIcacheFillRejectLogged[kFillRejectArgs]) {
      gIcacheFillRejectLogged[kFillRejectArgs] = true;
      EJIT_DIAG("icacheFill DECLINE func=%u: state=%p fn=%p slots=%u",
                funcIndex, (const void *)state_, fnPtr, EJIT_ICACHE_FUNC_SLOTS);
    }
    return;
  }
  EJitIcacheSlotReg &reg = gIcacheSlots[funcIndex];
  if (!reg.base || numDims != reg.numDims) {
    // Unregistered, or shape mismatch: nowhere to write. A null base means this
    // core never ran ejit_register_icache_slot for this function -- the AOT
    // .ejit_group entry is missing, or the name did not resolve to funcIndex.
    if (!gIcacheFillRejectLogged[kFillRejectUnregistered]) {
      gIcacheFillRejectLogged[kFillRejectUnregistered] = true;
      EJIT_DIAG("icacheFill DECLINE func=%u: base=%p registeredDims=%u "
                "callerDims=%u (null base = never registered on this core)",
                funcIndex, (const void *)reg.base, reg.numDims, numDims);
    }
    return;
  }
  // A 0-dim entry has exactly ONE cell and no identity to partition it by, so
  // the disjointness argument above does not reach this shape: every core reads
  // and writes that same scalar, by construction, no matter how well behaved
  // the deployment is. Core A can fill it having prepared the code only for A,
  // and core B then loads a non-null pointer on its very first call and
  // branches to a page it never sealed.
  //
  // There is no per-core information in the cell to recover the implication
  // from, so the only sound rule is the platform one: allow the shared scalar
  // only where a resolved pointer is callable everywhere the instant it exists.
  // Elsewhere the probe simply keeps missing and the taskpool -- which does the
  // per-core preparation -- serves every call. The AOT side still emits the
  // probe for 0D entries; it is the fill, not the code, that is platform
  // dependent.
  if (numDims == 0 && !icacheCrossCoreExecutable()) {
    if (!gIcacheFillRejectLogged[kFillRejectScalarShared]) {
      gIcacheFillRejectLogged[kFillRejectScalarShared] = true;
      EJIT_DIAG(
          "icacheFill DECLINE func=%u: 0-dim entry shares one cell across "
          "cores and this platform prepares execute permission per core, "
          "so a peer could branch to code it has not sealed",
          funcIndex);
    }
    return;
  }
  // No cell for this identity. The taskpool serves it; never index anyway.
  if (!icacheDimsInRange(dims, numDims)) {
    if (!gIcacheFillRejectLogged[kFillRejectDimRange]) {
      gIcacheFillRejectLogged[kFillRejectDimRange] = true;
      EJIT_DIAG("icacheFill DECLINE func=%u: an instance id is >= the table's "
                "per-dim bound %u, so this identity has no cell",
                funcIndex, EJIT_ICACHE_DIM_SIZE);
    }
    return;
  }
  // Drop the fill if any drain overlapped this resolve: fnPtr may be
  // specialized for the period values the toggle just replaced, and restoring a
  // cell the drain cleared is something nothing later would notice. The token
  // pins the start of the window, these two loads the end.
  if (!(token & kEJitIcacheResolveValid) ||
      state_->icacheDrainsInFlight.loadAcquire() != 0 ||
      static_cast<uint32_t>(token) != state_->icacheDrainSeq.loadAcquire()) {
    // Expected occasionally: a period toggle overlapped this resolve. Reported
    // once because a PERMANENT stream of these means something is draining
    // continuously, which would keep the cache empty forever.
    if (!gIcacheFillRejectLogged[kFillRejectRacedDrain]) {
      gIcacheFillRejectLogged[kFillRejectRacedDrain] = true;
      EJIT_DIAG("icacheFill DECLINE func=%u: resolve raced a drain "
                "(token=0x%llx valid=%u seqAtResolve=%u seqNow=%u inFlight=%u)",
                funcIndex, static_cast<unsigned long long>(token),
                static_cast<unsigned>((token & kEJitIcacheResolveValid) != 0),
                static_cast<unsigned>(token),
                state_->icacheDrainSeq.loadAcquire(),
                state_->icacheDrainsInFlight.loadAcquire());
    }
    return;
  }
  // A wrapper-inline-cache hit bypasses both PGO hit counting and observation
  // of a later Tier-2 publish. Keep Tier-1 out of the cell while PGO is active;
  // the first resolve of the published Tier-2 pointer may fill it normally.
  if (state_->pgoEnabled.loadAcquire() &&
      !isPublishedTier2(funcIndex, fnPtr, dims, numDims))
    return;
  // Relaxed, and no cross-core publication happens here: under the disjointness
  // contract the core that READS this cell is this core, and it already made
  // the code executable for itself (prepareExecForCurrentCore: split,
  // enable_ex, dc cvau / ic ivau / dsb ish / isb) earlier in program order.
  // Cross-core visibility of the CODE is the owner's broadcast maintenance.
  // Arm BEFORE the store, with release, so a drain that could see this cell
  // non-null is guaranteed to see the flag set and therefore walk. Setting it
  // after the store would let a drain read 0, skip, and leave the cell behind.
  state_->icacheArmed.storeRelease(1);
  const uintptr_t idx = icacheLinearize(dims, numDims);
  EJitAtomicUPtr &cell = icacheCell(reg.base, idx);
  cell.storeRelaxed(reinterpret_cast<uintptr_t>(fnPtr));
#ifdef EJIT_SRE_TASKPOOL_TESTING
  // Test seam: the window between the store and the re-validation below is
  // exactly where a preempting peer core's drain lands in production. A hook
  // lets a single-threaded test fire a drain there deterministically and reach
  // the retract, which the pre-store checks otherwise decline.
  if (icacheFillMidpointHook_)
    icacheFillMidpointHook_(icacheFillMidpointCtx_);
#endif

  // Re-validate AFTER the store and retract on conflict. The checks above only
  // PRECEDE the store: a drain can begin after they pass, empty this cell, and
  // finish before the store lands, stranding a pre-toggle specialization that
  // nothing clears again -- and a preempted filler makes that gap unbounded.
  // If a drain overlapped, it has either bumped the sequence or is still in
  // flight, and both are visible here. Writing the slot's empty value (the
  // &MissFn sentinel for sentinel-form tables, 0 for guarded ones) discards
  // only this core's own fill (disjointness), and an empty cell is always
  // safe: the sentinel is callable, and 0 is guarded.
  if (state_->icacheDrainsInFlight.loadAcquire() != 0 ||
      static_cast<uint32_t>(token) != state_->icacheDrainSeq.loadAcquire()) {
    cell.storeRelaxed(reinterpret_cast<uintptr_t>(reg.missFn));
    if (!gIcacheFillRejectLogged[kFillRejectRetracted]) {
      gIcacheFillRejectLogged[kFillRejectRetracted] = true;
      EJIT_DIAG("icacheFill RETRACT func=%u: a drain began after the fill was "
                "cleared to proceed; cell reset to its empty value (%p)",
                funcIndex, reg.missFn);
    }
    return;
  }
  if (!gIcacheFillOkLogged) {
    gIcacheFillOkLogged = true;
    EJIT_DIAG(
        "icacheFill OK func=%u cell=%p[%llu] fn=%p -- the inline cache is "
        "live on this core",
        funcIndex, (const void *)reg.base, static_cast<unsigned long long>(idx),
        fnPtr);
  }
}

EJitSharedTaskPool::ForEachCompiledStats
EJitSharedTaskPool::forEachCompiled(CompiledFuncCallback cb, void *ctx) const {
  ForEachCompiledStats stats;
  if (!state_ || !cb)
    return stats;
  for (uint32_t b = 0; b < kEJitSharedCacheBuckets; ++b) {
    EJitSharedCacheBucket &B = state_->buckets[b];
    // Acquire the per-bucket read lock; retry briefly if a writer is
    // mid-publish, then skip the bucket if still contended (diagnostic — a
    // missing entry here just means it was being updated this instant).
    bool locked = false;
    for (int retry = 0; retry < 16; ++retry) {
      if (bucketTryRead(B)) {
        locked = true;
        break;
      }
      cpuRelax();
    }
    if (!locked) {
      // Skipped, not silent: the caller reports it from the returned stats.
      ++stats.skippedBuckets;
      continue;
    }
    for (uint32_t s = 0; s < kEJitSharedCacheSlots; ++s) {
      const EJitSharedCacheSlot &slot = B.slots[s];
      if (static_cast<EJitSharedSlotState>(slot.state.loadAcquire()) !=
          EJitSharedSlotState::Ready)
        continue;
      // Pass the whole slot; the callback reads fnPtr with its own acquire
      // load, per the publish protocol (state Ready acquire orders it).
      cb(slot, ctx);
      ++stats.visitedSlots;
    }
    bucketReadRelease(B);
  }
  return stats;
}

bool EJitSharedTaskPool::setInstanceEnabled(uint32_t dimType,
                                            uint32_t instanceId, bool enabled) {
  if (!state_ || dimType >= kEJitSharedDimTypes ||
      instanceId >= kEJitSharedInstances) {
    EJIT_DIAG("shared setInstanceEnabled reject: state=%p dim=%u inst=%u "
              "(OOR dim<%u inst<%u)",
              (void *)state_, dimType, instanceId, kEJitSharedDimTypes,
              kEJitSharedInstances);
    return false;
  }
  uint8_t expected = enabled ? 0 : 1;
  uint8_t desired = enabled ? 1 : 0;
  const bool flipped =
      state_->enabled[dimType][instanceId].compareExchange(expected, desired);

  // The INVALIDATIONS run unconditionally: neither cache stores a version, and
  // a caller that LOST the CAS may still have rewritten its own core-private
  // period values. Draining the shared cell table here is what reaches a peer
  // core that is permanently hot and would never call in on its own.
  state_->dispatchEpoch.fetchAdd(1);
  icacheDrainAll("period-toggle");

  // version[] moves only on a real transition: its consumer is runCompile's
  // checkpoints, which DISCARD a finished compile when it moves, and nothing
  // re-enqueues a dropped compile. An unconditional bump would let N cores
  // activating the same instance at startup stall the JIT permanently.
  if (flipped) {
    state_->version[dimType][instanceId].fetchAdd(1);
    state_->periodWindowEpoch.fetchAdd(1);
    cancelAttemptsForInstance(dimType, instanceId);
  }
  return flipped;
}

uint32_t EJitSharedTaskPool::setAllInstancesEnabled(uint32_t dimType,
                                                    bool enabled) {
  if (!state_ || dimType >= kEJitSharedDimTypes) {
    EJIT_DIAG("shared setAllInstancesEnabled reject: state=%p dim=%u (OOR "
              "dim<%u)",
              (void *)state_, dimType, kEJitSharedDimTypes);
    return 0;
  }
  const uint8_t desired = enabled ? 1 : 0;
  uint32_t flippedCount = 0;
  for (uint32_t i = 0; i < kEJitSharedInstances; ++i) {
    // compareExchange takes `expected` by reference and writes back the
    // observed value on failure, so it needs a fresh local each iteration.
    uint8_t expected = enabled ? 0 : 1;
    if (!state_->enabled[dimType][i].compareExchange(expected, desired))
      continue;
    ++flippedCount;
    // As in setInstanceEnabled: version[] moves only on a real transition.
    state_->version[dimType][i].fetchAdd(1);
    cancelAttemptsForInstance(dimType, i);
  }
  // ONE epoch bump and ONE drain: both are global, so doing them per instance
  // was pure amplification.
  if (flippedCount)
    state_->periodWindowEpoch.fetchAdd(1);
  state_->dispatchEpoch.fetchAdd(1);
  icacheDrainAll();
  return flippedCount;
}

bool EJitSharedTaskPool::versionsCurrent(const EJitCompileRequest &req) const {
  for (uint32_t i = 0; i < req.numDims; ++i)
    if (req.versions[i] !=
        instanceVersion(req.dims[i].dimType, req.dims[i].instanceId))
      return false;
  return true;
}

#ifdef EJIT_DSAN
bool EJitSharedTaskPool::requestDsanDump() {
  if (!asyncServiceAvailable() || !dsanFn_ ||
      state_->ownerCoreId.loadAcquire() != EJitCoreId::current())
    return false;
  // Synchronous report: print rows + stats in the CALLER's context (the
  // guard above already pins that context to the owner core, the same core
  // the verifier lives on) and return only when the report is complete.
  // The verifier excludes the worker's periodic scan while the report
  // prints, so compile/publish work keeps the core but never the scan.
  return dsanFn_(dsanCtx_, true);
}

std::optional<bool>
EJitSharedTaskPool::dsanLive(const EJitCompileRequest &Req,
                                    uintptr_t Fn) const {
  if (!state_ || !Fn || Req.numDims > kEJitSharedMaxDims ||
      state_->initState.loadAcquire() != kReady ||
      state_->generation.loadAcquire() != Req.generation ||
      !versionsCurrent(Req))
    return false;
  for (unsigned I = 0; I < Req.numDims; ++I)
    if (!isInstanceActive(Req.dims[I].dimType, Req.dims[I].instanceId))
      return false;
  const auto Key = hashIdentity(stripReqTier(Req.funcIndex), Req.dims,
                                Req.numDims);
  auto &Bucket = state_->buckets[Key % kEJitSharedCacheBuckets];
  // Another publisher may still be finishing a Sync request. Snapshot
  // identity only; do not perform a real dispatch lookup or count a hit.
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
  uint32_t Seq;
  if (!bucketSeqBegin(Bucket, Seq))
    return std::nullopt;
#else
  if (!bucketTryRead(Bucket))
    return std::nullopt;
#endif
  bool Match = false;
  for (const auto &Slot : Bucket.slots) {
    if (Slot.state.loadAcquire() !=
            static_cast<uint32_t>(EJitSharedSlotState::Ready) ||
        Slot.fnPtr.loadAcquire() != Fn || Slot.identityHash != Key ||
        Slot.generation != Req.generation ||
        Slot.tier.loadAcquire() != decodeReqTier(Req.funcIndex) ||
        Slot.funcIndex != stripReqTier(Req.funcIndex) ||
        Slot.numDims != Req.numDims)
      continue;
    Match = true;
    for (unsigned I = 0; I < Req.numDims; ++I)
      Match &= Slot.dims[I].dimType == Req.dims[I].dimType &&
               Slot.dims[I].instanceId == Req.dims[I].instanceId &&
               Slot.versions[I] == Req.versions[I];
    if (Match)
      break;
  }
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
  if (!bucketSeqStable(Bucket, Seq))
    return std::nullopt;
#else
  bucketReadRelease(Bucket);
#endif
  return Match;
}
#endif

//===----------------------------------------------------------------------===//
// Dedup helpers (§3.5) over the shared flat slots. Each slot stores the OWNER
// GENERATION that claimed it (0 = free), so cross-generation clears are
// impossible (spec §11 generation-aware dedup).
//===----------------------------------------------------------------------===//
EJitDedupResult EJitSharedTaskPool::dedupMark(uint32_t funcIndex,
                                              uint64_t claim) {
  // PGO: Tier-2 requests pack the tier into the top 2 bits of funcIndex
  // (encodeReqTier).  Strip them before using funcIndex as an array index,
  // otherwise Tier-1 and Tier-2 requests for the same function would map
  // to different dedup slots.
  funcIndex = stripReqTier(funcIndex);
  if (funcIndex >= kEJitSharedMaxFuncIndex)
    return EJitDedupResult::InvalidFuncIndex;
  uint64_t expected = 0;
  if (state_->inFlight[funcIndex].compareExchange(expected, claim))
    return EJitDedupResult::Claimed;
  return EJitDedupResult::AlreadyPending;
}

void EJitSharedTaskPool::dedupClear(uint32_t funcIndex, uint64_t claim) {
  // PGO: Tier-2 requests carry the tier in funcIndex's top 2 bits
  // (encodeReqTier). dedupMark strips them before indexing, so dedupClear MUST
  // strip identically \u2014 otherwise an encoded Tier-2 funcIndex indexes out
  // of range (or a different slot) and the in-flight bit is never cleared,
  // which would permanently block the next Tier-2 claim for that function.
  funcIndex = stripReqTier(funcIndex);
  if (funcIndex >= kEJitSharedMaxFuncIndex)
    return;
  // CAS gen->0: only clears the slot if it still holds OUR generation. A stale
  // worker whose generation was superseded (or whose slot was re-claimed by a
  // new generation after an owner re-init) fails this CAS and clears nothing.
  uint64_t expected = claim;
  state_->inFlight[funcIndex].compareExchange(expected, uint64_t{0});
}

EJitSharedRepresentativeCommand *
EJitSharedTaskPool::claimRepresentativeCommand(
    EJitSharedRepresentativeCommandKind Kind) {
  if (!state_ || isOwner_ ||
      state_->initState.loadAcquire() !=
          static_cast<uint32_t>(EJitSharedInitState::Ready) ||
      state_->representativeSharingEnabled.loadAcquire() == 0)
    return nullptr;
  for (EJitSharedRepresentativeCommand &Command :
       state_->representativeCommands) {
    uint32_t Expected = static_cast<uint32_t>(
        EJitSharedRepresentativeCommandState::Free);
    if (!Command.state.compareExchange(
            Expected,
            static_cast<uint32_t>(EJitSharedRepresentativeCommandState::Filling)))
      continue;
    uint64_t NextIncarnation = state_->representativeCommandEpoch.loadRelaxed();
    for (;;) {
      if (NextIncarnation >= kEJitRepresentativeCommandIncarnationMask) {
        Command.state.storeRelease(
            static_cast<uint32_t>(EJitSharedRepresentativeCommandState::Failed));
        return nullptr;
      }
      if (state_->representativeCommandEpoch.compareExchange(
              NextIncarnation, NextIncarnation + 1))
        break;
    }
    Command.abandoned.storeRelaxed(0);
    Command.requesterReleased.storeRelaxed(0);
    Command.kind = static_cast<uint32_t>(Kind);
    Command.generation = state_->generation.loadAcquire();
    Command.requesterCore = EJitCoreId::current();
    Command.funcIndex = 0;
    Command.numDims = 0;
    Command.boundCount = 0;
    Command.incarnation.storeRelaxed(NextIncarnation + 1);
    Command.recycleLease.storeRelaxed(NextIncarnation + 1);
    for (uint32_t I = 0; I < kEJitSharedMaxDims; ++I) {
      Command.dims[I] = {};
      Command.versions[I] = 0;
      Command.resultVersions[I] = 0;
    }
    Command.attemptToken = 0;
    Command.dispatchCount = 0;
    Command.dispatchLimit = 0;
    Command.dispatchQuotaEnd = 0;
    Command.dispatchClosedQuota = 0;
    Command.dispatchBucketIndex = kEJitSharedCacheBuckets;
    Command.dispatchSlotIndex = kEJitSharedCacheSlots;
    Command.reserved = 0;
    Command.resultCode = 0;
    Command.resultGeneration = 0;
    Command.resultT1DispatchCount = 0;
    Command.resultT1QuotaEnd = 0;
    Command.resultT1DispatchLimit = 0;
    return &Command;
  }
  return nullptr;
}

bool EJitSharedTaskPool::waitRepresentativeCommand(
    EJitSharedRepresentativeCommand &Command, uint64_t Incarnation) {
  if (Command.incarnation.loadAcquire() != Incarnation)
    return false;
  uint32_t Expected = static_cast<uint32_t>(
      EJitSharedRepresentativeCommandState::Filling);
  if (!Command.state.compareExchange(
          Expected,
          static_cast<uint32_t>(EJitSharedRepresentativeCommandState::Pending)))
    return false;

  constexpr uint32_t MaxSpins = 1u << 20;
  for (uint32_t Spin = 0; Spin < MaxSpins; ++Spin) {
    if (Command.incarnation.loadAcquire() != Incarnation)
      return false;
    const uint32_t State = Command.state.loadAcquire();
    if (State == static_cast<uint32_t>(
                     EJitSharedRepresentativeCommandState::Complete) ||
        State == static_cast<uint32_t>(
                     EJitSharedRepresentativeCommandState::Failed))
      return State == static_cast<uint32_t>(
                         EJitSharedRepresentativeCommandState::Complete);
    if (State == static_cast<uint32_t>(
                     EJitSharedRepresentativeCommandState::Cancelled))
      return false;
    if (!state_ || state_->generation.loadAcquire() != Command.generation ||
        state_->initState.loadAcquire() !=
            static_cast<uint32_t>(EJitSharedInitState::Ready))
      break;
    workerIdle(1);
  }

  uint32_t ExpectedPending = static_cast<uint32_t>(
      EJitSharedRepresentativeCommandState::Pending);
  if (Command.state.compareExchange(
          ExpectedPending,
          static_cast<uint32_t>(EJitSharedRepresentativeCommandState::Cancelled))) {
    return false;
  }
  // If the owner already picked it up, let the owner release the mailbox after
  // its callback returns. The requester fails closed without touching any
  // owner-private state.
  Command.abandoned.storeRelease(1);
  return false;
}

bool EJitSharedTaskPool::recycleRepresentativeCommand(
    EJitSharedRepresentativeCommand &Command, uint64_t Incarnation) {
  if (!Incarnation || Incarnation > kEJitRepresentativeCommandIncarnationMask)
    return false;
  const uint32_t State = Command.state.loadAcquire();
  if (State != static_cast<uint32_t>(
                   EJitSharedRepresentativeCommandState::Complete) &&
      State != static_cast<uint32_t>(
                   EJitSharedRepresentativeCommandState::Failed) &&
      State != static_cast<uint32_t>(
                   EJitSharedRepresentativeCommandState::Cancelled))
    return false;
  uint64_t ExpectedLease =
      Incarnation | kEJitRepresentativeCommandRecycleReleased;
  if (!Command.recycleLease.compareExchange(
          ExpectedLease,
              Incarnation | kEJitRepresentativeCommandRecycleReleased |
              kEJitRepresentativeCommandRecycleClaimed))
    return false;
  uint32_t ExpectedState = State;
  return Command.state.compareExchange(
      ExpectedState,
      static_cast<uint32_t>(EJitSharedRepresentativeCommandState::Free));
}

void EJitSharedTaskPool::releaseRepresentativeCommand(
    EJitSharedRepresentativeCommand &Command, uint64_t Incarnation) {
  if (Command.incarnation.loadAcquire() != Incarnation)
    return;
  Command.requesterReleased.storeRelease(1);
  uint64_t ExpectedLease = Incarnation;
  if (!Command.recycleLease.compareExchange(
          ExpectedLease,
          Incarnation | kEJitRepresentativeCommandRecycleReleased))
    return;
#ifdef EJIT_SRE_TASKPOOL_TESTING
  if (representativeReleasePauseHook_)
    representativeReleasePauseHook_(representativeReleasePauseHookCtx_);
#endif
  (void)recycleRepresentativeCommand(Command, Incarnation);
}

bool EJitSharedTaskPool::reserveRepresentativeDispatch(uint32_t &Index,
                                                        uint64_t &Incarnation) {
  Index = kEJitSharedRepresentativeCommandCapacity;
  Incarnation = 0;
  auto *Command = claimRepresentativeCommand(
      EJitSharedRepresentativeCommandKind::DispatchObservation);
  if (!Command)
    return false;
  Index = static_cast<uint32_t>(
      Command - state_->representativeCommands);
  Incarnation = Command->incarnation.loadAcquire();
  return true;
}

void EJitSharedTaskPool::cancelRepresentativeDispatch(uint32_t Index,
                                                       uint64_t Incarnation) {
  if (!state_ || Index >= kEJitSharedRepresentativeCommandCapacity ||
      !Incarnation)
    return;
  auto &Command = state_->representativeCommands[Index];
  if (Command.incarnation.loadAcquire() != Incarnation)
    return;
  uint32_t Expected = static_cast<uint32_t>(
      EJitSharedRepresentativeCommandState::Filling);
  (void)Command.state.compareExchange(
      Expected,
      static_cast<uint32_t>(EJitSharedRepresentativeCommandState::Cancelled));
  releaseRepresentativeCommand(Command, Incarnation);
}

bool EJitSharedTaskPool::representativeCommandsDrained() const {
  if (!state_)
    return true;
  for (const auto &Command : state_->representativeCommands)
    if (Command.state.loadAcquire() !=
        static_cast<uint32_t>(EJitSharedRepresentativeCommandState::Free))
      return false;
  return true;
}

bool EJitSharedTaskPool::requestRepresentativeCandidate(
    const EJitCompileRequest &Req, bool &Classified) {
  Classified = false;
  auto *Command = claimRepresentativeCommand(
      EJitSharedRepresentativeCommandKind::CandidateClassify);
  if (!Command)
    return false;
  const uint64_t Incarnation = Command->incarnation.loadAcquire();
  Command->funcIndex = stripReqTier(Req.funcIndex);
  Command->numDims = Req.numDims;
  Command->boundCount = Req.boundCount;
  Command->attemptToken = Req.attemptToken;
  for (uint32_t I = 0; I < kEJitSharedMaxDims; ++I) {
    Command->dims[I] = I < Req.numDims ? Req.dims[I] : EJitDimPair{};
    Command->versions[I] = I < Req.numDims ? Req.versions[I] : 0;
  }
  const bool Done = waitRepresentativeCommand(*Command, Incarnation);
  if (Done)
    Classified = Command->resultCode != 0;
  releaseRepresentativeCommand(*Command, Incarnation);
  return Done;
}

EJitSharedTaskPool::SamplingAdmission
EJitSharedTaskPool::requestRepresentativeAdmission(
    uint32_t FuncIndex, const EJitDimPair *Dims, uint32_t NumDims,
    uint32_t BoundCount, uint64_t AttemptToken) {
  auto *Command = claimRepresentativeCommand(
      EJitSharedRepresentativeCommandKind::SamplingAdmission);
  if (!Command)
    return SamplingAdmission::Deny;
  const uint64_t Incarnation = Command->incarnation.loadAcquire();
  Command->funcIndex = FuncIndex;
  Command->numDims = NumDims;
  Command->boundCount = BoundCount;
  Command->attemptToken = AttemptToken;
  for (uint32_t I = 0; I < kEJitSharedMaxDims; ++I)
    if (I < NumDims && Dims) {
      Command->dims[I] = Dims[I];
      Command->versions[I] = instanceVersion(Dims[I].dimType,
                                              Dims[I].instanceId);
    }
  const bool Done = waitRepresentativeCommand(*Command, Incarnation);
  const SamplingAdmission Result =
      Done ? static_cast<SamplingAdmission>(Command->resultCode)
           : SamplingAdmission::Deny;
  releaseRepresentativeCommand(*Command, Incarnation);
  return Result;
}

bool EJitSharedTaskPool::requestRepresentativeWake(
    uint32_t FuncIndex, const EJitDimPair *Dims, uint32_t NumDims,
    EJitCompileRequest &Out) {
  Out = {};
  auto *Command = claimRepresentativeCommand(
      EJitSharedRepresentativeCommandKind::RepresentativeWake);
  if (!Command)
    return false;
  const uint64_t Incarnation = Command->incarnation.loadAcquire();
  Command->funcIndex = FuncIndex;
  Command->numDims = NumDims;
  for (uint32_t I = 0; I < kEJitSharedMaxDims; ++I)
    if (I < NumDims && Dims) {
      Command->dims[I] = Dims[I];
      Command->versions[I] = instanceVersion(Dims[I].dimType,
                                              Dims[I].instanceId);
    }
  const bool Done = waitRepresentativeCommand(*Command, Incarnation);
  if (Done && Command->resultCode != 0) {
    Out.funcIndex = encodeReqTier(FuncIndex, kEJitTierPgoUse);
    Out.numDims = NumDims;
    Out.generation = Command->resultGeneration;
    for (uint32_t I = 0; I < NumDims && I < kEJitSharedMaxDims; ++I) {
      Out.dims[I] = Command->dims[I];
      Out.versions[I] = Command->resultVersions[I];
    }
    Out.t1DispatchCount = Command->resultT1DispatchCount;
    Out.t1QuotaEnd = Command->resultT1QuotaEnd;
    Out.t1DispatchLimit = Command->resultT1DispatchLimit;
  }
  const bool Result = Done && Command->resultCode != 0;
  releaseRepresentativeCommand(*Command, Incarnation);
  return Result;
}

bool EJitSharedTaskPool::submitRepresentativeDispatch(
    const DispatchObservation &Obs) {
  EJitSharedRepresentativeCommand *Command = nullptr;
  uint64_t Incarnation = Obs.mailboxIncarnation;
  if (Obs.mailboxIndex < kEJitSharedRepresentativeCommandCapacity &&
      Incarnation != 0) {
    if (!state_)
      return false;
    Command = &state_->representativeCommands[Obs.mailboxIndex];
    if (Command->incarnation.loadAcquire() != Incarnation ||
        Command->kind != static_cast<uint32_t>(
                              EJitSharedRepresentativeCommandKind::DispatchObservation) ||
        Command->state.loadAcquire() != static_cast<uint32_t>(
                                             EJitSharedRepresentativeCommandState::Filling))
      return false;
  } else {
    Command = claimRepresentativeCommand(
        EJitSharedRepresentativeCommandKind::DispatchObservation);
    if (!Command)
      return false;
    Incarnation = Command->incarnation.loadAcquire();
  }
  Command->funcIndex = Obs.funcIndex;
  Command->generation = Obs.generation;
  Command->attemptToken = Obs.attemptToken;
  Command->dispatchCount = Obs.count;
  Command->dispatchLimit = Obs.limit;
  Command->dispatchQuotaEnd = Obs.quotaEnd;
  Command->dispatchClosedQuota = Obs.closedQuota ? 1u : 0u;
  Command->dispatchBucketIndex = Obs.bucketIndex;
  Command->dispatchSlotIndex = Obs.slotIndex;
  const bool Done = waitRepresentativeCommand(*Command, Incarnation);
  const bool Result = Done && Command->resultCode != 0;
  releaseRepresentativeCommand(*Command, Incarnation);
  return Result;
}

bool EJitSharedTaskPool::serviceRepresentativeCommand() {
  if (!state_ || !isOwner_ ||
      state_->representativeSharingEnabled.loadAcquire() == 0)
    return false;
  for (EJitSharedRepresentativeCommand &Command :
       state_->representativeCommands) {
    uint32_t Expected = static_cast<uint32_t>(
        EJitSharedRepresentativeCommandState::Pending);
    if (!Command.state.compareExchange(
            Expected,
            static_cast<uint32_t>(EJitSharedRepresentativeCommandState::Running)))
      continue;

    const uint64_t Incarnation = Command.incarnation.loadAcquire();
    bool Ok = false;
    const auto Kind = static_cast<EJitSharedRepresentativeCommandKind>(
        Command.kind);
    auto ClassifyOnOwner = [&](const EJitCompileRequest &Req,
                               bool ContinueAttempt) {
      if (!candidateClassifyFn_ ||
          !beginRequestAttemptCompile(Req.attemptToken))
        return false;
      const bool Classified = candidateClassifyFn_(candidateClassifyCtx_, Req);
      // A requester timeout/cancel may race the real owner read. This clears
      // CompileActive only after the callback returns, so cancellation cannot
      // retire the borrowed configuration while classifyCandidate is using it.
      if (ContinueAttempt)
        endRequestAttemptCompile(Req.attemptToken, /*finalRead=*/false);
      else
        finishCandidateClassification(Req.attemptToken);
      return Classified;
    };
    if (Kind == EJitSharedRepresentativeCommandKind::CandidateClassify) {
      EJitCompileRequest Req{};
      Req.funcIndex = encodeReqTier(Command.funcIndex, kEJitTierCandidate);
      Req.numDims = Command.numDims;
      Req.generation = Command.generation;
      Req.attemptToken = Command.attemptToken;
      Req.boundCount = Command.boundCount;
      for (uint32_t I = 0; I < Command.numDims; ++I) {
        Req.dims[I] = Command.dims[I];
        Req.versions[I] = Command.versions[I];
      }
      Ok = ClassifyOnOwner(Req, /*continueAttempt=*/false);
      Command.resultCode = Ok ? 1u : 0u;
    } else if (Kind == EJitSharedRepresentativeCommandKind::SamplingAdmission) {
      SamplingAdmission Admission = SamplingAdmission::Deny;
      if (samplingAdmissionFn_)
        Admission = samplingAdmissionFn_(samplingAdmissionCtx_,
                                         Command.funcIndex, Command.dims,
                                         Command.numDims, Command.boundCount,
                                         Command.attemptToken);
      // A peer can ask before the candidate queue has been consumed. Perform
      // the real prefix classification on this worker, then retry admission
      // once, so a response never depends on a peer-local candidate map.
      if (Admission == SamplingAdmission::Classify && candidateClassifyFn_) {
        EJitCompileRequest Req{};
        Req.funcIndex = encodeReqTier(Command.funcIndex, kEJitTierCandidate);
        Req.numDims = Command.numDims;
        Req.generation = Command.generation;
        Req.attemptToken = Command.attemptToken;
        Req.boundCount = Command.boundCount;
        for (uint32_t I = 0; I < Command.numDims; ++I) {
          Req.dims[I] = Command.dims[I];
          Req.versions[I] = Command.versions[I];
        }
        if (ClassifyOnOwner(Req, /*continueAttempt=*/true) &&
            samplingAdmissionFn_)
          Admission = samplingAdmissionFn_(samplingAdmissionCtx_,
                                           Command.funcIndex, Command.dims,
                                           Command.numDims,
                                           Command.boundCount,
                                           Command.attemptToken);
      }
      Command.resultCode = static_cast<uint32_t>(Admission);
      Ok = true;
    } else if (Kind == EJitSharedRepresentativeCommandKind::RepresentativeWake) {
      EJitCompileRequest Wake{};
      Ok = representativeWakeFn_ && representativeWakeFn_(
                                         representativeWakeCtx_,
                                         Command.funcIndex, Command.dims,
                                         Command.numDims, Wake);
      if (Ok) {
        Command.resultGeneration = Wake.generation;
        for (uint32_t I = 0; I < Command.numDims; ++I)
          Command.resultVersions[I] = Wake.versions[I];
        Command.resultT1DispatchCount = Wake.t1DispatchCount;
        Command.resultT1QuotaEnd = Wake.t1QuotaEnd;
        Command.resultT1DispatchLimit = Wake.t1DispatchLimit;
      }
      Command.resultCode = Ok ? 1u : 0u;
    } else if (Kind == EJitSharedRepresentativeCommandKind::DispatchObservation) {
      DispatchObservation Obs{};
      Obs.funcIndex = Command.funcIndex;
      Obs.attemptToken = Command.attemptToken;
      Obs.generation = Command.generation;
      Obs.count = Command.dispatchCount;
      Obs.limit = Command.dispatchLimit;
      Obs.quotaEnd = Command.dispatchQuotaEnd;
      Obs.closedQuota = Command.dispatchClosedQuota != 0;
      Obs.bucketIndex = Command.dispatchBucketIndex;
      Obs.slotIndex = Command.dispatchSlotIndex;
      if (dispatchObserverFn_)
        Ok = dispatchObserverFn_(dispatchObserverCtx_, Obs);
      Command.resultCode = Ok ? 1u : 0u;
    }
    Command.state.storeRelease(
        static_cast<uint32_t>(Ok
                                  ? EJitSharedRepresentativeCommandState::Complete
                                  : EJitSharedRepresentativeCommandState::Failed));
    // A timed-out requester may have published release while this callback
    // was running. Only the incarnation-bound recycle lease may free it.
    (void)recycleRepresentativeCommand(Command, Incarnation);
    return true;
  }
  return false;
}

void EJitSharedTaskPool::cancelRepresentativeCommands() {
  if (!state_)
    return;
  for (EJitSharedRepresentativeCommand &Command :
       state_->representativeCommands) {
    uint32_t Expected = static_cast<uint32_t>(
        EJitSharedRepresentativeCommandState::Filling);
    if (Command.state.compareExchange(
            Expected,
            static_cast<uint32_t>(EJitSharedRepresentativeCommandState::Failed))) {
      (void)recycleRepresentativeCommand(
          Command, Command.incarnation.loadAcquire());
      continue;
    }
    Expected = static_cast<uint32_t>(
        EJitSharedRepresentativeCommandState::Pending);
    if (Command.state.compareExchange(
            Expected,
            static_cast<uint32_t>(EJitSharedRepresentativeCommandState::Failed)))
      (void)recycleRepresentativeCommand(
          Command, Command.incarnation.loadAcquire());
    if (Command.state.loadAcquire() == static_cast<uint32_t>(
                                           EJitSharedRepresentativeCommandState::Running))
      Command.abandoned.storeRelease(1);
    else if (Command.state.loadAcquire() == static_cast<uint32_t>(
                                                EJitSharedRepresentativeCommandState::Complete) ||
             Command.state.loadAcquire() == static_cast<uint32_t>(
                                                EJitSharedRepresentativeCommandState::Failed) ||
             Command.state.loadAcquire() == static_cast<uint32_t>(
                                                EJitSharedRepresentativeCommandState::Cancelled))
      (void)recycleRepresentativeCommand(
          Command, Command.incarnation.loadAcquire());
  }
}

namespace {
constexpr uint32_t kAttemptPendingEvents = EJitAttemptSamplingPending |
                                           EJitAttemptBorrowPending |
                                           EJitAttemptPublicationPending;

EJitSharedRequestAttempt *findAttemptLocked(EJitSharedTaskPoolState *State,
                                            uint64_t Token) {
  if (!Token)
    return nullptr;
  for (EJitSharedRequestAttempt &A : State->requestAttempts)
    if (A.token.loadRelaxed() == Token)
      return &A;
  return nullptr;
}

bool attemptIdentityMatchesLocked(const EJitSharedRequestAttempt &Attempt,
                                  const EJitCompileRequest &Req) {
  if (Attempt.generation.loadRelaxed() != Req.generation ||
      Attempt.funcIndex.loadRelaxed() != stripReqTier(Req.funcIndex) ||
      Attempt.numDims != Req.numDims)
    return false;
  for (uint32_t I = 0; I < Req.numDims; ++I)
    if (Attempt.dims[I].dimType != Req.dims[I].dimType ||
        Attempt.dims[I].instanceId != Req.dims[I].instanceId ||
        Attempt.versions[I] != Req.versions[I])
      return false;
  return true;
}

void unlinkAttemptLocked(EJitSharedTaskPoolState *State,
                         EJitSharedRequestAttempt &A) {
  const uint32_t F = A.funcIndex.loadRelaxed();
  if (F < kEJitSharedMaxFuncIndex) {
    uint32_t *Link = &State->attemptFunctionHeads[F];
    const uint32_t Index = static_cast<uint32_t>(&A - State->requestAttempts) + 1;
    while (*Link && *Link != Index)
      Link = &State->requestAttempts[*Link - 1].nextForFunction;
    if (*Link) *Link = A.nextForFunction;
  }
  A.nextForFunction = 0;
}

void clearBudgetRejectionLocked(EJitSharedTaskPoolState *State,
                                EJitSharedRequestAttempt &A) {
  unlinkAttemptLocked(State, A);
  A.flags.storeRelaxed(0);
  A.boundCount = 0;
  for (auto &Bound : A.boundPointers)
    Bound = {};
  State->candidateBudgetRetained.storeRelaxed(
      State->candidateBudgetRetained.loadRelaxed() - 1);
}

void retireAttemptLocked(EJitSharedTaskPoolState *State,
                         EJitSharedRequestAttempt &A) {
  const bool KeepRejection =
      (A.flags.loadRelaxed() &
       (EJitAttemptBudgetRejected | EJitAttemptCancelRequested)) ==
          EJitAttemptBudgetRejected &&
      A.terminalReason.loadRelaxed() ==
          static_cast<uint32_t>(EJitRequestAttemptReason::CandidateBudget);
  if (!KeepRejection)
    unlinkAttemptLocked(State, A);
  if (A.flags.loadRelaxed() & EJitAttemptWaitingAdmission)
    State->admissionWaiting.storeRelaxed(State->admissionWaiting.loadRelaxed() - 1);
  const uint32_t Write = State->attemptHistoryWrite.loadRelaxed();
  EJitSharedRequestAttemptHistory &H =
      State->requestHistory[Write % kEJitSharedRequestHistoryCapacity];
  H.generation.storeRelaxed(A.generation.loadRelaxed());
  H.funcIndex.storeRelaxed(A.funcIndex.loadRelaxed());
  H.terminalReason.storeRelaxed(A.terminalReason.loadRelaxed());
  H.token.storeRelease(A.token.loadRelaxed());
  State->attemptHistoryWrite.storeRelaxed(Write + 1);
  const uint32_t Count = State->attemptHistoryCount.loadRelaxed();
  if (Count < kEJitSharedRequestHistoryCapacity)
    State->attemptHistoryCount.storeRelaxed(Count + 1);

  if (KeepRejection) {
    State->candidateBudgetRetained.storeRelaxed(
        State->candidateBudgetRetained.loadRelaxed() + 1);
  } else {
    A.boundCount = 0;
    for (EJitBoundPtrDescriptor &Bound : A.boundPointers)
      Bound = {};
  }
  A.fallbackPtr = 0;
  A.flags.storeRelaxed(KeepRejection ? EJitAttemptBudgetRejected : 0u);
  A.token.storeRelease(0);
  const uint32_t Live = State->attemptLiveCount.loadRelaxed();
  if (Live)
    State->attemptLiveCount.storeRelaxed(Live - 1);
}

void maybeRetireAttemptLocked(EJitSharedTaskPoolState *State,
                              EJitSharedRequestAttempt &A) {
  if ((A.flags.loadRelaxed() & kAttemptPendingEvents) == 0)
    retireAttemptLocked(State, A);
}
} // namespace

uint64_t EJitSharedTaskPool::beginRequestAttempt(const EJitCompileRequest &Req,
                                                 bool SamplingPending,
                                                 bool EnqueuePeerCandidate,
                                                 bool *Coalesced,
                                                 bool *BudgetRejected) {
  if (Coalesced) *Coalesced = false;
  if (BudgetRejected)
    *BudgetRejected = false;
  if (!state_ || state_->requestAttemptsEnabled.loadAcquire() == 0)
    return 0;

  if (EnqueuePeerCandidate) {
    uint32_t Expected = 0;
    if (!state_->attemptLock.compareExchange(Expected, 1)) {
      state_->attemptRejectedBusy.fetchAdd(1);
      return 0; // a business miss must not wait for the owner
    }
  } else {
    requestAttemptLock(state_);
  }
  // Deactivation and scope completion must exclude a producer that observed
  // enabled before the transition but tries to acquire its borrow afterwards.
  if (samplingAdmissionFn_) {
    if (Req.numDims > kEJitMaxRequestDims ||
        Req.generation != state_->generation.loadAcquire()) {
      state_->attemptRejectedStale.fetchAdd(1);
      requestAttemptUnlock(state_);
      return 0;
    }
    for (uint32_t I = 0; I < Req.numDims; ++I)
      if (Req.dims[I].dimType >= kEJitSharedDimTypes ||
          Req.dims[I].instanceId >= kEJitSharedInstances ||
          state_->enabled[Req.dims[I].dimType][Req.dims[I].instanceId].loadAcquire() == 0 ||
          Req.versions[I] != instanceVersion(Req.dims[I].dimType, Req.dims[I].instanceId)) {
        state_->attemptRejectedStale.fetchAdd(1);
        requestAttemptUnlock(state_);
        return 0;
      }
  }
  if (Coalesced || BudgetRejected) {
    // Retained waiters have no coarse inFlight claim: that claim must remain
    // available for another identity's T2. Compare only this function's chain.
    const uint32_t F = stripReqTier(Req.funcIndex);
    for (uint32_t Link = F < kEJitSharedMaxFuncIndex
                             ? state_->attemptFunctionHeads[F] : 0;
         Link;
         Link = state_->requestAttempts[Link - 1].nextForFunction) {
      const auto &A = state_->requestAttempts[Link - 1];
      const uint32_t Flags = A.flags.loadRelaxed();
      const bool Rejected =
          BudgetRejected &&
          (Flags & (EJitAttemptBudgetRejected | EJitAttemptCancelRequested)) ==
              EJitAttemptBudgetRejected &&
          decodeReqTier(Req.funcIndex) != kEJitTierPgoUse;
      const bool Pending =
          Coalesced &&
          (Flags & (EJitAttemptBorrowPending | EJitAttemptCancelRequested)) ==
              EJitAttemptBorrowPending;
      if ((!Rejected && !Pending) || !attemptIdentityMatchesLocked(A, Req) ||
          A.boundCount != Req.boundCount)
        continue;
      bool SameBounds = true;
      for (uint32_t I = 0; I < Req.boundCount; ++I) {
        bool Found = false;
        for (uint32_t J = 0; J < A.boundCount; ++J)
          if (A.boundPointers[J].argIndex == Req.boundPointers[I].argIndex &&
              A.boundPointers[J].rawPtr == Req.boundPointers[I].rawPtr &&
              A.boundPointers[J].size == Req.boundPointers[I].size)
            Found = true;
        SameBounds &= Found;
      }
      if (!SameBounds) continue;
      if (Rejected) {
        state_->candidateBudgetSuppressed.fetchAdd(1);
        *BudgetRejected = true;
      } else {
        state_->attemptCoalesced.fetchAdd(1);
        *Coalesced = true;
      }
      requestAttemptUnlock(state_);
      return 0;
    }
  }
  EJitSharedRequestAttempt *Free = nullptr;
  EJitSharedRequestAttempt *RejectedVictim = nullptr;
  if (state_->attemptLiveCount.loadRelaxed() < kEJitSharedRequestAttemptCapacity) {
    const uint32_t Start = state_->attemptFreeCursor.loadRelaxed();
    for (uint32_t I = 0; I < kEJitSharedRequestAttemptCapacity; ++I) {
      const uint32_t Index = (Start + I) % kEJitSharedRequestAttemptCapacity;
      if (!state_->requestAttempts[Index].token.loadRelaxed()) {
        if (state_->requestAttempts[Index].flags.loadRelaxed() &
            EJitAttemptBudgetRejected) {
          if (!RejectedVictim)
            RejectedVictim = &state_->requestAttempts[Index];
          continue;
        }
        Free = &state_->requestAttempts[Index];
        break;
      }
    }
    if (!Free)
      Free = RejectedVictim;
  }
  if (!Free) {
    state_->attemptRejectedFull.fetchAdd(1);
    requestAttemptUnlock(state_);
    return 0;
  }
  // Only admitted allocations consume a token, not busy/full-table misses.
  const uint64_t Last = state_->nextAttemptToken.loadRelaxed();
  if (Last == UINT64_MAX) {
    state_->attemptRejectedToken.fetchAdd(1);
    requestAttemptUnlock(state_);
    return 0;
  }
  const uint64_t Token = Last + 1;
  state_->nextAttemptToken.storeRelaxed(Token);
  if (EnqueuePeerCandidate &&
      dedupMark(Req.funcIndex, Token) != EJitDedupResult::Claimed) {
    requestAttemptUnlock(state_);
    return 0;
  }

  if (Free->flags.loadRelaxed() & EJitAttemptBudgetRejected) {
    clearBudgetRejectionLocked(state_, *Free);
    state_->candidateBudgetEvicted.fetchAdd(1);
  }
  state_->attemptFreeCursor.storeRelaxed(
      (static_cast<uint32_t>(Free - state_->requestAttempts) + 1) %
      kEJitSharedRequestAttemptCapacity);
  Free->generation.storeRelaxed(Req.generation);
  Free->funcIndex.storeRelaxed(stripReqTier(Req.funcIndex));
  uint32_t Flags = EJitAttemptBorrowPending | EJitAttemptPublicationPending |
                   EJitAttemptQueueOwned;
  if (SamplingPending)
    Flags |= EJitAttemptSamplingPending;
  Free->flags.storeRelaxed(Flags);
  Free->terminalReason.storeRelaxed(
      static_cast<uint32_t>(EJitRequestAttemptReason::None));
  Free->numDims = Req.numDims;
  Free->boundCount = Req.boundCount;
  Free->fallbackPtr = Req.fallbackPtr;
  const uint32_t F = stripReqTier(Req.funcIndex);
  if (F < kEJitSharedMaxFuncIndex) {
    Free->nextForFunction = state_->attemptFunctionHeads[F];
    state_->attemptFunctionHeads[F] =
        static_cast<uint32_t>(Free - state_->requestAttempts) + 1;
  }
  for (uint32_t I = 0; I < kEJitSharedMaxDims; ++I) {
    Free->dims[I] = I < Req.numDims ? Req.dims[I] : EJitDimPair{};
    Free->versions[I] = I < Req.numDims ? Req.versions[I] : 0;
  }
  for (uint32_t I = 0; I < kEJitMaxBoundPointers; ++I)
    Free->boundPointers[I] =
        I < Req.boundCount ? Req.boundPointers[I] : EJitBoundPtrDescriptor{};
  Free->token.storeRelease(Token);
  state_->attemptLiveCount.storeRelaxed(state_->attemptLiveCount.loadRelaxed() +
                                        1);
  state_->attemptHighWater.storeRelaxed(std::max(
      state_->attemptHighWater.loadRelaxed(), state_->attemptLiveCount.loadRelaxed()));
  if (EnqueuePeerCandidate) {
    // Commit the queue and the borrow as one operation. A full queue has no
    // reader or published slot to cancel, and needs no bucket writer lock.
    auto Queued = Req;
    Queued.attemptToken = Token;
    if (!queuePush(Queued)) {
      dedupClear(Req.funcIndex, Token);
      retireAttemptLocked(state_, *Free);
      requestAttemptUnlock(state_);
      EJIT_STAT_INC(state_->counters.queueFull);
      return 0;
    }
  }
  requestAttemptUnlock(state_);
  return Token;
}

bool EJitSharedTaskPool::parkRequestAdmission(uint64_t Token) {
  if (!Token) return false;
  requestAttemptLock(state_);
  auto *A = findAttemptLocked(state_, Token);
  if (!A || (A->flags.loadRelaxed() & EJitAttemptCancelRequested)) {
    requestAttemptUnlock(state_);
    return false;
  }
  const uint32_t Flags = A->flags.loadRelaxed();
  if (!(Flags & EJitAttemptWaitingAdmission))
    state_->admissionWaiting.storeRelaxed(state_->admissionWaiting.loadRelaxed() + 1);
  A->flags.storeRelaxed((Flags & ~(EJitAttemptCompileActive | EJitAttemptQueueOwned)) |
                       EJitAttemptWaitingAdmission);
  requestAttemptUnlock(state_);
  return true;
}

bool EJitSharedTaskPool::serviceDeferredAdmission() {
  if (!isOwner_ || !state_->admissionWaiting.loadAcquire() ||
      state_->pgoActiveFunctionCount.loadAcquire() >=
          state_->pgoMaxActiveFunctions.loadAcquire() ||
      (!state_->representativeSharingEnabled.loadAcquire() &&
       state_->enqueuePos.loadAcquire() - state_->dequeuePos.loadAcquire() >=
           kEJitSharedQueueSlots))
    return false;

  EJitCompileRequest Req{};
  requestAttemptLock(state_);
  // Bounded round-robin work per worker step. A hot function's other versions
  // cannot monopolize admission or hold the coarse claim needed by its T2.
  const uint32_t Budget = std::min(64u, kEJitSharedRequestAttemptCapacity);
  for (uint32_t I = 0; I < Budget; ++I) {
    const uint32_t Index = admissionScanCursor_;
    admissionScanCursor_ = (Index + 1) % kEJitSharedRequestAttemptCapacity;
    const auto &A = state_->requestAttempts[Index];
    const uint32_t Flags = A.flags.loadRelaxed();
    if ((Flags & (EJitAttemptWaitingAdmission | EJitAttemptCancelRequested)) !=
        EJitAttemptWaitingAdmission)
      continue;
    const uint32_t F = A.funcIndex.loadRelaxed();
    if (F >= kEJitSharedMaxFuncIndex || state_->inFlight[F].loadAcquire())
      continue;
    bool Sampling = false;
    for (const auto &Active : state_->pgoActiveFunctions)
      Sampling |= Active.loadAcquire() == F + 1;
    if (Sampling) continue;
    Req.funcIndex = encodeReqTier(F, kEJitTierInstrumented);
    Req.attemptToken = A.token.loadRelaxed();
    Req.generation = A.generation.loadRelaxed();
    Req.fallbackPtr = A.fallbackPtr;
    Req.numDims = A.numDims;
    for (uint32_t D = 0; D < Req.numDims; ++D) {
      Req.dims[D] = A.dims[D];
      Req.versions[D] = A.versions[D];
    }
    Req.boundCount = A.boundCount;
    for (uint32_t B = 0; B < Req.boundCount; ++B)
      Req.boundPointers[B] = A.boundPointers[B];
    break;
  }
  requestAttemptUnlock(state_);
  if (!Req.attemptToken) return false;
  if (Req.generation != state_->generation.loadAcquire() || !versionsCurrent(Req)) {
    cancelRequestAttempt(Req.attemptToken, EJitRequestAttemptReason::LifecycleChanged);
    return false;
  }
  if (dedupMark(Req.funcIndex, Req.attemptToken) != EJitDedupResult::Claimed)
    return false;
  bool NewlyAdmitted = false;
  if (!admitPgoFunction(stripReqTier(Req.funcIndex), NewlyAdmitted, Req.attemptToken)) {
    dedupClear(Req.funcIndex, Req.attemptToken);
    return false;
  }
  requestAttemptLock(state_);
  auto *A = findAttemptLocked(state_, Req.attemptToken);
  const bool Current = A &&
      (A->flags.loadRelaxed() & (EJitAttemptWaitingAdmission | EJitAttemptCancelRequested)) ==
          EJitAttemptWaitingAdmission &&
      Req.generation == state_->generation.loadAcquire() && versionsCurrent(Req);
  const bool Queued =
      Current &&
      (representativeEntryEnabled(Req.funcIndex) ? queueOwnerPgo(Req)
                                                          : queuePush(Req));
  if (Queued) {
    A->flags.storeRelaxed((A->flags.loadRelaxed() & ~EJitAttemptWaitingAdmission) |
                         EJitAttemptQueueOwned | EJitAttemptSamplingPending |
                         EJitAttemptPublicationPending);
    state_->admissionWaiting.storeRelaxed(state_->admissionWaiting.loadRelaxed() - 1);
    state_->admissionResumed.fetchAdd(1);
  }
  requestAttemptUnlock(state_);
  if (Queued) {
    EJIT_STAT_INC(state_->counters.asyncEnqueues);
    return true;
  }
  dedupClear(Req.funcIndex, Req.attemptToken);
  // Queue-full rollback retains the source and its waiter; it does not create
  // another attempt or require a future business call to trigger a retry.
  finishPgoFunction(stripReqTier(Req.funcIndex), false,
                    "deferred-admission-queue-retry", Req.attemptToken);
  if (!Current)
    cancelRequestAttempt(Req.attemptToken, EJitRequestAttemptReason::LifecycleChanged);
  else
    EJIT_STAT_INC(state_->counters.queueFull);
  return false;
}

bool EJitSharedTaskPool::markRequestAttemptQueued(uint64_t Token) {
  if (!Token)
    return true;
  requestAttemptLock(state_);
  EJitSharedRequestAttempt *A = findAttemptLocked(state_, Token);
  if (!A || (A->flags.loadRelaxed() & EJitAttemptCancelRequested)) {
    requestAttemptUnlock(state_);
    return false;
  }
  uint32_t Flags = A->flags.loadRelaxed();
  Flags &= ~EJitAttemptWaitingProfile;
  Flags |= EJitAttemptQueueOwned;
  A->flags.storeRelaxed(Flags);
  requestAttemptUnlock(state_);
  return true;
}

bool EJitSharedTaskPool::rejectCandidateBudget(uint64_t Token) {
  if (!state_ || !isOwner_ || !Token)
    return false;
  requestAttemptLock(state_);
  auto *A = findAttemptLocked(state_, Token);
  bool Current =
      A && !(A->flags.loadRelaxed() & EJitAttemptCancelRequested) &&
      A->generation.loadRelaxed() == state_->generation.loadAcquire();
  for (uint32_t I = 0; Current && I < A->numDims; ++I)
    Current = A->versions[I] ==
              instanceVersion(A->dims[I].dimType, A->dims[I].instanceId);
  if (Current) {
    A->flags.storeRelaxed(A->flags.loadRelaxed() | EJitAttemptBudgetRejected);
    A->terminalReason.storeRelaxed(
        static_cast<uint32_t>(EJitRequestAttemptReason::CandidateBudget));
  }
  requestAttemptUnlock(state_);
  return Current;
}

#ifdef EJIT_SRE_TASKPOOL_TESTING
bool EJitSharedTaskPool::clearCandidateBudgetRejections() {
  if (!state_ || !isOwner_)
    return false;
  requestAttemptLock(state_);
  if (state_->attemptLiveCount.loadRelaxed()) {
    requestAttemptUnlock(state_);
    return false;
  }
  for (auto &A : state_->requestAttempts)
    if (!A.token.loadRelaxed() &&
        (A.flags.loadRelaxed() & EJitAttemptBudgetRejected))
      clearBudgetRejectionLocked(state_, A);
  requestAttemptUnlock(state_);
  return true;
}
#endif

bool EJitSharedTaskPool::completeRequestBorrow(uint64_t Token) {
  if (!state_ || !Token) return false;
  requestAttemptLock(state_);
  EJitSharedRequestAttempt *A = findAttemptLocked(state_, Token);
  const bool Pending = A && (A->flags.loadRelaxed() & EJitAttemptBorrowPending);
  if (Pending) {
    A->flags.storeRelaxed(A->flags.loadRelaxed() & ~EJitAttemptBorrowPending);
    // Budget tombstones compare descriptor values but never dereference them.
    if (!(A->flags.loadRelaxed() & EJitAttemptBudgetRejected)) {
      A->boundCount = 0;
      for (auto &D : A->boundPointers)
        D = EJitBoundPtrDescriptor{};
    }
    maybeRetireAttemptLocked(state_, *A);
  }
  requestAttemptUnlock(state_);
  return Pending;
}

void EJitSharedTaskPool::finishCandidateClassification(uint64_t Token) {
  if (!state_ || !Token) return;
  requestAttemptLock(state_);
  if (auto *A = findAttemptLocked(state_, Token)) {
    uint32_t Flags = A->flags.loadRelaxed();
    Flags &= ~(EJitAttemptQueueOwned | EJitAttemptCompileActive |
               EJitAttemptPublicationPending | EJitAttemptSamplingPending |
               EJitAttemptWaitingProfile);
    if (Flags & EJitAttemptCancelRequested) Flags &= ~EJitAttemptBorrowPending;
    A->flags.storeRelaxed(Flags);
    maybeRetireAttemptLocked(state_, *A);
  }
  requestAttemptUnlock(state_);
}

EJitSharedTaskPool::BorrowScopeStatus EJitSharedTaskPool::instanceBorrowStatus(
    uint32_t Dim, uint32_t Inst, uint32_t Generation, uint32_t Version) const {
  if (!state_ || Dim >= kEJitSharedDimTypes || Inst >= kEJitSharedInstances ||
      !state_->requestAttemptsEnabled.loadAcquire()) return BorrowScopeStatus::Invalid;
  auto Current = [&] {
    return state_->generation.loadAcquire() == Generation &&
           state_->version[Dim][Inst].loadAcquire() == Version &&
           state_->enabled[Dim][Inst].loadAcquire() == 0;
  };
  requestAttemptLock(state_);
  if (!Current()) {
    requestAttemptUnlock(state_);
    return BorrowScopeStatus::Invalid;
  }
  bool Pending = false;
  for (const auto &A : state_->requestAttempts) {
    if (!A.token.loadRelaxed() ||
        !(A.flags.loadRelaxed() & (EJitAttemptBorrowPending | EJitAttemptCompileActive)))
      continue;
    for (uint32_t I = 0; I < A.numDims; ++I)
      if (A.dims[I].dimType == Dim && A.dims[I].instanceId == Inst) Pending = true;
  }
  const bool StillCurrent = Current();
  requestAttemptUnlock(state_);
  return !StillCurrent ? BorrowScopeStatus::Invalid : Pending ? BorrowScopeStatus::Pending
                                                            : BorrowScopeStatus::Complete;
}

bool EJitSharedTaskPool::beginRequestAttemptCompile(uint64_t Token) {
  if (!Token)
    return true;
  requestAttemptLock(state_);
  EJitSharedRequestAttempt *A = findAttemptLocked(state_, Token);
  if (!A) {
    EJIT_DIAG("shared worker compile drop: attempt=%llu no longer live",
              static_cast<unsigned long long>(Token));
    requestAttemptUnlock(state_);
    return false;
  }
  uint32_t Flags = A->flags.loadRelaxed() & ~EJitAttemptQueueOwned;
  if (Flags & EJitAttemptCancelRequested) {
    EJIT_DIAG("shared worker compile drop: attempt=%llu cancelled flags=0x%x",
              static_cast<unsigned long long>(Token), Flags);
    Flags &= ~EJitAttemptBorrowPending;
    A->flags.storeRelaxed(Flags);
    maybeRetireAttemptLocked(state_, *A);
    requestAttemptUnlock(state_);
    return false;
  }
  A->flags.storeRelaxed(Flags | EJitAttemptCompileActive);
  requestAttemptUnlock(state_);
  return true;
}

void EJitSharedTaskPool::endRequestAttemptCompile(uint64_t Token,
                                                  bool FinalRead) {
  if (!Token)
    return;
  requestAttemptLock(state_);
  if (EJitSharedRequestAttempt *A = findAttemptLocked(state_, Token)) {
    uint32_t Flags = A->flags.loadRelaxed() & ~EJitAttemptCompileActive;
    if (FinalRead || (Flags & EJitAttemptCancelRequested))
      Flags &= ~EJitAttemptBorrowPending;
    A->flags.storeRelaxed(Flags);
    maybeRetireAttemptLocked(state_, *A);
  }
  requestAttemptUnlock(state_);
}

void EJitSharedTaskPool::settleRequestAttemptSampling(
    uint64_t Token, EJitRequestAttemptReason Reason) {
  if (!Token)
    return;
  requestAttemptLock(state_);
  if (EJitSharedRequestAttempt *A = findAttemptLocked(state_, Token)) {
    uint32_t Flags = A->flags.loadRelaxed();
    Flags &= ~(EJitAttemptSamplingPending | EJitAttemptHoldsAdmission);
    A->flags.storeRelaxed(Flags);
    if (Reason != EJitRequestAttemptReason::None &&
        A->terminalReason.loadRelaxed() ==
            static_cast<uint32_t>(EJitRequestAttemptReason::None))
      A->terminalReason.storeRelaxed(static_cast<uint32_t>(Reason));
    maybeRetireAttemptLocked(state_, *A);
  }
  requestAttemptUnlock(state_);
}

void EJitSharedTaskPool::settleRequestAttemptPublication(
    uint64_t Token, bool Published, EJitRequestAttemptReason Reason) {
  if (!Token)
    return;
  requestAttemptLock(state_);
  if (EJitSharedRequestAttempt *A = findAttemptLocked(state_, Token)) {
    uint32_t Flags = A->flags.loadRelaxed();
    if (Published && (Flags & EJitAttemptCancelRequested)) {
      requestAttemptUnlock(state_);
      return;
    }
    Flags &= ~EJitAttemptPublicationPending;
    A->flags.storeRelaxed(Flags);
    A->terminalReason.storeRelaxed(static_cast<uint32_t>(Reason));
    maybeRetireAttemptLocked(state_, *A);
  }
  requestAttemptUnlock(state_);
}

void EJitSharedTaskPool::markRequestAttemptWaitingProfile(uint64_t Token) {
  if (!Token)
    return;
  requestAttemptLock(state_);
  if (EJitSharedRequestAttempt *A = findAttemptLocked(state_, Token)) {
    uint32_t Flags = A->flags.loadRelaxed();
    Flags &= ~(EJitAttemptQueueOwned | EJitAttemptCompileActive);
    Flags |= EJitAttemptWaitingProfile;
    A->flags.storeRelaxed(Flags);
  }
  requestAttemptUnlock(state_);
}

bool EJitSharedTaskPool::markRequestAttemptRepresentativeT1(
    const EJitCompileRequest &Req) {
  if (!state_ || !isOwner_ || !Req.attemptToken ||
      decodeReqTier(Req.funcIndex) != kEJitTierInstrumented)
    return false;
  requestAttemptLock(state_);
  EJitSharedRequestAttempt *Attempt =
      findAttemptLocked(state_, Req.attemptToken);
  const uint32_t Flags = Attempt ? Attempt->flags.loadRelaxed() : 0;
  const bool Live = Attempt && attemptIdentityMatchesLocked(*Attempt, Req) &&
                    (Flags & (EJitAttemptCompileActive |
                              EJitAttemptCancelRequested)) ==
                        EJitAttemptCompileActive;
  if (Live)
    Attempt->flags.storeRelaxed(Flags | EJitAttemptRepresentativeT1);
  requestAttemptUnlock(state_);
  return Live;
}

bool EJitSharedTaskPool::cancelRequestAttempt(uint64_t Token,
                                              EJitRequestAttemptReason Reason,
                                              uint64_t ExpectedDispatchCount) {
  if (!state_ || !Token)
    return false;
  EJitCompileRequest Identity{};
  requestAttemptLock(state_);
  EJitSharedRequestAttempt *A = findAttemptLocked(state_, Token);
  if (!A) {
    requestAttemptUnlock(state_);
    return false;
  }
  Identity.funcIndex = A->funcIndex.loadRelaxed();
  Identity.numDims = A->numDims;
  Identity.generation = A->generation.loadRelaxed();
  for (uint32_t I = 0; I < Identity.numDims; ++I) {
    Identity.dims[I] = A->dims[I];
    Identity.versions[I] = A->versions[I];
  }
  requestAttemptUnlock(state_);

  const uint64_t Key =
      hashIdentity(Identity.funcIndex, Identity.dims, Identity.numDims);
  EJitSharedCacheBucket &Bucket =
      state_->buckets[Key % kEJitSharedCacheBuckets];
  // Publication takes the same locks in this order. Whichever operation owns
  // the bucket first wins the commit decision: cancellation either marks the
  // attempt before publication, or retracts the exact slot just committed.
  bucketWrite(Bucket, /*pgoClearExclusive=*/true);
  bool HeldAdmission = false;
  uint32_t FuncIndex = 0;
  requestAttemptLock(state_);
  A = findAttemptLocked(state_, Token);
  if (!A) {
    requestAttemptUnlock(state_);
    bucketWriteRelease(Bucket);
    return false;
  }
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
  bucketObservationLock(Bucket);
#endif
  if (ExpectedDispatchCount != UINT64_MAX) {
    for (const auto &Slot : Bucket.slots) {
      if (Slot.state.loadRelaxed() !=
              static_cast<uint32_t>(EJitSharedSlotState::Ready) ||
          Slot.attemptToken != Token || Slot.generation != Identity.generation ||
          !Slot.representativeT1.loadRelaxed())
        continue;
      // A dispatch raced the worker's idle check. Do not retract a moving
      // sampling session (in particular one that just closed its quota).
      if (Slot.t1DispatchCount.loadRelaxed() != ExpectedDispatchCount) {
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
        bucketObservationUnlock(Bucket);
#endif
        requestAttemptUnlock(state_);
        bucketWriteRelease(Bucket);
        return false;
      }
      break;
    }
  }
  uint32_t Flags = A->flags.loadRelaxed();
  HeldAdmission = (Flags & EJitAttemptHoldsAdmission) != 0;
  FuncIndex = A->funcIndex.loadRelaxed();
  Flags |= EJitAttemptCancelRequested;
  Flags &= ~(EJitAttemptPublicationPending | EJitAttemptWaitingProfile);
  if (!HeldAdmission)
    Flags &= ~EJitAttemptSamplingPending;
  if ((Flags & (EJitAttemptQueueOwned | EJitAttemptCompileActive)) == 0)
    Flags &= ~EJitAttemptBorrowPending;
  A->flags.storeRelaxed(Flags);
  A->terminalReason.storeRelaxed(static_cast<uint32_t>(Reason));

  // Observation exclusion (v22): writeFlag alone no longer excludes a committed
  // admission (which takes the leaf observationLock without writeFlag), so the
  // identity/observation reset below must hold that same lock.
  for (EJitSharedCacheSlot &Slot : Bucket.slots) {
    if (Slot.state.loadRelaxed() !=
            static_cast<uint32_t>(EJitSharedSlotState::Ready) ||
        Slot.attemptToken != Token || Slot.generation != Identity.generation ||
        !slotIdentityMatches(Slot, Identity.funcIndex, Identity.dims,
                             Identity.numDims) ||
        !slotVersionsMatch(Slot, Identity.versions, Identity.numDims))
      continue;
    // The code pool retains physical ownership. In NO_RECLAIM this is required
    // for load-only readers; in the reclaiming build it also avoids freeing T1
    // profile storage while a cancelled Tier-2 compiler may still be reading.
    Slot.state.storeRelaxed(
        static_cast<uint32_t>(EJitSharedSlotState::Publishing));
    Slot.fnPtr.storeRelaxed(0);
    Slot.attemptToken = 0;
    Slot.identityHash = 0;
    Slot.executableCoreMask.storeRelaxed(0);
    Slot.state.storeRelease(static_cast<uint32_t>(EJitSharedSlotState::Empty));
    state_->dispatchEpoch.fetchAdd(1);
    break;
  }
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
  bucketObservationUnlock(Bucket);
#endif
  if (!HeldAdmission)
    maybeRetireAttemptLocked(state_, *A);
  requestAttemptUnlock(state_);
  bucketWriteRelease(Bucket);

  dedupClear(FuncIndex, Token);
  if (HeldAdmission)
    finishPgoFunction(FuncIndex, false, "request-cancelled", Token);
#ifdef EJIT_SRE_PGO_VALUE_PROFILE
  // The token is stored in shared collector state, so cancellation from a
  // peer core closes only its exact session without touching owner-private
  // driver maps. The owner services the bounded drain before slot reuse.
  ejitVpCancelAttempt(Token);
#endif
  return true;
}

void EJitSharedTaskPool::acknowledgeRequestAttemptQueueDrop(
    uint64_t Token, EJitRequestAttemptReason Reason) {
  if (!Token)
    return;
  requestAttemptLock(state_);
  if (EJitSharedRequestAttempt *A = findAttemptLocked(state_, Token)) {
    A->flags.storeRelaxed(A->flags.loadRelaxed() & ~EJitAttemptQueueOwned);
  }
  requestAttemptUnlock(state_);
  (void)cancelRequestAttempt(Token, Reason);
}

bool EJitSharedTaskPool::requestAttemptStatus(
    uint64_t Token, RequestAttemptSnapshot &Out, bool *Busy) const {
  Out = {};
  if (Busy)
    *Busy = false;
  if (!state_ || !Token)
    return false;
  if (Busy) {
    uint32_t Expected = 0;
    if (!state_->attemptLock.compareExchange(Expected, 1)) {
      *Busy = true;
      return false;
    }
  } else {
    requestAttemptLock(state_);
  }
  if (EJitSharedRequestAttempt *A = findAttemptLocked(state_, Token)) {
    Out.token = Token;
    Out.generation = A->generation.loadRelaxed();
    Out.funcIndex = A->funcIndex.loadRelaxed();
    Out.flags = A->flags.loadRelaxed();
    Out.terminalReason =
        static_cast<EJitRequestAttemptReason>(A->terminalReason.loadRelaxed());
    Out.live = true;
    requestAttemptUnlock(state_);
    return true;
  }
  for (const EJitSharedRequestAttemptHistory &H : state_->requestHistory)
    if (H.token.loadRelaxed() == Token) {
      Out.token = Token;
      Out.generation = H.generation.loadRelaxed();
      Out.funcIndex = H.funcIndex.loadRelaxed();
      Out.terminalReason =
          static_cast<EJitRequestAttemptReason>(H.terminalReason.loadRelaxed());
      Out.retained = true;
      requestAttemptUnlock(state_);
      return true;
    }
  requestAttemptUnlock(state_);
  return false;
}

uint32_t EJitSharedTaskPool::liveRequestAttemptCount() const {
  return state_ ? state_->attemptLiveCount.loadAcquire() : 0;
}

uint32_t EJitSharedTaskPool::retainedRequestAttemptCount() const {
  return state_ ? state_->attemptHistoryCount.loadAcquire() : 0;
}

bool EJitSharedTaskPool::requestAttemptCanPublish(uint64_t Token) const {
  if (!Token)
    return true;
  requestAttemptLock(state_);
  EJitSharedRequestAttempt *A = findAttemptLocked(state_, Token);
  const bool CanPublish =
      A && (A->flags.loadRelaxed() &
            (EJitAttemptCancelRequested | EJitAttemptPublicationPending)) ==
               EJitAttemptPublicationPending;
  requestAttemptUnlock(state_);
  return CanPublish;
}

void EJitSharedTaskPool::cancelAttemptsForInstance(uint32_t DimType,
                                                   uint32_t InstanceId) {
  if (!state_ || state_->requestAttemptsEnabled.loadAcquire() == 0)
    return;
  SmallVector<uint64_t, 16> Tokens;
  Tokens.resize(kEJitSharedRequestAttemptCapacity);
  uint32_t Count = 0;
  requestAttemptLock(state_);
  for (EJitSharedRequestAttempt &A : state_->requestAttempts) {
    const uint64_t Token = A.token.loadRelaxed();
    if (!Token) {
      if (A.flags.loadRelaxed() & EJitAttemptBudgetRejected)
        for (uint32_t I = 0; I < A.numDims; ++I)
          if (A.dims[I].dimType == DimType &&
              A.dims[I].instanceId == InstanceId) {
            clearBudgetRejectionLocked(state_, A);
            break;
          }
      continue;
    }
    for (uint32_t I = 0; I < A.numDims; ++I)
      if (A.dims[I].dimType == DimType && A.dims[I].instanceId == InstanceId) {
        // Retirement can race the cancellation below after releasing the lock.
        A.flags.storeRelaxed(A.flags.loadRelaxed() &
                             ~EJitAttemptBudgetRejected);
        Tokens[Count++] = Token;
        break;
      }
  }
  requestAttemptUnlock(state_);
  for (uint32_t I = 0; I < Count; ++I)
    (void)cancelRequestAttempt(Tokens[I],
                               EJitRequestAttemptReason::LifecycleChanged);
}

void EJitSharedTaskPool::cancelAllRequestAttempts(
    uint32_t Generation, EJitRequestAttemptReason Reason) {
  if (!state_ || state_->requestAttemptsEnabled.loadAcquire() == 0)
    return;
  SmallVector<uint64_t, 16> Tokens;
  Tokens.resize(kEJitSharedRequestAttemptCapacity);
  uint32_t Count = 0;
  requestAttemptLock(state_);
  for (EJitSharedRequestAttempt &A : state_->requestAttempts)
    if (A.token.loadRelaxed() != 0 && A.generation.loadRelaxed() == Generation)
      Tokens[Count++] = A.token.loadRelaxed();
  requestAttemptUnlock(state_);
  for (uint32_t I = 0; I < Count; ++I) {
    (void)cancelRequestAttempt(Tokens[I], Reason);
    if (Reason == EJitRequestAttemptReason::Shutdown)
      acknowledgeRequestAttemptQueueDrop(Tokens[I], Reason);
  }
}

//===----------------------------------------------------------------------===//
// MPSC queue helpers (Vyukov, §3.3) over the shared ring.
//===----------------------------------------------------------------------===//
EJitCompileOrGetStatus EJitSharedTaskPool::resumeRepresentativeWaiter(
    const EJitCompileRequest &Retained) {
  if (!state_ || !isOwner_ || !representativeWakeFn_ ||
      !state_->requestAttemptsEnabled.loadAcquire() ||
      state_->initState.loadAcquire() !=
          static_cast<uint32_t>(EJitSharedInitState::Ready))
    return EJitCompileOrGetStatus::OffMode;
  if (Retained.numDims > kEJitMaxRequestDims)
    return EJitCompileOrGetStatus::InvalidParam;
  EJitCompileRequest Wake{};
  if (!representativeWakeFn_(representativeWakeCtx_,
                            stripReqTier(Retained.funcIndex), Retained.dims,
                            Retained.numDims, Wake))
    return EJitCompileOrGetStatus::PgoAdmissionDeferred;
  requestAttemptLock(state_);
  auto *A = findAttemptLocked(state_, Retained.attemptToken);
  if (!A || !attemptIdentityMatchesLocked(*A, Retained) ||
      !attemptIdentityMatchesLocked(*A, Wake) ||
      decodeReqTier(Wake.funcIndex) != kEJitTierPgoUse) {
    requestAttemptUnlock(state_);
    return EJitCompileOrGetStatus::InvalidParam;
  }
  const uint32_t Flags = A->flags.loadRelaxed();
  if ((Flags & EJitAttemptCancelRequested) ||
      Retained.generation != state_->generation.loadAcquire() ||
      !versionsCurrent(Retained)) {
    requestAttemptUnlock(state_);
    return EJitCompileOrGetStatus::PgoAdmissionDeferred;
  }
  // Only a borrow-only classified waiter can be rearmed. A queued/active
  // request, sampler or pending publication must retain its current owner.
  if (Flags != EJitAttemptBorrowPending ||
      dedupMark(Retained.funcIndex, Retained.attemptToken) !=
          EJitDedupResult::Claimed) {
    requestAttemptUnlock(state_);
    return EJitCompileOrGetStatus::AlreadyPending;
  }
  auto Req = Retained;
  Req.boundCount = A->boundCount;
  for (uint32_t I = 0; I < Req.boundCount; ++I)
    Req.boundPointers[I] = A->boundPointers[I];
  Req.funcIndex = Wake.funcIndex;
  Req.t1DispatchCount = Wake.t1DispatchCount;
  Req.t1DispatchLimit = Wake.t1DispatchLimit;
  Req.t1QuotaEnd = Wake.t1QuotaEnd;
  A->flags.storeRelaxed(Flags | EJitAttemptQueueOwned |
                       EJitAttemptPublicationPending);
  if (!queuePush(Req)) {
    A->flags.storeRelaxed(Flags);
    dedupClear(Req.funcIndex, Req.attemptToken);
    requestAttemptUnlock(state_);
    EJIT_STAT_INC(state_->counters.queueFull);
    return EJitCompileOrGetStatus::QueueFullFallback;
  }
  state_->attemptResumed.fetchAdd(1);
  requestAttemptUnlock(state_);
  EJIT_STAT_INC(state_->counters.asyncEnqueues);
  return EJitCompileOrGetStatus::EnqueuedPending;
}

EJitCompileOrGetStatus EJitSharedTaskPool::enqueueRepresentativeWake(
    EJitCompileRequest &Req) {
  if (state_->requestAttemptsEnabled.loadAcquire()) {
    // A waiting member owns a real final-read/publication attempt, without a
    // personal sampling event. Deactivation can now cancel queued/active reads.
    Req.attemptToken = beginRequestAttempt(Req, /*SamplingPending=*/false);
    if (!Req.attemptToken) return EJitCompileOrGetStatus::QueueFullFallback;
  }
  const uint64_t Claim = Req.attemptToken ? Req.attemptToken : Req.generation;
  if (dedupMark(Req.funcIndex, Claim) != EJitDedupResult::Claimed) {
    acknowledgeRequestAttemptQueueDrop(Req.attemptToken, EJitRequestAttemptReason::Cancelled);
    return EJitCompileOrGetStatus::AlreadyPending;
  }
  if (queuePush(Req)) {
    EJIT_STAT_INC(state_->counters.asyncEnqueues);
    return EJitCompileOrGetStatus::EnqueuedPending;
  }
  dedupClear(Req.funcIndex, Claim);
  acknowledgeRequestAttemptQueueDrop(Req.attemptToken, EJitRequestAttemptReason::QueueFailure);
  EJIT_STAT_INC(state_->counters.queueFull);
  return EJitCompileOrGetStatus::QueueFullFallback;
}

bool EJitSharedTaskPool::queueOwnerPgo(const EJitCompileRequest &Req) {
  if (!isOwner_ || ownerPgoReady_.size() >= kEJitSharedMaxConcurrentProfiles)
    return false;
#ifdef EJIT_SRE_TASKPOOL_TESTING
  uint32_t FailOwner = 1;
  if (failOwnerPgoPush_.compareExchange(FailOwner, 0))
    return false;
  if (decodeReqTier(Req.funcIndex) == kEJitTierPgoUse) {
    uint32_t Armed = 1;
    if (failTier2QueuePush_.compareExchange(Armed, 0))
      return false;
  }
#endif
  ownerPgoReady_.push_back(Req);
  ownerPgoReadyCount_.storeRelease(ownerPgoReady_.size());
  return true;
}

bool EJitSharedTaskPool::queuePush(const EJitCompileRequest &req) {
#ifdef EJIT_SRE_TASKPOOL_TESTING
  if (decodeReqTier(req.funcIndex) == kEJitTierPgoUse) {
    uint32_t Armed = 1;
    if (failTier2QueuePush_.compareExchange(Armed, 0))
      return false; // exercise the production queue-full rollback/retry path
  }
#endif
  constexpr uint32_t mask = kEJitSharedQueueSlots - 1;
  uint32_t pos = state_->enqueuePos.loadRelaxed();
  EJitSharedQueueCell *cell;
  for (;;) {
    cell = &state_->ring[pos & mask];
    uint32_t seq = cell->sequence.loadAcquire();
    int32_t dif = static_cast<int32_t>(seq) - static_cast<int32_t>(pos);
    if (dif == 0) {
      if (state_->enqueuePos.compareExchange(pos, pos + 1))
        break;
    } else if (dif < 0) {
      return false; // full
    } else {
      pos = state_->enqueuePos.loadRelaxed();
    }
  }
  cell->data = req;
  cell->sequence.storeRelease(pos + 1);
  return true;
}

bool EJitSharedTaskPool::queuePop(EJitCompileRequest &out) {
  constexpr uint32_t mask = kEJitSharedQueueSlots - 1;
  uint32_t pos = state_->dequeuePos.loadRelaxed();
  EJitSharedQueueCell *cell;
  for (;;) {
    cell = &state_->ring[pos & mask];
    uint32_t seq = cell->sequence.loadAcquire();
    int32_t dif = static_cast<int32_t>(seq) - static_cast<int32_t>(pos + 1);
    if (dif == 0) {
      if (state_->dequeuePos.compareExchange(pos, pos + 1))
        break;
    } else if (dif < 0) {
      return false; // empty
    } else {
      pos = state_->dequeuePos.loadRelaxed();
    }
  }
  out = cell->data;
  cell->sequence.storeRelease(pos + mask + 1);
  return true;
}

//===----------------------------------------------------------------------===//
// Shared POD result cache (§4.1, re-expressed without std::unordered_map).
//===----------------------------------------------------------------------===//
uint64_t EJitSharedTaskPool::hashIdentity(uint32_t funcIndex,
                                          const EJitDimPair *dims,
                                          uint32_t numDims) const {
  uint64_t key = static_cast<uint64_t>(funcIndex);
  for (uint32_t i = 0; i < numDims; ++i) {
    key ^= (static_cast<uint64_t>(dims[i].dimType) << 32) |
           static_cast<uint64_t>(dims[i].instanceId);
    key *= 0x9e3779b97f4a7c15ULL;
  }
  return key;
}

bool EJitSharedTaskPool::isPublishedTier2(uint32_t funcIndex, void *fnPtr,
                                          const EJitDimPair *dims,
                                          uint32_t numDims) {
  if (!state_ || !fnPtr || numDims > kEJitSharedMaxDims)
    return false;

  const uint64_t key = hashIdentity(funcIndex, dims, numDims);
  const uint32_t bucket = static_cast<uint32_t>(key % kEJitSharedCacheBuckets);
  EJitSharedCacheBucket &B = state_->buckets[bucket];

  auto matchesTier2 = [&]() {
    const uint32_t curGen = state_->generation.loadAcquire();
    for (uint32_t s = 0; s < kEJitSharedCacheSlots; ++s) {
      EJitSharedCacheSlot &Slot = B.slots[s];
      if (Slot.identityHash != key)
        continue;
      if (Slot.state.loadAcquire() !=
          static_cast<uint32_t>(EJitSharedSlotState::Ready))
        continue;
      if (Slot.generation != curGen ||
          !slotIdentityMatches(Slot, funcIndex, dims, numDims))
        continue;
      for (uint32_t i = 0; i < numDims; ++i)
        if (Slot.versions[i] !=
            instanceVersion(dims[i].dimType, dims[i].instanceId))
          return false;
      return Slot.tier.loadRelaxed() >= kEJitTierPgoUse &&
             reinterpret_cast<void *>(Slot.fnPtr.loadAcquire()) == fnPtr;
    }
    return false;
  };

#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
  for (uint32_t attempt = 0; attempt < 4; ++attempt) {
    uint32_t seq0;
    if (!bucketSeqBegin(B, seq0)) {
      cpuRelax();
      continue;
    }
    const bool match = matchesTier2();
    if (bucketSeqStable(B, seq0))
      return match;
    cpuRelax();
  }
  return false;
#else
  if (!bucketTryRead(B))
    return false;
  const bool match = matchesTier2();
  bucketReadRelease(B);
  return match;
#endif
}

// The variable-dimension dispatch path benefits from an out-of-line scan;
// fixed callers inline the same body to fold the dimension loops.
LLVM_ATTRIBUTE_NOINLINE EJitSharedTaskPool::SharedLookup
EJitSharedTaskPool::cacheLookupDynamic(uint32_t funcIndex,
                                       const EJitDimPair *dims,
                                       uint32_t numDims) {
  return cacheLookup(funcIndex, dims, numDims);
}

LLVM_ATTRIBUTE_ALWAYS_INLINE EJitSharedTaskPool::SharedLookup
EJitSharedTaskPool::cacheLookup(uint32_t funcIndex, const EJitDimPair *dims,
                                uint32_t numDims) {
  SharedLookup R;
  if (numDims > 4)
    return R;
  uint64_t key = hashIdentity(funcIndex, dims, numDims);
  uint32_t bucket = static_cast<uint32_t>(key % kEJitSharedCacheBuckets);
  EJitSharedCacheBucket &B = state_->buckets[bucket];
  if (!bucketTryRead(B)) {
    R.lookupContended = true;
    return R;
  }

  uint32_t curGen = state_->generation.loadAcquire();
  for (uint32_t s = 0; s < kEJitSharedCacheSlots; ++s) {
    EJitSharedCacheSlot &Slot = B.slots[s];
    if (Slot.identityHash != key)
      continue; // plain-load fast reject before the acquiring state load.
    if (Slot.state.loadAcquire() !=
        static_cast<uint32_t>(EJitSharedSlotState::Ready))
      continue;
    if (Slot.generation != curGen) // stale across an owner re-init: ignore.
      continue;
    if (!slotIdentityMatches(Slot, funcIndex, dims, numDims))
      continue;
    bool versionsOk = true;
    for (uint32_t i = 0; i < numDims; ++i)
      if (Slot.versions[i] !=
          instanceVersion(dims[i].dimType, dims[i].instanceId)) {
        versionsOk = false;
        break;
      }
    if (!versionsOk)
      break; // identity matched but stale → miss, token off.
    // Identity + versions match: resolve the fnPtr gate (owner/memoized fast
    // return, clean reject, or cold peer preparation). Terminal — a bucket
    // holds at most one slot per identity.
    return resolveMatchedSlot(B, bucket, s);
  }

  bucketReadRelease(B);
  return R;
}

#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
//===----------------------------------------------------------------------===//
// Load-only seqlock cache lookup (NO_RECLAIM build only). Same result as
// cacheLookup() but with ZERO per-hit RMW on the shared bucket line: the reader
// never touches bucket.readers. Consistency is a seqlock over bucket.publishSeq
// (snapshot before the scan, re-check after resolving). If a publish raced the
// read, retry a bounded number of times, then report contention to the caller.
// Memory-safe ONLY because a published fnPtr is never freed in this
// build, so a returned pointer that holds no read token can never dangle.
//===----------------------------------------------------------------------===//
LLVM_ATTRIBUTE_ALWAYS_INLINE EJitSharedTaskPool::SharedLookup
EJitSharedTaskPool::cacheLookupSeq(uint32_t funcIndex, const EJitDimPair *dims,
                                   uint32_t numDims) {
  SharedLookup R;
  if (numDims > 4)
    return R;
  uint64_t key = hashIdentity(funcIndex, dims, numDims);
  uint32_t bucket = static_cast<uint32_t>(key % kEJitSharedCacheBuckets);
  EJitSharedCacheBucket &B = state_->buckets[bucket];
  // A core-private hint, never a cached code pointer or a quota. An alias,
  // invalidation or publish still passes the complete slot/epoch checks.
  static uint32_t SamplingSlots[kEJitL0Slots] = {};
  auto &Hint = SamplingSlots[((key >> 32) ^ funcIndex) & (kEJitL0Slots - 1)];
  const uint32_t Preferred = __atomic_load_n(&Hint, __ATOMIC_RELAXED);
  for (uint32_t attempt = 0; attempt < 4; ++attempt) {
    uint32_t seq0;
    if (!bucketSeqBegin(B, seq0)) { // publish in progress -> retry
      cpuRelax();
      continue;
    }
    uint32_t curGen = state_->generation.loadAcquire();
    SharedLookup hit;
    for (uint32_t pos = 0; pos < kEJitSharedCacheSlots; ++pos) {
      // Move the hinted slot to the front, visit every other slot once.
      uint32_t s = pos == 0 ? Preferred : (pos <= Preferred ? pos - 1 : pos);
      EJitSharedCacheSlot &Slot = B.slots[s];
      if (Slot.identityHash != key)
        continue; // plain-load fast reject before the acquiring state load.
      if (Slot.state.loadAcquire() !=
          static_cast<uint32_t>(EJitSharedSlotState::Ready))
        continue;
      if (Slot.generation != curGen)
        continue;
      if (!slotIdentityMatches(Slot, funcIndex, dims, numDims))
        continue;
      bool versionsOk = true;
      for (uint32_t i = 0; i < numDims; ++i)
        if (Slot.versions[i] !=
            instanceVersion(dims[i].dimType, dims[i].instanceId)) {
          versionsOk = false;
          break;
        }
      if (!versionsOk)
        break; // identity matched but stale -> clean miss
      hit = resolveMatchedSlot(B, bucket, s);
      if (hit.fnPtr && Slot.tier.loadRelaxed() == kEJitTierInstrumented) {
        hit.sampling = true;
        if (s != Preferred)
          __atomic_store_n(&Hint, s, __ATOMIC_RELAXED);
      }
      break;
    }
    // Validate that the scan + resolve observed a single stable publish epoch.
    // A cold peer preparation (coldPrepared) re-validates itself and may
    // legally span a publish, so it is exempt from the outer seq re-check.
    fireSeqlockRetryHook(bucket);
    // A scan that saw no Ready slot must also be stable: a publisher may
    // temporarily hide the slot while replacing its Tier-1 with Tier-2.
    if (!hit.coldPrepared && !bucketSeqStable(B, seq0)) {
      cpuRelax();
      continue; // publish raced the read -> retry
    }
    commitLegacyHit(hit);
    return hit; // validated hit (noTokenHit) or clean miss
  }
  R.lookupContended = true;
  return R;
}

#endif // EJIT_SRE_TASKPOOL_NO_RECLAIM

// An eligible T1 call either takes a sample or stays on AOT. The phase is
// independent of the 64-grant quota, and must never gate a closed-quota retry.
// Observed grants and NO_RECLAIM legacy commits already hold observationLock.
// Only the legacy read-token path needs CAS across simultaneous readers.
static bool takeSampleTurn(EJitSharedCacheSlot &Slot, uint32_t Interval,
                           bool Exclusive) {
  uint8_t Remaining = Slot.t1SkipRemaining.loadRelaxed();
  for (;;) {
    if (Interval <= 1 && !Remaining)
      return true;
    const bool Sample = !Remaining || Remaining >= Interval;
    const uint8_t Next = Sample ? uint8_t(Interval - 1) : uint8_t(Remaining - 1);
    if (Exclusive) {
      Slot.t1SkipRemaining.storeRelaxed(Next);
      return Sample;
    }
    if (Slot.t1SkipRemaining.compareExchange(Remaining, Next))
      return Sample;
  }
}

//===----------------------------------------------------------------------===//
// Shared slot resolution: applied once a slot's identity + versions have
// matched, under a bucket read lock or a seqlock snapshot. The owner and any core
// that already memoized execute permission return the hit here with the read
// token held; a core that may not legally read the cross-core pointer gets a
// clean readyButNotShareable fallback; the rare non-owner first touch is
// delegated to the out-of-line peerPrepareSlot().
//===----------------------------------------------------------------------===//
EJitSharedTaskPool::SharedLookup
EJitSharedTaskPool::resolveMatchedSlot(EJitSharedCacheBucket &B,
                                       uint32_t bucket, uint32_t slotIndex) {
  SharedLookup R;
  EJitSharedCacheSlot &Slot = B.slots[slotIndex];

  // PGO (§6): every identity-matched hit increments the slot's hitCount.
  // The hit that crosses tier2Threshold_ arms a one-shot Tier-2 recompile.
  // We count all identity hits — even those rejected for shareability —
  // because the function IS being called; the PGO counter is a hotness
  // proxy, not an execution-completed count.
  // A slot already at Tier-2 (PGOUse) is never re-armed — Tier-2 code does
  // not need another Tier-2 compile (§4 repeat-trigger).
  if (state_->pgoEnabled.loadAcquire()) {
    uint8_t slotTier = Slot.tier.loadRelaxed();
    if (slotTier < kEJitTierPgoUse) {
      uint32_t threshold = state_->tier2Threshold.loadAcquire();
      // Experimental sharing contract (v21): when this published Tier-1 slot
      // carries an observed-dispatch quota, the admission boundary is the real
      // granted-dispatch count, committed at the single granted-return point
      // (classifyHit). hitCount keeps its legacy identity-hit/hotness meaning
      // and no longer decides the boundary in this mode. Rejected lookups (no
      // shareable pointer, failed peer preparation, seqlock retry) therefore
      // consume no quota.
      if (captureT1Observation(Slot, R)) {
        // Legacy hotness/stats: unchanged raw identity-hit semantics, capped
        // at the configured threshold exactly like the legacy path.
        uint64_t observed = Slot.hitCount.loadRelaxed();
        while (observed < threshold &&
               !Slot.hitCount.compareExchange(observed, observed + 1)) {
        }
        if (R.t1DispatchCount >= R.t1DispatchLimit) {
          // The observed quota is already closed: grant no Tier-1 dispatch and
          // keep the Tier-2 retry armed (a previous enqueue may have lost to
          // queue pressure). The slot and Tier-1 code stay intact because the
          // profile snapshot still reads their counter storage.
          R.t1Observation = false;
          R.slot = &Slot;
          R.tier2Arm = !R.representativeT1 ||
                       !state_->representativeSharingEnabled.loadAcquire();
          R.tier2BucketIndex = bucket;
          R.tier2SlotIndex = slotIndex;
          R.tier2AttemptToken = Slot.attemptToken;
#ifndef EJIT_SRE_TASKPOOL_NO_RECLAIM
          bucketReadRelease(B);
#endif
          R.pgoSamplingComplete = true;
          return R;
        }
        // Admission is still open. Hand the exact publish identity and the
        // frozen observation to the committed-return point; only that point may
        // grant the dispatch, freeze the boundary, or claim Tier-2.
        R.tier2BucketIndex = bucket;
        R.tier2SlotIndex = slotIndex;
        R.tier2AttemptToken = Slot.attemptToken;
      } else {
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
        // The load-only reader has not yet passed its outer publishSeq check.
        // Defer the legacy hitCount/quota charge until cacheLookupSeq accepts
        // this snapshot; a racing publish must discard the whole resolve.
        R.slot = &Slot;
        R.tier2BucketIndex = bucket;
        R.tier2SlotIndex = slotIndex;
        R.tier2AttemptToken = Slot.attemptToken;
        R.legacyBucketIndex = bucket;
        R.legacySlotIndex = slotIndex;
        R.legacySlotAttemptToken = Slot.attemptToken;
        R.legacySlotGeneration = Slot.generation;
        R.legacySlotIdentityHash = Slot.identityHash;
        R.legacySlotFnPtr =
            reinterpret_cast<void *>(Slot.fnPtr.loadAcquire());
        R.legacySlotTier = Slot.tier.loadRelaxed();
        // Once a prior accepted legacy hit has closed the capped counter, keep
        // the old terminal AOT/re-arm behavior. This avoids another peer
        // preparation attempt and lets the next lookup enqueue the exact
        // slot's Tier-2 request after the failed-preparation retry path.
        if (slotTier == kEJitTierInstrumented && threshold &&
            Slot.hitCount.loadRelaxed() >= threshold) {
          R.tier2Arm = true;
          R.pgoSamplingComplete = true;
          return R;
        }
        R.legacyHitCountPending = true;
#else
        uint64_t sampleIndex = 0;
        if (slotTier == kEJitTierInstrumented && threshold) {
          // Cap Tier-1 execution at the requested number of root samples. A
          // plain fetchAdd lets peer cores overshoot, and continuing to dispatch
          // Tier-1 while a large Tier-2 waits/compiles keeps every instrumented
          // function in that module doing atomic counter updates for no benefit.
          uint64_t observed = Slot.hitCount.loadRelaxed();
          if (observed < threshold &&
              !takeSampleTurn(Slot, state_->pgoSampleInterval.loadAcquire(),
                              /*Exclusive=*/false)) {
            bucketReadRelease(B);
            R.pgoSamplingSkipped = true;
            return R;
          }
          while (observed < threshold &&
                 !Slot.hitCount.compareExchange(observed, observed + 1)) {
          }
          if (observed >= threshold) {
            // Retry the enqueue on every saturated lookup if a previous attempt
            // lost to queue pressure. dedupMark makes the normal pending case a
            // cheap no-op. The slot and Tier-1 code remain intact because Tier-2
            // profile synthesis still reads their counter storage.
            R.slot = &Slot;
            R.tier2Arm = true;
            R.tier2BucketIndex = bucket;
            R.tier2SlotIndex = slotIndex;
            R.tier2AttemptToken = Slot.attemptToken;
#ifndef EJIT_SRE_TASKPOOL_NO_RECLAIM
            bucketReadRelease(B);
#endif
            R.pgoSamplingComplete = true;
            return R;
          }
          sampleIndex = observed + 1;
        } else {
          sampleIndex = Slot.hitCount.fetchAdd(1) + 1;
        }
        // >= (not ==): if the enqueue fails (queue full / already pending),
        // the next hit can still arm — a transient failure is not fatal (§7).
        if (threshold && sampleIndex >= threshold) {
          // Preserve the fixed slot address even when this producer cannot read
          // the cross-core code pointer. tryCacheHit() performs the deferred
          // enqueue after lookup so a bound call can attach its descriptors.
          R.slot = &Slot;
          R.tier2Arm = true;
          R.tier2BucketIndex = bucket;
          R.tier2SlotIndex = slotIndex;
          R.tier2AttemptToken = Slot.attemptToken;
          if (slotTier == kEJitTierInstrumented && sampleIndex == threshold)
            EJIT_DIAG("PGO sampling complete func=%u: %llu/%u; routing AOT "
                      "until Tier-2 publish",
                      Slot.funcIndex,
                      static_cast<unsigned long long>(sampleIndex), threshold);
        }
#endif
      }
    }
  }

  // fnPtr cross-core gate (§11 prerequisites): a non-owner core may read the
  // pointer only when code sharing is platform-validated (same VA, sealed,
  // I/D-cache coherent). Otherwise CLEAN-REJECT — never hand back a pointer
  // this core may not legally execute.
  uint32_t self = EJitCoreId::current();
  // ownerCoreId is immutable for the lifetime of a Ready pool: written exactly
  // once before initState is published Ready (release, "publish last"), and
  // every hit already observed initState==Ready via the acquire Ready-check at
  // entry - which makes that write visible here. It never changes during Ready,
  // so there is no concurrent write to order against; a relaxed re-load
  // suffices. The slot's state/fnPtr acquire loads still gate code publication
  // independently below.
  uint32_t owner = state_->ownerCoreId.loadRelaxed();
  // codeSharingEnabled's value is fixed at compile time by
  // EJIT_SRE_SHARED_CODE_POINTERS, so avoid a shared acquire load on every hit.
#if defined(EJIT_SRE_SHARED_CODE_POINTERS)
  constexpr bool mayReadPtr = true;
#else
  bool mayReadPtr = (self == owner);
#endif
  if (!mayReadPtr) {
    bucketReadRelease(B);
    R.readyButNotShareable = true;
    return R;
  }
  void *fn = reinterpret_cast<void *>(Slot.fnPtr.loadAcquire());
  if (!fn) {
    bucketReadRelease(B);
    return R; // identity matched but no pointer yet → miss.
  }

  // The owner already has execute permission (it sealed the code before
  // publishing). Return directly while holding the read token.
  if (self == owner) {
    R.fnPtr = fn;
    R.slot = &Slot;
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
    R.noTokenHit = true;
    R.bucketIndex = kEJitSharedCacheBuckets; // sentinel -> releaseRead no-op
#else
    R.bucketIndex = bucket;
    R.hasReadToken = true;
#endif
    return R;
  }

  // Non-owner: execute permission is a per-core property on the target. If this
  // core has already prepared THIS slot's code (memoized bit), return
  // immediately under the read lock — no platform call.
  const bool CanMemoize = self < kEJitSharedMaxMemoCores;
  const uint64_t CoreBit = CanMemoize ? (uint64_t{1} << self) : uint64_t{0};
  if (CanMemoize && (Slot.executableCoreMask.loadAcquire() & CoreBit) != 0) {
    R.fnPtr = fn;
    R.slot = &Slot;
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
    R.noTokenHit = true;
    R.bucketIndex = kEJitSharedCacheBuckets; // sentinel -> releaseRead no-op
#else
    R.bucketIndex = bucket;
    R.hasReadToken = true;
#endif
    return R;
  }

  // Cold: this core has never prepared this code. Preserve the Tier-2 signal
  // across the out-of-line execute-permission preparation; the producer may
  // need to attach bound descriptors before enqueueing the recompile.
  // peerPrepareSlot() re-validates the slot under the build's bucket exclusion
  // and fills the exact publish coordinates into the lookup it returns, so the
  // deferred claim (including the final observed admission) survives this path
  // unchanged.
  SharedLookup Prepared = peerPrepareSlot(B, bucket, slotIndex);
  // R2R-01: only a real prepared hit may carry the deferred arm. A failed
  // preparation returns a clean fallback with the DEFAULT coordinates (bucket
  // 0 / slot 0); propagating tier2Arm there would claim an unrelated Ready
  // entry in bucket 0 on a documented failure path (legacy attempts-OFF). The
  // saturated legacy lookup re-arms on its next identity hit, so dropping this
  // one signal loses no retry, and no quota is consumed.
  const bool PreparedHit =
      Prepared.fnPtr != nullptr &&
      Prepared.tier2BucketIndex < kEJitSharedCacheBuckets &&
      Prepared.tier2SlotIndex < kEJitSharedCacheSlots;
  Prepared.tier2Arm = R.tier2Arm && PreparedHit;
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
  // A successful cold preparation already carries its validated slot in
  // Prepared. Keep the deferred legacy charge attached to the result even
  // when preparation fails: legacy identity hotness still advances, but the
  // failed result must drop any Tier-2 arm (the next identity hit will re-arm
  // against the exact slot, R2R-01).
  if (R.legacyHitCountPending) {
    Prepared.slot = R.slot;
    Prepared.legacyHitCountPending = true;
    Prepared.legacyBucketIndex = R.legacyBucketIndex;
    Prepared.legacySlotIndex = R.legacySlotIndex;
    Prepared.legacySlotAttemptToken = R.legacySlotAttemptToken;
    Prepared.legacySlotGeneration = R.legacySlotGeneration;
    Prepared.legacySlotIdentityHash = R.legacySlotIdentityHash;
    Prepared.legacySlotFnPtr = R.legacySlotFnPtr;
    Prepared.legacySlotTier = R.legacySlotTier;
  }
#endif
  return Prepared;
}

#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
void EJitSharedTaskPool::commitLegacyHit(SharedLookup &Hit) {
  if (!Hit.legacyHitCountPending || !Hit.slot)
    return;
  Hit.legacyHitCountPending = false;
  EJitSharedCacheSlot &Slot = *Hit.slot;
  const bool FailedPeerPreparation = Hit.readyButNotShareable && !Hit.fnPtr;
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
  // The cold peer path deliberately skips the outer publishSeq check after it
  // revalidates its pointer.  A writer can therefore publish a replacement
  // between that revalidation and this deferred legacy charge.  Serialize the
  // identity check with cachePublish()/cacheDropPending()/cancelAttempt() so a
  // stale lookup cannot be returned as another Tier-1 grant or charge the
  // replacement slot's counter.
  EJitSharedCacheBucket *ObservationBucket = nullptr;
  if (Hit.legacyBucketIndex < kEJitSharedCacheBuckets &&
      Hit.legacySlotIndex < kEJitSharedCacheSlots &&
      Hit.slot == &state_->buckets[Hit.legacyBucketIndex]
                       .slots[Hit.legacySlotIndex]) {
    ObservationBucket = &state_->buckets[Hit.legacyBucketIndex];
    bucketObservationLock(*ObservationBucket);
  }
  auto unlockObservation = [&] {
    if (ObservationBucket)
      bucketObservationUnlock(*ObservationBucket);
  };
  const bool IdentityMatches =
      ObservationBucket &&
      Slot.state.loadAcquire() ==
          static_cast<uint32_t>(EJitSharedSlotState::Ready) &&
      Slot.generation == Hit.legacySlotGeneration &&
      Slot.attemptToken == Hit.legacySlotAttemptToken &&
      Slot.identityHash == Hit.legacySlotIdentityHash &&
      reinterpret_cast<void *>(Slot.fnPtr.loadAcquire()) ==
          Hit.legacySlotFnPtr &&
      Slot.tier.loadRelaxed() == Hit.legacySlotTier;
  if (!IdentityMatches) {
    // The old pointer is retained in NO_RECLAIM, but its publish identity is no
    // longer current.  Fail closed as an AOT/AlreadyPending terminal and drop
    // every deferred arm so no replacement slot can be charged or enqueued.
    Hit.fnPtr = nullptr;
    Hit.noTokenHit = false;
    Hit.hasReadToken = false;
    Hit.bucketIndex = kEJitSharedCacheBuckets;
    Hit.slot = nullptr;
    Hit.tier2Arm = false;
    Hit.tier2BucketIndex = 0;
    Hit.tier2SlotIndex = 0;
    Hit.tier2AttemptToken = 0;
    Hit.pgoSamplingComplete = true;
    unlockObservation();
    return;
  }
#endif
  if (!state_->pgoEnabled.loadAcquire() ||
      Slot.tier.loadRelaxed() >= kEJitTierPgoUse) {
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
    unlockObservation();
#endif
    return;
  }

  const uint32_t threshold = state_->tier2Threshold.loadAcquire();
  uint64_t sampleIndex = 0;
  if (Slot.tier.loadRelaxed() == kEJitTierInstrumented && threshold) {
    // Charge only after the seqlock reader accepted its snapshot. The CAS is
    // still capped, so concurrent legacy readers cannot overshoot the quota.
    uint64_t observed = Slot.hitCount.loadRelaxed();
    const uint32_t Interval = state_->pgoSampleInterval.loadAcquire();
    if (FailedPeerPreparation && Interval > 1) {
      unlockObservation();
      return;
    }
    if (observed < threshold && Hit.fnPtr &&
        !takeSampleTurn(Slot, Interval, /*Exclusive=*/true)) {
      Hit.fnPtr = nullptr;
      Hit.noTokenHit = false;
      Hit.pgoSamplingSkipped = true;
      unlockObservation();
      return;
    }
    while (observed < threshold &&
           !Slot.hitCount.compareExchange(observed, observed + 1)) {
    }
    if (observed >= threshold) {
      if (!FailedPeerPreparation) {
        Hit.tier2Arm = true;
        Hit.tier2AttemptToken = Slot.attemptToken;
        Hit.pgoSamplingComplete = true;
      }
      // resolveMatchedSlot() used to return before the fnPtr gate when the
      // legacy quota was already closed. Mirror that terminal AOT result here
      // so a post-seqlock commit cannot hand back one extra Tier-1 dispatch.
      if (!FailedPeerPreparation) {
        Hit.fnPtr = nullptr;
        Hit.noTokenHit = false;
        Hit.bucketIndex = kEJitSharedCacheBuckets;
      }
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
      unlockObservation();
#endif
      return;
    }
    sampleIndex = observed + 1;
  } else {
    sampleIndex = Slot.hitCount.fetchAdd(1) + 1;
  }

  if (threshold && sampleIndex >= threshold && !FailedPeerPreparation) {
    Hit.tier2Arm = true;
    Hit.tier2AttemptToken = Slot.attemptToken;
    if (Slot.tier.loadRelaxed() == kEJitTierInstrumented &&
        sampleIndex == threshold)
      EJIT_DIAG("PGO sampling complete func=%u: %llu/%u; routing AOT until "
                "Tier-2 publish",
                Slot.funcIndex, static_cast<unsigned long long>(sampleIndex),
                threshold);
  }
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
  unlockObservation();
#endif
}
#endif

void EJitSharedTaskPool::enqueueTier2FromLookup(
    const SharedLookup &Lookup, const EJitBoundPtrDescriptor *boundPointers,
    uint32_t boundCount, bool OwnerPriority) {
  if (state_->mode.loadAcquire() !=
          static_cast<uint32_t>(EJitCompileMode::Async) ||
      Lookup.tier2BucketIndex >= kEJitSharedCacheBuckets ||
      Lookup.tier2SlotIndex >= kEJitSharedCacheSlots)
    return;

  EJitSharedCacheBucket &Bucket = state_->buckets[Lookup.tier2BucketIndex];
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
  // The normal NO_RECLAIM lookup is load-only. Take the cold writer lock so
  // cancellation/publication cannot change the slot while Tier-2 is claimed.
  bucketWrite(Bucket, /*pgoClearExclusive=*/true);
#else
  // A normal hit may still hold its original read token. A second read token
  // safely nests here and lets cancellation wait without self-deadlocking.
  if (!bucketTryRead(Bucket))
    return;
#endif
  EJitSharedCacheSlot &Slot = Bucket.slots[Lookup.tier2SlotIndex];
  const bool TrackAttempt = state_->requestAttemptsEnabled.loadAcquire() != 0;
  if (Slot.state.loadRelaxed() !=
          static_cast<uint32_t>(EJitSharedSlotState::Ready) ||
      Slot.tier.loadRelaxed() >= kEJitTierPgoUse ||
      (TrackAttempt && Slot.tier.loadRelaxed() != kEJitTierInstrumented) ||
      Slot.attemptToken != Lookup.tier2AttemptToken) {
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
    bucketWriteRelease(Bucket);
#else
    bucketReadRelease(Bucket);
#endif
    return;
  }

  EJitCompileRequest T2{};
  T2.funcIndex = encodeReqTier(Slot.funcIndex, kEJitTierPgoUse);
  T2.numDims = Slot.numDims;
  T2.generation = Slot.generation;
  for (uint32_t I = 0; I < T2.numDims; ++I) {
    T2.dims[I] = Slot.dims[I];
    T2.versions[I] = Slot.versions[I];
  }
  // Experimental sharing contract (v21): carry the frozen observed dispatch
  // boundary of THIS exact published attempt into the Tier-2 request. Validated
  // under the bucket lock, then read under the bucket observationLock (v22, the
  // same exclusion the admission commit uses for its count CAS + quotaEnd
  // freeze), so a closed-quota lookup can only capture the frozen pair and a
  // reusable slot address cannot supply another attempt's observation. The
  // lock is released before requestAttemptLock/queuePush below (leaf-first lock
  // order). A queue-full retry rebuilds the request from the same frozen
  // fields, so count/quotaEnd survive unchanged. All zero when the slot carries
  // no observation (legacy mode or a Tier-2 publish).
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
  bucketObservationLock(Bucket);
#endif
  T2.t1DispatchCount = Slot.t1DispatchCount.loadRelaxed();
  T2.t1QuotaEnd = Slot.t1QuotaEnd.loadRelaxed();
  T2.t1DispatchLimit = Slot.t1DispatchLimit.loadRelaxed();
  const bool ClosedOwnerRepresentative =
      OwnerPriority && isOwner_ && Slot.representativeT1.loadRelaxed() &&
      T2.t1DispatchLimit && T2.t1DispatchCount == T2.t1DispatchLimit;
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
  bucketObservationUnlock(Bucket);
#endif
  bool Claimed = false;
  if (TrackAttempt) {
    T2.attemptToken = Slot.attemptToken;
    requestAttemptLock(state_);
    EJitSharedRequestAttempt *A = findAttemptLocked(state_, T2.attemptToken);
    const uint32_t Required = EJitAttemptSamplingPending |
                              EJitAttemptWaitingProfile |
                              EJitAttemptHoldsAdmission;
    if (A && attemptIdentityMatchesLocked(*A, T2) &&
        (A->flags.loadRelaxed() &
         (Required | EJitAttemptCancelRequested | EJitAttemptQueueOwned |
          EJitAttemptCompileActive)) == Required &&
        (dedupMark(T2.funcIndex, T2.attemptToken) == EJitDedupResult::Claimed ||
         ClosedOwnerRepresentative)) {
      // A queued member can own this function's coarse claim. The exact
      // representative attempt owns its T2 queue flag and sampling admission,
      // so the single worker can finish it first without stealing that claim.
      // Rollback/publication clear only this attempt's claim, never the
      // member's.
      T2.boundCount = A->boundCount;
      for (uint32_t I = 0; I < T2.boundCount; ++I)
        T2.boundPointers[I] = A->boundPointers[I];
      uint32_t Flags = A->flags.loadRelaxed();
      Flags &= ~EJitAttemptWaitingProfile;
      A->flags.storeRelaxed(Flags | EJitAttemptQueueOwned);
      Claimed = true;
    }
    requestAttemptUnlock(state_);
  } else {
    T2.boundCount = boundCount;
    for (uint32_t I = 0; I < boundCount; ++I)
      T2.boundPointers[I] = boundPointers[I];
    Claimed =
        dedupMark(T2.funcIndex, T2.generation) == EJitDedupResult::Claimed;
  }
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
  bucketWriteRelease(Bucket);
#else
  bucketReadRelease(Bucket);
#endif
  if (!Claimed)
    return;

  const uint64_t Claim = T2.attemptToken ? T2.attemptToken : T2.generation;
  if (OwnerPriority ? queueOwnerPgo(T2) : queuePush(T2)) {
    EJIT_STAT_INC(state_->counters.asyncEnqueues);
    EJIT_DIAG_VERBOSE("shared taskpool PGO Tier-2 enqueued func=%u gen=%u",
                      stripReqTier(T2.funcIndex), T2.generation);
    return;
  }

  dedupClear(T2.funcIndex, Claim);
  markRequestAttemptWaitingProfile(T2.attemptToken);
  EJIT_STAT_INC(state_->counters.queueFull);
  EJIT_DIAG("shared taskpool PGO Tier-2 drop func=%u: queue full",
            stripReqTier(T2.funcIndex));
}

bool EJitSharedTaskPool::admitPgoFunction(uint32_t funcIndex,
                                          bool &newlyAdmitted,
                                          uint64_t attemptToken) {
  newlyAdmitted = false;
  const uint32_t encoded = funcIndex + 1;
  uint32_t expected = 0;
  while (!state_->pgoAdmissionLock.compareExchange(expected, 1))
    expected = 0;

  uint32_t freeSlot = kEJitSharedMaxConcurrentProfiles;
  for (uint32_t i = 0; i < kEJitSharedMaxConcurrentProfiles; ++i) {
    uint32_t active = state_->pgoActiveFunctions[i].loadRelaxed();
    if (active == encoded) {
      state_->pgoAdmissionLock.storeRelease(0);
      // Admission is per function, while cache entries are per specialization.
      // Letting another identity of the same funcIndex proceed would make both
      // versions share one progress/ownership slot: either one's failure or
      // Tier-2 completion could then release the other version prematurely.
      state_->pgoDeferredMisses.fetchAdd(1);
      return false;
    }
    if (active == 0 && freeSlot == kEJitSharedMaxConcurrentProfiles)
      freeSlot = i;
  }

  uint32_t activeCount = state_->pgoActiveFunctionCount.loadRelaxed();
  uint32_t maxActive = state_->pgoMaxActiveFunctions.loadRelaxed();
  if (activeCount >= maxActive ||
      freeSlot == kEJitSharedMaxConcurrentProfiles) {
    state_->pgoAdmissionLock.storeRelease(0);
    state_->pgoDeferredMisses.fetchAdd(1);
    return false;
  }

  state_->pgoActiveAttemptTokens[freeSlot].storeRelaxed(attemptToken);
  state_->pgoActiveFunctions[freeSlot].storeRelease(encoded);
  state_->pgoActiveFunctionCount.storeRelease(activeCount + 1);
  state_->pgoAdmissionLock.storeRelease(0);
  if (attemptToken) {
    bool Cancelled = false;
    requestAttemptLock(state_);
    if (EJitSharedRequestAttempt *A = findAttemptLocked(state_, attemptToken)) {
      uint32_t Flags = A->flags.loadRelaxed();
      Cancelled = (Flags & EJitAttemptCancelRequested) != 0;
      if (!Cancelled)
        A->flags.storeRelaxed(Flags | EJitAttemptHoldsAdmission);
    } else {
      Cancelled = true;
    }
    requestAttemptUnlock(state_);
    if (Cancelled) {
      finishPgoFunction(funcIndex, false, "cancelled-during-admission",
                        attemptToken);
      newlyAdmitted = false;
      return false;
    }
  }
  newlyAdmitted = true;
  EJIT_DIAG("PGO profile start func=%u: 0/%u (active=%u/%u)", funcIndex,
            state_->tier2Threshold.loadRelaxed(), activeCount + 1, maxActive);
  return true;
}

void EJitSharedTaskPool::finishPgoFunction(uint32_t funcIndex, bool completed,
                                           const char *reason,
                                           uint64_t attemptToken) {
  const uint32_t encoded = funcIndex + 1;
  uint32_t expected = 0;
  while (!state_->pgoAdmissionLock.compareExchange(expected, 1))
    expected = 0;

  uint32_t slot = kEJitSharedMaxConcurrentProfiles;
  for (uint32_t i = 0; i < kEJitSharedMaxConcurrentProfiles; ++i)
    if (state_->pgoActiveFunctions[i].loadRelaxed() == encoded &&
        (!attemptToken ||
         state_->pgoActiveAttemptTokens[i].loadRelaxed() == attemptToken)) {
      slot = i;
      break;
    }
  if (slot == kEJitSharedMaxConcurrentProfiles) {
    state_->pgoAdmissionLock.storeRelease(0);
    return;
  }
  state_->pgoActiveAttemptTokens[slot].storeRelaxed(0);
  state_->pgoActiveFunctions[slot].storeRelease(0);
  uint32_t activeCount = state_->pgoActiveFunctionCount.loadRelaxed();
  state_->pgoActiveFunctionCount.storeRelease(activeCount - 1);
  state_->pgoAdmissionLock.storeRelease(0);
  settleRequestAttemptSampling(attemptToken,
                               completed ? EJitRequestAttemptReason::None
                                         : EJitRequestAttemptReason::Cancelled);
  if (completed) {
    uint64_t done = state_->pgoCompletedFunctions.fetchAdd(1) + 1;
    EJIT_DIAG("PGO profile complete func=%u: completed=%llu deferred=%llu",
              funcIndex, static_cast<unsigned long long>(done),
              static_cast<unsigned long long>(
                  state_->pgoDeferredMisses.loadRelaxed()));
  } else {
    EJIT_DIAG("PGO profile aborted func=%u reason=%s; next function may start",
              funcIndex, reason ? reason : "unspecified");
  }
}

//===----------------------------------------------------------------------===//
// Cold non-owner first-touch execute-permission preparation. Out-of-line
// (noinline) so it never inflates the cache-hit path. Bucket read lock held on
// entry; released here.
//===----------------------------------------------------------------------===//
__attribute__((noinline)) EJitSharedTaskPool::SharedLookup
EJitSharedTaskPool::peerPrepareSlot(EJitSharedCacheBucket &B, uint32_t bucket,
                                    uint32_t slotIndex) {
  SharedLookup R;
  EJitSharedCacheSlot &Slot = B.slots[slotIndex];
  uint32_t self = EJitCoreId::current();
  void *fn = reinterpret_cast<void *>(Slot.fnPtr.loadAcquire());

  // Snapshot the identity + the REAL code range, then DROP the bucket read
  // lock: the per-core platform split/enable_ex calls (potentially slow) must
  // never run while holding a cross-core bucket lock, or a concurrent owner
  // publish (which spins for readers==0) would stall.
  PeerCodeRange Snap;
  Snap.fn = fn;
  Snap.slotIndex = slotIndex;
  Snap.bucket = bucket;
  Snap.funcIndex = Slot.funcIndex;
  Snap.numDims = Slot.numDims;
  Snap.generation = Slot.generation;
  Snap.attemptToken = Slot.attemptToken;
  for (uint32_t i = 0; i < Snap.numDims && i < 4; ++i) {
    Snap.dims[i] = Slot.dims[i];
    Snap.versions[i] = Slot.versions[i];
  }
  Snap.codeStart = Slot.codeStart;
  Snap.codeSize = Slot.codeSize;
  Snap.poolBase = Slot.poolBase;
  Snap.poolSize = Slot.poolSize;
  // Snapshot the runtime-writable extents too: the per-core enable_rw must run
  // with NO bucket lock held (like the split/seal below). Keep the raw count so
  // prepareExecForCurrentCore stays the single authority that rejects an
  // over-bound count; never index the array with an invalid count.
  Snap.writableCount = Slot.writableCount;
  Snap.requiresPeerEnableRw = Slot.requiresPeerEnableRw;
  if (Snap.writableCount <= kEJitSharedMaxWritableRanges)
    std::copy_n(Slot.writableRanges, Snap.writableCount, Snap.writables);
  bucketReadRelease(B);

  if (!prepareExecForCurrentCore(Snap, self)) {
    EJIT_STAT_INC(state_->counters.executePrepareFailed);
    R.readyButNotShareable = true;
    return R; // clean fallback: no token, no shared pointer handed back.
  }

  // Re-acquire the read lock and RE-VALIDATE the slot: a publish may have
  // overwritten it (new code/generation) while we prepared. Only a slot that is
  // still Ready, same generation + identity + fnPtr, with current versions, may
  // hand back the prepared pointer; otherwise clean fallback so a
  // replaced/stale pointer is never returned (spec §11 / §8).
  if (!bucketTryRead(B)) {
    R.readyButNotShareable = true;
    return R;
  }
  EJitSharedCacheSlot &S2 = B.slots[Snap.slotIndex];
  uint32_t curGen2 = state_->generation.loadAcquire();
  bool stillValid =
      S2.state.loadAcquire() ==
          static_cast<uint32_t>(EJitSharedSlotState::Ready) &&
      S2.generation == curGen2 && S2.generation == Snap.generation &&
      slotIdentityMatches(S2, Snap.funcIndex, Snap.dims, Snap.numDims) &&
      reinterpret_cast<void *>(S2.fnPtr.loadAcquire()) == Snap.fn;
  if (stillValid)
    for (uint32_t i = 0; i < Snap.numDims; ++i)
      if (S2.versions[i] !=
          instanceVersion(Snap.dims[i].dimType, Snap.dims[i].instanceId)) {
        stillValid = false;
        break;
      }
  if (!stillValid) {
    bucketReadRelease(B);
    R.readyButNotShareable = true;
    return R;
  }
  const bool CanMemoize = self < kEJitSharedMaxMemoCores;
  const uint64_t CoreBit = CanMemoize ? (uint64_t{1} << self) : uint64_t{0};
  if (CanMemoize)
    S2.executableCoreMask.fetchOr(CoreBit);
  R.fnPtr = Snap.fn;
  R.slot = &S2;
  // Exact validated publish identity of the code we are handing back: the
  // deferred Tier-2 claim (the final observed admission, or a closed-quota /
  // legacy retry) re-validates THIS attempt under the bucket lock. The cold
  // path returns a different SharedLookup than resolveMatchedSlot's snapshot,
  // so the coordinates must be filled here or the final real dispatch reaches
  // classifyHit with zero coordinates and its Tier-2 request is silently
  // dropped (R2-PR230-01).
  R.tier2BucketIndex = Snap.bucket;
  R.tier2SlotIndex = Snap.slotIndex;
  R.tier2AttemptToken = Snap.attemptToken;
  // Observed Tier-1 dispatch contract (v21): a cold peer preparation that
  // succeeds hands back a real Tier-1 pointer, so it must be counted at the
  // committed-return point like the owner/memoized paths. Re-snapshot the
  // RE-VALIDATED slot identity (not the pre-drop snapshot) so a dispatch can
  // never be attributed to a publish that replaced the slot during the
  // platform preparation. A failed preparation returns above without this, so
  // it consumes no quota.
  (void)captureT1Observation(S2, R);
  // Pin the observation identity to the SNAPSHOT publish whose pointer is
  // returned. captureT1Observation re-reads the load-only slot, so in
  // NO_RECLAIM a republish landing between the re-validation and the capture
  // could supply the replacement attempt's token/count. The commit re-checks
  // this identity under the bucket writer lock and fails closed
  // (IdentityChanged) instead of attributing the old code's dispatch to the
  // replacement (R1-3); the token build's read lock already excludes that
  // republish.
  R.t1SlotAttemptToken = Snap.attemptToken;
  R.t1SlotGeneration = Snap.generation;
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
  // NO_RECLAIM: this cold path already fully re-validated
  // identity/versions/fnPtr above under a load-only re-read, so it hands back a
  // validated pointer with no read token. coldPrepared tells the seqlock caller
  // not to re-check publishSeq (this out-of-line path legally spanned platform
  // calls and possible publishes, but the re-validation guarantees the returned
  // pointer is current).
  R.noTokenHit = true;
  R.coldPrepared = true;
  R.bucketIndex = kEJitSharedCacheBuckets; // sentinel -> releaseRead no-op
#else
  R.bucketIndex = Snap.bucket;
  R.hasReadToken = true;
#endif
  return R; // token held (re-acquired); caller releases after using fnPtr.
}

//===----------------------------------------------------------------------===//
// Per-core execute-permission preparation (no bucket lock held). 2M mode seals
// the whole 2MiB pool via prepareCodeFn_ (fnPtr-aligned); 4K mode splits the
// pool once per core, then seals exactly the 4KiB pages the code covers. All
// platform work goes through injected callbacks so this core never names a
// platform symbol (spec §7).
//===----------------------------------------------------------------------===//
EJitSharedPoolSplit *EJitSharedTaskPool::findOrClaimPoolSlot(uintptr_t base) {
  // Open addressing keyed by pool base. Every core probes the SAME slot
  // sequence for a given base, so concurrent first-touch converges on one entry
  // (never two entries for the same pool, which would let a core split twice).
  uint32_t start = static_cast<uint32_t>((base / kEJitSharedSplitGranule) %
                                         kEJitSharedPoolSlots);
  for (uint32_t probe = 0; probe < kEJitSharedPoolSlots; ++probe) {
    uint32_t i = (start + probe) % kEJitSharedPoolSlots;
    EJitSharedPoolSplit &P = state_->poolSplits[i];
    uintptr_t cur = P.poolBase.loadAcquire();
    if (cur == base)
      return &P;
    if (cur == 0) {
      uintptr_t expected = 0;
      if (P.poolBase.compareExchange(expected, base))
        return &P; // we claimed this empty entry for `base`.
      // Lost the race: `expected` now holds the winner's base.
      if (expected == base)
        return &P; // another core claimed the same base here.
      // Claimed by a different base — keep probing.
    }
    // Occupied by a different base — keep probing.
  }
  return nullptr; // table full: caller cleanly falls back.
}

bool EJitSharedTaskPool::ensurePoolSplitForCurrentCore(uint32_t self,
                                                       uintptr_t poolBase,
                                                       uint64_t poolSize) {
  EJIT_DIAG_VERBOSE("ensurePoolSplit: core=%u poolBase=0x%llx size=%llu", self,
                    static_cast<unsigned long long>(poolBase),
                    static_cast<unsigned long long>(poolSize));
  // Cores beyond the 64-bit memo width cannot record split state, so they must
  // re-run the (idempotent) split on every hit rather than risk skipping it.
  if (self >= kEJitSharedMaxMemoCores) {
    bool ok = splitPoolFn_ && splitPoolFn_(splitPoolCtx_, poolBase, poolSize);
    if (!ok)
      EJIT_DIAG("ensurePoolSplit FAIL: core=%u >= memoWidth, split callback "
                "missing/failed",
                self);
    return ok;
  }

  EJitSharedPoolSplit *P = findOrClaimPoolSlot(poolBase);
  if (!P) {
    EJIT_DIAG_VERBOSE(
        "ensurePoolSplit fallback: core=%u poolBase=0x%llx split table full",
        self, static_cast<unsigned long long>(poolBase));
    return false; // table full -> clean fallback.
  }

  const uint64_t Bit = uint64_t{1} << self;
  if ((P->splitDoneMask.loadAcquire() & Bit) != 0)
    return true; // already split on this core.

  // Claim the per-core "preparing" bit. fetchOr returns the previous mask.
  const uint64_t Prev = P->splitPreparingMask.fetchOr(Bit);
  if ((Prev & Bit) != 0) {
    // Another context on THIS core is mid-split: wait (bounded) for it to
    // publish done; if it clears preparing without done (it failed) or the
    // bound elapses, cleanly fall back so we never proceed un-split.
    constexpr uint32_t kSplitSpinBudget = 1u << 16;
    for (uint32_t i = 0; i < kSplitSpinBudget; ++i) {
      if ((P->splitDoneMask.loadAcquire() & Bit) != 0)
        return true;
      if ((P->splitPreparingMask.loadAcquire() & Bit) == 0)
        break; // the other context finished without marking done -> it failed.
      cpuRelax();
    }
    bool done = (P->splitDoneMask.loadAcquire() & Bit) != 0;
    if (!done)
      EJIT_DIAG_VERBOSE(
          "ensurePoolSplit fallback: core=%u poolBase=0x%llx peer split "
          "did not publish done",
          self, static_cast<unsigned long long>(poolBase));
    return done;
  }

  // We own the split for this (pool, core). Run it, publishing done only on
  // success; on failure roll back preparing so a later hit can retry.
  bool ok = splitPoolFn_ && splitPoolFn_(splitPoolCtx_, poolBase, poolSize);
  if (ok) {
    P->splitDoneMask.fetchOr(Bit);
    P->splitPreparingMask.fetchAnd(~Bit);
    return true;
  }
  EJIT_DIAG(
      "ensurePoolSplit FAIL: core=%u poolBase=0x%llx split callback failed",
      self, static_cast<unsigned long long>(poolBase));
  P->splitPreparingMask.fetchAnd(~Bit);
  return false;
}

bool EJitSharedTaskPool::prepareExecForCurrentCore(const PeerCodeRange &R,
                                                   uint32_t self) {
  EJIT_DIAG_VERBOSE("prepareExec: core=%u fn=%p codeStart=0x%llx codeSize=%llu "
                    "poolBase=0x%llx fourK=%u",
                    self, R.fn, static_cast<unsigned long long>(R.codeStart),
                    static_cast<unsigned long long>(R.codeSize),
                    static_cast<unsigned long long>(R.poolBase),
                    static_cast<unsigned>(fourKSeal_));
  if (!fourKSeal_) {
    // Legacy whole-2MiB-pool seal: align fnPtr to its pool base and enable_ex
    // that page. Range metadata is not required (spec §6 — 2M unchanged). When
    // no prepare callback is wired the platform/host needs no per-core
    // preparation (e.g. the single shared address space of the host
    // simulation), so the pointer is already executable on this core.
    if (!prepareCodeFn_)
      return true;
    bool ok = prepareCodeFn_(prepareCodeCtx_, R.fn);
    if (!ok)
      EJIT_DIAG("prepareExec FAIL: core=%u legacy prepareCode fn=%p", self,
                R.fn);
    return ok;
  }

  // 4K page seal needs the real executable extent. A slot with no recorded
  // range (or a malformed one) is a clean fallback, never a guessed seal.
  if (R.codeStart == 0 || R.codeSize == 0 || R.poolBase == 0 ||
      R.poolSize == 0) {
    EJIT_DIAG_VERBOSE(
        "prepareExec fallback: core=%u fn=%p malformed range "
        "(codeStart=0x%llx codeSize=%llu poolBase=0x%llx poolSize=%llu)",
        self, R.fn, static_cast<unsigned long long>(R.codeStart),
        static_cast<unsigned long long>(R.codeSize),
        static_cast<unsigned long long>(R.poolBase),
        static_cast<unsigned long long>(R.poolSize));
    return false;
  }
  if (R.codeStart + R.codeSize < R.codeStart) { // code range overflow
    EJIT_DIAG_VERBOSE("prepareExec fallback: core=%u code range overflow",
                      self);
    return false;
  }
  if (R.poolBase + R.poolSize < R.poolBase) { // pool range overflow
    EJIT_DIAG_VERBOSE("prepareExec fallback: core=%u pool range overflow",
                      self);
    return false;
  }
  if (R.codeStart < R.poolBase ||
      R.codeStart + R.codeSize > R.poolBase + R.poolSize) {
    EJIT_DIAG_VERBOSE("prepareExec fallback: core=%u code not inside pool",
                      self);
    return false; // code must lie wholly inside its pool.
  }

  // This core must have split the 2MiB pool exactly once before sealing pages.
  if (!ensurePoolSplitForCurrentCore(self, R.poolBase, R.poolSize)) {
    EJIT_DIAG("prepareExec FAIL: core=%u pool split not done", self);
    return false;
  }

  const uintptr_t Page = static_cast<uintptr_t>(kEJitSharedSealPage);
  const uintptr_t CodePageStart = R.codeStart & ~(Page - 1);
  const uintptr_t CodePageEnd =
      (R.codeStart + static_cast<uintptr_t>(R.codeSize) + Page - 1) &
      ~(Page - 1);

  // STEP 1: prepare the runtime-writable data pages (e.g. Tier-1 __profc_)
  // FIRST, making them writable (enable_rw, RX -> RW) in THIS core's
  // translation context, before any executable page is sealed and before the
  // core-prepared bit is published. This is required ONLY for a fixed RX
  // code-segment pool (requiresPeerEnableRw): its pages are RX on every core at
  // load, so the JIT body's first counter atomicrmw would otherwise fault with
  // a write-permission abort. A dynamic SRE_MemDbgAlloc pool
  // (requiresPeerEnableRw=0) is already RW, so the writable ranges are
  // diagnostic only and are NOT flipped here (and no enable_rw callback is
  // required). Any anomaly on the fixed path is a clean fallback (no fnPtr, no
  // core bit) so a peer that cannot be made safe simply runs AOT.
  if (R.requiresPeerEnableRw && R.writableCount > 0) {
    if (R.writableCount > kEJitSharedMaxWritableRanges) {
      EJIT_DIAG("prepareExec fallback: core=%u writableCount=%u > max=%u", self,
                R.writableCount, kEJitSharedMaxWritableRanges);
      return false;
    }
    if (!enableRwPageFn_) {
      EJIT_DIAG("prepareExec FAIL: core=%u fixed RX pool needs enable_rw but "
                "no callback",
                self);
      return false;
    }
    for (uint32_t i = 0; i < R.writableCount; ++i) {
      const uintptr_t WStart = R.writables[i].addr;
      const uint64_t WSize = R.writables[i].size;
      if (WSize == 0)
        continue;
      if (WStart + static_cast<uintptr_t>(WSize) < WStart) {
        EJIT_DIAG_VERBOSE(
            "prepareExec fallback: core=%u writable range overflow", self);
        return false;
      }
      // Must lie wholly inside the code's pool (same split granule) so the page
      // is already split to 4K in this core's translation.
      if (WStart < R.poolBase ||
          WStart + static_cast<uintptr_t>(WSize) > R.poolBase + R.poolSize) {
        EJIT_DIAG_VERBOSE("prepareExec fallback: core=%u writable not in pool",
                          self);
        return false;
      }
      const uintptr_t WPageStart = WStart & ~(Page - 1);
      const uintptr_t WPageEnd =
          (WStart + static_cast<uintptr_t>(WSize) + Page - 1) & ~(Page - 1);
      // W^X guard: a writable range must NEVER share a 4KiB page with the
      // executable extent, or enable_rw would make a code page writable (RWX).
      // The finalize layout guarantees this; re-verify so a malformed/hostile
      // slot cannot bypass it.
      if (WPageStart < CodePageEnd && CodePageStart < WPageEnd) {
        EJIT_DIAG("prepareExec FAIL: core=%u writable page overlaps code "
                  "(wStart=0x%llx codeStart=0x%llx) - refusing RWX",
                  self, static_cast<unsigned long long>(WStart),
                  static_cast<unsigned long long>(R.codeStart));
        return false;
      }
      for (uintptr_t VA = WPageStart; VA < WPageEnd; VA += Page)
        if (!enableRwPageFn_(enableRwPageCtx_, VA)) {
          EJIT_DIAG("prepareExec FAIL: core=%u enable_rw pageVA=0x%llx", self,
                    static_cast<unsigned long long>(VA));
          return false; // failed enable_rw -> no callable pointer, no core bit.
        }
    }
    EJIT_DIAG_VERBOSE("prepareExec: core=%u writable pages prepared count=%u",
                      self, R.writableCount);
  }

  // STEP 2: seal every 4KiB page the code overlaps (enable_ex, RX): page-align
  // start down, end up. Only after BOTH the writable and executable pages are
  // prepared may the caller publish this core's prepared bit.
  for (uintptr_t VA = CodePageStart; VA < CodePageEnd; VA += Page)
    if (!sealPageFn_ || !sealPageFn_(sealPageCtx_, VA)) {
      EJIT_DIAG("prepareExec FAIL: core=%u sealPage pageVA=0x%llx", self,
                static_cast<unsigned long long>(VA));
      return false; // any page failure -> no callable pointer is returned.
    }
  EJIT_DIAG_VERBOSE("prepareExec OK: core=%u fn=%p pages=[0x%llx,0x%llx)", self,
                    R.fn, static_cast<unsigned long long>(CodePageStart),
                    static_cast<unsigned long long>(CodePageEnd));
  return true;
}

bool EJitSharedTaskPool::cacheHasPending(uint32_t funcIndex,
                                         const EJitDimPair *dims,
                                         uint32_t numDims) {
  if (!state_ || numDims > 4)
    return false;
  const uint64_t Key = hashIdentity(funcIndex, dims, numDims);
  EJitSharedCacheBucket &B =
      state_->buckets[static_cast<uint32_t>(Key % kEJitSharedCacheBuckets)];
  for (unsigned Attempt = 0; Attempt != 4; ++Attempt) {
    if (!bucketTryRead(B)) {
      cpuRelax();
      continue;
    }
    const uint32_t Gen = state_->generation.loadAcquire();
    bool Found = false;
    for (uint32_t S = 0; S < kEJitSharedCacheSlots; ++S) {
      EJitSharedCacheSlot &Slot = B.slots[S];
      if (Slot.identityHash != Key ||
          Slot.state.loadAcquire() !=
              static_cast<uint32_t>(EJitSharedSlotState::Pending) ||
          Slot.generation != Gen ||
          !slotIdentityMatches(Slot, funcIndex, dims, numDims))
        continue;
      Found = true;
      for (uint32_t I = 0; I < numDims; ++I)
        if (Slot.versions[I] !=
            instanceVersion(dims[I].dimType, dims[I].instanceId)) {
          Found = false;
          break;
        }
      break;
    }
    bucketReadRelease(B);
    return Found;
  }
  return false;
}

EJitPublishStatus
EJitSharedTaskPool::cacheStageBatchRequest(const EJitCompileRequest &req) {
  if (!state_ || req.numDims > 4)
    return EJitPublishStatus::InvalidParam;
  const uint32_t FuncIndex = stripReqTier(req.funcIndex);
  const uint64_t Key = hashIdentity(FuncIndex, req.dims, req.numDims);
  EJitSharedCacheBucket &B =
      state_->buckets[static_cast<uint32_t>(Key % kEJitSharedCacheBuckets)];
  bucketWrite(B);

  if (req.generation != state_->generation.loadAcquire() ||
      !versionsCurrent(req)) {
    bucketWriteRelease(B);
    return EJitPublishStatus::VersionMismatch;
  }

  EJitSharedCacheSlot *Target = nullptr;
  for (uint32_t S = 0; S < kEJitSharedCacheSlots; ++S) {
    EJitSharedCacheSlot &Slot = B.slots[S];
    const uint32_t State = Slot.state.loadAcquire();
    if (State != static_cast<uint32_t>(EJitSharedSlotState::Empty) &&
        Slot.generation == req.generation &&
        slotIdentityMatches(Slot, FuncIndex, req.dims, req.numDims)) {
      if (State == static_cast<uint32_t>(EJitSharedSlotState::Pending)) {
        Target = &Slot;
        break;
      }
      // Do not create a second slot for an identity whose old executable
      // version is still Ready. Defer it under the coarse claim instead.
      bucketWriteRelease(B);
      return EJitPublishStatus::Failed;
    }
    if (!Target && State == static_cast<uint32_t>(EJitSharedSlotState::Empty))
      Target = &Slot;
  }
  // A request-only marker must not evict executable code merely to improve
  // layout. Keep the coarse in-flight claim in that rare collision case.
  if (!Target) {
    bucketWriteRelease(B);
    return EJitPublishStatus::Failed;
  }

  // Observation exclusion (v22): a staged target is reset to Pending with a new
  // identity, so an in-flight admission commit on a reused slot address must be
  // serialized with it.
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
  bucketObservationLock(B);
#endif
  Target->state.storeRelease(
      static_cast<uint32_t>(EJitSharedSlotState::Publishing));
  Target->funcIndex = FuncIndex;
  Target->numDims = req.numDims;
  Target->generation = req.generation;
  Target->identityHash = Key;
  Target->attemptToken = req.attemptToken;
  for (uint32_t I = 0; I < 4; ++I) {
    Target->dims[I] = I < req.numDims ? req.dims[I] : EJitDimPair{0, 0};
    Target->versions[I] = I < req.numDims ? req.versions[I] : 0;
  }
  Target->codeStart = 0;
  Target->codeSize = 0;
  Target->poolBase = 0;
  Target->poolSize = 0;
  Target->poolId = 0;
  Target->executableCoreMask.storeRelease(0);
  Target->fnPtr.storeRelease(0);
  Target->state.storeRelease(
      static_cast<uint32_t>(EJitSharedSlotState::Pending));
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
  bucketObservationUnlock(B);
#endif
  bucketWriteRelease(B);
  return EJitPublishStatus::Published;
}

EJitPublishStatus
EJitSharedTaskPool::cacheStagePending(const EJitCompileRequest &req,
                                      void *fnPtr) {
  if (!fnPtr || req.numDims > 4)
    return EJitPublishStatus::InvalidParam;
  const uint32_t FuncIndex = stripReqTier(req.funcIndex);
  const uint64_t Key = hashIdentity(FuncIndex, req.dims, req.numDims);
  EJitSharedCacheBucket &B =
      state_->buckets[static_cast<uint32_t>(Key % kEJitSharedCacheBuckets)];
  bucketWrite(B);

  if (req.generation != state_->generation.loadAcquire() ||
      !versionsCurrent(req)) {
    bucketWriteRelease(B);
    return EJitPublishStatus::VersionMismatch;
  }

  EJitSharedCacheSlot *Target = nullptr;
  EJitSharedCacheSlot *FirstEmpty = nullptr;
  EJitSharedCacheSlot *ReadyVictim = nullptr;
  for (uint32_t S = 0; S < kEJitSharedCacheSlots; ++S) {
    EJitSharedCacheSlot &Slot = B.slots[S];
    const uint32_t State = Slot.state.loadAcquire();
    if (State != static_cast<uint32_t>(EJitSharedSlotState::Empty) &&
        Slot.generation == req.generation &&
        slotIdentityMatches(Slot, FuncIndex, req.dims, req.numDims)) {
      Target = &Slot;
      break;
    }
    if (!FirstEmpty &&
        State == static_cast<uint32_t>(EJitSharedSlotState::Empty))
      FirstEmpty = &Slot;
    if (!ReadyVictim &&
        State == static_cast<uint32_t>(EJitSharedSlotState::Ready) &&
        (!state_->representativeSharingEnabled.loadAcquire() ||
         Slot.tier.loadRelaxed() != kEJitTierInstrumented))
      ReadyVictim = &Slot;
  }
  if (!Target)
    Target = FirstEmpty ? FirstEmpty : ReadyVictim;
  // Never evict another Pending identity: peers would lose the complete-key
  // dedup marker and could enqueue duplicate code before the manual flush.
  if (!Target) {
    bucketWriteRelease(B);
    return EJitPublishStatus::Failed;
  }

  // Observation exclusion (v22): the target may be a Ready victim, so the
  // identity rewrite must not interleave with an admission commit.
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
  bucketObservationLock(B);
#endif
  void *OldFn = reinterpret_cast<void *>(Target->fnPtr.loadAcquire());
  Target->state.storeRelease(
      static_cast<uint32_t>(EJitSharedSlotState::Publishing));
  Target->funcIndex = FuncIndex;
  Target->numDims = req.numDims;
  Target->generation = req.generation;
  Target->identityHash = Key;
  Target->attemptToken = req.attemptToken;
  for (uint32_t I = 0; I < req.numDims; ++I) {
    Target->dims[I] = req.dims[I];
    Target->versions[I] = req.versions[I];
  }
  Target->codeStart = 0;
  Target->codeSize = 0;
  Target->poolBase = 0;
  Target->poolSize = 0;
  Target->poolId = 0;
  Target->executableCoreMask.storeRelease(0);
  Target->fnPtr.storeRelease(reinterpret_cast<uintptr_t>(fnPtr));
  Target->state.storeRelease(
      static_cast<uint32_t>(EJitSharedSlotState::Pending));
  state_->dispatchEpoch.fetchAdd(1);
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
  bucketObservationUnlock(B);
#endif
  bucketWriteRelease(B);

  if (releaseFn_ && OldFn && OldFn != fnPtr)
    releaseFn_(releaseCtx_, OldFn);
  return EJitPublishStatus::Published;
}

void EJitSharedTaskPool::cacheDropPending(const EJitCompileRequest &req,
                                          void *fnPtr) {
  const uint32_t FuncIndex = stripReqTier(req.funcIndex);
  const uint64_t Key = hashIdentity(FuncIndex, req.dims, req.numDims);
  EJitSharedCacheBucket &B =
      state_->buckets[static_cast<uint32_t>(Key % kEJitSharedCacheBuckets)];
  bucketWrite(B);
  // Observation exclusion (v22): drop the staged identity under the same leaf
  // lock as admission/publish, so a reused slot address is never half-reset.
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
  bucketObservationLock(B);
#endif
  for (uint32_t S = 0; S < kEJitSharedCacheSlots; ++S) {
    EJitSharedCacheSlot &Slot = B.slots[S];
    if (Slot.state.loadAcquire() !=
            static_cast<uint32_t>(EJitSharedSlotState::Pending) ||
        Slot.generation != req.generation ||
        Slot.fnPtr.loadAcquire() != reinterpret_cast<uintptr_t>(fnPtr) ||
        !slotIdentityMatches(Slot, FuncIndex, req.dims, req.numDims))
      continue;
    Slot.state.storeRelease(
        static_cast<uint32_t>(EJitSharedSlotState::Publishing));
    Slot.fnPtr.storeRelease(0);
    Slot.identityHash = 0;
    Slot.attemptToken = 0;
    Slot.executableCoreMask.storeRelease(0);
    Slot.codeStart = 0;
    Slot.codeSize = 0;
    Slot.poolBase = 0;
    Slot.poolSize = 0;
    Slot.poolId = 0;
    Slot.state.storeRelease(static_cast<uint32_t>(EJitSharedSlotState::Empty));
    state_->dispatchEpoch.fetchAdd(1);
    break;
  }
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
  bucketObservationUnlock(B);
#endif
  bucketWriteRelease(B);
}

EJitPublishStatus
EJitSharedTaskPool::cachePublish(const EJitCompileRequest &req, void *fnPtr,
                                 const EJitCompiledCodeInfo *info,
                                 bool pgoClearExclusive) {
  if (!fnPtr || req.numDims > 4)
    return EJitPublishStatus::InvalidParam;
  // Over-bound writable set: REJECT the publish outright (before touching any
  // slot). Clamping would drop counter pages a peer must enable_rw, so the peer
  // would under-prepare and fault. Rejecting here means no slot goes Ready, no
  // fnPtr is published, and no executableCoreMask bit is set for this identity.
  if (info && info->writableCount > kEJitSharedMaxWritableRanges) {
    EJIT_DIAG("cachePublish REJECT: writableCount=%u > max=%u",
              info->writableCount, kEJitSharedMaxWritableRanges);
    return EJitPublishStatus::InvalidParam;
  }
  uint32_t tier = decodeReqTier(req.funcIndex);
  uint32_t fidx = stripReqTier(req.funcIndex);
  uint64_t key = hashIdentity(fidx, req.dims, req.numDims);
  uint32_t bucket = static_cast<uint32_t>(key % kEJitSharedCacheBuckets);
  EJitSharedCacheBucket &B = state_->buckets[bucket];

  bucketWrite(B, pgoClearExclusive);

  // Commit gate (§5.3/§5.4): re-verify the version snapshot under the lock.
  for (uint32_t i = 0; i < req.numDims; ++i)
    if (req.versions[i] !=
        instanceVersion(req.dims[i].dimType, req.dims[i].instanceId)) {
      bucketWriteRelease(B);
      return EJitPublishStatus::VersionMismatch;
    }

  uint32_t curGen = state_->generation.loadAcquire();
  // Generation gate (spec §11): use the REQUEST's generation, never silently
  // substitute the current one. A request whose generation has been superseded
  // (owner re-init between enqueue and publish) is rejected here.
  if (req.generation != curGen) {
    bucketWriteRelease(B);
    return EJitPublishStatus::VersionMismatch;
  }
  EJitSharedCacheSlot *target = nullptr;
  EJitSharedCacheSlot *firstEmpty = nullptr;
  EJitSharedCacheSlot *evict = nullptr;
  for (uint32_t s = 0; s < kEJitSharedCacheSlots; ++s) {
    EJitSharedCacheSlot &Slot = B.slots[s];
    uint32_t st = Slot.state.loadAcquire();
    if (st != static_cast<uint32_t>(EJitSharedSlotState::Empty) &&
        Slot.generation == req.generation &&
        slotIdentityMatches(Slot, fidx, req.dims, req.numDims)) {
      target = &Slot; // overwrite same identity in place
      break;
    }
    if (!firstEmpty && st == static_cast<uint32_t>(EJitSharedSlotState::Empty))
      firstEmpty = &Slot;
    // An active T1 owns a sampling admission. Eviction can strand its quota.
    if (!evict && st == static_cast<uint32_t>(EJitSharedSlotState::Ready) &&
        (!state_->representativeSharingEnabled.loadAcquire() ||
         Slot.tier.loadRelaxed() != kEJitTierInstrumented))
      evict = &Slot; // never evict a different pending batch identity
  }
  if (!target)
    target = firstEmpty ? firstEmpty : evict; // bucket full → evict slot 0-ish.
  if (!target) {
    bucketWriteRelease(B);
    return EJitPublishStatus::Failed;
  }

  bool AttemptLocked = false;
  bool RepresentativeT1 = false;
  if (req.attemptToken) {
    requestAttemptLock(state_);
    AttemptLocked = true;
    EJitSharedRequestAttempt *Attempt =
        findAttemptLocked(state_, req.attemptToken);
    const uint32_t Flags =
        Attempt ? Attempt->flags.loadRelaxed() : EJitAttemptCancelRequested;
    if (!Attempt || !attemptIdentityMatchesLocked(*Attempt, req) ||
        (Flags &
         (EJitAttemptCancelRequested | EJitAttemptPublicationPending)) !=
            EJitAttemptPublicationPending) {
      requestAttemptUnlock(state_);
      bucketWriteRelease(B);
      return EJitPublishStatus::Failed;
    }
    RepresentativeT1 = (Flags & EJitAttemptRepresentativeT1) != 0;
  }

  // Observation exclusion (v22): this writes the slot's identity and its
  // observed quota (including the state=Ready publish), so it must not
  // interleave with an admission commit that validated the previous publish.
  // Lock order: writeFlag -> (requestAttemptLock) -> observationLock (leaf).
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
  bucketObservationLock(B);
#endif
  void *oldFn = reinterpret_cast<void *>(target->fnPtr.loadAcquire());

  target->state.storeRelease(
      static_cast<uint32_t>(EJitSharedSlotState::Publishing));
  target->funcIndex = fidx;
  target->numDims = req.numDims;
  target->generation = req.generation; // the request's generation, not curGen
  target->identityHash = key;
  target->attemptToken = req.attemptToken;
  for (uint32_t i = 0; i < req.numDims; ++i) {
    target->dims[i] = req.dims[i];
    target->versions[i] = req.versions[i];
  }
  // Copy the real executable range (v5) so a peer core can later seal exactly
  // the 4KiB pages this code covers. Written BEFORE the fnPtr/state release
  // below, so an acquiring reader that observes state==Ready also sees a
  // consistent range. A null/empty info clears the range (0 codeSize), which a
  // peer treats as "no range -> clean fallback".
  if (info && info->codeSize != 0) {
    target->codeStart = info->codeStart;
    target->codeSize = info->codeSize;
    target->poolBase = info->poolBase;
    target->poolSize = info->poolSize;
    target->poolId = info->poolId;
    target->poolKind = static_cast<uint32_t>(info->poolKind);
    // Runtime-writable extents (v9): copy the bounded set the peer may need to
    // enable_rw. The over-bound case was already rejected at entry, so this
    // never truncates. requiresPeerEnableRw records whether the peer must
    // actually flip these writable (fixed RX pool) or they are diagnostic only
    // (dynamic RW pool).
    uint32_t wc = info->writableCount;
    target->writableCount = wc;
    target->requiresPeerEnableRw = info->requiresPeerEnableRw ? 1u : 0u;
    for (uint32_t i = 0; i < kEJitSharedMaxWritableRanges; ++i) {
      if (i < wc) {
        target->writableRanges[i].addr = info->writableRanges[i].addr;
        target->writableRanges[i].size = info->writableRanges[i].size;
      } else {
        target->writableRanges[i].addr = 0;
        target->writableRanges[i].size = 0;
      }
    }
  } else {
    target->codeStart = 0;
    target->codeSize = 0;
    target->poolBase = 0;
    target->poolSize = 0;
    target->poolId = 0;
    target->poolKind = static_cast<uint32_t>(EJitCodePoolKind::Unknown);
    target->writableCount = 0;
    target->requiresPeerEnableRw = 0;
    for (uint32_t i = 0; i < kEJitSharedMaxWritableRanges; ++i) {
      target->writableRanges[i].addr = 0;
      target->writableRanges[i].size = 0;
    }
  }
  target->fnPtr.storeRelease(reinterpret_cast<uintptr_t>(fnPtr));
  // PGO: reset hitCount on every publish.  Record the compile tier so
  // resolveMatchedSlot can suppress the Tier-2 trigger on already-Tier-2
  // slots (§4 repeat-trigger).  Under the write lock + before state=Ready.
  target->hitCount.storeRelaxed(0);
  target->tier.storeRelaxed(static_cast<uint8_t>(tier));
  // Experimental sharing contract (v21): bind the observed-dispatch quota to
  // THIS exact published attempt. Only a Tier-1 publish under the request-
  // attempt protocol carries an observation; every other publish leaves the
  // limit at 0 (legacy behavior), so the bundle can never report a count or a
  // quota-end time that was not observed. Written under the write lock before
  // state=Ready, with the token/generation written just above.
  const bool ObserveT1 =
      tier == kEJitTierInstrumented &&
      state_->requestAttemptsEnabled.loadAcquire() != 0 &&
      state_->pgoEnabled.loadAcquire() != 0;
  target->t1DispatchLimit.storeRelaxed(
      ObserveT1 ? state_->tier2Threshold.loadAcquire() : 0u);
  target->representativeT1.storeRelaxed(ObserveT1 && RepresentativeT1);
  target->t1DispatchCount.storeRelaxed(0);
  target->t1SkipRemaining.storeRelaxed(0);
  target->t1QuotaEnd.storeRelaxed(0);
  target->postPublishSeen.storeRelaxed(0);
  const uint32_t OwnerCore = state_->ownerCoreId.loadAcquire();
  target->executableCoreMask.storeRelease(
      OwnerCore < 64 ? (uint64_t{1} << OwnerCore) : 0);
  target->state.storeRelease(static_cast<uint32_t>(EJitSharedSlotState::Ready));
  // Published a new fnPtr, or evicted the slot that held one.
  state_->dispatchEpoch.fetchAdd(1);
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
  bucketObservationUnlock(B);
#endif
  if (AttemptLocked)
    requestAttemptUnlock(state_);
  bucketWriteRelease(B);

  // Release the slot's PREVIOUS code OUTSIDE the bucket lock (the callback may
  // re-enter the code pool / ORC / allocator / platform). This covers both a
  // same-identity recompile (new address replaces old) and the eviction of a
  // different identity when the bucket was full. Readers already drained to 0
  // under the write lock and the slot now points at the new code, so the old
  // pointer is unreachable and safe to free.
  if (releaseFn_ && oldFn && oldFn != fnPtr)
    releaseFn_(releaseCtx_, oldFn);
  return EJitPublishStatus::Published;
}

void EJitSharedTaskPool::releaseRead(uint32_t bucketIndex) {
  // Served from the L0: no token was taken.
  if (bucketIndex == kEJitNoBucket)
    return;
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
  // A load-only seqlock hit takes no read token and deliberately returns the
  // one-past-the-end bucket as a sentinel. Wrappers still call releaseRead()
  // uniformly, so this is an expected no-op rather than a rejected release.
  if (bucketIndex == kEJitSharedCacheBuckets)
    return;
#endif
  if (!state_ || bucketIndex >= kEJitSharedCacheBuckets) {
    EJIT_DIAG("shared releaseRead reject: state=%p bucket=%u (max=%u)",
              (void *)state_, bucketIndex, kEJitSharedCacheBuckets);
    return;
  }
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
  // Only opt-in representative T1 admissions return a real bucket token.
  // Stable T2 and ordinary NO_RECLAIM hits retain the sentinel/no-op path.
  state_->buckets[bucketIndex].readers.fetchSub(1);
#else
  bucketReadRelease(state_->buckets[bucketIndex]);
#endif
}

//===----------------------------------------------------------------------===//
// Owner election + init (§11).
//===----------------------------------------------------------------------===//
namespace {
// Field-by-field init so it is correct on raw, uninitialized shared memory
// (never relies on a C++ constructor having run on the blob).
//
// enabled defaults to 0 (inactive): a period instance must be explicitly
// activated via ejit_activate before the JIT will compile it. This matches
// the non-shared EJitRuntimeState::isActive default (no entry => inactive).
// setInstanceEnabled(true) flips 0->1 and bumps version on first activate.
void initSharedStorage(EJitSharedTaskPoolState *st, uint32_t mode,
                       uint32_t pgoEnabled, uint32_t tier2Threshold,
                       uint32_t pgoSampleInterval,
                       uint32_t pgoMaxConcurrentProfiles,
                       bool requestAttemptsEnabled,
                       bool representativeSharingEnabled,
                       uint64_t nextAttemptToken) {
  for (uint32_t d = 0; d < kEJitSharedDimTypes; ++d)
    for (uint32_t i = 0; i < kEJitSharedInstances; ++i) {
      st->enabled[d][i].storeRelaxed(0);
      st->version[d][i].storeRelaxed(0);
    }
  st->mode.storeRelaxed(mode);
  st->tier2Threshold.storeRelaxed(pgoEnabled ? tier2Threshold : 0);
  st->pgoEnabled.storeRelaxed(pgoEnabled ? 1 : 0);
  st->representativeSharingEnabled.storeRelaxed(
      representativeSharingEnabled ? 1u : 0u);
  st->pgoAdmissionLock.storeRelaxed(0);
  st->pgoMaxActiveFunctions.storeRelaxed(pgoMaxConcurrentProfiles);
  st->pgoActiveFunctionCount.storeRelaxed(0);
  for (uint32_t i = 0; i < kEJitSharedMaxConcurrentProfiles; ++i) {
    st->pgoActiveFunctions[i].storeRelaxed(0);
    st->pgoActiveAttemptTokens[i].storeRelaxed(0);
  }
  st->periodWindowEpoch.storeRelaxed(0);
  for (auto &Word : st->reservedPgoProgress)
    Word.storeRelaxed(0);
  st->pgoCompletedFunctions.storeRelaxed(0);
  st->pgoDeferredMisses.storeRelaxed(0);
  st->pgoSampleInterval.storeRelaxed(pgoSampleInterval);
  // dispatchEpoch is BUMPED, never reset. A per-core L0 entry filled under a
  // previous pool instance must not validate under this one, and the entries
  // outlive the shared blob (they live in core-private memory). Monotonic
  // bumping guarantees the mismatch; resetting to a fixed value would let a
  // stale entry match again after a re-init. On a genuinely fresh blob the
  // starting value is arbitrary, which is harmless: the L0 tables are zeroed
  // BSS and l0Key() never returns 0, so no entry can match anyway.
  st->dispatchEpoch.fetchAdd(1);
  st->periodConstRankingRequest.storeRelaxed(0);
  st->periodConstRankingComplete.storeRelaxed(0);
  st->periodConstRankingResult.storeRelaxed(0);
  st->codeBatchRequestLock.storeRelaxed(0);
  st->codeBatchRequestState.storeRelaxed(
      static_cast<uint32_t>(EJitCodeBatchRequestState::Idle));
  // icacheDrainSeq is likewise BUMPED, never reset: a core that snapshotted it
  // before this (re)initialization must not find its snapshot still current
  // afterwards and fill a cell with a pointer from the previous generation.
  st->icacheDrainSeq.fetchAdd(1);
  // NOTE: icacheDrainsInFlight is deliberately NOT reset here. It is cleared by
  // the owner AFTER it publishes the new generation, so a drain still running
  // under the old one can observe the change and skip its decrement. Clearing
  // it here -- before the generation moves -- leaves a window in which the
  // straggler still believes the generation is its own and decrements a counter
  // that was just zeroed, wrapping it to UINT32_MAX.
  //
  // Zeroing these lets a fresh blob start from "no per-core preparation, no
  // releaser" instead of inheriting a dead generation's answer.
  //
  // Re-publication is NOT symmetric, and the asymmetry is a known limit rather
  // than an oversight. Seal mode is set-only and monotone, so any facade that
  // still needs per-core preparation re-asserts it on its next
  // setSealMode()/setPrepareCodeCallback(), and init() re-asserts the owner's.
  // The releaser count is only re-published by init(), and only for the owner's
  // own releaseFn_: bind() runs once per facade, so a PEER facade that wired a
  // releaser before the re-init is not restored into the new generation's
  // count. Production keeps one facade per blob
  // (EJitCompileDriver::sharedPool_), which makes that unreachable; see
  // syncIcacheReleaserCount() for what closing it properly would take.
  // A fresh generation starts with an empty table, so nothing is armed.
  st->icacheArmed.storeRelaxed(0);
  st->icachePerCorePrepare.storeRelaxed(0);
  st->icacheReleasersWired.storeRelaxed(0);
  for (uint32_t i = 0; i < kEJitSharedMaxFuncIndex; ++i)
    st->inFlight[i].storeRelaxed(0);
  st->requestAttemptsEnabled.storeRelaxed(requestAttemptsEnabled ? 1u : 0u);
  st->attemptLock.storeRelaxed(0);
  st->attemptLiveCount.storeRelaxed(0);
  st->attemptHighWater.storeRelaxed(0);
  st->attemptFreeCursor.storeRelaxed(0);
  st->attemptRejectedFull.storeRelaxed(0);
  st->attemptRejectedBusy.storeRelaxed(0);
  st->attemptRejectedStale.storeRelaxed(0);
  st->attemptRejectedToken.storeRelaxed(0);
  st->attemptResumed.storeRelaxed(0);
  st->attemptCoalesced.storeRelaxed(0);
  st->candidateBudgetSuppressed.storeRelaxed(0);
  st->candidateBudgetEvicted.storeRelaxed(0);
  st->candidateBudgetRetained.storeRelaxed(0);
  st->admissionResumed.storeRelaxed(0);
  st->admissionWaiting.storeRelaxed(0);
  for (uint32_t &Head : st->attemptFunctionHeads) Head = 0;
  st->attemptHistoryWrite.storeRelaxed(0);
  st->attemptHistoryCount.storeRelaxed(0);
  st->nextAttemptToken.storeRelaxed(nextAttemptToken);
  for (uint32_t I = 0; I < kEJitSharedRequestAttemptCapacity; ++I) {
    EJitSharedRequestAttempt &A = st->requestAttempts[I];
    A.token.storeRelaxed(0);
    A.generation.storeRelaxed(0);
    A.funcIndex.storeRelaxed(0);
    A.flags.storeRelaxed(0);
    A.terminalReason.storeRelaxed(0);
    A.numDims = 0;
    A.boundCount = 0;
    A.nextForFunction = 0;
    A.fallbackPtr = 0;
    for (uint32_t D = 0; D < kEJitSharedMaxDims; ++D) {
      A.dims[D] = {};
      A.versions[D] = 0;
    }
    for (EJitBoundPtrDescriptor &Bound : A.boundPointers)
      Bound = {};
  }
  for (uint32_t I = 0; I < kEJitSharedRequestHistoryCapacity; ++I) {
    EJitSharedRequestAttemptHistory &H = st->requestHistory[I];
    H.token.storeRelaxed(0);
    H.generation.storeRelaxed(0);
    H.funcIndex.storeRelaxed(0);
    H.terminalReason.storeRelaxed(0);
  }
  for (uint32_t I = 0;
       I < kEJitSharedRepresentativeCommandCapacity; ++I) {
    EJitSharedRepresentativeCommand &C = st->representativeCommands[I];
    C.state.storeRelaxed(
        static_cast<uint32_t>(EJitSharedRepresentativeCommandState::Free));
    C.abandoned.storeRelaxed(0);
    C.requesterReleased.storeRelaxed(1);
    C.kind = 0;
    C.generation = 0;
    C.requesterCore = kEJitInvalidCoreId;
    C.funcIndex = 0;
    C.numDims = 0;
    C.boundCount = 0;
    // The command epoch is deliberately not reset. A stale requester from a
    // previous generation must never acquire the same slot incarnation after
    // owner re-initialization.
    C.incarnation.storeRelaxed(0);
    C.recycleLease.storeRelaxed(0);
    for (uint32_t D = 0; D < kEJitSharedMaxDims; ++D) {
      C.dims[D] = {};
      C.versions[D] = 0;
      C.resultVersions[D] = 0;
    }
    C.attemptToken = 0;
    C.dispatchCount = 0;
    C.dispatchLimit = 0;
    C.dispatchQuotaEnd = 0;
    C.dispatchClosedQuota = 0;
    C.dispatchBucketIndex = kEJitSharedCacheBuckets;
    C.dispatchSlotIndex = kEJitSharedCacheSlots;
    C.reserved = 0;
    C.resultCode = 0;
    C.resultGeneration = 0;
    C.resultT1DispatchCount = 0;
    C.resultT1QuotaEnd = 0;
    C.resultT1DispatchLimit = 0;
  }
  for (uint32_t i = 0; i < kEJitSharedQueueSlots; ++i) {
    st->ring[i].sequence.storeRelaxed(i); // Vyukov initial sequence = index
  }
  st->enqueuePos.storeRelaxed(0);
  st->dequeuePos.storeRelaxed(0);
  st->counters.cacheHits.storeRelaxed(0);
  st->counters.asyncCompiles.storeRelaxed(0);
  st->counters.asyncEnqueues.storeRelaxed(0);
  st->counters.alreadyPending.storeRelaxed(0);
  st->counters.queueFull.storeRelaxed(0);
  st->counters.compileFailed.storeRelaxed(0);
  st->counters.publishFailed.storeRelaxed(0);
  st->counters.instanceDisabled.storeRelaxed(0);
  st->counters.instanceDisabledPreActivate.storeRelaxed(0);
  st->counters.executePrepareFailed.storeRelaxed(0);
  st->counters.tier1Compiles.storeRelaxed(0);
  st->counters.tier2Compiles.storeRelaxed(0);
  st->counters.profileMergeFails.storeRelaxed(0);
  // Code-pool stats mirror: zero until the owner publishes the first snapshot
  // after a successful compile (the pools are owner-private and empty at init).
  auto Clear = [](auto &Counter) { Counter.storeRelaxed(0); };
  forEachPoolCounter(Clear, st->codePoolStats);
  forEachPoolCounter(Clear, st->codePoolStats.near);
  forEachPoolCounter(Clear, st->codePoolStats.far);
  st->codePoolStats.near.usesFixedRegion.storeRelaxed(0);
  st->codePoolStats.far.usesFixedRegion.storeRelaxed(0);
  // Per-core, per-pool 4K split readiness (ABI v5). MUST be cleared on every
  // (re)initialization: a stale splitDone bit from an earlier generation would
  // otherwise make a peer skip split_2m_to_4k for a pool the new generation
  // rebuilt, so it would seal pages that were never split. Cleared, the first
  // post-reinit hit re-runs the split on each core.
  for (uint32_t i = 0; i < kEJitSharedPoolSlots; ++i) {
    st->poolSplits[i].poolBase.storeRelaxed(0);
    st->poolSplits[i].splitDoneMask.storeRelaxed(0);
    st->poolSplits[i].splitPreparingMask.storeRelaxed(0);
  }
  st->dump.lock.storeRelaxed(0);
  st->dump.filterEnabled.storeRelaxed(0);
  st->dump.hasDump.storeRelaxed(0);
  st->dump.status.storeRelaxed(0);
  st->dump.filterLen = 0;
  st->dump.resultNameLen = 0;
  st->dump.irSize = 0;
  st->dump.asmSize = 0;
  st->dump.keyHi = 0;
  st->dump.keyLo = 0;
  st->dump.workerCore = kEJitInvalidCoreId;
  st->dump.reserved0 = 0;
  for (uint32_t i = 0; i < kEJitSharedDumpNameBytes; ++i) {
    st->dump.filterName[i] = 0;
    st->dump.resultName[i] = 0;
  }
  for (uint32_t b = 0; b < kEJitSharedCacheBuckets; ++b) {
    st->buckets[b].writeFlag.storeRelaxed(0);
    st->buckets[b].readers.storeRelaxed(0);
    st->buckets[b].publishSeq.storeRelaxed(0); // even => no publish in flight
    // Observed-dispatch exclusion (ABI v22): a reused blob must never inherit a
    // held observation lock from an aborted generation.
    st->buckets[b].observationLock.storeRelaxed(0);
    for (uint32_t s = 0; s < kEJitSharedCacheSlots; ++s) {
      EJitSharedCacheSlot &Slot = st->buckets[b].slots[s];
      Slot.state.storeRelaxed(
          static_cast<uint32_t>(EJitSharedSlotState::Empty));
      Slot.funcIndex = 0;
      Slot.numDims = 0;
      Slot.generation = 0;
      for (uint32_t i = 0; i < 4; ++i) {
        Slot.dims[i] = EJitDimPair{0, 0};
        Slot.versions[i] = 0;
      }
      Slot.identityHash = 0;
      Slot.attemptToken = 0;
      Slot.fnPtr.storeRelaxed(0);
      Slot.executableCoreMask.storeRelaxed(0);
      // Executable-range metadata (ABI v5): cleared so a stale range from an
      // earlier generation can never be read back after a re-init.
      Slot.codeStart = 0;
      Slot.codeSize = 0;
      Slot.poolBase = 0;
      Slot.poolSize = 0;
      Slot.poolId = 0;
      Slot.poolKind = static_cast<uint32_t>(EJitCodePoolKind::Unknown);
      // Runtime-writable ranges (ABI v9): cleared so a re-init never leaves a
      // stale writable extent a peer could enable_rw for retired code.
      Slot.writableCount = 0;
      Slot.requiresPeerEnableRw = 0;
      for (uint32_t i = 0; i < kEJitSharedMaxWritableRanges; ++i) {
        Slot.writableRanges[i].addr = 0;
        Slot.writableRanges[i].size = 0;
      }
      // PGO (§6): clear hitCount + tier so a re-init never leaks stale
      // hotness state or tier-tracking from a prior generation.
      Slot.hitCount.storeRelaxed(0);
      Slot.tier.storeRelaxed(0);
      Slot.postPublishSeen.storeRelaxed(0);
      // Observed Tier-1 dispatch boundary (ABI v21): cleared so a re-init
      // cannot attribute a prior generation's dispatches or quota-end time to
      // a new attempt that reuses this slot address.
      Slot.t1DispatchLimit.storeRelaxed(0);
      Slot.t1SkipRemaining.storeRelaxed(0);
      Slot.representativeT1.storeRelaxed(0);
      Slot.t1DispatchCount.storeRelaxed(0);
      Slot.t1QuotaEnd.storeRelaxed(0);
    }
  }
}
} // namespace

EJitSharedTaskPool::InitResult EJitSharedTaskPool::init() {
#ifdef EJIT_SRE_SHARED_TASKPOOL_PLATFORM
  __atomic_store_n(&EJitCoreId::profileCore, EJitCoreId::current(),
                   __ATOMIC_RELAXED);
#endif
  if (!state_) {
    EJIT_DIAG("shared taskpool init FAILED: no shared state bound");
    return InitResult::NoState;
  }
  EJIT_DIAG("shared taskpool init: state=%p fingerprint=0x%llx",
            static_cast<void *>(state_),
            static_cast<unsigned long long>(regFingerprint_));
#ifdef EJIT_SRE_SHARED_TASKPOOL_WORKER_CORE
  EJIT_DIAG("shared taskpool init: fixed worker core=%u (open election "
            "disabled; this core=%u)",
            kEJitFixedWorkerCore, EJitCoreId::current());
#endif

  // Bounded retry so an in-progress peer never deadlocks us.
  constexpr uint32_t kMaxSpins = 1u << 20;
  for (uint32_t spin = 0; spin < kMaxSpins; ++spin) {
    uint32_t st = state_->initState.loadAcquire();
    switch (static_cast<EJitSharedInitState>(st)) {
    case EJitSharedInitState::Uninitialized: {
      // Fixed worker core: only the designated core may claim the blob. A peer
      // that activates FIRST (bring-up order is unspecified) must not win the
      // election - it waits for the designated core to run its own init, with
      // the same bounded yield protocol the Initializing case uses, so a
      // high-priority peer never starves the designated core. The budget
      // expiring means the deployment never activated the designated core: fail
      // init cleanly (never hang, never silently elect a core the build pinned
      // the worker away from). A peer never counts as an election attempt.
      if (kEJitFixedWorkerCore != kEJitInvalidCoreId &&
          EJitCoreId::current() != kEJitFixedWorkerCore) {
        if (workerIdle_)
          workerIdle_(workerIdleCtx_, 1); // single yield while waiting
        else
          cpuRelax();
        break; // re-observe
      }
      state_->initAttempts.fetchAdd(1);
      uint32_t expected =
          static_cast<uint32_t>(EJitSharedInitState::Uninitialized);
      if (!state_->initState.compareExchange(
              expected,
              static_cast<uint32_t>(EJitSharedInitState::Initializing)))
        break; // lost the race; re-observe.


      // We are the owner. Build the whole blob, then publish Ready LAST.
      uint32_t self = EJitCoreId::current();
      uint32_t nextGen = state_->generation.loadRelaxed() + 1;
      // A previous owner may have stopped while a peer still held a mailbox
      // lease. Cancel those commands, then wait for their requesters to
      // release them before touching the command array or any other shared
      // generation state. Failure is explicit; reinitialization never writes
      // over a live Filling/Running command.
      if (state_->magic == kEJitSharedAbiMagic &&
          state_->abiVersion == kEJitSharedAbiVersion &&
          state_->structSize == sizeof(EJitSharedTaskPoolState)) {
        cancelRepresentativeCommands();
        for (uint32_t Wait = 0; Wait < kMaxSpins &&
                                      !representativeCommandsDrained(); ++Wait)
          workerIdle(1);
        if (!representativeCommandsDrained()) {
          state_->lastInitError.storeRelease(static_cast<uint32_t>(
              EJitSharedInitError::RepresentativeCommandDrainFailed));
          state_->initState.storeRelease(
              static_cast<uint32_t>(EJitSharedInitState::Failed));
          EJIT_DIAG("shared taskpool owner=%u init FAILED: representative "
                    "command drain did not complete",
                    self);
          return InitResult::OwnerFailed;
        }
      }
      // Owner-private batch state must never cross a generation boundary.
      pendingBatchCompiles_.clear();
      pendingPublishes_.clear();
      ownerPgoReady_.clear();
      ownerPgoReadyCount_.storeRelease(0);
      ownerPgoServiced_.storeRelaxed(0);
      autoTier2PublishPending_ = false;
      autoTier2PublishRetryDelay_ = 0;
      uint64_t NextAttemptToken = 0;
      if (state_->magic == kEJitSharedAbiMagic &&
          state_->abiVersion == kEJitSharedAbiVersion &&
          state_->structSize == sizeof(EJitSharedTaskPoolState))
        NextAttemptToken = state_->nextAttemptToken.loadRelaxed();
      initSharedStorage(state_, static_cast<uint32_t>(configuredMode_),
                        pgoEnabled_.loadRelaxed(),
                        tier2Threshold_.loadRelaxed(),
                        pgoSampleInterval_.loadRelaxed(),
                        pgoMaxConcurrentProfiles_.loadRelaxed(),
                        requestAttemptsEnabled_, representativeSharingEnabled_,
                        NextAttemptToken);
      // Empty the shared cell table for the new generation: after a re-init
      // that skipped ownerShutdown the cells hold pointers into the previous
      // generation's code, and a cell carries no epoch to invalidate against.
      icacheDrainAll("owner-init");
      state_->generation.storeRelease(nextGen);
      // Now that the new generation is visible, discard any in-flight count
      // left by drains of the previous one: they will observe the generation
      // change and skip their own decrement, so this cannot be undone by a
      // straggler. Ordering matters -- see initSharedStorage().
      state_->icacheDrainsInFlight.storeRelaxed(0);
      state_->ownerCoreId.storeRelease(self);
      state_->codeSharingEnabled.storeRelease(codeSharingEnabled_ ? 1u : 0u);
      // initSharedStorage() just zeroed these for the new generation, so the
      // owner's own answers have to go back in before any peer can bind and
      // read them. Seal mode / prepareCode decide whether the 0-dim shared
      // scalar may be armed at all, and a releaser wired before election still
      // has to disable the table.
      publishIcachePrepareMode();
      if (releaseFn_)
        state_->icacheReleasersWired.storeRelease(1);
      state_->lastInitError.storeRelease(0);
      state_->workerTaskId.storeRelease(0);
      // Publish the owner's funcIndex/dimType registration digest so peers can
      // reject a divergent mapping before submitting any request (spec §11).
      state_->registrationFingerprint.storeRelease(regFingerprint_);
      state_->magic = kEJitSharedAbiMagic;
      state_->abiVersion = kEJitSharedAbiVersion;
      state_->structSize =
          static_cast<uint32_t>(sizeof(EJitSharedTaskPoolState));

      // Owner-only setup (building the JIT engine) runs HERE: after the blob is
      // built, before the worker exists, and before Ready is published. Both
      // orderings matter -- the worker can compile the instant it starts, and a
      // peer can enqueue the instant it observes Ready. A failure is a clean
      // init failure, exactly like a failed worker start.
      if (ownerElected_ && !ownerElected_(ownerElectedCtx_)) {
        state_->lastInitError.storeRelease(
            static_cast<uint32_t>(EJitSharedInitError::OwnerSetupFailed));
        state_->initState.storeRelease(
            static_cast<uint32_t>(EJitSharedInitState::Failed));
        EJIT_DIAG("shared taskpool owner=%u setup FAILED (engine)", self);
        return InitResult::OwnerFailed;
      }

      // Start the ONE worker (if a starter was injected). A failure here is a
      // clean init failure: record it, publish Failed, and DO NOT pretend JIT
      // is up.
      bool workerOk = true;
      if (workerStart_) {
        uint64_t taskId = 0;
        workerOk = workerStart_(
            workerCtx_, &EJitSharedTaskPool::workerEntryThunk, this, &taskId);
        if (workerOk)
          state_->workerTaskId.storeRelease(taskId);
      }
      if (!workerOk) {
        state_->lastInitError.storeRelease(
            static_cast<uint32_t>(EJitSharedInitError::WorkerStartFailed));
        state_->initState.storeRelease(
            static_cast<uint32_t>(EJitSharedInitState::Failed));
        EJIT_DIAG("shared taskpool owner=%u worker start FAILED", self);
        return InitResult::OwnerFailed;
      }
      isOwner_ = true;
      state_->initState.storeRelease(
          static_cast<uint32_t>(EJitSharedInitState::Ready)); // publish last
      EJIT_DIAG("shared taskpool owner=%u gen=%u ready", self, nextGen);
      return InitResult::BecameOwner;
    }
    case EJitSharedInitState::Initializing:
      // A peer racing the owner yields (not busy-spins) so a high-priority peer
      // never starves the owner core trying to finish init + publish Ready.
      if (workerIdle_)
        workerIdle_(workerIdleCtx_, 1); // single yield while owner publishes
      else
        cpuRelax();
      break;
    case EJitSharedInitState::Ready:
      if (state_->magic != kEJitSharedAbiMagic ||
          state_->abiVersion != kEJitSharedAbiVersion ||
          state_->structSize != sizeof(EJitSharedTaskPoolState)) {
        EJIT_DIAG("shared taskpool attach REJECTED: ABI mismatch "
                  "(magic=0x%x ver=%u size=%u exp_size=%zu)",
                  state_->magic, state_->abiVersion, state_->structSize,
                  sizeof(EJitSharedTaskPoolState));
        return InitResult::AbiMismatch;
      }
      // Registration consistency: a peer whose funcIndex/dimType mapping digest
      // differs from the owner's must NOT submit requests against mismatched
      // indices. Clean-fail instead (the owner itself re-observes its own
      // fingerprint, so this never rejects the owner).
      if (state_->registrationFingerprint.loadAcquire() != regFingerprint_) {
        EJIT_DIAG("shared taskpool attach REJECTED: registration fingerprint "
                  "mismatch (owner=%llu self=%llu)",
                  static_cast<unsigned long long>(
                      state_->registrationFingerprint.loadAcquire()),
                  static_cast<unsigned long long>(regFingerprint_));
        return InitResult::FingerprintMismatch;
      }
      if (state_->representativeSharingEnabled.loadAcquire() !=
          (representativeSharingEnabled_ ? 1u : 0u)) {
        EJIT_DIAG("shared taskpool attach REJECTED: representative policy "
                  "mismatch (owner=%u self=%u)",
                  state_->representativeSharingEnabled.loadAcquire(),
                  representativeSharingEnabled_ ? 1u : 0u);
        return InitResult::PolicyMismatch;
      }
      EJIT_DIAG("shared taskpool attached ready (owner=%u)",
                state_->ownerCoreId.loadAcquire());
      return InitResult::AttachedReady;
    case EJitSharedInitState::Failed:
      EJIT_DIAG("shared taskpool init FAILED: owner reported Failed (err=%u)",
                state_->lastInitError.loadAcquire());
      return InitResult::OwnerFailed;
    case EJitSharedInitState::Stopping:
      EJIT_DIAG("shared taskpool init FAILED: owner is Stopping");
      return InitResult::OwnerFailed;
    }
  }
#ifdef EJIT_SRE_SHARED_TASKPOOL_WORKER_CORE
  // Two causes funnel here under a fixed worker core: the designated core never
  // activated (pool still Uninitialized), or it won the CAS but never reached
  // Ready within the budget (engine build too slow). Both are "the designated
  // owner did not come up" from this peer's point of view.
  EJIT_DIAG("shared taskpool init FAILED: designated worker core=%u did not "
            "reach Ready after spins (state=%u)",
            kEJitFixedWorkerCore, state_->initState.loadAcquire());
#else
  EJIT_DIAG("shared taskpool init FAILED: peer still initializing after spins");
#endif
  return InitResult::InitInProgress; // peer still initializing; pending, no
                                     // hang.
}

void EJitSharedTaskPool::ownerShutdown() {
  // Also invoked by the destructor of a peer whose attach was rejected.
  if (!state_ || !isOwner_)
    return;
  // Disarm this core's L0: its entries hold code pointers about to become
  // invalid. Peers stay armed but cannot match after the epoch bump below.
  gEJitL0State = nullptr;
  state_->dispatchEpoch.fetchAdd(1);
  // Inline-cache cells have no epoch and must be cleared explicitly.
  icacheDrainAll("owner-shutdown");
  EJIT_DIAG("shared taskpool owner shutdown begin");
  // Signal the worker loop to exit, then join it BEFORE returning state to
  // Uninitialized so no worker can touch owner-private state afterwards.
  state_->initState.storeRelease(
      static_cast<uint32_t>(EJitSharedInitState::Stopping));
  // Wake any peer waiting for an owner decision before the worker is joined.
  // A command already running is marked abandoned and is released by the
  // worker after its owner-private callback returns.
  cancelRepresentativeCommands();
  if (workerStop_)
    workerStop_(workerCtx_); // soft-stop + JOIN (no use-after-free).
  // The join acknowledges that no queued or active compiler callback from this
  // generation can still read borrowed objects. Settle every remaining event
  // before owner-private queues and the engine are destroyed.
  cancelAllRequestAttempts(state_->generation.loadAcquire(),
                           EJitRequestAttemptReason::Shutdown);
  // A failed enable_ex may leave linked, non-executable objects queued after
  // the worker's final flush attempt. Drop their owner-private metadata before
  // destroying the engine; shared Pending slots were already drained above.
  for (PendingPublish &P : pendingPublishes_)
    if (releaseFn_)
      releaseFn_(releaseCtx_, P.fn);
  pendingBatchCompiles_.clear();
  pendingPublishes_.clear();
  ownerPgoReady_.clear();
  ownerPgoReadyCount_.storeRelease(0);
  autoTier2PublishPending_ = false;
  autoTier2PublishRetryDelay_ = 0;
  // Release what the election built, between the join and Uninitialized: no
  // compile can be in flight, and no peer can be elected yet. Without this the
  // former owner keeps its engine while a new owner builds another, so the
  // system accumulates one per handoff.
  if (ownerReleased_)
    ownerReleased_(ownerReleasedCtx_);
  state_->ownerCoreId.storeRelease(kEJitInvalidCoreId);
  state_->workerTaskId.storeRelease(0);
  state_->generation.storeRelease(state_->generation.loadRelaxed() + 1);
  state_->initState.storeRelease(
      static_cast<uint32_t>(EJitSharedInitState::Uninitialized));
  isOwner_ = false;
  EJIT_DIAG("shared taskpool owner shutdown complete");
}

//===----------------------------------------------------------------------===//
// Producer path (§5.2).
//===----------------------------------------------------------------------===//
//===----------------------------------------------------------------------===//
// Observed Tier-1 dispatch admission (v21, experimental sharing contract).
//
// The ONLY place a real Tier-1 dispatch is counted. classifyHit() is reached
// once per committed lookup, after every shareability/pointer/peer-preparation
// gate and after the NO_RECLAIM seqlock validated the read, so a lookup that
// was rejected or abandoned consumes no quota and a seqlock retry cannot
// double-count. The CAS caps the count at the frozen limit; the dispatch that
// reaches the limit freezes quotaEnd exactly once.
//
// Attempt isolation: the identity re-check, the admission CAS and the quotaEnd
// freeze must form ONE critical section with respect to cachePublish() /
// cancelRequestAttempt(), otherwise a replacement attempt can absorb a stale
// count or be stamped with the previous attempt's timestamp (R1-1/R2-PR230-02).
// The token build already has that exclusion: the committed lookup holds the
// bucket read token, and a publish drains readers. NO_RECLAIM holds no token and
// must NOT take the bucket writer lock: that sets writeFlag and bumps
// publishSeq, which is exactly what invalidates a concurrent load-only reader
// (R1R-1). It takes the separate leaf observationLock instead (ABI v22), which
// every publish/cancel/reset of the same bucket also takes around its identity
// writes. The lock is released before the Tier-2 enqueue (which takes writeFlag
// and then observationLock in that order), so there is no lock upgrade and no
// reacquisition deadlock.
//===----------------------------------------------------------------------===//
bool EJitSharedTaskPool::captureT1Observation(const EJitSharedCacheSlot &Slot,
                                              SharedLookup &R) const {
  // Active only while the observed contract is armed (online PGO with a
  // nonzero threshold), for a slot that is still a live Instrumented publish
  // carrying an observed quota. A Tier-2 publish, a legacy tokenless publish
  // and a PGO-off pool all leave t1DispatchLimit at 0, so they keep the
  // legacy identity-hit behavior and never report an observed dispatch.
  if (!state_ || state_->pgoEnabled.loadAcquire() == 0 ||
      state_->tier2Threshold.loadAcquire() == 0 ||
      Slot.tier.loadRelaxed() != kEJitTierInstrumented ||
      Slot.t1DispatchLimit.loadRelaxed() == 0)
    return false;
  R.t1Observation = true;
  R.representativeT1 = Slot.representativeT1.loadRelaxed() != 0;
  R.t1SlotAttemptToken = Slot.attemptToken;
  R.t1SlotGeneration = Slot.generation;
  R.t1DispatchCount = Slot.t1DispatchCount.loadRelaxed();
  R.t1QuotaEnd = Slot.t1QuotaEnd.loadRelaxed();
  R.t1DispatchLimit = Slot.t1DispatchLimit.loadRelaxed();
  return true;
}

EJitSharedTaskPool::DispatchSnapshot EJitSharedTaskPool::readRepresentativeDispatch(
    const EJitCompileRequest &Req, DispatchObservation &Out) {
  if (!state_ || !isOwner_ || !Req.attemptToken ||
      Req.generation != state_->generation.loadAcquire() || !versionsCurrent(Req))
    return DispatchSnapshot::Missing;
  const uint32_t Func = stripReqTier(Req.funcIndex);
  const uint32_t Index =
      hashIdentity(Func, Req.dims, Req.numDims) % kEJitSharedCacheBuckets;
  auto &Bucket = state_->buckets[Index];
  if (!bucketTryRead(Bucket))
    return DispatchSnapshot::Busy;
  uint32_t Expected = 0;
  if (!Bucket.observationLock.compareExchange(Expected, 1)) {
    bucketReadRelease(Bucket);
    return DispatchSnapshot::Busy;
  }
  auto Result = DispatchSnapshot::Missing;
  for (uint32_t I = 0; I < kEJitSharedCacheSlots; ++I) {
    const auto &Slot = Bucket.slots[I];
    if (Slot.state.loadRelaxed() !=
            static_cast<uint32_t>(EJitSharedSlotState::Ready) ||
        Slot.attemptToken != Req.attemptToken || Slot.generation != Req.generation ||
        Slot.tier.loadRelaxed() != kEJitTierInstrumented ||
        !Slot.representativeT1.loadRelaxed() ||
        !slotIdentityMatches(Slot, Func, Req.dims, Req.numDims) ||
        !slotVersionsMatch(Slot, Req.versions, Req.numDims))
      continue;
    Out.funcIndex = Func;
    Out.attemptToken = Req.attemptToken;
    Out.generation = Req.generation;
    Out.count = Slot.t1DispatchCount.loadRelaxed();
    Out.limit = Slot.t1DispatchLimit.loadRelaxed();
    Out.closedQuota = Out.limit && Out.count == Out.limit;
    Out.quotaEnd = Out.closedQuota ? Slot.t1QuotaEnd.loadRelaxed() : 0;
    Out.bucketIndex = Index;
    Out.slotIndex = I;
    Result = DispatchSnapshot::Observed;
    break;
  }
  bucketObservationUnlock(Bucket);
  bucketReadRelease(Bucket);
  return Result;
}

void EJitSharedTaskPool::enqueueObservedRepresentativeTier2(
    const DispatchObservation &Obs) {
  if (!state_ || !isOwner_ || !Obs.closedQuota ||
      Obs.funcIndex >= kEJitSharedMaxFuncIndex)
    return;
  SharedLookup Hit;
  Hit.tier2BucketIndex = Obs.bucketIndex;
  Hit.tier2SlotIndex = Obs.slotIndex;
  Hit.tier2AttemptToken = Obs.attemptToken;
  enqueueTier2FromLookup(Hit, nullptr, 0, /*OwnerPriority=*/true);
}

EJitSharedTaskPool::T1DispatchOutcome
EJitSharedTaskPool::admitObservedT1Dispatch(const SharedLookup &Hit,
                                            uint64_t *AdmittedCount) {
  if (AdmittedCount)
    *AdmittedCount = 0;
  if (!Hit.t1Observation || !Hit.slot)
    return T1DispatchOutcome::NotApplicable;
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
  // No read token exists in this build. The caller holds the bucket
  // observationLock, so the identity re-check, admission CAS and freeze cannot
  // interleave with a cancel/republish of the same slot address. Unlike the
  // writer lock this leaves writeFlag/publishSeq untouched, so a concurrent
  // load-only lookup is not invalidated (R1R-1). The observation snapshot always
  // carries the exact coordinates of the publish it was captured from; a hit
  // without them cannot be committed safely.
  if (Hit.tier2BucketIndex >= kEJitSharedCacheBuckets ||
      Hit.tier2SlotIndex >= kEJitSharedCacheSlots)
    return T1DispatchOutcome::IdentityChanged;
#endif
  const T1DispatchOutcome Outcome = admitObservedT1DispatchLocked(Hit);
  if (AdmittedCount &&
      (Outcome == T1DispatchOutcome::Admitted ||
       Outcome == T1DispatchOutcome::FinalAdmitted))
    *AdmittedCount = Hit.slot->t1DispatchCount.loadAcquire();
  return Outcome;
}

EJitSharedTaskPool::T1DispatchOutcome
EJitSharedTaskPool::admitObservedT1DispatchLocked(const SharedLookup &Hit) {
  EJitSharedCacheSlot &Slot = *Hit.slot;
  // Exact-identity guard, evaluated INSIDE the observation exclusion (read token
  // in the token build, bucket observationLock in NO_RECLAIM): the slot cannot
  // be republished between this check and the CAS/freeze below, so a dispatch is
  // never attributed to a replacement attempt and a stale attempt never writes
  // into the replacement's counter or timestamp. The pointer itself is still
  // safe to return (NO_RECLAIM never frees code).
  //
  // The guard re-checks the exact pointer being returned AND the publish
  // identity snapshotted with it, so a NO_RECLAIM republish that landed during
  // the cold peer preparation (mixed pointer/token snapshot) fails closed
  // instead of counting old code against the replacement attempt (R1-3).
  const uint64_t Limit = Slot.t1DispatchLimit.loadAcquire();
  if (Limit == 0 || Slot.attemptToken != Hit.t1SlotAttemptToken ||
      Slot.generation != Hit.t1SlotGeneration ||
      Slot.tier.loadRelaxed() != kEJitTierInstrumented ||
      reinterpret_cast<void *>(Slot.fnPtr.loadAcquire()) != Hit.fnPtr)
    return T1DispatchOutcome::IdentityChanged;
  uint64_t Cur = Slot.t1DispatchCount.loadAcquire();
  if (Cur < Limit &&
      !takeSampleTurn(Slot, state_->pgoSampleInterval.loadAcquire(),
                      /*Exclusive=*/true))
    return T1DispatchOutcome::Skipped;
  for (;;) {
    if (Cur >= Limit)
      return T1DispatchOutcome::Exhausted;
    if (Slot.t1DispatchCount.compareExchange(Cur, Cur + 1))
      break;
  }
  const uint64_t Admitted = Cur + 1;
  if (Admitted == Limit) {
    // The final allowed dispatch freezes the admission boundary exactly once:
    // the CAS above never admits another dispatch past the limit, no later
    // lookup can rewrite this timestamp, and the exclusion above keeps a
    // replacement attempt from being stamped with it. The clock is injectable;
    // when none is configured the timestamp stays 0 (unknown) rather than
    // fabricated. It is a local timestamp source called under the exclusion, so
    // it must not block on another core's cache admission; test clock gates use
    // bounded waits for exactly that reason.
    //
    // Visibility: NO_RECLAIM freezes under the bucket observationLock and
    // enqueueTier2FromLookup() re-reads the frozen fields under that same lock,
    // so a closed-quota lookup either claims after this store (carrying the
    // value) or before the CAS (impossible: it only arms at the limit). The
    // token build holds only a shared read token, so a concurrent closed-quota
    // claim may still win the Tier-2 dedup between the CAS and this store and
    // queue a request with quotaEnd 0; that is reported as an unknown timestamp
    // (FrozenAtQuota + quotaEnd 0), never as a queue/compile time and never as
    // another attempt's value.
    Slot.t1QuotaEnd.storeRelease(traceNow());
    if (!Hit.representativeT1 ||
        !state_->representativeSharingEnabled.loadAcquire())
      EJIT_DIAG("PGO sampling complete func=%u: observed %llu/%llu; routing AOT "
                "until Tier-2 publish",
                Slot.funcIndex, static_cast<unsigned long long>(Admitted),
                static_cast<unsigned long long>(Limit));
    return T1DispatchOutcome::FinalAdmitted;
  }
  return T1DispatchOutcome::Admitted;
}

__attribute__((always_inline)) EJitSharedTaskPool::CompileOrGetResult
EJitSharedTaskPool::classifyHit(SharedLookup Hit,
                                 const EJitBoundPtrDescriptor *boundPointers,
                                 uint32_t boundCount) {
  CompileOrGetResult R;
  if (Hit.pgoSamplingSkipped) {
    R.status = EJitCompileOrGetStatus::AlreadyPending;
    R.fastPathTerminal = true;
    return R;
  }
  if (Hit.lookupContended &&
      state_->representativeSharingEnabled.loadAcquire()) {
    // Publication contention is not evidence of a missing specialization.
    // Stay on AOT for this call instead of classifying/compiling a duplicate.
    R.status = EJitCompileOrGetStatus::AlreadyPending;
    R.fastPathTerminal = true;
    return R;
  }
  const bool WorkerObserves = Hit.representativeT1 &&
      state_->representativeSharingEnabled.loadAcquire() != 0;
  struct ObservationScope {
    EJitSharedCacheBucket *Bucket = nullptr;
    ~ObservationScope() {
      if (Bucket)
        bucketObservationUnlock(*Bucket);
    }
    bool acquire(EJitSharedCacheBucket &B, bool TryOnly) {
      uint32_t Expected = 0;
      if (TryOnly && !B.observationLock.compareExchange(Expected, 1))
        return false;
      if (!TryOnly)
        bucketObservationLock(B);
      Bucket = &B;
      return true;
    }
    void release() {
      if (Bucket) {
        bucketObservationUnlock(*Bucket);
        Bucket = nullptr;
      }
    }
  } Observation;
  uint32_t DispatchMailboxIndex = kEJitSharedRepresentativeCommandCapacity;
  uint64_t DispatchMailboxIncarnation = 0;
  auto CancelDispatchReservation = [&] {
    if (DispatchMailboxIndex < kEJitSharedRepresentativeCommandCapacity)
      cancelRepresentativeDispatch(DispatchMailboxIndex,
                                    DispatchMailboxIncarnation);
    DispatchMailboxIndex = kEJitSharedRepresentativeCommandCapacity;
    DispatchMailboxIncarnation = 0;
  };
  auto DeliverDispatchObservation = [&](bool ClosedQuota) {
    // The same pool tracks the exact quota for independent Tier-1 attempts,
    // but only a bound representative session has an owner that can reply.
    if (!Hit.representativeT1 || WorkerObserves)
      return true;
    if (!Hit.slot || !dispatchObserverFn_)
      return false;
    DispatchObservation Obs;
    Obs.funcIndex = Hit.slot->funcIndex;
    Obs.attemptToken = Hit.t1SlotAttemptToken;
    Obs.generation = Hit.t1SlotGeneration;
    Obs.count = Hit.slot->t1DispatchCount.loadAcquire();
    Obs.limit = Hit.t1DispatchLimit;
    Obs.quotaEnd = ClosedQuota ? Hit.slot->t1QuotaEnd.loadAcquire() : 0;
    Obs.closedQuota = ClosedQuota;
    Obs.bucketIndex = Hit.tier2BucketIndex;
    Obs.slotIndex = Hit.tier2SlotIndex;
    Obs.mailboxIndex = DispatchMailboxIndex;
    Obs.mailboxIncarnation = DispatchMailboxIncarnation;
    const bool Delivered =
        dispatchObserverFn_(dispatchObserverCtx_, Obs);
    // Legacy custom observers consume the reserved lease synchronously; the
    // production representative path above never reserves or waits for one.
    CancelDispatchReservation();
    return Delivered;
  };
  auto RollbackDispatchAdmission = [&](uint64_t AdmittedCount,
                                       bool ClosedQuota) {
    if (!AdmittedCount || !Hit.slot)
      return false;
    uint64_t Expected = AdmittedCount;
    if (!Hit.slot->t1DispatchCount.compareExchange(Expected,
                                                    AdmittedCount - 1)) {
      EJIT_DIAG("representative dispatch reply failed after count advanced "
                "attempt=%llu observed=%llu current=%llu",
                static_cast<unsigned long long>(Hit.t1SlotAttemptToken),
                static_cast<unsigned long long>(AdmittedCount),
                static_cast<unsigned long long>(Expected));
      return false;
    }
    if (ClosedQuota)
      Hit.slot->t1QuotaEnd.storeRelease(0);
    // A rejected dispatch did not execute T1. Retry the sample immediately.
    Hit.slot->t1SkipRemaining.storeRelaxed(0);
    return true;
  };
  // Peer admission is backpressured before the shared count CAS. With every
  // mailbox legitimately held in Filling, no T1 pointer is granted and the
  // caller retries after the slot owners release their leases.
  if (Hit.fnPtr && Hit.t1Observation && Hit.representativeT1 && !WorkerObserves &&
      dispatchObserverFn_ && !isOwner_ &&
      !reserveRepresentativeDispatch(DispatchMailboxIndex,
                                     DispatchMailboxIncarnation)) {
    if (Hit.hasReadToken)
      releaseRead(Hit.bucketIndex);
    R.status = EJitCompileOrGetStatus::AlreadyPending;
    R.fastPathTerminal = true;
    return R;
  }
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
  bool SamplingToken = false;
#endif
  // Experimental observed Tier-1 dispatch contract (v21): commit the granted
  // real dispatch before any pointer is handed back. A lookup whose quota is
  // already closed falls back to AOT instead of executing more Tier-1 code.
  if (Hit.fnPtr && Hit.t1Observation) {
    if (Hit.tier2BucketIndex >= kEJitSharedCacheBuckets ||
        Hit.tier2SlotIndex >= kEJitSharedCacheSlots) {
      if (Hit.hasReadToken)
        releaseRead(Hit.bucketIndex);
      CancelDispatchReservation();
      R.status = EJitCompileOrGetStatus::AlreadyPending;
      R.fastPathTerminal = true;
      return R;
    }
    if (!Observation.acquire(state_->buckets[Hit.tier2BucketIndex],
                             WorkerObserves)) {
      if (Hit.hasReadToken)
        releaseRead(Hit.bucketIndex);
      R.status = EJitCompileOrGetStatus::AlreadyPending;
      R.fastPathTerminal = true;
      return R;
    }
    uint64_t AdmittedCount = 0;
    const auto Outcome = admitObservedT1Dispatch(Hit, &AdmittedCount);
    auto PinSamplingToken = [&] {
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
      // A rejected observation returns no callable pointer, so it must not
      // leave a token for Tier-2 to drain. Pin while observation exclusion
      // still covers this exact slot, before the worker can see quota closed.
      if (samplingAdmissionFn_ && Outcome != T1DispatchOutcome::NotApplicable) {
        state_->buckets[Hit.tier2BucketIndex].readers.fetchAdd(1);
        SamplingToken = true;
      }
#endif
    };
    switch (Outcome) {
    case T1DispatchOutcome::Skipped:
      if (Hit.hasReadToken)
        releaseRead(Hit.bucketIndex);
      CancelDispatchReservation();
      R.status = EJitCompileOrGetStatus::AlreadyPending;
      R.fastPathTerminal = true;
      return R;
    case T1DispatchOutcome::Exhausted:
      // Lost the final admission to a racing core (or the quota closed between
      // the resolve and this commit): grant no Tier-1 pointer, fall back to
      // AOT. No result pointer is handed back, so a read token this lookup
      // still holds must be released here. The queue-full retry is owned by
      // every later closed-quota lookup (resolveMatchedSlot arms it), so this
      // path deliberately does not build a Tier-2 request from a snapshot that
      // may predate the frozen boundary timestamp.
      if (Hit.hasReadToken)
        releaseRead(Hit.bucketIndex);
      CancelDispatchReservation();
      R.status = EJitCompileOrGetStatus::AlreadyPending;
      R.fastPathTerminal = true;
      return R;
    case T1DispatchOutcome::FinalAdmitted:
      // Legacy custom observers acknowledge here. Production uses the shared
      // high-water mark, pinned below before the worker can snapshot it.
      if (!DeliverDispatchObservation(true)) {
        (void)RollbackDispatchAdmission(AdmittedCount, true);
        Observation.release();
        if (Hit.hasReadToken)
          releaseRead(Hit.bucketIndex);
        R.status = EJitCompileOrGetStatus::AlreadyPending;
        R.fastPathTerminal = true;
        return R;
      }
      PinSamplingToken();
      Observation.release();
      // The representative owner claims T2 after it reads the closed quota.
      // Ordinary independent PGO still uses the existing enqueue path.
      if (!WorkerObserves)
        enqueueTier2FromLookup(Hit, boundPointers, boundCount);
      break;
    case T1DispatchOutcome::NotApplicable:
    case T1DispatchOutcome::Admitted:
      // A real granted dispatch below the limit.
      if (!DeliverDispatchObservation(false)) {
        (void)RollbackDispatchAdmission(AdmittedCount, false);
        Observation.release();
        if (Hit.hasReadToken)
          releaseRead(Hit.bucketIndex);
        R.status = EJitCompileOrGetStatus::AlreadyPending;
        R.fastPathTerminal = true;
        return R;
      }
      PinSamplingToken();
      Observation.release();
      break;
    case T1DispatchOutcome::IdentityChanged:
      CancelDispatchReservation();
      if (samplingAdmissionFn_) {
        if (Hit.hasReadToken)
          releaseRead(Hit.bucketIndex);
        R.status = EJitCompileOrGetStatus::AlreadyPending;
        R.fastPathTerminal = true;
        return R; // no unpinned old-session execution in representative mode
      }
      // IdentityChanged: the slot was republished; the validated pointer is
      // still returned (NO_RECLAIM never frees it), but the dispatch is not
      // attributed to the replacement's observation.
      break;
    }
  }
  if (Hit.tier2Arm && !WorkerObserves)
    enqueueTier2FromLookup(Hit, boundPointers, boundCount);
  if (Hit.hasReadToken && Hit.fnPtr) {
    if (Hit.slot)
      markPostPublishSeen(*Hit.slot);
    EJIT_STAT_INC(state_->counters.cacheHits);
    R.status = EJitCompileOrGetStatus::CacheHit;
    R.fnPtr = Hit.fnPtr;
    R.bucketIndex = Hit.bucketIndex;
    R.hasReadToken = true;
    R.fastPathTerminal = true;
    return R;
  }
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
  // Seqlock hit: same terminal CacheHit, but no read token was taken and the
  // bucketIndex is the out-of-range sentinel, so the wrapper's releaseRead()
  // cleanly no-ops. Safe because published code is never freed in this build.
  if (Hit.noTokenHit && Hit.fnPtr) {
    if (Hit.slot)
      markPostPublishSeen(*Hit.slot);
    EJIT_STAT_INC(state_->counters.cacheHits);
    R.status = EJitCompileOrGetStatus::CacheHit;
    R.fnPtr = Hit.fnPtr;
    R.bucketIndex = SamplingToken ? Hit.tier2BucketIndex : Hit.bucketIndex;
    R.hasReadToken = SamplingToken;
    R.fastPathTerminal = true;
    return R;
  }
#endif
  if (Hit.readyButNotShareable) {
    // The work is already done but this core may not read the cross-core
    // pointer; fall back cleanly WITHOUT re-enqueuing (avoids recompile churn).
    R.status = EJitCompileOrGetStatus::OffMode;
    R.readyButNotShareable = true;
    R.fastPathTerminal = true;
    return R;
  }
  if (Hit.pgoSamplingComplete) {
    // Tier-1 has enough data. Do not enter compileOrGet() again: Tier-2 already
    // owns the per-function dedup claim, and the wrapper should execute its AOT
    // fallback until the final code is published.
    R.status = EJitCompileOrGetStatus::AlreadyPending;
    R.fastPathTerminal = true;
    return R;
  }
  // True miss (Ready, enabled, no shareable cached code): the caller must fall
  // through to the compileOrGet() slow path (Off / Sync / Async).
  R.fastPathTerminal = false;
  return R;
}

EJitSharedTaskPool::CompileOrGetResult EJitSharedTaskPool::tryCacheHit(
    uint32_t funcIndex, const EJitDimPair *dims, uint32_t numDims,
    const EJitBoundPtrDescriptor *boundPointers, uint32_t boundCount) {
  if (numDims > kEJitSharedMaxDims || (numDims && !dims) ||
      !validateBoundPtrDescriptors(boundPointers, boundCount)) {
    CompileOrGetResult R;
    R.status = EJitCompileOrGetStatus::InvalidParam;
    R.fastPathTerminal = true;
    return R;
  }
  return tryCacheHitValidated(funcIndex, dims, numDims, boundPointers,
                              boundCount);
}

EJitSharedTaskPool::CompileOrGetResult EJitSharedTaskPool::tryCacheHitValidated(
    uint32_t funcIndex, const EJitDimPair *dims, uint32_t numDims,
    const EJitBoundPtrDescriptor *boundPointers, uint32_t boundCount,
    bool *samplingHit) {
  CompileOrGetResult R;
  if (samplingHit)
    *samplingHit = false;

  // Ready check (§5.2 step 0): a not-yet-Ready pool is a clean fallback and
  // never reads the queue/cache.
  if (!state_ || state_->initState.loadAcquire() != kReady) {
    EJIT_DIAG_VERBOSE("shared taskpool fallback func=%u: not Ready", funcIndex);
    R.status = EJitCompileOrGetStatus::OffMode; // not Ready → clean fallback.
    R.fastPathTerminal = true;
    return R;
  }

  // Instance-enabled check (§5.2 step 0): a disabled dim falls back and never
  // reaches the cache, so a deactivated instance is never served stale code.
  for (uint32_t i = 0; i < numDims; ++i)
    if (!isInstanceEnabled(dims[i].dimType, dims[i].instanceId)) {
      EJIT_DIAG_VERBOSE("shared taskpool disabled func=%u dim[%u]=(%u,%u)",
                        funcIndex, i, dims[i].dimType, dims[i].instanceId);
      R.status = EJitCompileOrGetStatus::InstanceDisabled;
      R.fastPathTerminal = true;
      return R;
    }

  // Cache lookup (§5.2 step 1) — runs BEFORE the Off check, so an already
  // compiled entry is still served even when the pool is globally Off.
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
  SharedLookup Hit = cacheLookupSeq(funcIndex, dims, numDims);
#else
  SharedLookup Hit = cacheLookupDynamic(funcIndex, dims, numDims);
#endif
  // classifyHit() owns the deferred Tier-2 claim (attaching this call's bound
  // descriptors) and, under the observed-dispatch contract, the admission
  // commit that decides whether this lookup may grant the Tier-1 pointer.
  if (samplingHit)
    *samplingHit = Hit.sampling;
  return classifyHit(Hit, boundPointers, boundCount);
}

//===----------------------------------------------------------------------===//
// Fixed-dimension fast cache-hit entries (§5.2 steps 0-1, unrolled). Each
// shares the Ready gate + classifyHit() with tryCacheHit() but the
// instance-enabled check is unrolled and the dim identity is built directly on
// the stack, avoiding variable-length dimension setup.
// Semantics are identical to tryCacheHit() with the matching numDims.
//===----------------------------------------------------------------------===//
EJitSharedTaskPool::CompileOrGetResult
EJitSharedTaskPool::tryCacheHit0D(uint32_t funcIndex) {
  CompileOrGetResult R;
  if (!state_ || state_->initState.loadAcquire() != kReady) {
    R.status = EJitCompileOrGetStatus::OffMode;
    R.fastPathTerminal = true;
    return R;
  }
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
  return classifyHit(cacheLookupSeq(funcIndex, nullptr, 0));
#else
  return classifyHit(cacheLookup(funcIndex, nullptr, 0));
#endif
}

EJitSharedTaskPool::CompileOrGetResult
EJitSharedTaskPool::tryCacheHit1D(uint32_t funcIndex, uint32_t dim0,
                                  uint32_t inst0) {
  CompileOrGetResult R;
  if (!state_ || state_->initState.loadAcquire() != kReady) {
    R.status = EJitCompileOrGetStatus::OffMode;
    R.fastPathTerminal = true;
    return R;
  }
  if (!isInstanceEnabled(dim0, inst0)) {
    R.status = EJitCompileOrGetStatus::InstanceDisabled;
    R.fastPathTerminal = true;
    return R;
  }
  const EJitDimPair dims[] = {{dim0, inst0}};
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
  return classifyHit(cacheLookupSeq(funcIndex, dims, 1));
#else
  return classifyHit(cacheLookup(funcIndex, dims, 1));
#endif
}

EJitSharedTaskPool::CompileOrGetResult
EJitSharedTaskPool::tryCacheHit2D(uint32_t funcIndex, uint32_t dim0,
                                  uint32_t inst0, uint32_t dim1,
                                  uint32_t inst1) {
  CompileOrGetResult R;
  if (!state_ || state_->initState.loadAcquire() != kReady) {
    R.status = EJitCompileOrGetStatus::OffMode;
    R.fastPathTerminal = true;
    return R;
  }
  if (!isInstanceEnabled(dim0, inst0) || !isInstanceEnabled(dim1, inst1)) {
    R.status = EJitCompileOrGetStatus::InstanceDisabled;
    R.fastPathTerminal = true;
    return R;
  }
  const EJitDimPair dims[] = {{dim0, inst0}, {dim1, inst1}};
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
  return classifyHit(cacheLookupSeq(funcIndex, dims, 2));
#else
  return classifyHit(cacheLookup(funcIndex, dims, 2));
#endif
}

EJitSharedTaskPool::CompileOrGetResult
EJitSharedTaskPool::tryCacheHit3D(uint32_t funcIndex, uint32_t dim0,
                                  uint32_t inst0, uint32_t dim1, uint32_t inst1,
                                  uint32_t dim2, uint32_t inst2) {
  CompileOrGetResult R;
  if (!state_ || state_->initState.loadAcquire() != kReady) {
    R.status = EJitCompileOrGetStatus::OffMode;
    R.fastPathTerminal = true;
    return R;
  }
  if (!isInstanceEnabled(dim0, inst0) || !isInstanceEnabled(dim1, inst1) ||
      !isInstanceEnabled(dim2, inst2)) {
    R.status = EJitCompileOrGetStatus::InstanceDisabled;
    R.fastPathTerminal = true;
    return R;
  }
  const EJitDimPair dims[] = {{dim0, inst0}, {dim1, inst1}, {dim2, inst2}};
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
  return classifyHit(cacheLookupSeq(funcIndex, dims, 3));
#else
  return classifyHit(cacheLookup(funcIndex, dims, 3));
#endif
}

EJitSharedTaskPool::CompileOrGetResult
EJitSharedTaskPool::tryCacheHit4D(uint32_t funcIndex, uint32_t dim0,
                                  uint32_t inst0, uint32_t dim1, uint32_t inst1,
                                  uint32_t dim2, uint32_t inst2, uint32_t dim3,
                                  uint32_t inst3) {
  CompileOrGetResult R;
  if (!state_ || state_->initState.loadAcquire() != kReady) {
    R.status = EJitCompileOrGetStatus::OffMode;
    R.fastPathTerminal = true;
    return R;
  }
  if (!isInstanceEnabled(dim0, inst0) || !isInstanceEnabled(dim1, inst1) ||
      !isInstanceEnabled(dim2, inst2) || !isInstanceEnabled(dim3, inst3)) {
    R.status = EJitCompileOrGetStatus::InstanceDisabled;
    R.fastPathTerminal = true;
    return R;
  }
  const EJitDimPair dims[] = {
      {dim0, inst0}, {dim1, inst1}, {dim2, inst2}, {dim3, inst3}};
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
  return classifyHit(cacheLookupSeq(funcIndex, dims, 4));
#else
  return classifyHit(cacheLookup(funcIndex, dims, 4));
#endif
}

EJitSharedTaskPool::CompileOrGetResult
EJitSharedTaskPool::compileOrGet(uint32_t funcIndex, const EJitDimPair *dims,
                                 uint32_t numDims, void *fallback,
                                 const EJitBoundPtrDescriptor *boundPointers,
                                 uint32_t boundCount, uint64_t *outAttemptToken) {
  if (outAttemptToken)
    *outAttemptToken = 0;
  if (numDims > kEJitSharedMaxDims || (numDims && !dims) ||
      !validateBoundPtrDescriptors(boundPointers, boundCount)) {
    CompileOrGetResult R;
    EJIT_DIAG("shared taskpool bound pointer reject func=%u count=%u",
              funcIndex, boundCount);
    R.status = EJitCompileOrGetStatus::InvalidParam;
    R.fnPtr = fallback;
    return R;
  }
  return compileOrGetValidated(funcIndex, dims, numDims, fallback,
                               boundPointers, boundCount, outAttemptToken);
}

EJitSharedTaskPool::CompileOrGetResult
EJitSharedTaskPool::compileOrGetValidated(
    uint32_t funcIndex, const EJitDimPair *dims, uint32_t numDims,
    void *fallback, const EJitBoundPtrDescriptor *boundPointers,
    uint32_t boundCount, uint64_t *outAttemptToken) {
  EJIT_DIAG_VERBOSE("shared taskpool request func=%u dims=%u fallback=%p",
                    funcIndex, numDims, fallback);
  auto R =
      tryCacheHitValidated(funcIndex, dims, numDims, boundPointers, boundCount);
  if (R.fastPathTerminal) {
    // Non-hit terminals surface the caller's fallback pointer (a hit already
    // carries the cached fnPtr + read token).
    if (R.status != EJitCompileOrGetStatus::CacheHit)
      R.fnPtr = fallback;
    return R;
  }
  // True miss: continue the slow path with the caller's fallback.
  R.fnPtr = fallback;
  const bool TrackAttempt = state_->requestAttemptsEnabled.loadAcquire() != 0;
  const bool Representative = representativeEntryEnabled(funcIndex);
  const bool EnqueuePeerCandidate = TrackAttempt && !isOwner_ &&
      Representative;
  if (TrackAttempt && (state_->mode.loadAcquire() !=
                           static_cast<uint32_t>(EJitCompileMode::Async) ||
                       state_->pgoEnabled.loadAcquire() == 0)) {
    EJIT_DIAG("shared request attempts require Async + online PGO func=%u",
              funcIndex);
    R.status = EJitCompileOrGetStatus::OffMode;
    return R;
  }
  // Batched baseline compilation releases the coarse per-function in-flight
  // claim after installing an exact-identity Pending marker. Coalesce only an
  // identical request here so another cell/TRP version of the same function
  // can still enter the batch.
  if (cacheHasPending(funcIndex, dims, numDims)) {
    // A coalesced request still has to reach the group: a non-representative
    // member whose FIRST attempt was coalesced by the representative's pending
    // Tier-1 must still be recorded as a waiter of the group generation (its
    // later wake-up is what turns it into a shared-code consumer).
    if ((!representativeEntryFn_ || Representative) && !EnqueuePeerCandidate &&
        state_->pgoEnabled.loadAcquire() != 0 &&
        samplingAdmissionFn_ &&
        samplingAdmissionFn_(samplingAdmissionCtx_, funcIndex, dims, numDims,
                             boundCount, 0) ==
            SamplingAdmission::WakeTier2) {
      // The member's group already published: enqueue its Tier-2 rather than
      // reporting a coalesced Tier-1 it must not run.
      EJitCompileRequest Wake{};
      if (representativeWakeFn_ &&
          representativeWakeFn_(representativeWakeCtx_, funcIndex, dims, numDims, Wake)) {
        Wake.boundCount = boundCount;
        for (uint32_t I = 0; I < boundCount; ++I)
          Wake.boundPointers[I] = boundPointers[I];
        R.status = enqueueRepresentativeWake(Wake);
        return R;
      }
    }
    EJIT_STAT_INC(state_->counters.alreadyPending);
    R.status = EJitCompileOrGetStatus::AlreadyPending;
    return R;
  }
  // Off mode (§5.2 step 2).
  if (state_->mode.loadAcquire() ==
      static_cast<uint32_t>(EJitCompileMode::Off)) {
    EJIT_DIAG_VERBOSE("shared taskpool fallback func=%u: mode off", funcIndex);
    R.status = EJitCompileOrGetStatus::OffMode;
    return R;
  }
  // Dedup + enqueue (§5.2 step 3) — Async path. Claim the per-function
  // in-flight slot BEFORE staged-PGO admission. Otherwise a request already in
  // the queue makes us log "profile start 0/N", only for dedupMark below to
  // reject it and immediately log "profile aborted" even though no profiling
  // ever started.
  const bool pgoForRequest = state_->pgoEnabled.loadAcquire() != 0;
  const uint32_t gen = state_->generation.loadAcquire();
  EJitCompileRequest Req{};
  Req.funcIndex = pgoForRequest
                      ? encodeReqTier(funcIndex, kEJitTierInstrumented)
                      : funcIndex;
  Req.numDims = numDims;
  Req.fallbackPtr = reinterpret_cast<uintptr_t>(fallback);
  Req.generation = gen;
  for (uint32_t i = 0; i < numDims; ++i) {
    Req.dims[i] = dims[i];
    Req.versions[i] = instanceVersion(dims[i].dimType, dims[i].instanceId);
  }
  Req.boundCount = boundCount;
  for (uint32_t i = 0; i < boundCount; ++i)
    Req.boundPointers[i] = boundPointers[i];
  if (EnqueuePeerCandidate) {
    if (funcIndex >= kEJitSharedMaxFuncIndex) {
      R.status = EJitCompileOrGetStatus::InvalidParam;
      return R;
    }
    if (state_->inFlight[funcIndex].loadAcquire()) {
      EJIT_STAT_INC(state_->counters.alreadyPending);
      R.status = EJitCompileOrGetStatus::AlreadyPending;
      return R;
    }
    Req.funcIndex = encodeReqTier(funcIndex, kEJitTierCandidate);
    bool Coalesced = false;
    bool BudgetRejected = false;
    const uint64_t Token =
        beginRequestAttempt(Req, true, true, &Coalesced, &BudgetRejected);
    if (!Token) {
      if (BudgetRejected) {
        R.status = EJitCompileOrGetStatus::PgoAdmissionDeferred;
        return R;
      }
      if (Coalesced) {
        EJIT_STAT_INC(state_->counters.alreadyPending);
        R.status = EJitCompileOrGetStatus::AlreadyPending;
        return R;
      }
      state_->pgoDeferredMisses.fetchAdd(1);
      R.status = EJitCompileOrGetStatus::PgoAdmissionDeferred;
      return R;
    }
    if (outAttemptToken)
      *outAttemptToken = Token;
    EJIT_STAT_INC(state_->counters.asyncEnqueues);
    R.status = EJitCompileOrGetStatus::EnqueuedPending;
    return R;
  }
  if (TrackAttempt) {
    bool Coalesced = false;
    bool BudgetRejected = false;
    Req.attemptToken = beginRequestAttempt(Req, pgoForRequest, false,
                                           &Coalesced, &BudgetRejected);
    if (BudgetRejected) {
      R.status = EJitCompileOrGetStatus::PgoAdmissionDeferred;
      return R;
    }
    if (Coalesced) {
      EJIT_STAT_INC(state_->counters.alreadyPending);
      R.status = EJitCompileOrGetStatus::AlreadyPending;
      return R;
    }
    if (!Req.attemptToken) {
      // Count the precise rejection at allocation; do not flood business or
      // maintenance loops with a log for every miss while the table is full.
      R.status = EJitCompileOrGetStatus::QueueFullFallback;
      return R;
    }
  }
  const uint64_t Claim = Req.attemptToken ? Req.attemptToken : gen;
  switch (dedupMark(funcIndex, Claim)) {
  case EJitDedupResult::AlreadyPending:
    acknowledgeRequestAttemptQueueDrop(Req.attemptToken,
                                       EJitRequestAttemptReason::Cancelled);
    EJIT_STAT_INC(state_->counters.alreadyPending);
    EJIT_DIAG_VERBOSE("shared taskpool coalesced func=%u: already pending",
                      funcIndex);
    R.status = EJitCompileOrGetStatus::AlreadyPending;
    return R;
  case EJitDedupResult::InvalidFuncIndex:
    acknowledgeRequestAttemptQueueDrop(Req.attemptToken,
                                       EJitRequestAttemptReason::Cancelled);
    EJIT_DIAG("shared taskpool reject func=%u: out of range", funcIndex);
    R.status = EJitCompileOrGetStatus::InvalidParam;
    return R;
  case EJitDedupResult::Claimed:
    break;
  }

  bool newlyAdmitted = false;
  // Representative sharing: ask the owner-owned group registry FIRST. A member
  // whose candidate group already owns its ONE representative sampling session
  // is deferred here, so it never takes a personal PGO admission, never claims
  // the per-function in-flight slot and never enters the queue. The hook is
  // unset by default, so a pool without representative sharing keeps the exact
  // legacy path.
  if ((!representativeEntryFn_ || Representative) && pgoForRequest &&
      samplingAdmissionFn_) {
    const SamplingAdmission Admission =
        samplingAdmissionFn_(samplingAdmissionCtx_, funcIndex, dims, numDims,
                             boundCount, Req.attemptToken);
    if (Admission == SamplingAdmission::Classify) {
      Req.funcIndex = encodeReqTier(funcIndex, kEJitTierCandidate);
      if (candidateClassifyFn_ && versionsCurrent(Req) && queuePush(Req)) {
        EJIT_STAT_INC(state_->counters.asyncEnqueues);
        R.status = EJitCompileOrGetStatus::EnqueuedPending;
        return R;
      }
      dedupClear(funcIndex, Claim);
      acknowledgeRequestAttemptQueueDrop(Req.attemptToken,
                                         EJitRequestAttemptReason::QueueFailure);
      R.status = EJitCompileOrGetStatus::QueueFullFallback;
      return R;
    }
    if (Admission == SamplingAdmission::WakeTier2) {
      // A represented member with NO sampling session of its own whose group has
      // already published the shared profile. It must not compile a private
      // Tier-1: the wake-up callback supplies its Tier-2 request, which consumes
      // the group bundle. No sampling admission is taken.
      dedupClear(funcIndex, Claim);
      acknowledgeRequestAttemptQueueDrop(Req.attemptToken,
                                         EJitRequestAttemptReason::Cancelled);
      EJitCompileRequest Wake{};
      if (representativeWakeFn_ &&
          representativeWakeFn_(representativeWakeCtx_, funcIndex, dims, numDims, Wake)) {
        Wake.boundCount = boundCount;
        for (uint32_t I = 0; I < boundCount; ++I)
          Wake.boundPointers[I] = boundPointers[I];
        R.status = enqueueRepresentativeWake(Wake);
        return R;
      }
      R.status = EJitCompileOrGetStatus::PgoAdmissionDeferred;
      return R;
    }
    if (Admission == SamplingAdmission::Deny) {
      dedupClear(funcIndex, Claim);
      acknowledgeRequestAttemptQueueDrop(Req.attemptToken,
                                         EJitRequestAttemptReason::Cancelled);
      R.status = EJitCompileOrGetStatus::PgoAdmissionDeferred;
      return R;
    }
  }
  if (pgoForRequest &&
      !admitPgoFunction(funcIndex, newlyAdmitted, Req.attemptToken)) {
    // All profiling slots are occupied. Keep this miss on the AOT fallback
    // and do not add work to the compiler queue.
    dedupClear(funcIndex, Claim);
    acknowledgeRequestAttemptQueueDrop(Req.attemptToken,
                                       EJitRequestAttemptReason::Cancelled);
    R.status = EJitCompileOrGetStatus::PgoAdmissionDeferred;
    return R;
  }
#ifdef EJIT_SRE_TASKPOOL_TESTING
  if (pgoForRequest && pgoAdmissionTestHook_)
    pgoAdmissionTestHook_(pgoAdmissionTestHookCtx_);
#endif
  if (!versionsCurrent(Req) || state_->generation.loadAcquire() != gen) {
    dedupClear(funcIndex, Claim);
    acknowledgeRequestAttemptQueueDrop(
        Req.attemptToken, EJitRequestAttemptReason::LifecycleChanged);
    if (newlyAdmitted && !Req.attemptToken)
      finishPgoFunction(funcIndex, /*completed=*/false,
                        "lifecycle-changed-during-admission");
    EJIT_DIAG(
        "shared taskpool async bound request drop func=%u: lifecycle changed",
        funcIndex);
    R.status = EJitCompileOrGetStatus::CompileFailed;
    return R;
  }
  // Inline owner classification temporarily clears QueueOwned while it borrows
  // the candidate configuration. Re-acquire that shared ownership before the
  // real Tier-1 request becomes visible to the owner worker; a cancellation or
  // re-init cannot retire the borrow in the enqueue window.
  if (Req.attemptToken && !markRequestAttemptQueued(Req.attemptToken)) {
    dedupClear(funcIndex, Claim);
    acknowledgeRequestAttemptQueueDrop(
        Req.attemptToken, EJitRequestAttemptReason::Cancelled);
    R.status = EJitCompileOrGetStatus::PgoAdmissionDeferred;
    return R;
  }
  if (!queuePush(Req)) {
    dedupClear(funcIndex, Claim); // queue full -> roll back in-flight.
    acknowledgeRequestAttemptQueueDrop(Req.attemptToken,
                                       EJitRequestAttemptReason::QueueFailure);
    if (newlyAdmitted && !Req.attemptToken)
      finishPgoFunction(funcIndex, /*completed=*/false, "tier1-queue-full");
    EJIT_STAT_INC(state_->counters.queueFull);
    EJIT_DIAG("shared taskpool fallback func=%u: queue full", funcIndex);
    R.status = EJitCompileOrGetStatus::QueueFullFallback;
    return R;
  }
  EJIT_STAT_INC(state_->counters.asyncEnqueues);
  if (outAttemptToken)
    *outAttemptToken = Req.attemptToken;
  EJIT_DIAG_VERBOSE("shared taskpool enqueued func=%u gen=%u attempt=%llu",
                    funcIndex, gen,
                    static_cast<unsigned long long>(Req.attemptToken));
  R.status = EJitCompileOrGetStatus::EnqueuedPending;
  return R;
}

//===----------------------------------------------------------------------===//
// Consumer path (§5.3) — runs on the single owner worker (or a test driver).
//===----------------------------------------------------------------------===//
void EJitSharedTaskPool::publishCodePoolStats() {
  if (!state_ || !codePoolStatsFn_)
    return;
  EJitCodePoolStatsOut s{};
  if (!codePoolStatsFn_(codePoolStatsCtx_, &s))
    return;
  auto Store = [](auto &Dst, uint64_t V) { Dst.storeRelaxed(V); };
  // Older v18 readers still consume the stored aggregate.
  forEachPoolCounter(Store, state_->codePoolStats, s);
  forEachPoolCounter(Store, state_->codePoolStats.near, s.near);
  forEachPoolCounter(Store, state_->codePoolStats.far, s.far);
  // Placement mode bits (outside the nine-counter visitor).
  state_->codePoolStats.near.usesFixedRegion.storeRelaxed(
      s.near.usesFixedRegion);
  state_->codePoolStats.far.usesFixedRegion.storeRelaxed(
      s.far.usesFixedRegion);
}

void EJitSharedTaskPool::compilePendingBatchRequests() {
  if (pendingBatchCompiles_.empty())
    return;

  std::stable_sort(
      pendingBatchCompiles_.begin(), pendingBatchCompiles_.end(),
      [](const PendingBatchCompile &A, const PendingBatchCompile &B) {
        // Layout specializations lexicographically by dimensions. In the
        // product mapping this is cell first and TRP second; the same rule
        // remains deterministic for 0D, 1D, and future wider identities.
        for (uint32_t I = 0; I < kEJitSharedMaxDims; ++I) {
          const bool AHas = I < A.req.numDims;
          const bool BHas = I < B.req.numDims;
          if (AHas != BHas)
            return !AHas;
          if (!AHas)
            break;
          if (A.req.dims[I].dimType != B.req.dims[I].dimType)
            return A.req.dims[I].dimType < B.req.dims[I].dimType;
          if (A.req.dims[I].instanceId != B.req.dims[I].instanceId)
            return A.req.dims[I].instanceId < B.req.dims[I].instanceId;
        }
        const uint32_t AFunc = stripReqTier(A.req.funcIndex);
        const uint32_t BFunc = stripReqTier(B.req.funcIndex);
        if (AFunc != BFunc)
          return AFunc < BFunc;
        return decodeReqTier(A.req.funcIndex) < decodeReqTier(B.req.funcIndex);
      });

  std::vector<PendingBatchCompile> Batch;
  Batch.swap(pendingBatchCompiles_);
#ifdef EJIT_DIAG_ENABLE
  if (gEJitDiagLevel >= EJIT_LOG_LVL_DEBUG) {
    size_t Dim0Groups = 0;
    bool HavePrevious = false;
    bool PreviousHasDim0 = false;
    EJitDimPair Previous{};
    for (const PendingBatchCompile &P : Batch) {
      const bool HasDim0 = P.req.numDims != 0;
      const bool Same =
          HavePrevious && HasDim0 == PreviousHasDim0 &&
          (!HasDim0 || (Previous.dimType == P.req.dims[0].dimType &&
                        Previous.instanceId == P.req.dims[0].instanceId));
      if (!Same) {
        ++Dim0Groups;
        Previous = HasDim0 ? P.req.dims[0] : EJitDimPair{};
      }
      HavePrevious = true;
      PreviousHasDim0 = HasDim0;
    }
    EJIT_DIAG_DEBUG("shared worker batch layout: requests=%zu dim0Groups=%zu",
                    Batch.size(), Dim0Groups);
  }
#endif
  for (const PendingBatchCompile &P : Batch) {
    runCompile(P.req, P.hasSharedMarker);
    // Sorted batch compilation happens inside one publish worker step. Yield
    // between expensive ORC compilations just as the normal queue loop does.
    workerThrottle();
  }
}

bool EJitSharedTaskPool::flushPendingPublishes(bool compileBatchRequests) {
  if (compileBatchRequests)
    compilePendingBatchRequests();
  if (!codeBatchFlushFn_)
    return pendingPublishes_.empty() && pendingBatchCompiles_.empty();
  if (!codeBatchFlushFn_(codeBatchCtx_)) {
    EJIT_DIAG("shared worker batch enable failed: pending=%zu",
              pendingPublishes_.size());
    return false;
  }

  [[maybe_unused]] size_t Published = 0;
  [[maybe_unused]] size_t Dropped = 0;
  std::vector<PendingPublish> Retry;
  for (PendingPublish &P : pendingPublishes_) {
    const uint32_t Tier = decodeReqTier(P.req.funcIndex);
    const uint32_t FuncIndex = stripReqTier(P.req.funcIndex);
    EJitCompiledCodeInfo Info{};
    bool Ready = !codeReadyFn_ || codeReadyFn_(codeBatchCtx_, P.fn);
    bool HasRange =
        Ready && codeRangeFn_ && codeRangeFn_(codeRangeCtx_, P.fn, &Info);
    EJitPublishStatus PS =
        Ready && requestAttemptCanPublish(P.req.attemptToken)
            ? cachePublish(P.req, P.fn, HasRange ? &Info : nullptr,
                           Tier == kEJitTierPgoUse)
            : EJitPublishStatus::Failed;
    if (PS == EJitPublishStatus::Published) {
      ++Published;
      EJIT_STAT_INC(state_->counters.asyncCompiles);
      if (publishFn_)
        publishFn_(publishCtx_, P.req, true);
      if (Tier == kEJitTierInstrumented) {
        EJIT_STAT_INC(state_->counters.tier1Compiles);
        EJIT_DIAG("PGO Tier-1 batch published func=%u: collecting 0/%u hits",
                  FuncIndex, state_->tier2Threshold.loadAcquire());
      } else if (Tier == kEJitTierPgoUse) {
        EJIT_STAT_INC(state_->counters.tier2Compiles);
        finishPgoFunction(FuncIndex, /*completed=*/true, nullptr,
                          P.req.attemptToken);
        settleRequestAttemptPublication(P.req.attemptToken, true,
                                        EJitRequestAttemptReason::Published);
      } else {
        settleRequestAttemptPublication(P.req.attemptToken, true,
                                        EJitRequestAttemptReason::Published);
      }
    } else if (Tier == kEJitTierPgoUse && PS == EJitPublishStatus::Failed &&
               requestAttemptCanPublish(P.req.attemptToken)) {
      // The linked Tier-2 code is already executable, but publishing the
      // replacement pointer failed transiently. Keep both the owner-private
      // result and the PGO admission; the live shared slot still points at
      // Tier-1 and a later explicit publish can retry without recompiling.
      Retry.push_back(P);
      EJIT_STAT_INC(state_->counters.publishFailed);
      EJIT_DIAG("PGO Tier-2 publish deferred func=%u; Tier-1 remains active",
                FuncIndex);
      continue;
    } else {
      ++Dropped;
      cacheDropPending(P.req, P.fn);
      if (publishFn_)
        publishFn_(publishCtx_, P.req, false);
      if (P.req.generation == state_->generation.loadAcquire() &&
          (Tier == kEJitTierInstrumented || Tier == kEJitTierPgoUse))
        finishPgoFunction(FuncIndex, /*completed=*/false, nullptr,
                          P.req.attemptToken);
      (void)cancelRequestAttempt(
          P.req.attemptToken, PS == EJitPublishStatus::VersionMismatch
                                  ? EJitRequestAttemptReason::LifecycleChanged
                                  : EJitRequestAttemptReason::PublishFailure);
      if (releaseFn_)
        releaseFn_(releaseCtx_, P.fn);
      if (PS == EJitPublishStatus::VersionMismatch)
        EJIT_STAT_INC(state_->counters.compileFailed);
      else
        EJIT_STAT_INC(state_->counters.publishFailed);
    }
    // Staged entries clear this at staging time; unstaged overflow/failure
    // entries retain it until here. Generation-aware CAS makes both safe.
    dedupClear(P.req.funcIndex,
               P.req.attemptToken ? P.req.attemptToken : P.req.generation);
  }
  [[maybe_unused]] const size_t Total = pendingPublishes_.size();
  pendingPublishes_.swap(Retry);
  publishCodePoolStats();
  EJIT_DIAG_VERBOSE("shared worker batch publish: total=%zu published=%zu "
                    "dropped=%zu retry=%zu",
                    Total, Published, Dropped, pendingPublishes_.size());
  return Dropped == 0 && pendingPublishes_.empty();
}

bool EJitSharedTaskPool::serviceCodeBatchRequest() {
#ifdef EJIT_CODE_POOL_BATCHED_PUBLISH
  uint32_t Expected =
      static_cast<uint32_t>(EJitCodeBatchRequestState::Requested);
  if (state_->codeBatchRequestState.loadRelaxed() != Expected ||
      !state_->codeBatchRequestState.compareExchange(
          Expected, static_cast<uint32_t>(EJitCodeBatchRequestState::Running)))
    return false;
  // Include every request that was already queued when this explicit publish
  // began, but do not chase producers indefinitely. pollOne() drains compact
  // requests into owner-private storage, where the subsequent flush sorts them
  // by dimensions before ORC/JITLink allocation.
  uint32_t Queued =
      state_->enqueuePos.loadAcquire() - state_->dequeuePos.loadAcquire();
  Queued = std::min(Queued, kEJitSharedQueueSlots) + ownerPgoReady_.size();
  while (Queued-- != 0 && pollOne()) {
    // Explicit publication may drain several queued requests inside one
    // worker step. Preserve the normal per-request scheduling gap.
    workerThrottle();
  }
  autoTier2PublishPending_ = false;
  autoTier2PublishRetryDelay_ = 0;
  const bool Ok = flushPendingPublishes();
  if (!Ok && std::any_of(pendingPublishes_.begin(), pendingPublishes_.end(),
                        [&](const PendingPublish &P) {
                          return representativeEntryEnabled(P.req.funcIndex);
                        })) {
    autoTier2PublishPending_ = !pendingPublishes_.empty();
    autoTier2PublishRetryDelay_ = 8;
  }
  state_->codeBatchRequestState.storeRelease(
      static_cast<uint32_t>(Ok ? EJitCodeBatchRequestState::Succeeded
                               : EJitCodeBatchRequestState::Failed));
  return true;
#else
  return false;
#endif
}

bool EJitSharedTaskPool::serviceAutoTier2Publish() {
#ifndef EJIT_CODE_POOL_BATCHED_PUBLISH
  return false;
#else
  if (!autoTier2PublishPending_ || !state_)
    return false;
  if (autoTier2PublishRetryDelay_) {
    --autoTier2PublishRetryDelay_;
    return false;
  }
  // Representative T2 releases an admission before member work may begin.
  // Legacy PGO still honors the finite queue prefix at the first linked T2;
  // the serial-number comparison also handles the uint32_t position wrap.
  const uint32_t Dequeued = state_->dequeuePos.loadAcquire();
  const bool Representative = std::any_of(
      pendingPublishes_.begin(), pendingPublishes_.end(),
      [&](const PendingPublish &P) {
        return representativeEntryEnabled(P.req.funcIndex);
      });
  if (!Representative &&
      static_cast<int32_t>(Dequeued - autoTier2PublishBoundary_) < 0)
    return false;

  autoTier2PublishPending_ = false;
  EJIT_DIAG("PGO Tier-2 publish boundary reached: auto-publishing %zu linked "
            "version(s), queued_after=%u",
            pendingPublishes_.size(),
            state_->enqueuePos.loadAcquire() - Dequeued);
  if (!flushPendingPublishes(/*compileBatchRequests=*/false)) {
    // A temporary seal/publication failure must not strand the sampling
    // admission. Retain the compiled object, not another compilation request.
    autoTier2PublishPending_ = Representative && !pendingPublishes_.empty();
    autoTier2PublishRetryDelay_ = autoTier2PublishPending_ ? 8 : 0;
    EJIT_DIAG("PGO Tier-2 auto-publish failed: pending=%zu retry=%s",
              pendingPublishes_.size(), Representative ? "worker" : "explicit");
    // This attempt gets the normal worker throttle. Backoff turns let other
    // compiles progress while the platform cannot seal this batch.
  }
  return true;
#endif
}

bool EJitSharedTaskPool::requestCodeBatchFlushAndWait() {
#ifndef EJIT_CODE_POOL_BATCHED_PUBLISH
  return false;
#else
  if (!state_ || state_->initState.loadAcquire() !=
                     static_cast<uint32_t>(EJitSharedInitState::Ready))
    return false;
  const uint32_t Generation = state_->generation.loadAcquire();
  constexpr uint32_t MaxWaits = 1u << 20;

  uint32_t Wait = 0;
  for (; Wait < MaxWaits; ++Wait) {
    uint32_t Unlocked = 0;
    if (state_->codeBatchRequestLock.compareExchange(Unlocked, 1))
      break;
    if (workerIdle_)
      workerIdle_(workerIdleCtx_, 1);
    else
      cpuRelax();
  }
  if (Wait == MaxWaits)
    return false;

  uint32_t RequestState = state_->codeBatchRequestState.loadAcquire();
  if (RequestState !=
          static_cast<uint32_t>(EJitCodeBatchRequestState::Requested) &&
      RequestState != static_cast<uint32_t>(EJitCodeBatchRequestState::Running))
    state_->codeBatchRequestState.storeRelease(
        static_cast<uint32_t>(EJitCodeBatchRequestState::Requested));

  bool Ok = false;
  for (Wait = 0; Wait < MaxWaits; ++Wait) {
    if (state_->generation.loadAcquire() != Generation ||
        state_->initState.loadAcquire() !=
            static_cast<uint32_t>(EJitSharedInitState::Ready))
      break;
    RequestState = state_->codeBatchRequestState.loadAcquire();
    if (RequestState ==
            static_cast<uint32_t>(EJitCodeBatchRequestState::Succeeded) ||
        RequestState ==
            static_cast<uint32_t>(EJitCodeBatchRequestState::Failed)) {
      Ok = RequestState ==
           static_cast<uint32_t>(EJitCodeBatchRequestState::Succeeded);
      state_->codeBatchRequestState.storeRelaxed(
          static_cast<uint32_t>(EJitCodeBatchRequestState::Idle));
      break;
    }
    if (workerIdle_)
      workerIdle_(workerIdleCtx_, 1);
    else
      cpuRelax();
  }
  state_->codeBatchRequestLock.storeRelease(0);
  return Ok;
#endif
}

bool EJitSharedTaskPool::readCodePoolStats(EJitCodePoolStatsOut *out) const {
  if (!state_ || !out)
    return false;
  auto Read = [](uint64_t &Dst, const auto &Src) { Dst = Src.loadRelaxed(); };
  forEachPoolCounter(Read, out->near, state_->codePoolStats.near);
  forEachPoolCounter(Read, out->far, state_->codePoolStats.far);
  out->near.usesFixedRegion =
      state_->codePoolStats.near.usesFixedRegion.loadRelaxed();
  out->far.usesFixedRegion =
      state_->codePoolStats.far.usesFixedRegion.loadRelaxed();
  sumPoolCounters(*out, out->near, out->far);
  return true;
}

void EJitSharedTaskPool::runCompile(const EJitCompileRequest &req,
                                    bool hasBatchRequestMarker) {
  // PGO (§4.9): the aarch64 exclusive-monitor workaround is a property of the
  // Tier-2 publish, not a caller flag. A Tier-2 (PGOUse) request always follows
  // an arming hit whose hitCount.fetchAdd primed the monitor on this bucket, so
  // derive pgoClearExclusive from the request's encoded tier here in the
  // worker.
  const uint32_t tier = decodeReqTier(req.funcIndex);
  const uint32_t realFuncIndex = stripReqTier(req.funcIndex);
  const uint64_t Claim = req.attemptToken ? req.attemptToken : req.generation;
  const bool pgoClearExclusive = tier == kEJitTierPgoUse;
  auto dropBatchRequestMarker = [&] {
    if (hasBatchRequestMarker)
      cacheDropPending(req, nullptr);
  };
  auto isMemberTier2 = [&]() {
    RequestAttemptSnapshot Status;
    return (!representativeEntryFn_ || representativeEntryEnabled(realFuncIndex)) &&
           samplingAdmissionFn_ && tier == kEJitTierPgoUse &&
           requestAttemptStatus(req.attemptToken, Status) &&
           !(Status.flags & EJitAttemptHoldsAdmission);
  };
  auto finishPgoOnFailure = [&]() {
    if (tier == kEJitTierInstrumented) {
      finishPgoFunction(realFuncIndex, /*completed=*/false,
                        "tier1-compile-or-publish-failed", req.attemptToken);
    } else if (tier == kEJitTierPgoUse) {
      // Tier-1 is still published and instrumented. Retain admission so a
      // later hit retries Tier-2 instead of freeing this admission slot while
      // its instrumented Tier-1 code remains live.
      EJIT_DIAG("PGO Tier-2 failed func=%u; profile remains active for retry",
                realFuncIndex);
    }
  };
  EJIT_DIAG_VERBOSE("shared worker compile begin func=%u dims=%u gen=%u",
                    req.funcIndex, req.numDims, req.generation);
  if (!beginRequestAttemptCompile(req.attemptToken)) {
    dropBatchRequestMarker();
    dedupClear(req.funcIndex, Claim);
    return;
  }
  // Representative quota closes on admission, before the caller executes.
  // Drain its bucket's read tokens BEFORE reading instrumentation storage.
  // No bucket/group lock is held: the last admitted caller must be able to
  // release its token. Closed-quota lookups cannot admit another T1 writer.
  // Legacy online PGO and stable T2 hits retain their existing behavior.
  // A replacement T1 can reuse the old logical key's emitter/storage. In
  // NO_RECLAIM cancellation retracts the slot before root execution returns,
  // so the replacement must also wait for its sampling execution tokens.
  if (samplingAdmissionFn_ &&
      (tier == kEJitTierInstrumented ||
       (tier == kEJitTierPgoUse && req.t1DispatchLimit &&
        req.t1DispatchCount >= req.t1DispatchLimit))) {
    const uint32_t Bucket = static_cast<uint32_t>(
        hashIdentity(realFuncIndex, req.dims, req.numDims) %
        kEJitSharedCacheBuckets);
    while (state_->buckets[Bucket].readers.loadAcquire() != 0 &&
           req.generation == state_->generation.loadAcquire() &&
           versionsCurrent(req) &&
           state_->initState.loadAcquire() ==
               static_cast<uint32_t>(EJitSharedInitState::Ready))
      workerIdle(1);
    if (state_->initState.loadAcquire() !=
        static_cast<uint32_t>(EJitSharedInitState::Ready)) {
      dropBatchRequestMarker();
      dedupClear(req.funcIndex, Claim);
      endRequestAttemptCompile(req.attemptToken, false);
      return; // owner shutdown settles the attempt after joining this worker
    }
  }
  // Checkpoint 0 (spec §11): generation guard. A request enqueued under an
  // earlier generation (owner re-init in between) is dropped before compiling.
  // dedupClear is generation-aware, so this never clears a NEW generation's
  // in-flight slot for the same funcIndex.
  if (req.generation != state_->generation.loadAcquire()) {
    if (tier == kEJitTierPgoUse && pgoLifecycleDropFn_)
      pgoLifecycleDropFn_(pgoLifecycleDropCtx_, req);
    dropBatchRequestMarker();
    dedupClear(req.funcIndex, Claim);
    (void)cancelRequestAttempt(req.attemptToken,
                               EJitRequestAttemptReason::GenerationChanged);
    endRequestAttemptCompile(req.attemptToken, true);
    EJIT_STAT_INC(state_->counters.compileFailed);
    EJIT_DIAG("shared worker compile drop func=%u: generation changed",
              req.funcIndex);
    return;
  }
  // Checkpoint 1: invalidated before compile started.
  if (!versionsCurrent(req)) {
    if (tier == kEJitTierPgoUse && pgoLifecycleDropFn_)
      pgoLifecycleDropFn_(pgoLifecycleDropCtx_, req);
    dropBatchRequestMarker();
    dedupClear(req.funcIndex, Claim);
    if (tier == kEJitTierInstrumented || tier == kEJitTierPgoUse)
      finishPgoFunction(realFuncIndex, /*completed=*/false,
                        "version-changed-before-compile", req.attemptToken);
    (void)cancelRequestAttempt(req.attemptToken,
                               EJitRequestAttemptReason::LifecycleChanged);
    endRequestAttemptCompile(req.attemptToken, true);
    EJIT_STAT_INC(state_->counters.compileFailed);
    EJIT_DIAG(
        "shared worker compile drop func=%u: version changed before compile",
        req.funcIndex);
    return;
  }
  if (tier == kEJitTierCandidate) {
    if (representativeEntryEnabled(realFuncIndex) &&
        samplingAdmissionFn_) {
      auto Admit = [&] {
        return samplingAdmissionFn_(samplingAdmissionCtx_, realFuncIndex,
                                    req.dims, req.numDims, req.boundCount,
                                    req.attemptToken);
      };
      SamplingAdmission Admission = Admit();
      bool Classified = false;
      if (Admission == SamplingAdmission::Classify && candidateClassifyFn_) {
        Classified = candidateClassifyFn_(candidateClassifyCtx_, req);
        if (Classified)
          Admission = Admit();
      }
      auto Next = req;
      bool Continue = false;
      if (Admission == SamplingAdmission::Grant ||
          Admission == SamplingAdmission::Independent) {
        bool NewlyAdmitted = false;
        Continue = admitPgoFunction(realFuncIndex, NewlyAdmitted,
                                    req.attemptToken);
        Next.funcIndex = encodeReqTier(realFuncIndex, kEJitTierInstrumented);
        if (!Continue && parkRequestAdmission(req.attemptToken)) {
          dedupClear(req.funcIndex, Claim);
          return;
        }
      } else if (Admission == SamplingAdmission::WakeTier2) {
        EJitCompileRequest Wake{};
        if (representativeWakeFn_ &&
            representativeWakeFn_(representativeWakeCtx_, realFuncIndex,
                                  req.dims, req.numDims, Wake)) {
          Next.funcIndex = Wake.funcIndex;
          Next.t1DispatchCount = Wake.t1DispatchCount;
          Next.t1QuotaEnd = Wake.t1QuotaEnd;
          Next.t1DispatchLimit = Wake.t1DispatchLimit;
          settleRequestAttemptSampling(req.attemptToken,
                                       EJitRequestAttemptReason::None);
          Continue = true;
        }
      }
      if (Continue) {
        endRequestAttemptCompile(req.attemptToken, /*finalRead=*/false);
        if (Classified)
          workerIdle(1); // let the core run between prefix and codegen
        runCompile(Next);
        return;
      }
      dedupClear(req.funcIndex, Claim);
      if (!Classified && Admission == SamplingAdmission::Classify) {
        settleRequestAttemptSampling(req.attemptToken,
                                     EJitRequestAttemptReason::CompileFailure);
        EJIT_STAT_INC(state_->counters.compileFailed);
      }
      // Keep only a classifier's own waiter lease. The owner maintenance
      // wakes that waiter when the group publishes, without waiting for a peer.
      const bool KeepBorrow =
          Classified && Admission != SamplingAdmission::Independent;
      endRequestAttemptCompile(req.attemptToken, /*finalRead=*/!KeepBorrow);
      finishCandidateClassification(req.attemptToken);
      return;
    }
    // Prefix classification borrows the request through ordinary worker
    // ownership, but never admits PGO, links T1 or publishes a callable slot.
    const bool Classified = candidateClassifyFn_ &&
                           candidateClassifyFn_(candidateClassifyCtx_, req);
    dedupClear(req.funcIndex, Claim);
    if (Classified) {
      // Prefix completion is not logical source completion: waiters may read
      // the registered configuration again in their final PGOUse transform.
      finishCandidateClassification(req.attemptToken);
    } else {
      (void)cancelRequestAttempt(req.attemptToken, EJitRequestAttemptReason::CompileFailure);
      endRequestAttemptCompile(req.attemptToken, true);
    }
    return;
  }
  void *fn = nullptr;
#ifdef EJIT_DSAN
  bool ok = dsanCompileFn_
                ? dsanCompileFn_(dsanCtx_, req, &fn)
                : compileFn_ && compileFn_(compileCtx_, req, &fn);
#else
  bool ok = compileFn_ && compileFn_(compileCtx_, req, &fn);
#endif
  if (!ok || !fn) {
    dropBatchRequestMarker();
    dedupClear(req.funcIndex, Claim);
    const bool MemberTier2 = isMemberTier2();
    if (!MemberTier2) finishPgoOnFailure();
    if (tier == kEJitTierPgoUse && !MemberTier2) {
      endRequestAttemptCompile(req.attemptToken, false);
      markRequestAttemptWaitingProfile(req.attemptToken);
    } else {
      (void)cancelRequestAttempt(req.attemptToken,
                                 EJitRequestAttemptReason::CompileFailure);
      endRequestAttemptCompile(req.attemptToken, true);
    }
    EJIT_STAT_INC(state_->counters.compileFailed);
    EJIT_DIAG("shared worker compile failed func=%u ok=%u fn=%p", req.funcIndex,
              static_cast<unsigned>(ok), fn);
    return;
  }
  const EJitCompileRequest PublishReq = requestForPublication(req);
  // Resolve the real executable range for the freshly compiled pointer (from
  // the owner's code-pool finalize metadata) so it can be published into the
  // cache slot for cross-core 4K sealing. Optional: if no provider is wired or
  // the pointer is not pool-backed, the slot carries no range and a 4K peer
  // cleanly falls back.
  EJitCompiledCodeInfo info{};
  if (codeRangeFn_)
    (void)codeRangeFn_(codeRangeCtx_, fn, &info);
  // Checkpoint 2: a generation bump OR a toggle during compilation invalidates
  // the result.
  if (req.generation != state_->generation.loadAcquire() ||
      !versionsCurrent(req) || !requestAttemptCanPublish(req.attemptToken)) {
    dropBatchRequestMarker();
    if (publishFn_)
      publishFn_(publishCtx_, PublishReq, false);
    dedupClear(req.funcIndex, Claim);
    if (req.generation == state_->generation.loadAcquire() &&
        (tier == kEJitTierInstrumented || tier == kEJitTierPgoUse))
      finishPgoFunction(realFuncIndex, /*completed=*/false,
                        "version-changed-after-compile", req.attemptToken);
    (void)cancelRequestAttempt(
        req.attemptToken, req.generation == state_->generation.loadAcquire()
                              ? EJitRequestAttemptReason::LifecycleChanged
                              : EJitRequestAttemptReason::GenerationChanged);
    endRequestAttemptCompile(req.attemptToken, true);
    if (releaseFn_)
      releaseFn_(releaseCtx_, fn);
    EJIT_STAT_INC(state_->counters.compileFailed);
    EJIT_DIAG(
        "shared worker compile drop func=%u: version/gen changed after compile",
        req.funcIndex);
    return;
  }
  if (codeReadyFn_ && !codeReadyFn_(codeBatchCtx_, fn)) {
    if (tier == kEJitTierPgoUse) {
      // Tier-2 has completed compilation/JITLink into the near RW/NX pool, but
      // must not replace the live Tier-1 slot until the worker seals the batch.
      // Keep only owner-private state and retain the in-flight claim. Snapshot
      // a finite queue prefix once; later T2s must not move its boundary.
      pendingPublishes_.push_back({PublishReq, fn});
      endRequestAttemptCompile(req.attemptToken, true);
      if (!autoTier2PublishPending_)
        autoTier2PublishBoundary_ = state_->enqueuePos.loadAcquire();
      autoTier2PublishPending_ = true;
      EJIT_DIAG_DEBUG("PGO Tier-2 linked pending bounded publish func=%u "
                      "fn=%p pending=%zu",
                      realFuncIndex, fn, pendingPublishes_.size());
      return;
    }
    if (tier == kEJitTierInstrumented) {
      // Tier-1 is routed to the far immediate pool. Treat a non-ready result as
      // a pool-routing/configuration failure instead of delaying profiling or
      // replacing the AOT path with an NX pointer.
      if (publishFn_)
        publishFn_(publishCtx_, PublishReq, false);
      dedupClear(req.funcIndex, Claim);
      finishPgoOnFailure();
      (void)cancelRequestAttempt(req.attemptToken,
                                 EJitRequestAttemptReason::PublishFailure);
      endRequestAttemptCompile(req.attemptToken, true);
      if (releaseFn_)
        releaseFn_(releaseCtx_, fn);
      EJIT_STAT_INC(state_->counters.publishFailed);
      EJIT_DIAG("PGO Tier-1 not executable after compile func=%u",
                realFuncIndex);
      return;
    }
    EJitPublishStatus Staged = cacheStagePending(PublishReq, fn);
    if (Staged == EJitPublishStatus::Published) {
      pendingPublishes_.push_back({PublishReq, fn});
      dedupClear(req.funcIndex, Claim);
      endRequestAttemptCompile(req.attemptToken, true);
      EJIT_DIAG_DEBUG("shared worker batch staged func=%u fn=%p pending=%zu",
                      req.funcIndex, fn, pendingPublishes_.size());
      return;
    }

    dropBatchRequestMarker();

    // A bucket containing only other Pending identities has no safe eviction
    // victim. Keep the result owner-private with its coarse in-flight claim;
    // the explicit publish call seals all code and then inserts this identity.
    pendingPublishes_.push_back({PublishReq, fn});
    endRequestAttemptCompile(req.attemptToken, true);
    EJIT_DIAG_VERBOSE(
        "shared worker batch retained unstaged func=%u pending=%zu",
        req.funcIndex, pendingPublishes_.size());
    return;
  }
  if (info.codeSize == 0 && codeRangeFn_)
    (void)codeRangeFn_(codeRangeCtx_, fn, &info);
  EJitPublishStatus PS = cachePublish(PublishReq, fn, &info, pgoClearExclusive);
  switch (PS) {
  case EJitPublishStatus::Published:
    EJIT_STAT_INC(state_->counters.asyncCompiles);
    if (publishFn_)
      publishFn_(publishCtx_, PublishReq, true);
    dedupClear(req.funcIndex, Claim);
    if (tier == kEJitTierInstrumented) {
      endRequestAttemptCompile(req.attemptToken, false);
      markRequestAttemptWaitingProfile(req.attemptToken);
      EJIT_STAT_INC(state_->counters.tier1Compiles);
      EJIT_DIAG("PGO Tier-1 published func=%u: collecting 0/%u hits",
                realFuncIndex, state_->tier2Threshold.loadAcquire());
    } else if (tier == kEJitTierPgoUse) {
      endRequestAttemptCompile(req.attemptToken, true);
      EJIT_STAT_INC(state_->counters.tier2Compiles);
      finishPgoFunction(realFuncIndex, /*completed=*/true, nullptr,
                        req.attemptToken);
      settleRequestAttemptPublication(req.attemptToken, true,
                                      EJitRequestAttemptReason::Published);
    } else {
      endRequestAttemptCompile(req.attemptToken, true);
      settleRequestAttemptPublication(req.attemptToken, true,
                                      EJitRequestAttemptReason::Published);
    }
    publishCodePoolStats();
    EJIT_DIAG_VERBOSE("shared worker publish ok func=%u fn=%p", req.funcIndex,
                      fn);
    return;
  case EJitPublishStatus::VersionMismatch:
    if (publishFn_)
      publishFn_(publishCtx_, PublishReq, false);
    dedupClear(req.funcIndex, Claim);
    if (req.generation == state_->generation.loadAcquire() &&
        (tier == kEJitTierInstrumented || tier == kEJitTierPgoUse))
      finishPgoFunction(realFuncIndex, /*completed=*/false,
                        "version-mismatch-at-publish", req.attemptToken);
    (void)cancelRequestAttempt(req.attemptToken,
                               EJitRequestAttemptReason::LifecycleChanged);
    endRequestAttemptCompile(req.attemptToken, true);
    if (releaseFn_)
      releaseFn_(releaseCtx_, fn);
    EJIT_STAT_INC(state_->counters.compileFailed);
    EJIT_DIAG("shared worker publish drop func=%u: version mismatch",
              req.funcIndex);
    return;
  case EJitPublishStatus::InvalidParam:
  case EJitPublishStatus::Failed:
    if (publishFn_)
      publishFn_(publishCtx_, PublishReq, false);
    dedupClear(req.funcIndex, Claim);
    if (!isMemberTier2()) finishPgoOnFailure();
    if (tier == kEJitTierPgoUse && !isMemberTier2()) {
      endRequestAttemptCompile(req.attemptToken, false);
      markRequestAttemptWaitingProfile(req.attemptToken);
    } else {
      (void)cancelRequestAttempt(req.attemptToken,
                                 EJitRequestAttemptReason::PublishFailure);
      endRequestAttemptCompile(req.attemptToken, true);
    }
    if (releaseFn_)
      releaseFn_(releaseCtx_, fn);
    EJIT_STAT_INC(state_->counters.publishFailed);
    EJIT_DIAG("shared worker publish failed func=%u status=%u", req.funcIndex,
              static_cast<unsigned>(PS));
    return;
  }
}

bool EJitSharedTaskPool::validCompileRequest(const EJitCompileRequest &req) {
  if (req.numDims > kEJitSharedMaxDims ||
      !validateBoundPtrDescriptors(req.boundPointers, req.boundCount))
    return false;
  for (uint32_t i = 0; i < req.numDims; ++i)
    if (req.dims[i].dimType >= kEJitSharedDimTypes ||
        req.dims[i].instanceId >= kEJitSharedInstances)
      return false;
  return true;
}

bool EJitSharedTaskPool::pollOne() {
  if (!state_)
    return false;

  // All tiers arrive on the same shared MPSC queue. Baseline requests defer
  // compilation so explicit publication can sort their JITLink allocations.
  // Tier-1 compiles immediately into the far pool and starts sampling. Tier-2
  // also compiles immediately, but runCompile retains its near-pool result
  // owner-private until bounded-batch publication replaces the live Tier-1 slot.
  EJitCompileRequest Req{};
  if (!ownerPgoReady_.empty()) {
    // Finish closed quotas before starting another admitted T1. New candidate
    // traffic cannot sit in front of work that releases a sampling admission.
    size_t Next = 0;
    for (size_t I = 0; I < ownerPgoReady_.size(); ++I)
      if (decodeReqTier(ownerPgoReady_[I].funcIndex) == kEJitTierPgoUse) {
        Next = I;
        break;
      }
    Req = ownerPgoReady_[Next];
    ownerPgoReady_.erase(ownerPgoReady_.begin() + Next);
    ownerPgoReadyCount_.storeRelease(ownerPgoReady_.size());
    ownerPgoServiced_.fetchAdd(1);
  } else if (!queuePop(Req)) {
    return false;
  }
  // The queue crosses a trust boundary. Check the local copy before batch
  // staging, version lookups, or a user-supplied compiler can index it.
  if (!validCompileRequest(Req)) {
    dedupClear(Req.funcIndex, Req.generation);
    // A failed Tier-1 has no published profile. A failed Tier-2 still
    // has live Tier-1 code; a stale generation owns no current admission.
    if (Req.generation == state_->generation.loadAcquire() &&
        decodeReqTier(Req.funcIndex) == kEJitTierInstrumented)
      finishPgoFunction(stripReqTier(Req.funcIndex), /*completed=*/false,
                        "malformed-tier1-request");
    EJIT_STAT_INC(state_->counters.compileFailed);
    return true;
  }
  // DSAN mode runs every compile as a plain Baseline and has no publication
  // cadence to flush the batch on (PGO flows never hit the staging: their
  // first compile is Instrumented and immediate). Keep DSAN-mode Baselines
  // on the immediate path — the unbatched one — giving up the allocation
  // sorting a diagnostic mode does not need.
  if (codeReadyFn_ && codeBatchFlushFn_ &&
#ifdef EJIT_DSAN
      !dsanCompileFn_ &&
#endif
      decodeReqTier(Req.funcIndex) == kEJitTierBaseline) {
    if (pendingBatchCompiles_.size() >= kEJitSharedQueueSlots) {
      dedupClear(Req.funcIndex,
                 Req.attemptToken ? Req.attemptToken : Req.generation);
      acknowledgeRequestAttemptQueueDrop(
          Req.attemptToken, EJitRequestAttemptReason::QueueFailure);
      EJIT_STAT_INC(state_->counters.queueFull);
      EJIT_DIAG("shared worker batch backlog full func=%u capacity=%u",
                stripReqTier(Req.funcIndex), kEJitSharedQueueSlots);
      return true;
    }
    const bool Marked =
        cacheStageBatchRequest(Req) == EJitPublishStatus::Published;
    pendingBatchCompiles_.push_back({Req, Marked});
    if (Marked)
      dedupClear(Req.funcIndex,
                 Req.attemptToken ? Req.attemptToken : Req.generation);
    EJIT_DIAG_VERBOSE(
        "shared worker batch queued func=%u dims=%u marker=%u requests=%zu",
        stripReqTier(Req.funcIndex), Req.numDims, static_cast<unsigned>(Marked),
        pendingBatchCompiles_.size());
    return true;
  }
  runCompile(Req);
#ifdef EJIT_DSAN
  // The immediate DSAN compile parks its result in the batch publication
  // (freshly linked code stays RW until the flush seals it); flush here so
  // the version goes live without any business-side publish call.
  if (dsanCompileFn_ && decodeReqTier(Req.funcIndex) == kEJitTierBaseline)
    (void)flushCodeBatch();
#endif
  return true;
}

bool EJitSharedTaskPool::servicePeriodConstRankingRequest() {
  if (!isOwner_)
    return false;
  const uint32_t Request = state_->periodConstRankingRequest.loadAcquire();
  if (Request == state_->periodConstRankingComplete.loadAcquire())
    return false;

  const bool Ok = periodConstRankingFn_ && periodConstRankingFn_(periodConstRankingCtx_);
  state_->periodConstRankingResult.storeRelaxed(Ok ? 1u : 0u);
  state_->periodConstRankingComplete.storeRelease(Request);
  return true;
}

#ifdef EJIT_SRE_TASKPOOL_TESTING
unsigned EJitSharedTaskPool::pollBudget(unsigned maxItems) {
  unsigned n = 0;
  while (n < maxItems && pollOne())
    ++n;
  return n;
}
#endif

EJitWorkerStep EJitSharedTaskPool::workerPollOnce() {
  if (!state_)
    return EJitWorkerStep::Exit;
  uint32_t st = state_->initState.loadAcquire();
  switch (static_cast<EJitSharedInitState>(st)) {
  case EJitSharedInitState::Ready: {
    workerConsumeLoops_.fetchAdd(1);
    // Peer representative callbacks are synchronous identity/decision
    // handshakes. Service one before maintenance and queue work so a peer
    // never waits behind a continuously replenished compile queue.
    // A busy peer can replenish the mailbox during every worker throttle.
    // Finish one handshake first, but still give maintenance/publication and
    // the compile queue a turn before throttling again.
    bool Consumed = serviceRepresentativeCommand();
    // A replenished compile queue must not starve cold-session cancellation.
    if (ownerMaintenanceFn_ && ownerMaintenanceFn_(ownerMaintenanceCtx_))
      Consumed = true;
    // Explicit publication must not starve behind a continuously replenished
    // compile queue or diagnostics. serviceCodeBatchRequest() snapshots and
    // drains the work that predates the request before publishing it.
    if (serviceCodeBatchRequest())
      Consumed = true;
    if (servicePeriodConstRankingRequest())
      Consumed = true;
    // Check before consuming a newer request: a continuously replenished
    // candidate queue must not hold closed T1 quotas/admission slots forever.
    if (serviceAutoTier2Publish())
      return EJitWorkerStep::Consumed;
    if (serviceDeferredAdmission())
      Consumed = true;
    if (pollOne())
      return EJitWorkerStep::Consumed;
    if (Consumed)
      return EJitWorkerStep::Consumed;
#ifdef EJIT_DSAN
    if (dsanFn_)
      dsanFn_(dsanCtx_, false);
#endif
    return EJitWorkerStep::Idle;
  }
  case EJitSharedInitState::Initializing:
    // The owner is still arming the pool. The SRE task may have been scheduled
    // before the owner published Ready; WAIT for Ready/Failed — never exit
    // early and never read the half-armed queue/cache (spec §11).
    workerWaitedForReady_.storeRelease(1);
    return EJitWorkerStep::WaitForReady;
  case EJitSharedInitState::Uninitialized:
  case EJitSharedInitState::Failed:
  case EJitSharedInitState::Stopping:
  default:
    EJIT_DIAG_DEBUG("shared worker exit: state=%u", st);
    return EJitWorkerStep::Exit;
  }
}

void EJitSharedTaskPool::runWorkerLoop() {
  EJIT_DIAG_VERBOSE("shared worker loop enter");
  // Loop until a terminal state. The worker is a PRODUCTION-lifetime task: it
  // never exits just because the owner is slightly slow to publish Ready (no
  // spin budget). On every non-consuming iteration — waiting through
  // Initializing, or Ready with an empty queue — it YIELDS the CPU via the
  // injected idle hook (platform EJitSreTask::yield), so a high-priority worker
  // cannot starve the core that must publish Ready or enqueue work. The idle
  // hook runs OUTSIDE any bucket lock / queue slot / dedup critical state
  // (pollOne returns before we idle).
  for (;;) {
    EJitWorkerStep s = workerPollOnce();
    if (s == EJitWorkerStep::Exit)
      break;
    if (s == EJitWorkerStep::WaitForReady || s == EJitWorkerStep::Idle) {
      workerIdle(1); // single yield while waiting / empty queue
    } else
      workerThrottle();
  }
  EJIT_DIAG_VERBOSE("shared worker loop leave");
}

void EJitSharedTaskPool::workerIdle(uint32_t ticks) {
  workerIdleYields_.fetchAdd(1);
  if (workerIdle_)
    workerIdle_(workerIdleCtx_,
                ticks); // platform delay(ticks): 1=yield, N=throttle
  else
    cpuRelax(); // step/unit tests with no injected hook
}

void EJitSharedTaskPool::workerThrottle() {
  if (EJIT_SRE_TASKPOOL_WORKER_THROTTLE_MULT == 0u ||
      EJIT_SRE_TASKPOOL_WORKER_THROTTLE_DELAY_TICKS == 0u)
    return;
  // ONE platform delay(MULT*DELAY_TICKS), not DELAY_TICKS separate yields.
  const uint32_t Delay = EJIT_SRE_TASKPOOL_WORKER_THROTTLE_MULT *
                         EJIT_SRE_TASKPOOL_WORKER_THROTTLE_DELAY_TICKS;
  workerIdle(Delay);
}

void EJitSharedTaskPool::workerEntryThunk(void *ctx) {
  auto *Pool = static_cast<EJitSharedTaskPool *>(ctx);
#ifndef EJIT_SRE_SHARED_TASKPOOL_PLATFORM
  // Host worker threads do not inherit the caller's simulated core id. Set it
  // from the elected owner in the test seam so owner-only code-pool callbacks
  // and routing assertions observe the real worker identity.
  if (Pool->state_)
    EJitCoreId::setCurrentForTest(Pool->state_->ownerCoreId.loadAcquire());
#endif
  Pool->runWorkerLoop();
}

//===----------------------------------------------------------------------===//
// Diagnostics (§11 observability).
//===----------------------------------------------------------------------===//
EJitSharedTaskPool::PgoProgress
EJitSharedTaskPool::getPgoProgress(uint32_t Index) const {
  PgoProgress Out;
  if (!state_ || Index >= kEJitSharedMaxConcurrentProfiles)
    return Out;
  const uint32_t Encoded = state_->pgoActiveFunctions[Index].loadAcquire();
  if (!Encoded)
    return Out;
  Out.active = true;
  Out.funcIndex = Encoded - 1;
  Out.attemptToken = state_->pgoActiveAttemptTokens[Index].loadAcquire();
  if (Out.funcIndex >= kEJitSharedMaxFuncIndex) {
    Out.busy = true;
    return Out;
  }
  Out.functionClaim = state_->inFlight[Out.funcIndex].loadAcquire();
  uint32_t Expected = 0;
  if (!state_->attemptLock.compareExchange(Expected, 1)) {
    Out.busy = true;
    return Out;
  }
  EJitCompileRequest Req{};
  if (const auto *A = findAttemptLocked(state_, Out.attemptToken)) {
    if (A->funcIndex.loadRelaxed() == Out.funcIndex &&
        A->numDims <= kEJitSharedMaxDims) {
      Out.liveAttempt = true;
      Out.flags = A->flags.loadRelaxed();
      Req.funcIndex = Out.funcIndex;
      Req.attemptToken = Out.attemptToken;
      Req.generation = A->generation.loadRelaxed();
      Req.numDims = A->numDims;
      for (uint32_t I = 0; I < Req.numDims; ++I) {
        Req.dims[I] = A->dims[I];
        Req.versions[I] = A->versions[I];
      }
    }
  }
  requestAttemptUnlock(state_);
  if (Out.liveAttempt) {
    auto &Bucket =
        state_->buckets[hashIdentity(Req.funcIndex, Req.dims, Req.numDims) %
                        kEJitSharedCacheBuckets];
    if (!bucketTryRead(Bucket)) {
      Out.busy = true;
      return Out;
    }
    Expected = 0;
    if (!Bucket.observationLock.compareExchange(Expected, 1)) {
      bucketReadRelease(Bucket);
      Out.busy = true;
      return Out;
    }
    Out.readers = Bucket.readers.loadAcquire();
#ifndef EJIT_SRE_TASKPOOL_NO_RECLAIM
    // Exclude this diagnostic's read token in the reclaiming build.
    --Out.readers;
#endif
    for (const auto &Slot : Bucket.slots) {
      if (Slot.state.loadRelaxed() !=
              static_cast<uint32_t>(EJitSharedSlotState::Ready) ||
          Slot.attemptToken != Req.attemptToken ||
          Slot.generation != Req.generation ||
          Slot.tier.loadRelaxed() != kEJitTierInstrumented ||
          !slotIdentityMatches(Slot, Req.funcIndex, Req.dims, Req.numDims) ||
          !slotVersionsMatch(Slot, Req.versions, Req.numDims))
        continue;
      Out.hasTier1 = true;
      Out.limit = Slot.t1DispatchLimit.loadRelaxed();
      Out.samples = Out.limit ? Slot.t1DispatchCount.loadRelaxed()
                              : Slot.hitCount.loadRelaxed();
      if (!Out.limit)
        Out.limit = state_->tier2Threshold.loadAcquire();
      break;
    }
    bucketObservationUnlock(Bucket);
    bucketReadRelease(Bucket);
  }
  Out.busy =
      state_->pgoActiveFunctions[Index].loadAcquire() != Encoded ||
      state_->pgoActiveAttemptTokens[Index].loadAcquire() != Out.attemptToken;
  return Out;
}

uint32_t EJitSharedTaskPool::sharedInitState() const {
  return state_ ? state_->initState.loadAcquire()
                : static_cast<uint32_t>(EJitSharedInitState::Uninitialized);
}

uint32_t EJitSharedTaskPool::pendingCount() const {
  if (!state_)
    return 0;
  uint32_t pending = 0;
  for (uint32_t i = 0; i < kEJitSharedMaxFuncIndex; ++i)
    if (state_->inFlight[i].loadRelaxed() != 0)
      ++pending;
  return pending;
}

bool EJitSharedTaskPool::requestPeriodConstRanking() {
  if (!state_ || state_->initState.loadAcquire() !=
                     static_cast<uint32_t>(EJitSharedInitState::Ready)) {
    EJIT_DIAG("period_const-ranking request rejected: shared worker not ready");
    return false;
  }

  const uint32_t Generation = state_->generation.loadAcquire();
  const uint32_t Ticket = state_->periodConstRankingRequest.fetchAdd(1) + 1;
  constexpr uint32_t kMaxWaitRounds = 1u << 20;
  for (uint32_t Round = 0; Round < kMaxWaitRounds; ++Round) {
    if (state_->generation.loadAcquire() != Generation)
      break;
    const uint32_t Complete = state_->periodConstRankingComplete.loadAcquire();
    if (static_cast<int32_t>(Complete - Ticket) >= 0)
      return state_->periodConstRankingResult.loadAcquire() != 0;
    workerIdle(1);
  }
  EJIT_DIAG("period_const-ranking request timed out ticket=%u owner=%u", Ticket,
            state_->ownerCoreId.loadAcquire());
  return false;
}

void EJitSharedTaskPool::getDiagnostics(EJitSharedDiagnostics &out) const {
  out = EJitSharedDiagnostics{};
  if (!state_)
    return;
  out.initState = state_->initState.loadAcquire();
  out.ownerCoreId = state_->ownerCoreId.loadAcquire();
  out.generation = state_->generation.loadAcquire();
  out.lastInitError = state_->lastInitError.loadAcquire();
  out.initAttempts = state_->initAttempts.loadAcquire();
  out.codeSharingEnabled = state_->codeSharingEnabled.loadAcquire();
  out.workerTaskId = state_->workerTaskId.loadAcquire();
  out.registrationFingerprint = state_->registrationFingerprint.loadAcquire();
  out.queueDepth =
      state_->enqueuePos.loadRelaxed() - state_->dequeuePos.loadRelaxed();
  out.pendingCount = pendingCount();
  out.attemptLiveCount = state_->attemptLiveCount.loadAcquire();
  out.attemptCapacity = kEJitSharedRequestAttemptCapacity;
  out.attemptHighWater = state_->attemptHighWater.loadRelaxed();
  out.attemptRejectedFull = state_->attemptRejectedFull.loadRelaxed();
  out.attemptRejectedBusy = state_->attemptRejectedBusy.loadRelaxed();
  out.attemptRejectedStale = state_->attemptRejectedStale.loadRelaxed();
  out.attemptRejectedToken = state_->attemptRejectedToken.loadRelaxed();
  out.attemptResumed = state_->attemptResumed.loadRelaxed();
  out.admissionWaiting = state_->admissionWaiting.loadAcquire();
  out.attemptCoalesced = state_->attemptCoalesced.loadRelaxed();
  out.candidateBudgetSuppressed =
      state_->candidateBudgetSuppressed.loadRelaxed();
  out.candidateBudgetEvicted = state_->candidateBudgetEvicted.loadRelaxed();
  out.candidateBudgetRetained = state_->candidateBudgetRetained.loadRelaxed();
  out.admissionResumed = state_->admissionResumed.loadRelaxed();
  uint32_t ready = 0;
  for (uint32_t b = 0; b < kEJitSharedCacheBuckets; ++b)
    for (uint32_t s = 0; s < kEJitSharedCacheSlots; ++s)
      if (state_->buckets[b].slots[s].state.loadAcquire() ==
          static_cast<uint32_t>(EJitSharedSlotState::Ready))
        ++ready;
  out.cacheReadyCount = ready;
  out.cacheHits = state_->counters.cacheHits.loadRelaxed();
  out.asyncEnqueues = state_->counters.asyncEnqueues.loadRelaxed();
  out.asyncCompiles = state_->counters.asyncCompiles.loadRelaxed();
  out.alreadyPending = state_->counters.alreadyPending.loadRelaxed();
  out.queueFull = state_->counters.queueFull.loadRelaxed();
  out.compileFailed = state_->counters.compileFailed.loadRelaxed();
  out.publishFailed = state_->counters.publishFailed.loadRelaxed();
  out.executePrepareFailed =
      state_->counters.executePrepareFailed.loadRelaxed();
  out.pgoActiveFunctionCount = state_->pgoActiveFunctionCount.loadAcquire();
  out.pgoMaxActiveFunctions = state_->pgoMaxActiveFunctions.loadAcquire();
  out.pgoCompletedFunctions = state_->pgoCompletedFunctions.loadRelaxed();
  out.pgoDeferredMisses = state_->pgoDeferredMisses.loadRelaxed();
  out.tier1Compiles = state_->counters.tier1Compiles.loadRelaxed();
  out.tier2Compiles = state_->counters.tier2Compiles.loadRelaxed();
  out.profileMergeFails = state_->counters.profileMergeFails.loadRelaxed();
  out.ownerPgoReady = ownerPgoReadyCount_.loadAcquire();
  out.ownerPgoServiced = ownerPgoServiced_.loadRelaxed();
}
