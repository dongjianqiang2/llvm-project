//===-- EJitSharedTaskPoolState.h - POD cross-core shared taskpool state --===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
//  EJitSharedTaskPoolState: the single, fixed-layout, POD-style state blob that
//  lives in cross-core shared memory (EJIT_SHARED_SECTION). EVERY field is a
//  fixed-width scalar or an array of them, accessed exclusively through
//  EJitAtomic (acquire/release); there are no bitfields, no STL, no virtual
//  functions, and no core-private raw pointers. It is therefore safe to place a
//  single instance in shared memory mapped at the SAME virtual address on every
//  participating core.
//
//  What lives here (shared across cores):
//   * init/owner state machine, generation, owner core, worker task id, errors
//   * the MPSC request queue ring storage
//   * the flat dedup in-flight bits
//   * the SwitchController enabled/version arrays + mode
//   * the result-cache metadata + (optionally shareable) fnPtr
//   * statistics counters
//
//  What does NOT live here (owner-core private, never shared): EJit,
//  EJitCompileDriver, LLVMContext, ORC/JITLink, std::string/vector/map, any C++
//  object with a vtable or unique_ptr, and all transient compile state. Those
//  stay in the worker-owner core's private memory.
//
//  Endianness: only fixed-width scalars accessed by value. No byte-wise
//  parsing, no native-layout persistence to a cross-endian file. The same
//  definition is correct on aarch64_be and little-endian hosts. See spec §10.5
//  / §11.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_EXECUTIONENGINE_EJIT_EJITSHAREDTASKPOOLSTATE_H
#define LLVM_EXECUTIONENGINE_EJIT_EJITSHAREDTASKPOOLSTATE_H

#include "llvm/ExecutionEngine/EJIT/EJitAtomic.h"
#include "llvm/ExecutionEngine/EJIT/EJitCodeRange.h" // EJitWritableRange bound
#include "llvm/ExecutionEngine/EJIT/EJitSharedPlatform.h"
#include "llvm/ExecutionEngine/EJIT/EJitTaskPoolTypes.h" // EJitCompileRequest, EJitDimPair
#include <cstddef>
#include <cstdint>
#include <type_traits>

//===----------------------------------------------------------------------===//
// Compile-time capacities (overridable by the build via -D).
//===----------------------------------------------------------------------===//
#ifndef EJIT_SRE_TASKPOOL_BUCKETS
#define EJIT_SRE_TASKPOOL_BUCKETS 32u
#endif
#ifndef EJIT_SRE_TASKPOOL_MAX_FUNC_INDEX
#define EJIT_SRE_TASKPOOL_MAX_FUNC_INDEX 4096u
#endif
#ifndef EJIT_SRE_TASKPOOL_QUEUE_CAPACITY
#define EJIT_SRE_TASKPOOL_QUEUE_CAPACITY 1024u
#endif
#ifndef EJIT_SRE_PGO_MAX_CONCURRENT_PROFILES
#define EJIT_SRE_PGO_MAX_CONCURRENT_PROFILES 1u
#endif
// Fixed slots per cache bucket. The shared cache is a fixed-capacity POD table
// (no std::unordered_map can live in shared memory), so each bucket holds a
// fixed array of slots. A bucket that fills evicts its oldest-generation slot.
#ifndef EJIT_SRE_SHARED_TASKPOOL_CACHE_SLOTS
#define EJIT_SRE_SHARED_TASKPOOL_CACHE_SLOTS 16u
#endif
#ifndef EJIT_SRE_SHARED_DUMP_NAME_BYTES
#define EJIT_SRE_SHARED_DUMP_NAME_BYTES 128u
#endif
#ifndef EJIT_SRE_REQUEST_ATTEMPT_CAPACITY
#define EJIT_SRE_REQUEST_ATTEMPT_CAPACITY 8192u
#endif
#ifndef EJIT_SRE_REQUEST_HISTORY_CAPACITY
#define EJIT_SRE_REQUEST_HISTORY_CAPACITY 64u
#endif
namespace llvm {
namespace ejit {

//===----------------------------------------------------------------------===//
// Fixed capacities and the cache-line size used to avoid false sharing.
//===----------------------------------------------------------------------===//
/// Max dims in one identity; matches EJitSharedCacheSlot::dims.
constexpr uint32_t kEJitSharedMaxDims = kEJitMaxRequestDims;
constexpr uint32_t kEJitSharedDimTypes = 8u;
constexpr uint32_t kEJitSharedInstances = 256u;
/// Max runtime-writable ranges carried per cache slot (v9). Kept in lockstep
/// with the code-pool descriptor bound so a range published by the owner is
/// never truncated crossing the shared slot; an allocation with more writable
/// segments is rejected before publish (see EJitCodePoolManager).
constexpr uint32_t kEJitSharedMaxWritableRanges = kEJitMaxWritableRanges;
static_assert(kEJitSharedMaxWritableRanges == kEJitMaxWritableRanges,
              "shared-slot and code-pool writable-range bounds must match so "
              "a published range is never silently truncated");
constexpr uint32_t kEJitSharedMaxFuncIndex = EJIT_SRE_TASKPOOL_MAX_FUNC_INDEX;
constexpr uint32_t kEJitSharedCacheBuckets = EJIT_SRE_TASKPOOL_BUCKETS;

/// Out-bucket for a lookup served without a read token (the per-core L0).
/// releaseRead() ignores it, so the caller shape -- call fn, then release --
/// needs no wrapper change.
constexpr uint32_t kEJitNoBucket = 0xFFFFFFFFu;
constexpr uint32_t kEJitSharedCacheSlots = EJIT_SRE_SHARED_TASKPOOL_CACHE_SLOTS;
constexpr uint32_t kEJitSharedQueueSlots = EJIT_SRE_TASKPOOL_QUEUE_CAPACITY;
// Number of distinct 2MiB code pools whose per-core 4K split state is tracked
// in the shared blob. Open-addressed by pool base, so this is a hard capacity:
// once full, a peer hitting an untracked pool cleanly falls back rather than
// risking an unbounded table or a duplicate split entry.
constexpr uint32_t kEJitSharedPoolSlots = 16u;
#ifdef EJIT_SRE_SHARED_TASKPOOL_POOL_SLOTS
static_assert(EJIT_SRE_SHARED_TASKPOOL_POOL_SLOTS == kEJitSharedPoolSlots,
              "EJIT_SRE_SHARED_TASKPOOL_POOL_SLOTS is retired; remove the "
              "override and rebuild all images with the same shared layout");
#endif
constexpr uint32_t kEJitSharedMaxConcurrentProfiles = 16u;
static_assert(EJIT_SRE_PGO_MAX_CONCURRENT_PROFILES >= 1u &&
                  EJIT_SRE_PGO_MAX_CONCURRENT_PROFILES <=
                      kEJitSharedMaxConcurrentProfiles,
              "EJIT_SRE_PGO_MAX_CONCURRENT_PROFILES must be in [1, 16]");
constexpr uint32_t kEJitSharedDumpNameBytes = EJIT_SRE_SHARED_DUMP_NAME_BYTES;
constexpr uint32_t kEJitSharedRequestAttemptCapacity =
    EJIT_SRE_REQUEST_ATTEMPT_CAPACITY;
constexpr uint32_t kEJitSharedRequestHistoryCapacity =
    EJIT_SRE_REQUEST_HISTORY_CAPACITY;
static_assert(kEJitSharedRequestAttemptCapacity != 0,
              "request-attempt table must have at least one live slot");
static_assert(kEJitSharedRequestHistoryCapacity != 0,
              "request-attempt history must have at least one slot");
constexpr uint32_t kEJitSharedCacheLine = 64u;
/// Execute-permission seal granularity (the platform's per-page enable_ex unit)
/// and the large-page / split granularity. Fixed platform constants.
constexpr uint64_t kEJitSharedSealPage = 4096u;
constexpr uint64_t kEJitSharedSplitGranule =
    static_cast<uint64_t>(2) * 1024 * 1024;
/// Highest core id whose per-core readiness can be memoized in a 64-bit mask.
constexpr uint32_t kEJitSharedMaxMemoCores = 64u;
/// Fixed number of owner-command mailboxes used by peer representative-PGO
/// callbacks. A mailbox is held only for the bounded request/response
/// handshake; it carries identities and decisions, never an owner pointer.
constexpr uint32_t kEJitSharedRepresentativeCommandCapacity = 64u;

static_assert((kEJitSharedQueueSlots & (kEJitSharedQueueSlots - 1)) == 0 &&
                  kEJitSharedQueueSlots >= 2,
              "shared queue slot count must be a power of two >= 2");

//===----------------------------------------------------------------------===//
// Init / owner-election state machine (spec §11). A single EJitAtomicU32 holds
// exactly one of these — never an ambiguous bool.
//===----------------------------------------------------------------------===//
enum class EJitSharedInitState : uint32_t {
  Uninitialized = 0, ///< No core has claimed ownership yet.
  Initializing = 1,  ///< The owner won the CAS and is building shared state.
  Ready = 2,         ///< Shared state usable; exactly one worker owner exists.
  Failed = 3,        ///< Owner init failed; producers clean-fall back, no wait.
  Stopping = 4,      ///< Owner is tearing down; producers stop enqueuing.
};

/// Diagnostic reason recorded in lastInitError when init reaches Failed. Kept
/// independent of the C-ABI status codes so the facade pulls no runtime header.
enum class EJitSharedInitError : uint32_t {
  None = 0,
  WorkerStartFailed = 1,
  /// Owner-only setup (building the JIT engine) failed after the election was
  /// won. Only the owner compiles, so the engine is built inside init() once
  /// the CAS succeeds; a failure there is an init failure exactly like a failed
  /// worker start, not a silently degraded pool.
  OwnerSetupFailed = 2,
  /// A previous generation still has an owner-command lease. Re-initializing
  /// over it would permit a stale requester or callback to touch new state.
  RepresentativeCommandDrainFailed = 3,
};

//===----------------------------------------------------------------------===//
// Per-cache-slot publish state. The fnPtr is read only after state==Ready was
// observed with an acquire load (publish stores Ready with release last).
//===----------------------------------------------------------------------===//
enum class EJitSharedSlotState : uint32_t {
  Empty = 0,      ///< Slot free.
  Publishing = 1, ///< Owner is mid-write; readers must skip.
  Ready = 2,      ///< fnPtr/identity/versions valid for an acquiring reader.
  Pending = 3,    ///< Linked address is RW/NX; callers must keep using AOT.
};

/// Cross-core handshake for an explicit code-batch publication request. Only
/// the owner worker performs the transition from Requested to a terminal state.
enum class EJitCodeBatchRequestState : uint32_t {
  Idle = 0,
  Requested = 1,
  Running = 2,
  Succeeded = 3,
  Failed = 4,
};

enum EJitRequestAttemptFlag : uint32_t {
  EJitAttemptSamplingPending = 1u << 0,
  EJitAttemptBorrowPending = 1u << 1,
  EJitAttemptPublicationPending = 1u << 2,
  EJitAttemptQueueOwned = 1u << 3,
  EJitAttemptCompileActive = 1u << 4,
  EJitAttemptCancelRequested = 1u << 5,
  EJitAttemptWaitingProfile = 1u << 6,
  EJitAttemptHoldsAdmission = 1u << 7,
  EJitAttemptRepresentativeT1 = 1u << 8,
  EJitAttemptWaitingAdmission = 1u << 9,
  EJitAttemptBudgetRejected = 1u << 10,
};

enum class EJitRequestAttemptReason : uint32_t {
  None = 0,
  Published = 1,
  Cancelled = 2,
  QueueFailure = 3,
  CompileFailure = 4,
  LifecycleChanged = 5,
  GenerationChanged = 6,
  Shutdown = 7,
  PublishFailure = 8,
  CandidateBudget = 9,
};

/// One live logical request. All fields are read or written while attemptLock
/// is held; token is cleared last when the record is retired. A zero-token
/// BudgetRejected record retains only identity metadata, never a source lease.
struct EJitSharedRequestAttempt {
  EJitAtomicU64 token;
  EJitAtomicU32 generation;
  EJitAtomicU32 funcIndex;
  EJitAtomicU32 flags;
  EJitAtomicU32 terminalReason;
  uint32_t numDims;
  EJitDimPair dims[kEJitSharedMaxDims];
  uint32_t versions[kEJitSharedMaxDims];
  uint32_t boundCount;
  EJitBoundPtrDescriptor boundPointers[kEJitMaxBoundPointers];
  uint32_t nextForFunction; ///< attemptLock; slot index + 1, zero ends chain
  uintptr_t fallbackPtr;
};

/// Bounded diagnostic tombstone. It never occupies a live-attempt slot.
struct EJitSharedRequestAttemptHistory {
  EJitAtomicU64 token;
  EJitAtomicU32 generation;
  EJitAtomicU32 funcIndex;
  EJitAtomicU32 terminalReason;
};

//===----------------------------------------------------------------------===//
// Owner-routed representative-PGO command protocol.
//
// Representative groups, candidate directories, LLVM and ORC state remain on
// the elected worker. A peer callback submits one of these fixed-layout
// commands and waits for the owner worker to answer. No field below is a
// pointer, STL object, or allocator-owned object.
//===----------------------------------------------------------------------===//
enum class EJitSharedRepresentativeCommandState : uint32_t {
  Free = 0,
  Filling = 1,
  Pending = 2,
  Running = 3,
  Complete = 4,
  Failed = 5,
  Cancelled = 6,
};

enum class EJitSharedRepresentativeCommandKind : uint32_t {
  CandidateClassify = 1,
  SamplingAdmission = 2,
  RepresentativeWake = 3,
  DispatchObservation = 4,
};

// The command recycle lease is one fixed shared word. The low 62 bits are the
// command incarnation; the high bits publish requester release and claim the
// one final recycler. A requester or owner must win that incarnation-bound CAS
// before touching state, so a stale release cannot free a newer command.
constexpr uint64_t kEJitRepresentativeCommandRecycleClaimed = uint64_t{1} << 62;
constexpr uint64_t kEJitRepresentativeCommandRecycleReleased = uint64_t{1} << 63;
constexpr uint64_t kEJitRepresentativeCommandIncarnationMask =
    kEJitRepresentativeCommandRecycleClaimed - 1;

struct EJitSharedRepresentativeCommand {
  EJitAtomicU32 state;
  EJitAtomicU32 abandoned;
  EJitAtomicU32 requesterReleased;
  uint32_t kind;
  uint32_t generation;
  uint32_t requesterCore;
  uint32_t funcIndex;
  uint32_t numDims;
  uint32_t boundCount;
  /// Monotonic slot incarnation. It is assigned before the command is
  /// published and never reset across owner re-initialization. It is atomic so
  /// a stale requester release can inspect a reused slot without racing the
  /// next incarnation writer.
  EJitAtomicU64 incarnation;
  /// Incarnation-bound recycle lease: incarnation, plus the released and
  /// single-winner claimed bits above. It is zero in an initialized empty
  /// blob; a recycled slot retains its claimed tombstone until its next claim.
  EJitAtomicU64 recycleLease;
  EJitDimPair dims[kEJitSharedMaxDims];
  uint32_t versions[kEJitSharedMaxDims];
  uint64_t attemptToken;

  // DispatchObservation input. The same fixed words are unused for the other
  // command kinds and are always initialized before Pending is published.
  uint64_t dispatchCount;
  uint64_t dispatchLimit;
  uint64_t dispatchQuotaEnd;
  uint32_t dispatchClosedQuota;
  uint32_t dispatchBucketIndex;
  uint32_t dispatchSlotIndex;
  uint32_t reserved;

  // Owner response. Wake uses the identity/version fields plus the frozen
  // observation below; admission/classification use resultCode only.
  uint32_t resultCode;
  uint32_t resultGeneration;
  uint32_t resultVersions[kEJitSharedMaxDims];
  uint64_t resultT1DispatchCount;
  uint64_t resultT1QuotaEnd;
  uint64_t resultT1DispatchLimit;
};

static_assert(offsetof(EJitSharedRepresentativeCommand, recycleLease) ==
                  offsetof(EJitSharedRepresentativeCommand, incarnation) +
                      sizeof(EJitAtomicU64),
              "representative recycle lease must remain adjacent to its incarnation");

//===----------------------------------------------------------------------===//
// EJitSharedWritableRange: one runtime-writable extent of a published code
// allocation (e.g. the Tier-1 __profc_ counters). Plain fixed-width scalars so
// it lives in the shared blob and is read by value on any core (endian-safe).
//===----------------------------------------------------------------------===//
struct EJitSharedWritableRange {
  uintptr_t addr; ///< start of the runtime-writable extent (0 = unused entry)
  uint64_t size;  ///< size in bytes of that extent (0 = unused entry)
};

//===----------------------------------------------------------------------===//
// EJitSharedCacheSlot: one POD result-cache entry.
//===----------------------------------------------------------------------===//
struct EJitSharedCacheSlot {
  EJitAtomicU32 state;   ///< EJitSharedSlotState
  uint32_t funcIndex;    ///< identity
  uint32_t numDims;      ///< identity (<= 4)
  uint32_t generation;   ///< owner generation that wrote this slot
  EJitDimPair dims[4];   ///< identity
  uint32_t versions[4];  ///< per-instance version snapshot at publish
  uint64_t identityHash; ///< hash(funcIndex, dims) — fast reject before compare
  /// Exact logical attempt that published this slot, or zero when the
  /// request-attempt protocol is disabled. Written under the bucket lock.
  uint64_t attemptToken;
  EJitAtomicUPtr fnPtr;  ///< compiled function pointer (cross-core read gated)
  /// Bit N means core N has successfully installed execute permission for this
  /// code address. Core ids >= 64 are supported but cannot be memoized here,
  /// so they run the preparation callback on every hit.
  EJitAtomicU64 executableCoreMask;
  /// Real executable extent of the published code, copied from the owner's
  /// finalized code-pool allocation (v5). A non-owner core in 4K-seal mode
  /// needs the full [codeStart, codeStart + codeSize) — not just fnPtr — to
  /// split its pool and seal every 4KiB page the code covers in its own
  /// translation context. All plain scalars, written under the bucket write
  /// lock BEFORE state=Ready is released, so an acquiring reader sees them
  /// consistently. 0 codeSize => no range metadata (peer cleanly falls back).
  uintptr_t codeStart;    ///< start of the RX-sealed executable allocation
  uint64_t codeSize;      ///< size in bytes of that allocation (0 = none)
  uintptr_t poolBase;     ///< 2MiB pool base (split_2m_to_4k granule)
  uint64_t poolSize;      ///< usable pool size
  uint32_t poolId;   ///< stable pool index within its near/far manager
  uint32_t poolKind; ///< EJitCodePoolKind: unknown=0, near=1, far=2
  /// Runtime-writable extents of the published code (v9): the pages the JIT
  /// body writes at runtime (e.g. Tier-1 __profc_ counters). A non-owner core
  /// in 4K-seal mode MUST enable_rw exactly these in its own translation
  /// context BEFORE it may execute the code — otherwise the first counter
  /// atomicrmw faults with a write-permission abort (the fixed code segment is
  /// RX on every core at load; only the owner made these pages RW). Written
  /// under the bucket write lock BEFORE state=Ready is released, so an
  /// acquiring reader sees them consistently. writableCount 0 => no
  /// runtime-writable data (non-PGO / Tier-2 code): the peer seals only the
  /// executable pages. These ranges are page-disjoint from [codeStart,
  /// codeStart+codeSize) by construction (the finalize layout is page-aligned),
  /// so making them RW on a peer never touches a code page (no RWX).
  uint32_t writableCount; ///< valid entries in writableRanges (<= max)
  /// 1 => a peer core MUST enable_rw these pages before executing (the code is
  /// in a fixed RX code-segment pool). 0 => the pool is already RW (dynamic
  /// SRE_MemDbgAlloc): the ranges are diagnostic only and a peer executes with
  /// NO enable_rw. This separates "has runtime-writable data" (writableCount)
  /// from "peer must flip it writable" (requiresPeerEnableRw), so a dynamic
  /// pool is never forced to fall back merely because it carries writable
  /// metadata.
  uint32_t requiresPeerEnableRw;
  EJitSharedWritableRange writableRanges[kEJitSharedMaxWritableRanges];
  /// PGO (v7): per-slot hotspot counter for the Tier-2 auto-trigger (§6).
  /// Incremented on cache hit; reset to 0 when Tier-2 publishes over Tier-1
  /// (§7.1).  Counter addresses (__profc_/__profd_) are resolved by the
  /// compile driver via ORC lookup and kept driver-private — they do not
  /// need to live in the shared slot.
  EJitAtomicU64 hitCount;
  /// PGO (§7.1): current compile tier of the published code.  0 = Baseline /
  /// not yet published, 1 = Instrumented (Tier-1), 2 = PGOUse (Tier-2).
  /// Used to suppress the Tier-2 auto-trigger on slots that are already
  /// Tier-2 — a Tier-2 hit should never request another Tier-2 compile.
  EJitAtomicU8 tier;
  /// Diagnostics (v15): set once when this published version successfully
  /// returns its JIT pointer through the taskpool lookup path. The async call
  /// that requested compilation does not set it, so zero identifies a version
  /// that has not been reused after publish. The ABI field is always present;
  /// it is meaningful only when EJIT_STATS_ENABLE updates it.
  EJitAtomicU8 postPublishSeen;
  /// Set only if this exact Tier-1 attempt bound a representative session.
  /// Independent attempts still observe their own quota, but do not need
  /// a reply from the representative owner.
  EJitAtomicU8 representativeT1;

  /// Observed real Tier-1 dispatch boundary (v21, experimental sharing
  /// contract). These fields belong to the exact attempt that published this
  /// slot: they are (re)written under the bucket write lock before state=Ready,
  /// together with attemptToken/generation, and reset to zero by a publish that
  /// does not carry an observation. They are meaningful only while the slot's
  /// attemptToken is nonzero (request attempts enabled).
  ///
  /// Admission (identity re-check + count CAS + quotaEnd freeze) is serialized
  /// with every such write by the bucket observationLock (v22): the token build
  /// already excludes publish/cancel through its read token, while the
  /// NO_RECLAIM load-only reader holds none, so it needs that separate word.
  ///
  /// `t1DispatchLimit` is the admission quota copied from the shared Tier-2
  /// threshold at publish time; 0 means "no trustworthy observation" (legacy
  /// mode, PGO off, or a Tier-2 publish) and selects the legacy behavior.
  EJitAtomicU32 t1DispatchLimit;
  /// Number of Tier-1 dispatches actually GRANTED for this published code. A
  /// dispatch is granted only when a live Tier-1 pointer is really handed back,
  /// so identity hits rejected for shareability, a null pointer, a failed peer
  /// preparation, or a seqlock retry never increment it. Incremented by CAS so
  /// the limit is never exceeded.
  EJitAtomicU64 t1DispatchCount;
  /// Timestamp of the final allowed dispatch (the one that reaches the limit),
  /// frozen exactly once under the same bucket observationLock as the count CAS
  /// (the token build uses its bucket read token, which already excludes
  /// publish/cancel), so a replacement attempt can never be stamped by its
  /// predecessor. 0 means the timestamp is unknown/unobserved; it is never the
  /// Tier-2 queue or compile time. The admission boundary itself is
  /// `t1DispatchCount >= t1DispatchLimit`, so a missing clock never re-opens
  /// admission.
  EJitAtomicU64 t1QuotaEnd;
};

//===----------------------------------------------------------------------===//
// EJitSharedCacheBucket: a fixed array of slots guarded by an embedded
// two-word reader/writer lock in the shared blob. Buckets are cache-line aligned so a writer to one bucket never
// false-shares with readers of another.
//===----------------------------------------------------------------------===//
struct alignas(kEJitSharedCacheLine) EJitSharedCacheBucket {
  EJitAtomicU32 writeFlag; ///< 0 = free, 1 = writer holds/pending
  EJitAtomicU32 readers;   ///< active reader count (token model)
  /// Monotonic publish sequence for the EJIT_SRE_TASKPOOL_NO_RECLAIM seqlock
  /// reader: the publisher makes it ODD before writing a slot and EVEN after
  /// (see bucketWrite/bucketWriteRelease). A load-only reader captures it
  /// before its scan and re-checks it after loading fnPtr; an unequal/odd value
  /// means a publish raced the read, so the reader discards and cleanly falls
  /// back. Zero per-hit atomic RMW on this line (unlike the token's readers
  /// counter). Only bumped in a NO_RECLAIM build; stays 0 otherwise, so the
  /// default token path is byte-for-byte unchanged.
  EJitAtomicU32 publishSeq;
  /// Leaf exclusion for the observed Tier-1 dispatch contract (ABI v22). The
  /// admission commit (identity re-check + count CAS + quotaEnd freeze) and
  /// every publish/cancel/reset that rewrites a slot's observation identity
  /// take this lock. It is a separate word the load-only reader never reads, so
  /// taking it neither sets writeFlag nor bumps publishSeq: a granted observed
  /// dispatch no longer invalidates a concurrent seqlock read (R1R-1). Lock
  /// order: writeFlag -> observationLock, and it is a leaf (never held while
  /// acquiring any other lock). It reuses the header padding, so every field
  /// offset and sizeof() are unchanged. Unused (always 0) in the default token
  /// build, where the bucket read token already excludes publish/cancel.
  EJitAtomicU32 observationLock;
  EJitSharedCacheSlot slots[kEJitSharedCacheSlots];
};

//===----------------------------------------------------------------------===//
// EJitSharedQueueCell: one Vyukov ring cell carrying a full request by value.
//===----------------------------------------------------------------------===//
struct EJitSharedQueueCell {
  EJitAtomicU32 sequence;
  EJitCompileRequest data;
};

//===----------------------------------------------------------------------===//
// EJitSharedPoolSplit: per-core readiness for ONE 2MiB code pool's 4K split.
//
// split_2m_to_4k and enable_ex affect only the CALLING core's stage-1 page
// table, so each core must split a given pool exactly once before it may seal
// any 4K page inside it. This POD tracks, per pool (open-addressed by base),
// which cores have completed the split (splitDoneMask) and which are mid-split
// (splitPreparingMask), so concurrent first-touch across cores and on one core
// is coordinated without a lock and a successful split publishes ready only
// after it actually succeeds. Core ids >= 64 cannot be memoized in the 64-bit
// masks and re-run the split on every hit.
//===----------------------------------------------------------------------===//
struct EJitSharedPoolSplit {
  EJitAtomicUPtr poolBase;          ///< claimed 2MiB pool base (0 = empty slot)
  EJitAtomicU64 splitDoneMask;      ///< bit c => core c finished the split
  EJitAtomicU64 splitPreparingMask; ///< bit c => core c is mid-split
};

//===----------------------------------------------------------------------===//
// EJitSharedDumpState: fixed-size cross-core diagnostic metadata.
//
// Full IR/ASM text remains in the owner worker's private gDumpStore. Shared
// memory carries only the active filter and enough metadata to direct a
// non-owner caller to the worker core that owns the latest capture.
//===----------------------------------------------------------------------===//
struct alignas(kEJitSharedCacheLine) EJitSharedDumpState {
  EJitAtomicU32 lock;          ///< 0 free, 1 locked by filter/capture/print
  EJitAtomicU32 filterEnabled; ///< bit0 active; bit1 IR-only; bit2 ASM-only
  EJitAtomicU32 hasDump;       ///< 1 => latest-capture metadata is valid
  EJitAtomicU32 status;        ///< bit2 => resultName was truncated
  uint32_t filterLen;
  uint32_t resultNameLen;
  uint32_t irSize;
  uint32_t asmSize;
  uint32_t keyHi;
  uint32_t keyLo;
  uint32_t workerCore;
  uint32_t reserved0;
  char filterName[kEJitSharedDumpNameBytes];
  char resultName[kEJitSharedDumpNameBytes];
};

//===----------------------------------------------------------------------===//
// EJitSharedCounters: lock-free statistics, all monotonic.
//
// The increments are gated by EJIT_STATS_ENABLE (see EJitStats.h): when that
// macro is undefined the EJIT_STAT_INC* call sites compile to nothing, so the
// per-call cacheHits RMW - the steady-state hot-path cost - vanishes. The
// FIELDS always remain here (shared-memory layout / stats ABI is stable); with
// stats off they simply stay zero and ejit_taskpool_get_stats() reports zeros.
//===----------------------------------------------------------------------===//
struct EJitSharedCounters {
  EJitAtomicU64 cacheHits;
  EJitAtomicU64 asyncCompiles;
  EJitAtomicU64 asyncEnqueues;
  EJitAtomicU64 alreadyPending;
  EJitAtomicU64 queueFull;
  EJitAtomicU64 compileFailed;
  EJitAtomicU64 publishFailed;
  EJitAtomicU64 instanceDisabled;
  EJitAtomicU64 instanceDisabledPreActivate; ///< Subset of instanceDisabled
                                             ///< that occurred before the first
                                             ///< setInstanceEnabled(true) —
                                             ///< i.e. the init→activate window.
  EJitAtomicU64 executePrepareFailed;
  /// PGO (v7, EJIT_ONLINE_PGO.md §10): Tier-1/Tier-2 compile counts + profile
  /// synthesis failures. Zero when PGO is off; fields always present for ABI.
  EJitAtomicU64 tier1Compiles;
  EJitAtomicU64 tier2Compiles;
  EJitAtomicU64 profileMergeFails;
};

//===----------------------------------------------------------------------===//
// EJitSharedCodePoolStats: owner-published mirror of the owner-core
// EJitCodePoolManager stats. The code pool itself is owner-private (only the
// worker core allocates/seals), so a non-owner core reading its own per-core
// manager sees pools=0. The owner publishes a fresh snapshot here after every
// successful compile (runCompile / sync publish), and every core reads this for
// ejit_print_code_pool_stats / ejit_get_code_pool_stats — so the diagnostic is
// consistent cross-core. Relaxed loads/stores: diagnostic only, monotone-ish.
//===----------------------------------------------------------------------===//
struct EJitSharedCodePoolStats {
  EJitAtomicU64 poolCount;
  EJitAtomicU64 sealedCount;
  EJitAtomicU64 activeCount;
  EJitAtomicU64 usedBytes;
  EJitAtomicU64 reservedBytes;
  EJitAtomicU64 wastedBytes;
  EJitAtomicU64 sealInvocations;
  EJitAtomicU64 splitInvocations;
  EJitAtomicU64 finalizedRangeCount;
  struct Detail {
    EJitAtomicU64 poolCount;
    EJitAtomicU64 sealedCount;
    EJitAtomicU64 activeCount;
    EJitAtomicU64 usedBytes;
    EJitAtomicU64 reservedBytes;
    EJitAtomicU64 wastedBytes;
    EJitAtomicU64 sealInvocations;
    EJitAtomicU64 splitInvocations;
    EJitAtomicU64 finalizedRangeCount;
  } near, far;
};

/// Plain (non-atomic) snapshot of code-pool stats, used as the callback
/// out-struct for the owner-private provider and as the reader return shape.
/// Mirrors EJitCodePoolManager::Stats field-for-field but stays decoupled from
/// the code-pool header so the shared-taskpool ABI does not depend on it.
struct EJitCodePoolStatsOut {
  struct Detail {
    uint64_t poolCount = 0;
    uint64_t sealedCount = 0;
    uint64_t activeCount = 0;
    uint64_t usedBytes = 0;
    uint64_t reservedBytes = 0;
    uint64_t wastedBytes = 0;
    uint64_t sealInvocations = 0;
    uint64_t splitInvocations = 0;
    uint64_t finalizedRangeCount = 0;
  };
  uint64_t poolCount = 0;
  uint64_t sealedCount = 0;
  uint64_t activeCount = 0;
  uint64_t usedBytes = 0;
  uint64_t reservedBytes = 0;
  uint64_t wastedBytes = 0;
  uint64_t sealInvocations = 0;
  uint64_t splitInvocations = 0;
  uint64_t finalizedRangeCount = 0;
  Detail near;
  Detail far;
};

//===----------------------------------------------------------------------===//
// EJitSharedTaskPoolState: the whole shared blob. One instance per shared
// memory region. Cache-line aligned, fields grouped to keep hot producer state
// (queue head/tail) off the same line as cold state.
//===----------------------------------------------------------------------===//
struct alignas(kEJitSharedCacheLine) EJitSharedTaskPoolState {
  //--- header: plain scalars written once by the owner BEFORE publishing Ready,
  //    validated by every other core. Compared by value (endian-safe).
  uint32_t magic;
  uint32_t abiVersion;
  uint32_t structSize;
  uint32_t headerReserved;

  //--- owner / init state machine (its own cache line)
  alignas(kEJitSharedCacheLine)
      EJitAtomicU32 initState; ///< EJitSharedInitState
  EJitAtomicU32
      ownerCoreId; ///< core that won election (kEJitInvalidCoreId if none)
  EJitAtomicU32 generation;         ///< bumps each (re)initialization
  EJitAtomicU32 lastInitError;      ///< error code recorded on Failed
  EJitAtomicU32 initAttempts;       ///< total election attempts (diagnostic)
  EJitAtomicU32 codeSharingEnabled; ///< 1 => any core may read cache fnPtr
  EJitAtomicU64 workerTaskId;       ///< platform worker task id (diagnostic)
  EJitAtomicU64 registrationFingerprint; ///< owner funcIndex/dimType mapping
                                         ///< digest; peers validate on attach
  /// Bumps on any event that can invalidate a cached (identity -> fnPtr)
  /// mapping: publish, eviction, version change, (re)initialization. Per-core
  /// L0 entries record the epoch they were filled at and are discarded on a
  /// mismatch. Read once per dispatch, written only on those rare events, so
  /// the line stays Shared in every core's L1 rather than bouncing. Sits in
  /// this cache line's padding, so sizeof() and later offsets are unchanged.
  EJitAtomicU32 dispatchEpoch;
  /// Cross-core diagnostic rendezvous. A producer increments request; the
  /// owner worker prints its local period_const ranking, publishes result, then
  /// advances complete. These fields are cold and stay in existing padding.
  EJitAtomicU32 periodConstRankingRequest;
  EJitAtomicU32 periodConstRankingComplete;
  EJitAtomicU32 periodConstRankingResult;

  //--- manual code-batch publication handshake (own cache line)
  alignas(kEJitSharedCacheLine) EJitAtomicU32 codeBatchRequestLock;
  EJitAtomicU32 codeBatchRequestState; ///< EJitCodeBatchRequestState

  //--- SwitchController state (own cache line)
  alignas(kEJitSharedCacheLine)
      EJitAtomicU8 enabled[kEJitSharedDimTypes][kEJitSharedInstances];
  EJitAtomicU32 version[kEJitSharedDimTypes][kEJitSharedInstances];
  EJitAtomicU32 mode; ///< EJitCompileMode (Off=0, Async=1)
  /// Counts inline-cache drains. Bumped by icacheDrainAll() AFTER it zeroes the
  /// shared cell table, so a resolve that started before the drain can tell its
  /// fnPtr may be specialized for period values that have since changed, and
  /// drop the fill rather than re-populate a cell the drain just cleared. The
  /// hit path never reads it: the cells are shared, so the drain reaches every
  /// core directly. Bumped, never reset.
  EJitAtomicU32 icacheDrainSeq;
  /// Drains currently zeroing the table. Raised before the first cell store and
  /// lowered after the sequence bump, so the pair brackets the whole drain: a
  /// fill that sees 0 at both ends of its resolve and an unchanged sequence
  /// provably did not overlap one. Needed because a drain that has passed a
  /// cell but not yet bumped the sequence would otherwise let a fill slip in
  /// behind it, and because several cores can drain at once.
  EJitAtomicU32 icacheDrainsInFlight;
  /// 1 => at least one cell has been armed since the last drain emptied the
  /// table. A drain reads this first and skips the whole walk when it is clear,
  /// which is what makes bring-up affordable: N cores each calling
  /// ejit_activate per instance produce N x instances drains, and until
  /// something is actually cached every one of them writes 0 over 0 across
  /// every cell of every registered slot (5 slots at dims 0..4 is ~70k cells
  /// per drain).
  ///
  /// Safety does NOT rest on this flag -- the in-flight/sequence bracket and
  /// the post-store retract already guarantee no cell survives a drain. The
  /// flag only removes work, and it errs on the side of doing it: icacheFill
  /// sets it with release BEFORE storing the cell, so any drain that could
  /// observe a non-null cell observes the flag first. A retracted fill leaves
  /// it set, which costs one redundant walk and nothing else.
  EJitAtomicU32 icacheArmed;
  /// 1 => at least one core needs per-core execute preparation (4K seal, or a
  /// wired prepareCode callback) before it may run JIT code.
  ///
  /// Must be SHARED, not per-facade: the property gates the 0-dim inline-cache
  /// fill, and a peer facade that was never handed the seal mode would evaluate
  /// its private copy as "no preparation needed" and arm the one shared scalar
  /// that every core reads. Published by any facade that observes it locally
  /// and never cleared except by (re)initialization -- "set" is the
  /// conservative direction, and being monotone means no core can race another
  /// into a weaker answer.
  EJitAtomicU32 icachePerCorePrepare;
  /// Number of bound facades that currently have a physical-code releaser
  /// wired. Non-zero disables the inline cache for EVERY core: code may then be
  /// freed and the probe does no HP-scan retire, so any cell still holding a
  /// pointer can dangle.
  ///
  /// Must be SHARED for the same reason, and it is a count rather than a flag
  /// because facades wire and unwire independently: the cache may only re-arm
  /// once the LAST releaser is gone.
  EJitAtomicU32 icacheReleasersWired;
  EJitAtomicU32 pgoEnabled;     ///< 1 => shared online-PGO trigger is enabled
  EJitAtomicU32 tier2Threshold; ///< shared hit threshold; 0 disables trigger
  /// 1 => every attached facade must opt into the same representative-PGO
  /// owner-command contract. This is a policy bit, not a local capability;
  /// mismatching peers are rejected before they can enqueue work.
  EJitAtomicU32 representativeSharingEnabled;
  /// Staged PGO admission. Entries are funcIndex + 1; zero means free.
  EJitAtomicU32 pgoAdmissionLock;
  EJitAtomicU32 pgoMaxActiveFunctions;
  EJitAtomicU32 pgoActiveFunctionCount;
  EJitAtomicU32 pgoActiveFunctions[kEJitSharedMaxConcurrentProfiles];
  EJitAtomicU64 pgoActiveAttemptTokens[kEJitSharedMaxConcurrentProfiles];
  /// Reserved v18 storage. Progress is read from live T1 hit counts on demand.
  EJitAtomicU32 reservedPgoProgress[kEJitSharedMaxConcurrentProfiles];
  EJitAtomicU64 pgoCompletedFunctions;
  EJitAtomicU64 pgoDeferredMisses;
  EJitAtomicU32 anyInstanceActivated; ///< 1 once any instance first
                                      ///< setInstanceEnabled(true); gates the
                                      ///< instanceDisabledPreActivate counter.
                                      ///< Reset on each (re)initialization.
                                      ///< Stats-only: this field and the
                                      ///< instanceDisabledPreActivate increment
                                      ///< are read/written only under
                                      ///< EJIT_STATS_ENABLE (see EJitStats.h);
                                      ///< with stats off the acquire-load gate
                                      ///< on the disabled path is compiled out.

  //--- flat dedup slots (own cache line). Each slot stores the exact claim
  //    (0 = free): the request-attempt token when that protocol is enabled,
  //    otherwise the owner generation. Release uses a matching CAS, so an old
  //    worker or callback cannot clear a newer claim for the same funcIndex.
  alignas(kEJitSharedCacheLine) EJitAtomicU64 inFlight[kEJitSharedMaxFuncIndex];

  //--- version-reuse logical request attempts (cold path, ABI v20)
  alignas(kEJitSharedCacheLine) EJitAtomicU32 requestAttemptsEnabled;
  EJitAtomicU32 attemptLock;
  EJitAtomicU32 attemptLiveCount;
  EJitAtomicU32 attemptHighWater;
  EJitAtomicU32 attemptFreeCursor;
  EJitAtomicU64 attemptRejectedFull;
  EJitAtomicU64 attemptRejectedBusy;
  EJitAtomicU64 attemptRejectedStale;
  EJitAtomicU64 attemptRejectedToken;
  EJitAtomicU64 attemptResumed;
  EJitAtomicU64 attemptCoalesced;
  EJitAtomicU64 candidateBudgetSuppressed;
  EJitAtomicU64 candidateBudgetEvicted;
  EJitAtomicU32 candidateBudgetRetained;
  EJitAtomicU64 admissionResumed;
  EJitAtomicU32 admissionWaiting;
  uint32_t attemptFunctionHeads[kEJitSharedMaxFuncIndex]; ///< attemptLock
  EJitAtomicU32 attemptHistoryWrite;
  EJitAtomicU32 attemptHistoryCount;
  /// Monotonic and deliberately preserved across owner re-initialization.
  /// UINT64_MAX is terminal exhaustion; it never wraps back to an old token.
  EJitAtomicU64 nextAttemptToken;
  EJitSharedRequestAttempt requestAttempts[kEJitSharedRequestAttemptCapacity];
  EJitSharedRequestAttemptHistory
      requestHistory[kEJitSharedRequestHistoryCapacity];

  //--- owner-routed representative-PGO callback commands (ABI v25)
  alignas(kEJitSharedCacheLine)
      EJitAtomicU64 representativeCommandEpoch;
  alignas(kEJitSharedCacheLine)
      EJitSharedRepresentativeCommand
          representativeCommands[kEJitSharedRepresentativeCommandCapacity];

  //--- MPSC queue: head and tail on SEPARATE cache lines (false-sharing), ring
  //    storage on its own.
  alignas(kEJitSharedCacheLine) EJitAtomicU32 enqueuePos;
  alignas(kEJitSharedCacheLine) EJitAtomicU32 dequeuePos;
  alignas(kEJitSharedCacheLine) EJitSharedQueueCell ring[kEJitSharedQueueSlots];

  //--- counters (own cache line)
  alignas(kEJitSharedCacheLine) EJitSharedCounters counters;

  //--- owner-published code-pool stats mirror (own cache line). Read by every
  //    core for ejit_print_code_pool_stats so the view is consistent cross-core
  //    (the real pools live owner-side only).
  alignas(kEJitSharedCacheLine) EJitSharedCodePoolStats codePoolStats;

  //--- per-core 4K split readiness, one entry per tracked 2MiB pool (own cache
  //    line). Open-addressed by pool base; see EJitSharedPoolSplit.
  alignas(kEJitSharedCacheLine)
      EJitSharedPoolSplit poolSplits[kEJitSharedPoolSlots];

  //--- bounded cross-core IR/ASM dump diagnostics (own cache line)
  alignas(kEJitSharedCacheLine) EJitSharedDumpState dump;

  //--- result cache (own cache line; each bucket is itself cache-line aligned)
  alignas(kEJitSharedCacheLine)
      EJitSharedCacheBucket buckets[kEJitSharedCacheBuckets];
};

//===----------------------------------------------------------------------===//
// Layout/ABI guarantees. NOTE on trivially-copyable: EJitAtomic<T> deliberately
// deletes its copy/move (an atomic cell identifies a fixed memory slot), so the
// blob is NOT trivially copyable and must NEVER be memcpy'd. It is instead
// initialized field-by-field in place (EJitSharedTaskPool::ownerInit) so it
// works on raw, uninitialized shared memory too. We therefore assert the
// properties that DO hold and matter for shared placement: standard layout (no
// vtable, predictable field offsets across cores) and trivial destruction (no
// teardown side effects when the shared region is reclaimed).
//===----------------------------------------------------------------------===//
static_assert(std::is_standard_layout<EJitSharedTaskPoolState>::value,
              "EJitSharedTaskPoolState must be standard-layout for shared "
              "placement at a common virtual address");
static_assert(std::is_trivially_destructible<EJitSharedTaskPoolState>::value,
              "EJitSharedTaskPoolState must be trivially destructible (no "
              "teardown side effects in shared memory)");
// The blob MUST be trivially default constructible: a namespace-scope global of
// this type then lands in .bss (zero-filled by the loader) with NO C++ dynamic
// initializer / _GLOBAL__sub_I / .init_array / startup memset. That is what
// guarantees no core ever re-zeros the shared queue/cache/owner state at load;
// only the elected owner field-initializes it via initSharedStorage (spec §11).
// It also makes the blob an implicit-lifetime type, so a real object exists in
// the shared region without UB.
static_assert(
    std::is_trivially_default_constructible<EJitSharedTaskPoolState>::value,
    "EJitSharedTaskPoolState must be trivially default constructible so its "
    "global needs no dynamic initialization (.init_array)");
static_assert(
    std::is_standard_layout<EJitSharedCacheSlot>::value &&
        std::is_trivially_destructible<EJitSharedCacheSlot>::value &&
        std::is_trivially_default_constructible<EJitSharedCacheSlot>::value,
    "EJitSharedCacheSlot must be POD-style");
static_assert(
    std::is_standard_layout<EJitSharedWritableRange>::value &&
        std::is_trivially_destructible<EJitSharedWritableRange>::value &&
        std::is_trivially_default_constructible<EJitSharedWritableRange>::value,
    "EJitSharedWritableRange must be POD-style");
static_assert(
    std::is_standard_layout<EJitSharedQueueCell>::value &&
        std::is_trivially_destructible<EJitSharedQueueCell>::value &&
        std::is_trivially_default_constructible<EJitSharedQueueCell>::value,
    "EJitSharedQueueCell must be POD-style");
static_assert(
    std::is_standard_layout<EJitSharedRepresentativeCommand>::value &&
        std::is_trivially_destructible<EJitSharedRepresentativeCommand>::value &&
        std::is_trivially_default_constructible<
            EJitSharedRepresentativeCommand>::value,
    "EJitSharedRepresentativeCommand must be POD-style");
static_assert(
    std::is_standard_layout<EJitSharedPoolSplit>::value &&
        std::is_trivially_destructible<EJitSharedPoolSplit>::value &&
        std::is_trivially_default_constructible<EJitSharedPoolSplit>::value,
    "EJitSharedPoolSplit must be POD-style");
static_assert(
    std::is_standard_layout<EJitSharedDumpState>::value &&
        std::is_trivially_destructible<EJitSharedDumpState>::value &&
        std::is_trivially_default_constructible<EJitSharedDumpState>::value,
    "EJitSharedDumpState must be POD-style");
static_assert(alignof(EJitSharedTaskPoolState) == kEJitSharedCacheLine,
              "EJitSharedTaskPoolState must be cache-line aligned");
static_assert(
    alignof(EJitSharedCacheBucket) == kEJitSharedCacheLine,
    "cache buckets must be cache-line aligned to avoid false sharing");
// The v22 observationLock MUST stay in the bucket header padding: it may not
// move the slot array or change the shared blob size (the ABI bump is for the
// new exclusion semantics, not for a layout change).
static_assert(offsetof(EJitSharedCacheBucket, observationLock) == 12,
              "observationLock must reuse the bucket header padding");
static_assert(offsetof(EJitSharedCacheBucket, slots) == 16,
              "observationLock must not move the bucket slot array");
static_assert(
    offsetof(EJitSharedTaskPoolState, magic) == 0,
    "magic must be the first word so a foreign/zero blob is rejected");

} // namespace ejit
} // namespace llvm

#endif // LLVM_EXECUTIONENGINE_EJIT_EJITSHAREDTASKPOOLSTATE_H
