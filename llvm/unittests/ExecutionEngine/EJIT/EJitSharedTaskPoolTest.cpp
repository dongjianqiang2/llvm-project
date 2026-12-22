//===-- EJitSharedTaskPoolTest.cpp - cross-core shared taskpool tests -----===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
//  Deterministic, single-thread tests for the cross-core SHARED taskpool. Many
//  "cores" are simulated inside one process by switching EJitCoreId between
//  calls — no real thread is needed to exercise owner election, the shared MPSC
//  queue, cross-core dedup, generation/version invalidation, and the commit
//  gate. One optional test uses the host platform task to run a real worker.
//
//===----------------------------------------------------------------------===//

#include "llvm/ExecutionEngine/EJIT/EJitSharedTaskPool.h"
#ifdef EJIT_SRE_PGO_VALUE_PROFILE
#include "llvm/ExecutionEngine/EJIT/EJitVpCollector.h"
#endif
#include "llvm/ExecutionEngine/EJIT/EJitModuleLoader.h"
#include "llvm/ExecutionEngine/EJIT/EJitOptions.h"
#include "gtest/gtest.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

using namespace llvm::ejit;

#if defined(_WIN32)
// COFF retains the diagnostic dump routine from the directly compiled
// taskpool object even though these tests never call it. Keep this standalone
// test target independent of the full module-loader implementation.
namespace llvm::ejit {
const std::string &EJitModuleLoader::getFuncNameByFuncIdx(uint32_t) const {
  static const std::string Empty;
  return Empty;
}
} // namespace llvm::ejit
#endif

namespace {

// A deterministic, non-null "compiled code" address derived from funcIndex. The
// tests never execute it; they only compare/cache it.
void *codeFor(uint32_t funcIndex) {
  return reinterpret_cast<void *>(0x100000ull +
                                  static_cast<uintptr_t>(funcIndex) * 64u);
}

bool mockCompile(void * /*ctx*/, const EJitCompileRequest &req, void **outFn) {
  *outFn = codeFor(req.funcIndex);
  return true;
}

// Deliberate production-compiler failure used by the request-attempt stale
// callback matrix. Returning false forces the worker's CompileFailure path so
// the attempt, dedup claim and borrow/publication events all settle together.
bool mockCompileAlwaysFail(void * /*ctx*/, const EJitCompileRequest & /*req*/,
                           void **outFn) {
  *outFn = nullptr;
  return false;
}

struct BoundPointerLog {
  uint32_t calls = 0;
  uint32_t argIndex = 0;
  uint32_t size = 0;
  uint32_t value = 0;
  const void *rawPtr = nullptr;
  uint32_t boundCount = 0;
};
bool mockCompileBoundPointer(void *ctx, const EJitCompileRequest &req,
                             void **outFn) {
  auto *log = static_cast<BoundPointerLog *>(ctx);
  ++log->calls;
  log->boundCount = req.boundCount;
  if (req.boundCount == 1) {
    const auto &Bound = req.boundPointers[0];
    log->argIndex = Bound.argIndex;
    log->size = Bound.size;
    log->rawPtr = Bound.rawPtr;
    if (Bound.size >= sizeof(log->value))
      std::memcpy(&log->value, Bound.rawPtr, sizeof(log->value));
  }
  *outFn = codeFor(req.funcIndex);
  return true;
}

// Compiler that toggles an instance mid-compile to model a deactivate landing
// during compilation (ctx = the pool).
struct ToggleCtx {
  EJitSharedTaskPool *pool;
  uint32_t dimType;
  uint32_t instanceId;
};
bool mockCompileThenToggle(void *ctx, const EJitCompileRequest &req,
                           void **outFn) {
  auto *t = static_cast<ToggleCtx *>(ctx);
  *outFn = codeFor(req.funcIndex);
  t->pool->setInstanceEnabled(t->dimType, t->instanceId, false); // bump version
  return true;
}

// Records every pointer handed to the release callback.
struct ReleaseLog {
  std::vector<void *> freed;
};
void mockRelease(void *ctx, void *oldFn) {
  static_cast<ReleaseLog *>(ctx)->freed.push_back(oldFn);
}

struct PrepareLog {
  std::vector<uint32_t> cores;
  bool succeed = true;
};
bool mockPrepareCode(void *ctx, const void * /*fnPtr*/) {
  auto *log = static_cast<PrepareLog *>(ctx);
  log->cores.push_back(EJitCoreId::current());
  return log->succeed;
}

struct RankingLog {
  uint32_t calls = 0;
  uint32_t callbackCore = kEJitInvalidCoreId;
  bool succeed = true;
};
bool mockPeriodConstRanking(void *ctx) {
  auto *log = static_cast<RankingLog *>(ctx);
  ++log->calls;
  log->callbackCore = EJitCoreId::current();
  return log->succeed;
}

struct DriveOwnerCtx {
  EJitSharedTaskPool *owner = nullptr;
  uint32_t requesterCore = 1;
};
void driveOwnerOnRequesterIdle(void *ctx, uint32_t /*ticks*/) {
  auto *drive = static_cast<DriveOwnerCtx *>(ctx);
  EJitCoreId::setCurrentForTest(0);
  (void)drive->owner->workerPollOnce();
  EJitCoreId::setCurrentForTest(drive->requesterCore);
}

//===----------------------------------------------------------------------===//
// 4K page-seal mocks: a per-core split + per-page seal that log which core ran
// them and (optionally) fail or inject a concurrent slot/generation change at a
// chosen seal step (to exercise the re-validate-after-prepare protocol).
//===----------------------------------------------------------------------===//
struct FourKLog {
  std::vector<std::pair<uintptr_t, uint32_t>> splits;  // (poolBase, core)
  std::vector<std::pair<uintptr_t, uint32_t>> seals;   // (pageVA, core)
  std::vector<std::pair<uintptr_t, uint32_t>> rwPages; // (pageVA, core)
  bool splitOk = true;
  int failSealAtIndex = -1;           // fail the Nth (0-based) seal call
  bool rwOk = true;                   // enable_rw success/fail switch
  int failRwAtIndex = -1;             // fail the Nth (0-based) enable_rw call
  void (*raceHook)(void *) = nullptr; // run during a chosen seal (no lock held)
  void *raceCtx = nullptr;
  int raceAtSealIndex = -1;
};
bool mockSplitPool(void *ctx, uintptr_t poolBase, uint64_t /*poolSize*/) {
  auto *l = static_cast<FourKLog *>(ctx);
  l->splits.push_back({poolBase, EJitCoreId::current()});
  return l->splitOk;
}
bool mockSealPage(void *ctx, uintptr_t pageVA) {
  auto *l = static_cast<FourKLog *>(ctx);
  int idx = static_cast<int>(l->seals.size());
  l->seals.push_back({pageVA, EJitCoreId::current()});
  if (l->raceHook && idx == l->raceAtSealIndex)
    l->raceHook(l->raceCtx); // simulate a concurrent publish during prepare
  if (l->failSealAtIndex == idx)
    return false;
  return true;
}
// Per-core enable_rw of a JIT function's runtime-writable data pages (e.g. the
// Tier-1 __profc_ counters). Logs (pageVA, core) so a test can prove the peer
// made exactly the counter pages writable before executing.
bool mockEnableRwPage(void *ctx, uintptr_t pageVA) {
  auto *l = static_cast<FourKLog *>(ctx);
  int idx = static_cast<int>(l->rwPages.size());
  l->rwPages.push_back({pageVA, EJitCoreId::current()});
  if (l->failRwAtIndex == idx)
    return false;
  return l->rwOk;
}

// Owner-side resolver of a compiled pointer to a (test-controlled) executable
// range. Mutating the RangeCtx between compiles models distinct code extents.
struct RangeCtx {
  uintptr_t poolBase = 0x40000000ull;
  uint64_t poolSize = 0x200000ull; // 2 MiB
  uintptr_t codeStart = 0x40000000ull;
  uint64_t codeSize = 64;
  uint32_t poolId = 0;
  EJitCodePoolKind poolKind = EJitCodePoolKind::Near;
  bool provide = true;
  // Runtime-writable ranges (v9): 0 => none (non-PGO / Tier-2). When set,
  // models the Tier-1 __profc_ counter pages a peer core must enable_rw.
  uint32_t writableCount = 0;
  uintptr_t writableAddr[kEJitSharedMaxWritableRanges] = {};
  uint64_t writableSize[kEJitSharedMaxWritableRanges] = {};
  // 1 => fixed RX pool: a peer must enable_rw the writable pages. Defaults true
  // so the writable-range tests exercise the enable_rw path; a dynamic-pool
  // test sets it false.
  uint32_t requiresPeerEnableRw = 1;
};
bool mockCodeRange(void *ctx, const void *fnPtr, EJitCompiledCodeInfo *out) {
  auto *r = static_cast<RangeCtx *>(ctx);
  if (!r->provide)
    return false;
  out->fnPtr = const_cast<void *>(fnPtr);
  out->codeStart = r->codeStart;
  out->codeSize = r->codeSize;
  out->poolBase = r->poolBase;
  out->poolSize = r->poolSize;
  out->poolId = r->poolId;
  out->poolKind = r->poolKind;
  out->writableCount = r->writableCount;
  out->requiresPeerEnableRw = r->requiresPeerEnableRw;
  for (uint32_t i = 0; i < kEJitSharedMaxWritableRanges; ++i) {
    out->writableRanges[i].addr =
        (i < r->writableCount) ? r->writableAddr[i] : 0;
    out->writableRanges[i].size =
        (i < r->writableCount) ? r->writableSize[i] : 0;
  }
  return true;
}

struct BatchPublishCtx {
  std::vector<void *> linked;
  std::vector<void *> ready;
  std::vector<EJitCompileRequest> compileOrder;
  std::string timeline;
  unsigned flushCalls = 0;
  unsigned activeCompiles = 0;
  unsigned maxActiveCompiles = 0;
  bool failCompile = false;
  bool failFlush = false;
  bool tier1ReadyImmediately = false;
  bool recordTimeline = false;
};
bool mockBatchCompile(void *ctx, const EJitCompileRequest &req, void **outFn) {
  auto *B = static_cast<BatchPublishCtx *>(ctx);
  ++B->activeCompiles;
  B->maxActiveCompiles = std::max(B->maxActiveCompiles, B->activeCompiles);
  if (B->recordTimeline)
    B->timeline.push_back('C');
  B->compileOrder.push_back(req);
  if (B->failCompile) {
    --B->activeCompiles;
    *outFn = nullptr;
    return false;
  }
  uintptr_t Cell = req.numDims ? req.dims[0].instanceId : 0;
  *outFn = reinterpret_cast<void *>(0x500000ull + Cell * 64u +
                                    B->compileOrder.size() * 0x1000u);
  if (B->tier1ReadyImmediately &&
      decodeReqTier(req.funcIndex) == kEJitTierInstrumented)
    B->ready.push_back(*outFn);
  else
    B->linked.push_back(*outFn);
  --B->activeCompiles;
  return true;
}
bool mockBatchReady(void *ctx, const void *fnPtr) {
  auto *B = static_cast<BatchPublishCtx *>(ctx);
  return std::find(B->ready.begin(), B->ready.end(), fnPtr) != B->ready.end();
}
bool mockBatchFlush(void *ctx) {
  auto *B = static_cast<BatchPublishCtx *>(ctx);
  if (B->recordTimeline)
    B->timeline.push_back('F');
  ++B->flushCalls;
  if (B->failFlush)
    return false;
  B->ready.insert(B->ready.end(), B->linked.begin(), B->linked.end());
  B->linked.clear();
  return true;
}

struct BatchTimelineIdleCtx {
  BatchPublishCtx *batch = nullptr;
  EJitSharedTaskPoolState *state = nullptr;
};

void mockBatchTimelineIdle(void *ctx, uint32_t ticks) {
  if (ticks == 1u)
    return;
  auto *T = static_cast<BatchTimelineIdleCtx *>(ctx);
  if (T->batch->recordTimeline)
    T->batch->timeline.push_back('D');
  // Stop the real worker loop after the post-publish throttle has run.
  if (!T->batch->timeline.empty() && T->batch->timeline.back() == 'D' &&
      T->batch->timeline.find('F') != std::string::npos)
    T->state->initState.storeRelease(
        static_cast<uint32_t>(EJitSharedInitState::Stopping));
}

struct TwentyFunctionTimelineCtx {
  BatchPublishCtx *batch = nullptr;
  EJitSharedTaskPool *owner = nullptr;
  EJitSharedTaskPoolState *state = nullptr;
  uint32_t firstFunc = 0;
  uint32_t admitted = 0;
  uint32_t tier1Triggered = 0;
  unsigned observedFlushes = 0;
};

void twentyFunctionTimelineIdle(void *ctx, uint32_t ticks) {
  auto *T = static_cast<TwentyFunctionTimelineCtx *>(ctx);
  if (ticks == 1u)
    return;
  T->batch->timeline.push_back('D');

  uint32_t Tier1Compiled = 0;
  uint32_t Tier2Compiled = 0;
  for (const EJitCompileRequest &Req : T->batch->compileOrder) {
    if (decodeReqTier(Req.funcIndex) == kEJitTierInstrumented)
      ++Tier1Compiled;
    else if (decodeReqTier(Req.funcIndex) == kEJitTierPgoUse)
      ++Tier2Compiled;
  }

  // Once every Tier-1 in the current four-function wave is executable, model
  // one threshold-crossing business hit per function to queue Tier-2.
  if (Tier1Compiled == T->admitted && T->tier1Triggered < T->admitted) {
    while (T->tier1Triggered < T->admitted) {
      const uint32_t Func = T->firstFunc + T->tier1Triggered++;
      auto Hit = T->owner->tryCacheHit0D(Func);
      if (Hit.hasReadToken)
        T->owner->releaseRead(Hit.bucketIndex);
    }
  }

  if (T->batch->flushCalls == T->observedFlushes)
    return;
  T->observedFlushes = T->batch->flushCalls;
  if (T->admitted < 20u) {
    const uint32_t WaveEnd = std::min(T->admitted + 4u, 20u);
    while (T->admitted < WaveEnd) {
      const uint32_t Func = T->firstFunc + T->admitted++;
      (void)T->owner->compileOrGet(Func, nullptr, 0, codeFor(Func));
    }
    return;
  }
  if (Tier2Compiled == 20u)
    T->state->initState.storeRelease(
        static_cast<uint32_t>(EJitSharedInitState::Stopping));
}
bool mockBatchRange(void *ctx, const void *fnPtr, EJitCompiledCodeInfo *out) {
  if (!mockBatchReady(ctx, fnPtr))
    return false;
  uintptr_t Addr = reinterpret_cast<uintptr_t>(fnPtr);
  out->fnPtr = const_cast<void *>(fnPtr);
  out->codeStart = Addr;
  out->codeSize = 64;
  out->poolBase = Addr & ~static_cast<uintptr_t>(0x1fffff);
  out->poolSize = 0x200000;
  return true;
}

// Compiler that returns a distinct, non-null pointer on every call (models a
// recompile landing at a new code address).
struct SeqCompiler {
  uint32_t n = 0;
};
bool mockCompileSeq(void *ctx, const EJitCompileRequest & /*req*/,
                    void **outFn) {
  auto *s = static_cast<SeqCompiler *>(ctx);
  *outFn = reinterpret_cast<void *>(0x200000ull +
                                    static_cast<uintptr_t>(++s->n) * 64u);
  return true;
}

struct PublishObserver {
  uint32_t calls = 0;
  bool lastPublished = false;
  uint32_t lastBoundCount = 0;
  const void *lastRawPtr = nullptr;

  static void notify(void *ctx, const EJitCompileRequest &req, bool published) {
    auto *self = static_cast<PublishObserver *>(ctx);
    ++self->calls;
    self->lastPublished = published;
    self->lastBoundCount = req.boundCount;
    self->lastRawPtr = req.boundCount ? req.boundPointers[0].rawPtr : nullptr;
  }
};

// Injectable worker hooks. The entry is never run on a real thread here; tests
// drive pollOne() manually, so these only prove "exactly one worker started".
struct WorkerHooks {
  int starts = 0;
  int stops = 0;
  bool failNext = false;
  uint32_t startCore = kEJitInvalidCoreId;
};
bool mockWorkerStart(void *ctx, EJitSharedTaskPool::WorkerEntryFn /*entry*/,
                     void * /*entryCtx*/, uint64_t *outTaskId) {
  auto *w = static_cast<WorkerHooks *>(ctx);
  if (w->failNext)
    return false;
  ++w->starts;
  w->startCore = EJitCoreId::current();
  *outTaskId = 0xABCDull;
  return true;
}
void mockWorkerStop(void *ctx) { ++static_cast<WorkerHooks *>(ctx)->stops; }

struct BlockingRepresentativeAdmission {
  std::atomic<bool> entered{false};
  std::atomic<bool> allow{false};
};

EJitSharedTaskPool::SamplingAdmission blockRepresentativeAdmission(
    void *ctx, uint32_t, const EJitDimPair *, uint32_t, uint32_t, uint64_t) {
  auto *Block = static_cast<BlockingRepresentativeAdmission *>(ctx);
  Block->entered.store(true, std::memory_order_release);
  while (!Block->allow.load(std::memory_order_acquire))
    std::this_thread::yield();
  return EJitSharedTaskPool::SamplingAdmission::Grant;
}

struct RepresentativeReleasePause {
  std::atomic<uint32_t> calls{0};
  std::atomic<bool> firstEntered{false};
  std::atomic<bool> secondEntered{false};
  std::atomic<bool> resumeFirst{false};
  std::atomic<bool> resumeSecond{false};
};

void pauseRepresentativeRelease(void *ctx) {
  auto *Pause = static_cast<RepresentativeReleasePause *>(ctx);
  const uint32_t Call = Pause->calls.fetch_add(1, std::memory_order_acq_rel) + 1;
  if (Call == 1) {
    Pause->firstEntered.store(true, std::memory_order_release);
    while (!Pause->resumeFirst.load(std::memory_order_acquire))
      std::this_thread::yield();
  } else if (Call == 2) {
    Pause->secondEntered.store(true, std::memory_order_release);
    while (!Pause->resumeSecond.load(std::memory_order_acquire))
      std::this_thread::yield();
  }
}

// Stands in for building/releasing the owner's ORC engine, and records what the
// blob looked like WHILE it ran -- the ordering against the worker start and
// the Ready publish is the contract, not just that it ran.
struct OwnerEngineLog {
  int built = 0;
  int released = 0;
  bool failBuild = false;
  uint32_t coreAtBuild = kEJitInvalidCoreId;
  uint32_t stateAtBuild = 0xFFFFFFFFu;
  uint64_t taskIdAtBuild = ~0ull;
  int workerStartsAtBuild = -1;
  uint32_t stateAtRelease = 0xFFFFFFFFu;
  int workerStopsAtRelease = -1;
  EJitSharedTaskPoolState *state = nullptr;
  const WorkerHooks *hooks = nullptr;
};
bool mockOwnerElected(void *ctx) {
  auto *l = static_cast<OwnerEngineLog *>(ctx);
  ++l->built;
  l->coreAtBuild = EJitCoreId::current();
  if (l->state) {
    l->stateAtBuild = l->state->initState.loadAcquire();
    l->taskIdAtBuild = l->state->workerTaskId.loadAcquire();
  }
  if (l->hooks)
    l->workerStartsAtBuild = l->hooks->starts;
  return !l->failBuild;
}
void mockOwnerReleased(void *ctx) {
  auto *l = static_cast<OwnerEngineLog *>(ctx);
  ++l->released;
  if (l->state)
    l->stateAtRelease = l->state->initState.loadAcquire();
  if (l->hooks)
    l->workerStopsAtRelease = l->hooks->stops;
}

// A worker start hook that ignores its ctx (returns success), so a test can
// share a non-WorkerHooks ctx between start and stop hooks.
bool startOkIgnoreCtx(void * /*ctx*/,
                      EJitSharedTaskPool::WorkerEntryFn /*entry*/,
                      void * /*entryCtx*/, uint64_t *outTaskId) {
  if (outTaskId)
    *outTaskId = 1;
  return true;
}

EJitDimPair dim(uint32_t t, uint32_t i) { return EJitDimPair{t, i}; }

class SharedTaskPoolTest : public ::testing::Test {
protected:
  void SetUp() override {
    EJitCoreId::resetForTest();
    // Unregister every icache slot around EVERY test, not just the icache ones.
    // The registry is process-static and its bases are test-local arrays, so a
    // slot left registered by a test that returned early (a failed ASSERT)
    // would have icacheDrainAll() -- which any setInstanceEnabled reaches --
    // write through a dangling pointer in the next test.
    ejitIcacheClearAll();
    state_ = std::make_unique<EJitSharedTaskPoolState>();
  }
  void TearDown() override {
    ejitIcacheClearAll();
    EJitCoreId::resetForTest();
  }

  void checkCompilePolicyAttach(bool OwnerPreserved, bool PeerPreserved,
                                EJitSharedTaskPool::InitResult Expected) {
    constexpr uint64_t Functions = 0x1234, Lifecycles = 0x5678;
    Config OwnerCfg, PeerCfg;
    OwnerCfg.preserveDimensions = OwnerPreserved;
    PeerCfg.preserveDimensions = PeerPreserved;
    PeerCfg.enableVersionHashes = true; // worker-local; must not affect attach
    const auto Fingerprint = [&](const Config &Cfg) {
      return sharedCompilePolicyFingerprint(Functions, Lifecycles, Cfg);
    };
    const uint64_t Legacy = Functions * 0x9e3779b97f4a7c15ULL ^ Lifecycles;
    Config Baseline;
    Baseline.enableProfileAudit = false;
    EXPECT_EQ(Fingerprint(Baseline), Legacy);
    EJitSharedTaskPool Owner, Peer;
    Owner.bind(state_.get());
    Owner.setCompiler(&mockCompile, nullptr);
    Owner.setMode(EJitCompileMode::Async);
    Owner.setRegistrationFingerprint(Fingerprint(OwnerCfg));
    EJitCoreId::setCurrentForTest(0);
    ASSERT_EQ(Owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);
    Peer.bind(state_.get());
    Peer.setRegistrationFingerprint(Fingerprint(PeerCfg));
    EJitCoreId::setCurrentForTest(1);
    EXPECT_EQ(Peer.init(), Expected);
    EXPECT_FALSE(Peer.isOwner());
  }

  void checkAndReleaseHit(EJitSharedTaskPool &pool,
                          const EJitSharedTaskPool::CompileOrGetResult &hit) {
    ASSERT_EQ(hit.status, EJitCompileOrGetStatus::CacheHit);
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
    EXPECT_FALSE(hit.hasReadToken);
    ASSERT_EQ(hit.bucketIndex, kEJitSharedCacheBuckets);
    for (const auto &bucket : state_->buckets)
      EXPECT_EQ(bucket.readers.loadAcquire(), 0u);
    pool.releaseRead(hit.bucketIndex); // sentinel: wrapper release is a no-op
#else
    ASSERT_TRUE(hit.hasReadToken);
    ASSERT_LT(hit.bucketIndex, kEJitSharedCacheBuckets);
    EXPECT_GT(state_->buckets[hit.bucketIndex].readers.loadAcquire(), 0u);
    pool.releaseRead(hit.bucketIndex);
    EXPECT_EQ(state_->buckets[hit.bucketIndex].readers.loadAcquire(), 0u);
#endif
  }


  // Ordinary hits retain code forever in NO_RECLAIM. Representative sampling
  // has a separate lifetime contract and is checked by its execution tests.
  void expectOrdinaryHitToken(const EJitSharedTaskPool::CompileOrGetResult &Hit) {
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
    EXPECT_FALSE(Hit.hasReadToken);
    EXPECT_EQ(Hit.bucketIndex, kEJitSharedCacheBuckets);
    expectNoReaders();
#else
    EXPECT_TRUE(Hit.hasReadToken);
    ASSERT_LT(Hit.bucketIndex, kEJitSharedCacheBuckets);
    EXPECT_GT(state_->buckets[Hit.bucketIndex].readers.loadAcquire(), 0u);
#endif
  }

  void expectNoReaders() {
    for (uint32_t B = 0; B < kEJitSharedCacheBuckets; ++B)
      EXPECT_EQ(state_->buckets[B].readers.loadAcquire(), 0u) << "bucket " << B;
  }

  // Register a test-local stand-in for the wrapper's @__ejit_icache_fn_<name>
  // cell table. \p missFn non-null models a SENTINEL-form slot (NumDims <= 2,
  // timing off): the table is defined pre-filled with &MissFn and the runtime
  // must write that value back on drain / retract.
  void registerSlot(uint32_t funcIndex, void *base, uint32_t numDims,
                    const void *missFn = nullptr) {
    ASSERT_EQ(ejitIcacheRegisterSlot(funcIndex, base, numDims, missFn),
              EJitIcacheRegResult::Ok);
  }

  // Bring up a single owner on core 0 with the mock compiler and (by default)
  // no injected worker (the test drives pollOne()).
  void bringUpOwner(EJitSharedTaskPool &pool, bool codeSharing = false,
                    bool requestAttempts = false, bool pgoEnabled = false) {
    EJitCoreId::setCurrentForTest(0);
    pool.bind(state_.get());
    pool.setCompiler(&mockCompile, nullptr);
    pool.setMode(EJitCompileMode::Async);
    pool.setCodeSharingEnabled(codeSharing);
    if (pgoEnabled)
      pool.setPgoEnabled(true, 1);
    if (requestAttempts)
      ASSERT_TRUE(pool.setRequestAttemptsEnabled(true));
    ASSERT_EQ(pool.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  }

  // Bring up a 4K-seal owner with code sharing ON, an injected range provider,
  // and mock per-core split + per-page seal callbacks.
  void bringUpOwner4K(EJitSharedTaskPool &pool, FourKLog &fourK,
                      RangeCtx &range) {
    EJitCoreId::setCurrentForTest(0);
    pool.bind(state_.get());
    pool.setCompiler(&mockCompile, nullptr);
    pool.setMode(EJitCompileMode::Async);
    pool.setCodeSharingEnabled(true);
    pool.setSealMode(true);
    pool.setCodeRangeProvider(&mockCodeRange, &range);
    pool.setSplitPoolCallback(&mockSplitPool, &fourK);
    pool.setSealPageCallback(&mockSealPage, &fourK);
    pool.setEnableRwPageCallback(&mockEnableRwPage, &fourK);
    ASSERT_EQ(pool.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  }

  // Compile + publish one (funcIndex, no-dims) entry on the owner core.
  void publish(EJitSharedTaskPool &owner, uint32_t funcIndex) {
    EJitCoreId::setCurrentForTest(0);
    ASSERT_EQ(
        owner.compileOrGet(funcIndex, nullptr, 0, codeFor(funcIndex)).status,
        EJitCompileOrGetStatus::EnqueuedPending);
    ASSERT_TRUE(owner.pollOne());
  }

  EJitSharedCacheSlot *findReadySlot(uint32_t funcIndex) {
    for (uint32_t b = 0; b < kEJitSharedCacheBuckets; ++b)
      for (uint32_t s = 0; s < kEJitSharedCacheSlots; ++s) {
        EJitSharedCacheSlot &Slot = state_->buckets[b].slots[s];
        if (Slot.state.loadAcquire() ==
                static_cast<uint32_t>(EJitSharedSlotState::Ready) &&
            Slot.funcIndex == funcIndex)
          return &Slot;
      }
    return nullptr;
  }

  std::unique_ptr<EJitSharedTaskPoolState> state_;
};

//===----------------------------------------------------------------------===//
// 15/ABI: layout + static-assert-backed properties, header stamped on init.
//===----------------------------------------------------------------------===//
TEST_F(SharedTaskPoolTest, AbiLayoutAndHeader) {
  EXPECT_TRUE(std::is_standard_layout<EJitSharedTaskPoolState>::value);
  EXPECT_TRUE(std::is_trivially_destructible<EJitSharedTaskPoolState>::value);
  EXPECT_EQ(alignof(EJitSharedTaskPoolState), kEJitSharedCacheLine);
  EXPECT_EQ(offsetof(EJitSharedTaskPoolState, magic), 0u);

  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  EXPECT_EQ(state_->magic, kEJitSharedAbiMagic);
  EXPECT_EQ(state_->abiVersion, kEJitSharedAbiVersion);
  EXPECT_EQ(state_->structSize, sizeof(EJitSharedTaskPoolState));
  EXPECT_EQ(offsetof(EJitSharedRepresentativeCommand, recycleLease),
            offsetof(EJitSharedRepresentativeCommand, incarnation) +
                sizeof(EJitAtomicU64));
  EXPECT_EQ(state_->representativeCommandEpoch.loadAcquire(), 0u);
  for (const auto &Command : state_->representativeCommands) {
    EXPECT_EQ(Command.state.loadAcquire(),
              static_cast<uint32_t>(EJitSharedRepresentativeCommandState::Free));
    EXPECT_EQ(Command.requesterReleased.loadAcquire(), 1u);
    EXPECT_EQ(Command.incarnation.loadAcquire(), 0u);
    EXPECT_EQ(Command.recycleLease.loadAcquire(), 0u);
  }
}

// A timed-out requester must not recycle a command while the owner callback is
// still using it. The requester release is the only path that makes a command
// reusable, and the owner may finish a Running callback afterwards.
TEST_F(SharedTaskPoolTest, RepresentativeMailboxTimeoutKeepsRunningLease) {
  EJitSharedTaskPool Owner;
  EJitSharedTaskPool Peer;
  EJitCoreId::setCurrentForTest(0);
  Owner.bind(state_.get());
  Owner.setMode(EJitCompileMode::Async);
  Owner.setRepresentativeSharingEnabled(true);
  BlockingRepresentativeAdmission Block;
  Owner.setSamplingAdmissionCallback(&blockRepresentativeAdmission, &Block);
  ASSERT_EQ(Owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);

  EJitCoreId::setCurrentForTest(1);
  Peer.bind(state_.get());
  Peer.setMode(EJitCompileMode::Async);
  Peer.setRepresentativeSharingEnabled(true);
  ASSERT_EQ(Peer.init(), EJitSharedTaskPool::InitResult::AttachedReady);

  EJitSharedTaskPool::SamplingAdmission Result =
      EJitSharedTaskPool::SamplingAdmission::Grant;
  std::atomic<bool> PeerDone{false};
  std::thread Producer([&] {
    EJitCoreId::setCurrentForTest(1);
    Result = Peer.requestRepresentativeAdmission(7, nullptr, 0, 0, 0);
    PeerDone.store(true, std::memory_order_release);
  });
  std::thread Service([&] {
    EJitCoreId::setCurrentForTest(0);
    while (!PeerDone.load(std::memory_order_acquire) &&
           !Block.entered.load(std::memory_order_acquire)) {
      (void)Owner.workerPollOnce();
      std::this_thread::yield();
    }
    // If the callback was entered, workerPollOnce() is still inside it here.
    if (!Block.entered.load(std::memory_order_acquire))
      (void)Owner.workerPollOnce();
  });

  bool Entered = false;
  const auto EnterDeadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (!(Entered = Block.entered.load(std::memory_order_acquire)) &&
         std::chrono::steady_clock::now() < EnterDeadline)
    std::this_thread::yield();
  EXPECT_TRUE(Entered);

  bool Returned = false;
  const auto ReturnDeadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (!(Returned = PeerDone.load(std::memory_order_acquire)) &&
         std::chrono::steady_clock::now() < ReturnDeadline)
    std::this_thread::yield();
  EXPECT_TRUE(Returned);
  if (Entered && Returned) {
    EXPECT_EQ(Result, EJitSharedTaskPool::SamplingAdmission::Deny);
    uint32_t Running = 0;
    uint32_t NonFree = 0;
    for (const auto &Command : state_->representativeCommands) {
      const uint32_t State = Command.state.loadAcquire();
      Running += State == static_cast<uint32_t>(
                             EJitSharedRepresentativeCommandState::Running);
      NonFree += State != static_cast<uint32_t>(
                            EJitSharedRepresentativeCommandState::Free);
    }
    EXPECT_EQ(Running, 1u);
    EXPECT_EQ(NonFree, 1u);
  }

  Block.allow.store(true, std::memory_order_release);
  Producer.join();
  Service.join();
  for (const auto &Command : state_->representativeCommands)
    EXPECT_EQ(Command.state.loadAcquire(),
              static_cast<uint32_t>(EJitSharedRepresentativeCommandState::Free));
  EJitCoreId::setCurrentForTest(0);
  Owner.ownerShutdown();
}

// The requester release itself is an asynchronous handoff: after it publishes
// release, the owner may finish a timed-out callback and recycle the slot
// before the requester performs its final action. Pause that handoff, force the
// owner to reuse the same slot, and prove the old requester cannot free the new
// Complete reply. This is the deterministic ABA window from the cross-core
// review, not a timeout-probability test.
TEST_F(SharedTaskPoolTest,
       RepresentativeReleaseCannotFreeReusedCommandAfterPause) {
  EJitSharedTaskPool Owner;
  EJitSharedTaskPool Peer;
  EJitCoreId::setCurrentForTest(0);
  Owner.bind(state_.get());
  Owner.setMode(EJitCompileMode::Async);
  Owner.setRepresentativeSharingEnabled(true);
  BlockingRepresentativeAdmission Block;
  Owner.setSamplingAdmissionCallback(&blockRepresentativeAdmission, &Block);
  ASSERT_EQ(Owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);

  EJitCoreId::setCurrentForTest(1);
  Peer.bind(state_.get());
  Peer.setMode(EJitCompileMode::Async);
  Peer.setRepresentativeSharingEnabled(true);
  RepresentativeReleasePause Pause;
  Peer.setRepresentativeReleasePauseHook(&pauseRepresentativeRelease, &Pause);
  ASSERT_EQ(Peer.init(), EJitSharedTaskPool::InitResult::AttachedReady);

  EJitSharedTaskPool::SamplingAdmission AResult =
      EJitSharedTaskPool::SamplingAdmission::Grant;
  std::atomic<bool> ADone{false};
  std::thread A([&] {
    EJitCoreId::setCurrentForTest(1);
    AResult = Peer.requestRepresentativeAdmission(7, nullptr, 0, 0, 0);
    ADone.store(true, std::memory_order_release);
  });
  std::thread ServiceA([&] {
    EJitCoreId::setCurrentForTest(0);
    while (!Block.entered.load(std::memory_order_acquire) &&
           !ADone.load(std::memory_order_acquire)) {
      (void)Owner.workerPollOnce();
      std::this_thread::yield();
    }
    (void)Owner.workerPollOnce();
  });

  auto waitFor = [](const std::atomic<bool> &Flag) {
    const auto Deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!Flag.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < Deadline)
      std::this_thread::yield();
    return Flag.load(std::memory_order_acquire);
  };
  const bool AReleaseEntered = waitFor(Pause.firstEntered);
  EXPECT_TRUE(AReleaseEntered);
  if (!AReleaseEntered)
    Pause.resumeFirst.store(true, std::memory_order_release);

  uint32_t AIndex = kEJitSharedRepresentativeCommandCapacity;
  uint64_t AIncarnation = 0;
  for (uint32_t I = 0; I < kEJitSharedRepresentativeCommandCapacity; ++I) {
    auto &Command = state_->representativeCommands[I];
    if (Command.state.loadAcquire() == static_cast<uint32_t>(
                                          EJitSharedRepresentativeCommandState::Running)) {
      AIndex = I;
      AIncarnation = Command.incarnation.loadAcquire();
      break;
    }
  }
  EXPECT_NE(AIndex, kEJitSharedRepresentativeCommandCapacity);
  EXPECT_NE(AIncarnation, 0u);

  Block.allow.store(true, std::memory_order_release);
  const auto AFreeDeadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(2);
  bool ARecycled = false;
  while (AIndex < kEJitSharedRepresentativeCommandCapacity &&
         std::chrono::steady_clock::now() < AFreeDeadline) {
    ARecycled = state_->representativeCommands[AIndex].state.loadAcquire() ==
                static_cast<uint32_t>(EJitSharedRepresentativeCommandState::Free);
    if (ARecycled)
      break;
    std::this_thread::yield();
  }
  EXPECT_TRUE(ARecycled);

  EJitSharedTaskPool::SamplingAdmission BResult =
      EJitSharedTaskPool::SamplingAdmission::Deny;
  std::atomic<bool> BDone{false};
  std::thread B;
  std::thread ServiceB;
  if (ARecycled) {
    B = std::thread([&] {
      EJitCoreId::setCurrentForTest(1);
      BResult = Peer.requestRepresentativeAdmission(8, nullptr, 0, 0, 0);
      BDone.store(true, std::memory_order_release);
    });
    ServiceB = std::thread([&] {
      EJitCoreId::setCurrentForTest(0);
      while (!Pause.secondEntered.load(std::memory_order_acquire) &&
             !BDone.load(std::memory_order_acquire)) {
        (void)Owner.workerPollOnce();
        std::this_thread::yield();
      }
    });
  }

  const bool BReleaseEntered = waitFor(Pause.secondEntered);
  if (ARecycled)
    EXPECT_TRUE(BReleaseEntered);

  uint32_t BIndex = kEJitSharedRepresentativeCommandCapacity;
  uint64_t BLease = 0;
  if (BReleaseEntered) {
    for (uint32_t I = 0; I < kEJitSharedRepresentativeCommandCapacity; ++I) {
      auto &Command = state_->representativeCommands[I];
      const uint64_t Lease = Command.recycleLease.loadAcquire();
      if (Command.state.loadAcquire() == static_cast<uint32_t>(
                                            EJitSharedRepresentativeCommandState::Complete) &&
          (Lease & kEJitRepresentativeCommandRecycleReleased) != 0) {
        BIndex = I;
        BLease = Lease;
        break;
      }
    }
    EXPECT_EQ(BIndex, AIndex);
    EXPECT_EQ(BLease & kEJitRepresentativeCommandRecycleClaimed, 0u);
  }

  Pause.resumeFirst.store(true, std::memory_order_release);
  A.join();
  ServiceA.join();
  if (AReleaseEntered)
    EXPECT_EQ(AResult, EJitSharedTaskPool::SamplingAdmission::Deny);
  if (BReleaseEntered &&
      BIndex < kEJitSharedRepresentativeCommandCapacity) {
    // A resumes after B is Complete. Its lease no longer names the slot, so
    // the B reply must remain consumable until B performs its own release.
    EXPECT_EQ(state_->representativeCommands[BIndex].state.loadAcquire(),
              static_cast<uint32_t>(EJitSharedRepresentativeCommandState::Complete));
    EXPECT_EQ(state_->representativeCommands[BIndex].recycleLease.loadAcquire(),
              BLease);
  }

  Pause.resumeSecond.store(true, std::memory_order_release);
  if (B.joinable())
    B.join();
  if (ServiceB.joinable())
    ServiceB.join();
  if (BReleaseEntered)
    EXPECT_EQ(BResult, EJitSharedTaskPool::SamplingAdmission::Grant);
  if (BReleaseEntered &&
      BIndex < kEJitSharedRepresentativeCommandCapacity)
    EXPECT_EQ(state_->representativeCommands[BIndex].state.loadAcquire(),
              static_cast<uint32_t>(EJitSharedRepresentativeCommandState::Free));
  for (const auto &Command : state_->representativeCommands)
    EXPECT_EQ(Command.state.loadAcquire(),
              static_cast<uint32_t>(EJitSharedRepresentativeCommandState::Free));
  EJitCoreId::setCurrentForTest(0);
  Owner.ownerShutdown();
}

// Re-initialization must fail closed when an abandoned Filling lease has not
// received the requester's release. initSharedStorage() must not overwrite it
// with a new generation.
TEST_F(SharedTaskPoolTest, ReinitRefusesUnreleasedRepresentativeMailbox) {
  EJitSharedTaskPool Owner;
  EJitCoreId::setCurrentForTest(0);
  Owner.bind(state_.get());
  Owner.setMode(EJitCompileMode::Async);
  Owner.setRepresentativeSharingEnabled(true);
  ASSERT_EQ(Owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  auto &Command = state_->representativeCommands[0];
  uint32_t Free = static_cast<uint32_t>(
      EJitSharedRepresentativeCommandState::Free);
  ASSERT_TRUE(Command.state.compareExchange(
      Free, static_cast<uint32_t>(
                EJitSharedRepresentativeCommandState::Filling)));
  Command.requesterReleased.storeRelease(0);
  Command.incarnation.storeRelease(17);
  Command.recycleLease.storeRelease(17);

  Owner.ownerShutdown();
  EXPECT_EQ(Command.state.loadAcquire(),
            static_cast<uint32_t>(EJitSharedRepresentativeCommandState::Failed));

  EJitSharedTaskPool Reinit;
  EJitCoreId::setCurrentForTest(0);
  Reinit.bind(state_.get());
  Reinit.setMode(EJitCompileMode::Async);
  Reinit.setRepresentativeSharingEnabled(true);
  EXPECT_EQ(Reinit.init(), EJitSharedTaskPool::InitResult::OwnerFailed);
  EXPECT_EQ(state_->lastInitError.loadAcquire(),
            static_cast<uint32_t>(EJitSharedInitError::RepresentativeCommandDrainFailed));
  EXPECT_EQ(Command.state.loadAcquire(),
            static_cast<uint32_t>(EJitSharedRepresentativeCommandState::Failed));
}

// A process-global instance of the shared blob must require no C++ dynamic
// initialization. Otherwise each image/core can emit and run a
// _GLOBAL__sub_I constructor that clears the shared section after another core
// has already published queue/cache/owner state.
TEST_F(SharedTaskPoolTest, SharedStateRequiresNoDynamicInitialization) {
  EXPECT_TRUE(
      std::is_trivially_default_constructible<EJitSharedTaskPoolState>::value)
      << "shared state must not emit .init_array initialization";
}

//===----------------------------------------------------------------------===//
// 1/ Owner election: exactly one owner across simulated cores.
//===----------------------------------------------------------------------===//
TEST_F(SharedTaskPoolTest, ExactlyOneOwnerAcrossCores) {
  EJitSharedTaskPool c0, c1, c2;
  for (auto *p : {&c0, &c1, &c2}) {
    p->bind(state_.get());
    p->setCompiler(&mockCompile, nullptr);
    p->setMode(EJitCompileMode::Async);
  }
  EJitCoreId::setCurrentForTest(0);
  EXPECT_EQ(c0.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  EJitCoreId::setCurrentForTest(1);
  EXPECT_EQ(c1.init(), EJitSharedTaskPool::InitResult::AttachedReady);
  EJitCoreId::setCurrentForTest(2);
  EXPECT_EQ(c2.init(), EJitSharedTaskPool::InitResult::AttachedReady);

  EXPECT_TRUE(c0.isOwner());
  EXPECT_FALSE(c1.isOwner());
  EXPECT_FALSE(c2.isOwner());
  EXPECT_EQ(state_->ownerCoreId.loadAcquire(), 0u);

  // Idempotency: the owner re-observing init() stays Ready, no re-election.
  EJitCoreId::setCurrentForTest(0);
  EXPECT_EQ(c0.init(), EJitSharedTaskPool::InitResult::AttachedReady);
}

TEST_F(SharedTaskPoolTest, PeerRequestsPeriodConstRankingFromOwnerWorker) {
  EJitSharedTaskPool owner;
  RankingLog log;
  owner.setPeriodConstRankingCallback(&mockPeriodConstRanking, &log);
  bringUpOwner(owner);

  EJitSharedTaskPool peer;
  DriveOwnerCtx drive{&owner, 1};
  peer.bind(state_.get());
  peer.setMode(EJitCompileMode::Async);
  peer.setWorkerIdleHook(&driveOwnerOnRequesterIdle, &drive);
  EJitCoreId::setCurrentForTest(1);
  ASSERT_EQ(peer.init(), EJitSharedTaskPool::InitResult::AttachedReady);

  // Each ranking ticket is served even with compile work queued. The same
  // worker turn must also dequeue work, rather than starving compilation.
  for (unsigned i = 0; i != 32; ++i) {
    ASSERT_EQ(peer.compileOrGet(i, nullptr, 0, nullptr).status,
              EJitCompileOrGetStatus::EnqueuedPending);
    ASSERT_TRUE(peer.requestPeriodConstRanking());
    EXPECT_EQ(state_->dequeuePos.loadAcquire(), i + 1);
    driveOwnerOnRequesterIdle(&drive, 1);
  }
  EXPECT_EQ(owner.workerConsumeLoops(), 64u);
  EXPECT_EQ(owner.workerIdleYields(), 0u);
  EXPECT_EQ(peer.workerIdleYields(), 32u);
  EXPECT_EQ(state_->dequeuePos.loadAcquire(), 32u);
  EXPECT_EQ(log.calls, 32u);
  EXPECT_EQ(log.callbackCore, 0u);
  EXPECT_EQ(state_->periodConstRankingRequest.loadAcquire(), 32u);
  EXPECT_EQ(state_->periodConstRankingComplete.loadAcquire(), 32u);
  EXPECT_EQ(state_->periodConstRankingResult.loadAcquire(), 1u);
}

//===----------------------------------------------------------------------===//
// 2/ Multiple cores → exactly one worker created (only the owner starts it).
//===----------------------------------------------------------------------===//
TEST_F(SharedTaskPoolTest, OnlyOwnerStartsOneWorker) {
  WorkerHooks hooks;
  EJitSharedTaskPool c0, c1, c2;
  for (auto *p : {&c0, &c1, &c2}) {
    p->bind(state_.get());
    p->setCompiler(&mockCompile, nullptr);
    p->setWorkerHooks(&mockWorkerStart, &mockWorkerStop, &hooks);
    p->setMode(EJitCompileMode::Async);
  }
  EJitCoreId::setCurrentForTest(0);
  EXPECT_EQ(c0.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  EJitCoreId::setCurrentForTest(1);
  EXPECT_EQ(c1.init(), EJitSharedTaskPool::InitResult::AttachedReady);
  EJitCoreId::setCurrentForTest(2);
  EXPECT_EQ(c2.init(), EJitSharedTaskPool::InitResult::AttachedReady);
  EXPECT_EQ(hooks.starts, 1); // single worker
}

//===----------------------------------------------------------------------===//
// 3/ Producers never observe a half-initialized blob; Initializing → pending.
//===----------------------------------------------------------------------===//
TEST_F(SharedTaskPoolTest, InitializingExposesNoHalfState) {
  EJitSharedTaskPool pool;
  pool.bind(state_.get());
  pool.setCompiler(&mockCompile, nullptr);
  pool.setMode(EJitCompileMode::Async);
  // Force the "another core is still initializing" state.
  state_->initState.storeRelease(
      static_cast<uint32_t>(EJitSharedInitState::Initializing));

  // A producer before Ready cleanly falls back and touches no shared queue.
  EJitCoreId::setCurrentForTest(5);
  auto r = pool.compileOrGet(7, nullptr, 0, codeFor(7));
  EXPECT_EQ(r.status, EJitCompileOrGetStatus::OffMode);
  EXPECT_EQ(r.fnPtr, codeFor(7));
  EJitSharedDiagnostics d;
  pool.getDiagnostics(d);
  EXPECT_EQ(d.queueDepth, 0u);

  // init() against an Initializing peer returns pending (bounded, no deadlock).
  EXPECT_EQ(pool.init(), EJitSharedTaskPool::InitResult::InitInProgress);
}

//===----------------------------------------------------------------------===//
// 3a/ Fixed worker core (build policy EJIT_SRE_SHARED_TASKPOOL_WORKER_CORE).
//
// Compiled only in the opt-in fixed-core test config (-DEJIT_TEST_FIXED_WORKER_
// CORE=ON pins the designated core to 0, matching every bringUpOwner in this
// suite). The policy closes the open election: only the designated core may
// claim the blob; a non-designated core waits bounded (yielding) for it, never
// attempts the CAS, and never hangs.
//===----------------------------------------------------------------------===//
#ifdef EJIT_SRE_SHARED_TASKPOOL_WORKER_CORE

// The designated core wins and every other core attaches as a peer: same
// observable outcome as the open election, but the owner identity is pinned.
TEST_F(SharedTaskPoolTest, FixedWorkerCoreDesignatedCoreWinsAndPeerAttaches) {
  EJitSharedTaskPool owner, peer;
  for (auto *pool : {&owner, &peer}) {
    pool->bind(state_.get());
    pool->setCompiler(&mockCompile, nullptr);
    pool->setMode(EJitCompileMode::Async);
  }

  EJitCoreId::setCurrentForTest(0); // the designated core
  EXPECT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  EJitCoreId::setCurrentForTest(1);
  EXPECT_EQ(peer.init(), EJitSharedTaskPool::InitResult::AttachedReady);
  EXPECT_EQ(state_->ownerCoreId.loadAcquire(), 0u);
}

// A non-designated core that activates FIRST must not claim the blob: it waits
// bounded, the blob stays Uninitialized, no election attempt is ever counted,
// and the designated core can still claim it afterwards. No idle hook is
// injected here, so the wait budget burns cpuRelax iterations - fast enough
// for a unit test (production always injects the yield hook, where the same
// budget costs scheduler ticks instead).
TEST_F(SharedTaskPoolTest, FixedWorkerCorePeerNeverClaimsTheBlob) {
  EJitSharedTaskPool peer;
  peer.bind(state_.get());
  peer.setCompiler(&mockCompile, nullptr);
  peer.setMode(EJitCompileMode::Async);

  EJitCoreId::setCurrentForTest(5); // not the designated core (0)
  EXPECT_EQ(peer.init(), EJitSharedTaskPool::InitResult::InitInProgress);
  EXPECT_EQ(state_->initState.loadAcquire(),
            static_cast<uint32_t>(EJitSharedInitState::Uninitialized));
  EXPECT_EQ(state_->initAttempts.loadAcquire(), 0u)
      << "a non-designated core must not count as an election attempt";

  // The designated core can still claim the blob the peer left untouched.
  EJitSharedTaskPool owner;
  owner.bind(state_.get());
  owner.setCompiler(&mockCompile, nullptr);
  owner.setMode(EJitCompileMode::Async);
  EJitCoreId::setCurrentForTest(0);
  EXPECT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  EXPECT_EQ(state_->initAttempts.loadAcquire(), 1u);
}

// Bring-up order must not matter: a peer already WAITING when the designated
// core initializes attaches as soon as Ready is published. Simulated
// deterministically with the injectable idle hook - the peer's wait loop calls
// it, and on its first invocation the designated core's init() runs to
// completion (a second pool object on the same blob), modeling another core
// coming up concurrently.
TEST_F(SharedTaskPoolTest, FixedWorkerCorePeerWaitsThenAttaches) {
  EJitSharedTaskPool designated;
  designated.bind(state_.get());
  designated.setCompiler(&mockCompile, nullptr);
  designated.setMode(EJitCompileMode::Async);

  struct WaitCtx {
    EJitSharedTaskPool *designated;
    bool ran;
  } ctx{&designated, false};
  auto idleHook = [](void *c, uint32_t) {
    auto *w = static_cast<WaitCtx *>(c);
    if (w->ran)
      return; // one-shot: afterwards the loop re-observes Ready and exits
    w->ran = true;
    EJitCoreId::setCurrentForTest(0); // the designated core comes up now
    EXPECT_EQ(w->designated->init(),
              EJitSharedTaskPool::InitResult::BecameOwner);
    EJitCoreId::setCurrentForTest(1); // back to the waiting peer's core
  };

  EJitSharedTaskPool peer;
  peer.bind(state_.get());
  peer.setCompiler(&mockCompile, nullptr);
  peer.setMode(EJitCompileMode::Async);
  peer.setWorkerIdleHook(idleHook, &ctx);

  EJitCoreId::setCurrentForTest(1); // peer activates BEFORE the designated core
  EXPECT_EQ(peer.init(), EJitSharedTaskPool::InitResult::AttachedReady);
  EXPECT_EQ(state_->ownerCoreId.loadAcquire(), 0u);
  EXPECT_EQ(state_->initAttempts.loadAcquire(), 1u);
}

// After a shutdown the blob is Uninitialized again: a peer still cannot win
// the re-election, only the designated core can.
TEST_F(SharedTaskPoolTest, FixedWorkerCoreOnlyDesignatedCoreReelects) {
  EJitSharedTaskPool owner, peer;
  for (auto *pool : {&owner, &peer}) {
    pool->bind(state_.get());
    pool->setCompiler(&mockCompile, nullptr);
    pool->setMode(EJitCompileMode::Async);
  }

  EJitCoreId::setCurrentForTest(0);
  ASSERT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  owner.ownerShutdown();
  EXPECT_EQ(state_->initState.loadAcquire(),
            static_cast<uint32_t>(EJitSharedInitState::Uninitialized));
  // initAttempts is monotonic (a total, not a per-generation count): the first
  // owner's attempt is still on the books after the shutdown.
  ASSERT_EQ(state_->initAttempts.loadAcquire(), 1u);

  // The peer (core 1) may not re-win the freed blob: bounded wait, no attempt.
  EJitCoreId::setCurrentForTest(1);
  EXPECT_EQ(peer.init(), EJitSharedTaskPool::InitResult::InitInProgress);
  EXPECT_EQ(state_->initState.loadAcquire(),
            static_cast<uint32_t>(EJitSharedInitState::Uninitialized));
  EXPECT_EQ(state_->initAttempts.loadAcquire(), 1u);

  // The designated core re-wins (its second attempt).
  EJitCoreId::setCurrentForTest(0);
  EXPECT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  EXPECT_EQ(state_->initAttempts.loadAcquire(), 2u);
}

#endif // EJIT_SRE_SHARED_TASKPOOL_WORKER_CORE

TEST_F(SharedTaskPoolTest, InitOffIsVisibleToOwnerAndPeer) {
  const uint32_t kOff = static_cast<uint32_t>(EJitCompileMode::Off);

  // Owner comes up with the configured mode = Off; the shared state must start
  // in exactly that configured mode.
  EJitSharedTaskPool owner;
  EJitCoreId::setCurrentForTest(0);
  owner.bind(state_.get());
  owner.setCompiler(&mockCompile, nullptr);
  owner.setMode(EJitCompileMode::Off);
  ASSERT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  EXPECT_EQ(state_->mode.loadAcquire(), kOff);
  EXPECT_EQ(owner.getSharedMode(), EJitCompileMode::Off);

  // A second instance simulating another core attaches to the SAME blob.
  EJitSharedTaskPool peer;
  EJitCoreId::setCurrentForTest(1);
  peer.bind(state_.get());
  peer.setCompiler(&mockCompile, nullptr);
  ASSERT_EQ(peer.init(), EJitSharedTaskPool::InitResult::AttachedReady);
  EXPECT_EQ(peer.getSharedMode(), EJitCompileMode::Off);

  // In Off mode compileOrGet falls back cleanly (OffMode) on a cache miss.
  EJitCoreId::setCurrentForTest(0);
  EXPECT_EQ(owner.compileOrGet(10, nullptr, 0, codeFor(10)).status,
            EJitCompileOrGetStatus::OffMode);

  EJitCoreId::setCurrentForTest(1);
  auto offPeer = peer.compileOrGet(14, nullptr, 0, codeFor(14));
  EXPECT_EQ(offPeer.status, EJitCompileOrGetStatus::OffMode);
  EXPECT_EQ(offPeer.fnPtr, codeFor(14));

  EJitSharedDiagnostics d;
  EJitCoreId::setCurrentForTest(0);
  owner.getDiagnostics(d);
  EXPECT_EQ(d.queueDepth, 0u);
}

//===----------------------------------------------------------------------===//
// 4 & 18/ Owner worker-start failure → Failed, no fake JIT success.
//===----------------------------------------------------------------------===//
TEST_F(SharedTaskPoolTest, OwnerFailurePropagatesFailed) {
  WorkerHooks hooks;
  hooks.failNext = true;
  EJitSharedTaskPool owner;
  EJitCoreId::setCurrentForTest(0);
  owner.bind(state_.get());
  owner.setCompiler(&mockCompile, nullptr);
  owner.setWorkerHooks(&mockWorkerStart, &mockWorkerStop, &hooks);
  owner.setMode(EJitCompileMode::Async);
  EXPECT_EQ(owner.init(), EJitSharedTaskPool::InitResult::OwnerFailed);
  EXPECT_EQ(state_->initState.loadAcquire(),
            static_cast<uint32_t>(EJitSharedInitState::Failed));
  EXPECT_EQ(state_->lastInitError.loadAcquire(),
            static_cast<uint32_t>(EJitSharedInitError::WorkerStartFailed));

  // A peer observing Failed gets a clean fallback, never an infinite wait.
  EJitSharedTaskPool peer;
  EJitCoreId::setCurrentForTest(1);
  peer.bind(state_.get());
  EXPECT_EQ(peer.init(), EJitSharedTaskPool::InitResult::OwnerFailed);

  // No fake JIT success: compileOrGet returns the fallback, never a fnPtr.
  auto r = peer.compileOrGet(3, nullptr, 0, codeFor(3));
  EXPECT_EQ(r.fnPtr, codeFor(3));
  EXPECT_FALSE(r.hasReadToken);
}

//===----------------------------------------------------------------------===//
// 5/ Multiple producer cores enqueue into ONE shared queue; owner drains.
//===----------------------------------------------------------------------===//
TEST_F(SharedTaskPoolTest, MultiProducerSharedQueue) {
  EJitSharedTaskPool owner;
  bringUpOwner(owner);
  // Three different cores each submit a distinct funcIndex.
  for (uint32_t core = 0; core < 3; ++core) {
    EJitCoreId::setCurrentForTest(core);
    auto r = owner.compileOrGet(100 + core, nullptr, 0, codeFor(100 + core));
    EXPECT_EQ(r.status, EJitCompileOrGetStatus::EnqueuedPending);
  }
  EJitSharedDiagnostics d;
  owner.getDiagnostics(d);
  EXPECT_EQ(d.queueDepth, 3u);
  EXPECT_EQ(d.asyncEnqueues, 3u);

  // The single owner worker (driven here by pollBudget) compiles all three.
  EJitCoreId::setCurrentForTest(0);
  EXPECT_EQ(owner.pollBudget(8), 3u);
  owner.getDiagnostics(d);
  EXPECT_EQ(d.cacheReadyCount, 3u);
  EXPECT_EQ(d.asyncCompiles, 3u);
}

TEST_F(SharedTaskPoolTest, BoundPointerSharedAcrossCores) {
  EJitSharedTaskPool owner;
  bringUpOwner(owner);
  BoundPointerLog log;
  owner.setCompiler(&mockCompileBoundPointer, &log);

  EJitCoreId::setCurrentForTest(2);
  uint32_t callerValue = 0x12345678u;
  auto r = owner.compileOrGet(101, nullptr, 0, codeFor(101), &callerValue,
                              sizeof(callerValue), 3);
  ASSERT_EQ(r.status, EJitCompileOrGetStatus::EnqueuedPending);

  // The producer keeps the shared object alive until the worker callback
  // returns. The queue carries its address and size, not a payload copy.
  EJitCoreId::setCurrentForTest(0);
  ASSERT_TRUE(owner.pollOne());
  EXPECT_EQ(log.boundCount, 1u);
  EXPECT_EQ(log.rawPtr, static_cast<const void *>(&callerValue));
  EXPECT_EQ(log.argIndex, 3u);
  EXPECT_EQ(log.size, sizeof(callerValue));
  EXPECT_EQ(log.value, 0x12345678u);
}

TEST_F(SharedTaskPoolTest, BoundPointerDescriptorsAreFixedAndValidated) {
  EJitSharedTaskPool owner;
  bringUpOwner(owner);
  BoundPointerLog log;
  owner.setCompiler(&mockCompileBoundPointer, &log);

  uint8_t Data[kEJitMaxBoundPointers][2048] = {};
  EJitBoundPtrDescriptor Bounds[kEJitMaxBoundPointers] = {};
  for (uint32_t I = 0; I < kEJitMaxBoundPointers; ++I)
    Bounds[I] = {Data[I], sizeof(Data[I]), I};

  EJitCoreId::setCurrentForTest(3);
  auto accepted = owner.compileOrGet(102, nullptr, 0, codeFor(102), Bounds,
                                     kEJitMaxBoundPointers);
  ASSERT_EQ(accepted.status, EJitCompileOrGetStatus::EnqueuedPending);
  EJitCoreId::setCurrentForTest(0);
  ASSERT_TRUE(owner.pollOne());
  EXPECT_EQ(log.boundCount, kEJitMaxBoundPointers);

  EJitBoundPtrDescriptor Invalid{nullptr, sizeof(Data[0]), 0};
  EXPECT_EQ(
      owner.compileOrGet(103, nullptr, 0, codeFor(103), &Invalid, 1).status,
      EJitCompileOrGetStatus::InvalidParam);
  Invalid = {Data[0], 0, 0};
  EXPECT_EQ(
      owner.compileOrGet(104, nullptr, 0, codeFor(104), &Invalid, 1).status,
      EJitCompileOrGetStatus::InvalidParam);
  Invalid = {reinterpret_cast<const void *>(
                 std::numeric_limits<uintptr_t>::max() - 3u),
             8, 0};
  EXPECT_EQ(
      owner.compileOrGet(105, nullptr, 0, codeFor(105), &Invalid, 1).status,
      EJitCompileOrGetStatus::InvalidParam);
}

TEST_F(SharedTaskPoolTest, MalformedRequestNeverReachesCompiler) {
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  pool.setPgoEnabled(true, 2, /*maxConcurrentProfiles=*/1);
  unsigned calls = 0;
  pool.setCompiler(
      [](void *ctx, const EJitCompileRequest &req, void **out) {
        ++*static_cast<unsigned *>(ctx);
        *out = codeFor(req.funcIndex);
        return true;
      },
      &calls);

  EJitDimPair dim{};
  EXPECT_EQ(pool.tryCacheHit(1, &dim, UINT32_MAX).status,
            EJitCompileOrGetStatus::InvalidParam);
  EXPECT_EQ(pool.compileOrGet(1, nullptr, 1, nullptr).status,
            EJitCompileOrGetStatus::InvalidParam);
  for (unsigned i = 0; i < 4; ++i) {
    ASSERT_EQ(pool.compileOrGet(i, nullptr, 0, nullptr).status,
              EJitCompileOrGetStatus::EnqueuedPending);
    // No worker thread in this fixture. Corrupt the published record, not
    // the producer's input, to exercise the independent dequeue boundary.
    auto &req =
        state_->ring[state_->dequeuePos.loadAcquire() % kEJitSharedQueueSlots]
            .data;
    if (i == 0)
      req.numDims = UINT32_MAX;
    else if (i == 1)
      req.boundCount = UINT32_MAX;
    else {
      req.numDims = 1;
      req.dims[0] = i == 2 ? EJitDimPair{kEJitSharedDimTypes, 0}
                           : EJitDimPair{0, kEJitSharedInstances};
    }
    ASSERT_TRUE(pool.pollOne());
    EXPECT_EQ(calls, 0u);
    EXPECT_EQ(state_->pgoActiveFunctionCount.loadAcquire(), 0u);
  }
  ASSERT_EQ(pool.compileOrGet(4, nullptr, 0, nullptr).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(pool.pollOne());
  EXPECT_EQ(calls, 1u);
}

TEST_F(SharedTaskPoolTest, PgoBoundPointerIsReadOnlyDuringCompile) {
  EJitSharedTaskPool owner;
  BatchPublishCtx Batch;
  Batch.tier1ReadyImmediately = true;
  PublishObserver Observer;
  EJitCoreId::setCurrentForTest(0);
  owner.bind(state_.get());
  owner.setCompiler(&mockBatchCompile, &Batch);
  owner.setPublishCallback(&PublishObserver::notify, &Observer);
  owner.setCodeBatchCallbacks(&mockBatchReady, &mockBatchFlush, &Batch);
  owner.setMode(EJitCompileMode::Async);
  ASSERT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  owner.setPgoEnabled(true, 1);

  uint8_t Data[2048] = {};
  Data[0] = 0x5a;
  EJitBoundPtrDescriptor Bound{Data, sizeof(Data), 1};
  ASSERT_EQ(owner.compileOrGet(106, nullptr, 0, codeFor(106), &Bound, 1).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(owner.pollOne());
  ASSERT_EQ(Batch.compileOrder.size(), 1u);
  EXPECT_EQ(Batch.compileOrder[0].boundCount, 1u);
  EXPECT_EQ(Batch.compileOrder[0].boundPointers[0].rawPtr, Data);
  // Tier-1 is executable immediately from the far pool on current main.
  ASSERT_EQ(owner.pendingPublishCount(), 0u);
  EXPECT_EQ(Observer.lastBoundCount, 0u);
  EXPECT_EQ(Observer.lastRawPtr, nullptr);

  auto hit = owner.compileOrGet(106, nullptr, 0, codeFor(106), &Bound, 1);
  ASSERT_EQ(hit.status, EJitCompileOrGetStatus::CacheHit);
  if (hit.hasReadToken)
    owner.releaseRead(hit.bucketIndex);
  ASSERT_EQ(owner.pendingCount(), 1u);

  ASSERT_TRUE(owner.pollOne());
  ASSERT_EQ(Batch.compileOrder.size(), 2u);
  EXPECT_EQ(Batch.compileOrder[1].boundCount, 1u);
  EXPECT_EQ(Batch.compileOrder[1].boundPointers[0].rawPtr, Data);
  ASSERT_EQ(owner.pendingPublishCount(), 1u);
  Data[0] = 0xa5;
  ASSERT_TRUE(owner.flushCodeBatch());
  EXPECT_EQ(Observer.lastBoundCount, 0u);
  EXPECT_EQ(Observer.lastRawPtr, nullptr);
}

#ifdef EJIT_DSAN
TEST_F(SharedTaskPoolTest, DsanModeBaselinesSkipBatchStaging) {
  EJitSharedTaskPool owner;
  BatchPublishCtx Batch;
  PublishObserver Observer;
  EJitCoreId::setCurrentForTest(0);
  owner.bind(state_.get());
  owner.setCompiler(&mockBatchCompile, &Batch);
  owner.setPublishCallback(&PublishObserver::notify, &Observer);
  owner.setCodeBatchCallbacks(&mockBatchReady, &mockBatchFlush, &Batch);
  owner.setDsanCallbacks(&mockBatchCompile, nullptr, &Batch);
  owner.setMode(EJitCompileMode::Async);
  ASSERT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);

  ASSERT_EQ(owner.compileOrGet(2, nullptr, 0, nullptr).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(owner.pollOne());
  // DSAN mode compiles every request as a plain Baseline with no explicit
  // publication to flush the batch on, so the request must compile (and
  // publish) immediately instead of staging.
  ASSERT_EQ(Batch.compileOrder.size(), 1u);
  ASSERT_EQ(owner.pendingPublishCount(), 0u);
  auto hit = owner.compileOrGet(2, nullptr, 0, nullptr);
  ASSERT_EQ(hit.status, EJitCompileOrGetStatus::CacheHit);
  if (hit.hasReadToken)
    owner.releaseRead(hit.bucketIndex);
}
#endif

//===----------------------------------------------------------------------===//
// 6/ Cross-core dedup: same key submitted by two cores compiles once.
//===----------------------------------------------------------------------===//
TEST_F(SharedTaskPoolTest, CrossCoreSameKeyDedup) {
  EJitSharedTaskPool owner;
  bringUpOwner(owner);
  owner.setInstanceEnabled(0, 3, true);
  EJitDimPair d0[1] = {dim(0, 3)};

  EJitCoreId::setCurrentForTest(1);
  auto a = owner.compileOrGet(42, d0, 1, codeFor(42));
  EXPECT_EQ(a.status, EJitCompileOrGetStatus::EnqueuedPending);

  EJitCoreId::setCurrentForTest(2);
  auto b = owner.compileOrGet(42, d0, 1, codeFor(42));
  EXPECT_EQ(b.status, EJitCompileOrGetStatus::AlreadyPending);

  EJitSharedDiagnostics d;
  owner.getDiagnostics(d);
  EXPECT_EQ(d.pendingCount, 1u);
  EXPECT_EQ(d.queueDepth, 1u);
}

TEST_F(SharedTaskPoolTest, BatchPendingDedupsFullKeyAndAllowsNextCell) {
  BatchPublishCtx Batch;
  EJitSharedTaskPool Owner;
  EJitCoreId::setCurrentForTest(0);
  Owner.bind(state_.get());
  Owner.setCompiler(&mockBatchCompile, &Batch);
  Owner.setCodeRangeProvider(&mockBatchRange, &Batch);
  Owner.setCodeBatchCallbacks(&mockBatchReady, &mockBatchFlush, &Batch);
  Owner.setMode(EJitCompileMode::Async);
  Owner.setCodeSharingEnabled(true);
  ASSERT_EQ(Owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  Owner.setInstanceEnabled(0, 0, true);
  Owner.setInstanceEnabled(0, 1, true);

  EJitDimPair Cell0[1] = {dim(0, 0)};
  EJitDimPair Cell1[1] = {dim(0, 1)};
  EXPECT_EQ(Owner.compileOrGet(42, Cell0, 1, codeFor(42)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(Owner.pollOne());
  EXPECT_EQ(Owner.pendingBatchCompileCount(), 1u);
  EXPECT_EQ(Owner.pendingPublishCount(), 0u);
  EXPECT_TRUE(Batch.compileOrder.empty());
  EXPECT_EQ(Owner.pendingCount(), 0u);

  EXPECT_EQ(Owner.compileOrGet(42, Cell0, 1, codeFor(42)).status,
            EJitCompileOrGetStatus::AlreadyPending);
  EXPECT_EQ(Owner.compileOrGet(42, Cell1, 1, codeFor(42)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(Owner.pollOne());
  EXPECT_EQ(Owner.pendingBatchCompileCount(), 2u);
  EXPECT_EQ(Owner.pendingPublishCount(), 0u);
  EXPECT_EQ(Batch.flushCalls, 0u);

#ifdef EJIT_CODE_POOL_BATCHED_PUBLISH
  for (unsigned I = 0; I != 64; ++I)
    EXPECT_EQ(Owner.workerPollOnce(), EJitWorkerStep::Idle);
  EXPECT_EQ(Batch.flushCalls, 0u);

  std::atomic<int> PublishResult{-1};
  std::thread Caller([&] {
    PublishResult.store(Owner.requestCodeBatchFlushAndWait() ? 1 : 0,
                        std::memory_order_release);
  });
  while (state_->codeBatchRequestState.loadAcquire() !=
         static_cast<uint32_t>(EJitCodeBatchRequestState::Requested))
    std::this_thread::yield();
  EXPECT_EQ(Owner.workerPollOnce(), EJitWorkerStep::Consumed);
  Caller.join();
  EXPECT_EQ(PublishResult.load(std::memory_order_acquire), 1);
#else
  ASSERT_TRUE(Owner.flushCodeBatch());
#endif
  EXPECT_EQ(Batch.flushCalls, 1u);
  ASSERT_EQ(Batch.compileOrder.size(), 2u);
  EXPECT_EQ(Batch.compileOrder[0].dims[0].instanceId, 0u);
  EXPECT_EQ(Batch.compileOrder[1].dims[0].instanceId, 1u);
  EXPECT_EQ(Owner.pendingBatchCompileCount(), 0u);
  EXPECT_EQ(Owner.pendingPublishCount(), 0u);
  auto Hit0 = Owner.compileOrGet(42, Cell0, 1, codeFor(42));
  auto Hit1 = Owner.compileOrGet(42, Cell1, 1, codeFor(42));
  EXPECT_EQ(Hit0.status, EJitCompileOrGetStatus::CacheHit);
  EXPECT_EQ(Hit1.status, EJitCompileOrGetStatus::CacheHit);
  Owner.releaseRead(Hit0.bucketIndex);
  Owner.releaseRead(Hit1.bucketIndex);
}

TEST_F(SharedTaskPoolTest, PartialBatchCallbacksDisableStaging) {
  BatchPublishCtx Batch;
  EJitSharedTaskPool Owner;
  EJitCoreId::setCurrentForTest(0);
  Owner.bind(state_.get());
  Owner.setCompiler(&mockBatchCompile, &Batch);
  Owner.setCodeBatchCallbacks(&mockBatchReady, nullptr, &Batch);
  Owner.setMode(EJitCompileMode::Async);
  ASSERT_EQ(Owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);

  EXPECT_EQ(Owner.compileOrGet(43, nullptr, 0, codeFor(43)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(Owner.pollOne());
  EXPECT_EQ(Owner.pendingPublishCount(), 0u);
  EXPECT_EQ(Batch.flushCalls, 0u);
  auto Hit = Owner.compileOrGet(43, nullptr, 0, codeFor(43));
  EXPECT_EQ(Hit.status, EJitCompileOrGetStatus::CacheHit);
  Owner.releaseRead(Hit.bucketIndex);
}

#ifdef EJIT_CODE_POOL_BATCHED_PUBLISH
TEST_F(SharedTaskPoolTest, ExplicitBatchPublishDrainsPreexistingQueueFirst) {
  BatchPublishCtx Batch;
  EJitSharedTaskPool Owner;
  EJitCoreId::setCurrentForTest(0);
  Owner.bind(state_.get());
  Owner.setCompiler(&mockBatchCompile, &Batch);
  Owner.setCodeRangeProvider(&mockBatchRange, &Batch);
  Owner.setCodeBatchCallbacks(&mockBatchReady, &mockBatchFlush, &Batch);
  Owner.setMode(EJitCompileMode::Async);
  ASSERT_EQ(Owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);

  ASSERT_EQ(Owner.compileOrGet(48, nullptr, 0, codeFor(48)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_EQ(Owner.compileOrGet(47, nullptr, 0, codeFor(47)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(Owner.pollOne());
  ASSERT_EQ(Owner.pendingBatchCompileCount(), 1u);

  std::atomic<int> PublishResult{-1};
  std::thread Caller([&] {
    PublishResult.store(Owner.requestCodeBatchFlushAndWait() ? 1 : 0,
                        std::memory_order_release);
  });
  while (state_->codeBatchRequestState.loadAcquire() !=
         static_cast<uint32_t>(EJitCodeBatchRequestState::Requested))
    std::this_thread::yield();
  const uint64_t IdleBeforePublish = Owner.workerIdleYields();
  EXPECT_EQ(Owner.workerPollOnce(), EJitWorkerStep::Consumed);
  Caller.join();

  EXPECT_EQ(PublishResult.load(std::memory_order_acquire), 1);
  ASSERT_EQ(Batch.compileOrder.size(), 2u);
  EXPECT_EQ(stripReqTier(Batch.compileOrder[0].funcIndex), 47u);
  EXPECT_EQ(stripReqTier(Batch.compileOrder[1].funcIndex), 48u);
#if EJIT_SRE_TASKPOOL_WORKER_THROTTLE_MULT != 0u &&                            \
    EJIT_SRE_TASKPOOL_WORKER_THROTTLE_DELAY_TICKS != 0u
  // One queue drain plus two sorted ORC compiles happen inside this publish
  // step. Every operation retains the configured scheduling gap.
  EXPECT_EQ(Owner.workerIdleYields(), IdleBeforePublish + 3u);
#endif
  EJitSharedDiagnostics D{};
  Owner.getDiagnostics(D);
  EXPECT_EQ(D.queueDepth, 0u);
}
#endif

TEST_F(SharedTaskPoolTest, BatchPgoTier1PublishesImmediatelyFromFarPool) {
  BatchPublishCtx Batch;
  Batch.tier1ReadyImmediately = true;
  EJitSharedTaskPool Owner;
  EJitCoreId::setCurrentForTest(0);
  Owner.bind(state_.get());
  Owner.setCompiler(&mockBatchCompile, &Batch);
  Owner.setCodeRangeProvider(&mockBatchRange, &Batch);
  Owner.setCodeBatchCallbacks(&mockBatchReady, &mockBatchFlush, &Batch);
  Owner.setMode(EJitCompileMode::Async);
  Owner.setPgoEnabled(true, 8);
  ASSERT_EQ(Owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);

  EXPECT_EQ(Owner.compileOrGet(44, nullptr, 0, codeFor(44)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(Owner.pollOne());
  ASSERT_EQ(Batch.compileOrder.size(), 1u);
  EXPECT_EQ(decodeReqTier(Batch.compileOrder[0].funcIndex),
            kEJitTierInstrumented);
  EXPECT_EQ(Owner.pendingBatchCompileCount(), 0u);
  EXPECT_EQ(Owner.pendingPublishCount(), 0u);
  EXPECT_EQ(Batch.flushCalls, 0u);
  auto Hit = Owner.compileOrGet(44, nullptr, 0, codeFor(44));
  EXPECT_EQ(Hit.status, EJitCompileOrGetStatus::CacheHit);
  Owner.releaseRead(Hit.bucketIndex);
}

TEST_F(SharedTaskPoolTest, BatchPgoTier2AutoPublishesWhenQueueDrains) {
  BatchPublishCtx Batch;
  Batch.tier1ReadyImmediately = true;
  EJitSharedTaskPool Owner;
  EJitCoreId::setCurrentForTest(0);
  Owner.bind(state_.get());
  Owner.setCompiler(&mockBatchCompile, &Batch);
  Owner.setCodeRangeProvider(&mockBatchRange, &Batch);
  Owner.setCodeBatchCallbacks(&mockBatchReady, &mockBatchFlush, &Batch);
  Owner.setMode(EJitCompileMode::Async);
  Owner.setPgoEnabled(true, 1);
  ASSERT_EQ(Owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);

  ASSERT_EQ(Owner.compileOrGet(46, nullptr, 0, codeFor(46)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(Owner.pollOne());
  ASSERT_EQ(Batch.compileOrder.size(), 1u);
  EXPECT_EQ(decodeReqTier(Batch.compileOrder[0].funcIndex),
            kEJitTierInstrumented);
  EXPECT_EQ(Batch.flushCalls, 0u);

  auto Tier1 = Owner.tryCacheHit0D(46);
  ASSERT_EQ(Tier1.status, EJitCompileOrGetStatus::CacheHit);
  if (Tier1.hasReadToken)
    Owner.releaseRead(Tier1.bucketIndex);
  ASSERT_EQ(Owner.pendingCount(), 1u);

  // Tier-2 compiles and links immediately, but remains owner-private and RW/NX
  // until the worker observes the compile queue empty. Tier-1 stays allocated
  // for counter synthesis, but dispatch falls back to AOT once sampling is
  // complete instead of continuing atomic instrumentation while waiting.
  ASSERT_TRUE(Owner.pollOne());
  EXPECT_EQ(Batch.flushCalls, 0u);
  ASSERT_EQ(Batch.compileOrder.size(), 2u);
  EXPECT_EQ(decodeReqTier(Batch.compileOrder[1].funcIndex), kEJitTierPgoUse);
  EXPECT_EQ(Owner.pendingPublishCount(), 1u);
  EXPECT_EQ(Owner.pendingCount(), 1u);

  auto StillTier1 = Owner.tryCacheHit0D(46);
  EXPECT_EQ(StillTier1.status, EJitCompileOrGetStatus::AlreadyPending);
  EXPECT_EQ(StillTier1.fnPtr, nullptr);
  EXPECT_TRUE(StillTier1.fastPathTerminal);

#ifdef EJIT_CODE_POOL_BATCHED_PUBLISH
  EXPECT_EQ(Owner.workerPollOnce(), EJitWorkerStep::Consumed);
#else
  ASSERT_TRUE(Owner.flushCodeBatch());
#endif
  EXPECT_EQ(Batch.flushCalls, 1u);
  EXPECT_EQ(Owner.pendingPublishCount(), 0u);
  EXPECT_EQ(Owner.pendingCount(), 0u);

  EJitSharedDiagnostics D{};
  Owner.getDiagnostics(D);
  EXPECT_EQ(D.tier1Compiles, 1u);
  EXPECT_EQ(D.tier2Compiles, 1u);
  auto Tier2 = Owner.tryCacheHit0D(46);
  EXPECT_EQ(Tier2.status, EJitCompileOrGetStatus::CacheHit);
  EXPECT_NE(Tier2.fnPtr, Tier1.fnPtr);
  if (Tier2.hasReadToken)
    Owner.releaseRead(Tier2.bucketIndex);
}

#ifdef EJIT_CODE_POOL_BATCHED_PUBLISH
TEST_F(SharedTaskPoolTest,
       BatchPgoPublishesClosedQuotaDespiteContinuousPeerCandidates) {
  BatchPublishCtx Batch;
  Batch.tier1ReadyImmediately = true;
  EJitSharedTaskPool Owner, Peer;
  EJitCoreId::setCurrentForTest(0);
  Owner.bind(state_.get());
  Owner.setCompiler(&mockBatchCompile, &Batch);
  Owner.setCodeRangeProvider(&mockBatchRange, &Batch);
  Owner.setCodeBatchCallbacks(&mockBatchReady, &mockBatchFlush, &Batch);
  Owner.setMode(EJitCompileMode::Async);
  Owner.setPgoEnabled(true, 64, /*maxConcurrentProfiles=*/1);
  ASSERT_TRUE(Owner.setRequestAttemptsEnabled(true));
  Owner.setRepresentativeSharingEnabled(true);
  Owner.setSamplingAdmissionCallback(
      +[](void *, uint32_t, const EJitDimPair *, uint32_t, uint32_t, uint64_t) {
        return EJitSharedTaskPool::SamplingAdmission::Independent;
      }, nullptr);
  ASSERT_EQ(Owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  ASSERT_EQ(Owner.compileOrGet(52, nullptr, 0, nullptr).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(Owner.pollOne());
  for (unsigned I = 0; I != 64; ++I) {
    auto Hit = Owner.tryCacheHit0D(52);
    ASSERT_NE(Hit.fnPtr, nullptr);
    if (Hit.hasReadToken)
      Owner.releaseRead(Hit.bucketIndex);
  }

  EJitCoreId::setCurrentForTest(1);
  Peer.bind(state_.get());
  Peer.setMode(EJitCompileMode::Async);
  Peer.setRepresentativeSharingEnabled(true);
  ASSERT_EQ(Peer.init(), EJitSharedTaskPool::InitResult::AttachedReady);
  auto EnqueueCandidate = [&](uint32_t Func) {
    EJitCoreId::setCurrentForTest(1);
    auto R = Peer.compileOrGet(Func, nullptr, 0, nullptr);
    EXPECT_EQ(R.status, EJitCompileOrGetStatus::EnqueuedPending);
    EJitCoreId::setCurrentForTest(0);
  };
  EnqueueCandidate(100);
  EnqueueCandidate(101);
  ASSERT_TRUE(Owner.pollOne()); // Link T2, retaining the old T1 cache slot.
  ASSERT_EQ(Owner.pendingPublishCount(), 1u);
  ASSERT_EQ(Batch.flushCalls, 0u);
  EXPECT_EQ(Owner.workerPollOnce(), EJitWorkerStep::Consumed);
  EXPECT_EQ(Batch.flushCalls, 1u);
  EXPECT_EQ(Owner.pendingPublishCount(), 0u);
  EXPECT_NE(state_->enqueuePos.loadAcquire(), state_->dequeuePos.loadAcquire());
  for (unsigned I = 0; I != 8; ++I) {
    // The business workload keeps the candidate queue nonempty even when
    // the profile admission limit prevents another T1 from starting.
    EnqueueCandidate(102 + I);
    ASSERT_NE(state_->enqueuePos.loadAcquire(), state_->dequeuePos.loadAcquire());
    EXPECT_EQ(Owner.workerPollOnce(), EJitWorkerStep::Consumed);
  }
  EXPECT_EQ(Batch.flushCalls, 1u);
  EXPECT_EQ(Owner.pendingPublishCount(), 0u);
  EXPECT_NE(state_->enqueuePos.loadAcquire(), state_->dequeuePos.loadAcquire());
  auto *Slot = findReadySlot(52);
  ASSERT_NE(Slot, nullptr);
  EXPECT_EQ(Slot->tier.loadAcquire(), kEJitTierPgoUse);
  ASSERT_GE(Batch.compileOrder.size(), 2u);
  EXPECT_EQ(Batch.compileOrder[1].t1DispatchCount, 64u);
  EJitSharedDiagnostics D{};
  Owner.getDiagnostics(D);
  EXPECT_EQ(D.tier2Compiles, 1u);
  EXPECT_GE(D.pgoCompletedFunctions, 1u);
  EXPECT_GT(D.pgoDeferredMisses, 0u);
}

TEST_F(SharedTaskPoolTest, BatchPgoAutoPublishWaitsForQueuedTier1) {
  BatchPublishCtx Batch;
  Batch.tier1ReadyImmediately = true;
  EJitSharedTaskPool Owner;
  EJitCoreId::setCurrentForTest(0);
  Owner.bind(state_.get());
  Owner.setCompiler(&mockBatchCompile, &Batch);
  Owner.setCodeRangeProvider(&mockBatchRange, &Batch);
  Owner.setCodeBatchCallbacks(&mockBatchReady, &mockBatchFlush, &Batch);
  Owner.setMode(EJitCompileMode::Async);
  Owner.setPgoEnabled(true, 1, /*maxConcurrentProfiles=*/2);
  ASSERT_EQ(Owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);

  ASSERT_EQ(Owner.compileOrGet(52, nullptr, 0, codeFor(52)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(Owner.pollOne());
  auto FirstTier1 = Owner.tryCacheHit0D(52);
  ASSERT_EQ(FirstTier1.status, EJitCompileOrGetStatus::CacheHit);
  if (FirstTier1.hasReadToken)
    Owner.releaseRead(FirstTier1.bucketIndex);

  // Queue order is Tier-2(func 52), then Tier-1(func 53). Auto-publish must not
  // run between them: Tier-1 uses the far immediate pool and must start
  // profiling before the near-pool batch is sealed.
  ASSERT_EQ(Owner.compileOrGet(53, nullptr, 0, codeFor(53)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  EXPECT_EQ(Owner.workerPollOnce(), EJitWorkerStep::Consumed);
  EXPECT_EQ(Batch.flushCalls, 0u);
  ASSERT_EQ(Batch.compileOrder.size(), 2u);
  EXPECT_EQ(decodeReqTier(Batch.compileOrder[1].funcIndex), kEJitTierPgoUse);

  EXPECT_EQ(Owner.workerPollOnce(), EJitWorkerStep::Consumed);
  EXPECT_EQ(Batch.flushCalls, 0u);
  ASSERT_EQ(Batch.compileOrder.size(), 3u);
  EXPECT_EQ(stripReqTier(Batch.compileOrder[2].funcIndex), 53u);
  EXPECT_EQ(decodeReqTier(Batch.compileOrder[2].funcIndex),
            kEJitTierInstrumented);

  EXPECT_EQ(Owner.workerPollOnce(), EJitWorkerStep::Consumed);
  EXPECT_EQ(Batch.flushCalls, 1u);
  EXPECT_EQ(Owner.pendingPublishCount(), 0u);
}

TEST_F(SharedTaskPoolTest, RepresentativePublishFailureRetriesWithoutProducer) {
  BatchPublishCtx Batch;
  Batch.tier1ReadyImmediately = true;
  EJitSharedTaskPool Owner;
  EJitCoreId::setCurrentForTest(0);
  Owner.bind(state_.get());
  Owner.setCompiler(&mockBatchCompile, &Batch);
  Owner.setCodeRangeProvider(&mockBatchRange, &Batch);
  Owner.setCodeBatchCallbacks(&mockBatchReady, &mockBatchFlush, &Batch);
  Owner.setMode(EJitCompileMode::Async);
  Owner.setPgoEnabled(true, 64, 1);
  ASSERT_TRUE(Owner.setRequestAttemptsEnabled(true));
  Owner.setRepresentativeSharingEnabled(true);
  Owner.setSamplingAdmissionCallback(
      +[](void *, uint32_t, const EJitDimPair *, uint32_t, uint32_t, uint64_t) {
        return EJitSharedTaskPool::SamplingAdmission::Independent;
      },
      nullptr);
  ASSERT_EQ(Owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  ASSERT_EQ(Owner.compileOrGet(52, nullptr, 0, nullptr).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(Owner.pollOne());
  for (unsigned I = 0; I < 64; ++I) {
    auto R = Owner.tryCacheHit0D(52);
    ASSERT_TRUE(R.hasReadToken);
    Owner.releaseRead(R.bucketIndex);
  }
  ASSERT_TRUE(Owner.pollOne());
  ASSERT_EQ(Owner.pendingPublishCount(), 1u);
  Batch.failFlush = true;
  Owner.workerPollOnce();
  EXPECT_EQ(Batch.flushCalls, 1u);
  EXPECT_EQ(state_->pgoActiveFunctionCount.loadAcquire(), 1u);
  EXPECT_EQ(findReadySlot(52)->tier.loadAcquire(), kEJitTierInstrumented);
  // A failing platform hook must neither recompile T2 nor spin on every turn.
  for (unsigned I = 0; I < 8; ++I)
    Owner.workerPollOnce();
  EXPECT_EQ(Batch.flushCalls, 1u);
  Batch.failFlush = false;
  Owner.workerPollOnce();
  EXPECT_EQ(Batch.flushCalls, 2u);
  EXPECT_EQ(Batch.compileOrder.size(), 2u);
  EXPECT_EQ(Batch.compileOrder.back().t1DispatchCount, 64u);
  EXPECT_EQ(findReadySlot(52)->tier.loadAcquire(), kEJitTierPgoUse);
  EXPECT_EQ(state_->pgoActiveFunctionCount.loadAcquire(), 0u);
  EXPECT_EQ(Owner.liveRequestAttemptCount(), 0u);
  EXPECT_EQ(Owner.pendingCount(), 0u);
}

TEST_F(SharedTaskPoolTest, BatchPgoFourTier2CompilesRetainWorkerThrottle) {
  BatchPublishCtx Batch;
  Batch.tier1ReadyImmediately = true;
  EJitSharedTaskPool Owner;
  EJitCoreId::setCurrentForTest(0);
  Owner.bind(state_.get());
  Owner.setCompiler(&mockBatchCompile, &Batch);
  Owner.setCodeRangeProvider(&mockBatchRange, &Batch);
  Owner.setCodeBatchCallbacks(&mockBatchReady, &mockBatchFlush, &Batch);
  Owner.setMode(EJitCompileMode::Async);
  Owner.setPgoEnabled(true, 1, /*maxConcurrentProfiles=*/4);
  ASSERT_EQ(Owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);

  // Model the board workload: four admitted functions publish Tier-1 first,
  // then their threshold hits queue four Tier-2 compilations together.
  for (uint32_t Func = 60; Func != 64; ++Func) {
    ASSERT_EQ(Owner.compileOrGet(Func, nullptr, 0, codeFor(Func)).status,
              EJitCompileOrGetStatus::EnqueuedPending);
    ASSERT_TRUE(Owner.pollOne());
  }
  for (uint32_t Func = 60; Func != 64; ++Func) {
    auto Hit = Owner.tryCacheHit0D(Func);
    ASSERT_EQ(Hit.status, EJitCompileOrGetStatus::CacheHit);
    if (Hit.hasReadToken)
      Owner.releaseRead(Hit.bucketIndex);
  }
  ASSERT_EQ(Owner.pendingCount(), 4u);

  Batch.timeline.clear();
  Batch.activeCompiles = 0;
  Batch.maxActiveCompiles = 0;
  Batch.recordTimeline = true;
  BatchTimelineIdleCtx Idle{&Batch, state_.get()};
  Owner.setWorkerIdleHook(&mockBatchTimelineIdle, &Idle);
  Owner.runWorkerLoop();

  // C=compile, D=worker throttle, F=enable_ex/cache publication. There must be
  // a scheduling gap between every Tier-2 compile and after publication.
  EXPECT_EQ(Batch.timeline, "CDCDCDCDFD");
  EXPECT_EQ(Batch.maxActiveCompiles, 1u);
  EXPECT_EQ(Batch.flushCalls, 1u);
  EXPECT_EQ(Owner.pendingPublishCount(), 0u);
}

TEST_F(SharedTaskPoolTest, ExplicitPublishFourTier2CompilesRetainThrottle) {
  BatchPublishCtx Batch;
  Batch.tier1ReadyImmediately = true;
  EJitSharedTaskPool Owner;
  EJitCoreId::setCurrentForTest(0);
  Owner.bind(state_.get());
  Owner.setCompiler(&mockBatchCompile, &Batch);
  Owner.setCodeRangeProvider(&mockBatchRange, &Batch);
  Owner.setCodeBatchCallbacks(&mockBatchReady, &mockBatchFlush, &Batch);
  Owner.setMode(EJitCompileMode::Async);
  Owner.setPgoEnabled(true, 1, /*maxConcurrentProfiles=*/4);
  ASSERT_EQ(Owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);

  for (uint32_t Func = 64; Func != 68; ++Func) {
    ASSERT_EQ(Owner.compileOrGet(Func, nullptr, 0, codeFor(Func)).status,
              EJitCompileOrGetStatus::EnqueuedPending);
    ASSERT_TRUE(Owner.pollOne());
  }
  for (uint32_t Func = 64; Func != 68; ++Func) {
    auto Hit = Owner.tryCacheHit0D(Func);
    ASSERT_EQ(Hit.status, EJitCompileOrGetStatus::CacheHit);
    if (Hit.hasReadToken)
      Owner.releaseRead(Hit.bucketIndex);
  }
  ASSERT_EQ(Owner.pendingCount(), 4u);

  Batch.timeline.clear();
  Batch.activeCompiles = 0;
  Batch.maxActiveCompiles = 0;
  Batch.recordTimeline = true;
  Owner.setWorkerIdleHook(
      [](void *Ctx, uint32_t Ticks) {
        if (Ticks != 1u)
          static_cast<BatchPublishCtx *>(Ctx)->timeline.push_back('D');
      },
      &Batch);

  // Schedule the owner at the requester's first wait. Separate facades let
  // requester waits and worker throttles use different hooks; neither needs
  // to stop the pool or depend on host thread scheduling.
  EJitSharedTaskPool Caller;
  Caller.bind(state_.get());
  EJitSharedTaskPool *NextWorker = &Owner;
  Caller.setWorkerIdleHook(
      [](void *Ctx, uint32_t Ticks) {
        auto &Next = *static_cast<EJitSharedTaskPool **>(Ctx);
        if (auto *Worker = std::exchange(Next, nullptr)) {
          EXPECT_EQ(Ticks, 1u);
          EXPECT_EQ(
              Worker->state()->codeBatchRequestState.loadAcquire(),
              static_cast<uint32_t>(EJitCodeBatchRequestState::Requested));
          EXPECT_EQ(Worker->workerPollOnce(), EJitWorkerStep::Consumed);
        }
      },
      &NextWorker);
  EXPECT_TRUE(Caller.requestCodeBatchFlushAndWait());
  EXPECT_EQ(NextWorker, nullptr);
  EXPECT_EQ(state_->codeBatchRequestState.loadAcquire(),
            static_cast<uint32_t>(EJitCodeBatchRequestState::Idle));
  EXPECT_EQ(Batch.timeline, "CDCDCDCDF");
  EXPECT_EQ(Batch.maxActiveCompiles, 1u);
  EXPECT_EQ(Batch.flushCalls, 1u);
  EXPECT_EQ(Owner.pendingPublishCount(), 0u);
}

TEST_F(SharedTaskPoolTest, BatchPgoTwentyFunctionsRunInFiveThrottledWaves) {
  BatchPublishCtx Batch;
  Batch.tier1ReadyImmediately = true;
  Batch.recordTimeline = true;
  EJitSharedTaskPool Owner;
  EJitCoreId::setCurrentForTest(0);
  Owner.bind(state_.get());
  Owner.setCompiler(&mockBatchCompile, &Batch);
  Owner.setCodeRangeProvider(&mockBatchRange, &Batch);
  Owner.setCodeBatchCallbacks(&mockBatchReady, &mockBatchFlush, &Batch);
  Owner.setMode(EJitCompileMode::Async);
  Owner.setPgoEnabled(true, 1, /*maxConcurrentProfiles=*/4);
  ASSERT_EQ(Owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);

  constexpr uint32_t FirstFunc = 100;
  TwentyFunctionTimelineCtx Timeline{&Batch, &Owner, state_.get(), FirstFunc,
                                     /*admitted=*/4};
  Owner.setWorkerIdleHook(&twentyFunctionTimelineIdle, &Timeline);
  for (uint32_t Func = FirstFunc; Func != FirstFunc + 4u; ++Func)
    ASSERT_EQ(Owner.compileOrGet(Func, nullptr, 0, codeFor(Func)).status,
              EJitCompileOrGetStatus::EnqueuedPending);

  Owner.runWorkerLoop();

  std::string Expected;
  for (unsigned Wave = 0; Wave != 5; ++Wave) {
    for (unsigned Compile = 0; Compile != 8; ++Compile)
      Expected += "CD";
    Expected += "FD";
  }
  EXPECT_EQ(Batch.timeline, Expected);
  EXPECT_EQ(Batch.timeline.find("CC"), std::string::npos);
  EXPECT_EQ(Batch.compileOrder.size(), 40u);
  EXPECT_EQ(Batch.maxActiveCompiles, 1u);
  EXPECT_EQ(Batch.flushCalls, 5u);
  EXPECT_EQ(Owner.pendingPublishCount(), 0u);
}

TEST_F(SharedTaskPoolTest, BatchPgoAutoPublishFailureWaitsForExplicitRetry) {
  BatchPublishCtx Batch;
  Batch.tier1ReadyImmediately = true;
  EJitSharedTaskPool Owner;
  EJitCoreId::setCurrentForTest(0);
  Owner.bind(state_.get());
  Owner.setCompiler(&mockBatchCompile, &Batch);
  Owner.setCodeRangeProvider(&mockBatchRange, &Batch);
  Owner.setCodeBatchCallbacks(&mockBatchReady, &mockBatchFlush, &Batch);
  Owner.setMode(EJitCompileMode::Async);
  Owner.setPgoEnabled(true, 1);
  ASSERT_EQ(Owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);

  ASSERT_EQ(Owner.compileOrGet(54, nullptr, 0, codeFor(54)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(Owner.pollOne());
  auto Tier1 = Owner.tryCacheHit0D(54);
  ASSERT_EQ(Tier1.status, EJitCompileOrGetStatus::CacheHit);
  if (Tier1.hasReadToken)
    Owner.releaseRead(Tier1.bucketIndex);
  ASSERT_TRUE(Owner.pollOne());
  ASSERT_EQ(Owner.pendingPublishCount(), 1u);

  Batch.failFlush = true;
  EXPECT_EQ(Owner.workerPollOnce(), EJitWorkerStep::Consumed);
  EXPECT_EQ(Batch.flushCalls, 1u);
  EXPECT_EQ(Owner.pendingPublishCount(), 1u);
  // A failed automatic attempt is not retried in a busy loop.
  EXPECT_EQ(Owner.workerPollOnce(), EJitWorkerStep::Idle);
  EXPECT_EQ(Batch.flushCalls, 1u);

  Batch.failFlush = false;
  EXPECT_TRUE(Owner.flushCodeBatch());
  EXPECT_EQ(Batch.flushCalls, 2u);
  EXPECT_EQ(Owner.pendingPublishCount(), 0u);
}
#endif

TEST_F(SharedTaskPoolTest, BatchCompileLayoutSortsFirstThenSecondDimension) {
  BatchPublishCtx Batch;
  EJitSharedTaskPool Owner;
  EJitCoreId::setCurrentForTest(0);
  Owner.bind(state_.get());
  Owner.setCompiler(&mockBatchCompile, &Batch);
  Owner.setCodeRangeProvider(&mockBatchRange, &Batch);
  Owner.setCodeBatchCallbacks(&mockBatchReady, &mockBatchFlush, &Batch);
  Owner.setMode(EJitCompileMode::Async);
  Owner.setCodeSharingEnabled(true);
  ASSERT_EQ(Owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  for (uint32_t Cell = 0; Cell != 3; ++Cell)
    Owner.setInstanceEnabled(0, Cell, true);
  for (uint32_t Trp = 0; Trp != 4; ++Trp)
    Owner.setInstanceEnabled(1, Trp, true);

  const EJitDimPair Cell2Trp1[2] = {dim(0, 2), dim(1, 1)};
  const EJitDimPair Cell0Trp3[2] = {dim(0, 0), dim(1, 3)};
  const EJitDimPair Cell0Trp1[2] = {dim(0, 0), dim(1, 1)};
  const EJitDimPair Cell1[1] = {dim(0, 1)};
  struct Request {
    uint32_t Func;
    const EJitDimPair *Dims;
    uint32_t NumDims;
  };
  const Request Requests[] = {{12, Cell2Trp1, 2},
                              {11, Cell0Trp3, 2},
                              {13, Cell0Trp1, 2},
                              {10, Cell1, 1},
                              {9, Cell0Trp1, 2}};
  for (const Request &R : Requests)
    ASSERT_EQ(
        Owner.compileOrGet(R.Func, R.Dims, R.NumDims, codeFor(R.Func)).status,
        EJitCompileOrGetStatus::EnqueuedPending);
  EXPECT_EQ(Owner.pollBudget(5), 5u);
  EXPECT_TRUE(Batch.compileOrder.empty());

  ASSERT_TRUE(Owner.flushCodeBatch());
  ASSERT_EQ(Batch.compileOrder.size(), 5u);
  const uint32_t ExpectedFunc[] = {9, 13, 11, 10, 12};
  const uint32_t ExpectedCell[] = {0, 0, 0, 1, 2};
  const uint32_t ExpectedTrp[] = {1, 1, 3, UINT32_MAX, 1};
  for (size_t I = 0; I != Batch.compileOrder.size(); ++I) {
    const EJitCompileRequest &Compiled = Batch.compileOrder[I];
    EXPECT_EQ(stripReqTier(Compiled.funcIndex), ExpectedFunc[I]);
    EXPECT_EQ(Compiled.dims[0].instanceId, ExpectedCell[I]);
    EXPECT_EQ(Compiled.numDims > 1 ? Compiled.dims[1].instanceId : UINT32_MAX,
              ExpectedTrp[I]);
  }
}

TEST_F(SharedTaskPoolTest, BatchCompileFailureDropsRequestMarkerForRetry) {
  BatchPublishCtx Batch;
  Batch.failCompile = true;
  EJitSharedTaskPool Owner;
  EJitCoreId::setCurrentForTest(0);
  Owner.bind(state_.get());
  Owner.setCompiler(&mockBatchCompile, &Batch);
  Owner.setCodeBatchCallbacks(&mockBatchReady, &mockBatchFlush, &Batch);
  Owner.setMode(EJitCompileMode::Async);
  ASSERT_EQ(Owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  Owner.setInstanceEnabled(0, 3, true);

  const EJitDimPair Cell3[1] = {dim(0, 3)};
  ASSERT_EQ(Owner.compileOrGet(45, Cell3, 1, codeFor(45)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(Owner.pollOne());
  ASSERT_TRUE(Owner.flushCodeBatch());
  EXPECT_EQ(Owner.pendingBatchCompileCount(), 0u);
  EXPECT_EQ(Owner.pendingPublishCount(), 0u);
  EXPECT_EQ(Owner.compileOrGet(45, Cell3, 1, codeFor(45)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
}

//===----------------------------------------------------------------------===//
// 7/ Queue full → clean fallback AND dedup rolled back.
//===----------------------------------------------------------------------===//
TEST_F(SharedTaskPoolTest, QueueFullRollsBackDedup) {
  EJitSharedTaskPool owner;
  bringUpOwner(owner);
  EJitCoreId::setCurrentForTest(0);
  // Fill the ring to capacity with distinct funcIndexes.
  for (uint32_t f = 0; f < kEJitSharedQueueSlots; ++f) {
    auto r = owner.compileOrGet(f, nullptr, 0, codeFor(f));
    ASSERT_EQ(r.status, EJitCompileOrGetStatus::EnqueuedPending);
  }
  // One more distinct funcIndex overflows: clean fallback, dedup rolled back.
  uint32_t overflow = kEJitSharedQueueSlots; // still < max func index
  auto r = owner.compileOrGet(overflow, nullptr, 0, codeFor(overflow));
  EXPECT_EQ(r.status, EJitCompileOrGetStatus::QueueFullFallback);

  EJitSharedDiagnostics d;
  owner.getDiagnostics(d);
  EXPECT_EQ(d.pendingCount, kEJitSharedQueueSlots); // overflow NOT counted
  EXPECT_EQ(d.queueFull, 1u);
  EXPECT_EQ(state_->inFlight[overflow].loadAcquire(), 0u); // rolled back
}

//===----------------------------------------------------------------------===//
// 8/ Generation switch (owner re-init) drops stale queue + cache.
//===----------------------------------------------------------------------===//
TEST_F(SharedTaskPoolTest, GenerationSwitchDropsStaleState) {
  EJitSharedTaskPool owner;
  owner.setWorkerHooks(&mockWorkerStart, &mockWorkerStop, new WorkerHooks());
  bringUpOwner(owner);
  EJitCoreId::setCurrentForTest(0);
  // Publish one entry and queue one more (left un-polled).
  ASSERT_EQ(owner.compileOrGet(1, nullptr, 0, codeFor(1)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  EXPECT_TRUE(owner.pollOne());
  ASSERT_EQ(owner.compileOrGet(2, nullptr, 0, codeFor(2)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  EJitSharedDiagnostics d;
  owner.getDiagnostics(d);
  EXPECT_EQ(d.cacheReadyCount, 1u);
  EXPECT_EQ(d.queueDepth, 1u);
  uint32_t gen0 = d.generation;

  // Orderly shutdown + re-init bumps generation and resets shared storage.
  owner.ownerShutdown();
  EXPECT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  owner.getDiagnostics(d);
  EXPECT_GT(d.generation, gen0);
  EXPECT_EQ(d.cacheReadyCount, 0u); // stale cache dropped
  EXPECT_EQ(d.queueDepth, 0u);      // stale queue dropped
  // The previously published entry no longer hits.
  EJitCoreId::setCurrentForTest(0);
  auto miss = owner.compileOrGet(1, nullptr, 0, codeFor(1));
  EXPECT_NE(miss.status, EJitCompileOrGetStatus::CacheHit);
}

//===----------------------------------------------------------------------===//
// 9/ Deactivate during compile blocks publish (commit gate).
//===----------------------------------------------------------------------===//
TEST_F(SharedTaskPoolTest, DeactivateDuringCompileBlocksPublish) {
  EJitSharedTaskPool owner;
  EJitCoreId::setCurrentForTest(0);
  owner.bind(state_.get());
  owner.setMode(EJitCompileMode::Async);
  ToggleCtx tctx{&owner, 0, 7};
  PublishObserver observer;
  owner.setCompiler(&mockCompileThenToggle, &tctx);
  owner.setPublishCallback(&PublishObserver::notify, &observer);
  ASSERT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  owner.setInstanceEnabled(0, 7, true);

  EJitDimPair d0[1] = {dim(0, 7)};
  ASSERT_EQ(owner.compileOrGet(9, d0, 1, codeFor(9)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  EXPECT_TRUE(owner.pollOne()); // compiles, then toggle bumps version → reject
  EJitSharedDiagnostics d;
  owner.getDiagnostics(d);
  EXPECT_EQ(d.cacheReadyCount, 0u); // nothing published
  EXPECT_EQ(d.compileFailed, 1u);
  EXPECT_EQ(observer.calls, 1u);
  EXPECT_FALSE(observer.lastPublished);
}

TEST_F(SharedTaskPoolTest, PeerReadsNearFarCountersAndLegacyTotals) {
  EJitSharedTaskPool owner, peer;
  bringUpOwner(owner);
  owner.setCodePoolStatsProvider(
      [](void *, EJitCodePoolStatsOut *s) {
        // usesFixedRegion (10th field): near fixed, far dynamic.
        s->near = {1, 2, 3, 4, 5, 6, 7, 8, 9, 1};
        s->far = {10, 20, 30, 40, UINT64_C(1) << 33, 60, 70, 80, 90, 0};
        s->poolCount = 11;
        s->sealedCount = 22;
        s->activeCount = 33;
        s->usedBytes = 44;
        s->reservedBytes = (UINT64_C(1) << 33) + 5;
        s->wastedBytes = 66;
        s->sealInvocations = 77;
        s->splitInvocations = 88;
        s->finalizedRangeCount = 99;
        return true;
      }, nullptr);
  peer.bind(state_.get());
  EJitCodePoolStatsOut s{};
  ASSERT_TRUE(peer.readCodePoolStats(&s));
  EXPECT_EQ(s.reservedBytes, 0u);
  publish(owner, 10);
  EJitCoreId::setCurrentForTest(1);
  ASSERT_TRUE(peer.readCodePoolStats(&s));
  EXPECT_EQ(s.near.poolCount, 1u);
  EXPECT_EQ(s.far.poolCount, 10u);
  EXPECT_EQ(s.near.reservedBytes, 5u);
  EXPECT_EQ(s.far.reservedBytes, UINT64_C(1) << 33);
  EXPECT_EQ(s.poolCount, 11u);
  EXPECT_EQ(s.sealedCount, 22u);
  EXPECT_EQ(s.activeCount, 33u);
  EXPECT_EQ(s.usedBytes, 44u);
  EXPECT_EQ(s.reservedBytes, (UINT64_C(1) << 33) + 5);
  EXPECT_EQ(s.wastedBytes, 66u);
  EXPECT_EQ(s.sealInvocations, 77u);
  EXPECT_EQ(s.splitInvocations, 88u);
  EXPECT_EQ(s.finalizedRangeCount, 99u);
  EXPECT_EQ(state_->codePoolStats.reservedBytes.loadRelaxed(), s.reservedBytes);
  EXPECT_EQ(state_->codePoolStats.finalizedRangeCount.loadRelaxed(), 99u);
  EXPECT_EQ(s.near.usesFixedRegion, 1u);
  EXPECT_EQ(s.far.usesFixedRegion, 0u);
  EXPECT_EQ(
      state_->codePoolStats.near.usesFixedRegion.loadRelaxed(), 1u);
  EXPECT_EQ(state_->codePoolStats.far.usesFixedRegion.loadRelaxed(), 0u);
}

TEST_F(SharedTaskPoolTest, PublishCallbackRunsAfterCommit) {
  EJitSharedTaskPool owner;
  PublishObserver observer;
  bringUpOwner(owner);
  owner.setPublishCallback(&PublishObserver::notify, &observer);
  publish(owner, 10);
  EXPECT_EQ(observer.calls, 1u);
  EXPECT_TRUE(observer.lastPublished);
}

//===----------------------------------------------------------------------===//
// 10 & 12/ Cache publish visibility + read-token release.
//===----------------------------------------------------------------------===//
TEST_F(SharedTaskPoolTest, PublishLookupAndReadTokenRelease) {
  EJitSharedTaskPool owner;
  bringUpOwner(owner, /*codeSharing=*/true);
  EJitCoreId::setCurrentForTest(0);
  owner.setInstanceEnabled(1, 4, true);
  EJitDimPair d0[1] = {dim(1, 4)};
  ASSERT_EQ(owner.compileOrGet(11, d0, 1, codeFor(11)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  EXPECT_TRUE(owner.pollOne());

  auto hit = owner.compileOrGet(11, d0, 1, codeFor(11));
  ASSERT_EQ(hit.status, EJitCompileOrGetStatus::CacheHit);
  EXPECT_EQ(hit.fnPtr, codeFor(11));
  checkAndReleaseHit(owner, hit);
}

//===----------------------------------------------------------------------===//
// forEachCompiled walk stats: visited Ready slots and skipped (write-lock
// contended) buckets are reported, so a diagnostic dump is never silently
// incomplete.
//===----------------------------------------------------------------------===//
TEST_F(SharedTaskPoolTest, ForEachCompiledReportsVisitedAndSkipped) {
  EJitSharedTaskPool owner;
  bringUpOwner(owner, /*codeSharing=*/true);
  EJitCoreId::setCurrentForTest(0);

  // Two published entries: one 0-dim, one 1-dim.
  publish(owner, 30);
  owner.setInstanceEnabled(1, 4, true);
  EJitDimPair d0[1] = {dim(1, 4)};
  ASSERT_EQ(owner.compileOrGet(31, d0, 1, codeFor(31)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  EXPECT_TRUE(owner.pollOne());

  auto isReady = [&](uint32_t b, uint32_t s) {
    return state_->buckets[b].slots[s].state.loadAcquire() ==
           static_cast<uint32_t>(EJitSharedSlotState::Ready);
  };
  uint32_t readyBefore = 0;
  for (uint32_t b = 0; b < kEJitSharedCacheBuckets; ++b)
    for (uint32_t s = 0; s < kEJitSharedCacheSlots; ++s)
      readyBefore += isReady(b, s);
  ASSERT_EQ(readyBefore, 2u);

  struct Count {
    uint32_t visited = 0;
  };
  auto cb = [](const EJitSharedCacheSlot &slot, void *ctx) {
    ++static_cast<Count *>(ctx)->visited;
    (void)slot;
  };
  Count count;
  auto st = owner.forEachCompiled(cb, &count);
  EXPECT_EQ(count.visited, 2u);
  EXPECT_EQ(st.visitedSlots, 2u);
  EXPECT_EQ(st.skippedBuckets, 0u);

  // Hold bucket 0's writer flag: the walk's read-lock retries all fail, the
  // bucket is skipped, and the callback only sees the other buckets.
  state_->buckets[0].writeFlag.storeRelaxed(1);
  uint32_t readyInB0 = 0;
  for (uint32_t s = 0; s < kEJitSharedCacheSlots; ++s)
    readyInB0 += isReady(0, s);

  Count count2;
  auto st2 = owner.forEachCompiled(cb, &count2);
  EXPECT_EQ(st2.skippedBuckets, 1u);
  EXPECT_EQ(st2.visitedSlots, 2u - readyInB0);
  EXPECT_EQ(count2.visited, st2.visitedSlots);

  state_->buckets[0].writeFlag.storeRelaxed(0);

  // Every walk paired its bucketTryRead with bucketReadRelease: no read
  // tokens are left held on any bucket (0 in both lock modes: the token
  // build decrements back to 0, NO_RECLAIM never increments).
  for (uint32_t b = 0; b < kEJitSharedCacheBuckets; ++b)
    EXPECT_EQ(state_->buckets[b].readers.loadAcquire(), 0u) << "bucket " << b;
}

//===----------------------------------------------------------------------===//
// 11/ Cross-core fnPtr sharing gate.
//===----------------------------------------------------------------------===//
TEST_F(SharedTaskPoolTest, CrossCoreFnPtrSharingGate) {
  // codeSharing OFF: a non-owner cleanly rejects the pointer. The OFF contract
  // is compile-time gated: with EJIT_SRE_SHARED_CODE_POINTERS defined a peer is
  // handed the pointer regardless of the runtime flag, so this half only runs
  // in a build configured with the capability OFF.
#ifndef EJIT_SRE_SHARED_CODE_POINTERS
  {
    EJitSharedTaskPool owner;
    bringUpOwner(owner, /*codeSharing=*/false);
    EJitCoreId::setCurrentForTest(0);
    ASSERT_EQ(owner.compileOrGet(20, nullptr, 0, codeFor(20)).status,
              EJitCompileOrGetStatus::EnqueuedPending);
    EXPECT_TRUE(owner.pollOne());
    // Owner can read its own pointer.
    auto ownerHit = owner.compileOrGet(20, nullptr, 0, codeFor(20));
    EXPECT_EQ(ownerHit.status, EJitCompileOrGetStatus::CacheHit);
    if (ownerHit.hasReadToken)
      owner.releaseRead(ownerHit.bucketIndex);
    // Non-owner core may NOT: clean reject, no token, no recompile churn.
    EJitSharedTaskPool peer;
    peer.bind(state_.get());
    EJitCoreId::setCurrentForTest(9);
    auto peerHit = peer.compileOrGet(20, nullptr, 0, codeFor(20));
    EXPECT_FALSE(peerHit.hasReadToken);
    EXPECT_TRUE(peerHit.readyButNotShareable);
    EXPECT_EQ(peerHit.fnPtr, codeFor(20)); // fallback
  }
#endif
  // codeSharing ON: any core reads the SAME fnPtr.
  {
    state_ = std::make_unique<EJitSharedTaskPoolState>();
    PrepareLog prepare;
    EJitSharedTaskPool owner;
    owner.setPrepareCodeCallback(&mockPrepareCode, &prepare);
    bringUpOwner(owner, /*codeSharing=*/true);
    EJitCoreId::setCurrentForTest(0);
    ASSERT_EQ(owner.compileOrGet(21, nullptr, 0, codeFor(21)).status,
              EJitCompileOrGetStatus::EnqueuedPending);
    EXPECT_TRUE(owner.pollOne());
    EJitSharedTaskPool peer;
    peer.bind(state_.get());
    peer.setPrepareCodeCallback(&mockPrepareCode, &prepare);
    EJitCoreId::setCurrentForTest(9);
    auto peerHit = peer.compileOrGet(21, nullptr, 0, codeFor(21));
    ASSERT_EQ(peerHit.status, EJitCompileOrGetStatus::CacheHit);
    EXPECT_EQ(peerHit.fnPtr, codeFor(21)); // same pointer cross-core
    ASSERT_EQ(prepare.cores.size(), 1u);
    EXPECT_EQ(prepare.cores[0], 9u);
    peer.releaseRead(peerHit.bucketIndex);
  }
}

TEST_F(SharedTaskPoolTest, PeerPreparesExecutePermissionOncePerCore) {
  PrepareLog prepare;
  EJitSharedTaskPool owner;
  owner.setPrepareCodeCallback(&mockPrepareCode, &prepare);
  bringUpOwner(owner, /*codeSharing=*/true);

  EJitCoreId::setCurrentForTest(0);
  ASSERT_EQ(owner.compileOrGet(22, nullptr, 0, codeFor(22)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(owner.pollOne());

  // Owner code was prepared by its compile/lookup path before publication.
  auto ownerHit = owner.compileOrGet(22, nullptr, 0, codeFor(22));
  ASSERT_EQ(ownerHit.status, EJitCompileOrGetStatus::CacheHit);
  owner.releaseRead(ownerHit.bucketIndex);
  EXPECT_TRUE(prepare.cores.empty());

  EJitCoreId::setCurrentForTest(21);
  auto firstPeerHit = owner.compileOrGet(22, nullptr, 0, codeFor(22));
  ASSERT_EQ(firstPeerHit.status, EJitCompileOrGetStatus::CacheHit);
  owner.releaseRead(firstPeerHit.bucketIndex);
  ASSERT_EQ(prepare.cores.size(), 1u);
  EXPECT_EQ(prepare.cores[0], 21u);

  // The per-slot mask suppresses repeated enable_ex work on the same core.
  auto secondPeerHit = owner.compileOrGet(22, nullptr, 0, codeFor(22));
  ASSERT_EQ(secondPeerHit.status, EJitCompileOrGetStatus::CacheHit);
  owner.releaseRead(secondPeerHit.bucketIndex);
  EXPECT_EQ(prepare.cores.size(), 1u);

  // A different core has its own translation context and prepares separately.
  EJitCoreId::setCurrentForTest(22);
  auto otherPeerHit = owner.compileOrGet(22, nullptr, 0, codeFor(22));
  ASSERT_EQ(otherPeerHit.status, EJitCompileOrGetStatus::CacheHit);
  owner.releaseRead(otherPeerHit.bucketIndex);
  ASSERT_EQ(prepare.cores.size(), 2u);
  EXPECT_EQ(prepare.cores[1], 22u);
}

TEST_F(SharedTaskPoolTest, PeerPrepareFailureCleanlyFallsBack) {
  PrepareLog prepare;
  prepare.succeed = false;
  EJitSharedTaskPool owner;
  owner.setPrepareCodeCallback(&mockPrepareCode, &prepare);
  bringUpOwner(owner, /*codeSharing=*/true);

  EJitCoreId::setCurrentForTest(0);
  ASSERT_EQ(owner.compileOrGet(23, nullptr, 0, codeFor(23)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(owner.pollOne());

  void *fallback = reinterpret_cast<void *>(0xDEADBEEFull);
  EJitCoreId::setCurrentForTest(21);
  auto peerHit = owner.compileOrGet(23, nullptr, 0, fallback);
  EXPECT_EQ(peerHit.status, EJitCompileOrGetStatus::OffMode);
  EXPECT_EQ(peerHit.fnPtr, fallback);
  EXPECT_FALSE(peerHit.hasReadToken);
  EXPECT_TRUE(peerHit.readyButNotShareable);
  EXPECT_EQ(state_->counters.executePrepareFailed.loadAcquire(), 1u);
}

//===----------------------------------------------------------------------===//
// 13/ FreeCode/publish: overwriting an identity releases the old pointer.
//===----------------------------------------------------------------------===//
TEST_F(SharedTaskPoolTest, PublishOverwriteReleasesOldCode) {
  ReleaseLog log;
  SeqCompiler seq;
  EJitSharedTaskPool owner;
  EJitCoreId::setCurrentForTest(0);
  owner.bind(state_.get());
  owner.setCompiler(&mockCompileSeq, &seq);
  owner.setReleaser(&mockRelease, &log);
  owner.setCodeSharingEnabled(true);
  owner.setMode(EJitCompileMode::Async);
  ASSERT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  owner.setInstanceEnabled(0, 1, true);

  EJitDimPair d0[1] = {dim(0, 1)};
  // First publish for (func=30, (0,1)).
  ASSERT_EQ(owner.compileOrGet(30, d0, 1, codeFor(30)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  EXPECT_TRUE(owner.pollOne());
  auto first = owner.compileOrGet(30, d0, 1, codeFor(30));
  ASSERT_EQ(first.status, EJitCompileOrGetStatus::CacheHit);
  void *firstPtr = first.fnPtr;
  owner.releaseRead(first.bucketIndex);
  // Toggle off then on: version advances by two but identity is unchanged, so a
  // re-compile (new address) overwrites the SAME slot and releases the old.
  owner.setInstanceEnabled(0, 1, false);
  owner.setInstanceEnabled(0, 1, true);
  ASSERT_EQ(owner.compileOrGet(30, d0, 1, codeFor(30)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  EXPECT_TRUE(owner.pollOne());
  ASSERT_EQ(log.freed.size(), 1u);
  EXPECT_EQ(log.freed[0], firstPtr); // old address freed on recompile
}

//===----------------------------------------------------------------------===//
// 14/ Big-endian field semantics: values round-trip by field, never byte-swap.
//===----------------------------------------------------------------------===//
TEST_F(SharedTaskPoolTest, BigEndianFieldSemantics) {
  EJitSharedTaskPool owner;
  bringUpOwner(owner, /*codeSharing=*/true);
  owner.setInstanceEnabled(0x03u, 0x0005u, true);
  owner.setInstanceEnabled(0x07u, 0x00FFu, true);
  EJitCoreId::setCurrentForTest(0);
  const uint32_t func = 0x0ABCu; // distinct bytes, still < max func index
  EJitDimPair d0[2] = {dim(0x03u, 0x0005u), dim(0x07u, 0x00FFu)};
  ASSERT_EQ(owner.compileOrGet(func, d0, 2, codeFor(func)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  EXPECT_TRUE(owner.pollOne());

  // Inspect the published slot directly: each field equals exactly what we put
  // in (correct on aarch64_be precisely because access is by-field, by-value).
  uint64_t key = 0; // recompute the same identity hash the pool uses
  key = static_cast<uint64_t>(func);
  for (uint32_t i = 0; i < 2; ++i) {
    key ^= (static_cast<uint64_t>(d0[i].dimType) << 32) |
           static_cast<uint64_t>(d0[i].instanceId);
    key *= 0x9e3779b97f4a7c15ULL;
  }
  uint32_t bucket = static_cast<uint32_t>(key % kEJitSharedCacheBuckets);
  const EJitSharedCacheBucket &B = state_->buckets[bucket];
  bool found = false;
  for (uint32_t s = 0; s < kEJitSharedCacheSlots; ++s) {
    const EJitSharedCacheSlot &Slot = B.slots[s];
    if (Slot.state.loadAcquire() !=
        static_cast<uint32_t>(EJitSharedSlotState::Ready))
      continue;
    if (Slot.funcIndex != func)
      continue;
    found = true;
    EXPECT_EQ(Slot.numDims, 2u);
    EXPECT_EQ(Slot.dims[0].dimType, 0x03u);
    EXPECT_EQ(Slot.dims[0].instanceId, 0x0005u);
    EXPECT_EQ(Slot.dims[1].dimType, 0x07u);
    EXPECT_EQ(Slot.dims[1].instanceId, 0x00FFu);
    EXPECT_EQ(Slot.identityHash, key);
    EXPECT_EQ(reinterpret_cast<void *>(Slot.fnPtr.loadAcquire()),
              codeFor(func));
    break;
  }
  EXPECT_TRUE(found);
}

//===----------------------------------------------------------------------===//
// ABI mismatch on a Ready blob is refused.
//===----------------------------------------------------------------------===//
TEST_F(SharedTaskPoolTest, AbiMismatchRefused) {
  EJitSharedTaskPool owner;
  bringUpOwner(owner);
  state_->magic = kEJitSharedAbiMagic + 1; // corrupt the header
  EJitSharedTaskPool peer;
  peer.bind(state_.get());
  EJitCoreId::setCurrentForTest(1);
  EXPECT_EQ(peer.init(), EJitSharedTaskPool::InitResult::AbiMismatch);
}

//===----------------------------------------------------------------------===//
// Instance-disabled producers fall back and never enqueue.
//===----------------------------------------------------------------------===//
TEST_F(SharedTaskPoolTest, PreActivateFallbackLeavesSharedCountersUntouched) {
  EJitSharedTaskPool owner;
  bringUpOwner(owner);
  EJitDimPair dims[] = {dim(0, 1), dim(1, 2)};
  for (const auto &hit : {owner.tryCacheHit(50, dims, 2),
                          owner.tryCacheHit1D(50, 0, 1),
                          owner.tryCacheHit2D(50, 0, 1, 1, 2),
                          owner.tryCacheHit3D(50, 0, 1, 1, 2, 2, 3),
                          owner.tryCacheHit4D(50, 0, 1, 1, 2, 2, 3, 3, 4)}) {
    EXPECT_EQ(hit.status, EJitCompileOrGetStatus::InstanceDisabled);
    EXPECT_TRUE(hit.fastPathTerminal);
    EXPECT_EQ(hit.fnPtr, nullptr);
    EXPECT_FALSE(hit.hasReadToken);
  }
  EXPECT_EQ(state_->counters.instanceDisabled.loadRelaxed(), 0u);
  EXPECT_EQ(state_->counters.instanceDisabledPreActivate.loadRelaxed(), 0u);
  EJitSharedDiagnostics d;
  owner.getDiagnostics(d);
  EXPECT_EQ(d.queueDepth, 0u);
  EXPECT_EQ(d.asyncEnqueues, 0u);
}

TEST_F(SharedTaskPoolTest, DisabledInstanceFallsBackNoEnqueue) {
  EJitSharedTaskPool owner;
  bringUpOwner(owner);
  EJitCoreId::setCurrentForTest(0);
  EJitDimPair d0[1] = {dim(2, 5)};
  EXPECT_TRUE(owner.setInstanceEnabled(2, 5, true));
  EXPECT_TRUE(owner.setInstanceEnabled(2, 5, false));
  auto r = owner.compileOrGet(50, d0, 1, codeFor(50));
  EXPECT_EQ(r.status, EJitCompileOrGetStatus::InstanceDisabled);
  EJitSharedDiagnostics d;
  owner.getDiagnostics(d);
  EXPECT_EQ(d.queueDepth, 0u);
  EXPECT_EQ(d.instanceDisabled, 0u);
  EXPECT_EQ(d.instanceDisabledPreActivate, 0u);
  EXPECT_EQ(state_->counters.instanceDisabled.loadRelaxed(), 0u);
  EXPECT_EQ(state_->counters.instanceDisabledPreActivate.loadRelaxed(), 0u);
}

//===----------------------------------------------------------------------===//
// Round-2 review fixes (spec §11).
//===----------------------------------------------------------------------===//

// An idle-hook "script" that drives the REAL runWorkerLoop deterministically
// with no thread: it counts the worker's yields, and on a controlled schedule
// publishes Ready + enqueues a request, then (after the request is consumed)
// transitions to Stopping so the loop exits. This proves the SAME worker yields
// while Initializing, survives to Ready, consumes, yields on the empty queue,
// and exits on Stopping — without any spin-budget early exit.
struct IdleScript {
  EJitSharedTaskPool *pool;
  EJitSharedTaskPoolState *st;
  void *fallback;
  int idleCalls = 0;
  int initializingYields = 0;
  bool readyPublished = false;
  bool stopped = false;
  // Record the ticks arg the idle/delay hook was called with, so tests can
  // assert the throttle path passes MULT*DELAY_TICKS (not 1) and the wait/idle
  // path passes 1.
  uint32_t maxTicks = 0;
  bool sawWaitTicks = false;
};
void scriptedIdle(void *ctx, uint32_t ticks) {
  auto *s = static_cast<IdleScript *>(ctx);
  ++s->idleCalls;
  if (ticks > s->maxTicks)
    s->maxTicks = ticks;
  if (ticks == 1u)
    s->sawWaitTicks = true;
  uint32_t st = s->st->initState.loadAcquire();
  if (st == static_cast<uint32_t>(EJitSharedInitState::Initializing)) {
    ++s->initializingYields;
    // After a few yields proving the worker did NOT exit, the "owner" publishes
    // Ready and enqueues one request.
    if (s->initializingYields == 3) {
      s->st->initState.storeRelease(
          static_cast<uint32_t>(EJitSharedInitState::Ready));
      s->readyPublished = true;
      s->pool->compileOrGet(7, nullptr, 0, s->fallback); // enqueue (now Ready)
    }
    return;
  }
  // Ready + empty queue (the request was already consumed): stop the loop.
  if (s->readyPublished && !s->stopped) {
    s->st->initState.storeRelease(
        static_cast<uint32_t>(EJitSharedInitState::Stopping));
    s->stopped = true;
  }
}

// A compiler that flips the shared state to Stopping once it has compiled a
// target number of requests, so a REAL runWorkerLoop drains then exits.
struct StopAfterCtx {
  EJitSharedTaskPoolState *st;
  int remaining;
};
bool compileThenStopAfter(void *ctx, const EJitCompileRequest &req,
                          void **outFn) {
  auto *c = static_cast<StopAfterCtx *>(ctx);
  *outFn = codeFor(req.funcIndex);
  if (--c->remaining == 0)
    c->st->initState.storeRelease(
        static_cast<uint32_t>(EJitSharedInitState::Stopping));
  return true;
}

// A compiler that bumps the shared generation mid-compile (models an owner
// re-init landing during compilation).
struct GenBumpCtx {
  EJitSharedTaskPoolState *st;
};
bool compileThenBumpGeneration(void *ctx, const EJitCompileRequest &req,
                               void **outFn) {
  auto *c = static_cast<GenBumpCtx *>(ctx);
  *outFn = codeFor(req.funcIndex);
  c->st->generation.fetchAdd(1);
  return true;
}

// A worker stopper that records the init state it observed when called, to
// prove ownerShutdown signals Stopping BEFORE the join.
struct StopObserver {
  EJitSharedTaskPoolState *st;
  uint32_t stateAtStop = 0xFFFFFFFFu;
  int calls = 0;
};
void observingStop(void *ctx) {
  auto *o = static_cast<StopObserver *>(ctx);
  o->stateAtStop = o->st->initState.loadAcquire();
  ++o->calls;
}

// Repeated real mailbox handshakes must leave a turn for queued compilation.
TEST_F(SharedTaskPoolTest, RepresentativeMailboxTrafficCannotStarveCompileQueue) {
  EJitSharedTaskPool Owner, Peer;
  EJitCoreId::setCurrentForTest(0);
  Owner.bind(state_.get());
  Owner.setMode(EJitCompileMode::Async);
  Owner.setRepresentativeSharingEnabled(true);
  unsigned Compiles = 0;
  Owner.setCompiler(+[](void *Ctx, const EJitCompileRequest &Req, void **Fn) {
    ++*static_cast<unsigned *>(Ctx);
    *Fn = codeFor(Req.funcIndex);
    return true;
  }, &Compiles);
  unsigned Admissions = 0;
  Owner.setSamplingAdmissionCallback(
      +[](void *Ctx, uint32_t, const EJitDimPair *, uint32_t, uint32_t,
          uint64_t) {
        ++*static_cast<unsigned *>(Ctx);
        return EJitSharedTaskPool::SamplingAdmission::Deny;
      }, &Admissions);
  ASSERT_EQ(Owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  ASSERT_EQ(Owner.compileOrGet(1, nullptr, 0, codeFor(1)).status,
            EJitCompileOrGetStatus::EnqueuedPending);

  EJitCoreId::setCurrentForTest(1);
  Peer.bind(state_.get());
  Peer.setMode(EJitCompileMode::Async);
  Peer.setRepresentativeSharingEnabled(true);
  ASSERT_EQ(Peer.init(), EJitSharedTaskPool::InitResult::AttachedReady);
  DriveOwnerCtx Drive{&Owner, 1};
  Peer.setWorkerIdleHook(&driveOwnerOnRequesterIdle, &Drive);
  // Each synchronous peer handshake drives the real owner worker once.
  // Replenish the mailbox before the next step, as a busy producer can do
  // while the SRE worker is throttled. No sleeps or background threads.
  for (unsigned I = 0; I < 128; ++I)
    EXPECT_EQ(Peer.requestRepresentativeAdmission(2, nullptr, 0, 0, 0),
              EJitSharedTaskPool::SamplingAdmission::Deny);
  EXPECT_EQ(Admissions, 128u);
  std::printf("[FAIRNESS] admissions=%u compiles_during_traffic=%u\n",
              Admissions, Compiles);
  EXPECT_EQ(Compiles, 1u) << "Mailbox traffic starved an already queued compile";

  // Control: stop producing mailbox requests. The same queued request must
  // compile without changing configuration or the compiler callback.
  EJitCoreId::setCurrentForTest(0);
  (void)Owner.workerPollOnce();
  EXPECT_EQ(Compiles, 1u);
  std::printf("[FAIRNESS] compiles_after_traffic_stops=%u\n", Compiles);
  Owner.ownerShutdown();
}

// 七.1 — the REAL worker state machine: it WAITS on Initializing (never exits),
// reaches Ready and consumes, and exits on a terminal state. Driven
// step-by-step (workerPollOnce) so it is fully deterministic with no thread.
TEST_F(SharedTaskPoolTest, WorkerStartsWhileInitializingAndWaitsForReady) {
  EJitSharedTaskPool pool;
  bringUpOwner(pool); // state Ready, owner core 0
  EJitCoreId::setCurrentForTest(0);

  // Simulate the SRE task being scheduled before the owner published Ready.
  state_->initState.storeRelease(
      static_cast<uint32_t>(EJitSharedInitState::Initializing));
  EXPECT_EQ(pool.workerPollOnce(), EJitWorkerStep::WaitForReady); // NO exit
  EXPECT_EQ(pool.workerPollOnce(), EJitWorkerStep::WaitForReady);
  EXPECT_TRUE(pool.workerWaitedForReady());

  // Owner publishes Ready; the worker now reaches the consume phase.
  state_->initState.storeRelease(
      static_cast<uint32_t>(EJitSharedInitState::Ready));
  ASSERT_EQ(pool.compileOrGet(1, nullptr, 0, codeFor(1)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  EXPECT_EQ(pool.workerPollOnce(), EJitWorkerStep::Consumed);
  EXPECT_GT(pool.workerConsumeLoops(), 0u);
  EXPECT_EQ(pool.workerPollOnce(), EJitWorkerStep::Idle); // Ready, queue empty

  // Terminal states exit the loop.
  state_->initState.storeRelease(
      static_cast<uint32_t>(EJitSharedInitState::Stopping));
  EXPECT_EQ(pool.workerPollOnce(), EJitWorkerStep::Exit);
  state_->initState.storeRelease(
      static_cast<uint32_t>(EJitSharedInitState::Failed));
  EXPECT_EQ(pool.workerPollOnce(), EJitWorkerStep::Exit);
}

// 七.1 (real entry) — the REAL runWorkerLoop, started while the owner is still
// Initializing, YIELDS (does not busy-spin, does not exit early), and the SAME
// worker survives to Ready, consumes the enqueued request, yields on the empty
// queue, and exits on Stopping. Driven by an injected idle hook (no thread, no
// spin budget, no deadlock).
TEST_F(SharedTaskPoolTest, RealWorkerEntrySurvivesInitializingAndConsumes) {
  EJitSharedTaskPool pool;
  bringUpOwner(pool); // runs initSharedStorage (valid ring), state Ready
  EJitCoreId::setCurrentForTest(0);
  IdleScript script{&pool, state_.get(), codeFor(7)};
  pool.setWorkerIdleHook(&scriptedIdle, &script);
  // Simulate the SRE task being scheduled BEFORE the owner published Ready.
  state_->initState.storeRelease(
      static_cast<uint32_t>(EJitSharedInitState::Initializing));
  pool.runWorkerLoop(); // REAL entry; the idle script drives the transitions.

  EXPECT_GE(script.initializingYields,
            3); // yielded (not exited) on Initializing
  EXPECT_GT(pool.workerIdleYields(), 0u); // worker yielded, never busy-spun
  // The throttle path (after the consume) must pass MULT*DELAY_TICKS in ONE
  // call (not 1, not a per-tick loop); the wait/idle path must pass 1.
  EXPECT_EQ(
      script.maxTicks,
      static_cast<uint32_t>(EJIT_SRE_TASKPOOL_WORKER_THROTTLE_MULT *
                            EJIT_SRE_TASKPOOL_WORKER_THROTTLE_DELAY_TICKS));
  EXPECT_TRUE(script.sawWaitTicks);
  EXPECT_TRUE(pool.workerWaitedForReady());
  EXPECT_GT(pool.workerConsumeLoops(),
            0u); // SAME worker reached Ready+consumed
  EJitSharedDiagnostics d;
  pool.getDiagnostics(d);
  EXPECT_EQ(d.cacheReadyCount,
            1u); // the enqueued request was actually compiled
}

// 七.1 (real entry) — the actual runWorkerLoop reaches Ready, consumes queued
// work, and exits via a controlled Stopping transition (no thread, no
// deadlock).
TEST_F(SharedTaskPoolTest, RealWorkerEntryConsumesThenStops) {
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  EJitCoreId::setCurrentForTest(0);
  StopAfterCtx sa{state_.get(), 3};
  pool.setCompiler(&compileThenStopAfter, &sa);
  for (uint32_t f = 1; f <= 3; ++f)
    ASSERT_EQ(pool.compileOrGet(f, nullptr, 0, codeFor(f)).status,
              EJitCompileOrGetStatus::EnqueuedPending);
  pool.runWorkerLoop(); // REAL entry: consumes 3 then sees Stopping → exits.
  EXPECT_GE(pool.workerConsumeLoops(), 3u);
  EJitSharedDiagnostics d;
  pool.getDiagnostics(d);
  EXPECT_EQ(d.cacheReadyCount, 3u);
}

// The real worker must not drain a long queue at full speed. After consumed
// work it yields through the injected platform hook, giving heartbeat/business
// tasks scheduler time even when more compile requests remain queued.
TEST_F(SharedTaskPoolTest, RealWorkerThrottlesBetweenConsumedRequests) {
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  EJitCoreId::setCurrentForTest(0);
  StopAfterCtx sa{state_.get(), 3};
  pool.setCompiler(&compileThenStopAfter, &sa);
  for (uint32_t f = 1; f <= 3; ++f)
    ASSERT_EQ(pool.compileOrGet(f, nullptr, 0, codeFor(f)).status,
              EJitCompileOrGetStatus::EnqueuedPending);

  uint64_t before = pool.workerIdleYields();
  pool.runWorkerLoop();
  EXPECT_GE(pool.workerConsumeLoops(), 3u);
  EXPECT_GT(pool.workerIdleYields(), before);
}

// 七.2 — worker start failure publishes Failed and records the reason.
TEST_F(SharedTaskPoolTest, WorkerStartFailurePublishesFailed) {
  WorkerHooks hooks;
  hooks.failNext = true;
  EJitSharedTaskPool owner;
  EJitCoreId::setCurrentForTest(0);
  owner.bind(state_.get());
  owner.setCompiler(&mockCompile, nullptr);
  owner.setWorkerHooks(&mockWorkerStart, &mockWorkerStop, &hooks);
  owner.setMode(EJitCompileMode::Async);
  EXPECT_EQ(owner.init(), EJitSharedTaskPool::InitResult::OwnerFailed);
  EXPECT_EQ(state_->initState.loadAcquire(),
            static_cast<uint32_t>(EJitSharedInitState::Failed));
  EXPECT_EQ(state_->lastInitError.loadAcquire(),
            static_cast<uint32_t>(EJitSharedInitError::WorkerStartFailed));
  EXPECT_EQ(hooks.starts, 0);
}

// 七.3 — the host test build must NOT select the platform core-id path, and the
// (settable) core id actually participates in owner election (not defaulted 0).
TEST_F(SharedTaskPoolTest, PlatformCoreIdBuildSelection) {
#ifdef EJIT_SRE_SHARED_TASKPOOL_PLATFORM
  FAIL() << "host unit-test build must not define "
            "EJIT_SRE_SHARED_TASKPOOL_PLATFORM";
#elif defined(EJIT_SRE_SHARED_TASKPOOL_WORKER_CORE)
  // Fixed worker core build: the election is closed to the designated core
  // (0 in the test config), so a non-zero core id must NOT win - it waits and
  // the blob stays Uninitialized.
  EJitSharedTaskPool pool;
  pool.bind(state_.get());
  pool.setCompiler(&mockCompile, nullptr);
  pool.setMode(EJitCompileMode::Async);
  EJitCoreId::setCurrentForTest(7);
  EXPECT_EQ(pool.init(), EJitSharedTaskPool::InitResult::InitInProgress);
  EXPECT_EQ(state_->initState.loadAcquire(),
            static_cast<uint32_t>(EJitSharedInitState::Uninitialized));
#else
  EJitSharedTaskPool pool;
  pool.bind(state_.get());
  pool.setCompiler(&mockCompile, nullptr);
  pool.setMode(EJitCompileMode::Async);
  EJitCoreId::setCurrentForTest(7); // a non-zero core wins election
  ASSERT_EQ(pool.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  EXPECT_EQ(state_->ownerCoreId.loadAcquire(), 7u); // core id participated
#endif
}

// 七.4 — the configured worker stack-size macro is present and valid (the value
// the freestanding SRE adapter passes to SRE_TaskCreate). The authoritative
// "reaches TaskCreate" check is the freestanding compile in the build phase.
TEST_F(SharedTaskPoolTest, ConfiguredWorkerStackReachesTaskCreate) {
#ifdef EJIT_SRE_TASKPOOL_WORKER_STACK_SIZE
  EXPECT_GT(
      static_cast<unsigned long long>(EJIT_SRE_TASKPOOL_WORKER_STACK_SIZE),
      0ull);
  EXPECT_EQ(EJIT_SRE_TASKPOOL_WORKER_STACK_SIZE % 16u, 0u);
  EXPECT_LE(
      static_cast<unsigned long long>(EJIT_SRE_TASKPOOL_WORKER_STACK_SIZE),
      0xFFFFFFFFull);
#else
  FAIL() << "EJIT_SRE_TASKPOOL_WORKER_STACK_SIZE must be defined by the build";
#endif
}

// 七.5 — code sharing OFF: a non-owner core hits a Ready entry but gets NO
// fnPtr and does NOT re-enqueue (no recompile churn).
// The OFF-gate contract below only holds in a build configured with
// EJIT_SRE_SHARED_CODE_POINTERS=OFF (the gate is compile-time; with the macro
// ON a peer is handed the pointer unconditionally).
#ifndef EJIT_SRE_SHARED_CODE_POINTERS
TEST_F(SharedTaskPoolTest, CodeSharingOffRejectsPeerWithoutReenqueue) {
  EJitSharedTaskPool owner;
  bringUpOwner(owner, /*codeSharing=*/false);
  EJitCoreId::setCurrentForTest(0);
  ASSERT_EQ(owner.compileOrGet(60, nullptr, 0, codeFor(60)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  EXPECT_TRUE(owner.pollOne());

  EJitSharedTaskPool peer;
  peer.bind(state_.get());
  EJitCoreId::setCurrentForTest(9);
  EJitSharedDiagnostics before;
  peer.getDiagnostics(before);
  auto r = peer.compileOrGet(60, nullptr, 0, codeFor(60));
  EXPECT_FALSE(r.hasReadToken);
  EXPECT_TRUE(r.readyButNotShareable);
  EXPECT_EQ(r.fnPtr, codeFor(60)); // fallback
  EJitSharedDiagnostics after;
  peer.getDiagnostics(after);
  EXPECT_EQ(after.queueDepth, before.queueDepth); // NOT re-enqueued
  EXPECT_EQ(after.pendingCount, before.pendingCount);
}
#endif

// With shared code enabled, peers resolve the same executable pointer.
TEST_F(SharedTaskPoolTest, CodeSharingOnReturnsSamePointerToPeer) {
  EJitSharedTaskPool owner;
  bringUpOwner(owner, /*codeSharing=*/true);
  EJitCoreId::setCurrentForTest(0);
  ASSERT_EQ(owner.compileOrGet(61, nullptr, 0, codeFor(61)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  EXPECT_TRUE(owner.pollOne());

  auto ownerHit = owner.compileOrGet(61, nullptr, 0, codeFor(61));
  EXPECT_EQ(ownerHit.status, EJitCompileOrGetStatus::CacheHit);
  EXPECT_EQ(ownerHit.fnPtr, codeFor(61));
  if (ownerHit.hasReadToken)
    owner.releaseRead(ownerHit.bucketIndex);

  EJitSharedTaskPool peer;
  peer.bind(state_.get());
  EJitCoreId::setCurrentForTest(9);
  auto peerHit = peer.compileOrGet(61, nullptr, 0, codeFor(61));
  ASSERT_EQ(peerHit.status, EJitCompileOrGetStatus::CacheHit);
  EXPECT_EQ(peerHit.fnPtr, codeFor(61)); // same pointer cross-core
  checkAndReleaseHit(peer, peerHit);
}

// 七.7 — a request whose generation has been superseded is dropped at the
// worker (no compile, no publish) and its OWN-generation dedup slot is
// released.
TEST_F(SharedTaskPoolTest, StaleQueuedGenerationDropped) {
  EJitSharedTaskPool owner;
  bringUpOwner(owner);
  EJitCoreId::setCurrentForTest(0);
  ASSERT_EQ(owner.compileOrGet(5, nullptr, 0, codeFor(5)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  uint32_t g = state_->generation.loadAcquire();
  EXPECT_EQ(state_->inFlight[5].loadAcquire(), g); // dedup slot holds gen g
  // Bump the generation as an owner re-init would (without resetting the
  // queue).
  state_->generation.storeRelease(g + 1);
  EXPECT_TRUE(owner.pollOne()); // worker pops the stale request → drops it
  EJitSharedDiagnostics d;
  owner.getDiagnostics(d);
  EXPECT_EQ(d.cacheReadyCount, 0u); // nothing published
  EXPECT_EQ(d.compileFailed, 1u);
  EXPECT_EQ(state_->inFlight[5].loadAcquire(), 0u); // gen-g slot released
}

// 七.8 — a generation change DURING compilation drops the result (released, not
// published).
TEST_F(SharedTaskPoolTest, GenerationChangesDuringCompileDropsResult) {
  ReleaseLog log;
  GenBumpCtx gctx{state_.get()};
  EJitSharedTaskPool owner;
  EJitCoreId::setCurrentForTest(0);
  owner.bind(state_.get());
  owner.setCompiler(&compileThenBumpGeneration, &gctx);
  owner.setReleaser(&mockRelease, &log);
  owner.setMode(EJitCompileMode::Async);
  ASSERT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  ASSERT_EQ(owner.compileOrGet(6, nullptr, 0, codeFor(6)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  EXPECT_TRUE(owner.pollOne()); // compiles, bumps gen → checkpoint 2 rejects
  EJitSharedDiagnostics d;
  owner.getDiagnostics(d);
  EXPECT_EQ(d.cacheReadyCount, 0u);
  EXPECT_EQ(d.compileFailed, 1u);
  ASSERT_EQ(log.freed.size(), 1u);
  EXPECT_EQ(log.freed[0], codeFor(6)); // stale result released
}

// 七.9 — a stale (older-generation) worker clearing its dedup slot must NOT
// clear a newer generation's in-flight slot for the same funcIndex.
TEST_F(SharedTaskPoolTest, StaleWorkerCannotClearNewGenerationDedup) {
  EJitSharedTaskPool owner;
  bringUpOwner(owner);
  EJitCoreId::setCurrentForTest(0);
  // Gen g1 producer enqueues funcIndex 7 (dedup slot := g1).
  ASSERT_EQ(owner.compileOrGet(7, nullptr, 0, codeFor(7)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  uint32_t g1 = state_->generation.loadAcquire();
  // Simulate an owner re-init: dedup slot reset + generation bumped to g2.
  state_->inFlight[7].storeRelease(0);
  state_->generation.storeRelease(g1 + 1);
  // New gen-g2 producer re-claims funcIndex 7 (dedup slot := g2).
  ASSERT_EQ(owner.compileOrGet(7, nullptr, 0, codeFor(7)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  EXPECT_EQ(state_->inFlight[7].loadAcquire(), g1 + 1);
  // The stale gen-g1 request is first in the queue; the worker pops + drops it,
  // calling dedupClear(7, g1) = CAS(g1->0) which FAILS against the g2 value.
  EXPECT_TRUE(owner.pollOne());
  EXPECT_EQ(state_->inFlight[7].loadAcquire(),
            g1 + 1); // new-gen slot preserved
}

// 七.10 — destroying a non-owner peer must NOT stop the owner's worker.
TEST_F(SharedTaskPoolTest, PeerDestructionDoesNotStopOwnerWorker) {
  WorkerHooks hooks;
  EJitSharedTaskPool owner;
  EJitCoreId::setCurrentForTest(0);
  owner.bind(state_.get());
  owner.setCompiler(&mockCompile, nullptr);
  owner.setWorkerHooks(&mockWorkerStart, &mockWorkerStop, &hooks);
  owner.setMode(EJitCompileMode::Async);
  ASSERT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  EXPECT_EQ(hooks.starts, 1);
  {
    EJitSharedTaskPool peer;
    peer.bind(state_.get());
    EJitCoreId::setCurrentForTest(1);
    ASSERT_EQ(peer.init(), EJitSharedTaskPool::InitResult::AttachedReady);
    EXPECT_FALSE(peer.isOwner());
    peer.ownerShutdown(); // non-owner: must be a no-op
  }
  EXPECT_EQ(hooks.stops, 0); // owner worker NOT stopped by the peer
  EXPECT_EQ(state_->initState.loadAcquire(),
            static_cast<uint32_t>(EJitSharedInitState::Ready));
  EXPECT_TRUE(owner.isOwner());
  owner.ownerShutdown();
  EXPECT_EQ(hooks.stops, 1);
}

// 七.11 — owner shutdown signals Stopping and JOINS the worker BEFORE returning
// the shared state to Uninitialized (so private ORC/driver teardown is safe).
TEST_F(SharedTaskPoolTest,
       OwnerShutdownStopsWorkerBeforePrivateContextDestruction) {
  StopObserver obs{state_.get()};
  EJitSharedTaskPool owner;
  EJitCoreId::setCurrentForTest(0);
  owner.bind(state_.get());
  owner.setCompiler(&mockCompile, nullptr);
  owner.setWorkerHooks(&startOkIgnoreCtx, &observingStop, &obs);
  owner.setMode(EJitCompileMode::Async);
  ASSERT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  owner.ownerShutdown();
  EXPECT_EQ(obs.calls, 1);
  // The worker stop (join) observed Stopping: the worker was told to stop
  // BEFORE the join, never after the state was already torn down.
  EXPECT_EQ(obs.stateAtStop,
            static_cast<uint32_t>(EJitSharedInitState::Stopping));
  EXPECT_EQ(state_->initState.loadAcquire(),
            static_cast<uint32_t>(EJitSharedInitState::Uninitialized));
  EXPECT_FALSE(owner.isOwner());
}

//===----------------------------------------------------------------------===//
// Round-3 review fixes (spec §11): registration fingerprint consistency.
//===----------------------------------------------------------------------===//

// 三 — a peer whose registration fingerprint matches the owner's attaches.
TEST_F(SharedTaskPoolTest, RegistrationFingerprintMatchAttaches) {
  EJitSharedTaskPool owner;
  EJitCoreId::setCurrentForTest(0);
  owner.bind(state_.get());
  owner.setCompiler(&mockCompile, nullptr);
  owner.setMode(EJitCompileMode::Async);
  owner.setRegistrationFingerprint(0xA1B2C3D4E5F60718ull);
  ASSERT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  EXPECT_EQ(state_->registrationFingerprint.loadAcquire(),
            0xA1B2C3D4E5F60718ull);

  EJitSharedTaskPool peer;
  peer.bind(state_.get());
  peer.setRegistrationFingerprint(0xA1B2C3D4E5F60718ull); // same mapping
  EJitCoreId::setCurrentForTest(1);
  EXPECT_EQ(peer.init(), EJitSharedTaskPool::InitResult::AttachedReady);
}

TEST_F(SharedTaskPoolTest, PreservedOwnerAcceptsPreservedPeer) {
  checkCompilePolicyAttach(true, true,
                           EJitSharedTaskPool::InitResult::AttachedReady);
}

TEST_F(SharedTaskPoolTest, OrdinaryOwnerAcceptsHashEnabledOrdinaryPeer) {
  checkCompilePolicyAttach(false, false,
                           EJitSharedTaskPool::InitResult::AttachedReady);
}

TEST_F(SharedTaskPoolTest, PreservedOwnerRejectsOrdinaryPeer) {
  checkCompilePolicyAttach(true, false,
                           EJitSharedTaskPool::InitResult::FingerprintMismatch);
}

TEST_F(SharedTaskPoolTest, OrdinaryOwnerRejectsPreservedPeer) {
  checkCompilePolicyAttach(false, true,
                           EJitSharedTaskPool::InitResult::FingerprintMismatch);
}

TEST_F(SharedTaskPoolTest, PeerInitCannotMixDsanCompilePolicy) {
  // The compile-policy fingerprint must encode enableDsan: a mixed boot
  // (plain-owner + DSAN peer, or the reverse) would otherwise attach and
  // the single worker compiles per the OWNER's mode — the DSAN peer silently
  // loses every check. Same-core init exclusivity cannot see this.
  using Result = EJitSharedTaskPool::InitResult;
  Config Plain, Dsan;
  Dsan.enableDsan = true;
  const auto Fingerprint = [](const Config &C) {
    return sharedCompilePolicyFingerprint(12, 34, C);
  };
  ASSERT_NE(Fingerprint(Plain), Fingerprint(Dsan));
  auto Boot = [&](const Config &Owner, const Config &Peer) {
    EJitCoreId::setCurrentForTest(0);
    EJitSharedTaskPool O;
    O.bind(state_.get());
    O.setCompiler(&mockCompile, nullptr);
    O.setMode(EJitCompileMode::Async);
    O.setRegistrationFingerprint(Fingerprint(Owner));
    EXPECT_EQ(O.init(), Result::BecameOwner);
    EJitCoreId::setCurrentForTest(1);
    EJitSharedTaskPool P;
    P.bind(state_.get());
    P.setCompiler(&mockCompile, nullptr);
    P.setMode(EJitCompileMode::Async);
    P.setRegistrationFingerprint(Fingerprint(Peer));
    const Result R = P.init();
    O.ownerShutdown();
    return R;
  };
  EXPECT_EQ(Boot(Plain, Dsan), Result::FingerprintMismatch);
  EXPECT_EQ(Boot(Dsan, Plain), Result::FingerprintMismatch);
  EXPECT_EQ(Boot(Dsan, Dsan), Result::AttachedReady);
}

TEST_F(SharedTaskPoolTest, PeerInitCannotChangeOwnerProfilePolicy) {
  using Result = EJitSharedTaskPool::InitResult;
  Config Baseline;
  Baseline.enableProfileAudit = false;
  Config Audit = Baseline, Online = Baseline;
  Audit.enableProfileAudit = true;
  Online.enablePgo = true;
  const auto Fingerprint = [](const Config &C) {
    return sharedCompilePolicyFingerprint(12, 34, C);
  };
  for (const Config *C : {&Baseline, &Audit, &Online}) {
    EJitCoreId::setCurrentForTest(0);
    EJitSharedTaskPool Owner;
    Owner.bind(state_.get());
    Owner.setCompiler(&mockCompile, nullptr);
    Owner.setMode(EJitCompileMode::Async);
    Owner.setRegistrationFingerprint(Fingerprint(*C));
    const bool Sampling = C->enablePgo || C->enableProfileAudit;
    Owner.setPgoEnabled(Sampling, 64, 2, 2);
    ASSERT_EQ(Owner.init(), Result::BecameOwner);
    const auto Epoch = state_->dispatchEpoch.loadAcquire();
    const auto Drains = state_->icacheDrainSeq.loadAcquire();
    const auto Interval = Owner.pgoSampleInterval();
    const auto Limit = state_->pgoMaxActiveFunctions.loadAcquire();
    for (const Config *P : {&Baseline, &Audit, &Online}) {
      EJitCoreId::setCurrentForTest(1);
      EJitSharedTaskPool Peer;
      Peer.bind(state_.get());
      Peer.setPgoEnabled(P->enablePgo || P->enableProfileAudit, 32, 1, 10);
      Peer.setRegistrationFingerprint(Fingerprint(*P));
      EXPECT_EQ(Peer.init(), P == C ? Result::AttachedReady
                                    : Result::FingerprintMismatch);
      Peer.ownerShutdown();
      EXPECT_EQ(Owner.isPgoEnabled(), Sampling);
      EXPECT_EQ(Owner.tier2Threshold(), Sampling ? 64u : 0u);
      EXPECT_EQ(Owner.pgoSampleInterval(), Interval);
      EXPECT_EQ(state_->pgoMaxActiveFunctions.loadAcquire(), Limit);
      EXPECT_EQ(state_->dispatchEpoch.loadAcquire(), Epoch);
      EXPECT_EQ(state_->icacheDrainSeq.loadAcquire(), Drains);
    }
    EJitCoreId::setCurrentForTest(0);
    Owner.ownerShutdown();
  }
}

// 三 — a peer whose registration fingerprint differs is cleanly rejected and
// must NOT submit requests against a mismatched mapping.
TEST_F(SharedTaskPoolTest, RegistrationFingerprintMismatchRejected) {
  EJitSharedTaskPool owner;
  EJitCoreId::setCurrentForTest(0);
  owner.bind(state_.get());
  owner.setCompiler(&mockCompile, nullptr);
  owner.setMode(EJitCompileMode::Async);
  owner.setRegistrationFingerprint(0x1111111111111111ull);
  ASSERT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);

  EJitSharedTaskPool peer;
  peer.bind(state_.get());
  peer.setRegistrationFingerprint(0x2222222222222222ull); // divergent mapping
  EJitCoreId::setCurrentForTest(2);
  EXPECT_EQ(peer.init(), EJitSharedTaskPool::InitResult::FingerprintMismatch);
  EXPECT_FALSE(peer.isOwner());
}

//===----------------------------------------------------------------------===//
// 4K per-core shared code execute-permission preparation.
//===----------------------------------------------------------------------===//

// 1/ Single-page function: the peer splits its pool ONCE and seals ONE page.
TEST_F(SharedTaskPoolTest, FourKPeerSplitsOnceSealsSinglePage) {
  FourKLog fourK;
  RangeCtx range; // codeStart 0x40000000, size 64 -> one 4K page
  EJitSharedTaskPool owner;
  bringUpOwner4K(owner, fourK, range);
  publish(owner, 1);

  EJitCoreId::setCurrentForTest(3);
  auto hit = owner.compileOrGet(1, nullptr, 0, codeFor(1));
  ASSERT_EQ(hit.status, EJitCompileOrGetStatus::CacheHit);
  EXPECT_EQ(hit.fnPtr, codeFor(1));
  checkAndReleaseHit(owner, hit);

  ASSERT_EQ(fourK.splits.size(), 1u);
  EXPECT_EQ(fourK.splits[0].first, range.poolBase);
  EXPECT_EQ(fourK.splits[0].second, 3u);
  ASSERT_EQ(fourK.seals.size(), 1u);
  EXPECT_EQ(fourK.seals[0].first, 0x40000000ull);
  EXPECT_EQ(fourK.seals[0].second, 3u);
}

// 2/3 Range spanning two pages with an unaligned start/end: seal BOTH pages.
TEST_F(SharedTaskPoolTest, FourKPeerSealsEveryCoveredPageUnaligned) {
  FourKLog fourK;
  RangeCtx range;
  range.codeStart = 0x40000F00ull; // unaligned, near the end of page 0
  range.codeSize = 0x200;          // crosses into page 1
  EJitSharedTaskPool owner;
  bringUpOwner4K(owner, fourK, range);
  publish(owner, 2);

  EJitCoreId::setCurrentForTest(5);
  auto hit = owner.compileOrGet(2, nullptr, 0, codeFor(2));
  ASSERT_EQ(hit.status, EJitCompileOrGetStatus::CacheHit);
  owner.releaseRead(hit.bucketIndex);

  ASSERT_EQ(fourK.seals.size(), 2u);
  EXPECT_EQ(fourK.seals[0].first, 0x40000000ull); // page-aligned down
  EXPECT_EQ(fourK.seals[1].first, 0x40001000ull); // page-aligned up
}

//===----------------------------------------------------------------------===//
// Cross-core runtime-writable (Online-PGO Tier-1) peer preparation (v9).
//
// A JIT function whose body writes runtime data (e.g. the Tier-1 __profc_
// counters) lives in the fixed RX .text.ejit code segment. A non-owner core
// must make those data pages writable (enable_rw) in its own translation
// context BEFORE executing, or the first counter atomicrmw faults. These tests
// drive that path with the enable_rw mock.
//===----------------------------------------------------------------------===//

// A peer's first touch of a Tier-1 entry enable_rw's the counter page(s) AND
// enable_ex's the code page(s), on that peer core, before the pointer is
// returned. enable_rw happens before the seal (RW data prepared first).
TEST_F(SharedTaskPoolTest, FourKPeerFirstTouchEnablesRwThenSeals) {
  FourKLog fourK;
  RangeCtx range; // code at 0x40000000 size 64 (page 0)
  range.writableCount = 1;
  range.writableAddr[0] = 0x40001000ull; // __profc_ page 1 (disjoint from code)
  range.writableSize[0] = 32;
  EJitSharedTaskPool owner;
  bringUpOwner4K(owner, fourK, range);
  publish(owner, 1);

  EJitCoreId::setCurrentForTest(3);
  auto hit = owner.compileOrGet(1, nullptr, 0, codeFor(1));
  ASSERT_EQ(hit.status, EJitCompileOrGetStatus::CacheHit);
  EXPECT_EQ(hit.fnPtr, codeFor(1));
  owner.releaseRead(hit.bucketIndex);

  // enable_rw ran on core 3 for the counter page, and the code page was sealed.
  ASSERT_EQ(fourK.rwPages.size(), 1u);
  EXPECT_EQ(fourK.rwPages[0].first, 0x40001000ull);
  EXPECT_EQ(fourK.rwPages[0].second, 3u);
  ASSERT_EQ(fourK.seals.size(), 1u);
  EXPECT_EQ(fourK.seals[0].first, 0x40000000ull);
  EXPECT_EQ(fourK.seals[0].second, 3u);
  // The peer's executable+writable ready bit is set (memoized).
  EJitSharedCacheSlot *slot = findReadySlot(1);
  ASSERT_NE(slot, nullptr);
  EXPECT_NE(slot->executableCoreMask.loadRelaxed() & (uint64_t{1} << 3), 0u);
}

// A writable range spanning an unaligned start/end enable_rw's every covered
// 4K page, and none of them is a code page.
TEST_F(SharedTaskPoolTest, FourKPeerEnablesRwEveryCounterPage) {
  FourKLog fourK;
  RangeCtx range;
  range.writableCount = 1;
  range.writableAddr[0] = 0x40002F00ull; // unaligned, near end of page 2
  range.writableSize[0] = 0x200;         // crosses into page 3
  EJitSharedTaskPool owner;
  bringUpOwner4K(owner, fourK, range);
  publish(owner, 1);

  EJitCoreId::setCurrentForTest(4);
  auto hit = owner.compileOrGet(1, nullptr, 0, codeFor(1));
  ASSERT_EQ(hit.status, EJitCompileOrGetStatus::CacheHit);
  owner.releaseRead(hit.bucketIndex);

  ASSERT_EQ(fourK.rwPages.size(), 2u);
  EXPECT_EQ(fourK.rwPages[0].first, 0x40002000ull);
  EXPECT_EQ(fourK.rwPages[1].first, 0x40003000ull);
}

// A repeated hit on the SAME peer core (after the first-touch prepared it) does
// NO enable_rw / enable_ex callback: the per-core ready bit is memoized, so the
// cache-hit path adds no permission traffic.
TEST_F(SharedTaskPoolTest, FourKRepeatedPeerHitNoRwCallback) {
  FourKLog fourK;
  RangeCtx range;
  range.writableCount = 1;
  range.writableAddr[0] = 0x40001000ull;
  range.writableSize[0] = 16;
  EJitSharedTaskPool owner;
  bringUpOwner4K(owner, fourK, range);
  publish(owner, 1);

  EJitCoreId::setCurrentForTest(3);
  auto h1 = owner.compileOrGet(1, nullptr, 0, codeFor(1));
  ASSERT_EQ(h1.status, EJitCompileOrGetStatus::CacheHit);
  owner.releaseRead(h1.bucketIndex);
  auto h2 = owner.compileOrGet(1, nullptr, 0, codeFor(1));
  ASSERT_EQ(h2.status, EJitCompileOrGetStatus::CacheHit);
  owner.releaseRead(h2.bucketIndex);

  EXPECT_EQ(fourK.rwPages.size(), 1u); // not repeated on the second hit
  EXPECT_EQ(fourK.seals.size(), 1u);
}

// enable_rw failure on a peer: NO fnPtr is handed back, NO code page is sealed
// (enable_rw runs first), and the peer's ready bit stays clear so a later hit
// re-attempts rather than executing un-prepared code.
TEST_F(SharedTaskPoolTest, FourKPeerEnableRwFailureNoFnPtrNoMask) {
  FourKLog fourK;
  fourK.failRwAtIndex = 0; // fail the first enable_rw
  RangeCtx range;
  range.writableCount = 1;
  range.writableAddr[0] = 0x40001000ull;
  range.writableSize[0] = 16;
  EJitSharedTaskPool owner;
  bringUpOwner4K(owner, fourK, range);
  publish(owner, 1);

  EJitCoreId::setCurrentForTest(3);
  void *fallback = reinterpret_cast<void *>(0xFEEDull);
  auto r = owner.compileOrGet(1, nullptr, 0, fallback);
  EXPECT_TRUE(r.readyButNotShareable);
  EXPECT_EQ(r.fnPtr, fallback);        // clean fallback, never the shared ptr
  EXPECT_EQ(fourK.rwPages.size(), 1u); // attempted once
  EXPECT_TRUE(fourK.seals.empty());    // never reached the code seal
  EJitSharedCacheSlot *slot = findReadySlot(1);
  ASSERT_NE(slot, nullptr);
  EXPECT_EQ(slot->executableCoreMask.loadRelaxed() & (uint64_t{1} << 3), 0u);
}

// A non-PGO / Tier-2 entry carries NO writable ranges: the peer seals code
// pages but makes no enable_rw call (nothing to prepare).
TEST_F(SharedTaskPoolTest, FourKPeerNoWritableDataSkipsRw) {
  FourKLog fourK;
  RangeCtx range; // writableCount defaults to 0
  EJitSharedTaskPool owner;
  bringUpOwner4K(owner, fourK, range);
  publish(owner, 1);

  EJitCoreId::setCurrentForTest(3);
  auto hit = owner.compileOrGet(1, nullptr, 0, codeFor(1));
  ASSERT_EQ(hit.status, EJitCompileOrGetStatus::CacheHit);
  owner.releaseRead(hit.bucketIndex);

  EXPECT_TRUE(
      fourK.rwPages.empty());        // no runtime-writable data -> no enable_rw
  EXPECT_EQ(fourK.seals.size(), 1u); // code still sealed
}

// W^X guard: a writable range that shares a 4K page with the executable extent
// is refused (never enable_rw'd), so a peer never makes a code page writable.
TEST_F(SharedTaskPoolTest, FourKPeerRejectsWritableOverlappingCode) {
  FourKLog fourK;
  RangeCtx range; // code at 0x40000000 size 64
  range.writableCount = 1;
  range.writableAddr[0] = 0x40000040ull; // SAME page as the code -> illegal
  range.writableSize[0] = 16;
  EJitSharedTaskPool owner;
  bringUpOwner4K(owner, fourK, range);
  publish(owner, 1);

  EJitCoreId::setCurrentForTest(3);
  void *fallback = reinterpret_cast<void *>(0xFEEDull);
  auto r = owner.compileOrGet(1, nullptr, 0, fallback);
  EXPECT_TRUE(r.readyButNotShareable);
  EXPECT_EQ(r.fnPtr, fallback);
  EXPECT_TRUE(fourK.rwPages.empty()); // refused before any enable_rw
  EXPECT_TRUE(fourK.seals.empty());   // and before any seal
  EJitSharedCacheSlot *slot = findReadySlot(1);
  ASSERT_NE(slot, nullptr);
  EXPECT_EQ(slot->executableCoreMask.loadRelaxed() & (uint64_t{1} << 3), 0u);
}

// A writable range that lies outside the code's pool is rejected (a peer only
// splits/prepares within the pool it knows).
TEST_F(SharedTaskPoolTest, FourKPeerRejectsWritableOutOfPool) {
  FourKLog fourK;
  RangeCtx range; // pool [0x40000000, 0x40200000)
  range.writableCount = 1;
  range.writableAddr[0] = 0x50000000ull; // outside the pool
  range.writableSize[0] = 16;
  EJitSharedTaskPool owner;
  bringUpOwner4K(owner, fourK, range);
  publish(owner, 1);

  EJitCoreId::setCurrentForTest(3);
  void *fallback = reinterpret_cast<void *>(0xFEEDull);
  auto r = owner.compileOrGet(1, nullptr, 0, fallback);
  EXPECT_TRUE(r.readyButNotShareable);
  EXPECT_TRUE(fourK.rwPages.empty());
  EXPECT_TRUE(fourK.seals.empty());
}

// Two peer cores each independently enable_rw the counter page in their OWN
// translation context (execute permission and write permission are per-core).
TEST_F(SharedTaskPoolTest, FourKTwoPeerCoresEachEnableRw) {
  FourKLog fourK;
  RangeCtx range;
  range.writableCount = 1;
  range.writableAddr[0] = 0x40001000ull;
  range.writableSize[0] = 16;
  EJitSharedTaskPool owner;
  bringUpOwner4K(owner, fourK, range);
  publish(owner, 1);

  EJitCoreId::setCurrentForTest(3);
  auto h3 = owner.compileOrGet(1, nullptr, 0, codeFor(1));
  ASSERT_EQ(h3.status, EJitCompileOrGetStatus::CacheHit);
  owner.releaseRead(h3.bucketIndex);
  EJitCoreId::setCurrentForTest(4);
  auto h4 = owner.compileOrGet(1, nullptr, 0, codeFor(1));
  ASSERT_EQ(h4.status, EJitCompileOrGetStatus::CacheHit);
  owner.releaseRead(h4.bucketIndex);

  ASSERT_EQ(fourK.rwPages.size(), 2u);
  EXPECT_EQ(fourK.rwPages[0].second, 3u);
  EXPECT_EQ(fourK.rwPages[1].second, 4u);
}

// An over-bound writable count on a slot (should never occur: the owner rejects
// an over-bound allocation before publish) is a clean fallback, never a
// truncated/partial enable_rw.
TEST_F(SharedTaskPoolTest, FourKPeerRejectsOverflowWritableCount) {
  FourKLog fourK;
  RangeCtx range;
  EJitSharedTaskPool owner;
  bringUpOwner4K(owner, fourK, range);
  publish(owner, 1);

  // Corrupt the slot to claim more writable ranges than the fixed bound.
  EJitSharedCacheSlot *slot = findReadySlot(1);
  ASSERT_NE(slot, nullptr);
  slot->writableCount = kEJitSharedMaxWritableRanges + 1;

  EJitCoreId::setCurrentForTest(3);
  void *fallback = reinterpret_cast<void *>(0xFEEDull);
  auto r = owner.compileOrGet(1, nullptr, 0, fallback);
  EXPECT_TRUE(r.readyButNotShareable);
  EXPECT_TRUE(fourK.rwPages.empty()); // never partially prepared
  EXPECT_TRUE(fourK.seals.empty());
}

// The owner core itself already made its counter pages RW at compile time, so a
// hit on the owner core performs NO peer enable_rw / seal callback.
TEST_F(SharedTaskPoolTest, FourKOwnerHitDoesNotEnableRw) {
  FourKLog fourK;
  RangeCtx range;
  range.writableCount = 1;
  range.writableAddr[0] = 0x40001000ull;
  range.writableSize[0] = 16;
  EJitSharedTaskPool owner;
  bringUpOwner4K(owner, fourK, range);
  publish(owner, 1);

  EJitCoreId::setCurrentForTest(0); // owner core
  auto hit = owner.compileOrGet(1, nullptr, 0, codeFor(1));
  ASSERT_EQ(hit.status, EJitCompileOrGetStatus::CacheHit);
  owner.releaseRead(hit.bucketIndex);

  EXPECT_TRUE(fourK.rwPages.empty());
  EXPECT_TRUE(fourK.seals.empty());
}

// A DYNAMIC RW pool (requiresPeerEnableRw=0) that still carries writable
// metadata: a peer seals the code pages but makes NO enable_rw call, and
// succeeds even though the writable ranges are present (they are diagnostic
// only — the pool memory is already RW). This is the dynamic-pool + 4K + shared
// pointers configuration that must NOT be forced to fall back.
TEST_F(SharedTaskPoolTest, FourKDynamicPoolWritableRangesNoEnableRw) {
  FourKLog fourK;
  RangeCtx range;
  range.writableCount = 1;
  range.writableAddr[0] = 0x40001000ull;
  range.writableSize[0] = 32;
  range.requiresPeerEnableRw = 0; // dynamic pool: already RW
  EJitSharedTaskPool owner;
  bringUpOwner4K(owner, fourK, range);
  publish(owner, 1);

  EJitCoreId::setCurrentForTest(3);
  auto hit = owner.compileOrGet(1, nullptr, 0, codeFor(1));
  ASSERT_EQ(hit.status, EJitCompileOrGetStatus::CacheHit);
  EXPECT_EQ(hit.fnPtr, codeFor(1));
  owner.releaseRead(hit.bucketIndex);

  EXPECT_TRUE(fourK.rwPages.empty()); // dynamic pool -> no enable_rw
  ASSERT_EQ(fourK.seals.size(), 1u);  // code still sealed per-core
  EXPECT_EQ(fourK.seals[0].second, 3u);
  EJitSharedCacheSlot *slot = findReadySlot(1);
  ASSERT_NE(slot, nullptr);
  EXPECT_EQ(slot->requiresPeerEnableRw, 0u);
  EXPECT_NE(slot->executableCoreMask.loadRelaxed() & (uint64_t{1} << 3), 0u);
}

// A fixed RX pool (requiresPeerEnableRw=1) with writable ranges but NO
// enable_rw callback wired: clean fallback (no fnPtr, no seal, no core bit).
TEST_F(SharedTaskPoolTest, FourKFixedPoolMissingEnableRwCallbackFallsBack) {
  FourKLog fourK;
  RangeCtx range;
  range.writableCount = 1;
  range.writableAddr[0] = 0x40001000ull;
  range.writableSize[0] = 16;
  range.requiresPeerEnableRw = 1;
  // Bring up WITHOUT an enable_rw callback (mimic a build/config that forgot
  // it).
  EJitCoreId::setCurrentForTest(0);
  EJitSharedTaskPool owner;
  owner.bind(state_.get());
  owner.setCompiler(&mockCompile, nullptr);
  owner.setMode(EJitCompileMode::Async);
  owner.setCodeSharingEnabled(true);
  owner.setSealMode(true);
  owner.setCodeRangeProvider(&mockCodeRange, &range);
  owner.setSplitPoolCallback(&mockSplitPool, &fourK);
  owner.setSealPageCallback(&mockSealPage, &fourK);
  // NOTE: setEnableRwPageCallback intentionally NOT called.
  ASSERT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  publish(owner, 1);

  EJitCoreId::setCurrentForTest(3);
  void *fallback = reinterpret_cast<void *>(0xFEEDull);
  auto r = owner.compileOrGet(1, nullptr, 0, fallback);
  EXPECT_TRUE(r.readyButNotShareable);
  EXPECT_EQ(r.fnPtr, fallback);
  EXPECT_TRUE(fourK.rwPages.empty());
  EXPECT_TRUE(fourK.seals.empty()); // enable_rw needed first -> never sealed
  EJitSharedCacheSlot *slot = findReadySlot(1);
  ASSERT_NE(slot, nullptr);
  EXPECT_EQ(slot->executableCoreMask.loadRelaxed() & (uint64_t{1} << 3), 0u);
}

// An over-bound writableCount from the code-range provider must make the owner
// REJECT the publish entirely: no slot goes Ready, no fnPtr is shared, so a
// peer (and even the owner) cleanly misses instead of running under-prepared
// code. This is the end-to-end guard for the "never degrade to writableCount=0
// and publish anyway" rule.
TEST_F(SharedTaskPoolTest, FourKOverflowWritableRejectsPublish) {
  FourKLog fourK;
  RangeCtx range;
  range.writableCount = kEJitSharedMaxWritableRanges + 1; // over-bound
  range.requiresPeerEnableRw = 1;
  EJitSharedTaskPool owner;
  bringUpOwner4K(owner, fourK, range);

  // Owner compile + attempted publish: the publish is rejected, so no Ready
  // slot.
  EJitCoreId::setCurrentForTest(0);
  ASSERT_EQ(owner.compileOrGet(1, nullptr, 0, codeFor(1)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  owner.pollOne(); // runs the compile + rejected publish

  EXPECT_EQ(findReadySlot(1), nullptr); // nothing published

  // A peer lookup finds no Ready slot -> clean miss/fallback, no fnPtr shared.
  EJitCoreId::setCurrentForTest(3);
  void *fallback = reinterpret_cast<void *>(0xFEEDull);
  auto r = owner.compileOrGet(1, nullptr, 0, fallback);
  EXPECT_NE(r.status, EJitCompileOrGetStatus::CacheHit);
  EXPECT_TRUE(fourK.rwPages.empty());
}

// 4/ Repeated hit on the SAME core does NOT re-split or re-seal (memoized).
TEST_F(SharedTaskPoolTest, FourKSameCoreRepeatHitNoRework) {
  FourKLog fourK;
  RangeCtx range;
  EJitSharedTaskPool owner;
  bringUpOwner4K(owner, fourK, range);
  publish(owner, 1);

  EJitCoreId::setCurrentForTest(3);
  auto h1 = owner.compileOrGet(1, nullptr, 0, codeFor(1));
  ASSERT_EQ(h1.status, EJitCompileOrGetStatus::CacheHit);
  owner.releaseRead(h1.bucketIndex);
  auto h2 = owner.compileOrGet(1, nullptr, 0, codeFor(1));
  ASSERT_EQ(h2.status, EJitCompileOrGetStatus::CacheHit);
  owner.releaseRead(h2.bucketIndex);

  EXPECT_EQ(fourK.splits.size(), 1u); // not repeated
  EXPECT_EQ(fourK.seals.size(), 1u);  // not repeated
}

// 5/ A second function in the SAME pool: no re-split, but seals its OWN pages.
TEST_F(SharedTaskPoolTest, FourKSecondFuncSamePoolNoResplit) {
  FourKLog fourK;
  RangeCtx range;
  range.codeStart = 0x40000000ull; // func 1 -> page 0
  EJitSharedTaskPool owner;
  bringUpOwner4K(owner, fourK, range);
  publish(owner, 1);
  range.codeStart = 0x40010000ull; // func 2 -> a different page, SAME pool
  publish(owner, 2);

  EJitCoreId::setCurrentForTest(3);
  auto h1 = owner.compileOrGet(1, nullptr, 0, codeFor(1));
  ASSERT_EQ(h1.status, EJitCompileOrGetStatus::CacheHit);
  owner.releaseRead(h1.bucketIndex);
  auto h2 = owner.compileOrGet(2, nullptr, 0, codeFor(2));
  ASSERT_EQ(h2.status, EJitCompileOrGetStatus::CacheHit);
  owner.releaseRead(h2.bucketIndex);

  EXPECT_EQ(fourK.splits.size(), 1u); // split once for the shared pool
  ASSERT_EQ(fourK.seals.size(), 2u);  // but each func sealed its own page
  EXPECT_EQ(fourK.seals[0].first, 0x40000000ull);
  EXPECT_EQ(fourK.seals[1].first, 0x40010000ull);
}

// 6/ Two peer cores each split + seal in their own translation context.
TEST_F(SharedTaskPoolTest, FourKTwoPeerCoresEachPrepare) {
  FourKLog fourK;
  RangeCtx range;
  EJitSharedTaskPool owner;
  bringUpOwner4K(owner, fourK, range);
  publish(owner, 1);

  EJitCoreId::setCurrentForTest(3);
  auto h3 = owner.compileOrGet(1, nullptr, 0, codeFor(1));
  ASSERT_EQ(h3.status, EJitCompileOrGetStatus::CacheHit);
  owner.releaseRead(h3.bucketIndex);
  EJitCoreId::setCurrentForTest(4);
  auto h4 = owner.compileOrGet(1, nullptr, 0, codeFor(1));
  ASSERT_EQ(h4.status, EJitCompileOrGetStatus::CacheHit);
  owner.releaseRead(h4.bucketIndex);

  ASSERT_EQ(fourK.splits.size(), 2u);
  EXPECT_EQ(fourK.splits[0].second, 3u);
  EXPECT_EQ(fourK.splits[1].second, 4u);
  ASSERT_EQ(fourK.seals.size(), 2u);
  EXPECT_EQ(fourK.seals[0].second, 3u);
  EXPECT_EQ(fourK.seals[1].second, 4u);
}

// 7/ The owner never runs peer preparation (it sealed the code itself).
TEST_F(SharedTaskPoolTest, FourKOwnerDoesNotPeerPrepare) {
  FourKLog fourK;
  RangeCtx range;
  EJitSharedTaskPool owner;
  bringUpOwner4K(owner, fourK, range);
  publish(owner, 1);

  EJitCoreId::setCurrentForTest(0); // owner
  auto hit = owner.compileOrGet(1, nullptr, 0, codeFor(1));
  ASSERT_EQ(hit.status, EJitCompileOrGetStatus::CacheHit);
  owner.releaseRead(hit.bucketIndex);
  EXPECT_TRUE(fourK.splits.empty());
  EXPECT_TRUE(fourK.seals.empty());
}

// 8/ Split failure: clean fallback, NO ready bit, NO seal; a later retry can
// succeed once the platform recovers.
TEST_F(SharedTaskPoolTest, FourKSplitFailureFallsBackAndRetries) {
  FourKLog fourK;
  fourK.splitOk = false;
  RangeCtx range;
  EJitSharedTaskPool owner;
  bringUpOwner4K(owner, fourK, range);
  publish(owner, 1);

  EJitCoreId::setCurrentForTest(3);
  auto miss = owner.compileOrGet(1, nullptr, 0, codeFor(1));
  EXPECT_EQ(miss.status, EJitCompileOrGetStatus::OffMode);
  EXPECT_TRUE(miss.readyButNotShareable);
  EXPECT_FALSE(miss.hasReadToken);
  EXPECT_TRUE(fourK.seals.empty()); // never sealed after a failed split
  EXPECT_EQ(state_->counters.executePrepareFailed.loadAcquire(), 1u);
  // The per-core split-done bit must NOT be set, so a retry re-attempts.
  fourK.splitOk = true;
  auto hit = owner.compileOrGet(1, nullptr, 0, codeFor(1));
  ASSERT_EQ(hit.status, EJitCompileOrGetStatus::CacheHit);
  owner.releaseRead(hit.bucketIndex);
  EXPECT_EQ(fourK.splits.size(), 2u); // re-attempted
  EXPECT_EQ(fourK.seals.size(), 1u);
}

// 9/ A mid-range seal failure: clean fallback, the slot is NOT marked ready for
// this core (the next hit re-prepares).
TEST_F(SharedTaskPoolTest, FourKMidSealFailureFallsBack) {
  FourKLog fourK;
  fourK.failSealAtIndex = 1; // first page seals, second fails
  RangeCtx range;
  range.codeStart = 0x40000F00ull;
  range.codeSize = 0x200; // two pages
  EJitSharedTaskPool owner;
  bringUpOwner4K(owner, fourK, range);
  publish(owner, 1);

  EJitCoreId::setCurrentForTest(3);
  auto miss = owner.compileOrGet(1, nullptr, 0, codeFor(1));
  EXPECT_EQ(miss.status, EJitCompileOrGetStatus::OffMode);
  EXPECT_TRUE(miss.readyButNotShareable);
  EXPECT_EQ(fourK.seals.size(), 2u); // attempted both, second failed
  EXPECT_EQ(state_->counters.executePrepareFailed.loadAcquire(), 1u);
  // Not memoized: a retry (now succeeding) re-seals.
  fourK.failSealAtIndex = -1;
  auto hit = owner.compileOrGet(1, nullptr, 0, codeFor(1));
  ASSERT_EQ(hit.status, EJitCompileOrGetStatus::CacheHit);
  owner.releaseRead(hit.bucketIndex);
}

// 10/ Missing / zero-size / overflowing range: clean fallback, no platform
// call.
TEST_F(SharedTaskPoolTest, FourKMissingRangeFallsBack) {
  FourKLog fourK;
  RangeCtx range;
  range.provide = false; // owner publishes NO range (codeSize stays 0)
  EJitSharedTaskPool owner;
  bringUpOwner4K(owner, fourK, range);
  publish(owner, 1);
  // Slot carries no range metadata.
  EJitSharedCacheSlot *slot = findReadySlot(1);
  ASSERT_NE(slot, nullptr);
  EXPECT_EQ(slot->codeSize, 0ull);

  EJitCoreId::setCurrentForTest(3);
  auto miss = owner.compileOrGet(1, nullptr, 0, codeFor(1));
  EXPECT_EQ(miss.status, EJitCompileOrGetStatus::OffMode);
  EXPECT_TRUE(miss.readyButNotShareable);
  EXPECT_TRUE(fourK.splits.empty());
  EXPECT_TRUE(fourK.seals.empty());
}

// 10b/ A range whose code lies outside its pool is rejected (no seal).
TEST_F(SharedTaskPoolTest, FourKOutOfPoolRangeRejected) {
  FourKLog fourK;
  RangeCtx range;
  range.codeStart = 0x40000000ull;
  range.codeSize = 0x300000ull; // 3 MiB > 2 MiB pool: code escapes the pool
  EJitSharedTaskPool owner;
  bringUpOwner4K(owner, fourK, range);
  publish(owner, 1);

  EJitCoreId::setCurrentForTest(3);
  auto miss = owner.compileOrGet(1, nullptr, 0, codeFor(1));
  EXPECT_EQ(miss.status, EJitCompileOrGetStatus::OffMode);
  EXPECT_TRUE(miss.readyButNotShareable);
  EXPECT_TRUE(fourK.seals.empty());
}

// 11/ Pool-readiness table full: a peer hitting an untracked pool cleanly falls
// back rather than overflow the fixed table.
TEST_F(SharedTaskPoolTest, FourKPoolTableFullFallsBack) {
  FourKLog fourK;
  RangeCtx range;
  EJitSharedTaskPool owner;
  bringUpOwner4K(owner, fourK, range);
  // Publish kEJitSharedPoolSlots + 1 functions, each in a DISTINCT 2MiB pool.
  const uint32_t N = kEJitSharedPoolSlots + 1;
  for (uint32_t f = 0; f < N; ++f) {
    range.poolBase = 0x40000000ull + static_cast<uint64_t>(f) * 0x200000ull;
    range.codeStart = range.poolBase;
    range.codeSize = 64;
    publish(owner, f);
  }
  // A single peer core touches every pool; the table holds only
  // kEJitSharedPoolSlots, so exactly one distinct pool cannot be tracked and
  // that hit cleanly falls back.
  EJitCoreId::setCurrentForTest(3);
  uint32_t fallbacks = 0, hits = 0;
  for (uint32_t f = 0; f < N; ++f) {
    auto r = owner.compileOrGet(f, nullptr, 0, codeFor(f));
    if (r.status == EJitCompileOrGetStatus::CacheHit) {
      ++hits;
      owner.releaseRead(r.bucketIndex);
    } else {
      EXPECT_EQ(r.status, EJitCompileOrGetStatus::OffMode);
      EXPECT_TRUE(r.readyButNotShareable);
      ++fallbacks;
    }
  }
  EXPECT_EQ(hits, kEJitSharedPoolSlots);
  EXPECT_EQ(fallbacks, 1u);
}

// 12/ Core id beyond the 64-bit memo width: no UB, and (documented) the split +
// seal re-run on every hit since the per-core bit cannot be recorded.
TEST_F(SharedTaskPoolTest, FourKOutOfRangeCoreRePreparesEachHit) {
  FourKLog fourK;
  RangeCtx range;
  EJitSharedTaskPool owner;
  bringUpOwner4K(owner, fourK, range);
  publish(owner, 1);

  EJitCoreId::setCurrentForTest(100); // >= kEJitSharedMaxMemoCores
  auto h1 = owner.compileOrGet(1, nullptr, 0, codeFor(1));
  ASSERT_EQ(h1.status, EJitCompileOrGetStatus::CacheHit);
  EXPECT_EQ(h1.fnPtr, codeFor(1));
  owner.releaseRead(h1.bucketIndex);
  auto h2 = owner.compileOrGet(1, nullptr, 0, codeFor(1));
  ASSERT_EQ(h2.status, EJitCompileOrGetStatus::CacheHit);
  owner.releaseRead(h2.bucketIndex);
  EXPECT_EQ(fourK.splits.size(), 2u); // re-prepared (no memoization)
  EXPECT_EQ(fourK.seals.size(), 2u);
}

// 13/ Slot replaced (fnPtr changed) DURING preparation: the prepared pointer is
// re-validated and the now-stale pointer is NOT returned.
TEST_F(SharedTaskPoolTest, FourKSlotReplacedDuringPrepareNotReturned) {
  static EJitSharedCacheSlot *gSlot = nullptr;
  FourKLog fourK;
  RangeCtx range;
  EJitSharedTaskPool owner;
  bringUpOwner4K(owner, fourK, range);
  publish(owner, 1);
  gSlot = findReadySlot(1);
  ASSERT_NE(gSlot, nullptr);
  // During the (only) seal call — after the bucket read lock was released —
  // overwrite the slot's fnPtr to model a concurrent same-generation republish.
  fourK.raceAtSealIndex = 0;
  fourK.raceCtx = nullptr;
  fourK.raceHook = [](void *) {
    gSlot->fnPtr.storeRelease(
        reinterpret_cast<uintptr_t>(reinterpret_cast<void *>(0xBADC0DEull)));
  };

  EJitCoreId::setCurrentForTest(3);
  auto r = owner.compileOrGet(1, nullptr, 0, codeFor(1));
  EXPECT_EQ(r.status, EJitCompileOrGetStatus::OffMode);
  EXPECT_TRUE(r.readyButNotShareable);
  EXPECT_FALSE(r.hasReadToken);
}

// 14/ Generation changed DURING preparation: the prepared pointer is discarded.
TEST_F(SharedTaskPoolTest, FourKGenerationChangeDuringPrepareNotReturned) {
  static EJitSharedTaskPoolState *gState = nullptr;
  FourKLog fourK;
  RangeCtx range;
  EJitSharedTaskPool owner;
  bringUpOwner4K(owner, fourK, range);
  publish(owner, 1);
  gState = state_.get();
  fourK.raceAtSealIndex = 0;
  fourK.raceHook = [](void *) {
    gState->generation.storeRelease(gState->generation.loadAcquire() + 1);
  };

  EJitCoreId::setCurrentForTest(3);
  auto r = owner.compileOrGet(1, nullptr, 0, codeFor(1));
  EXPECT_EQ(r.status, EJitCompileOrGetStatus::OffMode);
  EXPECT_TRUE(r.readyButNotShareable);
}

// Shared ABI layout: the slot carries the executable range as fixed-width,
// naturally-aligned scalars (read back by value — endian-safe), the pool-split
// table is POD, dump state contains metadata only, and each bucket carries the
// NO_RECLAIM seqlock publishSeq word.
TEST_F(SharedTaskPoolTest, FourKAbiVersionAndRangeFieldSemantics) {
  // v8 added icacheDrainSeq / icacheDrainsInFlight; v9 added the icache gates
  // that must be shared rather than per-facade (icachePerCorePrepare,
  // icacheReleasersWired), the icacheArmed drain-skip flag, and the shared
  // one-shot diagnostic mask. Bump this deliberately: the blob is mapped at one
  // address by every core, so a layout change that slips through unversioned is
  // a silent cross-core corruption.
  // v10-v13 add PGO controls, writable ranges, staged admission, and audit
  // requests; v14 introduced bound-pointer transport, and v15 adds
  // per-version post-publish reuse tracking; v16 adds near/far placement.
  // v17 adds explicit batch publish state.
  // v18 replaced the inline bound-pointer payload with borrowed descriptors;
  // v19 adds non-reusable request attempts and exact dedup claims; v20 binds
  // each published cache slot to the exact originating attempt; v21 records the
  // observed real Tier-1 dispatch boundary (count/limit/quotaEnd) in the slot
  // and carries it through the Tier-2 request; v22 adds the per-bucket
  // observationLock that serializes the observed admission commit with every
  // publish/cancel/reset of the same bucket's observation identity. The v22
  // word lives in the bucket header padding, so the blob size and every slot
  // offset stay unchanged.
  // v32 adds exact candidate-budget rejection accounting to the shared blob.
  // v33 binds the per-slot T1 sampling phase across all producer cores.
  EXPECT_EQ(kEJitSharedAbiVersion, 33u);
  EXPECT_EQ(offsetof(EJitSharedCacheBucket, observationLock), 12u);
  EXPECT_EQ(offsetof(EJitSharedCacheBucket, slots), 16u);
  EXPECT_TRUE(std::is_standard_layout<EJitSharedPoolSplit>::value);
  EXPECT_TRUE(std::is_trivially_destructible<EJitSharedPoolSplit>::value);
  EXPECT_TRUE(
      std::is_trivially_default_constructible<EJitSharedPoolSplit>::value);
  EXPECT_TRUE(std::is_standard_layout<EJitSharedWritableRange>::value);
  EXPECT_TRUE(
      std::is_trivially_default_constructible<EJitSharedWritableRange>::value);

  FourKLog fourK;
  RangeCtx range;
  range.codeStart = 0x40012340ull;
  range.codeSize = 0x456;
  range.poolBase = 0x40000000ull;
  range.poolSize = 0x200000ull;
  range.poolId = 7;
  range.writableCount = 1;
  range.writableAddr[0] = 0x40080000ull;
  range.writableSize[0] = 0x40;
  EJitSharedTaskPool owner;
  bringUpOwner4K(owner, fourK, range);
  EXPECT_EQ(state_->abiVersion, kEJitSharedAbiVersion);
  publish(owner, 1);

  EJitSharedCacheSlot *slot = findReadySlot(1);
  ASSERT_NE(slot, nullptr);
  EXPECT_EQ(slot->codeStart, 0x40012340ull);
  EXPECT_EQ(slot->codeSize, 0x456ull);
  EXPECT_EQ(slot->poolBase, 0x40000000ull);
  EXPECT_EQ(slot->poolSize, 0x200000ull);
  EXPECT_EQ(slot->poolId, 7u);
  EXPECT_EQ(slot->poolKind, static_cast<uint32_t>(EJitCodePoolKind::Near));
  // Runtime-writable ranges (v9): published verbatim from the code-range info.
  EXPECT_EQ(slot->writableCount, 1u);
  EXPECT_EQ(slot->requiresPeerEnableRw, 1u); // RangeCtx default: fixed RX pool
  EXPECT_EQ(slot->writableRanges[0].addr, 0x40080000ull);
  EXPECT_EQ(slot->writableRanges[0].size, 0x40ull);
  // PGO fields: zero on a Baseline publish (PGO off).
  EXPECT_EQ(slot->hitCount.loadRelaxed(), 0u);
}

TEST_F(SharedTaskPoolTest, DumpStateHoldsOnlySmallMetadata) {
  EXPECT_TRUE(std::is_standard_layout<EJitSharedDumpState>::value);
  EXPECT_TRUE(std::is_trivially_destructible<EJitSharedDumpState>::value);
  EXPECT_LE(sizeof(EJitSharedDumpState), 2u * kEJitSharedDumpNameBytes + 256u);
}

TEST_F(SharedTaskPoolTest, DumpMetadataClearedOnInit) {
  state_->dump.filterEnabled.storeRelaxed(1);
  state_->dump.hasDump.storeRelaxed(1);
  state_->dump.status.storeRelaxed(4);
  state_->dump.filterLen = 4;
  state_->dump.resultNameLen = 4;
  state_->dump.irSize = 123;
  state_->dump.asmSize = 456;
  state_->dump.keyHi = 0x12;
  state_->dump.keyLo = 0x34;
  state_->dump.workerCore = 7;
  state_->dump.filterName[0] = 'f';
  state_->dump.resultName[0] = 'g';
  EJitSharedTaskPool owner;
  bringUpOwner(owner);

  EXPECT_EQ(state_->dump.filterEnabled.loadRelaxed(), 0u);
  EXPECT_EQ(state_->dump.hasDump.loadRelaxed(), 0u);
  EXPECT_EQ(state_->dump.status.loadRelaxed(), 0u);
  EXPECT_EQ(state_->dump.filterLen, 0u);
  EXPECT_EQ(state_->dump.resultNameLen, 0u);
  EXPECT_EQ(state_->dump.irSize, 0u);
  EXPECT_EQ(state_->dump.asmSize, 0u);
  EXPECT_EQ(state_->dump.keyHi, 0u);
  EXPECT_EQ(state_->dump.keyLo, 0u);
  EXPECT_EQ(state_->dump.workerCore, kEJitInvalidCoreId);
  EXPECT_EQ(state_->dump.filterName[0], 0);
  EXPECT_EQ(state_->dump.resultName[0], 0);
}

// 18/ Code-sharing OFF in 4K mode: a non-owner cleanly rejects and triggers NO
// platform split/seal call at all.
// Same compile-time OFF contract as CodeSharingOffRejectsPeerWithoutReenqueue:
// with EJIT_SRE_SHARED_CODE_POINTERS defined the peer path is always open, so
// this only runs in a capability-OFF build.
#ifndef EJIT_SRE_SHARED_CODE_POINTERS
TEST_F(SharedTaskPoolTest, FourKCodeSharingOffMakesNoPlatformCall) {
  FourKLog fourK;
  RangeCtx range;
  EJitSharedTaskPool owner;
  EJitCoreId::setCurrentForTest(0);
  owner.bind(state_.get());
  owner.setCompiler(&mockCompile, nullptr);
  owner.setMode(EJitCompileMode::Async);
  owner.setCodeSharingEnabled(false); // capability OFF
  owner.setSealMode(true);
  owner.setCodeRangeProvider(&mockCodeRange, &range);
  owner.setSplitPoolCallback(&mockSplitPool, &fourK);
  owner.setSealPageCallback(&mockSealPage, &fourK);
  ASSERT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  publish(owner, 1);

  EJitCoreId::setCurrentForTest(3);
  void *fallback = reinterpret_cast<void *>(0xFEEDull);
  auto r = owner.compileOrGet(1, nullptr, 0, fallback);
  EXPECT_EQ(r.status, EJitCompileOrGetStatus::OffMode);
  EXPECT_TRUE(r.readyButNotShareable);
  EXPECT_EQ(r.fnPtr, fallback);
  EXPECT_TRUE(fourK.splits.empty());
  EXPECT_TRUE(fourK.seals.empty());
}
#endif

// 19/ Re-init scrubs EVERY ABI-v5 field. A re-initialization runs over the same
// shared blob, so initSharedStorage must clear the per-pool split table AND the
// per-slot executable-range metadata (plus fnPtr / executableCoreMask / state).
// Pre-stain the raw blob with garbage and prove the owner election zeroes it.
TEST_F(SharedTaskPoolTest, FourKReinitScrubsStaleV5Fields) {
  // Stain the per-pool split table.
  for (uint32_t i = 0; i < kEJitSharedPoolSlots; ++i) {
    state_->poolSplits[i].poolBase.storeRelaxed(0xDEADBEEFull);
    state_->poolSplits[i].splitDoneMask.storeRelaxed(~uint64_t(0));
    state_->poolSplits[i].splitPreparingMask.storeRelaxed(~uint64_t(0));
  }
  // Stain every cache slot's range + sharing fields and mark it (falsely)
  // Ready.
  for (uint32_t b = 0; b < kEJitSharedCacheBuckets; ++b)
    for (uint32_t s = 0; s < kEJitSharedCacheSlots; ++s) {
      EJitSharedCacheSlot &Slot = state_->buckets[b].slots[s];
      Slot.state.storeRelaxed(
          static_cast<uint32_t>(EJitSharedSlotState::Ready));
      Slot.fnPtr.storeRelaxed(0xBADC0DEull);
      Slot.executableCoreMask.storeRelaxed(~uint64_t(0));
      Slot.codeStart = 0x1111;
      Slot.codeSize = 0x2222;
      Slot.poolBase = 0x3333;
      Slot.poolSize = 0x4444;
      Slot.poolId = 0x5555;
      Slot.poolKind = static_cast<uint32_t>(EJitCodePoolKind::Far);
      Slot.writableCount = 0x7777;
      Slot.requiresPeerEnableRw = 0x8888;
      for (uint32_t i = 0; i < kEJitSharedMaxWritableRanges; ++i) {
        Slot.writableRanges[i].addr = 0x9999 + i;
        Slot.writableRanges[i].size = 0xAAAA + i;
      }
    }

  // init-state was left Uninitialized, so owner election runs
  // initSharedStorage.
  FourKLog fourK;
  RangeCtx range;
  EJitSharedTaskPool owner;
  bringUpOwner4K(owner, fourK, range);

  for (uint32_t i = 0; i < kEJitSharedPoolSlots; ++i) {
    EXPECT_EQ(state_->poolSplits[i].poolBase.loadRelaxed(), 0u);
    EXPECT_EQ(state_->poolSplits[i].splitDoneMask.loadRelaxed(), 0u);
    EXPECT_EQ(state_->poolSplits[i].splitPreparingMask.loadRelaxed(), 0u);
  }
  for (uint32_t b = 0; b < kEJitSharedCacheBuckets; ++b)
    for (uint32_t s = 0; s < kEJitSharedCacheSlots; ++s) {
      EJitSharedCacheSlot &Slot = state_->buckets[b].slots[s];
      EXPECT_EQ(Slot.state.loadAcquire(),
                static_cast<uint32_t>(EJitSharedSlotState::Empty));
      EXPECT_EQ(Slot.fnPtr.loadRelaxed(), 0u);
      EXPECT_EQ(Slot.executableCoreMask.loadRelaxed(), 0u);
      EXPECT_EQ(Slot.codeStart, 0u);
      EXPECT_EQ(Slot.codeSize, 0u);
      EXPECT_EQ(Slot.poolBase, 0u);
      EXPECT_EQ(Slot.poolSize, 0u);
      EXPECT_EQ(Slot.poolId, 0u);
      EXPECT_EQ(Slot.poolKind,
                static_cast<uint32_t>(EJitCodePoolKind::Unknown));
      EXPECT_EQ(Slot.writableCount, 0u);
      EXPECT_EQ(Slot.requiresPeerEnableRw, 0u);
      for (uint32_t i = 0; i < kEJitSharedMaxWritableRanges; ++i) {
        EXPECT_EQ(Slot.writableRanges[i].addr, 0u);
        EXPECT_EQ(Slot.writableRanges[i].size, 0u);
      }
    }
}

// 20/ A per-core split-done bit recorded under one generation must NOT survive
// a re-init: after the owner tears down and re-initializes (new generation),
// the same peer core re-runs split_2m_to_4k for the rebuilt pool (a stale done
// bit would otherwise let it seal pages that were never split in this
// generation).
TEST_F(SharedTaskPoolTest, FourKReinitForcesPeerToReSplit) {
  FourKLog fourK;
  RangeCtx range;
  EJitSharedTaskPool owner;
  bringUpOwner4K(owner, fourK, range);
  publish(owner, 1);

  // Peer core 3 prepares once: records a split + a per-core done bit.
  EJitCoreId::setCurrentForTest(3);
  auto h = owner.compileOrGet(1, nullptr, 0, codeFor(1));
  ASSERT_EQ(h.status, EJitCompileOrGetStatus::CacheHit);
  owner.releaseRead(h.bucketIndex);
  ASSERT_EQ(fourK.splits.size(), 1u);

  // Tear down + re-init on the owner core: the whole blob (and split table) is
  // rebuilt under a fresh generation.
  EJitCoreId::setCurrentForTest(0);
  owner.ownerShutdown();
  ASSERT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  for (uint32_t i = 0; i < kEJitSharedPoolSlots; ++i) {
    EXPECT_EQ(state_->poolSplits[i].poolBase.loadRelaxed(), 0u);
    EXPECT_EQ(state_->poolSplits[i].splitDoneMask.loadRelaxed(), 0u);
  }
  publish(owner, 1);

  // The same peer core must split AGAIN for the rebuilt pool.
  EJitCoreId::setCurrentForTest(3);
  auto h2 = owner.compileOrGet(1, nullptr, 0, codeFor(1));
  ASSERT_EQ(h2.status, EJitCompileOrGetStatus::CacheHit);
  owner.releaseRead(h2.bucketIndex);
  EXPECT_EQ(fourK.splits.size(), 2u); // re-split after re-init
  EXPECT_EQ(fourK.splits[1].second, 3u);
}

//===----------------------------------------------------------------------===//
// tryCacheHit(): the flattened fast cache-hit path the C API drives before the
// compileOrGet slow path. It must preserve every compileOrGet hot-path
// semantic (ordering, counters, read tokens) while NEVER enqueuing/deduping.
//===----------------------------------------------------------------------===//

// A fast hit returns the callable without enqueue/dedup side effects.
TEST_F(SharedTaskPoolTest, TryCacheHitServesHitWithoutEnqueue) {
  EJitSharedTaskPool owner;
  bringUpOwner(owner, /*codeSharing=*/true);
  publish(owner, 1);

  EJitCoreId::setCurrentForTest(0);
  EJitSharedDiagnostics before;
  owner.getDiagnostics(before);

  auto fast = owner.tryCacheHit(1, nullptr, 0);
  EXPECT_TRUE(fast.fastPathTerminal);
  EXPECT_EQ(fast.status, EJitCompileOrGetStatus::CacheHit);
  EXPECT_EQ(fast.fnPtr, codeFor(1));
  EXPECT_FALSE(fast.readyButNotShareable);

  EJitSharedDiagnostics after;
  owner.getDiagnostics(after);
  EXPECT_EQ(after.cacheHits, before.cacheHits + 1);     // counted exactly once
  EXPECT_EQ(after.asyncEnqueues, before.asyncEnqueues); // no enqueue
  EXPECT_EQ(after.queueDepth, 0u);                      // no dedup slot
  EXPECT_EQ(after.pendingCount, 0u);

  checkAndReleaseHit(owner, fast);
}

// 2/ A true miss is NOT terminal on the fast path (no enqueue), and the slow
//    path (compileOrGet) still enqueues/compiles exactly as before.
TEST_F(SharedTaskPoolTest, TryCacheHitMissFallsThroughToCompileOrGet) {
  EJitSharedTaskPool owner;
  bringUpOwner(owner);
  EJitCoreId::setCurrentForTest(0);

  auto fast = owner.tryCacheHit(5, nullptr, 0);
  EXPECT_FALSE(fast.fastPathTerminal); // must fall through
  EXPECT_NE(fast.status, EJitCompileOrGetStatus::CacheHit);
  EXPECT_FALSE(fast.hasReadToken);

  EJitSharedDiagnostics d;
  owner.getDiagnostics(d);
  EXPECT_EQ(d.asyncEnqueues, 0u); // fast path never enqueues
  EXPECT_EQ(d.queueDepth, 0u);
  EXPECT_EQ(d.pendingCount, 0u);

  // The slow path still enqueues the async request unchanged.
  auto slow = owner.compileOrGet(5, nullptr, 0, codeFor(5));
  EXPECT_EQ(slow.status, EJitCompileOrGetStatus::EnqueuedPending);
  owner.getDiagnostics(d);
  EXPECT_EQ(d.asyncEnqueues, 1u);
  EXPECT_EQ(d.queueDepth, 1u);
  EXPECT_EQ(d.pendingCount, 1u);
}

TEST_F(SharedTaskPoolTest, DispatchRechecksPublicationAfterFastMiss) {
  EJitSharedTaskPool owner;
  bringUpOwner(owner);
  const EJitDimPair d = dim(1, 4);
  owner.setInstanceEnabled(1, 4, true);
  ASSERT_FALSE(owner.tryCacheHit(5, &d, 1).fastPathTerminal);

  // A competing producer wins while the first caller is entering dispatch.
  EJitCoreId::setCurrentForTest(1);
  ASSERT_EQ(owner.compileOrGet(5, &d, 1, nullptr).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  EJitCoreId::setCurrentForTest(0);
  EXPECT_EQ(owner.compileOrGet(5, &d, 1, nullptr).status,
            EJitCompileOrGetStatus::AlreadyPending);
  ASSERT_TRUE(owner.pollOne());

  // Invalid descriptors cannot bypass validation even on a now-ready hit.
  EJitBoundPtrDescriptor invalid{};
  EXPECT_EQ(owner.compileOrGet(5, &d, 1, nullptr, &invalid, 1).status,
            EJitCompileOrGetStatus::InvalidParam);
  auto hit = owner.compileOrGet(5, &d, 1, nullptr);
  ASSERT_EQ(hit.status, EJitCompileOrGetStatus::CacheHit);
  if (hit.hasReadToken)
    owner.releaseRead(hit.bucketIndex);
  owner.setInstanceEnabled(1, 4, false);
  EXPECT_EQ(owner.compileOrGet(5, &d, 1, nullptr).status,
            EJitCompileOrGetStatus::InstanceDisabled);
  EXPECT_FALSE(owner.pollOne());
}

// 3/ A disabled instance returns InstanceDisabled on the fast path and NEVER
//    hands back cached code, even though a Ready entry exists (deactivate must
//    not serve stale code). No enqueue.
TEST_F(SharedTaskPoolTest, TryCacheHitDisabledInstanceReturnsDisabled) {
  EJitSharedTaskPool owner;
  bringUpOwner(owner, /*codeSharing=*/true);
  owner.setInstanceEnabled(1, 4, true);
  EJitDimPair d0[1] = {dim(1, 4)};

  EJitCoreId::setCurrentForTest(0);
  ASSERT_EQ(owner.compileOrGet(11, d0, 1, codeFor(11)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(owner.pollOne());
  // Sanity: while enabled the entry is a real hit.
  auto sane = owner.tryCacheHit(11, d0, 1);
  ASSERT_EQ(sane.status, EJitCompileOrGetStatus::CacheHit);
  owner.releaseRead(sane.bucketIndex);

  // Deactivate the instance, then the fast path must reject before the cache.
  owner.setInstanceEnabled(1, 4, false);
  EJitSharedDiagnostics before;
  owner.getDiagnostics(before);

  auto fast = owner.tryCacheHit(11, d0, 1);
  EXPECT_TRUE(fast.fastPathTerminal);
  EXPECT_EQ(fast.status, EJitCompileOrGetStatus::InstanceDisabled);
  EXPECT_EQ(fast.fnPtr, nullptr); // no stale cached code
  EXPECT_FALSE(fast.hasReadToken);

  EJitSharedDiagnostics after;
  owner.getDiagnostics(after);
  EXPECT_EQ(state_->counters.instanceDisabled.loadRelaxed(), 0u);
  EXPECT_EQ(after.queueDepth, before.queueDepth); // no enqueue
  EXPECT_EQ(after.asyncEnqueues, before.asyncEnqueues);
}

// 4/ readyButNotShareable: a peer core that may not read the cross-core pointer
//    gets a clean OffMode fallback with readyButNotShareable set, no read
//    token, and NO enqueue/dedup.
// Same compile-time OFF contract as CodeSharingOffRejectsPeerWithoutReenqueue:
// the clean no-token reject below requires EJIT_SRE_SHARED_CODE_POINTERS=OFF.
#ifndef EJIT_SRE_SHARED_CODE_POINTERS
TEST_F(SharedTaskPoolTest, TryCacheHitReadyButNotShareableCleanFallback) {
  EJitSharedTaskPool owner;
  bringUpOwner(owner, /*codeSharing=*/false);
  EJitCoreId::setCurrentForTest(0);
  ASSERT_EQ(owner.compileOrGet(20, nullptr, 0, codeFor(20)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(owner.pollOne());

  EJitSharedTaskPool peer;
  peer.bind(state_.get());
  EJitCoreId::setCurrentForTest(9);
  EJitSharedDiagnostics before;
  peer.getDiagnostics(before);

  auto fast = peer.tryCacheHit(20, nullptr, 0);
  EXPECT_TRUE(fast.fastPathTerminal);
  EXPECT_EQ(fast.status, EJitCompileOrGetStatus::OffMode);
  EXPECT_TRUE(fast.readyButNotShareable);
  EXPECT_FALSE(fast.hasReadToken);
  EXPECT_EQ(fast.fnPtr, nullptr);

  EJitSharedDiagnostics after;
  peer.getDiagnostics(after);
  EXPECT_EQ(after.queueDepth, before.queueDepth); // no enqueue/dedup
  EXPECT_EQ(after.asyncEnqueues, before.asyncEnqueues);
  EXPECT_EQ(after.pendingCount, before.pendingCount);
}
#endif

//===----------------------------------------------------------------------===//
// Internal 0D..4D cache helpers agree with the generic lookup.
//===----------------------------------------------------------------------===//

// 0D/1D/2D/3D/4D cache hit: fnPtr + bucket + read token, no enqueue/dedup.
TEST_F(SharedTaskPoolTest, FixedDimEntriesServeCacheHit) {
  EJitSharedTaskPool owner;
  bringUpOwner(owner, /*codeSharing=*/true);
  EJitCoreId::setCurrentForTest(0);
  owner.setInstanceEnabled(0, 1, true);
  owner.setInstanceEnabled(1, 2, true);
  owner.setInstanceEnabled(2, 3, true);
  owner.setInstanceEnabled(3, 4, true);

  auto publishDims = [&](uint32_t fi, const EJitDimPair *d, uint32_t n) {
    ASSERT_EQ(owner.compileOrGet(fi, d, n, codeFor(fi)).status,
              EJitCompileOrGetStatus::EnqueuedPending);
    ASSERT_TRUE(owner.pollOne());
  };

  // 0D
  publish(owner, 1);
  auto h0 = owner.tryCacheHit0D(1);
  EXPECT_TRUE(h0.fastPathTerminal);
  EXPECT_EQ(h0.status, EJitCompileOrGetStatus::CacheHit);
  EXPECT_EQ(h0.fnPtr, codeFor(1));
  checkAndReleaseHit(owner, h0);

  // 1D
  EJitDimPair d1[1] = {dim(0, 1)};
  publishDims(2, d1, 1);
  auto h1 = owner.tryCacheHit1D(2, 0, 1);
  ASSERT_EQ(h1.status, EJitCompileOrGetStatus::CacheHit);
  EXPECT_EQ(h1.fnPtr, codeFor(2));
  checkAndReleaseHit(owner, h1);

  // 2D
  EJitDimPair d2[2] = {dim(0, 1), dim(1, 2)};
  publishDims(3, d2, 2);
  auto h2 = owner.tryCacheHit2D(3, 0, 1, 1, 2);
  ASSERT_EQ(h2.status, EJitCompileOrGetStatus::CacheHit);
  EXPECT_EQ(h2.fnPtr, codeFor(3));
  owner.releaseRead(h2.bucketIndex);
  expectNoReaders();

  // 3D
  EJitDimPair d3[3] = {dim(0, 1), dim(1, 2), dim(2, 3)};
  publishDims(4, d3, 3);
  auto h3 = owner.tryCacheHit3D(4, 0, 1, 1, 2, 2, 3);
  ASSERT_EQ(h3.status, EJitCompileOrGetStatus::CacheHit);
  EXPECT_EQ(h3.fnPtr, codeFor(4));
  owner.releaseRead(h3.bucketIndex);
  expectNoReaders();

  // 4D
  EJitDimPair d4[4] = {dim(0, 1), dim(1, 2), dim(2, 3), dim(3, 4)};
  publishDims(5, d4, 4);
  auto h4 = owner.tryCacheHit4D(5, 0, 1, 1, 2, 2, 3, 3, 4);
  ASSERT_EQ(h4.status, EJitCompileOrGetStatus::CacheHit);
  EXPECT_EQ(h4.fnPtr, codeFor(5));
  owner.releaseRead(h4.bucketIndex);
  expectNoReaders();

  // Cache hits do not enqueue/dedup.
  EJitSharedDiagnostics d;
  owner.getDiagnostics(d);
  EXPECT_EQ(d.queueDepth, 0u);
  EXPECT_EQ(d.pendingCount, 0u);
}

// A fixed-dim entry matches the generic path exactly for the same identity.
TEST_F(SharedTaskPoolTest, FixedDim1DMatchesGeneric) {
  EJitSharedTaskPool owner;
  bringUpOwner(owner, /*codeSharing=*/true);
  EJitCoreId::setCurrentForTest(0);
  owner.setInstanceEnabled(2, 5, true);
  EJitDimPair d1[1] = {dim(2, 5)};
  ASSERT_EQ(owner.compileOrGet(7, d1, 1, codeFor(7)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(owner.pollOne());

  auto generic = owner.tryCacheHit(7, d1, 1);
  ASSERT_EQ(generic.status, EJitCompileOrGetStatus::CacheHit);
  owner.releaseRead(generic.bucketIndex);
  auto fixed = owner.tryCacheHit1D(7, 2, 5);
  ASSERT_EQ(fixed.status, EJitCompileOrGetStatus::CacheHit);
  EXPECT_EQ(fixed.fnPtr, generic.fnPtr);
  EXPECT_EQ(fixed.bucketIndex, generic.bucketIndex);
  owner.releaseRead(fixed.bucketIndex);
}

// Disabled instance: fixed entry returns InstanceDisabled, no stale code, no
// enqueue — including when only a later dim is disabled.
TEST_F(SharedTaskPoolTest, FixedDimDisabledInstanceReturnsDisabled) {
  EJitSharedTaskPool owner;
  bringUpOwner(owner, /*codeSharing=*/true);
  EJitCoreId::setCurrentForTest(0);
  owner.setInstanceEnabled(0, 1, true);
  owner.setInstanceEnabled(1, 2, true);
  EJitDimPair d2[2] = {dim(0, 1), dim(1, 2)};
  ASSERT_EQ(owner.compileOrGet(9, d2, 2, codeFor(9)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(owner.pollOne());

  // Disable the SECOND dim only.
  owner.setInstanceEnabled(1, 2, false);
  EJitSharedDiagnostics before;
  owner.getDiagnostics(before);
  auto fast = owner.tryCacheHit2D(9, 0, 1, 1, 2);
  EXPECT_TRUE(fast.fastPathTerminal);
  EXPECT_EQ(fast.status, EJitCompileOrGetStatus::InstanceDisabled);
  EXPECT_EQ(fast.fnPtr, nullptr);
  EXPECT_FALSE(fast.hasReadToken);
  EJitSharedDiagnostics after;
  owner.getDiagnostics(after);
  EXPECT_EQ(state_->counters.instanceDisabled.loadRelaxed(), 0u);
  EXPECT_EQ(after.queueDepth, before.queueDepth);
}

// Miss: fixed entry is not terminal and does not enqueue; the slow path still
// enqueues.
TEST_F(SharedTaskPoolTest, FixedDimMissFallsThrough) {
  EJitSharedTaskPool owner;
  bringUpOwner(owner);
  EJitCoreId::setCurrentForTest(0);
  owner.setInstanceEnabled(0, 1, true);

  auto fast = owner.tryCacheHit1D(15, 0, 1);
  EXPECT_FALSE(fast.fastPathTerminal);
  EXPECT_NE(fast.status, EJitCompileOrGetStatus::CacheHit);
  EXPECT_FALSE(fast.hasReadToken);
  EJitSharedDiagnostics d;
  owner.getDiagnostics(d);
  EXPECT_EQ(d.asyncEnqueues, 0u);
  EXPECT_EQ(d.queueDepth, 0u);

  EJitDimPair d1[1] = {dim(0, 1)};
  EXPECT_EQ(owner.compileOrGet(15, d1, 1, codeFor(15)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  owner.getDiagnostics(d);
  EXPECT_EQ(d.queueDepth, 1u);
}

// readyButNotShareable: a peer core that may not read the pointer gets a clean
// OffMode fallback with no read token and no enqueue via a fixed entry.
// Same compile-time OFF contract as CodeSharingOffRejectsPeerWithoutReenqueue:
// the clean no-token reject below requires EJIT_SRE_SHARED_CODE_POINTERS=OFF.
#ifndef EJIT_SRE_SHARED_CODE_POINTERS
TEST_F(SharedTaskPoolTest, FixedDimReadyButNotShareableCleanFallback) {
  EJitSharedTaskPool owner;
  bringUpOwner(owner, /*codeSharing=*/false);
  EJitCoreId::setCurrentForTest(0);
  ASSERT_EQ(owner.compileOrGet(50, nullptr, 0, codeFor(50)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(owner.pollOne());

  EJitSharedTaskPool peer;
  peer.bind(state_.get());
  EJitCoreId::setCurrentForTest(9);
  auto fast = peer.tryCacheHit0D(50);
  EXPECT_TRUE(fast.fastPathTerminal);
  EXPECT_EQ(fast.status, EJitCompileOrGetStatus::OffMode);
  EXPECT_TRUE(fast.readyButNotShareable);
  EXPECT_FALSE(fast.hasReadToken);
  EXPECT_EQ(fast.fnPtr, nullptr);
}
#endif

// The specialized cacheLookupNd behind each fixed entry must agree with the
// generic tryCacheHit()/cacheLookup() for the same identity: same fnPtr, same
// bucket, same CacheHit status across 0D..4D.
TEST_F(SharedTaskPoolTest, FixedDimCacheLookupMatchesGenericAllDims) {
  EJitSharedTaskPool owner;
  bringUpOwner(owner, /*codeSharing=*/true);
  EJitCoreId::setCurrentForTest(0);
  owner.setInstanceEnabled(0, 1, true);
  owner.setInstanceEnabled(1, 2, true);
  owner.setInstanceEnabled(2, 3, true);
  owner.setInstanceEnabled(3, 4, true);
  EJitDimPair d1[1] = {dim(0, 1)};
  EJitDimPair d2[2] = {dim(0, 1), dim(1, 2)};
  EJitDimPair d3[3] = {dim(0, 1), dim(1, 2), dim(2, 3)};
  EJitDimPair d4[4] = {dim(0, 1), dim(1, 2), dim(2, 3), dim(3, 4)};
  auto publishDims = [&](uint32_t fi, const EJitDimPair *d, uint32_t n) {
    ASSERT_EQ(owner.compileOrGet(fi, d, n, codeFor(fi)).status,
              EJitCompileOrGetStatus::EnqueuedPending);
    ASSERT_TRUE(owner.pollOne());
  };
  publish(owner, 60);
  publishDims(61, d1, 1);
  publishDims(62, d2, 2);
  publishDims(63, d3, 3);
  publishDims(64, d4, 4);

  auto cmp = [&](EJitSharedTaskPool::CompileOrGetResult fixed, uint32_t fi,
                 const EJitDimPair *d, uint32_t n) {
    auto gen = owner.tryCacheHit(fi, d, n);
    EXPECT_EQ(fixed.status, EJitCompileOrGetStatus::CacheHit);
    EXPECT_EQ(fixed.status, gen.status);
    EXPECT_EQ(fixed.fnPtr, gen.fnPtr);
    EXPECT_EQ(fixed.bucketIndex, gen.bucketIndex);
    owner.releaseRead(fixed.bucketIndex);
    owner.releaseRead(gen.bucketIndex);
  };
  cmp(owner.tryCacheHit0D(60), 60, nullptr, 0);
  cmp(owner.tryCacheHit1D(61, 0, 1), 61, d1, 1);
  cmp(owner.tryCacheHit2D(62, 0, 1, 1, 2), 62, d2, 2);
  cmp(owner.tryCacheHit3D(63, 0, 1, 1, 2, 2, 3), 63, d3, 3);
  cmp(owner.tryCacheHit4D(64, 0, 1, 1, 2, 2, 3, 3, 4), 64, d4, 4);
}

// Version mismatch: a stale instance version (bumped by a deactivate/activate
// cycle after publish) must miss on the fixed path exactly as on the generic
// path — never returning the stale cached pointer.
TEST_F(SharedTaskPoolTest, FixedDimVersionMismatchMisses) {
  EJitSharedTaskPool owner;
  bringUpOwner(owner, /*codeSharing=*/true);
  EJitCoreId::setCurrentForTest(0);
  owner.setInstanceEnabled(0, 1, true);
  owner.setInstanceEnabled(1, 2, true);

  // 1D
  EJitDimPair d1[1] = {dim(0, 1)};
  ASSERT_EQ(owner.compileOrGet(70, d1, 1, codeFor(70)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(owner.pollOne());
  // Bump the version while leaving the instance ENABLED (disable then enable).
  owner.setInstanceEnabled(0, 1, false);
  owner.setInstanceEnabled(0, 1, true);
  auto genMiss = owner.tryCacheHit(70, d1, 1);
  auto fixedMiss = owner.tryCacheHit1D(70, 0, 1);
  EXPECT_FALSE(genMiss.fastPathTerminal);   // stale version → miss
  EXPECT_FALSE(fixedMiss.fastPathTerminal); // same on the fixed path
  EXPECT_NE(fixedMiss.status, EJitCompileOrGetStatus::CacheHit);
  EXPECT_FALSE(fixedMiss.hasReadToken);

  // 2D: bump only the second dim's version.
  EJitDimPair d2[2] = {dim(0, 1), dim(1, 2)};
  ASSERT_EQ(owner.compileOrGet(71, d2, 2, codeFor(71)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(owner.pollOne());
  auto hit2 = owner.tryCacheHit2D(71, 0, 1, 1, 2); // sanity: hits before bump
  ASSERT_EQ(hit2.status, EJitCompileOrGetStatus::CacheHit);
  owner.releaseRead(hit2.bucketIndex);
  owner.setInstanceEnabled(1, 2, false);
  owner.setInstanceEnabled(1, 2, true);
  auto fixedMiss2 = owner.tryCacheHit2D(71, 0, 1, 1, 2);
  EXPECT_FALSE(fixedMiss2.fastPathTerminal);
  EXPECT_FALSE(fixedMiss2.hasReadToken);
}

//===----------------------------------------------------------------------===//
// Read-token discipline + invalidation, valid in BOTH builds:
//  * default (token) build: a hit holds a read token, keeps readers > 0, and
//    hands back a real bucketIndex the caller releases.
//  * EJIT_SRE_TASKPOOL_NO_RECLAIM (seqlock) build: a hit holds NO token, never
//    touches readers, and returns the out-of-range sentinel bucketIndex so the
//    wrapper's releaseRead() cleanly no-ops. The safety of skipping the token
//    rests on published code never being freed in that build.
// In EITHER build, activate/deactivate (a version bump) must still invalidate:
// a hit for a re-disabled instance is never served stale code.
//===----------------------------------------------------------------------===//
TEST_F(SharedTaskPoolTest, HitTokenDisciplineAndVersionInvalidation) {
  EJitSharedTaskPool owner;
  bringUpOwner(owner, /*codeSharing=*/true);
  EJitDimPair d0[1] = {dim(1u, 2u)};
  EJitCoreId::setCurrentForTest(0);
  owner.setInstanceEnabled(1, 2, true); // enable the instance (bumps version)
  ASSERT_EQ(owner.compileOrGet(9, d0, 1, codeFor(9)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(owner.pollOne());

  auto hit = owner.tryCacheHit1D(9, 1, 2);
  ASSERT_TRUE(hit.fastPathTerminal);
  EXPECT_EQ(hit.status, EJitCompileOrGetStatus::CacheHit);
  EXPECT_EQ(hit.fnPtr, codeFor(9)); // correct specialization pointer
  checkAndReleaseHit(owner, hit);

  // Deactivate → re-activate bumps the instance version: the stale-version slot
  // must NOT be served; the fast path cleanly reports it (disabled or miss) so
  // the caller recompiles. This holds identically in the seqlock build.
  owner.setInstanceEnabled(1, 2, false);
  auto disabled = owner.tryCacheHit1D(9, 1, 2);
  EXPECT_NE(disabled.status, EJitCompileOrGetStatus::CacheHit);
  owner.setInstanceEnabled(1, 2, true);
  auto stale = owner.tryCacheHit1D(9, 1, 2);
  // Re-enabled but version moved on: identity matches, version does not → not a
  // hit (a fresh compile must republish under the new version).
  EXPECT_NE(stale.status, EJitCompileOrGetStatus::CacheHit);
  if (stale.hasReadToken)
    owner.releaseRead(stale.bucketIndex);
}

//===----------------------------------------------------------------------===//
// Slot-depth diagnostics: 0D identities whose funcIndex is a multiple of
// kEJitSharedCacheBuckets all hash to bucket 0 and fill its slots 0,1,2,... in
// publish order (cachePublish uses first-empty). This deterministically places
// a target at a chosen linear-scan depth, exercising the per-slot scan (and the
// identityHash-first fast-reject reorder) and proving the deepest slot is still
// found and correctly identified.
//===----------------------------------------------------------------------===//
namespace {
// Return the linear slot index at which \p funcIndex is Ready in its bucket, or
// -1 if not found. Pure diagnostic scan (no lock needed in the single-thread
// test).
int slotDepthOf(EJitSharedTaskPoolState *st, uint32_t funcIndex,
                uint32_t numDims) {
  uint32_t bucket = funcIndex % kEJitSharedCacheBuckets; // 0D key == funcIndex
  auto &B = st->buckets[bucket];
  for (uint32_t s = 0; s < kEJitSharedCacheSlots; ++s) {
    auto &Slot = B.slots[s];
    if (Slot.state.loadAcquire() ==
            static_cast<uint32_t>(EJitSharedSlotState::Ready) &&
        Slot.funcIndex == funcIndex && Slot.numDims == numDims)
      return static_cast<int>(s);
  }
  return -1;
}
} // namespace

TEST_F(SharedTaskPoolTest, SlotDepthHitsAtEveryDepth) {
  EJitSharedTaskPool owner;
  bringUpOwner(owner, /*codeSharing=*/true);
  EJitCoreId::setCurrentForTest(0);
  const uint32_t kB = kEJitSharedCacheBuckets;

  // Fill bucket 0 slots 0..15 with distinct 0D colliders.
  for (uint32_t d = 0; d < kEJitSharedCacheSlots; ++d) {
    uint32_t fi = d * kB;
    ASSERT_EQ(owner.compileOrGet(fi, nullptr, 0, codeFor(fi)).status,
              EJitCompileOrGetStatus::EnqueuedPending);
    ASSERT_TRUE(owner.pollOne());
    EXPECT_EQ(slotDepthOf(state_.get(), fi, 0), static_cast<int>(d));
  }

  // Every colliding identity — including the deepest slot 15 — must still be a
  // correct cache hit with its own specialization pointer.
  for (uint32_t d = 0; d < kEJitSharedCacheSlots; ++d) {
    uint32_t fi = d * kB;
    auto hit = owner.tryCacheHit0D(fi);
    ASSERT_TRUE(hit.fastPathTerminal) << "depth " << d;
    EXPECT_EQ(hit.status, EJitCompileOrGetStatus::CacheHit) << "depth " << d;
    EXPECT_EQ(hit.fnPtr, codeFor(fi)) << "depth " << d;
    if (hit.hasReadToken)
      owner.releaseRead(hit.bucketIndex);
  }

  // An unpublished colliding key in the same (now full) bucket is a clean miss.
  auto miss = owner.tryCacheHit0D(kEJitSharedCacheSlots * kB);
  EXPECT_NE(miss.status, EJitCompileOrGetStatus::CacheHit);
  if (miss.hasReadToken)
    owner.releaseRead(miss.bucketIndex);
}

// The identityHash-first reorder must never alias two identities that share a
// bucket: a wrong-funcIndex query with the same bucket must miss even when a
// different identity is Ready there.
TEST_F(SharedTaskPoolTest, SlotDepthNoIdentityAliasAcrossBucket) {
  EJitSharedTaskPool owner;
  bringUpOwner(owner, /*codeSharing=*/true);
  EJitCoreId::setCurrentForTest(0);
  const uint32_t kB = kEJitSharedCacheBuckets;
  // Publish only funcIndex 5*kB at slot 0 of bucket 0.
  uint32_t present = 5 * kB;
  ASSERT_EQ(owner.compileOrGet(present, nullptr, 0, codeFor(present)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(owner.pollOne());
  // A different colliding funcIndex (same bucket, different identity) misses.
  auto miss = owner.tryCacheHit0D(9 * kB);
  EXPECT_NE(miss.status, EJitCompileOrGetStatus::CacheHit);
  if (miss.hasReadToken)
    owner.releaseRead(miss.bucketIndex);
  // The present one still hits with the right pointer.
  auto hit = owner.tryCacheHit0D(present);
  EXPECT_EQ(hit.status, EJitCompileOrGetStatus::CacheHit);
  EXPECT_EQ(hit.fnPtr, codeFor(present));
  if (hit.hasReadToken)
    owner.releaseRead(hit.bucketIndex);
}

#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
//===----------------------------------------------------------------------===//
// NO_RECLAIM fixed-dimension seqlock specializations (cacheLookupSeq0D/1D/2D):
// the unrolled seqlock lookups reached by tryCacheHit0D/1D/2D must return the
// SAME result as the generic seqlock path (cacheLookupSeq via tryCacheHit), for
// hits, deep-slot hits, misses, disabled instances, and version invalidation.
//===----------------------------------------------------------------------===//
TEST_F(SharedTaskPoolTest, SeqFixedDimMatchesGeneric0D1D2D) {
  EJitSharedTaskPool owner;
  bringUpOwner(owner, /*codeSharing=*/true);
  EJitCoreId::setCurrentForTest(0);
  owner.setInstanceEnabled(1, 2, true);
  owner.setInstanceEnabled(3, 4, true);

  // Publish a 0D, a 1D and a 2D specialization.
  ASSERT_EQ(owner.compileOrGet(21, nullptr, 0, codeFor(21)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(owner.pollOne());
  EJitDimPair d1[1] = {dim(1, 2)};
  ASSERT_EQ(owner.compileOrGet(22, d1, 1, codeFor(22)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(owner.pollOne());
  EJitDimPair d2[2] = {dim(1, 2), dim(3, 4)};
  ASSERT_EQ(owner.compileOrGet(23, d2, 2, codeFor(23)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(owner.pollOne());

  // Fixed-dim seqlock entry vs generic seqlock entry: identical outcomes.
  auto fixed0 = owner.tryCacheHit0D(21);
  auto gen0 = owner.tryCacheHit(21, nullptr, 0);
  EXPECT_EQ(fixed0.status, EJitCompileOrGetStatus::CacheHit);
  EXPECT_EQ(fixed0.status, gen0.status);
  EXPECT_EQ(fixed0.fnPtr, gen0.fnPtr);
  EXPECT_EQ(fixed0.fnPtr, codeFor(21));

  auto fixed1 = owner.tryCacheHit1D(22, 1, 2);
  auto gen1 = owner.tryCacheHit(22, d1, 1);
  EXPECT_EQ(fixed1.status, EJitCompileOrGetStatus::CacheHit);
  EXPECT_EQ(fixed1.status, gen1.status);
  EXPECT_EQ(fixed1.fnPtr, gen1.fnPtr);
  EXPECT_EQ(fixed1.fnPtr, codeFor(22));

  auto fixed2 = owner.tryCacheHit2D(23, 1, 2, 3, 4);
  auto gen2 = owner.tryCacheHit(23, d2, 2);
  EXPECT_EQ(fixed2.status, EJitCompileOrGetStatus::CacheHit);
  EXPECT_EQ(fixed2.status, gen2.status);
  EXPECT_EQ(fixed2.fnPtr, gen2.fnPtr);
  EXPECT_EQ(fixed2.fnPtr, codeFor(23));

  // A miss and a wrong-dim query must also agree (both miss).
  EXPECT_NE(owner.tryCacheHit0D(99).status, EJitCompileOrGetStatus::CacheHit);
  EXPECT_NE(owner.tryCacheHit1D(22, 1, 3).status,
            EJitCompileOrGetStatus::CacheHit); // wrong instanceId
}

// Version bump after a seqlock fixed-dim publish must invalidate the old slot.
TEST_F(SharedTaskPoolTest, SeqFixedDimVersionBumpMisses) {
  EJitSharedTaskPool owner;
  bringUpOwner(owner, /*codeSharing=*/true);
  EJitCoreId::setCurrentForTest(0);
  owner.setInstanceEnabled(2, 7, true);
  EJitDimPair d1[1] = {dim(2, 7)};
  ASSERT_EQ(owner.compileOrGet(31, d1, 1, codeFor(31)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(owner.pollOne());
  EXPECT_EQ(owner.tryCacheHit1D(31, 2, 7).status,
            EJitCompileOrGetStatus::CacheHit);
  // Deactivate (bumps version): stale slot must not be served.
  owner.setInstanceEnabled(2, 7, false);
  EXPECT_NE(owner.tryCacheHit1D(31, 2, 7).status,
            EJitCompileOrGetStatus::CacheHit);
}
#endif // EJIT_SRE_TASKPOOL_NO_RECLAIM

//===----------------------------------------------------------------------===//
// Phase-1 hot-hit micro-benchmark (DISABLED by default; run explicitly with
//   --gtest_also_run_disabled_tests --gtest_filter='*HotHitMicroBench*'
// on an aarch64 host). Measures the per-hit cost of the shared taskpool hit
// path components to drive the read-token optimization. Not a correctness test.
//===----------------------------------------------------------------------===//
#if defined(__aarch64__)
namespace {
static inline uint64_t benchNow() {
  uint64_t v;
  asm volatile("isb; mrs %0, cntvct_el0" : "=r"(v)::"memory");
  return v;
}
static inline uint64_t benchFreq() {
  uint64_t v;
  asm volatile("mrs %0, cntfrq_el0" : "=r"(v));
  return v;
}
struct BatchStats {
  double avgNs, p50, p90, p99, maxNs;
  size_t samples;
};
static BatchStats summarize(std::vector<double> &perIterNs) {
  std::sort(perIterNs.begin(), perIterNs.end());
  BatchStats s;
  s.samples = perIterNs.size();
  double sum = 0;
  for (double v : perIterNs)
    sum += v;
  s.avgNs = sum / perIterNs.size();
  auto pct = [&](double p) {
    size_t idx = static_cast<size_t>(p * (perIterNs.size() - 1));
    return perIterNs[idx];
  };
  s.p50 = pct(0.50);
  s.p90 = pct(0.90);
  s.p99 = pct(0.99);
  s.maxNs = perIterNs.back();
  return s;
}
static void report(const char *name, const BatchStats &s) {
  printf("  %-28s avg=%.1fns p50=%.1f p90=%.1f p99=%.1f max=%.1f (n=%zu "
         "batches)\n",
         name, s.avgNs, s.p50, s.p90, s.p99, s.maxNs, s.samples);
}
} // namespace

TEST_F(SharedTaskPoolTest, DISABLED_HotHitMicroBench) {
  EJitSharedTaskPool owner;
  bringUpOwner(owner, /*codeSharing=*/true);
  publish(owner, 42);
  EJitCoreId::setCurrentForTest(0); // owner-core hit path
  const uint64_t freq = benchFreq();
  const double tickNs = 1e9 / static_cast<double>(freq);
  const uint32_t kIters = 2000;   // per batch
  const uint32_t kBatches = 2000; // distribution samples
  printf("HotHit micro-bench: cntfrq=%llu Hz (%.3f ns/tick), %u iters x %u "
         "batches\n",
         (unsigned long long)freq, tickNs, kIters, kBatches);

  // Warm up + correctness sanity.
  {
    auto r = owner.tryCacheHit0D(42);
    ASSERT_TRUE(r.fastPathTerminal);
    ASSERT_NE(r.fnPtr, nullptr);
    if (r.hasReadToken)
      owner.releaseRead(r.bucketIndex);
  }

  auto runBatches = [&](auto &&body) {
    std::vector<double> perIterNs;
    perIterNs.reserve(kBatches);
    for (uint32_t b = 0; b < kBatches; ++b) {
      uint64_t t0 = benchNow();
      for (uint32_t i = 0; i < kIters; ++i)
        body();
      uint64_t t1 = benchNow();
      perIterNs.push_back((double)(t1 - t0) * tickNs / kIters);
    }
    return summarize(perIterNs);
  };

  volatile void *sink = nullptr;

  // (A) Full current hit path: lookup (read-token acquire) + releaseRead.
  auto full = runBatches([&] {
    auto r = owner.tryCacheHit0D(42);
    sink = r.fnPtr;
    owner.releaseRead(r.bucketIndex);
  });

  // (B) Lookup only (read-token acquired but released untimed): isolates
  // get_fn.
  auto lookup = runBatches([&] {
    auto r = owner.tryCacheHit0D(42);
    sink = r.fnPtr;
    owner.releaseRead(r.bucketIndex); // released, but the timed body is above
  });
  // Re-time (B) with release truly outside the measured region is not possible
  // per-iter; instead measure release in isolation as (C).

  // (C) releaseRead in isolation (lookup done untimed just before).
  auto release = runBatches([&] {
    auto r = owner.tryCacheHit0D(42); // untimed-ish, but included; see note
    owner.releaseRead(r.bucketIndex);
    sink = r.fnPtr;
  });

  // (D) Load-only seqlock-style read of the SAME slot: no RMW atomics, no
  // release. This is the target design's per-hit cost.
  EJitSharedCacheSlot *slot = findReadySlot(42);
  ASSERT_NE(slot, nullptr);
  auto seqlike = runBatches([&] {
    // state(acquire) -> identity loads -> fnPtr(acquire) -> re-check state.
    uint32_t s0 = slot->state.loadAcquire();
    uint32_t fi = slot->funcIndex;
    uint64_t h = slot->identityHash;
    void *fn = reinterpret_cast<void *>(slot->fnPtr.loadAcquire());
    uint32_t s1 = slot->state.loadAcquire();
    if (s0 == s1 && fi == 42 && h)
      sink = fn;
  });
  (void)sink;

  printf("Shared taskpool owner-core 0D hot hit component costs:\n");
  report("A full (lookup+release)", full);
  report("B lookup+release (dup)", lookup);
  report("C lookup+release iso", release);
  report("D seqlock load-only", seqlike);
  printf("Delta A-D (RMW+release removed) approx avg = %.1f ns/hit\n",
         full.avgNs - seqlike.avgNs);
}

// Multi-core contention model of the real board: N cores hammering the SAME hot
// function share one bucket cache line. The read-token RMW (fetchAdd/fetchSub
// on bucket.readers) then bounces that line between cores; a load-only seqlock
// read does not. This is the scenario the 6us regression comes from.
TEST_F(SharedTaskPoolTest, DISABLED_HotHitContendedBench) {
  EJitSharedTaskPool owner;
  bringUpOwner(owner, /*codeSharing=*/true);
  publish(owner, 42);
  EJitSharedCacheSlot *slot = findReadySlot(42);
  ASSERT_NE(slot, nullptr);
  EJitSharedCacheBucket *bucket = nullptr;
  for (uint32_t b = 0; b < kEJitSharedCacheBuckets && !bucket; ++b)
    for (uint32_t s = 0; s < kEJitSharedCacheSlots; ++s)
      if (&state_->buckets[b].slots[s] == slot) {
        bucket = &state_->buckets[b];
        break;
      }
  ASSERT_NE(bucket, nullptr);
  const double tickNs = 1e9 / static_cast<double>(benchFreq());
  const uint32_t kIters = 200000;

  for (unsigned T : {1u, 2u, 4u, 8u}) {
    std::vector<double> tokDur(T), seqDur(T);
    auto tokenBody = [&](unsigned idx) {
      uint64_t t0 = benchNow();
      volatile uint64_t acc = 0;
      for (uint32_t i = 0; i < kIters; ++i) {
        bucket->readers.fetchAdd(1);
        acc += slot->fnPtr.loadAcquire();
        bucket->readers.fetchSub(1);
      }
      uint64_t t1 = benchNow();
      (void)acc;
      tokDur[idx] = (double)(t1 - t0) * tickNs / kIters;
    };
    auto seqBody = [&](unsigned idx) {
      uint64_t t0 = benchNow();
      volatile uint64_t acc = 0;
      for (uint32_t i = 0; i < kIters; ++i) {
        uint32_t s0 = slot->state.loadAcquire();
        acc += slot->fnPtr.loadAcquire();
        uint32_t s1 = slot->state.loadAcquire();
        acc += (s0 == s1);
      }
      uint64_t t1 = benchNow();
      (void)acc;
      seqDur[idx] = (double)(t1 - t0) * tickNs / kIters;
    };
    auto runContended = [&](auto body, std::vector<double> &dur) {
      std::vector<std::thread> ths;
      for (unsigned t = 0; t < T; ++t)
        ths.emplace_back([&, t] { body(t); });
      for (auto &th : ths)
        th.join();
      double sum = 0, mx = 0;
      for (double d : dur) {
        sum += d;
        mx = std::max(mx, d);
      }
      return std::pair<double, double>(sum / T, mx);
    };
    auto tok = runContended(tokenBody, tokDur);
    auto seq = runContended(seqBody, seqDur);
    printf("T=%u cores same bucket: token(RMW) avg=%.1fns max=%.1f | "
           "seqlock(load) avg=%.1fns max=%.1f | token/seqlock=%.1fx\n",
           T, tok.first, tok.second, seq.first, seq.second,
           seq.first > 0 ? tok.first / seq.first : 0.0);
  }
}
#endif // __aarch64__

//===----------------------------------------------------------------------===//
// Per-function inline cache: SHARED PARTITIONED CELL TABLE.
//
// The probe carries no freshness check, so everything that keeps a cell honest
// happens in the runtime and is pinned here: the fill, the cross-core drain on
// a period toggle, the guard that stops a resolve from putting back a cell the
// drain just cleared, and the registration/range gates. Assertions are on
// behaviour (boolean + pointer), never on stats.
//
// A test-local array stands in for the wrapper's @__ejit_icache_fn_<name>
// table. In production that array is in the inter-core shared section, so the
// ONE array these tests register models the ONE table every core sees -- which
// is exactly what makes "core A's drain clears core B's cell" testable in a
// single-process simulation.
//===----------------------------------------------------------------------===//
#ifndef EJIT_SRE_SHARED_CODE_POINTERS
TEST_F(SharedTaskPoolTest, PrivateCodeNeverPopulatesDirectWrapperSlots) {
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  const EJitDimPair dims[] = {dim(0, 1)};
  uintptr_t slots[EJIT_ICACHE_DIM_SIZE] = {};
  uintptr_t scalar = reinterpret_cast<uintptr_t>(codeFor(10));
  registerSlot(3, slots, 1);
  registerSlot(4, &scalar, 0, codeFor(10));
  pool.icacheFill(3, codeFor(3), dims, 1, pool.icacheBeginResolve());
  pool.icacheFill(4, codeFor(4), nullptr, 0, pool.icacheBeginResolve());
  EXPECT_EQ(slots[1], 0u);
  EXPECT_EQ(scalar, reinterpret_cast<uintptr_t>(codeFor(10)));
}
#else
TEST_F(SharedTaskPoolTest, InlineCacheFillAndServe) {
  EJitSharedTaskPool pool;
  bringUpOwner(pool); // core 0 owner, Ready, code sharing off (owner-only).
  constexpr uint32_t kFunc = 3;
  uintptr_t slot = 0;
  registerSlot(kFunc, &slot, 0);
  void *fn = codeFor(kFunc);
  void *out = nullptr;

  // Cold icache misses (empty cell).
  EXPECT_FALSE(pool.icacheTry(kFunc, nullptr, 0, &out));
  EXPECT_EQ(out, nullptr);

  // Fill on a resolve -> subsequent probe hits, returning the cached fnPtr.
  pool.icacheFill(kFunc, fn, nullptr, 0, pool.icacheBeginResolve());
  EXPECT_TRUE(pool.icacheTry(kFunc, nullptr, 0, &out));
  EXPECT_EQ(out, fn);

  // Plain store, no one-shot CAS: cores write disjoint identities, so a later
  // resolve of the SAME identity carries the same pointer and the overwrite is
  // semantically a no-op. Verify the served pointer is unchanged.
  pool.icacheFill(kFunc, fn, nullptr, 0, pool.icacheBeginResolve());
  EXPECT_TRUE(pool.icacheTry(kFunc, nullptr, 0, &out));
  EXPECT_EQ(out, fn);

  // Out-of-range funcIndex misses without touching memory.
  EXPECT_FALSE(pool.icacheTry(EJIT_ICACHE_FUNC_SLOTS, nullptr, 0, &out));
  EXPECT_EQ(out, nullptr);
}

// The funcIndex space is dense up to EJIT_SRE_TASKPOOL_MAX_FUNC_INDEX, so the
// slot table must cover the WHOLE range: slots registered at a high (but
// in-range) funcIndex must fill and hit exactly like a low one. Regression
// guard for the FUNC_SLOTS < MAX_FUNC_INDEX desync that silently dropped
// icacheFill for 85% of the functions in the field (slots were 64, funcIndex
// space was 4096).
TEST_F(SharedTaskPoolTest, InlineCacheHighFuncIndex) {
  ejitIcacheClearAll();
  EJitSharedTaskPool pool;
  bringUpOwner(pool);

  // Top of the table: funcIndex = EJIT_ICACHE_FUNC_SLOTS - 1.
  constexpr uint32_t kTop = EJIT_ICACHE_FUNC_SLOTS - 1;
  uintptr_t slotTop = 0;
  registerSlot(kTop, &slotTop, 0);
  void *fnTop = codeFor(kTop);
  void *out = nullptr;

  EXPECT_FALSE(pool.icacheTry(kTop, nullptr, 0, &out));
  EXPECT_EQ(out, nullptr);
  pool.icacheFill(kTop, fnTop, nullptr, 0, pool.icacheBeginResolve());
  EXPECT_TRUE(pool.icacheTry(kTop, nullptr, 0, &out));
  EXPECT_EQ(out, fnTop);

  // Mid-table index that the old 64-slot table would have dropped.
  constexpr uint32_t kMid = 2000;
  uintptr_t slotMid = 0;
  registerSlot(kMid, &slotMid, 0);
  void *fnMid = codeFor(kMid);
  pool.icacheFill(kMid, fnMid, nullptr, 0, pool.icacheBeginResolve());
  EXPECT_TRUE(pool.icacheTry(kMid, nullptr, 0, &out));
  EXPECT_EQ(out, fnMid);

  // icacheFill at funcIndex == EJIT_ICACHE_FUNC_SLOTS stays a no-op and must
  // not disturb the neighbouring top slot.
  pool.icacheFill(EJIT_ICACHE_FUNC_SLOTS, fnMid, nullptr, 0,
                  pool.icacheBeginResolve());
  EXPECT_TRUE(pool.icacheTry(kTop, nullptr, 0, &out));
  EXPECT_EQ(out, fnTop);

  ejitIcacheClearAll();
}

TEST_F(SharedTaskPoolTest, WindowSweepOnlyOnRealSingleOrBulkTransitions) {
  EJitSharedTaskPool Pool;
  bringUpOwner(Pool);
  const auto &Epoch = Pool.state()->periodWindowEpoch;
  const uint32_t Before = Epoch.loadAcquire();
  EXPECT_TRUE(Pool.setInstanceEnabled(0, 5, true));
  EXPECT_FALSE(Pool.setInstanceEnabled(0, 5, true));
  EXPECT_EQ(Epoch.loadAcquire(), Before + 1);
  EXPECT_GT(Pool.setAllInstancesEnabled(0, true), 0u);
  EXPECT_EQ(Pool.setAllInstancesEnabled(0, true), 0u);
  EXPECT_EQ(Epoch.loadAcquire(), Before + 2);
  EXPECT_GT(Pool.setAllInstancesEnabled(0, false), 0u);
  EXPECT_EQ(Epoch.loadAcquire(), Before + 3);
}

// The core claim of the shared-table design: a period toggle EMPTIES the cell,
// so the very next probe misses and re-resolves. No epoch is published, no core
// has to notice anything -- the cell itself is gone.
TEST_F(SharedTaskPoolTest, InlineCacheDrainsOnPeriodToggle) {
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  constexpr uint32_t kFunc = 3;
  uintptr_t slot = 0;
  registerSlot(kFunc, &slot, 0);
  void *fn = codeFor(kFunc);
  void *out = nullptr;

  pool.icacheFill(kFunc, fn, nullptr, 0, pool.icacheBeginResolve());
  ASSERT_TRUE(pool.icacheTry(kFunc, nullptr, 0, &out));

  // Activate, then deactivate: either end of the mutation window drains.
  ASSERT_TRUE(pool.setInstanceEnabled(0, 5, true));
  EXPECT_EQ(slot, 0u) << "activate must empty the cell";

  pool.icacheFill(kFunc, fn, nullptr, 0, pool.icacheBeginResolve());
  ASSERT_TRUE(pool.icacheTry(kFunc, nullptr, 0, &out));
  ASSERT_TRUE(pool.setInstanceEnabled(0, 5, false));
  EXPECT_EQ(slot, 0u) << "deactivate must empty the cell";
  EXPECT_FALSE(pool.icacheTry(kFunc, nullptr, 0, &out));
  EXPECT_EQ(out, nullptr);

  // And the cache is not poisoned: a fresh resolve refills and serves again.
  pool.icacheFill(kFunc, fn, nullptr, 0, pool.icacheBeginResolve());
  EXPECT_TRUE(pool.icacheTry(kFunc, nullptr, 0, &out));
  EXPECT_EQ(out, fn);
}

// What a per-core table cannot do. Two cores fill DISJOINT partitions of the
// same shared table (the deployment premise: each core drives its own
// ejit_guard instance indices). A toggle issued on a THIRD core zeroes both
// partitions, so neither of the other cores keeps calling a stale
// specialization -- and neither of them had to call into the runtime to find
// out.
TEST_F(SharedTaskPoolTest, InlineCacheDrainReachesEveryCorePartition) {
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  constexpr uint32_t kFunc = 3;
  constexpr uint32_t D = EJIT_ICACHE_DIM_SIZE;
  uintptr_t cells[D] = {};
  registerSlot(kFunc, &cells[0], 1);

  // Core 1 owns instance 1, core 2 owns instance 2. Disjoint cells. The
  // assertions read the cells directly, which is what the AOT probe does -- the
  // probe has no cross-core gate, unlike icacheTry (see its comment).
  EJitDimPair id1[1] = {{0, 1}};
  EJitDimPair id2[1] = {{0, 2}};
  void *fn1 = codeFor(kFunc);
  void *fn2 = codeFor(kFunc + 1);

  EJitCoreId::setCurrentForTest(1);
  pool.icacheFill(kFunc, fn1, id1, 1, pool.icacheBeginResolve());
  EJitCoreId::setCurrentForTest(2);
  pool.icacheFill(kFunc, fn2, id2, 1, pool.icacheBeginResolve());

  // Each core wrote its own partition, and only its own.
  EXPECT_EQ(cells[1], reinterpret_cast<uintptr_t>(fn1));
  EXPECT_EQ(cells[2], reinterpret_cast<uintptr_t>(fn2));
  for (uint32_t i = 0; i < D; ++i)
    if (i != 1 && i != 2)
      ASSERT_EQ(cells[i], 0u) << "cell " << i << " was written by no core";

  // A toggle on core 3 -- which never filled anything and owns neither
  // partition -- clears both. This is what a per-core table cannot do: core 1
  // and core 2 need not call into the runtime, or notice anything at all.
  EJitCoreId::setCurrentForTest(3);
  ASSERT_TRUE(pool.setInstanceEnabled(0, 7, true));
  EXPECT_EQ(cells[1], 0u);
  EXPECT_EQ(cells[2], 0u);
}

// The drain runs on EVERY setInstanceEnabled call, not only the one that moves
// the shared bit. N cores each bracket their own period-value writes over one
// shared bit, so a caller that LOST the CAS may still have rewritten its own
// copy -- and its peers' cells are just as stale. version[] moves only on the
// real transition, because runCompile DISCARDS an in-flight compile when it
// changes.
TEST_F(SharedTaskPoolTest, InlineCacheDrainsEvenWhenTheEnableBitDoesNotMove) {
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  constexpr uint32_t kFunc = 3;
  uintptr_t slot = 0;
  registerSlot(kFunc, &slot, 0);

  ASSERT_TRUE(pool.setInstanceEnabled(0, 5, true)); // first: flips the bit
  const uint32_t versionAfterFirst = state_->version[0][5].loadAcquire();
  const uint32_t drainsAfterFirst = pool.icacheDrainSeq();

  pool.icacheFill(kFunc, codeFor(kFunc), nullptr, 0, pool.icacheBeginResolve());
  ASSERT_NE(slot, 0u);

  // Second core activating the same instance: loses the CAS, changes no shared
  // state -- and still drains, because it may have rewritten its own period
  // values.
  EXPECT_FALSE(pool.setInstanceEnabled(0, 5, true));
  EXPECT_EQ(slot, 0u) << "a lost CAS must still drain";
  EXPECT_GT(pool.icacheDrainSeq(), drainsAfterFirst);
  EXPECT_EQ(state_->version[0][5].loadAcquire(), versionAfterFirst)
      << "version[] must not move without a real transition";
}

// A resolve that started BEFORE a drain must not put its result back
// afterwards: the pointer may be specialized for the period values the toggle
// just replaced, and nothing later would clear it again.
TEST_F(SharedTaskPoolTest, InlineCacheDropsAFillThatRacedADrain) {
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  constexpr uint32_t kFunc = 3;
  uintptr_t slot = 0;
  registerSlot(kFunc, &slot, 0);

  // Enter the taskpool (token taken), then a peer toggles a period, then the
  // resolve completes and tries to fill with the now-stale token.
  const uint64_t staleTok = pool.icacheBeginResolve();
  ASSERT_TRUE(pool.setInstanceEnabled(0, 5, true));
  pool.icacheFill(kFunc, codeFor(kFunc), nullptr, 0, staleTok);
  EXPECT_EQ(slot, 0u)
      << "a fill from a resolve older than the drain is dropped";

  void *out = nullptr;
  EXPECT_FALSE(pool.icacheTry(kFunc, nullptr, 0, &out));

  // The NEXT resolve takes a fresh token and fills normally.
  pool.icacheFill(kFunc, codeFor(kFunc), nullptr, 0, pool.icacheBeginResolve());
  EXPECT_TRUE(pool.icacheTry(kFunc, nullptr, 0, &out));
  EXPECT_EQ(out, codeFor(kFunc));

  // The drain brackets itself: it moves the sequence, and leaves no in-flight
  // count behind for the next resolve to trip over.
  const uint64_t before = pool.icacheBeginResolve();
  ASSERT_TRUE(pool.setInstanceEnabled(0, 6, true));
  const uint64_t after = pool.icacheBeginResolve();
  EXPECT_NE(after, kEJitIcacheNoResolve) << "drain left in-flight raised";
  EXPECT_NE(after, before);
}

// A fill with no usable token is dropped rather than accepted on the strength
// of a zero word. icacheBeginResolve() hands back kEJitIcacheNoResolve whenever
// it cannot vouch for the window (notably: a drain already in flight, whose
// reach over the table is unknown).
TEST_F(SharedTaskPoolTest, InlineCacheFillRequiresAValidResolveToken) {
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  constexpr uint32_t kFunc = 3;
  uintptr_t slot = 0;
  registerSlot(kFunc, &slot, 0);

  pool.icacheFill(kFunc, codeFor(kFunc), nullptr, 0, kEJitIcacheNoResolve);
  EXPECT_EQ(slot, 0u);

  const uint64_t tok = pool.icacheBeginResolve();
  EXPECT_NE(tok, kEJitIcacheNoResolve);
  pool.icacheFill(kFunc, codeFor(kFunc), nullptr, 0, tok);
  EXPECT_NE(slot, 0u);
}

// ejit_clear_cache() / ejit_invalidate() / a compile-mode change retire cached
// (identity -> fnPtr) mappings from outside the taskpool. The inline cache
// answers the same question with no epoch of its own, so it is emptied too.
TEST_F(SharedTaskPoolTest, InlineCacheDrainsOnRetireDispatchCache) {
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  constexpr uint32_t kFunc = 3;
  uintptr_t slot = 0;
  registerSlot(kFunc, &slot, 0);
  pool.icacheFill(kFunc, codeFor(kFunc), nullptr, 0, pool.icacheBeginResolve());
  ASSERT_NE(slot, 0u);

  pool.retireDispatchCache();
  EXPECT_EQ(slot, 0u);
}

// Tearing down the generation retires the code the cells point at. Draining
// here is what retires them on every core at once.
TEST_F(SharedTaskPoolTest, InlineCacheDrainsOnOwnerShutdown) {
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  constexpr uint32_t kFunc = 3;
  uintptr_t slot = 0;
  registerSlot(kFunc, &slot, 0);
  pool.icacheFill(kFunc, codeFor(kFunc), nullptr, 0, pool.icacheBeginResolve());
  ASSERT_NE(slot, 0u);

  pool.ownerShutdown();
  EXPECT_EQ(slot, 0u);
}

#endif // EJIT_SRE_SHARED_CODE_POINTERS

// numDims sizes the [D]^numDims array the drain walks, so an over-cap value
// would make the drain write far past the end of the wrapper's global. Reject
// the registration instead: the cell stays null and the taskpool serves every
// call.
TEST_F(SharedTaskPoolTest, InlineCacheRegistrationRejectsAnOverCapShape) {
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  uintptr_t cells[EJIT_ICACHE_DIM_SIZE] = {};
  EXPECT_EQ(ejitIcacheRegisterSlot(3, &cells[0], EJIT_ICACHE_MAX_DIMS + 1),
            EJitIcacheRegResult::Invalid);
  EXPECT_EQ(ejitIcacheRegisterSlot(3, nullptr, 1),
            EJitIcacheRegResult::Invalid);
  // Capacity, NOT a defect: callers must degrade rather than fail init.
  EXPECT_EQ(ejitIcacheRegisterSlot(EJIT_ICACHE_FUNC_SLOTS, &cells[0], 1),
            EJitIcacheRegResult::CapacityMiss);

  // Nothing was registered, so nothing can be served and -- the point of the
  // cap -- a drain has no over-sized array to walk.
  void *out = nullptr;
  EXPECT_FALSE(pool.icacheTry(3, nullptr, EJIT_ICACHE_MAX_DIMS + 1, &out));
  ASSERT_TRUE(pool.setInstanceEnabled(0, 5, true));

  // A shape at the cap is accepted.
  EXPECT_EQ(ejitIcacheRegisterSlot(3, &cells[0], 1), EJitIcacheRegResult::Ok);
}

#ifdef EJIT_SRE_SHARED_CODE_POINTERS
// Cross-core executability gate. A shared cell publishes the pointer to every
// core the instant it is written, so it may only be filled where a resolved
// fnPtr is callable on every core with no per-core work. Wiring per-core
// execute preparation (a prepareCode callback, or 4K-seal mode) makes that
// false, and the fill must decline rather than hand a peer an address it has
// not sealed.
// The fill does NOT depend on cross-core executability, and must not: every
// build the AOT probe is allowed in (EJIT_SRE_SHARED_CODE_POINTERS) wires
// either fourKSeal_ or prepareCodeFn_, so gating on icacheCrossCoreExecutable()
// here would leave the inline cache inert everywhere it is supposed to run.
//
// What makes a cell safe to jump to under per-core preparation is the
// deployment contract that cores drive disjoint dim identities: a core only
// reads cells it filled itself, after resolving through the taskpool, which is
// where it prepared the code. See the header.
TEST_F(SharedTaskPoolTest, InlineCacheFillsWhenCoresPrepareIndividually) {
  constexpr uint32_t kFunc = 3;
  constexpr uint32_t kInst = 2;
  void *fn = codeFor(kFunc);
  // A DIMENSIONED entry: the identity is what partitions the table, so this is
  // the shape the disjointness argument actually covers. (The 0-dim shape has
  // one shared scalar and is gated separately -- see the test below.)
  const EJitDimPair d[1] = {{0, kInst}};

  {
    EJitSharedTaskPool pool;
    bringUpOwner(pool);
    uintptr_t cells[EJIT_ICACHE_DIM_SIZE] = {};
    registerSlot(kFunc, cells, 1);
    ASSERT_TRUE(pool.icacheCrossCoreExecutable());
    pool.icacheFill(kFunc, fn, d, 1, pool.icacheBeginResolve());
    ASSERT_NE(cells[kInst], 0u)
        << "baseline: no per-core preparation, fill allowed";

    // Legacy 2M path: a wired prepareCode callback means each core makes the
    // pointer executable itself. The cache is still filled -- the core that
    // fills has already prepared, and disjointness keeps peers off this cell.
    PrepareLog prepare;
    pool.setPrepareCodeCallback(&mockPrepareCode, &prepare);
    EXPECT_FALSE(pool.icacheCrossCoreExecutable())
        << "a wired prepareCodeFn_ IS per-core work, so the platform state is "
           "still reported -- it is just not a fill gate for a dimensioned "
           "entry";
    cells[kInst] = 0;
    pool.icacheFill(kFunc, fn, d, 1, pool.icacheBeginResolve());
    EXPECT_NE(cells[kInst], 0u) << "prepareCode wired: fill must still happen";

    pool.setPrepareCodeCallback(nullptr, nullptr);
    cells[kInst] = 0;
    pool.icacheFill(kFunc, fn, d, 1, pool.icacheBeginResolve());
    EXPECT_NE(cells[kInst], 0u) << "callback unwired: fill unchanged";
    pool.ownerShutdown(); // release the blob so the 4K pool below can own it
  }

  // 4K-seal mode: the mode the production board runs. This is the case that was
  // silently disabling the whole feature.
  {
    ejitIcacheClearAll();
    FourKLog fourK;
    RangeCtx range;
    EJitSharedTaskPool sealPool;
    bringUpOwner4K(sealPool, fourK, range);
    uintptr_t cells[EJIT_ICACHE_DIM_SIZE] = {};
    registerSlot(kFunc, cells, 1);
    // 4K seal is no longer counted as per-core preparation: the seal acts on an
    // address space every core translates through, so it does not make a
    // resolved pointer core-local.
    EXPECT_TRUE(sealPool.icacheCrossCoreExecutable());
    sealPool.icacheFill(kFunc, fn, d, 1, sealPool.icacheBeginResolve());
    EXPECT_NE(cells[kInst], 0u)
        << "4K-seal mode: fill must happen, or the inline cache "
           "is dead on every real target";
  }
}

// A 0-dim entry has ONE cell and no identity to partition it by, so the
// disjointness contract cannot cover it: core B necessarily reads the cell core
// A wrote. Under per-core execute preparation that means B branches to a page
// it never sealed, on its very first call, without entering the taskpool. The
// shared scalar is therefore allowed ONLY where a resolved pointer is callable
// everywhere the instant it exists.
TEST_F(SharedTaskPoolTest,
       InlineCacheDeclinesScalarFillWhenCoresPrepareIndividually) {
  constexpr uint32_t kFunc = 6;
  void *fn = codeFor(kFunc);

  // Legacy whole-2MiB path: a wired prepareCodeFn_ is real per-core work, so a
  // pointer one core resolved is NOT callable on a peer until that peer
  // prepares. The 0-dim shape has one cell and no identity to partition it by,
  // so core B necessarily reads what core A wrote -- decline.
  {
    ejitIcacheClearAll();
    EJitSharedTaskPool coreA;
    bringUpOwner(coreA);
    PrepareLog prepare;
    coreA.setPrepareCodeCallback(&mockPrepareCode, &prepare);
    uintptr_t scalar = 0;
    registerSlot(kFunc, &scalar, 0);
    ASSERT_FALSE(coreA.icacheCrossCoreExecutable());

    coreA.icacheFill(kFunc, fn, nullptr, 0, coreA.icacheBeginResolve());
    EXPECT_EQ(scalar, 0u)
        << "0-dim cell is shared by every core: filling it under per-core "
           "preparation publishes code core B has not prepared";

    // Core B binds the same blob and the same (still empty) table. Its probe
    // must miss, so the call goes to the taskpool, which prepares for B. The
    // gate reaches B through the SHARED icachePerCorePrepare, not through B's
    // own (unset) callback.
    EJitCoreId::setCurrentForTest(1);
    EJitSharedTaskPool coreB;
    coreB.bind(coreA.state());
    EXPECT_FALSE(coreB.icacheCrossCoreExecutable());
    void *out = reinterpret_cast<void *>(0x1234);
    EXPECT_FALSE(coreB.icacheTry(kFunc, nullptr, 0, &out));
    EXPECT_EQ(out, nullptr);
    coreB.icacheFill(kFunc, fn, nullptr, 0, coreB.icacheBeginResolve());
    EXPECT_EQ(scalar, 0u) << "a peer must not arm the shared scalar either";
    EJitCoreId::setCurrentForTest(0);
    coreA.ownerShutdown();
  }

  // 4K-seal mode: NOT per-core preparation. The seal acts on an address space
  // every core translates through, so a resolved pointer is callable everywhere
  // and the shared scalar is sound. Counting the seal here left every 0-dim
  // entry on the full taskpool path on the only platform the cache ships on.
  {
    ejitIcacheClearAll();
    FourKLog fourK;
    RangeCtx range;
    EJitSharedTaskPool sealPool;
    bringUpOwner4K(sealPool, fourK, range);
    uintptr_t scalar = 0;
    registerSlot(kFunc, &scalar, 0);
    ASSERT_TRUE(sealPool.icacheCrossCoreExecutable());
    sealPool.icacheFill(kFunc, fn, nullptr, 0, sealPool.icacheBeginResolve());
    EXPECT_NE(scalar, 0u)
        << "4K seal must not block the 0-dim fill, or f_0-shaped entries never "
           "reach the inline cache on the production board";
    sealPool.ownerShutdown();
  }

  // No preparation of any kind: unchanged, the shared scalar fills.
  {
    ejitIcacheClearAll();
    EJitSharedTaskPool pool;
    bringUpOwner(pool);
    uintptr_t scalar = 0;
    registerSlot(kFunc, &scalar, 0);
    ASSERT_TRUE(pool.icacheCrossCoreExecutable());
    pool.icacheFill(kFunc, fn, nullptr, 0, pool.icacheBeginResolve());
    EXPECT_NE(scalar, 0u)
        << "no per-core preparation: the shared scalar is safe and must fill";
  }
}

// Safety gate: wiring a releaser means code may be freed, and the cache does no
// HP-scan retire, so it auto-disables (icacheTry always misses, icacheFill
// no-op) to avoid UAF. Unwiring the releaser re-enables it.
TEST_F(SharedTaskPoolTest, InlineCacheAutoDisablesWhenReclamationWired) {
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  constexpr uint32_t kFunc = 3;
  uintptr_t slot = 0;
  registerSlot(kFunc, &slot, 0);
  void *fn = codeFor(kFunc);
  void *out = nullptr;

  // Before a releaser: fill -> hit.
  pool.icacheFill(kFunc, fn, nullptr, 0, pool.icacheBeginResolve());
  EXPECT_TRUE(pool.icacheTry(kFunc, nullptr, 0, &out));
  EXPECT_EQ(out, fn);

  // Wire a releaser: icache auto-disables (miss + no-op fill).
  ReleaseLog rel;
  pool.setReleaser(&mockRelease, &rel);
  EXPECT_FALSE(pool.icacheTry(kFunc, nullptr, 0, &out));
  EXPECT_EQ(out, nullptr);
  pool.icacheFill(kFunc, fn, nullptr, 0,
                  pool.icacheBeginResolve()); // no-op: the gate blocks the fill
  EXPECT_FALSE(pool.icacheTry(kFunc, nullptr, 0, &out));
  EXPECT_EQ(out, nullptr);

  // Unwire the releaser: the gate re-opens; fill -> hit works again. Wiring the
  // releaser drained the table (retireDispatchCache), so this models a FRESH
  // resolve -- in production every fill is preceded by an entry-point arm.
  pool.setReleaser(nullptr, nullptr);
  pool.icacheFill(kFunc, fn, nullptr, 0, pool.icacheBeginResolve());
  EXPECT_TRUE(pool.icacheTry(kFunc, nullptr, 0, &out));
  EXPECT_EQ(out, fn);
}

// A drain walks every cell of every registered slot. At bring-up nothing is
// cached yet, so that walk writes 0 over 0 -- and there is one per
// ejit_activate per core, which on a 22-core image with five slots at dims 0..4
// is ~12M pointless stores to shared memory. icacheArmed lets a drain skip the
// walk entirely until something is actually cached.
//
// What must NOT happen is a skip that strands a live cell, so this pins both
// halves: the skip when cold, and the walk once armed.
TEST_F(SharedTaskPoolTest, DrainSkipsTheWalkUntilSomethingIsCached) {
  ejitIcacheClearAll();
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  auto *st = pool.state();
  constexpr uint32_t kFunc = 3;
  constexpr uint32_t kInst = 2;
  uintptr_t cells[EJIT_ICACHE_DIM_SIZE] = {};
  registerSlot(kFunc, cells, 1);
  const EJitDimPair d[1] = {{0, kInst}};

  // Cold: nothing armed, so a toggle must not walk. Poison a cell behind the
  // runtime's back -- a drain that walked would clear it.
  ASSERT_EQ(st->icacheArmed.loadAcquire(), 0u);
  cells[7] = 0xDEADBEEF;
  ASSERT_TRUE(pool.setInstanceEnabled(0, 1, true));
  EXPECT_EQ(cells[7], 0xDEADBEEFu)
      << "a cold drain must skip the walk, not zero the table";
  // The sequence still moves: a resolve in flight must still see a drain.
  EXPECT_EQ(st->icacheArmed.loadAcquire(), 0u);
  cells[7] = 0;

  // A fill arms the table.
  const uint32_t seqBefore = pool.icacheDrainSeq();
  pool.icacheFill(kFunc, codeFor(kFunc), d, 1, pool.icacheBeginResolve());
  ASSERT_NE(cells[kInst], 0u);
  EXPECT_EQ(st->icacheArmed.loadAcquire(), 1u)
      << "icacheFill must arm before it publishes";
  EXPECT_GT(pool.icacheDrainSeq(), seqBefore - 1u);

  // Armed: the next drain walks and empties the cell, then disarms.
  ASSERT_TRUE(pool.setInstanceEnabled(0, 2, true));
  EXPECT_EQ(cells[kInst], 0u) << "an armed drain must still clear the table";
  EXPECT_EQ(st->icacheArmed.loadAcquire(), 0u)
      << "a completed walk must disarm, or every later drain walks for nothing";

  // And it re-arms on the next fill, so the optimization is not one-shot.
  pool.icacheFill(kFunc, codeFor(kFunc), d, 1, pool.icacheBeginResolve());
  EXPECT_EQ(st->icacheArmed.loadAcquire(), 1u);
  ASSERT_TRUE(pool.setInstanceEnabled(0, 3, true));
  EXPECT_EQ(cells[kInst], 0u);

  ejitIcacheClearAll();
}

// Wiring a releaser is ONE invalidation event and must cost one drain.
// retireDispatchCache() already empties the cell table, so an extra explicit
// icacheDrainAll() next to it walked every slot twice and moved icacheDrainSeq
// by two -- which also invalidates twice as many in-flight resolve tokens as
// the event actually justifies.
TEST_F(SharedTaskPoolTest, WiringAReleaserDrainsExactlyOnce) {
  ejitIcacheClearAll();
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  constexpr uint32_t kFunc = 3;
  uintptr_t cells[EJIT_ICACHE_DIM_SIZE] = {};
  registerSlot(kFunc, cells, 1);
  const EJitDimPair d[1] = {{0, 1}};
  pool.icacheFill(kFunc, codeFor(kFunc), d, 1, pool.icacheBeginResolve());
  ASSERT_NE(cells[1], 0u);

  const uint32_t before = pool.icacheDrainSeq();
  ReleaseLog rel;
  pool.setReleaser(&mockRelease, &rel);
  EXPECT_EQ(cells[1], 0u) << "the table must still be drained";
  EXPECT_EQ(pool.icacheDrainSeq(), before + 1u)
      << "one event, one drain: retireDispatchCache already drains";

  // Unwiring is not an invalidation event and must not drain at all.
  const uint32_t afterWire = pool.icacheDrainSeq();
  pool.setReleaser(nullptr, nullptr);
  EXPECT_EQ(pool.icacheDrainSeq(), afterWire);

  ejitIcacheClearAll();
}

// bind() and setReleaser() both reconcile this facade's contribution to the
// shared releaser count, so a facade that is bound more than once -- or wired
// and then re-bound -- must still count exactly one. Double counting leaves the
// count stuck above zero and the cache disabled with no way back.
TEST_F(SharedTaskPoolTest, ReleaserCountIsIdempotentAcrossRebind) {
  ejitIcacheClearAll();
  EJitSharedTaskPool owner;
  bringUpOwner(owner);
  constexpr uint32_t kFunc = 3;
  uintptr_t cells[EJIT_ICACHE_DIM_SIZE] = {};
  registerSlot(kFunc, cells, 1);
  const EJitDimPair d[1] = {{0, 1}};

  ReleaseLog rel;
  EJitSharedTaskPool peer;
  peer.setReleaser(&mockRelease, &rel); // wired BEFORE binding
  peer.bind(owner.state());
  peer.bind(owner.state()); // re-bind: must not count twice
  peer.bind(owner.state());

  owner.icacheFill(kFunc, codeFor(kFunc), d, 1, owner.icacheBeginResolve());
  EXPECT_EQ(cells[1], 0u) << "peer's releaser must disable the shared table";

  // One unwire must therefore be enough to re-open it.
  peer.setReleaser(nullptr, nullptr);
  owner.icacheFill(kFunc, codeFor(kFunc), d, 1, owner.icacheBeginResolve());
  EXPECT_NE(cells[1], 0u)
      << "count was incremented more than once for a single facade";

  ejitIcacheClearAll();
}

// The reclamation gate must live in the BLOB, not in the facade that wired the
// releaser. One table backs every core and the AOT probe consults no gate at
// all, so if the disable state were core-private a peer facade -- whose own
// flag is still clear -- could refill the cells the owner just drained, and the
// owner would then reclaim code another core is still calling.
//
// Single-pool tests cannot see this: it takes two facades over one blob.
TEST_F(SharedTaskPoolTest, InlineCacheReclamationGateIsSharedAcrossFacades) {
  ejitIcacheClearAll();
  EJitSharedTaskPool owner;
  bringUpOwner(owner);
  constexpr uint32_t kFunc = 5;
  constexpr uint32_t kInst = 1;
  // A dimensioned entry, so the 0-dim platform gate is not what is under test.
  uintptr_t cells[EJIT_ICACHE_DIM_SIZE] = {};
  registerSlot(kFunc, cells, 1);
  const EJitDimPair d[1] = {{0, kInst}};
  void *fn = codeFor(kFunc);

  // A second facade over the SAME blob, as a peer core would have.
  EJitSharedTaskPool peer;
  peer.bind(owner.state());

  // Baseline: no releaser anywhere, so the peer may fill.
  peer.icacheFill(kFunc, fn, d, 1, peer.icacheBeginResolve());
  ASSERT_NE(cells[kInst], 0u) << "baseline: no releaser, peer fill allowed";

  // The OWNER wires a releaser. Two things must follow, and neither of them is
  // visible to the peer's own icacheReclamationSafe_, which is still true.
  ReleaseLog rel;
  owner.setReleaser(&mockRelease, &rel);
  EXPECT_EQ(cells[kInst], 0u)
      << "wiring a releaser must drain the shared table, not just block fills";

  peer.icacheFill(kFunc, fn, d, 1, peer.icacheBeginResolve());
  EXPECT_EQ(cells[kInst], 0u)
      << "a peer facade must not re-arm a table the owner disabled";

  // Unwiring the last releaser re-opens the gate for every facade.
  owner.setReleaser(nullptr, nullptr);
  peer.icacheFill(kFunc, fn, d, 1, peer.icacheBeginResolve());
  EXPECT_NE(cells[kInst], 0u)
      << "gate must re-open once the last releaser is gone";

  // And the count is what re-opens it, not the last writer: with the PEER
  // holding a releaser, the owner unwiring its own must leave the cache shut.
  peer.setReleaser(&mockRelease, &rel);
  owner.setReleaser(&mockRelease, &rel);
  owner.setReleaser(nullptr, nullptr);
  cells[kInst] = 0;
  owner.icacheFill(kFunc, fn, d, 1, owner.icacheBeginResolve());
  EXPECT_EQ(cells[kInst], 0u)
      << "one facade unwiring must not re-arm while another still holds one";
  peer.setReleaser(nullptr, nullptr);
  owner.icacheFill(kFunc, fn, d, 1, owner.icacheBeginResolve());
  EXPECT_NE(cells[kInst], 0u) << "last releaser gone: gate re-opens";

  ejitIcacheClearAll();
}

// setInstanceEnabled() does not require Ready, so a peer drain can still be
// walking cells when the owner shuts down and a new owner claims the blob. The
// exact interleaving that used to corrupt the protocol:
//
//   peer:      icacheDrainsInFlight.fetchAdd(1), starts walking
//   old owner: publishes Uninitialized
//   new owner: claims the blob and clears the counter
//   peer:      finishes and fetchSub(1)  ->  0 - 1  ==  UINT32_MAX
//
// After that icacheBeginResolve() refuses every token forever -- it declines
// while any drain is in flight -- and no later drain can repair the count,
// since each one is +1 then -1. The inline cache is then permanently dead with
// no diagnostic.
//
// Two things prevent it. The new owner clears the counter only AFTER publishing
// the new generation, and a drain retires its increment only if the generation
// is still the one it announced under.
TEST_F(SharedTaskPoolTest, ReinitCannotUnderflowAStragglerDrainCounter) {
  ejitIcacheClearAll();
  EJitSharedTaskPool owner;
  bringUpOwner(owner);
  auto *st = owner.state();
  const uint32_t staleGen = st->generation.loadAcquire();

  // A peer drain announces itself and begins walking. This is exactly the first
  // half of icacheDrainAll().
  st->icacheDrainsInFlight.fetchAdd(1);
  ASSERT_EQ(st->icacheDrainsInFlight.loadAcquire(), 1u);
  // While it is in flight nothing may resolve -- the drain's reach is unknown.
  EXPECT_EQ(owner.icacheBeginResolve(), kEJitIcacheNoResolve);

  // The owner hands the blob over and a new owner claims it, mid-walk.
  owner.ownerShutdown();
  EJitSharedTaskPool nextOwner;
  bringUpOwner(nextOwner);
  ASSERT_EQ(nextOwner.state(), st) << "same blob, new generation";
  const uint32_t freshGen = st->generation.loadAcquire();
  ASSERT_NE(freshGen, staleGen);
  EXPECT_EQ(st->icacheDrainsInFlight.loadAcquire(), 0u)
      << "re-init must discard the straggler's increment";

  // Now the straggler finishes, through the real retire path, still stamped
  // with the generation it started under.
  ejitIcacheRetireDrain(st, staleGen);
  EXPECT_EQ(st->icacheDrainsInFlight.loadAcquire(), 0u)
      << "a straggler from a dead generation must not decrement";

  // The observable consequence: resolves still get tokens and fills still land.
  const uint64_t token = nextOwner.icacheBeginResolve();
  ASSERT_NE(token, kEJitIcacheNoResolve)
      << "the counter underflowed: every resolve is refused from here on";
  constexpr uint32_t kFunc = 4;
  constexpr uint32_t kInst = 3;
  uintptr_t cells[EJIT_ICACHE_DIM_SIZE] = {};
  registerSlot(kFunc, cells, 1);
  const EJitDimPair d[1] = {{0, kInst}};
  nextOwner.icacheFill(kFunc, codeFor(kFunc), d, 1,
                       nextOwner.icacheBeginResolve());
  EXPECT_NE(cells[kInst], 0u) << "the cache must still work after the re-init";

  // A retire stamped with the CURRENT generation still decrements, so the
  // generation check has not simply disabled the accounting.
  st->icacheDrainsInFlight.fetchAdd(1);
  ejitIcacheRetireDrain(st, freshGen);
  EXPECT_EQ(st->icacheDrainsInFlight.loadAcquire(), 0u);

  // And it saturates: an unmatched retire cannot drive the count negative.
  ejitIcacheRetireDrain(st, freshGen);
  EXPECT_EQ(st->icacheDrainsInFlight.loadAcquire(), 0u)
      << "retire must saturate at zero, never wrap";

  ejitIcacheClearAll();
}

// Multi-version: a 2-dim icache holds one fnPtr per dim identity, so different
// (i,j) combos serve different specializations. Distinct identities fill
// distinct cells; a shape mismatch misses; and a drain clears every identity,
// not just the one the draining core happened to use.
TEST_F(SharedTaskPoolTest, InlineCacheMultiVersion) {
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  constexpr uint32_t kFunc = 3;
  // A 2-dim [D][D] table (D = EJIT_ICACHE_DIM_SIZE), zero-initialized. The
  // runtime reaches cells through a base pointer + linearized index.
  constexpr uint32_t D = EJIT_ICACHE_DIM_SIZE;
  uintptr_t slots[D][D] = {};
  registerSlot(kFunc, &slots[0][0], 2);

  void *fn00 = codeFor(kFunc);
  void *fn01 = codeFor(kFunc + 1);
  void *fn10 = codeFor(kFunc + 2);
  EJitDimPair id00[2] = {{0, 0}, {0, 0}};
  EJitDimPair id01[2] = {{0, 0}, {0, 1}};
  EJitDimPair id10[2] = {{0, 1}, {0, 0}};
  void *out = nullptr;

  // Cold: every identity misses (cells start empty).
  EXPECT_FALSE(pool.icacheTry(kFunc, id00, 2, &out));
  EXPECT_FALSE(pool.icacheTry(kFunc, id01, 2, &out));

  // Fill each identity with its own fnPtr.
  pool.icacheFill(kFunc, fn00, id00, 2, pool.icacheBeginResolve());
  pool.icacheFill(kFunc, fn01, id01, 2, pool.icacheBeginResolve());
  pool.icacheFill(kFunc, fn10, id10, 2, pool.icacheBeginResolve());

  // Each identity serves its OWN fnPtr (multi-version: no cross-contamination).
  EXPECT_TRUE(pool.icacheTry(kFunc, id00, 2, &out));
  EXPECT_EQ(out, fn00);
  EXPECT_TRUE(pool.icacheTry(kFunc, id01, 2, &out));
  EXPECT_EQ(out, fn01);
  EXPECT_TRUE(pool.icacheTry(kFunc, id10, 2, &out));
  EXPECT_EQ(out, fn10);

  // Re-fill of (0,0) with the same pointer leaves the served pointer alone.
  pool.icacheFill(kFunc, fn00, id00, 2, pool.icacheBeginResolve());
  EXPECT_TRUE(pool.icacheTry(kFunc, id00, 2, &out));
  EXPECT_EQ(out, fn00);

  // Shape mismatch (caller numDims != registered 2): miss, no OOB access.
  EXPECT_FALSE(pool.icacheTry(kFunc, id00, 1, &out));
  EXPECT_FALSE(pool.icacheTry(kFunc, id00, 0, &out));

  // A drain walks the whole [D][D] table: every identity is cleared, wherever
  // in the array it sits.
  ASSERT_TRUE(pool.setInstanceEnabled(0, 5, true));
  EXPECT_FALSE(pool.icacheTry(kFunc, id00, 2, &out));
  EXPECT_FALSE(pool.icacheTry(kFunc, id01, 2, &out));
  EXPECT_FALSE(pool.icacheTry(kFunc, id10, 2, &out));
  for (uint32_t i = 0; i < D; ++i)
    for (uint32_t j = 0; j < D; ++j)
      ASSERT_EQ(slots[i][j], 0u) << "cell [" << i << "][" << j << "] survived";
}

//===----------------------------------------------------------------------===//
// Sentinel-form slots: the branchless wrapper.
//
// For NumDims <= 2 the AOT pass defines the cell table
// pre-filled with &MissFn and the wrapper is load + musttail BLR with no null
// guard, so a cell holding 0 is a crash, not a miss. The runtime's side of
// that contract: whatever path empties a cell writes the slot's registered
// missFn back, and icacheTry reports the sentinel as a miss. Guarded slots
// (3D/4D, timing - registered with a null missFn) keep the historical 0.
//===----------------------------------------------------------------------===//

namespace {
// A stand-in for the AOT-generated <name>_miss: the runtime only stores and
// compares the address, so any stable non-null function address models it.
// C++ has no implicit function-pointer -> void* conversion (and the cast is
// not a constant expression), so both forms come from these helpers.
void testMissFn() {}
const void *testSentinelPtr() {
  return reinterpret_cast<const void *>(&testMissFn);
}
uintptr_t testSentinel() { return reinterpret_cast<uintptr_t>(&testMissFn); }
} // namespace

// The full sentinel lifecycle: definition-time sentinel -> miss; fill -> hit;
// period toggle -> SENTINEL back (never 0); refill -> hit again.
TEST_F(SharedTaskPoolTest, InlineCacheSentinelDrainsToMissFn) {
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  constexpr uint32_t kFunc = 3;
  // The cell as the image loader places it: DEFINED as &MissFn. 0D here; the
  // multi-dim walk is pinned below.
  uintptr_t slot = testSentinel();
  registerSlot(kFunc, &slot, 0, testSentinelPtr());
  void *fn = codeFor(kFunc);
  void *out = nullptr;

  // The sentinel IS a miss: icacheTry reports it with *outFn cleared.
  EXPECT_FALSE(pool.icacheTry(kFunc, nullptr, 0, &out));
  EXPECT_EQ(out, nullptr);

  // A resolve fills over the sentinel and serves.
  pool.icacheFill(kFunc, fn, nullptr, 0, pool.icacheBeginResolve());
  EXPECT_TRUE(pool.icacheTry(kFunc, nullptr, 0, &out));
  EXPECT_EQ(out, fn);

  // A period toggle empties the cell back to the SENTINEL. This is the
  // load-bearing assertion of the branchless wrapper: the probe BLRs the cell
  // unconditionally, so 0 here would be a jump to null.
  ASSERT_TRUE(pool.setInstanceEnabled(0, 5, true));
  EXPECT_EQ(slot, testSentinel())
      << "drain must empty a sentinel slot to &MissFn";
  EXPECT_FALSE(pool.icacheTry(kFunc, nullptr, 0, &out));

  // Not poisoned: a fresh resolve refills and serves again.
  pool.icacheFill(kFunc, fn, nullptr, 0, pool.icacheBeginResolve());
  EXPECT_TRUE(pool.icacheTry(kFunc, nullptr, 0, &out));
  EXPECT_EQ(out, fn);
}

// A stale-token fill DECLINES before storing, so it must leave the sentinel
// the drain just wrote in place -- it must not zero the cell either.
TEST_F(SharedTaskPoolTest, InlineCacheSentinelDeclinesLeaveTheDrainValue) {
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  constexpr uint32_t kFunc = 3;
  uintptr_t slot = testSentinel();
  registerSlot(kFunc, &slot, 0, testSentinelPtr());

  // Arm the table with a live fill, so the toggle's drain below actually
  // walks (an unarmed drain skips the walk -- there is nothing to empty).
  pool.icacheFill(kFunc, codeFor(kFunc), nullptr, 0, pool.icacheBeginResolve());
  ASSERT_NE(slot, testSentinel());

  const uint64_t staleTok = pool.icacheBeginResolve();
  ASSERT_TRUE(pool.setInstanceEnabled(0, 5, true)); // drain -> sentinel
  EXPECT_EQ(slot, testSentinel());
  pool.icacheFill(kFunc, codeFor(kFunc), nullptr, 0, staleTok); // declines
  EXPECT_EQ(slot, testSentinel())
      << "a declined fill must leave the drain's sentinel untouched";
  void *out = nullptr;
  EXPECT_FALSE(pool.icacheTry(kFunc, nullptr, 0, &out));
}

// The retract: a drain that begins after the fill's pre-store checks pass but
// before its re-validation. Reached deterministically through the test-only
// midpoint hook (the production interleave is a preempting peer core). The
// retracted cell must hold the SENTINEL, not 0 -- same contract as the drain.
TEST_F(SharedTaskPoolTest, InlineCacheSentinelFillRetractWritesMissFn) {
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  constexpr uint32_t kFunc = 3;
  uintptr_t slot = testSentinel();
  registerSlot(kFunc, &slot, 0, testSentinelPtr());

  // Fire a period toggle from inside the fill, between the store and the
  // re-validation -- exactly where a preempting peer's drain lands.
  pool.setIcacheFillMidpointForTest(
      [](void *ctx) {
        static_cast<EJitSharedTaskPool *>(ctx)->setInstanceEnabled(0, 5, true);
      },
      &pool);
  pool.icacheFill(kFunc, codeFor(kFunc), nullptr, 0, pool.icacheBeginResolve());
  pool.setIcacheFillMidpointForTest(nullptr, nullptr);

  EXPECT_EQ(slot, testSentinel())
      << "a retracted fill must reset the cell to &MissFn, not 0";
  void *out = nullptr;
  EXPECT_FALSE(pool.icacheTry(kFunc, nullptr, 0, &out));
}

// The same retract with a GUARDED slot (null missFn): the empty value stays 0.
// One seam, both forms - the retract picks its value from the registration.
TEST_F(SharedTaskPoolTest, InlineCacheGuardedFillRetractStillWritesZero) {
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  constexpr uint32_t kFunc = 3;
  uintptr_t slot = 0;
  registerSlot(kFunc, &slot, 0); // guarded form: no missFn

  pool.setIcacheFillMidpointForTest(
      [](void *ctx) {
        static_cast<EJitSharedTaskPool *>(ctx)->setInstanceEnabled(0, 5, true);
      },
      &pool);
  pool.icacheFill(kFunc, codeFor(kFunc), nullptr, 0, pool.icacheBeginResolve());
  pool.setIcacheFillMidpointForTest(nullptr, nullptr);

  EXPECT_EQ(slot, 0u) << "a guarded slot's retract keeps the historical 0";
}

// A multi-dim (2D) sentinel table: the drain walks every cell writing the
// sentinel, wherever the filled identities sit.
TEST_F(SharedTaskPoolTest, InlineCacheSentinelDrainsEveryCellOfAMultiDimTable) {
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  constexpr uint32_t kFunc = 3;
  constexpr uint32_t D = EJIT_ICACHE_DIM_SIZE;
  // The [D][D] table as defined: every cell &MissFn.
  uintptr_t slots[D][D];
  for (uint32_t i = 0; i < D; ++i)
    for (uint32_t j = 0; j < D; ++j)
      slots[i][j] = testSentinel();
  registerSlot(kFunc, &slots[0][0], 2, testSentinelPtr());

  EJitDimPair id01[2] = {{0, 0}, {0, 1}};
  EJitDimPair id10[2] = {{0, 1}, {0, 0}};
  void *out = nullptr;

  EXPECT_FALSE(pool.icacheTry(kFunc, id01, 2, &out));
  pool.icacheFill(kFunc, codeFor(kFunc), id01, 2, pool.icacheBeginResolve());
  pool.icacheFill(kFunc, codeFor(kFunc + 1), id10, 2,
                  pool.icacheBeginResolve());
  EXPECT_EQ(slots[0][1], reinterpret_cast<uintptr_t>(codeFor(kFunc)));
  EXPECT_EQ(slots[1][0], reinterpret_cast<uintptr_t>(codeFor(kFunc + 1)));

  ASSERT_TRUE(pool.setInstanceEnabled(0, 5, true));
  for (uint32_t i = 0; i < D; ++i)
    for (uint32_t j = 0; j < D; ++j)
      ASSERT_EQ(slots[i][j], testSentinel())
          << "cell [" << i << "][" << j << "] must drain to &MissFn";
  EXPECT_FALSE(pool.icacheTry(kFunc, id01, 2, &out));
  EXPECT_FALSE(pool.icacheTry(kFunc, id10, 2, &out));
}

// One drain, two forms: a sentinel slot and a guarded slot registered side by
// side empty to their own values. The registration is the ONLY thing that
// decides the empty value - a guarded slot next to a sentinel one must not
// inherit the sentinel.
TEST_F(SharedTaskPoolTest, InlineCacheGuardedSlotStillDrainsToZero) {
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  constexpr uint32_t kSentinelFunc = 3;
  constexpr uint32_t kGuardedFunc = 4;
  uintptr_t sentinelSlot = testSentinel();
  uintptr_t guardedSlot = 0;
  registerSlot(kSentinelFunc, &sentinelSlot, 0, testSentinelPtr());
  registerSlot(kGuardedFunc, &guardedSlot, 0); // guarded: null missFn

  pool.icacheFill(kSentinelFunc, codeFor(kSentinelFunc), nullptr, 0,
                  pool.icacheBeginResolve());
  pool.icacheFill(kGuardedFunc, codeFor(kGuardedFunc), nullptr, 0,
                  pool.icacheBeginResolve());
  ASSERT_EQ(sentinelSlot, reinterpret_cast<uintptr_t>(codeFor(kSentinelFunc)));
  ASSERT_EQ(guardedSlot, reinterpret_cast<uintptr_t>(codeFor(kGuardedFunc)));

  ASSERT_TRUE(pool.setInstanceEnabled(0, 5, true));
  EXPECT_EQ(sentinelSlot, testSentinel());
  EXPECT_EQ(guardedSlot, 0u);
  void *out = nullptr;
  EXPECT_FALSE(pool.icacheTry(kSentinelFunc, nullptr, 0, &out));
  EXPECT_FALSE(pool.icacheTry(kGuardedFunc, nullptr, 0, &out));
}

// ejitIcacheClearAll() retires the registration wholesale: re-registering the
// same funcIndex as a guarded slot must not inherit the stale missFn (a drain
// would then write &MissFn into a wrapper that null-checks 0 - harmless to
// execution, but the sentinel-vs-0 contract would be lying).
TEST_F(SharedTaskPoolTest, InlineCacheClearAllDropsTheSentinelRegistration) {
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  constexpr uint32_t kFunc = 3;
  uintptr_t slot = 0;
  registerSlot(kFunc, &slot, 0, testSentinelPtr());
  pool.icacheFill(kFunc, codeFor(kFunc), nullptr, 0, pool.icacheBeginResolve());
  ASSERT_NE(slot, 0u);

  ejitIcacheClearAll();
  slot = 0;
  registerSlot(kFunc, &slot, 0); // re-register guarded
  pool.icacheFill(kFunc, codeFor(kFunc), nullptr, 0, pool.icacheBeginResolve());
  ASSERT_NE(slot, 0u);
  ASSERT_TRUE(pool.setInstanceEnabled(0, 5, true));
  EXPECT_EQ(slot, 0u) << "clearAll must drop the missFn, not leak it";
}
#endif // EJIT_SRE_SHARED_CODE_POINTERS

//===----------------------------------------------------------------------===//
// Per-core L0 dispatch cache
//
// Nothing on the hit path re-checks what makes it safe, so each invariant is
// pinned here. Getting one wrong yields a stale or dangling code pointer, which
// no value assertion elsewhere would catch.
//===----------------------------------------------------------------------===//

namespace {
/// Process-globals standing in for core-private storage: no test may inherit
/// them from the one before it.
void resetL0ForTest() {
  for (uint32_t i = 0; i < kEJitL0Slots; ++i)
    gEJitL0[i] = EJitL0Entry{};
  gEJitL0State = nullptr;
}
} // namespace

TEST_F(SharedTaskPoolTest, L0ServesARepeatDispatch) {
  resetL0ForTest();
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  const uint32_t kFunc = 3;
  const EJitDimPair dims[1] = {{0, 1}};

  void *out = nullptr;
  EXPECT_FALSE(pool.l0Try(kFunc, dims, 1, &out)) << "cold table must miss";

  pool.l0Fill(kFunc, codeFor(kFunc), dims, 1);
  EXPECT_TRUE(pool.l0Try(kFunc, dims, 1, &out));
  EXPECT_EQ(out, codeFor(kFunc));

  // A different identity must miss, not return the wrong pointer.
  const EJitDimPair other[1] = {{0, 2}};
  EXPECT_FALSE(pool.l0Try(kFunc, other, 1, &out));
}

TEST_F(SharedTaskPoolTest, L0RetiredByPublishAndByVersionChange) {
  resetL0ForTest();
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  const uint32_t kFunc = 4;
  const EJitDimPair dims[1] = {{0, 1}};
  void *out = nullptr;

  pool.l0Fill(kFunc, codeFor(kFunc), dims, 1);
  ASSERT_TRUE(pool.l0Try(kFunc, dims, 1, &out));

  publish(pool, 9);
  EXPECT_FALSE(pool.l0Try(kFunc, dims, 1, &out))
      << "publish must retire the L0";

  pool.l0Fill(kFunc, codeFor(kFunc), dims, 1);
  ASSERT_TRUE(pool.l0Try(kFunc, dims, 1, &out));

  // L0 entries carry no version of their own.
  pool.setInstanceEnabled(0, 1, true);
  EXPECT_FALSE(pool.l0Try(kFunc, dims, 1, &out))
      << "version change must retire the L0";
}

TEST_F(SharedTaskPoolTest, L0RetiredByExplicitFlush) {
  resetL0ForTest();
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  const uint32_t kFunc = 5;
  const EJitDimPair dims[1] = {{0, 1}};
  void *out = nullptr;

  pool.l0Fill(kFunc, codeFor(kFunc), dims, 1);
  ASSERT_TRUE(pool.l0Try(kFunc, dims, 1, &out));

  // ejit_clear_cache() / ejit_invalidate() / a compile-mode change reach the
  // L0 only through this hook.
  pool.retireDispatchCache();
  EXPECT_FALSE(pool.l0Try(kFunc, dims, 1, &out));
}

TEST_F(SharedTaskPoolTest, L0EntryIsNotServedToAnotherCore) {
  resetL0ForTest();
  EJitSharedTaskPool owner;
  bringUpOwner(owner, /*codeSharing=*/true);
  const uint32_t kFunc = 6;
  const EJitDimPair dims[1] = {{0, 1}};
  void *out = nullptr;

  EJitCoreId::setCurrentForTest(0);
  owner.l0Fill(kFunc, codeFor(kFunc), dims, 1);
  ASSERT_TRUE(owner.l0Try(kFunc, dims, 1, &out));

  // Cannot arise on hardware (core-private table), but can where cores are
  // simulated: a peer taking the owner's entry would skip peerPrepareSlot().
  EJitCoreId::setCurrentForTest(1);
  EXPECT_FALSE(owner.l0Try(kFunc, dims, 1, &out))
      << "a peer must not be served the owner's entry";

  EJitCoreId::setCurrentForTest(0);
  EXPECT_TRUE(owner.l0Try(kFunc, dims, 1, &out)) << "owner still hits";
}

TEST_F(SharedTaskPoolTest, L0DoesNotSurviveANewSharedBlob) {
  resetL0ForTest();
  const uint32_t kFunc = 7;
  const EJitDimPair dims[1] = {{0, 1}};
  void *out = nullptr;

  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  pool.l0Fill(kFunc, codeFor(kFunc), dims, 1);
  ASSERT_TRUE(pool.l0Try(kFunc, dims, 1, &out));
  ASSERT_NE(gEJitL0State, nullptr);

  // The table outlives the shared blob. A fresh blob starts from a low
  // dispatchEpoch, so the epoch alone cannot separate the two instances -- the
  // entry must be rejected because it was armed against another state.
  auto other = std::make_unique<EJitSharedTaskPoolState>();
  EJitSharedTaskPool fresh;
  EJitCoreId::setCurrentForTest(0);
  fresh.bind(other.get());
  fresh.setCompiler(&mockCompile, nullptr);
  fresh.setMode(EJitCompileMode::Async);
  ASSERT_EQ(fresh.init(), EJitSharedTaskPool::InitResult::BecameOwner);

  EXPECT_FALSE(fresh.l0Try(kFunc, dims, 1, &out))
      << "an entry armed against a previous blob must not validate";
}

TEST_F(SharedTaskPoolTest, L0DoesNotSurviveAReInitialization) {
  resetL0ForTest();
  const uint32_t kFunc = 11;
  const EJitDimPair dims[1] = {{0, 1}};
  void *out = nullptr;

  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  pool.l0Fill(kFunc, codeFor(kFunc), dims, 1);
  ASSERT_TRUE(pool.l0Try(kFunc, dims, 1, &out));

  // Same blob, torn down and stood back up: entries still point into a code
  // pool that has been reset.
  EJitCoreId::setCurrentForTest(0);
  pool.ownerShutdown();
  ASSERT_EQ(pool.init(), EJitSharedTaskPool::InitResult::BecameOwner);

  EXPECT_FALSE(pool.l0Try(kFunc, dims, 1, &out))
      << "an entry from the previous pool instance must not validate";

  // ...and the cache re-arms normally afterwards.
  pool.l0Fill(kFunc, codeFor(kFunc), dims, 1);
  EXPECT_TRUE(pool.l0Try(kFunc, dims, 1, &out));
}

TEST_F(SharedTaskPoolTest, L0RefusesToArmWhileAReleaserIsWired) {
  resetL0ForTest();
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  const uint32_t kFunc = 8;
  const EJitDimPair dims[1] = {{0, 1}};
  void *out = nullptr;

  // With a releaser wired, code can be freed under a caller, and an L0 hit
  // carries no read token. Same gate the inline cache uses.
  pool.setReleaser([](void *, void *) {}, nullptr);
  pool.l0Fill(kFunc, codeFor(kFunc), dims, 1);
  EXPECT_FALSE(pool.l0Try(kFunc, dims, 1, &out));
}

// The gate is evaluated at fill, so wiring a releaser AFTER entries are armed
// must retire them.
TEST_F(SharedTaskPoolTest, L0EntriesAreRetiredWhenAReleaserIsWiredLater) {
  resetL0ForTest();
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  const uint32_t kFunc = 12;
  const EJitDimPair dims[1] = {{0, 1}};
  void *out = nullptr;

  pool.l0Fill(kFunc, codeFor(kFunc), dims, 1);
  ASSERT_TRUE(pool.l0Try(kFunc, dims, 1, &out));

  pool.setReleaser([](void *, void *) {}, nullptr);
  EXPECT_FALSE(pool.l0Try(kFunc, dims, 1, &out))
      << "an armed entry must not survive a releaser being wired";
}

TEST_F(SharedTaskPoolTest, ReleaseReadIgnoresTheNoBucketSentinel) {
  resetL0ForTest();
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  // The wrapper calls releaseRead() unconditionally, so kEJitNoBucket must be
  // a no-op rather than a spurious decrement of a real bucket.
  pool.releaseRead(kEJitNoBucket);
  for (uint32_t b = 0; b < kEJitSharedCacheBuckets; ++b)
    EXPECT_EQ(state_->buckets[b].readers.loadRelaxed(), 0u)
        << "bucket " << b << " reader count disturbed";
}

// A fill interrupted between its payload stores must not leave an old identity
// paired with the new fnPtr. Core-private storage excludes other CORES, not
// preemption on this one, so the seqlock is what makes the entry atomic.
TEST_F(SharedTaskPoolTest, L0PartiallyWrittenEntryIsNotServed) {
  resetL0ForTest();
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  const EJitDimPair a[1] = {{0, 1}};
  void *out = nullptr;

  pool.l0Fill(20, codeFor(20), a, 1);
  ASSERT_TRUE(pool.l0Try(20, a, 1, &out));
  ASSERT_EQ(out, codeFor(20));

  // The interleaving a preempted fill leaves: odd sequence, fnPtr replaced,
  // identity not yet updated.
  EJitL0Entry &e = gEJitL0[ejitL0Index(20, a, 1)];
  e.seq = e.seq + 1u;
  e.fn = codeFor(21);

  EXPECT_FALSE(pool.l0Try(20, a, 1, &out))
      << "a half-written entry must not be served";

  e.seq = e.seq + 1u; // writer completes
  EXPECT_TRUE(pool.l0Try(20, a, 1, &out));
}

// Two identities landing in the same slot must evict each other, never
// cross-serve. The colliding pair is SEARCHED FOR rather than hard-coded, so
// the test keeps its meaning if the hash changes.
TEST_F(SharedTaskPoolTest, L0CollidingIdentitiesNeverCrossServe) {
  resetL0ForTest();
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  void *out = nullptr;

  const EJitDimPair a[1] = {{0, 1}};
  const uint32_t slot = ejitL0Index(30, a, 1);
  EJitDimPair b[1] = {{0, 0}};
  bool found = false;
  for (uint32_t inst = 2; inst < kEJitSharedInstances && !found; ++inst) {
    b[0].instanceId = inst;
    found = ejitL0Index(30, b, 1) == slot;
  }
  ASSERT_TRUE(found) << "no colliding identity found in the instance space";

  pool.l0Fill(30, codeFor(30), a, 1);
  pool.l0Fill(30, codeFor(31), b, 1); // evicts a from the shared slot

  EXPECT_FALSE(pool.l0Try(30, a, 1, &out))
      << "the evicted identity must miss, not receive the evictor's pointer";
  ASSERT_TRUE(pool.l0Try(30, b, 1, &out));
  EXPECT_EQ(out, codeFor(31));

  // The pair the old packed key aliased via dimType*31 + instanceId.
  resetL0ForTest();
  const EJitDimPair c[1] = {{0, 31}};
  const EJitDimPair d[1] = {{1, 0}};
  pool.l0Fill(30, codeFor(32), c, 1);
  pool.l0Fill(30, codeFor(33), d, 1);
  if (pool.l0Try(30, c, 1, &out))
    EXPECT_EQ(out, codeFor(32)) << "(0,31) served (1,0)'s specialization";
  if (pool.l0Try(30, d, 1, &out))
    EXPECT_EQ(out, codeFor(33)) << "(1,0) served (0,31)'s specialization";

  // Same funcIndex, differing arity must not alias.
  resetL0ForTest();
  const EJitDimPair two[2] = {{0, 31}, {0, 0}};
  pool.l0Fill(30, codeFor(34), c, 1);
  pool.l0Fill(30, codeFor(35), two, 2);
  if (pool.l0Try(30, c, 1, &out))
    EXPECT_EQ(out, codeFor(34)) << "1D identity served a 2D entry";
  if (pool.l0Try(30, two, 2, &out))
    EXPECT_EQ(out, codeFor(35));

  // Different funcIndex, identical dims must not alias.
  resetL0ForTest();
  pool.l0Fill(30, codeFor(36), c, 1);
  pool.l0Fill(31, codeFor(37), c, 1);
  if (pool.l0Try(30, c, 1, &out))
    EXPECT_NE(out, codeFor(37)) << "funcIndex 30 served funcIndex 31's entry";
}

// PGO (§6): shared taskpool hitCount + Tier-2 auto-trigger.
//===----------------------------------------------------------------------===//

TEST_F(SharedTaskPoolTest, SharedPgoFastHitEnqueuesTier2) {
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  EJitCoreId::setCurrentForTest(0);
  pool.setPgoEnabled(true, 1);

  ASSERT_EQ(pool.compileOrGet(5, nullptr, 0, codeFor(5)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(pool.pollOne());
  ASSERT_EQ(pool.pendingCount(), 0u);

  auto hit = pool.tryCacheHit0D(5);
  ASSERT_EQ(hit.status, EJitCompileOrGetStatus::CacheHit);
  EXPECT_EQ(pool.pendingCount(), 1u)
      << "the flattened C-API fast hit must enqueue Tier-2 itself";
  if (hit.hasReadToken)
    pool.releaseRead(hit.bucketIndex);
}

TEST_F(SharedTaskPoolTest, SharedPgoDisablesL0Fill) {
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  EJitCoreId::setCurrentForTest(0);
  pool.setPgoEnabled(true, 2);

  void *out = nullptr;
  pool.l0Fill(5, codeFor(5), nullptr, 0);
  EXPECT_FALSE(pool.l0Try(5, nullptr, 0, &out));
}

#ifdef EJIT_SRE_SHARED_CODE_POINTERS
TEST_F(SharedTaskPoolTest, SharedPgoInlineCacheWaitsForTier2) {
  ejitIcacheClearAll();
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  EJitCoreId::setCurrentForTest(0);
  constexpr uint32_t kFunc = 5;
  uintptr_t cell = 0;
  ejitIcacheRegisterSlot(kFunc, &cell, 0);
  pool.setPgoEnabled(true, 1);

  // Under the audit/PGO contract, a test-local or stale Tier-1 pointer is not
  // a publishable inline-cache value. The guard must reject it without
  // weakening the normal sentinel/registration contract tested above.
  pool.icacheFill(kFunc, reinterpret_cast<void *>(0x2000), nullptr, 0,
                  pool.icacheBeginResolve());
  EXPECT_EQ(cell, 0u);

  // Publish Tier-1. Its first hit crosses the threshold, but the wrapper cell
  // must remain empty so subsequent calls can continue observing the shared
  // PGO state until Tier-2 lands.
  ASSERT_EQ(pool.compileOrGet(kFunc, nullptr, 0, codeFor(kFunc)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(pool.pollOne());
  auto tier1 = pool.tryCacheHit0D(kFunc);
  ASSERT_EQ(tier1.status, EJitCompileOrGetStatus::CacheHit);
  pool.icacheFill(kFunc, tier1.fnPtr, nullptr, 0, pool.icacheBeginResolve());
  EXPECT_EQ(cell, 0u);
  EXPECT_EQ(pool.pendingCount(), 1u);
  if (tier1.hasReadToken)
    pool.releaseRead(tier1.bucketIndex);

  // Tier-2 replaces the slot. The next normal resolve returns the Tier-2
  // pointer, which is now eligible for the calling core's private cell.
  ASSERT_TRUE(pool.pollOne());
  auto tier2 = pool.tryCacheHit0D(kFunc);
  ASSERT_EQ(tier2.status, EJitCompileOrGetStatus::CacheHit);
  pool.icacheFill(kFunc, tier2.fnPtr, nullptr, 0, pool.icacheBeginResolve());
  EXPECT_EQ(cell, reinterpret_cast<uintptr_t>(tier2.fnPtr));
  EXPECT_NE(tier2.fnPtr, tier1.fnPtr);
  if (tier2.hasReadToken)
    pool.releaseRead(tier2.bucketIndex);

  void *out = nullptr;
  EXPECT_TRUE(pool.icacheTry(kFunc, nullptr, 0, &out));
  EXPECT_EQ(out, tier2.fnPtr);
  ejitIcacheClearAll();
}

TEST_F(SharedTaskPoolTest, SharedPgoInlineCacheRequiresExactTier2Identity) {
  ejitIcacheClearAll();
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  EJitCoreId::setCurrentForTest(0);
  constexpr uint32_t kFunc = 5;
  constexpr uint32_t D = EJIT_ICACHE_DIM_SIZE;
  uintptr_t cells[D] = {};
  ejitIcacheRegisterSlot(kFunc, cells, 1);
  pool.setPgoEnabled(true, 1);
  pool.setInstanceEnabled(1, 0, true);
  pool.setInstanceEnabled(1, 1, true);
  EJitDimPair d0[1] = {dim(1, 0)};
  EJitDimPair d1[1] = {dim(1, 1)};

  ASSERT_EQ(pool.compileOrGet(kFunc, d0, 1, codeFor(kFunc)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(pool.pollOne());
  auto hit = pool.tryCacheHit1D(kFunc, 1, 0);
  ASSERT_EQ(hit.status, EJitCompileOrGetStatus::CacheHit);
  if (hit.hasReadToken)
    pool.releaseRead(hit.bucketIndex);
  ASSERT_TRUE(pool.pollOne()); // publish Tier-2 for d0 only
  auto tier2 = pool.tryCacheHit1D(kFunc, 1, 0);
  ASSERT_EQ(tier2.status, EJitCompileOrGetStatus::CacheHit);

  pool.icacheFill(kFunc, tier2.fnPtr, d1, 1, pool.icacheBeginResolve());
  EXPECT_EQ(cells[1], 0u) << "a Tier-2 pointer must not fill another identity";
  pool.icacheFill(kFunc, tier2.fnPtr, d0, 1, pool.icacheBeginResolve());
  EXPECT_EQ(cells[0], reinterpret_cast<uintptr_t>(tier2.fnPtr));
  if (tier2.hasReadToken)
    pool.releaseRead(tier2.bucketIndex);
  ejitIcacheClearAll();
}
#endif // EJIT_SRE_SHARED_CODE_POINTERS

// Shared equivalent of EJitTaskPoolTest::PgoHitThresholdArmsTier2Recompile.
// Set PGO threshold=3, publish Tier-1, hit it twice (below threshold), then
// the third hit crosses the threshold -> Tier-2 request enqueued.
// pollOne compiles it -> publish resets hitCount to 0.
TEST_F(SharedTaskPoolTest, SharedPgoHitThresholdArmsTier2Recompile) {
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  EJitCoreId::setCurrentForTest(0);

  pool.setInstanceEnabled(1, 4, true);
  EJitDimPair d0[1] = {dim(1, 4)};
  pool.setPgoEnabled(true, 2); // arm Tier-2 on the 2nd hit

  // Tier-1: miss -> enqueue -> pollOne compiles + publishes.
  ASSERT_EQ(pool.compileOrGet(5, d0, 1, codeFor(5)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(pool.pollOne());
  EXPECT_EQ(pool.pendingCount(), 0u);

  // One hit: below threshold -> no Tier-2 armed, but hitCount increments.
  auto r1 = pool.compileOrGet(5, d0, 1, codeFor(5));
  ASSERT_EQ(r1.status, EJitCompileOrGetStatus::CacheHit);
  EXPECT_EQ(pool.pendingCount(), 0u);
  if (r1.hasReadToken)
    pool.releaseRead(r1.bucketIndex);

  // Verify hitCount incremented.
  {
    EJitSharedCacheSlot *s = findReadySlot(5);
    ASSERT_NE(s, nullptr);
    EXPECT_EQ(s->hitCount.loadRelaxed(), 1u);
  }

  // Second hit crosses threshold -> Tier-2 armed + enqueued on the SHARED
  // MPSC queue (no facade-local bypass).  The in-flight dedup bit for the
  // (stripped) funcIndex is now claimed, so pendingCount reflects the queued
  // Tier-2 request.
  auto r2 = pool.compileOrGet(5, d0, 1, codeFor(5));
  EXPECT_EQ(r2.status, EJitCompileOrGetStatus::CacheHit);
  EXPECT_EQ(pool.pendingCount(), 1u)
      << "Tier-2 request queued via shared queue";
  if (r2.hasReadToken)
    pool.releaseRead(r2.bucketIndex);

  // Verify hitCount.
  {
    EJitSharedCacheSlot *s = findReadySlot(5);
    ASSERT_NE(s, nullptr);
    EXPECT_EQ(s->hitCount.loadRelaxed(), 2u);
  }

  // Sampling is complete, but Tier-2 has not compiled yet. Further calls must
  // use AOT instead of continuing to execute the atomic-instrumented Tier-1.
  // The counter stays capped at the configured sample count.
  auto waiting = pool.compileOrGet(5, d0, 1, codeFor(5));
  EXPECT_EQ(waiting.status, EJitCompileOrGetStatus::AlreadyPending);
  EXPECT_EQ(waiting.fnPtr, codeFor(5));
  EXPECT_EQ(pool.pendingCount(), 1u);
  {
    EJitSharedCacheSlot *s = findReadySlot(5);
    ASSERT_NE(s, nullptr);
    EXPECT_EQ(s->hitCount.loadRelaxed(), 2u);
    EXPECT_EQ(s->tier.loadRelaxed(),
              static_cast<uint8_t>(kEJitTierInstrumented));
  }

  // The owner worker consumes the shared queue: pollOne() pops the Tier-2
  // request and compiles it (returns true — the Tier-2 travelled through the
  // ring, it is NOT a facade-local inline bypass).  runCompile() derives the
  // aarch64 exclusive-monitor workaround from the request's encoded PGOUse
  // tier.
  EXPECT_TRUE(pool.pollOne());
  EXPECT_EQ(pool.pendingCount(), 0u);

  // hitCount reset to 0 on Tier-2 publish (cachePublish overwrites Tier-1).
  {
    EJitSharedCacheSlot *s = findReadySlot(5);
    ASSERT_NE(s, nullptr);
    EXPECT_EQ(s->hitCount.loadRelaxed(), 0u);
    EXPECT_NE(s->fnPtr.loadRelaxed(), 0u); // now has Tier-2 code
    EXPECT_EQ(s->tier.loadRelaxed(),
              static_cast<uint8_t>(kEJitTierPgoUse)); // slot now Tier-2
  }

  auto final = pool.compileOrGet(5, d0, 1, codeFor(5));
  EXPECT_EQ(final.status, EJitCompileOrGetStatus::CacheHit);
  EXPECT_NE(final.fnPtr, codeFor(5));
  if (final.hasReadToken)
    pool.releaseRead(final.bucketIndex);
}

TEST_F(SharedTaskPoolTest, SharedPgoProfilesFunctionsSequentially) {
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  EJitCoreId::setCurrentForTest(0);
  pool.setPgoEnabled(true, 2);
  EXPECT_EQ(state_->pgoMaxActiveFunctions.loadAcquire(), 1u);

  // The first miss owns staged profiling and is explicitly queued as Tier-1.
  ASSERT_EQ(pool.compileOrGet(5, nullptr, 0, codeFor(5)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  EXPECT_EQ(state_->pgoActiveFunctionCount.loadAcquire(), 1u);
  EXPECT_EQ(state_->pgoActiveFunctions[0].loadAcquire(), 6u);
  EXPECT_EQ(state_->enqueuePos.loadRelaxed() - state_->dequeuePos.loadRelaxed(),
            1u);

  // A different function stays on its AOT fallback and adds no compiler work.
  auto deferred = pool.compileOrGet(6, nullptr, 0, codeFor(6));
  EXPECT_EQ(deferred.status, EJitCompileOrGetStatus::PgoAdmissionDeferred);
  EXPECT_EQ(deferred.fnPtr, codeFor(6));
  EXPECT_EQ(state_->enqueuePos.loadRelaxed() - state_->dequeuePos.loadRelaxed(),
            1u);
  EXPECT_EQ(state_->pgoDeferredMisses.loadRelaxed(), 1u);

  ASSERT_TRUE(pool.pollOne());
  EJitSharedCacheSlot *tier1 = findReadySlot(5);
  ASSERT_NE(tier1, nullptr);
  EXPECT_EQ(tier1->tier.loadRelaxed(),
            static_cast<uint8_t>(kEJitTierInstrumented));

  // Only the active function accumulates profile progress and arms Tier-2.
  for (unsigned i = 0; i < 2; ++i) {
    auto hit = pool.compileOrGet(5, nullptr, 0, codeFor(5));
    ASSERT_EQ(hit.status, EJitCompileOrGetStatus::CacheHit);
    if (hit.hasReadToken)
      pool.releaseRead(hit.bucketIndex);
  }
  EXPECT_EQ(tier1->hitCount.loadAcquire(), 2u);
  EXPECT_EQ(pool.pendingCount(), 1u);

  // Tier-2 completion releases admission. The next called function can then
  // begin its own Tier-1; there is never more than one instrumented function.
  ASSERT_TRUE(pool.pollOne());
  EXPECT_EQ(state_->pgoActiveFunctionCount.loadAcquire(), 0u);
  EXPECT_EQ(state_->pgoCompletedFunctions.loadRelaxed(), 1u);
  ASSERT_EQ(pool.compileOrGet(6, nullptr, 0, codeFor(6)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  EXPECT_EQ(state_->pgoActiveFunctionCount.loadAcquire(), 1u);
  EXPECT_EQ(state_->pgoActiveFunctions[0].loadAcquire(), 7u);
}

TEST_F(SharedTaskPoolTest, SharedPgoProfilesOneVersionPerFunctionAtATime) {
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  EJitCoreId::setCurrentForTest(0);
  pool.setPgoEnabled(true, 2, /*maxConcurrentProfiles=*/2);
  pool.setInstanceEnabled(1, 4, true);
  pool.setInstanceEnabled(1, 5, true);
  EJitDimPair d0[1] = {dim(1, 4)};
  EJitDimPair d1[1] = {dim(1, 5)};

  ASSERT_EQ(pool.compileOrGet(5, d0, 1, codeFor(5)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  auto deferred = pool.compileOrGet(5, d1, 1, codeFor(5));
  EXPECT_EQ(deferred.status, EJitCompileOrGetStatus::AlreadyPending);
  EXPECT_EQ(deferred.fnPtr, codeFor(5));
  EXPECT_EQ(pool.pendingCount(), 1u);
  EXPECT_EQ(state_->pgoActiveFunctionCount.loadAcquire(), 1u);
  EXPECT_EQ(state_->pgoDeferredMisses.loadRelaxed(), 0u);

  ASSERT_TRUE(pool.pollOne()); // Publish d0 Tier-1.
  deferred = pool.compileOrGet(5, d1, 1, codeFor(5));
  EXPECT_EQ(deferred.status, EJitCompileOrGetStatus::PgoAdmissionDeferred);
  EXPECT_EQ(pool.pendingCount(), 0u);
  EXPECT_EQ(state_->pgoDeferredMisses.loadRelaxed(), 1u);

  for (unsigned i = 0; i < 2; ++i) {
    auto hit = pool.compileOrGet(5, d0, 1, codeFor(5));
    ASSERT_EQ(hit.status, EJitCompileOrGetStatus::CacheHit);
    if (hit.hasReadToken)
      pool.releaseRead(hit.bucketIndex);
  }
  ASSERT_EQ(pool.pendingCount(), 1u);
  ASSERT_TRUE(pool.pollOne()); // Publish d0 Tier-2 and release admission.
  EXPECT_EQ(state_->pgoActiveFunctionCount.loadAcquire(), 0u);

  EXPECT_EQ(pool.compileOrGet(5, d1, 1, codeFor(5)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  EXPECT_EQ(state_->pgoActiveFunctionCount.loadAcquire(), 1u);
}

TEST_F(SharedTaskPoolTest, SharedPgoReleasesAdmissionForPreexistingWork) {
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  EJitCoreId::setCurrentForTest(0);

  ASSERT_EQ(pool.compileOrGet(5, nullptr, 0, codeFor(5)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  pool.setPgoEnabled(true, 2);
  uint32_t admissionHooks = 0;
  pool.setPgoAdmissionTestHook(
      [](void *ctx) { ++*static_cast<uint32_t *>(ctx); }, &admissionHooks);

  EXPECT_EQ(pool.compileOrGet(5, nullptr, 0, codeFor(5)).status,
            EJitCompileOrGetStatus::AlreadyPending);
  EXPECT_EQ(admissionHooks, 0u)
      << "an already-pending request must not transiently start PGO";
  EXPECT_EQ(state_->pgoActiveFunctionCount.loadAcquire(), 0u);
  EXPECT_EQ(state_->pgoActiveFunctions[0].loadAcquire(), 0u);

  EXPECT_EQ(pool.compileOrGet(6, nullptr, 0, codeFor(6)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  EXPECT_EQ(state_->pgoActiveFunctionCount.loadAcquire(), 1u);
  EXPECT_EQ(state_->pgoActiveFunctions[0].loadAcquire(), 7u);
}

TEST_F(SharedTaskPoolTest, SharedPgoHonorsConcurrentProfileLimit) {
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  EJitCoreId::setCurrentForTest(0);
  pool.setPgoEnabled(true, 2, 2);

  ASSERT_EQ(pool.compileOrGet(5, nullptr, 0, codeFor(5)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_EQ(pool.compileOrGet(6, nullptr, 0, codeFor(6)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  EXPECT_EQ(state_->pgoActiveFunctionCount.loadAcquire(), 2u);
  EXPECT_EQ(state_->pgoMaxActiveFunctions.loadAcquire(), 2u);

  auto deferred = pool.compileOrGet(7, nullptr, 0, codeFor(7));
  EXPECT_EQ(deferred.status, EJitCompileOrGetStatus::PgoAdmissionDeferred);
  EXPECT_EQ(deferred.fnPtr, codeFor(7));
  ASSERT_TRUE(pool.pollOne());
  ASSERT_TRUE(pool.pollOne());

  for (unsigned i = 0; i < 2; ++i) {
    auto hit = pool.compileOrGet(5, nullptr, 0, codeFor(5));
    ASSERT_EQ(hit.status, EJitCompileOrGetStatus::CacheHit);
    if (hit.hasReadToken)
      pool.releaseRead(hit.bucketIndex);
  }
  ASSERT_TRUE(pool.pollOne());
  EXPECT_EQ(state_->pgoActiveFunctionCount.loadAcquire(), 1u);

  ASSERT_EQ(pool.compileOrGet(7, nullptr, 0, codeFor(7)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  EXPECT_EQ(state_->pgoActiveFunctionCount.loadAcquire(), 2u);
}

TEST_F(SharedTaskPoolTest,
       DesignatedOwnerWorkerServesConcurrentPgoProducerCores) {
#ifdef EJIT_SRE_SHARED_TASKPOOL_WORKER_CORE
  constexpr uint32_t kOwnerCore = EJIT_SRE_SHARED_TASKPOOL_WORKER_CORE;
#else
  constexpr uint32_t kOwnerCore = 8;
#endif
  constexpr uint32_t kProducerCount = 3;
  constexpr uint32_t kProducerCores[kProducerCount] = {18, 19, 20};
  constexpr uint32_t kFuncIndices[kProducerCount] = {5, 6, 7};

  WorkerHooks hooks;
  EJitSharedTaskPool owner;
  EJitCoreId::setCurrentForTest(kOwnerCore);
  owner.bind(state_.get());
  owner.setCompiler(&mockCompile, nullptr);
  owner.setWorkerHooks(&mockWorkerStart, &mockWorkerStop, &hooks);
  owner.setMode(EJitCompileMode::Async);
  owner.setCodeSharingEnabled(true);
  owner.setPgoEnabled(true, /*threshold=*/2,
                      /*maxConcurrentProfiles=*/2);
  ASSERT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  ASSERT_EQ(state_->ownerCoreId.loadAcquire(), kOwnerCore);
  ASSERT_EQ(hooks.starts, 1);
  ASSERT_EQ(hooks.startCore, kOwnerCore);

  EJitSharedTaskPool peers[kProducerCount];
  for (uint32_t i = 0; i < kProducerCount; ++i) {
    peers[i].setWorkerHooks(&mockWorkerStart, &mockWorkerStop, &hooks);
    EJitCoreId::setCurrentForTest(kProducerCores[i]);
    peers[i].bind(state_.get());
    peers[i].setMode(EJitCompileMode::Async);
    ASSERT_EQ(peers[i].init(), EJitSharedTaskPool::InitResult::AttachedReady);
  }
  ASSERT_EQ(hooks.starts, 1) << "peer cores must not start workers";

  EJitSharedTaskPool::CompileOrGetResult first[kProducerCount];
  std::atomic<uint32_t> ready{0};
  std::atomic<bool> go{false};
  std::vector<std::thread> producers;
  for (uint32_t i = 0; i < kProducerCount; ++i) {
    producers.emplace_back([&, i] {
      EJitCoreId::setCurrentForTest(kProducerCores[i]);
      ready.fetch_add(1, std::memory_order_release);
      while (!go.load(std::memory_order_acquire))
        std::this_thread::yield();
      first[i] = peers[i].compileOrGet(kFuncIndices[i], nullptr, 0,
                                       codeFor(kFuncIndices[i]));
    });
  }
  while (ready.load(std::memory_order_acquire) != kProducerCount)
    std::this_thread::yield();
  go.store(true, std::memory_order_release);
  for (auto &producer : producers)
    producer.join();

  uint32_t admitted = 0;
  uint32_t deferred = kProducerCount;
  for (uint32_t i = 0; i < kProducerCount; ++i) {
    if (first[i].status == EJitCompileOrGetStatus::EnqueuedPending) {
      ++admitted;
    } else {
      EXPECT_EQ(first[i].status, EJitCompileOrGetStatus::PgoAdmissionDeferred);
      EXPECT_EQ(first[i].fnPtr, codeFor(kFuncIndices[i]));
      deferred = i;
    }
  }
  ASSERT_EQ(admitted, 2u);
  ASSERT_LT(deferred, kProducerCount);
  EXPECT_EQ(state_->pgoActiveFunctionCount.loadAcquire(), 2u);
  EXPECT_EQ(owner.pendingCount(), 2u);

  // Deterministically step the already-started owner worker. Producer-side
  // admission above used real concurrent host threads; manual polling keeps
  // compile completion ordering stable for the assertions below.
  EJitCoreId::setCurrentForTest(kOwnerCore);
  ASSERT_TRUE(owner.pollOne());
  ASSERT_TRUE(owner.pollOne());
  EXPECT_FALSE(owner.pollOne());
  for (uint32_t i = 0; i < kProducerCount; ++i) {
    if (i == deferred)
      continue;
    EJitSharedCacheSlot *slot = findReadySlot(kFuncIndices[i]);
    ASSERT_NE(slot, nullptr);
    EXPECT_EQ(slot->tier.loadRelaxed(),
              static_cast<uint8_t>(kEJitTierInstrumented));
  }

  // The same producer cores now run together. The admitted functions collect
  // two hits each and enqueue Tier-2; the deferred function remains on AOT.
  ready.store(0, std::memory_order_relaxed);
  go.store(false, std::memory_order_relaxed);
  producers.clear();
  EJitSharedTaskPool::CompileOrGetResult profile[kProducerCount][2];
  for (uint32_t i = 0; i < kProducerCount; ++i) {
    producers.emplace_back([&, i] {
      EJitCoreId::setCurrentForTest(kProducerCores[i]);
      ready.fetch_add(1, std::memory_order_release);
      while (!go.load(std::memory_order_acquire))
        std::this_thread::yield();
      unsigned calls = i == deferred ? 1u : 2u;
      for (unsigned hit = 0; hit < calls; ++hit) {
        profile[i][hit] = peers[i].compileOrGet(kFuncIndices[i], nullptr, 0,
                                                codeFor(kFuncIndices[i]));
        if (profile[i][hit].hasReadToken)
          peers[i].releaseRead(profile[i][hit].bucketIndex);
      }
    });
  }
  while (ready.load(std::memory_order_acquire) != kProducerCount)
    std::this_thread::yield();
  go.store(true, std::memory_order_release);
  for (auto &producer : producers)
    producer.join();

  EXPECT_EQ(profile[deferred][0].status,
            EJitCompileOrGetStatus::PgoAdmissionDeferred);
  EXPECT_EQ(profile[deferred][0].fnPtr, codeFor(kFuncIndices[deferred]));
  EXPECT_EQ(owner.pendingCount(), 2u);
  uint32_t profilesAtThreshold = 0;
  for (uint32_t i = 0; i < kEJitSharedMaxConcurrentProfiles; ++i) {
    const uint32_t encoded = state_->pgoActiveFunctions[i].loadAcquire();
    if (!encoded)
      continue;
    ++profilesAtThreshold;
    const auto *slot = findReadySlot(encoded - 1);
    ASSERT_NE(slot, nullptr);
    EXPECT_EQ(slot->hitCount.loadAcquire(), 2u);
  }
  EXPECT_EQ(profilesAtThreshold, 2u);
  EJitCoreId::setCurrentForTest(kOwnerCore);
  ASSERT_TRUE(owner.pollOne());
  ASSERT_TRUE(owner.pollOne());
  EXPECT_EQ(state_->pgoCompletedFunctions.loadRelaxed(), 2u);
  EXPECT_EQ(state_->pgoActiveFunctionCount.loadAcquire(), 0u);

  // Once the two profiles finish, the function that stayed on AOT can claim a
  // slot. The designated owner remains the only worker throughout.
  EJitCoreId::setCurrentForTest(kProducerCores[deferred]);
  EXPECT_EQ(peers[deferred]
                .compileOrGet(kFuncIndices[deferred], nullptr, 0,
                              codeFor(kFuncIndices[deferred]))
                .status,
            EJitCompileOrGetStatus::EnqueuedPending);
  EJitCoreId::setCurrentForTest(kOwnerCore);
  ASSERT_TRUE(owner.pollOne());
  EJitSharedCacheSlot *last = findReadySlot(kFuncIndices[deferred]);
  ASSERT_NE(last, nullptr);
  EXPECT_EQ(last->tier.loadRelaxed(),
            static_cast<uint8_t>(kEJitTierInstrumented));
  EXPECT_EQ(hooks.starts, 1);
}

// Shared version bump test (§7.2 / §4): a Tier-2 request that was queued when
// the identity was current is DISCARDED by the worker when a version bump lands
// between arm and consume. runCompile's checkpoint 1 (versionsCurrent) fails,
// the code is never published over Tier-1, and the encoded-funcIndex dedup bit
// is cleared (dedupClear strips the tier bits), so a later hit can retry.
TEST_F(SharedTaskPoolTest, SharedPgoTier2DiscardedOnVersionBump) {
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  EJitCoreId::setCurrentForTest(0);

  pool.setInstanceEnabled(1, 4, true);
  EJitDimPair d0[1] = {dim(1, 4)};

  pool.setPgoEnabled(true, 2);

  // Tier-1 published.
  ASSERT_EQ(pool.compileOrGet(5, d0, 1, codeFor(5)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(pool.pollOne());
  void *tier1Fn = nullptr;
  {
    EJitSharedCacheSlot *s = findReadySlot(5);
    ASSERT_NE(s, nullptr);
    tier1Fn = reinterpret_cast<void *>(s->fnPtr.loadRelaxed());
  }

  // First hit below threshold, second hit arms + enqueues the Tier-2 request
  // (snapshotting the CURRENT versions).
  auto r1 = pool.compileOrGet(5, d0, 1, codeFor(5));
  ASSERT_EQ(r1.status, EJitCompileOrGetStatus::CacheHit);
  if (r1.hasReadToken)
    pool.releaseRead(r1.bucketIndex);
  auto r2 = pool.compileOrGet(5, d0, 1, codeFor(5));
  ASSERT_EQ(r2.status, EJitCompileOrGetStatus::CacheHit);
  EXPECT_EQ(pool.pendingCount(), 1u); // Tier-2 queued
  EXPECT_NE(state_->inFlight[5].loadRelaxed(), 0u);
  if (r2.hasReadToken)
    pool.releaseRead(r2.bucketIndex);

  // Toggle the instance AFTER the Tier-2 is queued (version bump): the queued
  // request's snapshot versions are now stale.
  pool.setInstanceEnabled(1, 4, false);
  pool.setInstanceEnabled(1, 4, true);

  // Worker consumes the queued Tier-2: it pops it (returns true) but
  // runCompile drops it at the version checkpoint — no publish over Tier-1.
  EXPECT_TRUE(pool.pollOne());

  // Tier-1 code is intact (Tier-2 never overwrote it) and the encoded-funcIndex
  // dedup bit was cleared by the strip-aware dedupClear, so a retry is
  // possible.
  EXPECT_EQ(pool.pendingCount(), 0u);
  EXPECT_EQ(state_->inFlight[5].loadRelaxed(), 0u)
      << "dedupClear must strip the Tier-2 tier bits and free the in-flight "
         "bit";
  {
    EJitSharedCacheSlot *s = findReadySlot(5);
    ASSERT_NE(s, nullptr);
    EXPECT_EQ(reinterpret_cast<void *>(s->fnPtr.loadRelaxed()), tier1Fn)
        << "stale Tier-2 must not overwrite the still-executable Tier-1 code";
    EXPECT_NE(s->tier.loadRelaxed(), static_cast<uint8_t>(kEJitTierPgoUse))
        << "the slot must not have been upgraded to Tier-2";
  }
}

// PGO off → no hitCount increment and no Tier-2 enqueue. Stats builds still
// set the independent one-shot postPublishSeen diagnostic on the first reuse.
TEST_F(SharedTaskPoolTest, SharedPgoOffTracksPostPublishReuse) {
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  EJitCoreId::setCurrentForTest(0);

  pool.setInstanceEnabled(1, 4, true);
  EJitDimPair d0[1] = {dim(1, 4)};

  // PGO left off (default) — never call setPgoEnabled.

  // Tier-1 published.
  ASSERT_EQ(pool.compileOrGet(5, d0, 1, codeFor(5)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(pool.pollOne());
  EJitSharedCacheSlot *slot = findReadySlot(5);
  ASSERT_NE(slot, nullptr);
  EXPECT_EQ(slot->postPublishSeen.loadRelaxed(), 0u);

  // Hits remain ordinary cache hits and do not enqueue Tier-2.
  for (int i = 0; i < 10; ++i) {
    auto r = pool.compileOrGet(5, d0, 1, codeFor(5));
    ASSERT_EQ(r.status, EJitCompileOrGetStatus::CacheHit);
    if (r.hasReadToken)
      pool.releaseRead(r.bucketIndex);
  }
  EXPECT_EQ(pool.pendingCount(), 0u); // no Tier-2 enqueued

  // hitCount stays at 0 (threshold was never set).
  EXPECT_EQ(slot->hitCount.loadRelaxed(), 0u);
  EXPECT_EQ(slot->postPublishSeen.loadRelaxed(), 1u);
}

// PGO threshold=0 (setPgoEnabled(true,0)) → counting disabled, no trigger.
// hitCount is still incremented but no Tier-2 is ever armed.
TEST_F(SharedTaskPoolTest, SharedPgoThresholdZeroDisablesTrigger) {
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  EJitCoreId::setCurrentForTest(0);

  pool.setInstanceEnabled(1, 4, true);
  EJitDimPair d0[1] = {dim(1, 4)};

  // Enable PGO but with threshold=0 → hitCount increments but trigger is off.
  pool.setPgoEnabled(true, 0);

  ASSERT_EQ(pool.compileOrGet(5, d0, 1, codeFor(5)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(pool.pollOne());

  for (int i = 0; i < 10; ++i) {
    auto r = pool.compileOrGet(5, d0, 1, codeFor(5));
    ASSERT_EQ(r.status, EJitCompileOrGetStatus::CacheHit);
    if (r.hasReadToken)
      pool.releaseRead(r.bucketIndex);
  }
  EXPECT_EQ(pool.pendingCount(), 0u); // no trigger

  // hitCount IS incremented (bookkeeping, not arming).
  EJitSharedCacheSlot *slot = findReadySlot(5);
  ASSERT_NE(slot, nullptr);
  EXPECT_GT(slot->hitCount.loadRelaxed(), 0u);
}

// End-to-end: PGO enabled → Tier-1 publish → hits cross threshold → pollOne
// inline Tier-2 compile with pgoClearExclusive → publish overwrites Tier-1 →
// hitCount reset → subsequent hits return Tier-2 code.
TEST_F(SharedTaskPoolTest, SharedPgoEndToEndTier2OverwritesTier1) {
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  EJitCoreId::setCurrentForTest(0);
  pool.setInstanceEnabled(1, 4, true);
  EJitDimPair d0[1] = {dim(1, 4)};
  pool.setPgoEnabled(true, 2);

  // Phase 1: Tier-1 compile + publish.
  ASSERT_EQ(pool.compileOrGet(5, d0, 1, codeFor(5)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(pool.pollOne());

  void *tier1Fn = nullptr;
  {
    EJitSharedCacheSlot *s = findReadySlot(5);
    ASSERT_NE(s, nullptr);
    tier1Fn = reinterpret_cast<void *>(s->fnPtr.loadRelaxed());
    ASSERT_NE(tier1Fn, nullptr);
  }

  // Phase 2: two cache hits → 2nd arms Tier-2.
  auto r1 = pool.compileOrGet(5, d0, 1, codeFor(5));
  ASSERT_EQ(r1.status, EJitCompileOrGetStatus::CacheHit);
  if (r1.hasReadToken)
    pool.releaseRead(r1.bucketIndex);

  auto r2 = pool.compileOrGet(5, d0, 1, codeFor(5));
  ASSERT_EQ(r2.status, EJitCompileOrGetStatus::CacheHit);
  EXPECT_EQ(pool.pendingCount(), 1u);
  if (r2.hasReadToken)
    pool.releaseRead(r2.bucketIndex);

  // Phase 3: the owner worker consumes the shared queue — pollOne pops the
  // Tier-2 request and compiles it (returns true; runCompile derives the
  // aarch64 exclusive-monitor workaround from the encoded PGOUse tier).
  EXPECT_TRUE(pool.pollOne());
  EXPECT_EQ(pool.pendingCount(), 0u);

  // Phase 4: Tier-2 overwrote Tier-1 — fnPtr changed, hitCount reset.
  {
    EJitSharedCacheSlot *s = findReadySlot(5);
    ASSERT_NE(s, nullptr);
    EXPECT_EQ(s->hitCount.loadRelaxed(), 0u);
    void *tier2Fn = reinterpret_cast<void *>(s->fnPtr.loadRelaxed());
    ASSERT_NE(tier2Fn, nullptr);
    EXPECT_NE(tier2Fn, tier1Fn) << "Tier-2 compile produced new code";
  }

  // Phase 5: subsequent hit returns Tier-2 pointer.
  auto r3 = pool.compileOrGet(5, d0, 1, codeFor(5));
  ASSERT_EQ(r3.status, EJitCompileOrGetStatus::CacheHit);
  EXPECT_NE(r3.fnPtr, codeFor(5))
      << "hit after Tier-2 returns Tier-2 code, not fallback";
  if (r3.hasReadToken)
    pool.releaseRead(r3.bucketIndex);
}

//===----------------------------------------------------------------------===//
// PGO (§1-§4): peer-triggered Tier-2 through the SHARED queue, exact-slot
// snapshots, dedup coalescing, queue-full rollback, and strip-aware
// dedupClear.  These exercise the hardened cross-core tier transition where a
// non-owner facade may cross the threshold but only the single owner worker
// consumes the shared MPSC queue.
//===----------------------------------------------------------------------===//

// Compiler that records what tier / snapshot each request carried, so a test
// can assert the owner worker saw the EXACT hit slot's generation + versions.
struct PgoRecorder {
  int tier1 = 0;
  int tier2 = 0;
  std::vector<uint32_t> t2Func; // stripped funcIndex per Tier-2 compile
  std::vector<uint32_t> t2Gen;  // generation per Tier-2 compile
  std::vector<uint32_t> t2Ver0; // versions[0] per Tier-2 compile
};

#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
// Force one completed publish epoch between resolveMatchedSlot() and the
// outer cacheLookupSeq() stability check. This models a writer that raced the
// load-only reader while keeping the slot contents unchanged, so the probe can
// distinguish a discarded quota charge from a committed legacy hit.
struct LegacySeqlockRetryControl {
  EJitSharedTaskPoolState *state = nullptr;
  uint32_t callbacks = 0;
  bool forced = false;
};
void forceOneLegacySeqlockRetry(void *ctx, uint32_t bucketIndex) {
  auto *control = static_cast<LegacySeqlockRetryControl *>(ctx);
  ++control->callbacks;
  if (control->forced || !control->state)
    return;
  control->forced = true;
  // A real publish advances odd/even; advance by two here because the test
  // hook runs after the slot resolve and must leave a stable, changed epoch
  // for the retry to observe.
  control->state->buckets[bucketIndex].publishSeq.fetchAdd(2);
}

// Exhaust every bounded NO_RECLAIM lookup attempt. This is intentionally a
// deterministic writer epoch bump, not a timing race: the hook runs after the
// slot resolve and leaves a changed, stable epoch for the outer reader check.
void forceEveryLegacySeqlockRetry(void *ctx, uint32_t bucketIndex) {
  auto *control = static_cast<LegacySeqlockRetryControl *>(ctx);
  ++control->callbacks;
  if (control->state)
    control->state->buckets[bucketIndex].publishSeq.fetchAdd(2);
}
#endif

bool mockCompileRecordPgo(void *ctx, const EJitCompileRequest &req,
                          void **outFn) {
  auto *r = static_cast<PgoRecorder *>(ctx);
  if (decodeReqTier(req.funcIndex) == kEJitTierPgoUse) {
    ++r->tier2;
    r->t2Func.push_back(stripReqTier(req.funcIndex));
    r->t2Gen.push_back(req.generation);
    r->t2Ver0.push_back(req.numDims ? req.versions[0] : 0u);
  } else {
    ++r->tier1;
  }
  *outFn = codeFor(req.funcIndex);
  return true;
}

// Fails only the Tier-2 (PGOUse) compile; Tier-1/Baseline succeed. Lets a test
// drive the compile-failure dedup-rollback path.
bool mockCompileFailTier2(void * /*ctx*/, const EJitCompileRequest &req,
                          void **outFn) {
  if (decodeReqTier(req.funcIndex) == kEJitTierPgoUse)
    return false;
  *outFn = codeFor(req.funcIndex);
  return true;
}

struct CapturedFailingCompile {
  uint32_t funcIndex = 0;
  uint32_t calls = 0;
};

bool mockCompileCaptureAndFail(void *ctx, const EJitCompileRequest &req,
                               void ** /*outFn*/) {
  auto *capture = static_cast<CapturedFailingCompile *>(ctx);
  capture->funcIndex = req.funcIndex;
  ++capture->calls;
  return false;
}

void disablePgoHook(void *ctx) {
  static_cast<EJitSharedTaskPool *>(ctx)->setPgoEnabled(false, 0);
}

// Mirror of EJitSharedTaskPool::hashIdentity's bucket selection so a test can
// deterministically construct two identities that collide into one bucket.
uint32_t bucketOfIdentity(uint32_t funcIndex, const EJitDimPair *dims,
                          uint32_t numDims) {
  uint64_t key = static_cast<uint64_t>(funcIndex);
  for (uint32_t i = 0; i < numDims; ++i) {
    key ^= (static_cast<uint64_t>(dims[i].dimType) << 32) |
           static_cast<uint64_t>(dims[i].instanceId);
    key *= 0x9e3779b97f4a7c15ULL;
  }
  return static_cast<uint32_t>(key % kEJitSharedCacheBuckets);
}

// Attach a non-owner producer facade on \p core. PGO configuration is read
// from the shared blob; the peer must not need facade-local configuration.
void attachPeer(EJitSharedTaskPool &peer, EJitSharedTaskPoolState *state,
                uint32_t core) {
  EJitCoreId::setCurrentForTest(core);
  peer.bind(state);
  peer.setMode(EJitCompileMode::Async);
  ASSERT_EQ(peer.init(), EJitSharedTaskPool::InitResult::AttachedReady);
}

TEST_F(SharedTaskPoolTest, PgoControlIsSharedAcrossFacades) {
  EJitSharedTaskPool owner;
  EJitCoreId::setCurrentForTest(0);
  owner.bind(state_.get());
  owner.setMode(EJitCompileMode::Async);
  owner.setPgoEnabled(true, 17);
  ASSERT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);

  EXPECT_EQ(state_->pgoEnabled.loadAcquire(), 1u);
  EXPECT_EQ(state_->tier2Threshold.loadAcquire(), 17u);

  EJitSharedTaskPool peer;
  attachPeer(peer, state_.get(), /*core=*/1);
  EXPECT_TRUE(peer.isPgoEnabled());

  // A live owner-side update is shared too; the peer has no local setter call.
  EJitCoreId::setCurrentForTest(0);
  owner.setPgoEnabled(false, 0);
  EJitCoreId::setCurrentForTest(1);
  EXPECT_FALSE(peer.isPgoEnabled());
  EXPECT_EQ(state_->tier2Threshold.loadAcquire(), 0u);
}

#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
TEST_F(SharedTaskPoolTest, PgoTier2PublishWaitsForExistingWriter) {
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  EJitCoreId::setCurrentForTest(0);
  pool.setPgoEnabled(true, 1);

  ASSERT_EQ(pool.compileOrGet(5, nullptr, 0, codeFor(5)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(pool.pollOne()); // Publish Tier-1.
  auto hit = pool.tryCacheHit0D(5);
  ASSERT_EQ(hit.status, EJitCompileOrGetStatus::CacheHit);
  if (hit.hasReadToken)
    pool.releaseRead(hit.bucketIndex);
  ASSERT_EQ(pool.pendingCount(), 1u); // Tier-2 is queued.

  uint32_t bucket = bucketOfIdentity(5, nullptr, 0);
  state_->buckets[bucket].writeFlag.storeRelease(1);

  std::atomic<bool> ready{false};
  std::atomic<bool> start{false};
  std::atomic<bool> done{false};
  bool consumed = false;
  std::thread publisher([&] {
    ready.store(true, std::memory_order_release);
    while (!start.load(std::memory_order_acquire))
      std::this_thread::yield();
    consumed = pool.pollOne();
    done.store(true, std::memory_order_release);
  });

  while (!ready.load(std::memory_order_acquire))
    std::this_thread::yield();
  start.store(true, std::memory_order_release);
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  EXPECT_FALSE(done.load(std::memory_order_acquire))
      << "Tier-2 publish entered while another writer held writeFlag";

  state_->buckets[bucket].writeFlag.storeRelease(0);
  publisher.join();
  EXPECT_TRUE(consumed);
  EXPECT_EQ(pool.pendingCount(), 0u);
  EJitSharedCacheSlot *slot = findReadySlot(5);
  ASSERT_NE(slot, nullptr);
  EXPECT_EQ(slot->tier.loadRelaxed(), static_cast<uint8_t>(kEJitTierPgoUse));
}
#endif

TEST_F(SharedTaskPoolTest, PgoAdmissionSnapshotSelectsInstrumentedTier) {
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  EJitCoreId::setCurrentForTest(0);
  CapturedFailingCompile capture;
  pool.setCompiler(&mockCompileCaptureAndFail, &capture);
  pool.setPgoEnabled(true, 2);
  pool.setPgoAdmissionTestHook(&disablePgoHook, &pool);

  ASSERT_EQ(pool.compileOrGet(5, nullptr, 0, codeFor(5)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  pool.setPgoAdmissionTestHook(nullptr, nullptr);

  ASSERT_TRUE(pool.pollOne());
  ASSERT_EQ(capture.calls, 1u);
  EXPECT_EQ(stripReqTier(capture.funcIndex), 5u);
  EXPECT_EQ(decodeReqTier(capture.funcIndex), kEJitTierInstrumented)
      << "admission and queued tier must use the same PGO snapshot";
  EXPECT_EQ(state_->pgoActiveFunctionCount.loadAcquire(), 0u)
      << "Tier-1 failure must roll back the admission taken for this request";
  EXPECT_EQ(state_->pgoActiveFunctions[0].loadAcquire(), 0u);
}

// (1) A peer core crosses the Tier-2 threshold; the request travels the shared
// queue and only the OWNER worker consumes it, publishing Tier-2.
TEST_F(SharedTaskPoolTest, PeerCrossesThresholdOwnerConsumes) {
  EJitSharedTaskPool owner;
  PgoRecorder rec;
  EJitCoreId::setCurrentForTest(0);
  owner.bind(state_.get());
  owner.setCompiler(&mockCompileRecordPgo, &rec);
  owner.setMode(EJitCompileMode::Async);
  owner.setCodeSharingEnabled(true);
  owner.setPgoEnabled(true, 3);
  ASSERT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);

  owner.setInstanceEnabled(1, 4, true);
  EJitDimPair d0[1] = {dim(1, 4)};

  // Tier-1 published by the owner.
  EJitCoreId::setCurrentForTest(0);
  ASSERT_EQ(owner.compileOrGet(5, d0, 1, codeFor(5)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(owner.pollOne());
  EXPECT_EQ(rec.tier1, 1);

  // A peer facade attaches on core 1 and drives the hits.
  EJitSharedTaskPool peer;
  attachPeer(peer, state_.get(), /*core=*/1);

  // Peer hits: each increments the SHARED slot hitCount; the third crosses the
  // threshold and enqueues a Tier-2 request onto the shared queue.
  EJitCoreId::setCurrentForTest(1);
  for (int i = 0; i < 3; ++i) {
    auto Hit = peer.compileOrGet(5, d0, 1, codeFor(5));
    if (Hit.hasReadToken)
      peer.releaseRead(Hit.bucketIndex);
  }
  EXPECT_EQ(peer.pendingCount(), 1u) << "peer enqueued exactly one Tier-2";
  EXPECT_NE(state_->inFlight[5].loadRelaxed(), 0u);

  // The peer has no worker; the OWNER worker consumes the shared queue.
  EJitCoreId::setCurrentForTest(0);
  EXPECT_TRUE(owner.pollOne());
  EXPECT_EQ(rec.tier2, 1) << "owner compiled the peer-triggered Tier-2 once";

  // Tier-2 published: slot tier upgraded, fnPtr changed, queue + dedup drained.
  EJitSharedCacheSlot *s = findReadySlot(5);
  ASSERT_NE(s, nullptr);
  EXPECT_EQ(s->tier.loadRelaxed(), static_cast<uint8_t>(kEJitTierPgoUse));
  EXPECT_EQ(s->hitCount.loadRelaxed(), 0u);
  EXPECT_NE(reinterpret_cast<void *>(s->fnPtr.loadRelaxed()), codeFor(5));
  EXPECT_EQ(owner.pendingCount(), 0u);
  EXPECT_FALSE(owner.pollOne()); // queue empty
}

#if defined(EJIT_SRE_TASKPOOL_NO_RECLAIM) && defined(EJIT_SRE_SHARED_CODE_POINTERS)
TEST_F(SharedTaskPoolTest, ColdPeerRetriesT2DuringWriterReleaseWindow) {
#ifdef EJIT_SRE_SHARED_TASKPOOL_WORKER_CORE
  constexpr uint32_t OwnerCore = EJIT_SRE_SHARED_TASKPOOL_WORKER_CORE;
#else
  constexpr uint32_t OwnerCore = 0;
#endif
  constexpr uint32_t PeerCore = OwnerCore == 21 ? 22 : 21;
  constexpr uint32_t Func = 5;
  const EJitDimPair Dims[] = {dim(1, 4), dim(2, 1)};
  PgoRecorder Compiled;
  PrepareLog Prepare;
  EJitSharedTaskPool Owner, Peer;
  EJitCoreId::setCurrentForTest(OwnerCore);
  Owner.bind(state_.get());
  Owner.setCompiler(&mockCompileRecordPgo, &Compiled);
  Owner.setCodeSharingEnabled(true);
  Owner.setMode(EJitCompileMode::Async);
  Owner.setPgoEnabled(true, 1);
  ASSERT_EQ(Owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  for (auto D : Dims)
    ASSERT_TRUE(Owner.setInstanceEnabled(D.dimType, D.instanceId, true));
  ASSERT_EQ(Owner.compileOrGet(Func, Dims, 2, nullptr).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(Owner.pollOne());
  auto T1 = Owner.compileOrGet(Func, Dims, 2, nullptr);
  if (T1.hasReadToken)
    Owner.releaseRead(T1.bucketIndex);
  ASSERT_EQ(T1.status, EJitCompileOrGetStatus::CacheHit);
  ASSERT_TRUE(Owner.pollOne());
  auto *Slot = findReadySlot(Func);
  ASSERT_NE(Slot, nullptr);
  ASSERT_EQ(Slot->tier.loadAcquire(), kEJitTierPgoUse);
  auto *T2 = reinterpret_cast<void *>(Slot->fnPtr.loadAcquire());
  ASSERT_NE(T2, nullptr);
  ASSERT_EQ(Owner.pendingCount(), 0u);

  attachPeer(Peer, state_.get(), PeerCore);
  Peer.setPrepareCodeCallback(&mockPrepareCode, &Prepare);
  auto &B = state_->buckets[bucketOfIdentity(Func, Dims, 2)];
  const auto Seq = B.publishSeq.loadAcquire();
  const auto Enqueues = state_->counters.asyncEnqueues.loadAcquire();
  const auto Failures = state_->counters.executePrepareFailed.loadAcquire();
  const uint64_t PeerBit = uint64_t{1} << PeerCore;
  ASSERT_EQ(Seq & 1u, 0u);
  ASSERT_EQ(B.writeFlag.loadAcquire(), 0u);
  ASSERT_EQ(Slot->executableCoreMask.loadAcquire() & PeerBit, 0u);

  // Model bucketWriteRelease after it made publishSeq even but before it
  // clears writeFlag. Preparation succeeds; only the revalidation is busy.
  Peer.setSeqlockRetryHookForTest(
      [](void *Ctx, uint32_t) {
        static_cast<EJitSharedCacheBucket *>(Ctx)->writeFlag.storeRelease(0);
      },
      &B);
  B.writeFlag.storeRelease(1);
  auto Busy = Peer.compileOrGet(Func, Dims, 2, nullptr);
  Peer.setSeqlockRetryHookForTest(nullptr, nullptr);
  EXPECT_EQ(B.writeFlag.loadAcquire(), 0u);
  B.writeFlag.storeRelease(0); // Restore even if the hook was not reached.
  EXPECT_EQ(B.publishSeq.loadAcquire(), Seq);
  EXPECT_EQ(Busy.status, EJitCompileOrGetStatus::OffMode);
  EXPECT_TRUE(Busy.readyButNotShareable);
  EXPECT_TRUE(Busy.fastPathTerminal);
  EXPECT_EQ(Busy.fnPtr, nullptr);
  EXPECT_FALSE(Busy.hasReadToken);
  EXPECT_EQ(B.readers.loadAcquire(), 0u);
  EXPECT_EQ(Slot->executableCoreMask.loadAcquire() & PeerBit, 0u);
  EXPECT_EQ(Prepare.cores, (std::vector<uint32_t>{PeerCore}));

  auto Hit = Peer.compileOrGet(Func, Dims, 2, nullptr);
  EXPECT_EQ(Hit.status, EJitCompileOrGetStatus::CacheHit);
  EXPECT_EQ(Hit.fnPtr, T2);
  EXPECT_FALSE(Hit.readyButNotShareable);
  EXPECT_FALSE(Hit.hasReadToken);
  EXPECT_EQ(B.readers.loadAcquire(), 0u);
  EXPECT_NE(Slot->executableCoreMask.loadAcquire() & PeerBit, 0u);
  EXPECT_EQ(Prepare.cores, (std::vector<uint32_t>{PeerCore, PeerCore}));
  EXPECT_EQ(state_->counters.executePrepareFailed.loadAcquire(), Failures);
  EXPECT_EQ(state_->counters.asyncEnqueues.loadAcquire(), Enqueues);
  EJitCoreId::setCurrentForTest(OwnerCore);
  EXPECT_EQ(Owner.pendingCount(), 0u);
  EXPECT_FALSE(Owner.pollOne());
  EXPECT_EQ(Compiled.tier1, 1);
  EXPECT_EQ(Compiled.tier2, 1);
}
#endif

// (2) Two peers cross the threshold on the SAME identity; shared dedup admits
// exactly one Tier-2 request and the owner compiles it once. No permanent
// pending remains.
TEST_F(SharedTaskPoolTest, MultiplePeersTriggerOnlyOneTier2) {
  EJitSharedTaskPool owner;
  PgoRecorder rec;
  EJitCoreId::setCurrentForTest(0);
  owner.bind(state_.get());
  owner.setCompiler(&mockCompileRecordPgo, &rec);
  owner.setMode(EJitCompileMode::Async);
  owner.setCodeSharingEnabled(true);
  owner.setPgoEnabled(true, 2);
  ASSERT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  owner.setInstanceEnabled(1, 4, true);
  EJitDimPair d0[1] = {dim(1, 4)};

  // Tier-1 published.
  EJitCoreId::setCurrentForTest(0);
  ASSERT_EQ(owner.compileOrGet(5, d0, 1, codeFor(5)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(owner.pollOne());

  EJitSharedTaskPool peerA, peerB;
  attachPeer(peerA, state_.get(), /*core=*/1);
  attachPeer(peerB, state_.get(), /*core=*/2);

  // Both peers reach/exceed the threshold on the same (5, dim) identity.
  auto hitAndRelease = [&](EJitSharedTaskPool &Pool) {
    auto Hit = Pool.compileOrGet(5, d0, 1, codeFor(5));
    if (Hit.hasReadToken)
      Pool.releaseRead(Hit.bucketIndex);
  };
  EJitCoreId::setCurrentForTest(1);
  hitAndRelease(peerA);
  hitAndRelease(peerA); // crosses -> enqueue
  EJitCoreId::setCurrentForTest(2);
  hitAndRelease(peerB);
  hitAndRelease(peerB); // crosses -> AlreadyPending

  // Shared dedup coalesced both peers into a single queued Tier-2 request.
  EXPECT_EQ(owner.pendingCount(), 1u);

  EJitCoreId::setCurrentForTest(0);
  EXPECT_TRUE(owner.pollOne());  // compiles the single Tier-2
  EXPECT_FALSE(owner.pollOne()); // nothing else queued
  EXPECT_EQ(rec.tier2, 1) << "owner compiled Tier-2 exactly once for two peers";
  EXPECT_EQ(owner.pendingCount(), 0u) << "no permanent pending";

  EJitSharedCacheSlot *s = findReadySlot(5);
  ASSERT_NE(s, nullptr);
  EXPECT_EQ(s->tier.loadRelaxed(), static_cast<uint8_t>(kEJitTierPgoUse));
}

TEST_F(SharedTaskPoolTest, ConcurrentPeersCapTier1AtConfiguredSampleCount) {
  constexpr uint32_t kThreads = 8;
  constexpr uint32_t kCallsPerThread = 32;
  constexpr uint32_t kThreshold = 64;

  EJitSharedTaskPool owner;
  PgoRecorder rec;
  EJitCoreId::setCurrentForTest(0);
  owner.bind(state_.get());
  owner.setCompiler(&mockCompileRecordPgo, &rec);
  owner.setMode(EJitCompileMode::Async);
  owner.setCodeSharingEnabled(true);
  owner.setPgoEnabled(true, kThreshold);
  ASSERT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  ASSERT_EQ(owner.compileOrGet(5, nullptr, 0, codeFor(5)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(owner.pollOne());

  EJitSharedCacheSlot *slot = findReadySlot(5);
  ASSERT_NE(slot, nullptr);
  struct UnexpectedCall {
    EJitSharedTaskPool::CompileOrGetResult result;
    uint32_t call = 0;
    uint64_t hits = 0, dispatches = 0, quotaEnd = 0;
    uint32_t active = 0, pending = 0;
  } observations[kThreads][kCallsPerThread];
  uint32_t observationCount[kThreads] = {};
  void *const tier1Pointer = reinterpret_cast<void *>(slot->fnPtr.loadAcquire());

  std::atomic<uint32_t> ready{0};
  std::atomic<bool> go{false};
  std::atomic<uint32_t> tier1Calls{0};
  std::atomic<uint32_t> aotCalls{0};
  std::atomic<uint32_t> deferredCalls{0};
  std::atomic<uint32_t> unexpected{0};
  std::vector<std::thread> peers;
  for (uint32_t thread = 0; thread < kThreads; ++thread) {
    peers.emplace_back([&, thread] {
      EJitCoreId::setCurrentForTest(thread + 1);
      ready.fetch_add(1, std::memory_order_release);
      while (!go.load(std::memory_order_acquire))
        std::this_thread::yield();
      for (uint32_t call = 0; call < kCallsPerThread; ++call) {
        auto result = owner.compileOrGet(5, nullptr, 0, codeFor(5));
        const bool validDeferral =
            result.status == EJitCompileOrGetStatus::PgoAdmissionDeferred &&
            result.fnPtr == codeFor(5) && !result.hasReadToken &&
            result.bucketIndex == 0 && !result.readyButNotShareable &&
            !result.fastPathTerminal;
        bool record = false;
        if (result.status == EJitCompileOrGetStatus::CacheHit &&
            result.fnPtr == tier1Pointer) {
          tier1Calls.fetch_add(1, std::memory_order_relaxed);
        } else if (result.status == EJitCompileOrGetStatus::AlreadyPending &&
                   result.fnPtr == codeFor(5) && !result.hasReadToken) {
          aotCalls.fetch_add(1, std::memory_order_relaxed);
        } else if (validDeferral) {
          // An exhausted bounded lookup can miss the active T1 slot. Existing
          // PGO admission then explicitly defers this call to AOT, not to T1.
          aotCalls.fetch_add(1, std::memory_order_relaxed);
          deferredCalls.fetch_add(1, std::memory_order_relaxed);
          record = true;
        } else {
          unexpected.fetch_add(1, std::memory_order_relaxed);
          record = true;
        }
        if (result.hasReadToken)
          owner.releaseRead(result.bucketIndex);
        if (record) {
          // Each peer owns its records. Print only after join, without I/O or
          // extra synchronization in the contended lookup path.
          auto &observation = observations[thread][observationCount[thread]++];
          observation.result = result;
          observation.call = call;
          observation.hits = slot->hitCount.loadRelaxed();
          observation.dispatches = slot->t1DispatchCount.loadRelaxed();
          observation.quotaEnd = slot->t1QuotaEnd.loadRelaxed();
          observation.active = state_->pgoActiveFunctionCount.loadAcquire();
          observation.pending = owner.pendingCount();
        }
      }
    });
  }
  while (ready.load(std::memory_order_acquire) != kThreads)
    std::this_thread::yield();
  go.store(true, std::memory_order_release);
  for (auto &peer : peers)
    peer.join();

  for (uint32_t thread = 0; thread < kThreads; ++thread)
    for (uint32_t i = 0; i < observationCount[thread]; ++i) {
      const auto &observation = observations[thread][i];
      const auto &result = observation.result;
      std::fprintf(stderr,
                   "LEGACY_CONCURRENT_RESULT thread=%u call=%u status=%u "
                   "fnPtr=%p hasReadToken=%u bucket=%u terminal=%u "
                   "unshareable=%u hits=%llu dispatches=%llu quotaEnd=%llu "
                   "active=%u pending=%u finalGrants=%u finalAot=%u\n",
                   thread, observation.call, static_cast<unsigned>(result.status),
                   result.fnPtr, static_cast<unsigned>(result.hasReadToken),
                   result.bucketIndex,
                   static_cast<unsigned>(result.fastPathTerminal),
                   static_cast<unsigned>(result.readyButNotShareable),
                   static_cast<unsigned long long>(observation.hits),
                   static_cast<unsigned long long>(observation.dispatches),
                   static_cast<unsigned long long>(observation.quotaEnd),
                   observation.active, observation.pending, tier1Calls.load(),
                   aotCalls.load());
    }

  EXPECT_EQ(tier1Calls.load(), kThreshold);
  EXPECT_EQ(aotCalls.load(), kThreads * kCallsPerThread - kThreshold);
  EXPECT_EQ(unexpected.load(), 0u);
  EXPECT_EQ(tier1Calls.load() + aotCalls.load() + unexpected.load(),
            kThreads * kCallsPerThread);
  EXPECT_LE(deferredCalls.load(), aotCalls.load());
  EXPECT_EQ(state_->pgoDeferredMisses.loadRelaxed(), deferredCalls.load());
  EXPECT_EQ(slot->hitCount.loadRelaxed(), kThreshold);
  EXPECT_EQ(slot->tier.loadRelaxed(),
            static_cast<uint8_t>(kEJitTierInstrumented));
  EXPECT_EQ(owner.pendingCount(), 1u);

  EJitCoreId::setCurrentForTest(0);
  ASSERT_TRUE(owner.pollOne());
  EXPECT_EQ(rec.tier2, 1);
}

#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
// Drive the exact cold-peer interleaving from the coordinator's independent
// reproducer.  The hook is placed after peerPrepareSlot() has revalidated the
// old pointer; the nested owner lookup consumes the final legacy grant and can
// optionally publish Tier-2 through the real queue worker.
struct LegacyColdPublishControl {
  EJitSharedTaskPool *owner = nullptr;
  uint32_t funcIndex = 0;
  EJitDimPair dims[2] = {};
  uint32_t numDims = 0;
  bool consumeOther = true;
  bool publishTier2 = false;
  unsigned callbacks = 0;
  bool polled = false;
  EJitSharedTaskPool::CompileOrGetResult otherHit;
};

void consumeLegacyQuotaAfterColdRevalidation(void *ctx, uint32_t) {
  auto &Control = *static_cast<LegacyColdPublishControl *>(ctx);
  ++Control.callbacks;
  // The nested lookup must not recursively invoke this interleaving hook.
  Control.owner->setSeqlockRetryHookForTest(nullptr, nullptr);
  const uint32_t PeerCore = EJitCoreId::current();
  if (Control.consumeOther) {
    EJitCoreId::setCurrentForTest(0);
    const EJitDimPair *Dims = Control.numDims ? Control.dims : nullptr;
    Control.otherHit = Control.owner->compileOrGet(
        Control.funcIndex, Dims, Control.numDims, codeFor(Control.funcIndex));
    if (Control.publishTier2)
      Control.polled = Control.owner->pollOne();
  }
  EJitCoreId::setCurrentForTest(PeerCore);
}

class LegacyColdPublishIdentityTest : public SharedTaskPoolTest {
protected:
  enum class LookupKind : uint8_t { Generic, Fixed1D, Fixed2D };

  void checkColdLookup(LookupKind Kind, bool PublishTier2,
                       bool PrepareSucceeds, bool ConsumeOther = true) {
    constexpr uint32_t FuncIndex = 5;
    EJitSharedTaskPool Owner;
    PgoRecorder Compiled;
    PrepareLog Prepare;
    Prepare.succeed = PrepareSucceeds;
    EJitCoreId::setCurrentForTest(0);
    Owner.bind(state_.get());
    Owner.setCompiler(&mockCompileRecordPgo, &Compiled);
    Owner.setPrepareCodeCallback(&mockPrepareCode, &Prepare);
    Owner.setMode(EJitCompileMode::Async);
    Owner.setCodeSharingEnabled(true);
    Owner.setPgoEnabled(true, 1);
    ASSERT_EQ(Owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);

    LegacyColdPublishControl Control;
    Control.owner = &Owner;
    Control.funcIndex = FuncIndex;
    Control.consumeOther = ConsumeOther;
    Control.publishTier2 = PublishTier2;
    if (Kind != LookupKind::Generic) {
      Control.numDims = Kind == LookupKind::Fixed1D ? 1u : 2u;
      Control.dims[0] = dim(1, 4);
      if (Control.numDims == 2)
        Control.dims[1] = dim(2, 7);
      for (uint32_t I = 0; I < Control.numDims; ++I)
        ASSERT_TRUE(Owner.setInstanceEnabled(Control.dims[I].dimType,
                                             Control.dims[I].instanceId,
                                             true));
    }
    const EJitDimPair *Dims = Control.numDims ? Control.dims : nullptr;
    ASSERT_EQ(Owner.compileOrGet(FuncIndex, Dims, Control.numDims,
                                 codeFor(FuncIndex))
                  .status,
              EJitCompileOrGetStatus::EnqueuedPending);
    ASSERT_TRUE(Owner.pollOne());
    EJitSharedCacheSlot *Slot = findReadySlot(FuncIndex);
    ASSERT_NE(Slot, nullptr);
    const void *OldT1 = reinterpret_cast<void *>(Slot->fnPtr.loadAcquire());
    ASSERT_NE(OldT1, nullptr);
    ASSERT_EQ(Slot->hitCount.loadRelaxed(), 0u);

    Owner.setSeqlockRetryHookForTest(&consumeLegacyQuotaAfterColdRevalidation,
                                     &Control);
    EJitCoreId::setCurrentForTest(21);
    EJitSharedTaskPool::CompileOrGetResult LateHit;
    switch (Kind) {
    case LookupKind::Generic:
      LateHit = Owner.compileOrGet(FuncIndex, Dims, Control.numDims,
                                   codeFor(FuncIndex));
      break;
    case LookupKind::Fixed1D:
      LateHit = Owner.tryCacheHit1D(FuncIndex, Control.dims[0].dimType,
                                    Control.dims[0].instanceId);
      break;
    case LookupKind::Fixed2D:
      LateHit = Owner.tryCacheHit2D(
          FuncIndex, Control.dims[0].dimType, Control.dims[0].instanceId,
          Control.dims[1].dimType, Control.dims[1].instanceId);
      break;
    }
    Owner.setSeqlockRetryHookForTest(nullptr, nullptr);
    EJitCoreId::setCurrentForTest(0);

    ASSERT_EQ(Control.callbacks, 1u);
    ASSERT_EQ(Prepare.cores.size(), 1u);
    if (ConsumeOther)
      ASSERT_EQ(Control.otherHit.status, EJitCompileOrGetStatus::CacheHit);
    ASSERT_EQ(Control.polled, PublishTier2);
    ASSERT_EQ(Compiled.tier2, PublishTier2 ? 1 : 0);
    if (PublishTier2) {
      ASSERT_EQ(Slot->tier.loadRelaxed(),
                static_cast<uint8_t>(kEJitTierPgoUse));
      ASSERT_NE(reinterpret_cast<void *>(Slot->fnPtr.loadAcquire()), OldT1);
      // Publishing Tier-2 starts a fresh slot session; the late old lookup
      // must not charge this replacement's legacy counter.
      ASSERT_EQ(Slot->hitCount.loadRelaxed(), 0u);
    } else {
      ASSERT_EQ(Slot->tier.loadRelaxed(),
                static_cast<uint8_t>(kEJitTierInstrumented));
    }

    const unsigned OldT1Grants =
        (ConsumeOther && Control.otherHit.status ==
                             EJitCompileOrGetStatus::CacheHit &&
         Control.otherHit.fnPtr == OldT1 ? 1u : 0u) +
        (LateHit.status == EJitCompileOrGetStatus::CacheHit &&
                 LateHit.fnPtr == OldT1
             ? 1u
             : 0u);
    EXPECT_EQ(OldT1Grants, ConsumeOther ? 1u : 0u)
        << "a late cold lookup must not bypass the closed legacy T1 quota";
    if (PublishTier2 || (ConsumeOther && PrepareSucceeds)) {
      EXPECT_EQ(LateHit.status, EJitCompileOrGetStatus::AlreadyPending);
      // The generic compileOrGet() surfaces the caller's fallback pointer on
      // a non-hit terminal; fixed-dimension fast entries leave fnPtr empty.
      // In either case status, rather than fnPtr, proves that no old T1 grant
      // escaped the closed quota.
      if (Kind == LookupKind::Generic)
        EXPECT_EQ(LateHit.fnPtr, codeFor(FuncIndex));
      else
        EXPECT_EQ(LateHit.fnPtr, nullptr);
    }
    if (!PrepareSucceeds) {
      EXPECT_EQ(LateHit.status, EJitCompileOrGetStatus::OffMode);
      EXPECT_EQ(LateHit.fnPtr, codeFor(FuncIndex));
      EXPECT_EQ(Slot->hitCount.loadRelaxed(), 1u);
    }
  }
};

TEST_F(LegacyColdPublishIdentityTest,
       ClosedQuotaWithoutPublishDoesNotGrantOldT1) {
  checkColdLookup(LookupKind::Generic, /*PublishTier2=*/false,
                  /*PrepareSucceeds=*/true);
}

TEST_F(LegacyColdPublishIdentityTest,
       ColdRevalidatedLookupRejectsRepublishedOldT1) {
  checkColdLookup(LookupKind::Generic, /*PublishTier2=*/true,
                  /*PrepareSucceeds=*/true);
}

TEST_F(LegacyColdPublishIdentityTest,
       FixedDimensionColdRevalidatedLookupRejectsRepublishedOldT1) {
  checkColdLookup(LookupKind::Fixed1D, /*PublishTier2=*/true,
                  /*PrepareSucceeds=*/true);
}

TEST_F(LegacyColdPublishIdentityTest,
       FixedTwoDimensionColdRevalidatedLookupRejectsRepublishedOldT1) {
  checkColdLookup(LookupKind::Fixed2D, /*PublishTier2=*/true,
                  /*PrepareSucceeds=*/true);
}

TEST_F(LegacyColdPublishIdentityTest,
       FailedColdPreparationStillConsumesNoT1Grant) {
  checkColdLookup(LookupKind::Generic, /*PublishTier2=*/false,
                  /*PrepareSucceeds=*/false, /*ConsumeOther=*/false);
}

struct LegacyBucketPrepareControl {
  bool succeed = false;
  std::atomic<bool> reached{false};
};

bool prepareForLegacyBucketTest(void *Ctx, const void *) {
  auto &Control = *static_cast<LegacyBucketPrepareControl *>(Ctx);
  Control.reached.store(true, std::memory_order_release);
  return Control.succeed;
}

class LegacyColdBucketLockTest : public SharedTaskPoolTest {
protected:
  enum class LookupKind { Generic, Fixed0D, Fixed1D, Fixed2D };

  void checkBucketExclusion(bool PrepareSucceeds, LookupKind Kind) {
    constexpr uint32_t FuncIndex = 5;
    EJitSharedTaskPool Owner;
    PgoRecorder Compiled;
    LegacyBucketPrepareControl Prepare;
    Prepare.succeed = PrepareSucceeds;
    EJitCoreId::setCurrentForTest(0);
    Owner.bind(state_.get());
    Owner.setCompiler(&mockCompileRecordPgo, &Compiled);
    Owner.setPrepareCodeCallback(&prepareForLegacyBucketTest, &Prepare);
    Owner.setMode(EJitCompileMode::Async);
    Owner.setCodeSharingEnabled(true);
    Owner.setPgoEnabled(true, 1);
    ASSERT_EQ(Owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);
    const uint32_t NumDims = Kind == LookupKind::Fixed2D ? 2u :
                            Kind == LookupKind::Fixed1D ? 1u : 0u;
    const EJitDimPair Dims[] = {dim(1, 4), dim(2, 7)};
    for (uint32_t I = 0; I < NumDims; ++I)
      ASSERT_TRUE(Owner.setInstanceEnabled(Dims[I].dimType,
                                          Dims[I].instanceId, true));
    ASSERT_EQ(Owner.compileOrGet(FuncIndex, Dims, NumDims, codeFor(FuncIndex))
                  .status,
              EJitCompileOrGetStatus::EnqueuedPending);
    ASSERT_TRUE(Owner.pollOne());
    auto *Slot = findReadySlot(FuncIndex);
    ASSERT_NE(Slot, nullptr);
    uint32_t Bucket = kEJitSharedCacheBuckets;
    for (uint32_t B = 0; B < kEJitSharedCacheBuckets; ++B)
      for (uint32_t S = 0; S < kEJitSharedCacheSlots; ++S)
        if (&state_->buckets[B].slots[S] == Slot)
          Bucket = B;
    ASSERT_LT(Bucket, kEJitSharedCacheBuckets);
    ASSERT_NE(Bucket, 0u);
    ASSERT_EQ(Slot->hitCount.loadRelaxed(), 0u);
    Prepare.reached.store(false, std::memory_order_relaxed);
    std::atomic<bool> Completed{false};
    EJitSharedTaskPool::CompileOrGetResult Result;

    // Hold the actual slot's publication lock, not the default bucket0 lock.
    // Release and join before assertions so a failed test cannot strand a peer.
    state_->buckets[Bucket].observationLock.storeRelease(1);
    std::thread Peer([&] {
      EJitCoreId::setCurrentForTest(21);
      switch (Kind) {
      case LookupKind::Generic:
        Result = Owner.compileOrGet(FuncIndex, Dims, NumDims, codeFor(FuncIndex));
        break;
      case LookupKind::Fixed0D:
        Result = Owner.tryCacheHit0D(FuncIndex);
        break;
      case LookupKind::Fixed1D:
        Result = Owner.tryCacheHit1D(FuncIndex, Dims[0].dimType,
                                    Dims[0].instanceId);
        break;
      case LookupKind::Fixed2D:
        Result = Owner.tryCacheHit2D(FuncIndex, Dims[0].dimType,
                                    Dims[0].instanceId, Dims[1].dimType,
                                    Dims[1].instanceId);
        break;
      }
      Completed.store(true, std::memory_order_release);
    });
    const auto Deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(500);
    while (!Completed.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < Deadline)
      std::this_thread::yield();
    const bool Reached = Prepare.reached.load(std::memory_order_acquire);
    const bool Escaped = Completed.load(std::memory_order_acquire);
    const uint64_t ChargedWhileLocked = Slot->hitCount.loadRelaxed();
    state_->buckets[Bucket].observationLock.storeRelease(0);
    Peer.join();
    EJitCoreId::setCurrentForTest(0);

    ASSERT_TRUE(Reached);
    EXPECT_FALSE(Escaped);
    EXPECT_EQ(ChargedWhileLocked, 0u);
    EXPECT_EQ(Slot->hitCount.loadRelaxed(), 1u);
    if (!PrepareSucceeds) {
      EXPECT_NE(Result.status, EJitCompileOrGetStatus::CacheHit);
      EXPECT_TRUE(Result.readyButNotShareable);
      EXPECT_FALSE(Result.hasReadToken);
      EXPECT_EQ(Owner.pendingCount(), 0u);
      EXPECT_EQ(Compiled.tier2, 0);
    }
  }
};

TEST_F(LegacyColdBucketLockTest, SuccessfulPrepareWaitsForActualBucket) {
  checkBucketExclusion(true, LookupKind::Generic);
}

TEST_F(LegacyColdBucketLockTest, FailedPrepareWaitsForActualBucket) {
  checkBucketExclusion(false, LookupKind::Generic);
}

TEST_F(LegacyColdBucketLockTest, FailedFixed0DPrepareWaitsForActualBucket) {
  checkBucketExclusion(false, LookupKind::Fixed0D);
}

TEST_F(LegacyColdBucketLockTest, FailedFixed1DPrepareWaitsForActualBucket) {
  checkBucketExclusion(false, LookupKind::Fixed1D);
}

TEST_F(LegacyColdBucketLockTest, FailedFixed2DPrepareWaitsForActualBucket) {
  checkBucketExclusion(false, LookupKind::Fixed2D);
}

TEST_F(SharedTaskPoolTest,
       NoReclaimLegacySeqlockRetryDoesNotConsumeHitCountQuota) {
  constexpr uint32_t kThreshold = 2;
  EJitSharedTaskPool owner;
  PgoRecorder rec;
  EJitCoreId::setCurrentForTest(0);
  owner.bind(state_.get());
  owner.setCompiler(&mockCompileRecordPgo, &rec);
  owner.setMode(EJitCompileMode::Async);
  owner.setCodeSharingEnabled(true);
  owner.setPgoEnabled(true, kThreshold);
  ASSERT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);

  // Publish one instrumented Tier-1 slot. The subsequent calls are ordinary
  // legacy hits (request-attempt/representative admission is disabled).
  ASSERT_EQ(owner.compileOrGet(5, nullptr, 0, codeFor(5)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(owner.pollOne());
  EJitSharedCacheSlot *slot = findReadySlot(5);
  ASSERT_NE(slot, nullptr);
  EXPECT_EQ(slot->hitCount.loadRelaxed(), 0u);

  LegacySeqlockRetryControl control{state_.get()};
  owner.setSeqlockRetryHookForTest(&forceOneLegacySeqlockRetry, &control);
  auto first = owner.compileOrGet(5, nullptr, 0, codeFor(5));
  owner.setSeqlockRetryHookForTest(nullptr, nullptr);

  // The forced retry discarded its first resolve. Exactly one accepted lookup
  // charges hitCount, returns one Tier-1 grant, and performs one simulated
  // Tier-1 dispatch. No Tier-2 work is armed yet.
  ASSERT_GE(control.callbacks, 2u);
  EXPECT_TRUE(control.forced);
  EXPECT_EQ(first.status, EJitCompileOrGetStatus::CacheHit);
  ASSERT_NE(first.fnPtr, nullptr);
  EXPECT_EQ(slot->hitCount.loadRelaxed(), 1u);
  EXPECT_EQ(owner.pendingCount(), 0u);
  uint32_t grantedT1 = first.status == EJitCompileOrGetStatus::CacheHit ? 1 : 0;
  uint32_t executedT1 = first.fnPtr ? 1 : 0;

  // The next accepted lookup reaches the threshold exactly once, returns the
  // final real Tier-1 grant, and arms one Tier-2 request for the owner worker.
  auto second = owner.compileOrGet(5, nullptr, 0, codeFor(5));
  EXPECT_EQ(second.status, EJitCompileOrGetStatus::CacheHit);
  EXPECT_EQ(second.fnPtr, first.fnPtr);
  EXPECT_EQ(slot->hitCount.loadRelaxed(), kThreshold);
  EXPECT_EQ(owner.pendingCount(), 1u);
  grantedT1 += second.status == EJitCompileOrGetStatus::CacheHit ? 1 : 0;
  executedT1 += second.fnPtr ? 1 : 0;
  EXPECT_EQ(grantedT1, kThreshold);
  EXPECT_EQ(executedT1, kThreshold);

  // The Tier-2 worker consumes the single frozen quota and resets legacy
  // hitCount on the publish; this distinguishes a real freeze from a lost
  // charge that only made the old test report tier1Calls=63.
  ASSERT_TRUE(owner.pollOne());
  EXPECT_EQ(rec.tier1, 1);
  EXPECT_EQ(rec.tier2, 1);
  EXPECT_EQ(slot->tier.loadRelaxed(), static_cast<uint8_t>(kEJitTierPgoUse));
  EXPECT_EQ(slot->hitCount.loadRelaxed(), 0u);
  EXPECT_EQ(owner.pendingCount(), 0u);
}

TEST_F(SharedTaskPoolTest,
       NoReclaimExhaustedSeqlockReturnsExplicitAdmissionFallback) {
  constexpr uint32_t kThreshold = 64;
  EJitSharedTaskPool owner;
  PgoRecorder rec;
  EJitCoreId::setCurrentForTest(0);
  owner.bind(state_.get());
  owner.setCompiler(&mockCompileRecordPgo, &rec);
  owner.setMode(EJitCompileMode::Async);
  owner.setCodeSharingEnabled(true);
  owner.setPgoEnabled(true, kThreshold);
  ASSERT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  ASSERT_EQ(owner.compileOrGet(5, nullptr, 0, codeFor(5)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(owner.pollOne());

  EJitSharedCacheSlot *slot = findReadySlot(5);
  ASSERT_NE(slot, nullptr);
  uint32_t bucketIndex = kEJitSharedCacheBuckets;
  for (uint32_t b = 0; b < kEJitSharedCacheBuckets; ++b)
    for (uint32_t s = 0; s < kEJitSharedCacheSlots; ++s)
      if (&state_->buckets[b].slots[s] == slot)
        bucketIndex = b;
  ASSERT_LT(bucketIndex, kEJitSharedCacheBuckets);

  const uint32_t seqBefore =
      state_->buckets[bucketIndex].publishSeq.loadAcquire();
  const uint64_t hitsBefore = slot->hitCount.loadRelaxed();
  const uint64_t dispatchesBefore = slot->t1DispatchCount.loadRelaxed();
  const uint64_t quotaEndBefore = slot->t1QuotaEnd.loadRelaxed();
  const uint32_t pendingBefore = owner.pendingCount();
  const uint32_t activeBefore = state_->pgoActiveFunctionCount.loadAcquire();
  const uint64_t deferredBefore = state_->pgoDeferredMisses.loadRelaxed();
  ASSERT_EQ(hitsBefore, 0u);
  ASSERT_EQ(dispatchesBefore, 0u);
  ASSERT_EQ(slot->t1DispatchLimit.loadRelaxed(), 0u)
      << "legacy publish has no observed-dispatch quota";
  ASSERT_EQ(pendingBefore, 0u);
  ASSERT_EQ(activeBefore, 1u);

  LegacySeqlockRetryControl control{state_.get()};
  owner.setSeqlockRetryHookForTest(&forceEveryLegacySeqlockRetry, &control);
  auto result = owner.compileOrGet(5, nullptr, 0, codeFor(5));
  owner.setSeqlockRetryHookForTest(nullptr, nullptr);

  const bool returnedGrant =
      result.status == EJitCompileOrGetStatus::CacheHit && result.fnPtr;
  const bool simulatedExecution = returnedGrant;
  std::fprintf(stderr,
               "NRC_STATUS_PROBE status=%u fnPtr=%p hasReadToken=%u "
               "bucketIndex=%u fastPathTerminal=%u readyButNotShareable=%u "
               "callbacks=%u seq=%u->%u hitCount=%llu t1Dispatch=%llu "
               "t1Limit=%llu quotaEnd=%llu pending=%u active=%u "
               "deferred=%llu->%llu returnedGrant=%u simulatedExecution=%u\n",
               static_cast<unsigned>(result.status), result.fnPtr,
               static_cast<unsigned>(result.hasReadToken),
               static_cast<unsigned>(result.bucketIndex),
               static_cast<unsigned>(result.fastPathTerminal),
               static_cast<unsigned>(result.readyButNotShareable),
               control.callbacks, seqBefore,
               state_->buckets[bucketIndex].publishSeq.loadAcquire(),
               static_cast<unsigned long long>(slot->hitCount.loadRelaxed()),
               static_cast<unsigned long long>(slot->t1DispatchCount.loadRelaxed()),
               static_cast<unsigned long long>(slot->t1DispatchLimit.loadRelaxed()),
               static_cast<unsigned long long>(slot->t1QuotaEnd.loadRelaxed()),
               owner.pendingCount(),
               state_->pgoActiveFunctionCount.loadAcquire(),
               static_cast<unsigned long long>(deferredBefore),
               static_cast<unsigned long long>(state_->pgoDeferredMisses.loadRelaxed()),
               static_cast<unsigned>(returnedGrant),
               static_cast<unsigned>(simulatedExecution));

  // Four exhausted load-only attempts become one explicit slow-path PGO
  // admission deferral. The caller receives its AOT fallback and no returned
  // pointer is counted as a Tier-1 grant or simulated execution.
  EXPECT_EQ(control.callbacks, 4u);
  EXPECT_EQ(result.status, EJitCompileOrGetStatus::PgoAdmissionDeferred);
  EXPECT_EQ(result.fnPtr, codeFor(5));
  EXPECT_FALSE(result.hasReadToken);
  EXPECT_EQ(result.bucketIndex, 0u);
  EXPECT_FALSE(result.readyButNotShareable);
  EXPECT_FALSE(result.fastPathTerminal);
  EXPECT_EQ(state_->buckets[bucketIndex].publishSeq.loadAcquire(),
            seqBefore + 8u);
  EXPECT_EQ(slot->hitCount.loadRelaxed(), hitsBefore)
      << "discarded seqlock resolves must not charge legacy hotness";
  EXPECT_EQ(slot->t1DispatchCount.loadRelaxed(), dispatchesBefore)
      << "AOT fallback is not a returned Tier-1 grant";
  EXPECT_EQ(slot->t1QuotaEnd.loadRelaxed(), quotaEndBefore);
  EXPECT_EQ(owner.pendingCount(), pendingBefore);
  EXPECT_EQ(state_->pgoActiveFunctionCount.loadAcquire(), activeBefore);
  EXPECT_EQ(state_->pgoDeferredMisses.loadRelaxed(), deferredBefore + 1u);
  EXPECT_EQ(rec.tier1, 1);
  EXPECT_EQ(rec.tier2, 0);
}
#endif

#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
// (3) NO_RECLAIM: two DISTINCT identities each trigger Tier-2; the second
// request must carry its OWN generation/version snapshot, never inherit the
// first's (the stale-request bug the removed generation==0 sentinel caused).
TEST_F(SharedTaskPoolTest, NoReclaimDistinctTier2RequestsUseOwnSnapshots) {
  EJitSharedTaskPool owner;
  PgoRecorder rec;
  EJitCoreId::setCurrentForTest(0);
  owner.bind(state_.get());
  owner.setCompiler(&mockCompileRecordPgo, &rec);
  owner.setMode(EJitCompileMode::Async);
  owner.setCodeSharingEnabled(true);
  ASSERT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);

  // Two functions on two instances with DISTINCT versions.
  owner.setInstanceEnabled(1, 4, true);  // version 1
  owner.setInstanceEnabled(2, 7, true);  // version 1
  owner.setInstanceEnabled(2, 7, false); // version 2
  owner.setInstanceEnabled(2, 7, true);  // version 3
  EJitDimPair dA[1] = {dim(1, 4)};
  EJitDimPair dB[1] = {dim(2, 7)};
  ASSERT_EQ(state_->version[1][4].loadAcquire(), 1u);
  ASSERT_EQ(state_->version[2][7].loadAcquire(), 3u);

  // Tier-1 for both.
  EJitCoreId::setCurrentForTest(0);
  ASSERT_EQ(owner.compileOrGet(5, dA, 1, codeFor(5)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(owner.pollOne());
  ASSERT_EQ(owner.compileOrGet(6, dB, 1, codeFor(6)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(owner.pollOne());

  owner.setPgoEnabled(true, 1); // a single hit arms

  // Trigger + consume A, then B — consecutively.
  auto HitA = owner.compileOrGet(5, dA, 1, codeFor(5));
  if (HitA.hasReadToken)
    owner.releaseRead(HitA.bucketIndex);
  ASSERT_TRUE(owner.pollOne());
  auto HitB = owner.compileOrGet(6, dB, 1, codeFor(6));
  if (HitB.hasReadToken)
    owner.releaseRead(HitB.bucketIndex);
  ASSERT_TRUE(owner.pollOne());

  ASSERT_EQ(rec.tier2, 2u);
  // The two Tier-2 requests carried their OWN identity + version snapshot.
  ASSERT_EQ(rec.t2Func.size(), 2u);
  EXPECT_EQ(rec.t2Func[0], 5u);
  EXPECT_EQ(rec.t2Ver0[0], 1u);
  EXPECT_EQ(rec.t2Func[1], 6u);
  EXPECT_EQ(rec.t2Ver0[1], 3u)
      << "second Tier-2 must use its own version, not inherit the first's";
}
#endif // EJIT_SRE_TASKPOOL_NO_RECLAIM

// (4) Two specializations with the SAME funcIndex + same numDims but different
// dims that COLLIDE into one bucket. Triggering Tier-2 on one must snapshot
// THAT slot's version, never the colliding sibling's.
TEST_F(SharedTaskPoolTest, SameFuncSameNumDimsBucketCollisionUsesExactSlot) {
  EJitSharedTaskPool owner;
  PgoRecorder rec;
  EJitCoreId::setCurrentForTest(0);
  owner.bind(state_.get());
  owner.setCompiler(&mockCompileRecordPgo, &rec);
  owner.setMode(EJitCompileMode::Async);
  owner.setCodeSharingEnabled(true);
  ASSERT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);

  // Find two instanceIds on dimType 1 whose (funcIndex=5, 1-dim) identities
  // hash to the SAME bucket.
  const uint32_t funcIndex = 5;
  uint32_t instA = 0, instB = 0;
  bool found = false;
  for (uint32_t i = 1; i < kEJitSharedInstances && !found; ++i) {
    EJitDimPair di[1] = {dim(1, i)};
    uint32_t bi = bucketOfIdentity(funcIndex, di, 1);
    for (uint32_t j = i + 1; j < kEJitSharedInstances && !found; ++j) {
      EJitDimPair dj[1] = {dim(1, j)};
      if (bucketOfIdentity(funcIndex, dj, 1) == bi) {
        instA = i;
        instB = j;
        found = true;
      }
    }
  }
  ASSERT_TRUE(found) << "need two colliding identities";
  EJitDimPair dA[1] = {dim(1, instA)};
  EJitDimPair dB[1] = {dim(1, instB)};
  ASSERT_EQ(bucketOfIdentity(funcIndex, dA, 1),
            bucketOfIdentity(funcIndex, dB, 1));

  // Give the two instances DISTINCT versions: A=1, B=3.
  owner.setInstanceEnabled(1, instA, true);  // A version 1
  owner.setInstanceEnabled(1, instB, true);  // B version 1
  owner.setInstanceEnabled(1, instB, false); // B version 2
  owner.setInstanceEnabled(1, instB, true);  // B version 3
  ASSERT_EQ(state_->version[1][instA].loadAcquire(), 1u);
  ASSERT_EQ(state_->version[1][instB].loadAcquire(), 3u);

  // Tier-1 for both (they land in the same bucket, distinct slots).
  EJitCoreId::setCurrentForTest(0);
  ASSERT_EQ(owner.compileOrGet(funcIndex, dA, 1, codeFor(funcIndex)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(owner.pollOne());
  ASSERT_EQ(owner.compileOrGet(funcIndex, dB, 1, codeFor(funcIndex)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(owner.pollOne());

  owner.setPgoEnabled(true, 1);

  // Trigger Tier-2 on A ONLY: the snapshot must come from A's slot (version 1).
  {
    auto h = owner.compileOrGet(funcIndex, dA, 1, codeFor(funcIndex));
    if (h.hasReadToken)
      owner.releaseRead(h.bucketIndex);
  }
  ASSERT_TRUE(owner.pollOne());

  ASSERT_EQ(rec.tier2, 1u);
  ASSERT_EQ(rec.t2Func.size(), 1u);
  EXPECT_EQ(rec.t2Func[0], funcIndex);
  EXPECT_EQ(rec.t2Ver0[0], 1u)
      << "Tier-2 must snapshot the hit slot (A, version 1), not the colliding "
         "sibling (B, version 3)";
}

// (5) A full queue makes the Tier-2 enqueue fail; the in-flight dedup bit is
// rolled back so a later hit (after space frees) can retrigger and succeed.
TEST_F(SharedTaskPoolTest, Tier2QueueFullRollsBackDedup) {
  EJitSharedTaskPool pool;
  bringUpOwner(pool);
  EJitCoreId::setCurrentForTest(0);
  pool.setInstanceEnabled(1, 4, true);
  EJitDimPair d0[1] = {dim(1, 4)};

  // Publish Tier-1 for the target (funcIndex 5).
  ASSERT_EQ(pool.compileOrGet(5, d0, 1, codeFor(5)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(pool.pollOne());

  // Fill the shared queue with ordinary undrained requests until full, then
  // enable PGO so staged admission does not intentionally defer the fillers.
  bool full = false;
  uint32_t f = 100;
  for (; f < 100 + kEJitSharedQueueSlots + 8; ++f) {
    auto rr = pool.compileOrGet(f, nullptr, 0, codeFor(f));
    if (rr.status == EJitCompileOrGetStatus::QueueFullFallback) {
      full = true;
      break;
    }
  }
  ASSERT_TRUE(full) << "expected the shared queue to reach capacity";
  EJitSharedDiagnostics fullDiag;
  pool.getDiagnostics(fullDiag);
  EXPECT_EQ(fullDiag.queueDepth,
            static_cast<uint32_t>(kEJitSharedQueueSlots));
  EXPECT_EQ(pool.pendingCount(), kEJitSharedQueueSlots)
      << "every physically queued filler must own a dedup claim";
  pool.setPgoEnabled(true, 1);

  // A hit on the target arms Tier-2, but the enqueue fails (queue full) and the
  // in-flight bit is rolled back (dedupClear strips the encoded tier bits).
  ASSERT_EQ(state_->inFlight[5].loadRelaxed(), 0u);
  auto hit = pool.compileOrGet(5, d0, 1, codeFor(5));
  EXPECT_EQ(hit.status, EJitCompileOrGetStatus::CacheHit);
  EXPECT_EQ(state_->inFlight[5].loadRelaxed(), 0u)
      << "queue-full Tier-2 must roll back its in-flight claim";
  if (hit.hasReadToken)
    pool.releaseRead(hit.bucketIndex);
  pool.getDiagnostics(fullDiag);
  EXPECT_EQ(fullDiag.queueDepth,
            static_cast<uint32_t>(kEJitSharedQueueSlots))
      << "failed Tier-2 enqueue must leave the physical queue unchanged";

  // Free a few queue slots (keep most fillers queued so the target's Tier-1
  // slot is not evicted by a full recompile storm before we retry).
  (void)pool.pollBudget(8);

  // Now the target can retrigger and successfully enqueue its Tier-2.
  auto hit2 = pool.compileOrGet(5, d0, 1, codeFor(5));
  EXPECT_EQ(hit2.status, EJitCompileOrGetStatus::CacheHit);
  EXPECT_NE(state_->inFlight[5].loadRelaxed(), 0u)
      << "retry after space frees must claim the in-flight bit";
  if (hit2.hasReadToken)
    pool.releaseRead(hit2.bucketIndex);

  // Drain the rest of the queue; the retried Tier-2 (queued at the tail, after
  // all fillers) is compiled last and publishes func 5 at tier PGOUse.
  (void)pool.pollBudget(kEJitSharedQueueSlots * 2);
  EXPECT_EQ(state_->inFlight[5].loadRelaxed(), 0u);
  EJitSharedCacheSlot *s = findReadySlot(5);
  ASSERT_NE(s, nullptr);
  EXPECT_EQ(s->tier.loadRelaxed(), static_cast<uint8_t>(kEJitTierPgoUse));
}

// (6) The encoded Tier-2 funcIndex must leave NO in-flight bit after success,
// version mismatch, OR compile failure — i.e. dedupClear strips the tier bits.
TEST_F(SharedTaskPoolTest, Tier2DedupClearStripsTierBits) {
  EJitSharedTaskPool pool;
  PgoRecorder rec;
  EJitCoreId::setCurrentForTest(0);
  pool.bind(state_.get());
  pool.setCompiler(&mockCompileRecordPgo, &rec);
  pool.setMode(EJitCompileMode::Async);
  ASSERT_EQ(pool.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  pool.setPgoEnabled(true, 1);

  // --- Phase A: successful Tier-2 clears the in-flight bit. ---
  pool.setInstanceEnabled(1, 4, true);
  EJitDimPair dA[1] = {dim(1, 4)};
  ASSERT_EQ(pool.compileOrGet(7, dA, 1, codeFor(7)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(pool.pollOne());
  {
    auto h = pool.compileOrGet(7, dA, 1, codeFor(7)); // arm -> enqueue
    if (h.hasReadToken)
      pool.releaseRead(h.bucketIndex);
  }
  EXPECT_NE(state_->inFlight[7].loadRelaxed(), 0u);
  ASSERT_TRUE(pool.pollOne()); // publish Tier-2
  EXPECT_EQ(state_->inFlight[7].loadRelaxed(), 0u)
      << "successful Tier-2 must clear the stripped-funcIndex in-flight bit";

  // --- Phase B: version mismatch drops Tier-2 and clears the in-flight bit.
  // ---
  pool.setInstanceEnabled(3, 9, true);
  EJitDimPair dB[1] = {dim(3, 9)};
  ASSERT_EQ(pool.compileOrGet(8, dB, 1, codeFor(8)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(pool.pollOne());
  {
    auto h = pool.compileOrGet(8, dB, 1, codeFor(8)); // arm -> enqueue
    if (h.hasReadToken)
      pool.releaseRead(h.bucketIndex);
  }
  EXPECT_NE(state_->inFlight[8].loadRelaxed(), 0u);
  pool.setInstanceEnabled(3, 9, false); // version bump invalidates the request
  pool.setInstanceEnabled(3, 9, true);
  ASSERT_TRUE(pool.pollOne()); // worker drops it at the version checkpoint
  EXPECT_EQ(state_->inFlight[8].loadRelaxed(), 0u)
      << "version-mismatch Tier-2 must still clear the in-flight bit";

  // --- Phase C: compile failure clears the in-flight bit. ---
  pool.setCompiler(&mockCompileFailTier2, nullptr); // fail only PGOUse
  pool.setInstanceEnabled(5, 2, true);
  EJitDimPair dC[1] = {dim(5, 2)};
  ASSERT_EQ(pool.compileOrGet(9, dC, 1, codeFor(9)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(pool.pollOne()); // Tier-1 succeeds (mockCompileFailTier2)
  {
    auto h = pool.compileOrGet(9, dC, 1, codeFor(9)); // arm -> enqueue
    if (h.hasReadToken)
      pool.releaseRead(h.bucketIndex);
  }
  EXPECT_NE(state_->inFlight[9].loadRelaxed(), 0u);
  ASSERT_TRUE(pool.pollOne()); // Tier-2 compile fails
  EXPECT_EQ(state_->inFlight[9].loadRelaxed(), 0u)
      << "failed Tier-2 compile must clear the in-flight bit";
  EXPECT_EQ(state_->pgoActiveFunctionCount.loadAcquire(), 1u)
      << "valid Tier-1 remains instrumented, so staged admission must stay "
         "with this function for a later Tier-2 retry";
}

//===----------------------------------------------------------------------===//
// Owner-only engine lifecycle. Only the elected owner builds an ORC engine, and
// it releases it when it gives ownership up, so a handoff never leaves two.
//===----------------------------------------------------------------------===//

// Winner-only, and BEFORE the worker exists and before Ready is published: the
// worker can compile the instant it starts and a peer can enqueue the instant
// it sees Ready, so an engine built after either would be too late.
//
// Excluded from the fixed-worker-core test config (EJIT_TEST_FIXED_WORKER_CORE
// pins the worker to core 0): this test needs a NON-designated core (3) to win
// the election, which the fixed-core policy forbids by design.
#ifndef EJIT_SRE_SHARED_TASKPOOL_WORKER_CORE
TEST_F(SharedTaskPoolTest, OwnerSetupRunsOnTheWinnerBeforeWorkerAndReady) {
  WorkerHooks hooks;
  OwnerEngineLog winner, loser;
  winner.state = state_.get();
  winner.hooks = &hooks;
  loser.state = state_.get();

  EJitSharedTaskPool c0, c1;
  for (auto *pool : {&c0, &c1}) {
    pool->bind(state_.get());
    pool->setCompiler(&mockCompile, nullptr);
    pool->setMode(EJitCompileMode::Async);
  }
  c0.setWorkerHooks(&mockWorkerStart, &mockWorkerStop, &hooks);
  c0.setOwnerElectedCallback(&mockOwnerElected, &winner);
  c1.setOwnerElectedCallback(&mockOwnerElected, &loser);

  EJitCoreId::setCurrentForTest(3);
  ASSERT_EQ(c0.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  EJitCoreId::setCurrentForTest(4);
  ASSERT_EQ(c1.init(), EJitSharedTaskPool::InitResult::AttachedReady);

  EXPECT_EQ(winner.built, 1);
  EXPECT_EQ(winner.coreAtBuild, 3u);
  EXPECT_EQ(loser.built, 0) << "a peer built an LLJIT it can never use";

  EXPECT_EQ(winner.stateAtBuild,
            static_cast<uint32_t>(EJitSharedInitState::Initializing));
  EXPECT_EQ(winner.workerStartsAtBuild, 0);
  EXPECT_EQ(winner.taskIdAtBuild, 0ull);
  EXPECT_EQ(hooks.starts, 1);
  EXPECT_EQ(state_->initState.loadAcquire(),
            static_cast<uint32_t>(EJitSharedInitState::Ready));
}
#endif // !EJIT_SRE_SHARED_TASKPOOL_WORKER_CORE

// A failed engine build is a clean init failure: OwnerSetupFailed, no worker.
TEST_F(SharedTaskPoolTest, OwnerSetupFailureStartsNoWorker) {
  WorkerHooks hooks;
  OwnerEngineLog log;
  log.failBuild = true;

  EJitSharedTaskPool owner;
  EJitCoreId::setCurrentForTest(0);
  owner.bind(state_.get());
  owner.setCompiler(&mockCompile, nullptr);
  owner.setWorkerHooks(&mockWorkerStart, &mockWorkerStop, &hooks);
  owner.setOwnerElectedCallback(&mockOwnerElected, &log);
  owner.setMode(EJitCompileMode::Async);

  EXPECT_EQ(owner.init(), EJitSharedTaskPool::InitResult::OwnerFailed);
  EXPECT_EQ(log.built, 1);
  EXPECT_EQ(hooks.starts, 0) << "a worker with no compiler behind it";
  EXPECT_EQ(state_->lastInitError.loadAcquire(),
            static_cast<uint32_t>(EJitSharedInitError::OwnerSetupFailed));
  EXPECT_FALSE(owner.isOwner());
  EXPECT_FALSE(owner.asyncServiceAvailable());
}

// The handoff: the old owner releases its engine and the new one builds its
// own, so the system never holds two. Release lands after the worker join and
// before the blob is up for election again.
//
// Excluded from the fixed-worker-core test config: the handoff here is to a
// DIFFERENT core (the peer at core 1), which the fixed-core policy forbids -
// under it only the designated core (0) may re-win, which the fixed-core tests
// below cover directly.
#ifndef EJIT_SRE_SHARED_TASKPOOL_WORKER_CORE
TEST_F(SharedTaskPoolTest, ReElectionReleasesTheOldEngineAndBuildsTheNew) {
  WorkerHooks ownerHooks, peerHooks;
  OwnerEngineLog ownerLog, peerLog;
  ownerLog.state = peerLog.state = state_.get();
  ownerLog.hooks = &ownerHooks;
  peerLog.hooks = &peerHooks;

  EJitSharedTaskPool owner, peer;
  for (auto *pool : {&owner, &peer}) {
    pool->bind(state_.get());
    pool->setCompiler(&mockCompile, nullptr);
    pool->setMode(EJitCompileMode::Async);
  }
  owner.setWorkerHooks(&mockWorkerStart, &mockWorkerStop, &ownerHooks);
  owner.setOwnerElectedCallback(&mockOwnerElected, &ownerLog);
  owner.setOwnerReleasedCallback(&mockOwnerReleased, &ownerLog);
  peer.setWorkerHooks(&mockWorkerStart, &mockWorkerStop, &peerHooks);
  peer.setOwnerElectedCallback(&mockOwnerElected, &peerLog);
  peer.setOwnerReleasedCallback(&mockOwnerReleased, &peerLog);

  EJitCoreId::setCurrentForTest(0);
  ASSERT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  EJitCoreId::setCurrentForTest(1);
  ASSERT_EQ(peer.init(), EJitSharedTaskPool::InitResult::AttachedReady);
  ASSERT_EQ(ownerLog.built, 1);
  ASSERT_EQ(peerLog.built, 0) << "the peer built an engine while attaching";

  EJitCoreId::setCurrentForTest(0);
  owner.ownerShutdown();
  EXPECT_EQ(ownerLog.released, 1) << "the former owner kept its engine";
  EXPECT_EQ(ownerLog.workerStopsAtRelease, 1)
      << "released before the worker was joined";
  EXPECT_EQ(ownerLog.stateAtRelease,
            static_cast<uint32_t>(EJitSharedInitState::Stopping))
      << "released after the blob was already up for re-election";

  EJitCoreId::setCurrentForTest(1);
  ASSERT_EQ(peer.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  EXPECT_EQ(peerLog.built, 1) << "the new owner must build its own engine";
  EXPECT_EQ(ownerLog.built, 1) << "the old owner was rebuilt";
  EXPECT_EQ(ownerLog.released, 1);
  EXPECT_TRUE(peer.asyncServiceAvailable());
}
#endif // !EJIT_SRE_SHARED_TASKPOOL_WORKER_CORE

TEST_F(SharedTaskPoolTest, ShutdownStopsAsyncServiceForPeer) {
  WorkerHooks hooks;
  EJitSharedTaskPool owner, peer;
  for (auto *pool : {&owner, &peer}) {
    pool->bind(state_.get());
    pool->setCompiler(&mockCompile, nullptr);
    pool->setMode(EJitCompileMode::Async);
  }
  owner.setWorkerHooks(&mockWorkerStart, &mockWorkerStop, &hooks);

  EJitCoreId::setCurrentForTest(0);
  ASSERT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  EJitCoreId::setCurrentForTest(1);
  ASSERT_EQ(peer.init(), EJitSharedTaskPool::InitResult::AttachedReady);

  ASSERT_TRUE(peer.asyncServiceAvailable());

  EJitCoreId::setCurrentForTest(0);
  owner.ownerShutdown();
  ASSERT_EQ(hooks.stops, 1);

  EJitCoreId::setCurrentForTest(1);
  EXPECT_FALSE(peer.asyncServiceAvailable())
      << "still claims the pool can service async";
  // And nothing can be enqueued anyway: every producer path gates on Ready.
  const EJitDimPair d[1] = {{0, 0}};
  EXPECT_EQ(peer.compileOrGet(1, d, 1, codeFor(1)).status,
            EJitCompileOrGetStatus::OffMode);
}

// A Ready blob whose worker never started is not serviceable: a request
// enqueued there would sit pending forever.
TEST_F(SharedTaskPoolTest, AsyncServiceUnavailableWithoutAWorker) {
  EJitSharedTaskPool owner;
  bringUpOwner(owner); // no worker hooks injected: tests drive pollOne()
  ASSERT_EQ(state_->initState.loadAcquire(),
            static_cast<uint32_t>(EJitSharedInitState::Ready));
  EXPECT_FALSE(owner.asyncServiceAvailable());
}

class AsyncRepresentativeDispatchTest : public SharedTaskPoolTest {
protected:
  static constexpr uint32_t Func = 79;
  EJitSharedTaskPool Pool;
  EJitCompileRequest Identity{};
  EJitSharedCacheSlot *Slot = nullptr;

  void SetUp() override {
    SharedTaskPoolTest::SetUp();
    Pool.setPgoEnabled(true, 64, 4);
    Pool.setRepresentativeSharingEnabled(true);
    bringUpOwner(Pool, false, true);
    Pool.setCompiler(
        +[](void *Ctx, const EJitCompileRequest &Req, void **Out) {
          auto &T = *static_cast<AsyncRepresentativeDispatchTest *>(Ctx);
          if (decodeReqTier(Req.funcIndex) == kEJitTierInstrumented) {
            T.Identity = Req;
            if (!T.Pool.markRequestAttemptRepresentativeT1(Req))
              return false;
          }
          return mockCompile(nullptr, Req, Out);
        }, this);
    Pool.setSamplingAdmissionCallback(
        +[](void *, uint32_t, const EJitDimPair *, uint32_t, uint32_t, uint64_t) {
          return EJitSharedTaskPool::SamplingAdmission::Grant;
        }, nullptr);
    Pool.setDispatchObserver(
        +[](void *, const EJitSharedTaskPool::DispatchObservation &) {
          ADD_FAILURE() << "production dispatch must not call a sync observer";
          return false;
        }, nullptr);
    ASSERT_EQ(Pool.compileOrGet(Func, nullptr, 0, nullptr).status,
              EJitCompileOrGetStatus::EnqueuedPending);
    ASSERT_TRUE(Pool.pollOne());
    Slot = findReadySlot(Func);
    ASSERT_NE(Slot, nullptr);
    ASSERT_EQ(Slot->representativeT1.loadAcquire(), 1u);
  }

  void resolveWhileLocked(EJitAtomicU32 &Lock, bool ExpectGrant) {
    Lock.storeRelease(1);
    std::atomic<bool> Returned{false};
    EJitSharedTaskPool::CompileOrGetResult Hit;
    std::thread Caller([&] {
      EJitCoreId::setCurrentForTest(0);
      Hit = Pool.tryCacheHit0D(Func);
      Returned.store(true, std::memory_order_release);
    });
    const auto Deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(500);
    while (!Returned.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < Deadline)
      std::this_thread::yield();
    const bool Nonblocking = Returned.load(std::memory_order_acquire);
    Lock.storeRelease(0);
    Caller.join();
    EXPECT_TRUE(Nonblocking);
    EXPECT_EQ(Hit.fnPtr != nullptr, ExpectGrant);
    EXPECT_EQ(Hit.hasReadToken, ExpectGrant);
    EXPECT_TRUE(Hit.fastPathTerminal);
    if (Hit.hasReadToken)
      Pool.releaseRead(Hit.bucketIndex);
  }
};

TEST_F(AsyncRepresentativeDispatchTest,
       BusyObservationAndAttemptLocksNeverMakeBusinessWait) {
  ASSERT_NE(Slot, nullptr);
  auto &Bucket = state_->buckets[bucketOfIdentity(Func, nullptr, 0)];
  resolveWhileLocked(Bucket.observationLock, false);
  EXPECT_EQ(Slot->t1DispatchCount.loadAcquire(), 0u);
  EXPECT_EQ(Bucket.readers.loadAcquire(), 0u);
  EJitSharedTaskPool::DispatchObservation Obs;
  Bucket.observationLock.storeRelease(1);
  EXPECT_EQ(Pool.readRepresentativeDispatch(Identity, Obs),
            EJitSharedTaskPool::DispatchSnapshot::Busy);
  Bucket.observationLock.storeRelease(0);

  for (auto &Command : state_->representativeCommands)
    Command.state.storeRelease(static_cast<uint32_t>(
        EJitSharedRepresentativeCommandState::Filling));
  resolveWhileLocked(state_->attemptLock, true);
  EXPECT_EQ(Slot->t1DispatchCount.loadAcquire(), 1u);
  for (auto &Command : state_->representativeCommands)
    Command.state.storeRelease(static_cast<uint32_t>(
        EJitSharedRepresentativeCommandState::Free));

  // Six concurrent callers compete for the remaining 63 grants, with no
  // worker available. Denied lookups do not consume the quota or leak tokens.
  std::atomic<unsigned> Granted{1};
  std::vector<std::thread> Callers;
  for (unsigned I = 0; I != 6; ++I)
    Callers.emplace_back([&] {
      EJitCoreId::setCurrentForTest(0);
      for (unsigned Try = 0; Try != 4096 && Granted.load() < 64; ++Try) {
        auto Hit = Pool.tryCacheHit0D(Func);
        if (Hit.fnPtr) {
          EXPECT_TRUE(Hit.hasReadToken);
          ++Granted;
        }
        if (Hit.hasReadToken)
          Pool.releaseRead(Hit.bucketIndex);
      }
    });
  for (auto &Caller : Callers)
    Caller.join();
  EXPECT_EQ(Granted.load(), 64u);
  EXPECT_EQ(Slot->t1DispatchCount.loadAcquire(), 64u);
  EXPECT_EQ(Bucket.readers.loadAcquire(), 0u);
  EXPECT_EQ(Pool.pendingCount(), 0u);
  EXPECT_EQ(Pool.tryCacheHit0D(Func).fnPtr, nullptr);
  ASSERT_EQ(Pool.readRepresentativeDispatch(Identity, Obs),
            EJitSharedTaskPool::DispatchSnapshot::Observed);
  EXPECT_EQ(Obs.count, 64u);
  EXPECT_TRUE(Obs.closedQuota);
  Pool.failNextTier2QueuePushForTest();
  Pool.enqueueObservedRepresentativeTier2(Obs);
  EXPECT_EQ(Pool.pendingCount(), 0u);
  Pool.enqueueObservedRepresentativeTier2(Obs);
  EXPECT_EQ(Pool.pendingCount(), 1u);
  Pool.enqueueObservedRepresentativeTier2(Obs);
  EXPECT_EQ(Pool.pendingCount(), 1u);
  ASSERT_TRUE(Pool.pollOne());
  EXPECT_EQ(Slot->tier.loadAcquire(), kEJitTierPgoUse);
  EXPECT_EQ(Pool.liveRequestAttemptCount(), 0u);
  EXPECT_EQ(Pool.readRepresentativeDispatch(Identity, Obs),
            EJitSharedTaskPool::DispatchSnapshot::Missing);
}

TEST_F(AsyncRepresentativeDispatchTest, TimeoutCannotCancelNewSamplingProgress) {
  ASSERT_NE(Slot, nullptr);
  auto Hit = Pool.tryCacheHit0D(Func);
  ASSERT_TRUE(Hit.hasReadToken);
  Pool.releaseRead(Hit.bucketIndex);
  EXPECT_FALSE(Pool.cancelRequestAttempt(
      Identity.attemptToken, EJitRequestAttemptReason::Cancelled, 0));
  EJitSharedTaskPool::DispatchObservation Obs;
  ASSERT_EQ(Pool.readRepresentativeDispatch(Identity, Obs),
            EJitSharedTaskPool::DispatchSnapshot::Observed);
  EXPECT_EQ(Obs.count, 1u);
  EXPECT_TRUE(Pool.cancelRequestAttempt(
      Identity.attemptToken, EJitRequestAttemptReason::Cancelled, 1));
  EXPECT_EQ(Pool.readRepresentativeDispatch(Identity, Obs),
            EJitSharedTaskPool::DispatchSnapshot::Missing);
  // A stale, closed observation cannot queue T2 after its slot was cancelled.
  Obs.closedQuota = true;
  Pool.enqueueObservedRepresentativeTier2(Obs);
  EXPECT_EQ(Pool.pendingCount(), 0u);
  expectNoReaders();
}

TEST_F(AsyncRepresentativeDispatchTest,
       ProgressSnapshotReportsQuotaAndBusyWithoutTakingSamples) {
  auto P = Pool.getPgoProgress(0);
  ASSERT_TRUE(P.active);
  ASSERT_TRUE(P.liveAttempt);
  ASSERT_TRUE(P.hasTier1);
  EXPECT_FALSE(P.busy);
  EXPECT_EQ(P.attemptToken, Identity.attemptToken);
  EXPECT_EQ(P.samples, 0u);
  EXPECT_EQ(P.limit, 64u);
  EXPECT_EQ(P.readers, 0u);
  for (unsigned I = 0; I < 63; ++I) {
    auto R = Pool.tryCacheHit0D(Func);
    ASSERT_TRUE(R.hasReadToken);
    Pool.releaseRead(R.bucketIndex);
  }
  auto Last = Pool.tryCacheHit0D(Func);
  ASSERT_TRUE(Last.hasReadToken);
  P = Pool.getPgoProgress(0);
  EXPECT_EQ(P.samples, 64u);
  EXPECT_EQ(P.readers, 1u);
  Pool.releaseRead(Last.bucketIndex);
  auto &Bucket = state_->buckets[bucketOfIdentity(Func, nullptr, 0)];
  state_->attemptLock.storeRelease(1);
  EXPECT_TRUE(Pool.getPgoProgress(0).busy);
  state_->attemptLock.storeRelease(0);
  Bucket.observationLock.storeRelease(1);
  EXPECT_TRUE(Pool.getPgoProgress(0).busy);
  Bucket.observationLock.storeRelease(0);
  EXPECT_EQ(Bucket.readers.loadAcquire(), 0u);
  EXPECT_EQ(Slot->t1DispatchCount.loadAcquire(), 64u);
  EXPECT_FALSE(Pool.getPgoProgress(kEJitSharedMaxConcurrentProfiles).active);
  Pool.ownerShutdown();
  EXPECT_FALSE(Pool.getPgoProgress(0).active);
}

TEST_F(AsyncRepresentativeDispatchTest,
       ClosedRepresentativeOvertakesFullCandidateQueue) {
  for (unsigned I = 0; I < 64; ++I) {
    auto R = Pool.tryCacheHit0D(Func);
    ASSERT_TRUE(R.hasReadToken);
    Pool.releaseRead(R.bucketIndex);
  }
  EJitSharedTaskPool Peer;
  EJitCoreId::setCurrentForTest(1);
  Peer.bind(state_.get());
  Peer.setMode(EJitCompileMode::Async);
  Peer.setRepresentativeSharingEnabled(true);
  ASSERT_EQ(Peer.init(), EJitSharedTaskPool::InitResult::AttachedReady);
  for (uint32_t I = 0; I < kEJitSharedQueueSlots; ++I)
    ASSERT_EQ(Peer.compileOrGet(100 + I, nullptr, 0, nullptr).status,
              EJitCompileOrGetStatus::EnqueuedPending);
  EJitCoreId::setCurrentForTest(0);
  EJitSharedTaskPool::DispatchObservation Obs;
  ASSERT_EQ(Pool.readRepresentativeDispatch(Identity, Obs),
            EJitSharedTaskPool::DispatchSnapshot::Observed);
  Pool.enqueueObservedRepresentativeTier2(Obs);
  ASSERT_TRUE(Pool.pollOne());
  EXPECT_EQ(Slot->tier.loadAcquire(), kEJitTierPgoUse);
  EXPECT_EQ(state_->enqueuePos.loadAcquire() - state_->dequeuePos.loadAcquire(),
            kEJitSharedQueueSlots);
  EXPECT_EQ(state_->pgoActiveFunctionCount.loadAcquire(), 0u);
  Pool.ownerShutdown();
  EXPECT_EQ(Pool.liveRequestAttemptCount(), 0u);
}

TEST_F(AsyncRepresentativeDispatchTest, CancelledPriorityT2CannotPublish) {
  for (unsigned I = 0; I < 64; ++I) {
    auto R = Pool.tryCacheHit0D(Func);
    ASSERT_TRUE(R.hasReadToken);
    Pool.releaseRead(R.bucketIndex);
  }
  EJitSharedTaskPool::DispatchObservation Obs;
  ASSERT_EQ(Pool.readRepresentativeDispatch(Identity, Obs),
            EJitSharedTaskPool::DispatchSnapshot::Observed);
  Pool.enqueueObservedRepresentativeTier2(Obs);
  ASSERT_TRUE(Pool.cancelRequestAttempt(Identity.attemptToken));
  ASSERT_TRUE(Pool.pollOne());
  EXPECT_EQ(findReadySlot(Func), nullptr);
  EXPECT_EQ(Pool.liveRequestAttemptCount(), 0u);
  EXPECT_EQ(Pool.pendingCount(), 0u);
  EXPECT_EQ(state_->pgoActiveFunctionCount.loadAcquire(), 0u);
}

TEST_F(AsyncRepresentativeDispatchTest,
       ClosedRepresentativeOvertakesSameFunctionCandidate) {
  EJitSharedTaskPool Peer;
  Pool.setInstanceEnabled(0, 1, true);
  EJitCoreId::setCurrentForTest(1);
  Peer.bind(state_.get());
  Peer.setMode(EJitCompileMode::Async);
  Peer.setRepresentativeSharingEnabled(true);
  ASSERT_EQ(Peer.init(), EJitSharedTaskPool::InitResult::AttachedReady);
  for (uint32_t I = 0; I < 16; ++I)
    ASSERT_EQ(Peer.compileOrGet(100 + I, nullptr, 0, nullptr).status,
              EJitCompileOrGetStatus::EnqueuedPending);
  const EJitDimPair Member[] = {{0, 1}};
  ASSERT_EQ(Peer.compileOrGet(Func, Member, 1, nullptr).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  const uint64_t MemberClaim = state_->inFlight[Func].loadAcquire();
  ASSERT_NE(MemberClaim, 0u);
  ASSERT_NE(MemberClaim, Identity.attemptToken);

  EJitCoreId::setCurrentForTest(0);
  for (unsigned I = 0; I < 64; ++I) {
    auto R = Pool.tryCacheHit0D(Func);
    ASSERT_TRUE(R.hasReadToken);
    Pool.releaseRead(R.bucketIndex);
  }
  EJitSharedTaskPool::DispatchObservation Obs;
  ASSERT_EQ(Pool.readRepresentativeDispatch(Identity, Obs),
            EJitSharedTaskPool::DispatchSnapshot::Observed);
  ASSERT_TRUE(Obs.closedQuota);
  Pool.failNextTier2QueuePushForTest();
  Pool.enqueueObservedRepresentativeTier2(Obs);
  EXPECT_EQ(state_->inFlight[Func].loadAcquire(), MemberClaim);
  EJitSharedDiagnostics FailedPush{};
  Pool.getDiagnostics(FailedPush);
  EXPECT_EQ(FailedPush.ownerPgoReady, 0u);
  Pool.enqueueObservedRepresentativeTier2(Obs);
  Pool.enqueueObservedRepresentativeTier2(Obs);
  EJitSharedDiagnostics D{};
  Pool.getDiagnostics(D);
  ASSERT_EQ(D.ownerPgoReady, 1u)
      << "same-function candidate must not block the closed representative";
  bool FailedCompile = false;
  Pool.setCompiler(
      +[](void *Ctx, const EJitCompileRequest &Req, void **Out) {
        auto &Failed = *static_cast<bool *>(Ctx);
        if (!Failed && decodeReqTier(Req.funcIndex) == kEJitTierPgoUse) {
          Failed = true;
          *Out = nullptr;
          return false;
        }
        return mockCompile(nullptr, Req, Out);
      },
      &FailedCompile);
  ASSERT_TRUE(Pool.pollOne());
  EXPECT_TRUE(FailedCompile);
  EXPECT_EQ(Slot->tier.loadAcquire(), kEJitTierInstrumented);
  EXPECT_EQ(Slot->t1DispatchCount.loadAcquire(), 64u);
  EXPECT_EQ(state_->inFlight[Func].loadAcquire(), MemberClaim);
  Pool.enqueueObservedRepresentativeTier2(Obs);
  ASSERT_TRUE(Pool.pollOne());
  EXPECT_EQ(Slot->tier.loadAcquire(), kEJitTierPgoUse);
  EXPECT_EQ(state_->inFlight[Func].loadAcquire(), MemberClaim);
  EXPECT_EQ(state_->enqueuePos.loadAcquire() - state_->dequeuePos.loadAcquire(),
            17u);
  EXPECT_EQ(state_->pgoActiveFunctionCount.loadAcquire(), 0u);
  Pool.ownerShutdown();
  EXPECT_EQ(Pool.liveRequestAttemptCount(), 0u);
}

TEST_F(AsyncRepresentativeDispatchTest,
       CancellingPriorityT2PreservesSameFunctionMemberClaim) {
  EJitSharedTaskPool Peer;
  Pool.setInstanceEnabled(0, 1, true);
  EJitCoreId::setCurrentForTest(1);
  Peer.bind(state_.get());
  Peer.setMode(EJitCompileMode::Async);
  Peer.setRepresentativeSharingEnabled(true);
  ASSERT_EQ(Peer.init(), EJitSharedTaskPool::InitResult::AttachedReady);
  const EJitDimPair Member[] = {{0, 1}};
  ASSERT_EQ(Peer.compileOrGet(Func, Member, 1, nullptr).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  const uint64_t MemberClaim = state_->inFlight[Func].loadAcquire();
  EJitCoreId::setCurrentForTest(0);
  for (unsigned I = 0; I < 64; ++I) {
    auto R = Pool.tryCacheHit0D(Func);
    ASSERT_TRUE(R.hasReadToken);
    Pool.releaseRead(R.bucketIndex);
  }
  EJitSharedTaskPool::DispatchObservation Obs;
  ASSERT_EQ(Pool.readRepresentativeDispatch(Identity, Obs),
            EJitSharedTaskPool::DispatchSnapshot::Observed);
  Pool.enqueueObservedRepresentativeTier2(Obs);
  ASSERT_TRUE(Pool.cancelRequestAttempt(Identity.attemptToken));
  ASSERT_TRUE(Pool.pollOne());
  EXPECT_EQ(findReadySlot(Func), nullptr);
  EXPECT_EQ(state_->inFlight[Func].loadAcquire(), MemberClaim);
  EXPECT_EQ(state_->pgoActiveFunctionCount.loadAcquire(), 0u);
  EXPECT_EQ(state_->enqueuePos.loadAcquire() - state_->dequeuePos.loadAcquire(),
            1u);
  Pool.ownerShutdown();
  EXPECT_EQ(Pool.liveRequestAttemptCount(), 0u);
}

TEST_F(AsyncRepresentativeDispatchTest,
       MemberTrafficCannotEvictSamplingRepresentative) {
  const EJitCompileRequest First = Identity;
  const uint32_t Bucket = bucketOfIdentity(Func, nullptr, 0);
  unsigned Collisions = 0;
  for (uint32_t Other = Func + 1; Other < kEJitSharedMaxFuncIndex &&
                                  Collisions < kEJitSharedCacheSlots + 4;
       ++Other) {
    if (bucketOfIdentity(Other, nullptr, 0) != Bucket)
      continue;
    ASSERT_EQ(Pool.compileOrGet(Other, nullptr, 0, nullptr).status,
              EJitCompileOrGetStatus::EnqueuedPending);
    ASSERT_TRUE(Pool.pollOne());
    auto *Original = findReadySlot(Func);
    ASSERT_NE(Original, nullptr);
    EXPECT_EQ(Original->attemptToken, First.attemptToken);
    EXPECT_EQ(Original->tier.loadAcquire(), kEJitTierInstrumented);
    for (unsigned I = 0; I < 64; ++I) {
      auto R = Pool.tryCacheHit0D(Other);
      ASSERT_TRUE(R.hasReadToken);
      Pool.releaseRead(R.bucketIndex);
    }
    EJitSharedTaskPool::DispatchObservation Obs;
    ASSERT_EQ(Pool.readRepresentativeDispatch(Identity, Obs),
              EJitSharedTaskPool::DispatchSnapshot::Observed);
    Pool.enqueueObservedRepresentativeTier2(Obs);
    ASSERT_TRUE(Pool.pollOne());
    ++Collisions;
  }
  EXPECT_EQ(Collisions, kEJitSharedCacheSlots + 4);
  EJitSharedTaskPool::DispatchObservation Obs;
  ASSERT_EQ(Pool.readRepresentativeDispatch(First, Obs),
            EJitSharedTaskPool::DispatchSnapshot::Observed);
  EXPECT_EQ(Obs.count, 0u);
  EXPECT_EQ(state_->pgoActiveFunctionCount.loadAcquire(), 1u);
  EXPECT_TRUE(Pool.cancelRequestAttempt(First.attemptToken));
  EXPECT_EQ(Pool.liveRequestAttemptCount(), 0u);
}

TEST_F(AsyncRepresentativeDispatchTest,
       PublicationContentionIsTerminalInsteadOfNewCompilation) {
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
  Pool.setSeqlockRetryHookForTest(
      +[](void *Ctx, uint32_t Bucket) {
        static_cast<EJitSharedTaskPoolState *>(Ctx)
            ->buckets[Bucket].publishSeq.fetchAdd(2);
      }, state_.get());
  auto Hit = Pool.tryCacheHit0D(Func);
  auto Miss = Pool.tryCacheHit0D(Func + 1);
  EXPECT_TRUE(Miss.fastPathTerminal);
  EXPECT_EQ(Miss.status, EJitCompileOrGetStatus::AlreadyPending);
  EXPECT_EQ(Miss.fnPtr, nullptr);
  Pool.setSeqlockRetryHookForTest(nullptr, nullptr);
  EXPECT_FALSE(Pool.tryCacheHit0D(Func + 1).fastPathTerminal);
#else
  auto &Bucket = state_->buckets[bucketOfIdentity(Func, nullptr, 0)];
  Bucket.writeFlag.storeRelease(1);
  auto Hit = Pool.tryCacheHit0D(Func);
  Bucket.writeFlag.storeRelease(0);
#endif
  EXPECT_TRUE(Hit.fastPathTerminal);
  EXPECT_EQ(Hit.status, EJitCompileOrGetStatus::AlreadyPending);
  EXPECT_EQ(Hit.fnPtr, nullptr);
  EXPECT_FALSE(Hit.hasReadToken);
  EXPECT_EQ(Slot->t1DispatchCount.loadAcquire(), 0u);
  EXPECT_EQ(Pool.pendingCount(), 0u);
  EXPECT_EQ(Pool.liveRequestAttemptCount(), 1u);
  auto Stable = Pool.tryCacheHit0D(Func);
  ASSERT_TRUE(Stable.hasReadToken);
  Pool.releaseRead(Stable.bucketIndex);
  EXPECT_EQ(Slot->t1DispatchCount.loadAcquire(), 1u);
}

TEST_F(SharedTaskPoolTest,
       RejectedRepresentativeObservationDoesNotPinTier1Execution) {
  EJitSharedTaskPool Pool;
  Pool.setPgoEnabled(true, 2);
  bringUpOwner(Pool, /*codeSharing=*/false, /*requestAttempts=*/true);
  Pool.setCompiler(
      +[](void *Ctx, const EJitCompileRequest &Req, void **Out) {
        auto &P = *static_cast<EJitSharedTaskPool *>(Ctx);
        if (decodeReqTier(Req.funcIndex) == kEJitTierInstrumented &&
            !P.markRequestAttemptRepresentativeT1(Req))
          return false;
        return mockCompile(nullptr, Req, Out);
      },
      &Pool);
  Pool.setSamplingAdmissionCallback(
      +[](void *, uint32_t, const EJitDimPair *, uint32_t, uint32_t, uint64_t) {
        return EJitSharedTaskPool::SamplingAdmission::Grant;
      },
      nullptr);
  bool Reject = true;
  Pool.setDispatchObserver(
      +[](void *Ctx, const EJitSharedTaskPool::DispatchObservation &) {
        return !*static_cast<bool *>(Ctx);
      },
      &Reject);

  constexpr uint32_t Func = 79;
  ASSERT_EQ(Pool.compileOrGet(Func, nullptr, 0, codeFor(Func)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(Pool.pollOne()); // Publish the real Tier-1 state.
  auto *Slot = findReadySlot(Func);
  ASSERT_NE(Slot, nullptr);
  ASSERT_EQ(Slot->t1DispatchLimit.loadAcquire(), 2u);
  ASSERT_EQ(Slot->representativeT1.loadAcquire(), 1u);
  const auto &Bucket = state_->buckets[bucketOfIdentity(Func, nullptr, 0)];
  for (uint64_t Count = 0; Count != 2; ++Count) {
    // Exercise both a normal dispatch and the dispatch that closes the quota.
    Reject = true;
    auto Denied = Pool.tryCacheHit0D(Func);
    EXPECT_EQ(Denied.status, EJitCompileOrGetStatus::AlreadyPending);
    EXPECT_FALSE(Denied.hasReadToken);
    EXPECT_EQ(Denied.fnPtr, nullptr);
    EXPECT_EQ(Slot->t1DispatchCount.loadAcquire(), Count);
    EXPECT_EQ(Slot->t1QuotaEnd.loadAcquire(), 0u);
    EXPECT_EQ(Pool.pendingCount(), 0u);
    ASSERT_EQ(Bucket.readers.loadAcquire(), 0u)
        << "a rejected dispatch has no caller to release its token";

    Reject = false;
    auto Granted = Pool.tryCacheHit0D(Func);
    ASSERT_EQ(Granted.status, EJitCompileOrGetStatus::CacheHit);
    ASSERT_TRUE(Granted.hasReadToken);
    EXPECT_EQ(Bucket.readers.loadAcquire(), 1u);
    Pool.releaseRead(Granted.bucketIndex);
    EXPECT_EQ(Bucket.readers.loadAcquire(), 0u);
    EXPECT_EQ(Slot->t1DispatchCount.loadAcquire(), Count + 1);
  }
  ASSERT_EQ(Pool.pendingCount(), 1u);
  ASSERT_TRUE(Pool.pollOne());
  Slot = findReadySlot(Func);
  ASSERT_NE(Slot, nullptr);
  EXPECT_EQ(Slot->tier.loadAcquire(), kEJitTierPgoUse);
  EXPECT_EQ(Slot->representativeT1.loadAcquire(), 0u);
  EXPECT_EQ(Pool.liveRequestAttemptCount(), 0u);
}

TEST_F(SharedTaskPoolTest,
       RequestAttemptSettlesThreeEventsOnRealTier1Tier2Path) {
  BoundPointerLog log;
  EJitSharedTaskPool owner;
  EJitCoreId::setCurrentForTest(0);
  owner.bind(state_.get());
  owner.setCompiler(&mockCompileBoundPointer, &log);
  owner.setMode(EJitCompileMode::Async);
  owner.setPgoEnabled(true, 1);
  ASSERT_TRUE(owner.setRequestAttemptsEnabled(true));
  ASSERT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);

  uint32_t value = 0x12345678u;
  EJitBoundPtrDescriptor bound{&value, sizeof(value), 2};
  uint64_t token = 0;
  ASSERT_EQ(
      owner.compileOrGet(80, nullptr, 0, codeFor(80), &bound, 1, &token).status,
      EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_NE(token, 0u);
  EXPECT_EQ(state_->inFlight[80].loadAcquire(), token);

  EJitSharedTaskPool::RequestAttemptSnapshot snapshot;
  ASSERT_TRUE(owner.requestAttemptStatus(token, snapshot));
  EXPECT_TRUE(snapshot.live);
  EXPECT_NE(snapshot.flags & EJitAttemptSamplingPending, 0u);
  EXPECT_NE(snapshot.flags & EJitAttemptBorrowPending, 0u);
  EXPECT_NE(snapshot.flags & EJitAttemptPublicationPending, 0u);
  EXPECT_NE(snapshot.flags & EJitAttemptQueueOwned, 0u);

  ASSERT_TRUE(owner.pollOne()); // Tier-1 publishes; sampling continues.
  ASSERT_TRUE(owner.requestAttemptStatus(token, snapshot));
  EXPECT_NE(snapshot.flags & EJitAttemptWaitingProfile, 0u);
  EXPECT_NE(snapshot.flags & EJitAttemptSamplingPending, 0u);
  EXPECT_NE(snapshot.flags & EJitAttemptBorrowPending, 0u);
  EXPECT_NE(snapshot.flags & EJitAttemptPublicationPending, 0u);

  auto hit = owner.compileOrGet(80, nullptr, 0, codeFor(80), &bound, 1);
  ASSERT_EQ(hit.status, EJitCompileOrGetStatus::CacheHit);
  if (hit.hasReadToken)
    owner.releaseRead(hit.bucketIndex);
  ASSERT_EQ(owner.pendingCount(), 1u);
  ASSERT_TRUE(owner.requestAttemptStatus(token, snapshot));
  EXPECT_NE(snapshot.flags & EJitAttemptQueueOwned, 0u);

  ASSERT_TRUE(owner.pollOne()); // Tier-2 publishes and settles all events.
  ASSERT_TRUE(owner.requestAttemptStatus(token, snapshot));
  EXPECT_FALSE(snapshot.live);
  EXPECT_TRUE(snapshot.retained);
  EXPECT_EQ(snapshot.terminalReason, EJitRequestAttemptReason::Published);
  EXPECT_EQ(owner.liveRequestAttemptCount(), 0u);
  EXPECT_EQ(owner.retainedRequestAttemptCount(), 1u);
  EXPECT_EQ(log.calls, 2u);
  EXPECT_EQ(log.rawPtr, &value);
  EXPECT_EQ(log.value, value);
}

TEST_F(SharedTaskPoolTest,
       CancelReissueAndDelayedOldQueueCallbackPreserveNewAttempt) {
  EJitSharedTaskPool owner;
  EJitCoreId::setCurrentForTest(0);
  owner.bind(state_.get());
  owner.setCompiler(&mockCompile, nullptr);
  owner.setMode(EJitCompileMode::Async);
  owner.setPgoEnabled(true, 2);
  ASSERT_TRUE(owner.setRequestAttemptsEnabled(true));
  ASSERT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);

  uint64_t r1 = 0;
  ASSERT_EQ(
      owner.compileOrGet(81, nullptr, 0, codeFor(81), nullptr, 0, &r1).status,
      EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(owner.cancelRequestAttempt(r1));
  EXPECT_TRUE(owner.cancelRequestAttempt(r1)); // duplicate is idempotent
  EXPECT_EQ(state_->inFlight[81].loadAcquire(), 0u);

  uint64_t r2 = 0;
  ASSERT_EQ(
      owner.compileOrGet(81, nullptr, 0, codeFor(81), nullptr, 0, &r2).status,
      EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_NE(r1, r2);
  EXPECT_EQ(state_->inFlight[81].loadAcquire(), r2);

  ASSERT_TRUE(owner.pollOne()); // delayed R1 callback/queue ownership
  EXPECT_EQ(state_->inFlight[81].loadAcquire(), r2);
  EJitSharedTaskPool::RequestAttemptSnapshot snapshot;
  ASSERT_TRUE(owner.requestAttemptStatus(r2, snapshot));
  EXPECT_TRUE(snapshot.live);
  EXPECT_EQ(snapshot.flags & EJitAttemptCancelRequested, 0u);

  ASSERT_TRUE(owner.pollOne()); // R2 Tier-1
  ASSERT_TRUE(owner.cancelRequestAttempt(r2));
  EXPECT_EQ(owner.liveRequestAttemptCount(), 0u);
  ASSERT_TRUE(owner.requestAttemptStatus(r1, snapshot));
  EXPECT_EQ(snapshot.terminalReason, EJitRequestAttemptReason::Cancelled);
  ASSERT_TRUE(owner.requestAttemptStatus(r2, snapshot));
  EXPECT_EQ(snapshot.terminalReason, EJitRequestAttemptReason::Cancelled);
}

TEST_F(SharedTaskPoolTest, RequestAttemptQueueFailureRollsBackEveryOwner) {
  EJitSharedTaskPool owner;
  EJitCoreId::setCurrentForTest(0);
  owner.bind(state_.get());
  owner.setCompiler(&mockCompile, nullptr);
  owner.setMode(EJitCompileMode::Async);
  owner.setPgoEnabled(true, 1);
  ASSERT_TRUE(owner.setRequestAttemptsEnabled(true));
  ASSERT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);

  // Make the first ring cell look full without filling the attempt table.
  state_->ring[0].sequence.storeRelaxed(UINT32_MAX);
  EXPECT_EQ(owner.compileOrGet(82, nullptr, 0, codeFor(82)).status,
            EJitCompileOrGetStatus::QueueFullFallback);
  EXPECT_EQ(state_->inFlight[82].loadAcquire(), 0u);
  EXPECT_EQ(state_->pgoActiveFunctionCount.loadAcquire(), 0u);
  EXPECT_EQ(owner.liveRequestAttemptCount(), 0u);
  EXPECT_EQ(owner.retainedRequestAttemptCount(), 1u);
}

TEST_F(SharedTaskPoolTest,
       BorrowCanEndBeforeCancelAndPendingPublishCannotResurrectAttempt) {
  BatchPublishCtx batch;
  batch.tier1ReadyImmediately = true;
  EJitSharedTaskPool owner;
  EJitCoreId::setCurrentForTest(0);
  owner.bind(state_.get());
  owner.setCompiler(&mockBatchCompile, &batch);
  owner.setCodeBatchCallbacks(&mockBatchReady, &mockBatchFlush, &batch);
  owner.setMode(EJitCompileMode::Async);
  owner.setPgoEnabled(true, 1);
  ASSERT_TRUE(owner.setRequestAttemptsEnabled(true));
  ASSERT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);

  uint64_t token = 0;
  ASSERT_EQ(owner.compileOrGet(83, nullptr, 0, codeFor(83), nullptr, 0, &token)
                .status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(owner.pollOne());
  auto hit = owner.tryCacheHit0D(83);
  ASSERT_EQ(hit.status, EJitCompileOrGetStatus::CacheHit);
  if (hit.hasReadToken)
    owner.releaseRead(hit.bucketIndex);
  ASSERT_TRUE(owner.pollOne()); // Tier-2 linked, still RW/NX.
  ASSERT_EQ(owner.pendingPublishCount(), 1u);

  EJitSharedTaskPool::RequestAttemptSnapshot snapshot;
  ASSERT_TRUE(owner.requestAttemptStatus(token, snapshot));
  EXPECT_EQ(snapshot.flags & EJitAttemptBorrowPending, 0u);
  EXPECT_NE(snapshot.flags & EJitAttemptPublicationPending, 0u);
  ASSERT_TRUE(owner.cancelRequestAttempt(token));
  EXPECT_EQ(owner.liveRequestAttemptCount(), 0u);

  // A later flush sees the stale token and drops the linked result.
  EXPECT_FALSE(owner.flushCodeBatch());
  EXPECT_EQ(findReadySlot(83), nullptr);
  ASSERT_TRUE(owner.requestAttemptStatus(token, snapshot));
  EXPECT_EQ(snapshot.terminalReason, EJitRequestAttemptReason::Cancelled);
}

TEST_F(SharedTaskPoolTest, ShutdownAcknowledgesQueuedBorrowAndAllEvents) {
  EJitSharedTaskPool owner;
  EJitCoreId::setCurrentForTest(0);
  owner.bind(state_.get());
  owner.setCompiler(&mockCompile, nullptr);
  owner.setMode(EJitCompileMode::Async);
  owner.setPgoEnabled(true, 1);
  ASSERT_TRUE(owner.setRequestAttemptsEnabled(true));
  ASSERT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  uint64_t token = 0;
  ASSERT_EQ(owner.compileOrGet(84, nullptr, 0, codeFor(84), nullptr, 0, &token)
                .status,
            EJitCompileOrGetStatus::EnqueuedPending);
  owner.ownerShutdown();
  EXPECT_EQ(owner.liveRequestAttemptCount(), 0u);
  EJitSharedTaskPool::RequestAttemptSnapshot snapshot;
  ASSERT_TRUE(owner.requestAttemptStatus(token, snapshot));
  EXPECT_EQ(snapshot.terminalReason, EJitRequestAttemptReason::Shutdown);
}

class RetainedCandidateCapacityTest : public SharedTaskPoolTest {
protected:
  EJitSharedTaskPool Owner, Peer;
  EJitCompileRequest Last{};
  std::vector<EJitCompileRequest> Retained;

  void SetUp() override {
    SharedTaskPoolTest::SetUp();
    EJitCoreId::setCurrentForTest(0);
    Owner.bind(state_.get());
    Owner.setCompiler(&mockCompile, nullptr);
    Owner.setMode(EJitCompileMode::Async);
    Owner.setPgoEnabled(true, 64);
    ASSERT_TRUE(Owner.setRequestAttemptsEnabled(true));
    Owner.setRepresentativeSharingEnabled(true);
    Owner.setSamplingAdmissionCallback(
        +[](void *Ctx, uint32_t, const EJitDimPair *, uint32_t, uint32_t,
            uint64_t Token) {
          auto &Self = *static_cast<RetainedCandidateCapacityTest *>(Ctx);
          return Token == Self.Last.attemptToken
                     ? EJitSharedTaskPool::SamplingAdmission::Deny
                     : EJitSharedTaskPool::SamplingAdmission::Classify;
        }, this);
    Owner.setCandidateClassifyCallback(
        +[](void *Ctx, const EJitCompileRequest &Req) {
          auto &Self = *static_cast<RetainedCandidateCapacityTest *>(Ctx);
          Self.Last = Req;
          Self.Retained.push_back(Req);
          return true;
        }, this);
    Owner.setRepresentativeWakeCallback(
        +[](void *Ctx, uint32_t Func, const EJitDimPair *Dims, uint32_t N,
            EJitCompileRequest &Out) {
          auto &Self = *static_cast<RetainedCandidateCapacityTest *>(Ctx);
          Out = {};
          Out.funcIndex = encodeReqTier(Func, kEJitTierPgoUse);
          Out.generation = Self.state_->generation.loadAcquire();
          Out.numDims = N;
          for (uint32_t I = 0; I < N; ++I) {
            Out.dims[I] = Dims[I];
            Out.versions[I] = Self.Owner.instanceVersionPublic(
                Dims[I].dimType, Dims[I].instanceId);
          }
          Out.t1DispatchCount = Out.t1DispatchLimit = 64;
          return true;
        }, this);
    ASSERT_EQ(Owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);
    for (uint32_t D = 0; D < 2; ++D)
      for (uint32_t I = 0; I < 6; ++I)
        Owner.setInstanceEnabled(D, I, true);
    EJitCoreId::setCurrentForTest(1);
    Peer.bind(state_.get());
    Peer.setMode(EJitCompileMode::Async);
    Peer.setRepresentativeSharingEnabled(true);
    ASSERT_EQ(Peer.init(), EJitSharedTaskPool::InitResult::AttachedReady);
    EJitCoreId::setCurrentForTest(0);
  }

  void retain(uint32_t Count) {
    for (uint32_t I = 0; I < Count; ++I) {
      EJitDimPair Dims[] = {{0, (I / 6) % 6}, {1, I % 6}};
      EJitCoreId::setCurrentForTest(1);
      ASSERT_EQ(Peer.compileOrGet(100 + I / 36, Dims, 2, nullptr).status,
                EJitCompileOrGetStatus::EnqueuedPending) << "identity=" << I;
      EJitCoreId::setCurrentForTest(0);
      ASSERT_TRUE(Owner.pollOne());
      ASSERT_EQ(Owner.liveRequestAttemptCount(), I + 1);
    }
  }

  void TearDown() override {
    EJitCoreId::setCurrentForTest(0);
    Owner.ownerShutdown();
    EXPECT_EQ(Owner.liveRequestAttemptCount(), 0u);
    EXPECT_EQ(state_->admissionWaiting.loadAcquire(), 0u);
    SharedTaskPoolTest::TearDown();
  }
};

TEST_F(RetainedCandidateCapacityTest, TwoHundredFunctionsSixCellsSixTrps) {
  if (kEJitSharedRequestAttemptCapacity < 7200)
    GTEST_SKIP() << "Product-scale test needs at least 7200 live slots";
  retain(200 * 6 * 6);
  ASSERT_EQ(Retained.size(), 7200u);
  EXPECT_EQ(Owner.liveRequestAttemptCount(), 7200u);
  EXPECT_EQ(Owner.pendingCount(), 0u);
  EXPECT_EQ(state_->pgoActiveFunctionCount.loadAcquire(), 0u);
  EJitSharedDiagnostics D{};
  Owner.getDiagnostics(D);
  EXPECT_EQ(D.attemptHighWater, 7200u);
  EXPECT_EQ(D.attemptRejectedFull, 0u);
  RecordProperty("attempt_bytes", sizeof(EJitSharedRequestAttempt));
  RecordProperty("shared_state_bytes", sizeof(EJitSharedTaskPoolState));
}

TEST_F(RetainedCandidateCapacityTest,
       FullTableResumesExistingMembersWithoutNewTokensOrSampling) {
  retain(kEJitSharedRequestAttemptCapacity);
  ASSERT_EQ(Retained.size(), kEJitSharedRequestAttemptCapacity);
  const uint64_t Next = state_->nextAttemptToken.loadAcquire();
  EJitDimPair Dims[] = {{0, 0}, {1, 0}};
  for (unsigned I = 0; I < 100; ++I)
    EXPECT_EQ(Owner.compileOrGet(900, Dims, 2, nullptr).status,
              EJitCompileOrGetStatus::QueueFullFallback);
  EXPECT_EQ(state_->nextAttemptToken.loadAcquire(), Next);
  EJitSharedDiagnostics D{};
  Owner.getDiagnostics(D);
  EXPECT_EQ(D.attemptRejectedFull, 100u);
  EXPECT_EQ(D.attemptRejectedToken, 0u);

  // Queue rejection must preserve the original borrow for a later owner tick.
  Owner.failNextTier2QueuePushForTest();
  EXPECT_EQ(Owner.resumeRepresentativeWaiter(Retained[0]),
            EJitCompileOrGetStatus::QueueFullFallback);
  EJitSharedTaskPool::RequestAttemptSnapshot S;
  ASSERT_TRUE(Owner.requestAttemptStatus(Retained[0].attemptToken, S));
  EXPECT_EQ(S.flags, static_cast<uint32_t>(EJitAttemptBorrowPending));
  EXPECT_EQ(Owner.pendingCount(), 0u);

  const uint32_t ResumeCount = std::min(36u, kEJitSharedRequestAttemptCapacity);
  for (unsigned I = 0; I < ResumeCount; ++I) {
    ASSERT_EQ(Owner.resumeRepresentativeWaiter(Retained[I]),
              EJitCompileOrGetStatus::EnqueuedPending);
    EXPECT_EQ(Owner.resumeRepresentativeWaiter(Retained[I]),
              EJitCompileOrGetStatus::AlreadyPending);
    ASSERT_TRUE(Owner.pollOne());
    auto Hit = Owner.tryCacheHit(stripReqTier(Retained[I].funcIndex),
                                 Retained[I].dims, 2);
    EXPECT_EQ(Hit.status, EJitCompileOrGetStatus::CacheHit);
    if (Hit.hasReadToken) Owner.releaseRead(Hit.bucketIndex);
    EXPECT_EQ(Owner.liveRequestAttemptCount(),
              kEJitSharedRequestAttemptCapacity - I - 1);
  }
  EXPECT_EQ(state_->nextAttemptToken.loadAcquire(), Next);
  Owner.getDiagnostics(D);
  EXPECT_EQ(D.attemptResumed, ResumeCount);
  EXPECT_EQ(D.tier1Compiles, 0u);
  EXPECT_EQ(D.tier2Compiles, ResumeCount);
  EXPECT_EQ(D.pgoActiveFunctionCount, 0u);
  EXPECT_EQ(D.attemptHighWater, kEJitSharedRequestAttemptCapacity);
}

TEST_F(RetainedCandidateCapacityTest,
       ResumedWaiterRejectsWrongIdentityAndCancelsQueuedRead) {
  if (kEJitSharedRequestAttemptCapacity < 2)
    GTEST_SKIP() << "Needs two independent live requests";
  retain(2);
  ASSERT_EQ(Retained.size(), 2u);
  auto Wrong = Retained[0];
  Wrong.dims[1].instanceId = 5;
  EXPECT_EQ(Owner.resumeRepresentativeWaiter(Wrong),
            EJitCompileOrGetStatus::InvalidParam);
  ASSERT_EQ(Owner.resumeRepresentativeWaiter(Retained[0]),
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(Owner.cancelRequestAttempt(Retained[0].attemptToken));
  ASSERT_TRUE(Owner.pollOne());
  EXPECT_EQ(findReadySlot(stripReqTier(Retained[0].funcIndex)), nullptr);
  EXPECT_EQ(Owner.liveRequestAttemptCount(), 1u);
  Owner.setInstanceEnabled(1, 1, false);
  EXPECT_EQ(Owner.liveRequestAttemptCount(), 0u);
  EXPECT_NE(Owner.resumeRepresentativeWaiter(Retained[1]),
            EJitCompileOrGetStatus::EnqueuedPending);
}

TEST_F(RetainedCandidateCapacityTest, ResumedMemberCompileFailureReleasesLease) {
  retain(1);
  ASSERT_EQ(Retained.size(), 1u);
  Owner.setCompiler(&mockCompileAlwaysFail, nullptr);
  ASSERT_EQ(Owner.resumeRepresentativeWaiter(Retained[0]),
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(Owner.pollOne());
  EXPECT_EQ(Owner.liveRequestAttemptCount(), 0u);
  EXPECT_EQ(Owner.pendingCount(), 0u);
  EXPECT_EQ(Owner.resumeRepresentativeWaiter(Retained[0]),
            EJitCompileOrGetStatus::InvalidParam);
}

TEST_F(RetainedCandidateCapacityTest, BusyPeerMissReturnsWithoutBurningToken) {
  const uint64_t Before = state_->nextAttemptToken.loadAcquire();
  state_->attemptLock.storeRelease(1);
  EJitCoreId::setCurrentForTest(1);
  auto R = Peer.compileOrGet(900, nullptr, 0, nullptr);
  state_->attemptLock.storeRelease(0);
  EXPECT_EQ(R.status, EJitCompileOrGetStatus::PgoAdmissionDeferred);
  EXPECT_EQ(state_->nextAttemptToken.loadAcquire(), Before);
  EXPECT_EQ(Owner.liveRequestAttemptCount(), 0u);
  EJitSharedDiagnostics D{};
  Owner.getDiagnostics(D);
  EXPECT_EQ(D.attemptRejectedBusy, 1u);
  EXPECT_EQ(D.attemptRejectedFull, 0u);
}

class CandidateBudgetRejectionTest : public RetainedCandidateCapacityTest {
protected:
  void SetUp() override {
    RetainedCandidateCapacityTest::SetUp();
    Owner.setCandidateClassifyCallback(
        +[](void *Ctx, const EJitCompileRequest &Req) {
          auto &Self = *static_cast<CandidateBudgetRejectionTest *>(Ctx);
          Self.Last = Req;
          Self.Retained.push_back(Req);
          EXPECT_TRUE(Self.Owner.rejectCandidateBudget(Req.attemptToken));
          EXPECT_TRUE(Self.Owner.completeRequestBorrow(Req.attemptToken));
          return true;
        },
        this);
  }

  void reject(uint32_t Func, const EJitDimPair *Dims, uint32_t N,
              const EJitBoundPtrDescriptor *Bounds = nullptr,
              uint32_t Count = 0) {
    EJitCoreId::setCurrentForTest(1);
    ASSERT_EQ(Peer.compileOrGet(Func, Dims, N, nullptr, Bounds, Count).status,
              EJitCompileOrGetStatus::EnqueuedPending);
    EJitCoreId::setCurrentForTest(0);
    ASSERT_TRUE(Owner.pollOne());
    ASSERT_EQ(Owner.liveRequestAttemptCount(), 0u);
    ASSERT_EQ(Owner.pendingCount(), 0u);
  }
};

TEST_F(CandidateBudgetRejectionTest, ManyFunctionsAndDimensionsStopRetrying) {
  constexpr uint32_t Count = 130 * 6 * 6;
  if (kEJitSharedRequestAttemptCapacity < Count)
    GTEST_SKIP() << "requires product-sized attempt storage";
  for (uint32_t I = 0; I < Count; ++I) {
    EJitDimPair Dims[] = {{0, (I / 6) % 6}, {1, I % 6}};
    reject(100 + I / 36, Dims, 2);
  }
  const uint64_t Token = state_->nextAttemptToken.loadAcquire();
  for (unsigned Round = 0; Round < 3; ++Round)
    for (uint32_t I = 0; I < Count; ++I) {
      EJitDimPair Dims[] = {{0, (I / 6) % 6}, {1, I % 6}};
      EJitCoreId::setCurrentForTest(1);
      EXPECT_EQ(Peer.compileOrGet(100 + I / 36, Dims, 2, nullptr).status,
                EJitCompileOrGetStatus::PgoAdmissionDeferred);
    }
  EXPECT_EQ(state_->nextAttemptToken.loadAcquire(), Token);
  EXPECT_EQ(Retained.size(), Count);
  EJitSharedDiagnostics D{};
  Owner.getDiagnostics(D);
  EXPECT_EQ(D.candidateBudgetRetained, Count);
  EXPECT_EQ(D.candidateBudgetSuppressed, 3 * Count);
  EXPECT_EQ(D.candidateBudgetEvicted, 0u);
  EXPECT_EQ(D.attemptLiveCount, 0u);
  EXPECT_EQ(D.queueDepth, 0u);
  EXPECT_EQ(D.pgoActiveFunctionCount, 0u);
}

TEST_F(CandidateBudgetRejectionTest, BoundsAndLifecycleAndResetAreExact) {
  EJitDimPair Dims[] = {{0, 0}, {1, 0}};
  uint32_t Values[4] = {};
  EJitBoundPtrDescriptor Bounds[] = {{&Values[0], 4, 3}, {&Values[1], 4, 4}};
  reject(100, Dims, 2, Bounds, 2);
  std::swap(Bounds[0], Bounds[1]);
  EXPECT_EQ(Peer.compileOrGet(100, Dims, 2, nullptr, Bounds, 2).status,
            EJitCompileOrGetStatus::PgoAdmissionDeferred);
  EXPECT_EQ(Owner.compileOrGet(100, Dims, 2, nullptr, Bounds, 2).status,
            EJitCompileOrGetStatus::PgoAdmissionDeferred);
  Bounds[0].size = 8;
  reject(100, Dims, 2, Bounds, 2);
  Bounds[0].rawPtr = &Values[0];
  reject(100, Dims, 2, Bounds, 2);
  Bounds[0].argIndex = 5;
  reject(100, Dims, 2, Bounds, 2);
  EXPECT_EQ(state_->candidateBudgetRetained.loadAcquire(), 4u);

  ASSERT_TRUE(Owner.setInstanceEnabled(0, 0, false));
  EXPECT_EQ(state_->candidateBudgetRetained.loadAcquire(), 0u);
  ASSERT_TRUE(Owner.setInstanceEnabled(0, 0, true));
  reject(100, Dims, 2, Bounds, 2);
  ASSERT_TRUE(Owner.clearCandidateBudgetRejections());
  EXPECT_EQ(state_->candidateBudgetRetained.loadAcquire(), 0u);
  reject(100, Dims, 2, Bounds, 2);
  const uint64_t PreviousToken = Last.attemptToken;
  Owner.ownerShutdown();
  ASSERT_EQ(Owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  EXPECT_EQ(state_->candidateBudgetRetained.loadAcquire(), 0u);
  ASSERT_TRUE(Owner.setInstanceEnabled(0, 0, true));
  ASSERT_TRUE(Owner.setInstanceEnabled(1, 0, true));
  ASSERT_EQ(Peer.init(), EJitSharedTaskPool::InitResult::AttachedReady);
  reject(100, Dims, 2, Bounds, 2);
  EXPECT_GT(Last.attemptToken, PreviousToken);
}

TEST_F(CandidateBudgetRejectionTest, MarkedRejectionClosesRetirementWindow) {
  using ThisTest = std::remove_reference_t<decltype(*this)>;
  Owner.setCandidateClassifyCallback(
      +[](void *Ctx, const EJitCompileRequest &Req) {
        auto &Self = *static_cast<ThisTest *>(Ctx);
        Self.Last = Req;
        EXPECT_TRUE(Self.Owner.rejectCandidateBudget(Req.attemptToken));
        EXPECT_FALSE(Self.Owner.clearCandidateBudgetRejections());
        EXPECT_TRUE(Self.Owner.completeRequestBorrow(Req.attemptToken));
        // Model runCompile releasing its coarse claim before final settlement.
        const uint32_t Func = stripReqTier(Req.funcIndex);
        Self.state_->inFlight[Func].storeRelease(0);
        uint64_t Token = UINT64_MAX;
        auto R =
            Self.Peer.compileOrGet(Func, Req.dims, Req.numDims, nullptr,
                                   Req.boundPointers, Req.boundCount, &Token);
        EXPECT_EQ(R.status, EJitCompileOrGetStatus::PgoAdmissionDeferred);
        EXPECT_EQ(Token, 0u);
        EXPECT_EQ(Self.Owner.liveRequestAttemptCount(), 1u);
        return true;
      },
      this);
  EJitDimPair Dims[] = {{0, 0}, {1, 0}};
  reject(100, Dims, 2);
  EXPECT_EQ(state_->candidateBudgetSuppressed.loadAcquire(), 1u);
  EXPECT_EQ(state_->candidateBudgetRetained.loadAcquire(), 1u);
}

TEST_F(CandidateBudgetRejectionTest, LifecycleCancelsMarkedLiveRejection) {
  using ThisTest = std::remove_reference_t<decltype(*this)>;
  Owner.setCandidateClassifyCallback(
      +[](void *Ctx, const EJitCompileRequest &Req) {
        auto &Self = *static_cast<ThisTest *>(Ctx);
        Self.Last = Req;
        EXPECT_TRUE(Self.Owner.rejectCandidateBudget(Req.attemptToken));
        EXPECT_TRUE(Self.Owner.setInstanceEnabled(0, 0, false));
        EXPECT_FALSE(Self.Owner.rejectCandidateBudget(Req.attemptToken));
        EXPECT_TRUE(Self.Owner.completeRequestBorrow(Req.attemptToken));
        return true;
      },
      this);
  EJitDimPair Dims[] = {{0, 0}, {1, 0}};
  reject(100, Dims, 2);
  EXPECT_EQ(state_->candidateBudgetRetained.loadAcquire(), 0u);
  EJitSharedTaskPool::RequestAttemptSnapshot S;
  ASSERT_TRUE(Owner.requestAttemptStatus(Last.attemptToken, S));
  EXPECT_EQ(S.terminalReason, EJitRequestAttemptReason::LifecycleChanged);
}

TEST_F(CandidateBudgetRejectionTest, FullRejectionStorageDoesNotBlockNewWork) {
  for (uint32_t I = 0; I < kEJitSharedRequestAttemptCapacity; ++I) {
    EJitDimPair Dims[] = {{0, (I / 6) % 6}, {1, I % 6}};
    reject(100 + I / 36, Dims, 2);
  }
  EXPECT_EQ(state_->candidateBudgetRetained.loadAcquire(),
            kEJitSharedRequestAttemptCapacity);
  Owner.setSamplingAdmissionCallback(
      +[](void *, uint32_t, const EJitDimPair *, uint32_t, uint32_t, uint64_t) {
        return EJitSharedTaskPool::SamplingAdmission::Independent;
      },
      nullptr);
  ASSERT_EQ(Peer.compileOrGet(900, nullptr, 0, nullptr).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(Owner.pollOne());
  EXPECT_NE(findReadySlot(900), nullptr);
  EXPECT_EQ(state_->candidateBudgetEvicted.loadAcquire(), 1u);
}

class DeferredCandidateAdmissionTest : public RetainedCandidateCapacityTest {
protected:
  uint32_t Value = 19;
  EJitDimPair Dims[2] = {{0, 0}, {1, 0}};
  EJitBoundPtrDescriptor Bound{&Value, sizeof(Value), 3};

  void SetUp() override {
    RetainedCandidateCapacityTest::SetUp();
    Owner.setSamplingAdmissionCallback(
        +[](void *Ctx, uint32_t Func, const EJitDimPair *, uint32_t, uint32_t,
            uint64_t Token) {
          auto &Self = *static_cast<DeferredCandidateAdmissionTest *>(Ctx);
          return Func == 50 || Token == Self.Last.attemptToken
                     ? EJitSharedTaskPool::SamplingAdmission::Independent
                     : EJitSharedTaskPool::SamplingAdmission::Classify;
        }, this);
    EJitCoreId::setCurrentForTest(0);
    ASSERT_EQ(Owner.compileOrGet(50, nullptr, 0, nullptr).status,
              EJitCompileOrGetStatus::EnqueuedPending);
    ASSERT_TRUE(Owner.pollOne()); // occupy the only sampling admission
  }

  EJitSharedTaskPool::CompileOrGetResult lookup(uint32_t Func = 100) {
    EJitCoreId::setCurrentForTest(1);
    auto R = Peer.compileOrGet(Func, Dims, 2, nullptr, &Bound, 1);
    EJitCoreId::setCurrentForTest(0);
    return R;
  }
};

TEST_F(DeferredCandidateAdmissionTest,
       HotLoopCoalescesBoundWaiterAndWorkerResumesWithoutProducer) {
  ASSERT_EQ(lookup().status, EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(Owner.pollOne());
  ASSERT_EQ(Retained.size(), 1u);
  const uint64_t Token = Retained[0].attemptToken;
  const uint64_t Next = state_->nextAttemptToken.loadAcquire();
  for (unsigned I = 0; I < 2000; ++I) {
    auto R = lookup();
    ASSERT_EQ(R.status, EJitCompileOrGetStatus::AlreadyPending);
    EXPECT_EQ(R.fnPtr, nullptr);
    EXPECT_FALSE(Owner.pollOne());
  }
  EXPECT_EQ(Retained.size(), 1u);
  EXPECT_EQ(state_->nextAttemptToken.loadAcquire(), Next);
  EXPECT_EQ(Owner.liveRequestAttemptCount(), 2u);
  EJitSharedDiagnostics D{};
  Owner.getDiagnostics(D);
  EXPECT_EQ(D.admissionWaiting, 1u);
  EXPECT_EQ(D.attemptCoalesced, 2000u);
  for (unsigned I = 0; I < 64; ++I) {
    auto R = Owner.tryCacheHit0D(50);
    ASSERT_EQ(R.status, EJitCompileOrGetStatus::CacheHit);
    if (R.hasReadToken) Owner.releaseRead(R.bucketIndex);
  }
  for (unsigned I = 0; I < 16 && !findReadySlot(100); ++I)
    Owner.workerPollOnce();
  auto *Ready = findReadySlot(100);
  ASSERT_NE(Ready, nullptr);
  EXPECT_EQ(Ready->tier.loadAcquire(), kEJitTierInstrumented);
  EXPECT_EQ(Ready->attemptToken, Token);
  EXPECT_EQ(state_->nextAttemptToken.loadAcquire(), Next);
  EXPECT_EQ(Retained.size(), 1u);
  Owner.getDiagnostics(D);
  EXPECT_EQ(D.admissionWaiting, 0u);
  EXPECT_EQ(D.admissionResumed, 1u);
  EXPECT_EQ(D.pgoCompletedFunctions, 1u);
  for (unsigned I = 0; I < 64; ++I) {
    auto R = lookup();
    ASSERT_EQ(R.status, EJitCompileOrGetStatus::CacheHit);
    if (R.hasReadToken) Peer.releaseRead(R.bucketIndex);
  }
  auto Closed = lookup();
  EXPECT_EQ(Closed.fnPtr, nullptr);
  EXPECT_FALSE(Closed.hasReadToken);
  for (unsigned I = 0; I < 16 && Owner.liveRequestAttemptCount(); ++I)
    Owner.workerPollOnce();
  Ready = findReadySlot(100);
  ASSERT_NE(Ready, nullptr);
  EXPECT_EQ(Ready->tier.loadAcquire(), kEJitTierPgoUse);
  EXPECT_EQ(Owner.liveRequestAttemptCount(), 0u);
  Owner.getDiagnostics(D);
  EXPECT_EQ(D.pgoCompletedFunctions, 2u);
  EXPECT_EQ(state_->nextAttemptToken.loadAcquire(), Next);
}

TEST_F(DeferredCandidateAdmissionTest, OwnerCallsCoalesceThePeerWaiter) {
  ASSERT_EQ(lookup().status, EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(Owner.pollOne());
  const uint64_t Next = state_->nextAttemptToken.loadAcquire();
  for (unsigned I = 0; I < 2000; ++I) {
    auto R = Owner.compileOrGet(100, Dims, 2, nullptr, &Bound, 1);
    ASSERT_EQ(R.status, EJitCompileOrGetStatus::AlreadyPending);
    EXPECT_FALSE(Owner.pollOne());
  }
  EXPECT_EQ(state_->nextAttemptToken.loadAcquire(), Next);
  EXPECT_EQ(Retained.size(), 1u);
  EXPECT_EQ(state_->admissionWaiting.loadAcquire(), 1u);
}

TEST_F(DeferredCandidateAdmissionTest, DistinctDimensionsEachSampleExactly64) {
  for (unsigned Cell = 0; Cell < 6; ++Cell) {
    Dims[0].instanceId = Cell;
    ASSERT_EQ(lookup().status, EJitCompileOrGetStatus::EnqueuedPending);
    ASSERT_TRUE(Owner.pollOne());
  }
  ASSERT_EQ(Retained.size(), 6u);
  const uint64_t Next = state_->nextAttemptToken.loadAcquire();
  auto *Blocking = findReadySlot(50);
  ASSERT_NE(Blocking, nullptr);
  ASSERT_TRUE(Owner.cancelRequestAttempt(Blocking->attemptToken));
  for (unsigned Cell = 0; Cell < 6; ++Cell) {
    Dims[0].instanceId = Cell;
    EJitSharedCacheSlot *Ready = nullptr;
    for (unsigned I = 0; I < 256 && !Ready; ++I) {
      Owner.workerPollOnce();
      for (auto &Bucket : state_->buckets)
        for (auto &Slot : Bucket.slots)
          if (Slot.attemptToken == Retained[Cell].attemptToken &&
              Slot.fnPtr.loadAcquire() &&
              Slot.tier.loadAcquire() == kEJitTierInstrumented)
            Ready = &Slot;
    }
    ASSERT_NE(Ready, nullptr) << "cell=" << Cell;
    for (unsigned I = 0; I < 64; ++I) {
      auto R = lookup();
      ASSERT_EQ(R.status, EJitCompileOrGetStatus::CacheHit);
      if (R.hasReadToken) Peer.releaseRead(R.bucketIndex);
    }
    auto Closed = lookup();
    EXPECT_EQ(Closed.fnPtr, nullptr);
    EXPECT_FALSE(Closed.hasReadToken);
    for (unsigned I = 0; I < 16 &&
         state_->pgoCompletedFunctions.loadAcquire() != Cell + 1; ++I)
      Owner.workerPollOnce();
    EXPECT_EQ(state_->pgoCompletedFunctions.loadAcquire(), Cell + 1);
  }
  EXPECT_EQ(state_->nextAttemptToken.loadAcquire(), Next);
  EXPECT_EQ(Retained.size(), 6u);
  EXPECT_EQ(state_->admissionWaiting.loadAcquire(), 0u);
  EXPECT_EQ(Owner.liveRequestAttemptCount(), 0u);
}

TEST_F(DeferredCandidateAdmissionTest, QueueFullRetryPreservesOriginalBorrow) {
  ASSERT_EQ(lookup().status, EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(Owner.pollOne());
  const uint64_t Token = Retained[0].attemptToken;
  auto *Blocking = findReadySlot(50);
  ASSERT_NE(Blocking, nullptr);
  ASSERT_TRUE(Owner.cancelRequestAttempt(Blocking->attemptToken));
  Owner.failNextOwnerPgoQueueForTest();
  Owner.workerPollOnce();
  EXPECT_EQ(state_->pgoActiveFunctionCount.loadAcquire(), 0u);
  EJitSharedTaskPool::RequestAttemptSnapshot S;
  ASSERT_TRUE(Owner.requestAttemptStatus(Token, S));
  EXPECT_NE(S.flags & EJitAttemptWaitingAdmission, 0u);
  EXPECT_NE(S.flags & EJitAttemptBorrowPending, 0u);
  EXPECT_EQ(S.flags & EJitAttemptHoldsAdmission, 0u);
  for (unsigned I = 0; I < 256 && !findReadySlot(100); ++I)
    Owner.workerPollOnce();
  ASSERT_NE(findReadySlot(100), nullptr);
  EXPECT_EQ(findReadySlot(100)->attemptToken, Token);
  EXPECT_EQ(Retained.size(), 1u);
}

TEST_F(DeferredCandidateAdmissionTest, AdmittedT1BypassesBusyCandidateRing) {
  ASSERT_EQ(lookup().status, EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(Owner.pollOne());
  const uint64_t Token = Retained[0].attemptToken;
  auto *Blocking = findReadySlot(50);
  ASSERT_NE(Blocking, nullptr);
  ASSERT_TRUE(Owner.cancelRequestAttempt(Blocking->attemptToken));
  const uint32_t Pos = state_->enqueuePos.loadAcquire();
  auto &Cell = state_->ring[Pos % kEJitSharedQueueSlots];
  const uint32_t Seq = Cell.sequence.loadAcquire();
  Cell.sequence.storeRelease(Pos - 1);
  Owner.workerPollOnce();
  Cell.sequence.storeRelease(Seq);
  ASSERT_NE(findReadySlot(100), nullptr);
  EXPECT_EQ(findReadySlot(100)->attemptToken, Token);
  EXPECT_EQ(state_->admissionWaiting.loadAcquire(), 0u);
  EJitSharedDiagnostics D{};
  Owner.getDiagnostics(D);
  EXPECT_EQ(D.ownerPgoServiced, 1u);
}

TEST_F(DeferredCandidateAdmissionTest, DifferentBindingsDoNotAliasAndCancelUnlinks) {
  ASSERT_EQ(lookup().status, EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(Owner.pollOne());
  const auto Original = Bound;
  uint32_t Other = 27;
  Bound.rawPtr = &Other;
  ASSERT_EQ(lookup().status, EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(Owner.pollOne());
  Bound = Original;
  Bound.size = 1;
  ASSERT_EQ(lookup().status, EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(Owner.pollOne());
  Bound = Original;
  Bound.argIndex = 4;
  ASSERT_EQ(lookup().status, EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(Owner.pollOne());
  Bound = Original;
  EXPECT_EQ(lookup().status, EJitCompileOrGetStatus::AlreadyPending);
  ASSERT_EQ(Retained.size(), 4u);
  // Remove the middle, tail and head of the per-function chain.
  for (unsigned I : {1u, 0u, 3u, 2u})
    ASSERT_TRUE(Owner.cancelRequestAttempt(Retained[I].attemptToken));
  EXPECT_EQ(state_->attemptFunctionHeads[100], 0u);
  EXPECT_EQ(state_->admissionWaiting.loadAcquire(), 0u);
  ASSERT_EQ(lookup().status, EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(Owner.pollOne());
  EXPECT_EQ(Retained.size(), 5u);
}

TEST_F(DeferredCandidateAdmissionTest, ResumedCompileFailureAllowsFreshAttempt) {
  ASSERT_EQ(lookup().status, EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(Owner.pollOne());
  const uint64_t Token = Retained[0].attemptToken;
  auto *Blocking = findReadySlot(50);
  ASSERT_NE(Blocking, nullptr);
  ASSERT_TRUE(Owner.cancelRequestAttempt(Blocking->attemptToken));
  Owner.setCompiler(+[](void *, const EJitCompileRequest &, void **) {
    return false;
  }, nullptr);
  for (unsigned I = 0; I < 256 && Owner.liveRequestAttemptCount(); ++I)
    Owner.workerPollOnce();
  EJitSharedTaskPool::RequestAttemptSnapshot S;
  ASSERT_TRUE(Owner.requestAttemptStatus(Token, S));
  EXPECT_FALSE(S.live);
  EXPECT_EQ(S.terminalReason, EJitRequestAttemptReason::CompileFailure);
  EXPECT_EQ(S.flags & EJitAttemptBorrowPending, 0u);
  EXPECT_EQ(state_->admissionWaiting.loadAcquire(), 0u);
  EXPECT_EQ(state_->pgoActiveFunctionCount.loadAcquire(), 0u);
  Owner.setCompiler(&mockCompile, nullptr);
  ASSERT_EQ(lookup().status, EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(Owner.pollOne());
  ASSERT_NE(findReadySlot(100), nullptr);
  EXPECT_NE(findReadySlot(100)->attemptToken, Token);
}

TEST_F(DeferredCandidateAdmissionTest, LifecycleCancelsParkedBoundSource) {
  ASSERT_EQ(lookup().status, EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(Owner.pollOne());
  const uint64_t Token = Retained[0].attemptToken;
  Owner.setInstanceEnabled(0, 0, false);
  EXPECT_EQ(state_->admissionWaiting.loadAcquire(), 0u);
  EJitSharedTaskPool::RequestAttemptSnapshot S;
  ASSERT_TRUE(Owner.requestAttemptStatus(Token, S));
  EXPECT_FALSE(S.live);
  EXPECT_EQ(S.flags & EJitAttemptBorrowPending, 0u);
  Owner.setInstanceEnabled(0, 0, true);
  ASSERT_EQ(lookup().status, EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(Owner.pollOne());
  EXPECT_NE(Retained.back().attemptToken, Token);
  EXPECT_NE(Retained.back().versions[0], Retained.front().versions[0]);
}

TEST_F(RetainedCandidateCapacityTest, GroupWaiterHotLoopCoalescesWithoutNewT1) {
  retain(1);
  const uint64_t Next = state_->nextAttemptToken.loadAcquire();
  for (unsigned I = 0; I < 2000; ++I) {
    EJitCoreId::setCurrentForTest(1);
    auto R = Peer.compileOrGet(100, Retained[0].dims, 2, nullptr);
    ASSERT_EQ(R.status, EJitCompileOrGetStatus::AlreadyPending);
    EJitCoreId::setCurrentForTest(0);
    EXPECT_EQ(Owner.workerPollOnce(), EJitWorkerStep::Idle);
  }
  EXPECT_EQ(Retained.size(), 1u);
  EXPECT_EQ(state_->nextAttemptToken.loadAcquire(), Next);
  EXPECT_EQ(state_->admissionWaiting.loadAcquire(), 0u);
}

TEST_F(RetainedCandidateCapacityTest, OwnerWakePreservesBoundDescriptors) {
  uint32_t Values[] = {19, 31};
  const EJitBoundPtrDescriptor Bounds[] = {
      {&Values[0], sizeof(Values[0]), 3}, {&Values[1], sizeof(Values[1]), 4}};
  EJitCompileRequest Compiled{};
  Owner.setCompiler(+[](void *Ctx, const EJitCompileRequest &Req, void **Out) {
    *static_cast<EJitCompileRequest *>(Ctx) = Req;
    *Out = codeFor(Req.funcIndex);
    return true;
  }, &Compiled);
  Owner.setSamplingAdmissionCallback(
      +[](void *, uint32_t, const EJitDimPair *, uint32_t, uint32_t, uint64_t) {
        return EJitSharedTaskPool::SamplingAdmission::WakeTier2;
      }, nullptr);
  const EJitDimPair Dims[] = {{0, 1}, {1, 2}};
  ASSERT_EQ(Owner.compileOrGet(100, Dims, 2, nullptr, Bounds, 2).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(Owner.pollOne());
  EXPECT_EQ(decodeReqTier(Compiled.funcIndex), kEJitTierPgoUse);
  ASSERT_EQ(Compiled.boundCount, 2u);
  for (unsigned I = 0; I < 2; ++I) {
    EXPECT_EQ(Compiled.boundPointers[I].argIndex, Bounds[I].argIndex);
    EXPECT_EQ(Compiled.boundPointers[I].rawPtr, Bounds[I].rawPtr);
    EXPECT_EQ(Compiled.boundPointers[I].size, Bounds[I].size);
  }
  EXPECT_EQ(state_->pgoActiveFunctionCount.loadAcquire(), 0u);
  EXPECT_EQ(Owner.liveRequestAttemptCount(), 0u);
}

TEST_F(SharedTaskPoolTest, AttemptTokenExhaustionFailsClosedWithoutAdmission) {
  EJitSharedTaskPool owner;
  EJitCoreId::setCurrentForTest(0);
  owner.bind(state_.get());
  owner.setCompiler(&mockCompile, nullptr);
  owner.setMode(EJitCompileMode::Async);
  owner.setPgoEnabled(true, 1);
  ASSERT_TRUE(owner.setRequestAttemptsEnabled(true));
  ASSERT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  state_->nextAttemptToken.storeRelaxed(UINT64_MAX);
  EXPECT_EQ(owner.compileOrGet(85, nullptr, 0, codeFor(85)).status,
            EJitCompileOrGetStatus::QueueFullFallback);
  EXPECT_EQ(owner.pendingCount(), 0u);
  EXPECT_EQ(state_->inFlight[85].loadAcquire(), 0u);
  EXPECT_EQ(state_->pgoActiveFunctionCount.loadAcquire(), 0u);
  EXPECT_EQ(owner.liveRequestAttemptCount(), 0u);
  EJitSharedDiagnostics D{};
  owner.getDiagnostics(D);
  EXPECT_EQ(D.attemptRejectedToken, 1u);
  EXPECT_EQ(D.attemptRejectedFull, 0u);
}

TEST_F(SharedTaskPoolTest, StaleGenerationSettlesOnlyItsAttempt) {
  EJitSharedTaskPool owner;
  EJitCoreId::setCurrentForTest(0);
  owner.bind(state_.get());
  owner.setCompiler(&mockCompile, nullptr);
  owner.setMode(EJitCompileMode::Async);
  owner.setPgoEnabled(true, 1);
  ASSERT_TRUE(owner.setRequestAttemptsEnabled(true));
  ASSERT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);

  uint64_t token = 0;
  ASSERT_EQ(owner.compileOrGet(86, nullptr, 0, codeFor(86), nullptr, 0, &token)
                .status,
            EJitCompileOrGetStatus::EnqueuedPending);
  state_->generation.fetchAdd(1);
  ASSERT_TRUE(owner.pollOne());
  EXPECT_EQ(owner.liveRequestAttemptCount(), 0u);
  EJitSharedTaskPool::RequestAttemptSnapshot snapshot;
  ASSERT_TRUE(owner.requestAttemptStatus(token, snapshot));
  EXPECT_EQ(snapshot.terminalReason,
            EJitRequestAttemptReason::GenerationChanged);
}

// Request-attempt callbacks can arrive after cancellation, generation change,
// queue rejection, compiler failure, or owner shutdown. Each terminal reason
// must settle its own token exactly once, release dedup/borrow ownership, and
// remain queryable without allowing a later identity retry to be corrupted.
TEST_F(SharedTaskPoolTest,
       RequestAttemptStaleCallbackMatrixSettlesEveryTerminalReason) {
  // Queued cancellation leaves a stale callback in the ring; the replacement
  // same-identity request must survive it and publish normally.
  {
    EJitSharedTaskPool owner;
    bringUpOwner(owner, false, true, true);
    uint64_t oldToken = 0;
    ASSERT_EQ(owner.compileOrGet(100, nullptr, 0, codeFor(100), nullptr, 0,
                                 &oldToken)
                  .status,
              EJitCompileOrGetStatus::EnqueuedPending);
    ASSERT_TRUE(owner.cancelRequestAttempt(oldToken));
    uint64_t newToken = 0;
    ASSERT_EQ(owner.compileOrGet(100, nullptr, 0, codeFor(100), nullptr, 0,
                                 &newToken)
                  .status,
              EJitCompileOrGetStatus::EnqueuedPending);
    ASSERT_NE(oldToken, newToken);
    ASSERT_TRUE(owner.pollOne()); // stale old queue callback
    ASSERT_TRUE(owner.pollOne()); // replacement reaches its final worker state
    EJitSharedTaskPool::RequestAttemptSnapshot S;
    ASSERT_TRUE(owner.requestAttemptStatus(oldToken, S));
    EXPECT_EQ(S.terminalReason, EJitRequestAttemptReason::Cancelled);
    ASSERT_TRUE(owner.requestAttemptStatus(newToken, S));
    EXPECT_TRUE(S.live);
    EXPECT_EQ(S.terminalReason, EJitRequestAttemptReason::None);
    EXPECT_EQ(owner.liveRequestAttemptCount(), 1u);
    ASSERT_TRUE(owner.cancelRequestAttempt(newToken));
    owner.ownerShutdown();
  }

  // A queued request superseded by a generation bump must settle only its own
  // token and leave no dedup claim behind.
  {
    EJitSharedTaskPool owner;
    bringUpOwner(owner, false, true, true);
    uint64_t token = 0;
    ASSERT_EQ(owner.compileOrGet(101, nullptr, 0, codeFor(101), nullptr, 0,
                                 &token)
                  .status,
              EJitCompileOrGetStatus::EnqueuedPending);
    const uint32_t G = state_->generation.loadAcquire();
    state_->generation.storeRelease(G + 1);
    ASSERT_TRUE(owner.pollOne());
    EJitSharedTaskPool::RequestAttemptSnapshot S;
    ASSERT_TRUE(owner.requestAttemptStatus(token, S));
    EXPECT_EQ(S.terminalReason, EJitRequestAttemptReason::GenerationChanged);
    EXPECT_EQ(state_->inFlight[101].loadAcquire(), 0u);
    EXPECT_EQ(owner.liveRequestAttemptCount(), 0u);
    owner.ownerShutdown();
  }

  // A physical ring-full rejection settles the producer token immediately;
  // there is no stale queue callback left to resurrect it.
  {
    EJitSharedTaskPool owner;
    bringUpOwner(owner, false, true, true);
    state_->ring[0].sequence.storeRelaxed(UINT32_MAX);
    uint64_t token = 0;
    const uint64_t nextBefore = state_->nextAttemptToken.loadAcquire();
    EXPECT_EQ(owner.compileOrGet(102, nullptr, 0, codeFor(102), nullptr, 0,
                                 &token)
                  .status,
              EJitCompileOrGetStatus::QueueFullFallback);
    // Queue failure is reported before the public out-token is copied; the
    // monotonic allocator still records the attempted token in history.
    token = state_->nextAttemptToken.loadAcquire();
    ASSERT_EQ(token, nextBefore + 1);
    EJitSharedTaskPool::RequestAttemptSnapshot S;
    ASSERT_TRUE(owner.requestAttemptStatus(token, S));
    EXPECT_EQ(S.terminalReason, EJitRequestAttemptReason::QueueFailure);
    EXPECT_FALSE(S.live);
    EXPECT_EQ(state_->inFlight[102].loadAcquire(), 0u);
    owner.ownerShutdown();
  }

  // A real worker compiler failure settles CompileFailure and frees the
  // request-attempt table entry for a later request.
  {
    EJitSharedTaskPool owner;
    EJitCoreId::setCurrentForTest(0);
    owner.bind(state_.get());
    owner.setCompiler(&mockCompileAlwaysFail, nullptr);
    owner.setMode(EJitCompileMode::Async);
    owner.setPgoEnabled(true, 1);
    ASSERT_TRUE(owner.setRequestAttemptsEnabled(true));
    ASSERT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);
    uint64_t token = 0;
    ASSERT_EQ(owner.compileOrGet(103, nullptr, 0, codeFor(103), nullptr, 0,
                                 &token)
                  .status,
              EJitCompileOrGetStatus::EnqueuedPending);
    ASSERT_TRUE(owner.pollOne());
    EJitSharedTaskPool::RequestAttemptSnapshot S;
    ASSERT_TRUE(owner.requestAttemptStatus(token, S));
    EXPECT_EQ(S.terminalReason, EJitRequestAttemptReason::CompileFailure);
    EXPECT_FALSE(S.live);
    EXPECT_EQ(state_->inFlight[103].loadAcquire(), 0u);
    owner.ownerShutdown();
  }

  // Shutdown joins the worker/queue owner and settles every still-queued
  // borrow/publication event before private state is torn down.
  {
    EJitSharedTaskPool owner;
    bringUpOwner(owner, false, true, true);
    uint64_t token = 0;
    ASSERT_EQ(owner.compileOrGet(104, nullptr, 0, codeFor(104), nullptr, 0,
                                 &token)
                  .status,
              EJitCompileOrGetStatus::EnqueuedPending);
    owner.ownerShutdown();
    EJitSharedTaskPool::RequestAttemptSnapshot S;
    ASSERT_TRUE(owner.requestAttemptStatus(token, S));
    EXPECT_EQ(S.terminalReason, EJitRequestAttemptReason::Shutdown);
    EXPECT_FALSE(S.live);
    EXPECT_EQ(owner.liveRequestAttemptCount(), 0u);
  }
}

TEST_F(SharedTaskPoolTest, RequestAttemptsRejectUnsupportedModesBeforeState) {
  EJitSharedTaskPool noPgo;
  EJitCoreId::setCurrentForTest(0);
  noPgo.bind(state_.get());
  noPgo.setCompiler(&mockCompile, nullptr);
  noPgo.setMode(EJitCompileMode::Async);
  ASSERT_TRUE(noPgo.setRequestAttemptsEnabled(true));
  ASSERT_EQ(noPgo.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  EXPECT_EQ(noPgo.compileOrGet(87, nullptr, 0, codeFor(87)).status,
            EJitCompileOrGetStatus::OffMode);
  EXPECT_EQ(noPgo.liveRequestAttemptCount(), 0u);
  noPgo.setPgoEnabled(true, 1); // live policy mutation is rejected
  EXPECT_EQ(state_->pgoEnabled.loadAcquire(), 0u);
  noPgo.ownerShutdown();

  // Re-init with both prerequisites enabled. Staging an Off mode for the next
  // initialization does not mutate the current shared policy.
  EJitSharedTaskPool supported;
  supported.bind(state_.get());
  supported.setCompiler(&mockCompile, nullptr);
  supported.setMode(EJitCompileMode::Async);
  supported.setPgoEnabled(true, 1);
  ASSERT_TRUE(supported.setRequestAttemptsEnabled(true));
  ASSERT_EQ(supported.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  supported.setMode(EJitCompileMode::Off);
  EXPECT_EQ(supported.getSharedMode(), EJitCompileMode::Async);
}

TEST_F(SharedTaskPoolTest,
       ThousandsOfCompletedAttemptsDoNotConsumeLiveCapacity) {
  EJitSharedTaskPool owner;
  EJitCoreId::setCurrentForTest(0);
  owner.bind(state_.get());
  owner.setCompiler(&mockCompile, nullptr);
  owner.setMode(EJitCompileMode::Async);
  owner.setPgoEnabled(true, 1);
  ASSERT_TRUE(owner.setRequestAttemptsEnabled(true));
  ASSERT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);

  constexpr uint32_t count = 1000;
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t func = 1000 + i;
    ASSERT_EQ(owner.compileOrGet(func, nullptr, 0, codeFor(func)).status,
              EJitCompileOrGetStatus::EnqueuedPending);
    ASSERT_TRUE(owner.pollOne());
    auto hit = owner.tryCacheHit0D(func);
    ASSERT_EQ(hit.status, EJitCompileOrGetStatus::CacheHit);
    if (hit.hasReadToken)
      owner.releaseRead(hit.bucketIndex);
    ASSERT_TRUE(owner.pollOne());
    ASSERT_EQ(owner.liveRequestAttemptCount(), 0u);
  }
  EXPECT_EQ(owner.retainedRequestAttemptCount(),
            kEJitSharedRequestHistoryCapacity);
  EXPECT_EQ(state_->pgoCompletedFunctions.loadRelaxed(), count);
}

TEST_F(SharedTaskPoolTest, CancelledPublishedTier1AllowsSameIdentityRetry) {
  EJitSharedTaskPool owner;
  EJitCoreId::setCurrentForTest(0);
  owner.bind(state_.get());
  owner.setCompiler(&mockCompile, nullptr);
  owner.setPgoEnabled(true, 1);
  ASSERT_TRUE(owner.setRequestAttemptsEnabled(true));
  ASSERT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);

  uint64_t oldToken = 0;
  ASSERT_EQ(
      owner.compileOrGet(90, nullptr, 0, codeFor(90), nullptr, 0, &oldToken)
          .status,
      EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(owner.pollOne());
  ASSERT_TRUE(owner.cancelRequestAttempt(oldToken));
  EXPECT_EQ(findReadySlot(90), nullptr);

  uint64_t newToken = 0;
  ASSERT_EQ(
      owner.compileOrGet(90, nullptr, 0, codeFor(90), nullptr, 0, &newToken)
          .status,
      EJitCompileOrGetStatus::EnqueuedPending);
  EXPECT_NE(newToken, 0u);
  EXPECT_NE(newToken, oldToken);
}

struct AttemptIdentityLog {
  std::vector<EJitCompileRequest> requests;
};

bool recordAttemptCompile(void *ctx, const EJitCompileRequest &req,
                          void **outFn) {
  static_cast<AttemptIdentityLog *>(ctx)->requests.push_back(req);
  *outFn = codeFor(req.funcIndex);
  return true;
}

TEST_F(SharedTaskPoolTest, OldCellCannotClaimAnotherCellAttempt) {
  AttemptIdentityLog log;
  EJitSharedTaskPool owner;
  EJitCoreId::setCurrentForTest(0);
  owner.bind(state_.get());
  owner.setCompiler(&recordAttemptCompile, &log);
  owner.setPgoEnabled(true, 1);
  ASSERT_TRUE(owner.setRequestAttemptsEnabled(true));
  ASSERT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  ASSERT_TRUE(owner.setInstanceEnabled(0, 0, true));
  ASSERT_TRUE(owner.setInstanceEnabled(0, 1, true));

  EJitDimPair cell0 = dim(0, 0);
  EJitDimPair cell1 = dim(0, 1);
  uint32_t value0 = 11;
  uint32_t value1 = 22;
  EJitBoundPtrDescriptor bound0{&value0, sizeof(value0), 2};
  EJitBoundPtrDescriptor bound1{&value1, sizeof(value1), 2};
  uint64_t r1 = 0;
  uint64_t r2 = 0;
  ASSERT_EQ(
      owner.compileOrGet(91, &cell0, 1, codeFor(91), &bound0, 1, &r1).status,
      EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(owner.pollOne());
  ASSERT_TRUE(owner.cancelRequestAttempt(r1));
  ASSERT_EQ(
      owner.compileOrGet(91, &cell1, 1, codeFor(91), &bound1, 1, &r2).status,
      EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(owner.pollOne());

  auto oldHit = owner.tryCacheHit1D(91, 0, 0);
  if (oldHit.hasReadToken)
    owner.releaseRead(oldHit.bucketIndex);
  EXPECT_FALSE(owner.pollOne());
  for (const EJitCompileRequest &req : log.requests) {
    if (req.attemptToken != r2)
      continue;
    ASSERT_EQ(req.numDims, 1u);
    EXPECT_EQ(req.dims[0].instanceId, 1u);
    ASSERT_EQ(req.boundCount, 1u);
    EXPECT_EQ(req.boundPointers[0].rawPtr, &value1);
  }
  EJitSharedTaskPool::RequestAttemptSnapshot status;
  ASSERT_TRUE(owner.requestAttemptStatus(r2, status));
  EXPECT_TRUE(status.live);
}

struct CancelDuringReady {
  EJitSharedTaskPool *pool;
  uint64_t token;
  bool cancelled = false;
};

bool cancelAttemptDuringReady(void *ctx, const void *) {
  CancelDuringReady &cancel = *static_cast<CancelDuringReady *>(ctx);
  cancel.cancelled = cancel.pool->cancelRequestAttempt(cancel.token);
  return true;
}

TEST_F(SharedTaskPoolTest, CancelBeforeReadyCommitPreventsTier2Publication) {
  EJitSharedTaskPool owner;
  EJitCoreId::setCurrentForTest(0);
  owner.bind(state_.get());
  owner.setCompiler(&mockCompile, nullptr);
  owner.setPgoEnabled(true, 1);
  ASSERT_TRUE(owner.setRequestAttemptsEnabled(true));
  ASSERT_EQ(owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);

  uint64_t token = 0;
  ASSERT_EQ(owner.compileOrGet(92, nullptr, 0, codeFor(92), nullptr, 0, &token)
                .status,
            EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_TRUE(owner.pollOne());
  auto hit = owner.tryCacheHit0D(92);
  if (hit.hasReadToken)
    owner.releaseRead(hit.bucketIndex);

  CancelDuringReady cancel{&owner, token};
  owner.setCodeBatchCallbacks(
      &cancelAttemptDuringReady, +[](void *) { return true; }, &cancel);
  ASSERT_TRUE(owner.pollOne());
  EXPECT_TRUE(cancel.cancelled);
  EXPECT_EQ(findReadySlot(92), nullptr);
  EJitSharedTaskPool::RequestAttemptSnapshot status;
  ASSERT_TRUE(owner.requestAttemptStatus(token, status));
  EXPECT_EQ(status.terminalReason, EJitRequestAttemptReason::Cancelled);
}

#ifdef EJIT_SRE_PGO_VALUE_PROFILE
struct VpSessionCompilerProbe {
  uint64_t sessionId = 0;
};

bool compileWithVpSession(void *Ctx, const EJitCompileRequest &Req,
                          void **OutFn) {
  auto &Probe = *static_cast<VpSessionCompilerProbe *>(Ctx);
  Probe.sessionId = ejitVpCreateSession(Req.attemptToken);
  *OutFn = Probe.sessionId ? codeFor(Req.funcIndex) : nullptr;
  return *OutFn != nullptr;
}

void retireVpSessionOnLifecycleDrop(void *Ctx, const EJitCompileRequest &Req) {
  auto &Probe = *static_cast<VpSessionCompilerProbe *>(Ctx);
  EXPECT_EQ(decodeReqTier(Req.funcIndex), kEJitTierPgoUse);
  ejitVpEndSession(Probe.sessionId);
  std::vector<EJitVpSiteSample> Discarded;
  EXPECT_TRUE(ejitVpTakeSessionSnapshot(Probe.sessionId, Discarded));
  Probe.sessionId = 0;
}

TEST_F(SharedTaskPoolTest, TokenlessStaleTier2ReleasesVpSessions) {
  gEJitVpState.magic.storeRelaxed(0);
  ASSERT_TRUE(ejitVpEnsureInitialized());
  VpSessionCompilerProbe Probe;
  EJitSharedTaskPool Owner;
  EJitCoreId::setCurrentForTest(0);
  Owner.bind(state_.get());
  Owner.setCompiler(&compileWithVpSession, &Probe);
  Owner.setPgoLifecycleDropCallback(&retireVpSessionOnLifecycleDrop, &Probe);
  Owner.setPgoEnabled(true, 64);
  ASSERT_EQ(Owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  ASSERT_EQ(state_->requestAttemptsEnabled.loadAcquire(), 0u);
  ASSERT_TRUE(Owner.setInstanceEnabled(0, 0, true));
  const EJitDimPair Cell = dim(0, 0);
  for (unsigned I = 0; I <= kEJitVpMaxSessions; ++I) {
    ASSERT_EQ(Owner.compileOrGet(90, &Cell, 1, codeFor(90)).status,
              EJitCompileOrGetStatus::EnqueuedPending);
    ASSERT_TRUE(Owner.pollOne());
    ASSERT_NE(Probe.sessionId, 0u) << "iteration=" << I;
    for (unsigned Hit = 0; Hit < 64; ++Hit) {
      auto Result = Owner.tryCacheHit1D(90, 0, 0);
      ASSERT_NE(Result.fnPtr, nullptr);
      if (Result.hasReadToken)
        Owner.releaseRead(Result.bucketIndex);
    }
    ASSERT_TRUE(Owner.setInstanceEnabled(0, 0, false));
    ASSERT_TRUE(Owner.setInstanceEnabled(0, 0, true));
    ASSERT_TRUE(Owner.pollOne());
    EXPECT_EQ(Probe.sessionId, 0u);
  }
}

TEST_F(SharedTaskPoolTest, CancelledPublishedT1ClosesExactVpSession) {
  gEJitVpState.magic.storeRelaxed(0);
  ASSERT_TRUE(ejitVpEnsureInitialized());
  VpSessionCompilerProbe Probe;
  EJitSharedTaskPool Owner;
  EJitCoreId::setCurrentForTest(0);
  Owner.bind(state_.get());
  Owner.setCompiler(&compileWithVpSession, &Probe);
  Owner.setPgoEnabled(true, 64);
  ASSERT_TRUE(Owner.setRequestAttemptsEnabled(true));
  ASSERT_EQ(Owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);

  for (unsigned I = 0; I < kEJitVpMaxSessions; ++I) {
    uint64_t Token = 0;
    ASSERT_EQ(
        Owner.compileOrGet(90, nullptr, 0, codeFor(90), nullptr, 0, &Token)
            .status,
        EJitCompileOrGetStatus::EnqueuedPending);
    ASSERT_TRUE(Owner.pollOne());
    ASSERT_NE(Probe.sessionId, 0u);
    ASSERT_TRUE(Owner.cancelRequestAttempt(Token));
    ASSERT_EQ(Owner.liveRequestAttemptCount(), 0u);
  }

  unsigned OpenSessions = 0;
  for (const EJitVpSessionSlot &Slot : gEJitVpState.sessions)
    OpenSessions += (Slot.gate.loadAcquire() & 1u) != 0;
  EXPECT_EQ(OpenSessions, 0u);
  const uint64_t Replacement = ejitVpCreateSession();
  ASSERT_NE(Replacement, 0u);
  ejitVpEndSession(Replacement);
  std::vector<EJitVpSiteSample> Discarded;
  EXPECT_TRUE(ejitVpTakeSessionSnapshot(Replacement, Discarded));
}
#endif

} // namespace
