//===-- EJitDsanState.h - EJIT-DSAN shared state blob ----------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The EJIT-DSAN entry instrumentation needs state that is shared across ALL
// cores: emitted entry stubs call the rotation gate and the mismatch hook
// from whichever core executes the specialized function. This header defines
// the single shared blob (gEJitDsanState), following the gEJitVpState
// discipline: EJIT_SHARED_SECTION placement, trivially default constructible,
// loader-zero-filled, no dynamic initializer, fixed-width scalars only.
//
// Only feature-guarded translation units include this header; the blob is
// defined in EJitDsan.cpp (compiled only with EJIT_DSAN=ON).
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIB_EXECUTIONENGINE_EJIT_EJITDSANSTATE_H
#define LLVM_LIB_EXECUTIONENGINE_EJIT_EJITDSANSTATE_H

#include "llvm/ADT/StringRef.h"
#include "llvm/ExecutionEngine/EJIT/EJitAtomic.h"
#include "llvm/ExecutionEngine/EJIT/EJitSharedPlatform.h"
#include <cstdint>
#include <optional>
#include <type_traits>

// Entry-scan pacing, target-scoped definitions from the EJIT_DSAN_* CMake
// cache variables; the #ifndef defaults keep standalone consumers (host
// unit tests) independent of the board config.
// Calls one core skips between two scans of the active function: at 6400,
// one scan fires on every 6401st call; at 0, every call scans.
#ifndef EJIT_DSAN_SCAN_INTERVAL
#define EJIT_DSAN_SCAN_INTERVAL 6400
#endif
// Scans a core must complete for the active function before the gate hands
// the core to the next live function slot.
#ifndef EJIT_DSAN_SCANS_PER_FUNCTION
#define EJIT_DSAN_SCANS_PER_FUNCTION 128
#endif
// Stall watchdog: bounced calls (calls of functions this core is NOT
// serving) tolerated without a single scan before the gate force-rotates
// to the next live function. Resets on every scan, so a progressing
// schedule never trips it; 0 disables the watchdog entirely.
#ifndef EJIT_DSAN_WATCHDOG_CALLS
#define EJIT_DSAN_WATCHDOG_CALLS 50000
#endif
// Per-core rotation cell capacity. Cores with an id at or above this bound
// are safely degraded: their gates always report "not active".
#ifndef EJIT_DSAN_MAX_CORES
#define EJIT_DSAN_MAX_CORES 64
#endif
static_assert(EJIT_DSAN_MAX_CORES >= 1 && EJIT_DSAN_MAX_CORES <= 256,
              "EJIT_DSAN_MAX_CORES must be in [1, 256]");
// Function-slot table capacity and emitted-site budget. Slots are claimed by
// the emitting worker, never freed (dead-slot reuse only once the table is
// full); sites are monotonic in v1 (version retirement does not reclaim
// them) and a full budget skips the capture's REMAINING folds with one log
// (partial emission: already-published folds of that compile stay checked).
#ifndef EJIT_DSAN_MAX_SLOTS
#define EJIT_DSAN_MAX_SLOTS 192
#endif
#ifndef EJIT_DSAN_MAX_SITES
#define EJIT_DSAN_MAX_SITES 20000
#endif
static_assert(EJIT_DSAN_SCAN_INTERVAL <= 0xFFFF,
              "scan interval must fit the uint32 countdown");
static_assert(EJIT_DSAN_SCANS_PER_FUNCTION >= 1,
              "scans per function must be >= 1");
static_assert(EJIT_DSAN_SCANS_PER_FUNCTION <= 0xFFFF,
              "scans per function must fit the uint32 tally");
static_assert(EJIT_DSAN_WATCHDOG_CALLS >= 0,
              "watchdog calls must be non-negative");
static_assert(EJIT_DSAN_MAX_SLOTS >= 1, "slot capacity must be >= 1");
// EJitDsanSite::slot is uint8_t: the site's slot join wraps past 256 and
// the dump would attribute rows to the wrong function.
static_assert(EJIT_DSAN_MAX_SLOTS <= 256,
              "slot capacity must fit EJitDsanSite::slot (uint8_t)");
static_assert(EJIT_DSAN_MAX_SITES >= 1, "site budget must be >= 1");

namespace llvm {
namespace ejit {

constexpr uint32_t kEJitDsanNoSite = 0xFFFFFFFFu;
constexpr uint32_t kEJitDsanNoSlot = 0xFFFFFFFFu;
// Site protocol, dispatched by the hook on the site's kind.
constexpr uint8_t kEJitDsanKindFolded = 0;
constexpr uint8_t kEJitDsanKindDrift = 1;

// One scan-scheduling cell per core, stored per-core-private: on the
// freestanding platform a plain global gives every core its own instance at
// the same VA (the emitted stub reaches it with one constant load); on host
// an indexed array models the cores. Single writer on the hot path: only the
// owning core ever writes it, so every field is a plain load/store — no
// atomics, no coherence traffic, cache-line padded against false sharing.
struct alignas(64) EJitDsanCell {
  uint32_t active;    // 0 = idle: arm on the next call from a live slot;
                      // else slot+1 of the slot this core is scanning. The
                      // stub's single per-call load: a non-served function
                      // pays it, a compare, and a branch — nothing else.
  uint32_t bound;     // Argument count snapshotted at arming; a later
                      // registration waits for the next arming.
  uint32_t countdown; // Calls left to skip before the next scan; 0 = scan
                      // on this gate call.
  uint32_t scans;     // Scans completed for the active function.
  uint32_t nextRank;  // Argument rank the next scan serves.
  uint32_t sweeps;    // Completed full sweeps of the slot table.
  uint32_t checks;    // Scans served by this core; saturates ~4G.
  uint32_t watchdog;  // Bounced calls since the last scan (stall watchdog).
};

// A function slot in the rotation. Claimed and written only by the emitting
// worker (single writer); the gate on other cores reads the slot count only.
constexpr uint32_t kEJitDsanMaxPeriodsPerSlot = 8;
struct EJitDsanSlot {
  char name[128];
  // Period names this slot's sites reference (deduped at publish; a site
  // stores periodId, the dump joins here). A per-slot table because the
  // name space is dominated by a handful of periods per function.
  char periods[kEJitDsanMaxPeriodsPerSlot][24];
  EJitAtomicU32 activeSites; // Sites currently published into this slot.
  EJitAtomicU32 boundCount;  // Monotonic max of bound arguments the slot's
                            // stubs scan; 0 = none registered yet.
  EJitAtomicU32 scans;       // Aggregate scans served by every core; a
                            // rotation-status counter, never a gate input.
  EJitAtomicU32 sitesDropped; // Sites the budget rejected (FULL marker).
};

// One emitted entry-check site: one (specialization version, field check)
// pair. Written by the worker at emit time and published with storeRelease;
// the mismatch hook on any core consumes it with loadAcquire.
// Slim on purpose: names live in the slot table once (the dump joins by
// slot), so one site costs 32 bytes of shared memory instead of 193 — the
// budget buys ~6x more coverage for the same .mc_shared footprint.
struct EJitDsanSite {
  uint8_t slot;      // Owning rotation slot: joins to slots[slot].name.
  uint8_t periodId;  // Index into the per-slot period table (below).
  uint8_t kind;      // kEJitDsanKindFolded: compare the baked constant;
                     // kEJitDsanKindDrift: observe against the baseline.
  uint8_t tier;      // CompileTier as a plain byte.
  uint8_t argNo;     // Bound-pointer argument index.
  uint8_t width;     // Field bit width: 1/8/16/32/64.
  uint8_t fieldAlign; // Field alignment in bytes.
  EJitAtomicU32 published; // 0 = free, 1 = fully written and live.
  uint32_t gen;      // Version generation, backfilled by the driver.
  uint64_t byteOffset; // Constant offset within the pointee.
  uint64_t expected;  // Folded: the baked constant. Drift: the observed
                      // compile-time baseline.
};

// Sticky record for one site. For a folded site this is the first-mismatch
// record (kind=entry rows); a drift site reuses the same freeze protocol
// for the first CHANGED value while lastSeen tracks the most recent
// observation. No samples counter on the folded path — counting every
// executed check would put an atomic in the hot stub; the per-core cell's
// `checks` covers the volume.
struct EJitDsanSticky {
  EJitAtomicU32 recorded;     // 0 = never recorded, 1 = first value frozen.
  EJitAtomicU32 count;        // Folded mismatches, saturating at 0xFFFF.
  EJitAtomicU32 driftChanges; // Drift value transfers, saturating ~4G.
  EJitAtomicU32 samples;      // Drift observations, saturating ~4G.
  uint64_t firstValue;
  uint64_t firstArg;
  EJitAtomicU64 lastSeen;     // Drift baseline, seeded at publish.
};

// Scan-time display mirror of one core's cell. The cell itself is
// per-core private, so the gate copies it here on every scan for the
// rotation-status diagnostic and the dump's entry_checks aggregate — written
// at scan frequency only, never on the hot path. The array index is the
// core id; the live countdown and watchdog are not mirrored because they
// only change between scans, so a scan-time copy would always show them
// reset.
struct EJitDsanCellShadow {
  EJitAtomicU32 version;
  EJitAtomicU32 active;
  EJitAtomicU32 bound;
  EJitAtomicU32 scans;
  EJitAtomicU32 nextRank;
  EJitAtomicU32 sweeps;
  EJitAtomicU32 checks;
};

struct EJitDsanCellSnapshot {
  uint32_t active;
  uint32_t bound;
  uint32_t scans;
  uint32_t nextRank;
  uint32_t sweeps;
  uint32_t checks;
};

// Only the owning core publishes. If a reader observes any newer payload
// store, its acquire also observes the preceding odd mark on recheck.
inline void ejitDsanPublishShadow(EJitDsanCellShadow &D,
                                  const EJitDsanCell &C) {
  const uint32_t V = D.version.loadRelaxed();
  D.version.storeRelaxed(V + 1);
  D.active.storeRelease(C.active);
  D.bound.storeRelease(C.bound);
  D.scans.storeRelease(C.scans);
  D.nextRank.storeRelease(C.nextRank);
  D.sweeps.storeRelease(C.sweeps);
  D.checks.storeRelease(C.checks);
  D.version.storeRelease(V + 2);
}

// A diagnostic must not spin on a preempted writer or report a torn row.
inline std::optional<EJitDsanCellSnapshot>
ejitDsanReadShadow(const EJitDsanCellShadow &D) {
  for (unsigned Try = 0; Try != 4; ++Try) {
    const uint32_t V1 = D.version.loadAcquire();
    if (V1 & 1u)
      continue;
    EJitDsanCellSnapshot S;
    S.active = D.active.loadAcquire();
    S.bound = D.bound.loadAcquire();
    S.scans = D.scans.loadAcquire();
    S.nextRank = D.nextRank.loadAcquire();
    S.sweeps = D.sweeps.loadAcquire();
    S.checks = D.checks.loadAcquire();
    if (D.version.loadRelaxed() == V1)
      return S;
  }
  return std::nullopt;
}

struct EJitDsanState {
  EJitAtomicU32 sitesDropped; // Total budget-rejected sites (single writer).
  EJitAtomicU32 slotsDropped; // Whole captures lost to a full slot table
                              // (single writer; distinct from the site
                              // budget so the FULL marker stays truthful).
  EJitDsanCellShadow cellShadow[EJIT_DSAN_MAX_CORES];
  EJitDsanSlot slots[EJIT_DSAN_MAX_SLOTS];
  EJitAtomicU32 slotsUsed;   // Monotonic claimed-slot count (single writer).
  EJitAtomicU32 siteCounter; // Next monotonic site id (single writer).
  EJitDsanSite sites[EJIT_DSAN_MAX_SITES];
  EJitDsanSticky sticky[EJIT_DSAN_MAX_SITES];
};

// The blob must be a real implicit-lifetime object: loader-zero-filled, no
// .init_array, only atomically published flags guard visibility (mirror the
// gEJitVpState static_asserts).
static_assert(std::is_trivially_default_constructible_v<EJitDsanState>,
              "gEJitDsanState must be loader-zero-filled");
static_assert(std::is_standard_layout_v<EJitDsanState>,
              "gEJitDsanState must have a stable shared-memory layout");
static_assert(std::is_trivially_destructible_v<EJitDsanState>,
              "gEJitDsanState must never run a destructor");
// The blob lands in the inter-core shared window (.mc_shared on the board);
// keep its footprint visible at compile time and shrink it via the
// EJIT_DSAN_* knobs rather than silently growing past the budget. At the
// default knobs (192 slots / 20000 slim sites) it is ~1.44MB.
static_assert(sizeof(EJitDsanState) <= 2 * 1024 * 1024,
              "gEJitDsanState exceeds the documented 2MB shared budget");

// The single process-global blob. EJIT_SHARED_SECTION places it in
// inter-core shared memory on real multi-core builds; on host it is ordinary
// .bss. Defined in EJitDsan.cpp.
extern EJIT_SHARED_SECTION EJitDsanState gEJitDsanState;

// The scheduling cell. Freestanding: one plain global — the platform gives
// every core its own private instance at the same VA, and the emitted stub
// references the symbol directly (the engine defines it at load time, like
// the hooks). Host: an indexed array, so the simulated multi-core tests keep
// separate schedules.
#ifdef EJIT_FREESTANDING
extern "C" EJitDsanCell __ejit_dsan_cell;
#else
extern EJitDsanCell gEJitDsanHostCells[EJIT_DSAN_MAX_CORES];
#endif

// Copy a name into a fixed-capacity field, truncating with a terminator.
inline void ejitDsanCopyName(char *Dst, size_t Cap, StringRef Src) {
  size_t N = Src.size() < Cap - 1 ? Src.size() : Cap - 1;
  for (size_t I = 0; I < N; ++I)
    Dst[I] = Src[I];
  Dst[N] = '\0';
}

// Find-or-claim the rotation slot for a function (single writer: the
// emitting worker). Returns kEJitDsanNoSlot when the table is full of live
// slots and the caller must skip instrumenting this version.
uint32_t ejitDsanClaimSlot(StringRef FunctionName);

// Monotonic running max of the slot's bound-argument count; a core
// snapshots it when arming the slot.
void ejitDsanSetSlotBound(uint32_t Slot, uint32_t Bound);

// Publish one emitted site and return its id. Fields must be fully known;
// the id is what the emitted stub embeds. Kind selects the hook protocol
// and seeds the drift baseline from Expected. Returns kEJitDsanNoSite when
// the site budget is exhausted (the caller logs and skips the fold).
uint32_t ejitDsanPublishSite(uint32_t Slot, StringRef Function,
                             StringRef Period, uint8_t Kind, uint8_t Tier,
                             uint8_t ArgNo, uint8_t Width, uint8_t FieldAlign,
                             uint64_t ByteOffset, uint64_t Expected);

} // namespace ejit
} // namespace llvm

// Entry-stub hooks, implemented in EJitDsan.cpp. EJit::init registers their
// addresses with the compile driver (like the value-profiling hooks) so the
// emitted stubs resolve them through the absolute-symbol path. The gate
// returns the bound-argument rank to scan this call (0..bound-1; one
// argument, all its fields) or -1 when the serving switch is off or this
// core is serving another function.
extern "C" int32_t __ejit_dsan_gate(uint32_t Slot);
extern "C" void __ejit_dsan_mismatch(uint32_t SiteId, const void *Arg,
                                     uint64_t ValueSeen);

#endif // LLVM_LIB_EXECUTIONENGINE_EJIT_EJITDSANSTATE_H
