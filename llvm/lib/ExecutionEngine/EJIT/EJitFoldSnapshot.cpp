//===----------------------------------------------------------------------===//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//===----------------------------------------------------------------------===//

#include "llvm/ExecutionEngine/EJIT/EJitFoldSnapshot.h"
#include "llvm/ExecutionEngine/EJIT/EJitAtomic.h"
#include "llvm/ExecutionEngine/EJIT/EJitOrcEngine.h"
#include "llvm/ExecutionEngine/EJIT/EJitVersionHashes.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/SHA256.h"
#include <algorithm>
#include <map>
#include <mutex>
#include <new>

using namespace llvm;
using namespace llvm::ejit;

namespace {
class SnapshotLock {
  EJitAtomicU32 held{0};
public:
  void lock() {
    uint32_t Expected = 0;
    while (!held.compareExchange(Expected, 1)) Expected = 0;
  }
  void unlock() { held.storeRelease(0); }
};
struct SnapshotStore {
  SnapshotLock mutex;
  uint64_t liveBytes = 0;
  EJitFoldSnapshotStats stats;
  std::map<uint64_t, std::shared_ptr<const EJitFoldSnapshot>> records;
};
}

static SnapshotStore &snapshotStore() {
  static SnapshotStore Store;
  return Store;
}

EJitFoldSnapshot::~EJitFoldSnapshot() {
  decltype(fields)().swap(fields);
  decltype(firstSite)().swap(firstSite);
  std::string().swap(source);
  if (!reservation)
    return;
  auto &S = snapshotStore();
  std::lock_guard<SnapshotLock> Lock(S.mutex);
  S.liveBytes -= reservation;
}

void EJitFoldSnapshot::finishCapture() {
  if (!reservation)
    return;
  auto &S = snapshotStore();
  std::lock_guard<SnapshotLock> Lock(S.mutex);
  if (bytes < reservation) {
    S.liveBytes -= reservation - bytes;
    reservation = bytes;
  }
}

std::string llvm::ejit::foldSnapshotSource(StringRef Bitcode) {
  const auto Digest = SHA256::hash(
      {reinterpret_cast<const uint8_t *>(Bitcode.data()), Bitcode.size()});
  return toHex(ArrayRef<uint8_t>(Digest), true);
}

void EJitFoldSnapshot::record(EJitFoldValue V) {
  // Charge container/index overhead as well as owned labels and values.
  const uint64_t Cost = 2 * sizeof(EJitFoldValue) + 128 +
      V.function.size() + V.object.size() + V.type.size() + V.value.size();
  if (V.function.size() > 512 || V.object.size() > 512 ||
      V.type.size() > 128 || V.value.size() > 256 ||
      fields.size() >= 16384 || bytes > budget || Cost > budget - bytes) {
    ++omitted;
    complete = false;
    return;
  }
  if (!V.site) {
    V.ambiguous = true;
    complete = false;
  } else {
    auto Insert = firstSite.emplace(V.site, fields.size());
    if (!Insert.second) {
      fields[Insert.first->second].ambiguous = true;
      V.ambiguous = true;
      complete = false;
    }
  }
  bytes += Cost;
  fields.push_back(std::move(V));
}

bool llvm::ejit::configureFoldSnapshots(bool Enabled, uint64_t BudgetBytes) {
  if (!BudgetBytes) BudgetBytes = DefaultFoldSnapshotBudget;
  if (BudgetBytes < 1024 || BudgetBytes > 1024ull * 1024 * 1024) return false;
  auto &S = snapshotStore();
  decltype(S.records) OldRecords;
  {
  std::lock_guard<SnapshotLock> Lock(S.mutex);
  const uint64_t Epoch = S.stats.epoch + 1;
  OldRecords.swap(S.records);
  S.stats = {};
  S.stats.epoch = Epoch;
  S.stats.enabled = Enabled;
  S.stats.budget = BudgetBytes;
  }
  return true;
}

void llvm::ejit::resetFoldSnapshots() {
  auto &S = snapshotStore();
  decltype(S.records) OldRecords;
  {
  std::lock_guard<SnapshotLock> Lock(S.mutex);
  const auto Old = S.stats;
  OldRecords.swap(S.records);
  S.stats = {};
  S.stats.epoch = Old.epoch + 1;
  S.stats.enabled = Old.enabled;
  S.stats.budget = Old.budget;
  }
}

EJitFoldSnapshotStats llvm::ejit::foldSnapshotStats() {
  auto &S = snapshotStore();
  std::lock_guard<SnapshotLock> Lock(S.mutex);
  auto Result = S.stats;
  Result.reservedBytes = S.liveBytes;
  return Result;
}

std::string llvm::ejit::foldSnapshotObject(const Value *V, unsigned Depth) {
  if (!V || Depth > 8) return "unknown";
  V = getUnderlyingObject(V);
  if (const auto *GV = dyn_cast<GlobalValue>(V))
    return "global:" + GV->getName().str();
  if (const auto *A = dyn_cast<Argument>(V))
    return "bound_ptr:arg" + std::to_string(A->getArgNo());
  if (const auto *LI = dyn_cast<LoadInst>(V))
    return foldSnapshotObject(LI->getPointerOperand(), Depth + 1) + "->pointee";
  return "unknown";
}

std::shared_ptr<EJitFoldSnapshot>
llvm::ejit::beginFoldSnapshot(Module &M, const SpecializationContext &Ctx) {
  Ctx.diagnosticSnapshotEpoch = 0;
  const auto S = foldSnapshotStats();
  const auto H = versionHashStats();
  if (!S.enabled || !H.enabled || Ctx.tier != CompileTier::PGOUse)
    return {};
#ifdef EJIT_SRE_PGO_BRANCH_AUDIT
  if (Ctx.profileAuditOnly) return {};
#endif
  Ctx.diagnosticSnapshotEpoch = S.epoch;
  uint64_t Reservation = 0;
  {
    auto &Store = snapshotStore();
    std::lock_guard<SnapshotLock> Lock(Store.mutex);
    if (Store.stats.epoch != S.epoch)
      return {};
    const uint64_t Available = Store.liveBytes < S.budget
                                  ? S.budget - Store.liveBytes : 0;
    if (Available < 1024) {
      ++Store.stats.dropped;
      return {};
    }
    Reservation = std::min<uint64_t>(8ull * 1024 * 1024, Available);
    Store.liveBytes += Reservation;
  }
  auto R = std::shared_ptr<EJitFoldSnapshot>(
      new (std::nothrow) EJitFoldSnapshot);
  if (!R) {
    auto &Store = snapshotStore();
    std::lock_guard<SnapshotLock> Lock(Store.mutex);
    Store.liveBytes -= Reservation;
    ++Store.stats.dropped;
    return {};
  }
  R->reservation = Reservation;
  R->epoch = S.epoch;
  R->hashGeneration = H.generation;
  R->ownerGeneration = Ctx.diagnosticGeneration;
  R->source = Ctx.diagnosticSource;
  R->littleEndian = M.getDataLayout().isLittleEndian();
  // Bound transient tagging work as well as retained values. LLVMContext owns
  // metadata allocation lifetime; the snapshot budget is not an LLVM heap cap.
  const uint64_t TagBudget = R->reservation / 2;
  R->budget = R->reservation - TagBudget;
  R->bytes = 512;
  if (R->budget < R->bytes) R->complete = false;
  uint64_t TagBytes = 0;
  uint64_t Site = 0;
  for (Function &F : M)
    for (BasicBlock &BB : F)
      for (Instruction &I : BB)
        if (auto *LI = dyn_cast<LoadInst>(&I)) {
          ++Site;
          std::string Object = foldSnapshotObject(LI->getPointerOperand());
          uint64_t Cost = 256 + F.getName().size() + Object.size();
          if (Cost > TagBudget - TagBytes) {
            R->complete = false;
            continue;
          }
          TagBytes += Cost;
          LI->setMetadata(FoldSnapshotSiteMD, MDNode::get(M.getContext(), {
              ConstantAsMetadata::get(ConstantInt::get(
                  Type::getInt64Ty(M.getContext()), Site)),
              MDString::get(M.getContext(), F.getName()),
              MDString::get(M.getContext(),
                            Object)}));
        }
  return R;
}

void llvm::ejit::finishFoldSnapshot(Module &M) {
  for (Function &F : M)
    for (BasicBlock &BB : F)
      for (Instruction &I : BB)
        I.setMetadata(FoldSnapshotSiteMD, nullptr);
}

void llvm::ejit::retainFoldSnapshot(
    uint64_t Sequence, std::shared_ptr<const EJitFoldSnapshot> Snapshot) {
  if (!Sequence || !Snapshot) return;
  auto &S = snapshotStore();
  std::lock_guard<SnapshotLock> Lock(S.mutex);
  if (Snapshot->epoch != S.stats.epoch) {
    ++S.stats.stale;
    return;
  }
  if (S.records.count(Sequence)) return;
  if (S.records.size() >= VersionHashCapacity ||
      Snapshot->bytes > S.stats.budget - S.stats.bytes) {
    ++S.stats.dropped;
    return;
  }
  // Direct producers (tests and external compiler integrations) also reserve
  // retained data. Pipeline snapshots already own their lifetime reservation.
  if (!Snapshot->reservation) {
    if (S.liveBytes > S.stats.budget ||
        Snapshot->bytes > S.stats.budget - S.liveBytes) {
      ++S.stats.dropped;
      return;
    }
    Snapshot->reservation = Snapshot->bytes;
    S.liveBytes += Snapshot->reservation;
  }
  S.records.emplace(Sequence, std::move(Snapshot));
  S.stats.bytes += S.records[Sequence]->bytes;
  ++S.stats.snapshots;
}

std::shared_ptr<const EJitFoldSnapshot>
llvm::ejit::getFoldSnapshot(uint64_t Sequence, uint64_t ExpectedEpoch) {
  auto &S = snapshotStore();
  std::lock_guard<SnapshotLock> Lock(S.mutex);
  if (ExpectedEpoch && ExpectedEpoch != S.stats.epoch) return {};
  auto It = S.records.find(Sequence);
  return It == S.records.end() ? nullptr : It->second;
}
