//===----------------------------------------------------------------------===//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//===----------------------------------------------------------------------===//

#include "llvm/ExecutionEngine/EJIT/EJitVersionHashes.h"
#include "llvm/ExecutionEngine/EJIT/EJitFoldSnapshot.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ExecutionEngine/EJIT/EJitAtomic.h"
#include "llvm/ExecutionEngine/EJIT/EJitDiag.h"
#include "llvm/ExecutionEngine/EJIT/EJitOrcEngine.h"
#include "llvm/ExecutionEngine/EJIT/EJitVersionCodeHash.h"
#include "llvm/ExecutionEngine/Orc/ObjectLinkingLayer.h"
#include "llvm/IR/DebugInfo.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/SHA256.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Utils/Cloning.h"
#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>
#include <new>
#include <set>
#include <vector>

using namespace llvm;
using namespace llvm::ejit;

namespace {
class HashLock {
  EJitAtomicU32 Held{0};

public:
  void lock() {
    for (;;) {
      uint32_t Expected = 0;
      if (Held.compareExchange(Expected, 1))
        return;
    }
  }
  void unlock() { Held.storeRelease(0); }
};

struct HashStore {
  struct Ticket {
    uint32_t row;
    bool ready;
  };
  HashLock mutex;
  std::unique_ptr<VersionHashRecord[]> records;
  // At most one bounded JD per reserved row; never search completed history.
  StringMap<Ticket> pending;
  VersionHashStats stats;
  uint64_t nextSequence = 1;
  uint32_t automaticOwners = 0;
  bool explicitlyArmed = false, automaticSuppressed = false;
};

class HashStream final : public raw_ostream {
  SHA256 Hasher;
  uint64_t Size = 0;
  static constexpr uint64_t Limit = 8 * 1024 * 1024;
  void write_impl(const char *Data, size_t N) override {
    if (Size <= Limit && N <= Limit - Size)
      Hasher.update(StringRef(Data, N));
    Size = std::min<uint64_t>(Limit + 1, Size + N);
  }
  uint64_t current_pos() const override { return Size; }

public:
  HashStream() : raw_ostream(true) {}
  bool valid() const { return Size <= Limit; }
  uint64_t size() const { return Size; }
  VersionDigest digest() { return Hasher.final(); }
};
} // namespace

static HashStore &store() {
  static HashStore Store;
  return Store;
}

uint64_t llvm::ejit::nextVersionCodeAttempt() {
  static EJitAtomicU64 Next{1};
  return Next.fetchAdd(1);
}

bool llvm::ejit::configureVersionHashes(bool Enable) {
  auto &S = store();
  std::lock_guard<HashLock> Guard(S.mutex);
  if (Enable && !S.records) {
    S.records.reset(new (std::nothrow) VersionHashRecord[VersionHashCapacity]);
    if (!S.records)
      return false;
  }
  S.explicitlyArmed = Enable;
  S.automaticSuppressed = !Enable;
  S.stats.enabled = Enable;
  return true;
}

bool llvm::ejit::acquireAutomaticVersionHashes() {
  auto &S = store();
  std::lock_guard<HashLock> Guard(S.mutex);
  if (!S.records) {
    S.records.reset(new (std::nothrow) VersionHashRecord[VersionHashCapacity]);
    if (!S.records)
      return false;
  }
  if (!S.automaticOwners++)
    S.automaticSuppressed = false;
  S.stats.enabled = S.explicitlyArmed || !S.automaticSuppressed;
  return true;
}

void llvm::ejit::releaseAutomaticVersionHashes() {
  auto &S = store();
  std::lock_guard<HashLock> Guard(S.mutex);
  if (S.automaticOwners)
    --S.automaticOwners;
  S.stats.enabled =
      S.explicitlyArmed || (S.automaticOwners && !S.automaticSuppressed);
}

void llvm::ejit::resetVersionHashes() {
  auto &S = store();
  std::lock_guard<HashLock> Guard(S.mutex);
  const bool Enabled = S.stats.enabled;
  const auto Generation = S.stats.generation + 1;
  S.pending.clear();
  S.stats = {};
  S.stats.enabled = Enabled;
  S.stats.generation = Generation;
  resetFoldSnapshots();
}

VersionHashStats llvm::ejit::versionHashStats() {
  auto &S = store();
  std::lock_guard<HashLock> Guard(S.mutex);
  return S.stats;
}

bool llvm::ejit::getVersionHash(uint32_t Index, VersionHashRecord &Out,
                                uint64_t ExpectedGeneration) {
  auto &S = store();
  std::lock_guard<HashLock> Guard(S.mutex);
  if (Index >= S.stats.count ||
      (ExpectedGeneration && S.stats.generation != ExpectedGeneration))
    return false;
  Out = S.records[Index];
  return true;
}

static void copyLabel(char *Dst, size_t Cap, StringRef Src, bool &Truncated) {
  const size_t N = std::min(Src.size(), Cap - 1);
  std::memcpy(Dst, Src.data(), N);
  Dst[N] = 0;
  Truncated |= N != Src.size();
}

uint64_t llvm::ejit::captureVersionIR(const Module &M,
                                      const SpecializationContext &Ctx,
                                      StringRef Dylib) {
  auto &S = store();
  uint32_t Index;
  VersionHashRecord R;
  {
    std::lock_guard<HashLock> Guard(S.mutex);
    if (!S.stats.enabled)
      return 0;
    if (S.stats.count == VersionHashCapacity) {
      ++S.stats.full;
      return 0;
    }
    Index = S.stats.count++;
    R.sequence = S.nextSequence++;
    if (!Index)
      S.stats.firstSequence = R.sequence;
    S.records[Index] = R;
    if (!Dylib.empty() && Dylib.size() < sizeof(R.dylib)) {
      auto [It, Inserted] =
          S.pending.try_emplace(Dylib, HashStore::Ticket{Index, false});
      if (!Inserted) {
        S.records[It->second.row].linkClaimed = true;
        It->second = {Index, false};
      }
    }
  }
  R.key = Ctx.cacheKey;
  R.tier = static_cast<uint32_t>(Ctx.tier);
  R.optLevel = static_cast<uint32_t>(Ctx.optLevel);
  R.ownerGeneration = Ctx.diagnosticGeneration;
  R.foldSnapshotEpoch = Ctx.foldSnapshot ? Ctx.foldSnapshot->epoch
                                       : Ctx.diagnosticSnapshotEpoch;
  copyLabel(R.source, sizeof(R.source), Ctx.diagnosticSource, R.truncated);
  copyLabel(R.name, sizeof(R.name), Ctx.fnName, R.truncated);
  copyLabel(R.dylib, sizeof(R.dylib), Dylib, R.truncated);
  R.dimCount = std::min<size_t>(4, Ctx.dimensions.size());
  R.truncated |= Ctx.dimensions.size() > 4;
  for (unsigned I = 0; I != R.dimCount; ++I) {
    R.dims[I] = Ctx.dimensions[I].cellIdx;
    if (I < Ctx.diagnosticVersions.size())
      R.versions[I] = Ctx.diagnosticVersions[I];
    copyLabel(R.periods[I], sizeof(R.periods[I]), Ctx.dimensions[I].periodName,
              R.truncated);
  }
  HashStream Raw;
  M.print(Raw, nullptr);
  R.irBytes = Raw.size();
  R.irRaw = Raw.digest();
  R.irValid = Raw.valid();
  if (R.irValid) {
    auto Canonical = CloneModule(M);
    Canonical->setModuleIdentifier("");
    Canonical->setSourceFileName("");
    StripDebugInfo(*Canonical);
    for (Function &F : *Canonical) {
      for (Argument &A : F.args())
        A.setName("");
      for (BasicBlock &BB : F) {
        BB.setName("");
        for (Instruction &I : BB) {
          I.setName("");
          I.setMetadata("ejit.mayconst.audit.site", nullptr);
        }
      }
    }
    HashStream Normalized;
    Canonical->print(Normalized, nullptr);
    R.irNormalized = Normalized.digest();
    R.irValid &= Normalized.valid();
    if (const auto *F = Canonical->getFunction(Ctx.fnName)) {
      HashStream Entry;
      F->print(Entry);
      R.irEntryNormalized = Entry.digest();
      R.irValid &= Entry.valid() && !F->isDeclaration();
    } else {
      R.irValid = false;
    }
  }
  std::lock_guard<HashLock> Guard(S.mutex);
  if (Index >= S.stats.count || S.records[Index].sequence != R.sequence) {
    ++S.stats.stale;
    return 0;
  }
  // Another capture or discard can retire this ticket while M is hashed.
  // Never resurrect it; a reset/reused row was already rejected above.
  R.linkClaimed = S.records[Index].linkClaimed;
  auto It = S.pending.find(Dylib);
  if (It != S.pending.end() && It->second.row == Index) {
    if (R.truncated)
      S.pending.erase(It);
    else
      It->second.ready = true;
  }
  S.records[Index] = R;
  if (Ctx.foldSnapshot &&
      Ctx.foldSnapshot->hashGeneration == S.stats.generation)
    retainFoldSnapshot(R.sequence, Ctx.foldSnapshot);
  return R.sequence;
}

bool llvm::ejit::findVersionHash(StringRef Dylib, VersionHashRecord &Out) {
  auto &S = store();
  std::lock_guard<HashLock> Guard(S.mutex);
  auto It = S.pending.find(Dylib);
  if (It == S.pending.end() || !It->second.ready)
    return false;
  auto &R = S.records[It->second.row];
  S.pending.erase(It);
  if (R.stage != VersionHashStage::IR || R.linkClaimed)
    return false;
  R.linkClaimed = true;
  Out = R;
  return true;
}

void llvm::ejit::discardPendingVersionIR(StringRef Dylib) {
  auto &S = store();
  std::lock_guard<HashLock> Guard(S.mutex);
  auto It = S.pending.find(Dylib);
  if (It != S.pending.end()) {
    S.records[It->second.row].linkClaimed = true;
    S.pending.erase(It);
  }
}

static uint64_t nextSuccessfulVersionSequence() {
  static EJitAtomicU64 Next{1};
  return Next.fetchAdd(1);
}

void llvm::ejit::completeVersionHash(uint64_t Sequence,
                                     const VersionMachineHashes &Code,
                                     VersionHashStage Stage) {
  if (!Sequence)
    return;
  auto &S = store();
  std::lock_guard<HashLock> Guard(S.mutex);
  // Records are append-only and sequences survive reset.
  if (S.stats.count) {
    const uint64_t First = S.records[0].sequence;
    const uint64_t Offset = Sequence - First;
    if (Sequence >= First && Offset < S.stats.count &&
        S.records[Offset].sequence == Sequence) {
      auto &R = S.records[Offset];
      R.machine = Code;
      if (!R.successSequence && Code.valid && Code.entryAddress &&
          (Stage == VersionHashStage::Linked || Stage == VersionHashStage::Reused)) {
        R.successSequence = nextSuccessfulVersionSequence();
      }
      S.stats.failed += Stage == VersionHashStage::Failed &&
                        R.stage != VersionHashStage::Failed;
      R.stage = Stage;
      return;
    }
  }
  ++S.stats.stale;
}

void llvm::ejit::failPendingVersionIR(StringRef Dylib) {
  VersionHashRecord R;
  if (!findVersionHash(Dylib, R))
    return;
  VersionMachineHashes Failed;
  Failed.rawStatus = Failed.execStatus = Failed.normStatus =
      unsigned(VersionHashStatus::LinkFailed);
  completeVersionHash(R.sequence, Failed, VersionHashStage::Failed);
}

static std::string hexDigest(const VersionDigest &D) {
  static const char Hex[] = "0123456789abcdef";
  std::string Out(64, '0');
  for (unsigned I = 0; I != 32; ++I) {
    Out[I * 2] = Hex[D[I] >> 4];
    Out[I * 2 + 1] = Hex[D[I] & 15];
  }
  return Out;
}

void llvm::ejit::completeVersionHashReuse(uint64_t Sequence,
                                          uint64_t SourceSequence,
                                          const void *PhysicalFunction) {
  if (!Sequence)
    return;
  auto &S = store();
  std::lock_guard<HashLock> Guard(S.mutex);
  const uint64_t First = S.stats.firstSequence;
  if (!S.stats.count || Sequence < First || Sequence - First >= S.stats.count) {
    ++S.stats.stale;
    return;
  }
  auto &Member = S.records[Sequence - First];
  Member.reusedFrom = SourceSequence;
  Member.stage = VersionHashStage::Unavailable;
  if (SourceSequence < First || SourceSequence - First >= S.stats.count)
    return;
  const auto &Source = S.records[SourceSequence - First];
  if (Source.stage != VersionHashStage::Linked || !Source.machine.valid ||
      Source.machine.entryAddress !=
          reinterpret_cast<uintptr_t>(PhysicalFunction) ||
      Source.tier != Member.tier || StringRef(Source.name) != Member.name)
    return;
  Member.machine = Source.machine;
  Member.stage = VersionHashStage::Reused;
  if (!Member.successSequence)
    Member.successSequence = nextSuccessfulVersionSequence();
}

void llvm::ejit::printVersionHashes(const char *Name, uint32_t Start,
                                    uint32_t Limit) {
  const auto S = versionHashStats();
  EJIT_DIAG_RAW(
      "[VERSION_HASH] capture=%llu enabled=%u records=%u/%u full=%llu "
      "stale=%llu "
      "failed=%llu storage_bytes=%llu start=%u limit=%u (0=all) "
      "worker-local; linked != published",
      (unsigned long long)S.generation, unsigned(S.enabled), S.count,
      S.capacity, (unsigned long long)S.full, (unsigned long long)S.stale,
      (unsigned long long)S.failed,
      (unsigned long long)(sizeof(VersionHashRecord) * S.capacity), Start, Limit);
  ejitDiagPrintThrottle();
  Limit = Limit ? Limit : S.count;
  uint32_t Printed = 0, Next = Start;
  for (; Next < S.count && Printed < Limit; ++Next) {
    VersionHashRecord R;
    if (!getVersionHash(Next, R, S.generation)) {
      EJIT_DIAG_RAW("[VERSION_HASH] reset during page; restart at row 0");
      return;
    }
    if (Name && *Name && StringRef(Name) != "*" && Name != StringRef(R.name))
      continue;
    ++Printed;
    EJIT_DIAG_RAW(
        "[VERSION_HASH] row=%u seq=%llu entry=%s key=0x%016llx "
        "tier=%u opt=%u stage=%u reused_from=%llu truncated=%u ir_ok=%u "
        "code_ok=%u norm_ok=%u",
        Next, (unsigned long long)R.sequence, R.name, (unsigned long long)R.key,
        R.tier, R.optLevel, unsigned(R.stage), (unsigned long long)R.reusedFrom,
        unsigned(R.truncated), unsigned(R.irValid), unsigned(R.machine.valid),
        unsigned(R.machine.normalizedValid));
    ejitDiagPrintThrottle();
    for (unsigned I = 0; I != R.dimCount; ++I) {
      EJIT_DIAG_RAW("[VERSION_HASH] seq=%llu dim=%s value=%u",
                    (unsigned long long)R.sequence, R.periods[I], R.dims[I]);
      ejitDiagPrintThrottle();
    }
    EJIT_DIAG_RAW("[VERSION_HASH] seq=%llu ir_raw=%s ir_norm=%s ir_bytes=%llu",
                  (unsigned long long)R.sequence, hexDigest(R.irRaw).c_str(),
                  hexDigest(R.irNormalized).c_str(),
                  (unsigned long long)R.irBytes);
    ejitDiagPrintThrottle();
    EJIT_DIAG_RAW("[VERSION_HASH] seq=%llu ir_entry_norm=%s",
                  (unsigned long long)R.sequence,
                  hexDigest(R.irEntryNormalized).c_str());
    ejitDiagPrintThrottle();
    EJIT_DIAG_RAW(
        "[VERSION_HASH] seq=%llu entry_raw=%s addr=0x%llx entry_bytes=%llu",
        (unsigned long long)R.sequence, hexDigest(R.machine.entryRaw).c_str(),
        (unsigned long long)R.machine.entryAddress,
        (unsigned long long)R.machine.entryBytes);
    ejitDiagPrintThrottle();
    EJIT_DIAG_RAW(
        "[VERSION_HASH] seq=%llu exec_raw=%s entry_norm=%s exec_bytes=%llu",
        (unsigned long long)R.sequence, hexDigest(R.machine.codeRaw).c_str(),
        hexDigest(R.machine.normalized).c_str(),
        (unsigned long long)R.machine.codeBytes);
    ejitDiagPrintThrottle();
    EJIT_DIAG_RAW(
        "[VERSION_HASH] seq=%llu stubs=%u got=%u relocs=%u "
        "raw_status=%s exec_status=%s norm_status=%s edge=%u offset=%lld",
        (unsigned long long)R.sequence, R.machine.stubBlocks,
        R.machine.gotBlocks, R.machine.relocations,
        versionHashStatusName(VersionHashStatus(R.machine.rawStatus)),
        versionHashStatusName(VersionHashStatus(R.machine.execStatus)),
        versionHashStatusName(VersionHashStatus(R.machine.normStatus)),
        R.machine.edgeKind, (long long)R.machine.edgeOffset);
    ejitDiagPrintThrottle();
  }
  if (versionHashStats().generation != S.generation) {
    EJIT_DIAG_RAW("[VERSION_HASH] reset during page; restart at row 0");
    return;
  }
  EJIT_DIAG_RAW("[VERSION_HASH] capture=%llu printed=%u next=%u done=%u "
                "(continue only within same capture; call on compiler core)",
                (unsigned long long)S.generation, Printed, Next,
                unsigned(Next >= S.count));
}

void llvm::ejit::printVersionHashSummary(const char *Name) {
  struct Summary {
    unsigned records = 0, complete = 0;
    std::set<VersionDigest> ir, code;
    std::map<VersionDigest, std::set<VersionDigest>> byIR, byEntry;
  };
  struct BodyVersion {
    VersionDigest code;
    uint32_t optLevel;
    bool comparable;
  };
  using Member =
      std::pair<uint64_t, std::vector<std::pair<std::string, uint8_t>>>;
  struct FunctionBodies {
    std::map<Member, BodyVersion> latest;
    bool ambiguousIdentity = false;
  };
  std::map<std::string, FunctionBodies> Bodies;
  std::map<std::pair<std::string, uint32_t>, Summary> Groups;
  const auto S = versionHashStats();
  unsigned Unnamed = 0, Truncated = 0;
  for (unsigned I = 0; I != S.count; ++I) {
    VersionHashRecord R;
    if (!getVersionHash(I, R, S.generation) ||
        R.sequence != S.firstSequence + I) {
      EJIT_DIAG_RAW("[VERSION_HASH_SUMMARY] reset during snapshot; rerun");
      return;
    }
    // An unidentified reservation may be a retry of any selected member.
    Unnamed += !*R.name;
    if (Name && *Name && StringRef(Name) != "*" && Name != StringRef(R.name))
      continue;
    auto &G = Groups[{R.name, R.tier}];
    ++G.records;
    const bool Comparable =
        R.irValid && !R.truncated && R.machine.valid &&
        R.machine.normalizedValid &&
        (R.stage == VersionHashStage::Linked ||
         R.stage == VersionHashStage::Reused);
    Truncated += R.truncated;
    if (*R.name) {
      auto &Body = Bodies[R.name];
      if (R.tier == static_cast<uint32_t>(CompileTier::PGOUse)) {
        bool IdentityMayBeTruncated =
            StringRef(R.name).size() == sizeof(R.name) - 1 || R.dimCount == 4;
        Member Key{R.key, {}};
        for (unsigned D = 0; D != R.dimCount; ++D) {
          IdentityMayBeTruncated |=
              StringRef(R.periods[D]).size() == sizeof(R.periods[D]) - 1;
          Key.second.emplace_back(R.periods[D], R.dims[D]);
        }
        Body.ambiguousIdentity |= R.truncated && IdentityMayBeTruncated;
        // A retry is not another member. Keep its newest failure/pending state
        // too, rather than silently falling back to an older successful link.
        Body.latest[std::move(Key)] =
            {R.machine.normalized, R.optLevel, Comparable};
      }
    }
    if (!Comparable)
      continue;
    ++G.complete;
    G.ir.insert(R.irNormalized);
    G.code.insert(R.machine.normalized);
    G.byIR[R.irNormalized].insert(R.machine.normalized);
    G.byEntry[R.irEntryNormalized].insert(R.machine.normalized);
  }
  if (versionHashStats().generation != S.generation) {
    EJIT_DIAG_RAW("[VERSION_HASH_SUMMARY] reset during snapshot; rerun");
    return;
  }
  unsigned AllEqual = 0, PartialEqual = 0, Different = 0, Single = 0, Unknown = 0;
  std::vector<std::pair<std::string, unsigned>> AllEqualEntries;
  for (const auto &Entry : Bodies) {
    const auto &Body = Entry.second;
    bool Incomplete = Unnamed || Body.ambiguousIdentity || Body.latest.empty();
    std::set<VersionDigest> Code;
    std::set<uint32_t> OptLevels;
    for (const auto &Version : Body.latest) {
      Incomplete |= !Version.second.comparable;
      Code.insert(Version.second.code);
      OptLevels.insert(Version.second.optLevel);
    }
    if (Incomplete || OptLevels.size() != 1)
      ++Unknown;
    else if (Body.latest.size() == 1)
      ++Single;
    else if (Code.size() == 1) {
      ++AllEqual;
      AllEqualEntries.emplace_back(Entry.first, unsigned(Body.latest.size()));
    } else if (Code.size() < Body.latest.size())
      ++PartialEqual;
    else
      ++Different;
  }
  EJIT_DIAG_RAW(
      "[VERSION_HASH_OVERVIEW] T2 functions=%u body_candidates=%u/%u "
      "all_equal=%u partial_equal=%u different=%u single=%u unknown=%u",
      unsigned(Bodies.size()), AllEqual + PartialEqual, unsigned(Bodies.size()),
      AllEqual, PartialEqual, Different, Single, Unknown);
  ejitDiagPrintThrottle();
  EJIT_DIAG_RAW(
      "[VERSION_HASH_OVERVIEW] basis=normalized_entry_code "
      "scope=latest_captured_T2_per_member unnamed_records=%u truncated_records=%u "
      "observed-only; candidates != actual reuse",
      Unnamed, Truncated);
  ejitDiagPrintThrottle();
  EJIT_DIAG_RAW("[VERSION_HASH_ALL_EQUAL] functions=%u evidence=body-match-only",
                AllEqual);
  ejitDiagPrintThrottle();
  for (const auto &Entry : AllEqualEntries) {
    EJIT_DIAG_RAW("[VERSION_HASH_ALL_EQUAL] entry=%s t2_members=%u body_groups=1",
                  Entry.first.c_str(), Entry.second);
    ejitDiagPrintThrottle();
  }
  EJIT_DIAG_RAW(
      "[VERSION_HASH_SUMMARY] capture=%llu records=%u/%u full=%llu groups=%u "
      "comparison=diagnostic-only not semantic equivalence",
      (unsigned long long)S.generation, S.count, S.capacity,
      (unsigned long long)S.full, unsigned(Groups.size()));
  ejitDiagPrintThrottle();
  for (const auto &Item : Groups) {
    const auto &G = Item.second;
    unsigned DifferentCode = 0, DifferentEntryCode = 0;
    for (const auto &IR : G.byIR)
      DifferentCode += IR.second.size() > 1;
    for (const auto &IR : G.byEntry)
      DifferentEntryCode += IR.second.size() > 1;
    EJIT_DIAG_RAW(
        "[VERSION_HASH_SUMMARY] entry=%s tier=%u records=%u comparable=%u "
        "unknown=%u module_ir_groups=%u entry_code_groups=%u "
        "same_module_ir_multi_code=%u same_entry_body_multi_code=%u",
        Item.first.first.c_str(), Item.first.second, G.records, G.complete,
        G.records - G.complete, unsigned(G.ir.size()), unsigned(G.code.size()),
        DifferentCode, DifferentEntryCode);
    ejitDiagPrintThrottle();
  }
}

void llvm::ejit::addVersionHashPlugin(orc::ObjectLinkingLayer &Layer) {
  Layer.addPlugin(createVersionCodeHashPlugin(
      [](StringRef JD) -> std::optional<VersionCodeHashRequest> {
        VersionHashRecord R;
        if (!findVersionHash(JD, R))
          return std::nullopt;
        return VersionCodeHashRequest{R.sequence, R.name};
      },
      [](uint64_t Sequence, VersionCodeHash Result) {
        VersionMachineHashes R;
        R.entryRaw = Result.Raw;
        R.codeRaw = Result.ExecRaw;
        R.normalized = Result.Normalized;
        R.entryAddress = Result.EntryAddress;
        R.entryBytes = Result.EntryBytes;
        R.codeBytes = Result.ExecBytes;
        R.stubBytes = Result.StubBytes;
        R.gotBytes = Result.GOTBytes;
        R.stubBlocks = Result.StubBlocks;
        R.gotBlocks = Result.GOTBlocks;
        R.relocations = Result.EntryRelocations;
        R.rawStatus = unsigned(Result.RawStatus);
        R.execStatus = unsigned(Result.ExecStatus);
        R.normStatus = unsigned(Result.NormalizedStatus);
        R.edgeKind = Result.EdgeKind;
        R.edgeOffset = Result.EdgeOffset;
        R.entryPresent = Result.RawStatus == VersionHashStatus::Ok;
        R.valid = R.entryPresent && Result.ExecStatus == VersionHashStatus::Ok;
        R.normalizedValid = Result.NormalizedStatus == VersionHashStatus::Ok;
        const auto Stage = Result.Stage == VersionCodeHashStage::LinkedImage
                               ? VersionHashStage::Linked
                           : Result.Stage == VersionCodeHashStage::LinkFailed
                               ? VersionHashStage::Failed
                               : VersionHashStage::Unavailable;
        completeVersionHash(Sequence, R, Stage);
      }));
}
