//===----------------------------------------------------------------------===//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//===----------------------------------------------------------------------===//

#include "llvm/ExecutionEngine/EJIT/EJitDiag.h"
#include "llvm/ExecutionEngine/EJIT/EJitFoldSnapshot.h"
#include "llvm/ExecutionEngine/EJIT/EJitVersionHashes.h"
#include "llvm/Support/raw_ostream.h"
#include <algorithm>
#include <map>
#include <set>
#include <tuple>

using namespace llvm;
using namespace llvm::ejit;

namespace {
std::string number(uint64_t N) { return std::to_string(N); }
std::string quote(StringRef S) {
  std::string Text;
  raw_string_ostream OS(Text);
  OS << '"';
  OS.write_escaped(S);
  OS << '"';
  return Text;
}

bool successful(const VersionHashRecord &R) {
  return (R.stage == VersionHashStage::Linked ||
          R.stage == VersionHashStage::Reused) &&
         R.machine.valid && R.machine.entryAddress;
}
bool knownScope(const VersionHashRecord &R) {
  return !R.truncated && R.name[0] && R.source[0] && R.ownerGeneration;
}
uint64_t root(const VersionHashRecord &R) {
  if (!successful(R))
    return 0;
  return R.stage == VersionHashStage::Linked ? R.sequence : R.reusedFrom;
}
bool bodyEqual(const VersionHashRecord &A, const VersionHashRecord &B) {
  return successful(A) && successful(B) && A.machine.normalizedValid &&
         B.machine.normalizedValid &&
         A.machine.normalized == B.machine.normalized;
}

using Periods = std::vector<std::pair<std::string, uint32_t>>;
using Scope =
    std::tuple<std::string, std::string, uint32_t, Periods, uint32_t, uint64_t>;
using Member = std::pair<uint64_t, std::vector<uint8_t>>;
Scope scope(const VersionHashRecord &R) {
  Periods P;
  for (unsigned I = 0; I < R.dimCount && I < 4; ++I)
    P.emplace_back(R.periods[I], R.versions[I]);
  // Truncated labels cannot safely identify a shared comparison scope.
  return {R.name, R.source,   R.ownerGeneration,
          P,      R.optLevel, R.truncated ? R.sequence : 0};
}
Member member(const VersionHashRecord &R) {
  return {R.key, std::vector<uint8_t>(
                     R.dims, R.dims + std::min<unsigned>(R.dimCount, 4))};
}
std::string identity(const VersionHashRecord &R) {
  std::string S =
      "seq=" + number(R.sequence) + " key=" + number(R.key) + " dims=[";
  for (unsigned I = 0; I < R.dimCount && I < 4; ++I) {
    if (I)
      S += ",";
    S += quote(R.periods[I]) + ":" + number(R.dims[I]) + "@" +
         number(R.versions[I]);
  }
  return S + "]";
}
struct Row {
  uint32_t index;
  VersionHashRecord record;
  std::shared_ptr<const EJitFoldSnapshot> snapshot;
};
struct Group {
  size_t base = SIZE_MAX;
  std::map<Member, size_t> latest;
};

// Both stores return copies/immutable ownership; no store lock spans printing.
struct View {
  VersionHashStats hashes = versionHashStats();
  EJitFoldSnapshotStats folds = foldSnapshotStats();
  std::vector<Row> rows;
  std::map<Scope, Group> groups;
  uint32_t oldEpochRows = 0, noEpochRows = 0;
  bool aborted = false;

  bool coherent() {
    if (aborted)
      return false;
    if (hashes.generation == versionHashStats().generation &&
        folds.epoch == foldSnapshotStats().epoch)
      return true;
    aborted = true;
    EJIT_DIAG_RAW("[FOLD_SNAPSHOT] RESET_ABORT restart at row 0");
    ejitDiagPrintThrottle();
    return false;
  }
  bool line(const std::string &S) {
    if (!coherent())
      return false;
    EJIT_DIAG_RAW("[FOLD_SNAPSHOT] %s", S.c_str());
    ejitDiagPrintThrottle();
    return true;
  }
  bool load(const char *Name) {
    for (uint32_t I = 0; I < hashes.count; ++I) {
      VersionHashRecord R;
      if (!getVersionHash(I, R, hashes.generation)) {
        if (coherent()) {
          line("INCOMPLETE record unavailable; restart at row 0");
          aborted = true;
        }
        return false;
      }
      if (R.tier != 2 || (Name && *Name && StringRef(Name) != "*" &&
                          StringRef(Name) != R.name))
        continue;
      if (!R.foldSnapshotEpoch) {
        ++noEpochRows;
        continue;
      }
      if (R.foldSnapshotEpoch != folds.epoch) {
        ++oldEpochRows;
        continue;
      }
      auto S = getFoldSnapshot(R.sequence, folds.epoch);
      if (S &&
          (S->epoch != folds.epoch || S->hashGeneration != hashes.generation ||
           S->ownerGeneration != R.ownerGeneration || S->source != R.source))
        S.reset();
      size_t N = rows.size();
      rows.push_back({I, R, std::move(S)});
      auto &G = groups[scope(R)];
      if (knownScope(R) && successful(R) && R.successSequence &&
          (G.base == SIZE_MAX ||
           R.successSequence < rows[G.base].record.successSequence))
        G.base = N;
      auto It = G.latest.find(member(R));
      if (It == G.latest.end() || rows[It->second].record.sequence < R.sequence)
        G.latest[member(R)] = N;
    }
    return coherent();
  }
  bool header(StringRef Mode, uint32_t Start = 0, uint32_t Limit = 0) {
    return line(
        "view=" + Mode.str() + " hash_generation=" + number(hashes.generation) +
        " epoch=" + number(folds.epoch) + " start=" + number(Start) +
        " limit=" + number(Limit) + " enabled=" + number(folds.enabled) +
        " budget=" + number(folds.budget) + " bytes=" + number(folds.bytes) +
        " reserved_bytes=" + number(folds.reservedBytes) +
        " snapshots=" + number(folds.snapshots) +
        " dropped=" + number(folds.dropped) + " stale=" + number(folds.stale) +
        " unavailable_epoch_rows=" + number(oldEpochRows + noEpochRows) +
        " old_epoch_rows=" + number(oldEpochRows) +
        " no_epoch_rows=" + number(noEpochRows) +
        " (epoch-unavailable rows excluded from comparisons and BASE)" +
        " T2-only; linked != published; observations are not causes");
  }
};

bool printSharedFunction(View &V, StringRef Name) {
  const std::string Label = "FULLY_SHARED_FUNCTION entry=";
  auto Quoted = quote(Name);
  // Include the diagnostic prefix and newline in the serial-line budget.
  constexpr size_t PrefixBytes = sizeof("[FOLD_SNAPSHOT] ") - 1;
  if (PrefixBytes + Label.size() + Quoted.size() + 1 <= 512)
    return V.line(Label + Quoted);
  // Escaped names can exceed the budget even though the raw name is bounded.
  // Keep every byte, with explicit continuation lines for this uncommon case.
  bool First = true;
  while (!Name.empty()) {
    auto Part = Name.take_front(96);
    Name = Name.drop_front(Part.size());
    if (!V.line(std::string(First ? "FULLY_SHARED_FUNCTION entry="
                                  : "FULLY_SHARED_FUNCTION_CONT entry=") +
                quote(Part) + " continued=" + number(!Name.empty())))
      return false;
    First = false;
  }
  return true;
}

std::string field(const EJitFoldValue &F) {
  return "site=" + number(F.site) + " function=" + quote(F.function) +
         " object=" + quote(F.object) +
         " offset=" + (F.offsetKnown ? number(F.offset) : "unknown") +
         " type=" + quote(F.type) + " value=" + quote(F.value) +
         " ambiguous=" + number(F.ambiguous);
}
bool snapshotComplete(const EJitFoldSnapshot &S) {
  return S.complete && !S.omitted &&
         std::none_of(S.fields.begin(), S.fields.end(),
                      [](const EJitFoldValue &F) { return F.ambiguous; });
}
bool snapshotStatus(View &V, StringRef Label,
                    const std::shared_ptr<const EJitFoldSnapshot> &S) {
  if (!S)
    return V.line(Label.str() + " SNAPSHOT_UNAVAILABLE incomplete");
  return V.line(Label.str() + " complete=" + number(snapshotComplete(*S)) +
                " omitted=" + number(S->omitted) +
                " fields=" + number(S->fields.size()) +
                (S->fields.empty() ? " NO_RECORDS_CAPTURED unavailable" : ""));
}

using FieldKey = std::tuple<uint64_t, std::string, std::string, std::string>;
FieldKey fieldKey(const EJitFoldValue &F) {
  return {F.site, F.function, F.object, F.type};
}

void differences(View &V, const Row &B, const Row &M) {
  const auto &BR = B.record;
  const auto &MR = M.record;
  std::string Reason = "unknown";
  if (bodyEqual(BR, MR))
    Reason = "normalized_code_equal";
  else if (successful(BR) && successful(MR) && BR.irValid && MR.irValid &&
           BR.irNormalized != MR.irNormalized)
    Reason = "final_ir_diff";
  else if (successful(BR) && successful(MR) && BR.machine.normalizedValid &&
           MR.machine.normalizedValid)
    Reason = "binding/code_difference";
  if (!V.line("MEMBER row=" + number(M.index) + " entry=" + quote(MR.name) +
              " " + identity(MR) + " root=" + number(root(MR)) +
              " source=" + quote(MR.source) +
              " owner_generation=" + number(MR.ownerGeneration) +
              " opt=" + number(MR.optLevel) + " observed_reason=" + Reason) ||
      !V.line("BASE " + identity(BR) + " root=" + number(root(BR))) ||
      !snapshotStatus(V, "BASE", B.snapshot) ||
      !snapshotStatus(V, "MEMBER", M.snapshot))
    return;
  if (bodyEqual(BR, MR) && root(BR) && root(MR))
    if (!V.line("BODY_EQUAL_INDEPENDENT"))
      return;
  if (!B.snapshot || !M.snapshot)
    return;
  const auto &BF = B.snapshot->fields;
  const auto &MF = M.snapshot->fields;
  bool Complete = snapshotComplete(*B.snapshot) &&
                  snapshotComplete(*M.snapshot) && !BF.empty() && !MF.empty();
  bool Equal = true;
  std::map<FieldKey, std::pair<std::vector<size_t>, std::vector<size_t>>> Sites;
  for (size_t I = 0; I < BF.size(); ++I)
    Sites[fieldKey(BF[I])].first.push_back(I);
  for (size_t I = 0; I < MF.size(); ++I)
    Sites[fieldKey(MF[I])].second.push_back(I);
  for (const auto &Site : Sites) {
    auto Left = Site.second.first;
    auto Right = Site.second.second;
    auto Pair = [&](size_t BI, size_t MI) {
      const auto &A = BF[BI];
      const auto &C = MF[MI];
      if (A.offsetKnown != C.offsetKnown ||
          (A.offsetKnown && A.offset != C.offset))
        if (!V.line("ADDRESS_DIFFERENCE BASE " + field(A)) ||
            !V.line("ADDRESS_DIFFERENCE MEMBER " + field(C)))
          return false;
      if (A.ambiguous || C.ambiguous) {
        Complete = false;
        if (!V.line("AMBIGUOUS_RECORD BASE " + field(A)) ||
            !V.line("AMBIGUOUS_RECORD MEMBER " + field(C)))
          return false;
      }
      if (A.value != C.value) {
        Equal = false;
        return V.line("FIELD_DIFFERENCE BASE " + field(A)) &&
               V.line("FIELD_DIFFERENCE MEMBER " + field(C));
      }
      return true;
    };
    // Prefer unique exact offsets, then a single residual site pair. Never
    // pair repeated/unknown-offset records by their encounter order.
    for (auto BI = Left.begin(); BI != Left.end();) {
      const auto &A = BF[*BI];
      auto Matches = [&](size_t MI) {
        return A.offsetKnown && MF[MI].offsetKnown && A.offset == MF[MI].offset;
      };
      unsigned BC = std::count_if(Left.begin(), Left.end(), [&](size_t I) {
        return BF[I].offsetKnown && A.offsetKnown && BF[I].offset == A.offset;
      });
      if (BC == 1 && std::count_if(Right.begin(), Right.end(), Matches) == 1) {
        auto MI = std::find_if(Right.begin(), Right.end(), Matches);
        if (!Pair(*BI, *MI))
          return;
        Right.erase(MI);
        BI = Left.erase(BI);
      } else
        ++BI;
    }
    if (Left.size() == 1 && Right.size() == 1) {
      if (!Pair(Left.front(), Right.front()))
        return;
      Left.clear();
      Right.clear();
    }
    bool Ambiguous = !Left.empty() && !Right.empty();
    if (Ambiguous) {
      Complete = false;
      if (!V.line("AMBIGUOUS_PAIRING incomplete"))
        return;
    }
    for (size_t I : Left) {
      Equal = false;
      if (!V.line(std::string(Ambiguous ? "BASE_UNPAIRED_RECORD "
                                        : "BASE_ONLY_RECORD ") +
                  field(BF[I])))
        return;
    }
    for (size_t I : Right) {
      Equal = false;
      if (!V.line(std::string(Ambiguous ? "MEMBER_UNPAIRED_RECORD "
                                        : "MEMBER_ONLY_RECORD ") +
                  field(MF[I])))
        return;
    }
  }
  if (!Complete)
    V.line(
        "FOLDED_COMPARISON_INCOMPLETE missing/ambiguous/omitted is not equal");
  else if (Equal &&
           (Reason == "final_ir_diff" || Reason == "binding/code_difference"))
    V.line("FOLDED_VALUES_EQUAL_CODE_DIFF");
  else if (Equal)
    V.line("FOLDED_VALUES_EQUAL observed records only");
}
} // namespace

void llvm::ejit::printFoldSnapshotSummary(const char *Name) {
  View V;
  if (!V.load(Name))
    return;
  uint64_t Complete = 0, Shared = 0, Unknown = 0, Single = 0, Body = 0;
  uint64_t UnknownIdentity = 0;
  struct FunctionSummary {
    bool multi = false, single = false, known = true;
    bool allShared = true, anyShared = false, allBodyEqual = true;
  };
  std::map<std::string, FunctionSummary> Functions;
  std::vector<std::string> Details;
  for (const auto &Item : V.groups) {
    const auto &G = Item.second;
    const auto &First = V.rows[G.latest.begin()->second].record;
    auto &Function = Functions[First.name];
    if (!knownScope(First)) {
      ++UnknownIdentity;
      Details.push_back("UNKNOWN_SCOPE_IDENTITY entry=" + quote(First.name) +
                        " source=" + quote(First.source) +
                        " owner_generation=" + number(First.ownerGeneration) +
                        " members=" + number(G.latest.size()) +
                        " comparison=unknown");
    }
    if (G.latest.size() < 2) {
      ++Single;
      Function.single = true;
      continue;
    }
    Function.multi = true;
    bool Known = knownScope(First), Same = true, SameBody = true;
    uint64_t Root = root(First);
    std::set<uint64_t> Roots;
    bool DuplicateRoot = false;
    for (const auto &M : G.latest) {
      const auto &R = V.rows[M.second].record;
      Known &= knownScope(R) && root(R) != 0;
      Same &= Root == root(R);
      SameBody &= bodyEqual(First, R);
      if (root(R) && !Roots.insert(root(R)).second)
        DuplicateRoot = true;
    }
    Function.known &= Known;
    Function.allShared &= Same;
    Function.anyShared |= DuplicateRoot;
    Function.allBodyEqual &= SameBody;
    if (!Known) {
      ++Unknown;
      continue;
    }
    ++Complete;
    Body += SameBody;
    Shared += Same;
    Details.push_back(std::string(Same ? "FULLY_PHYSICALLY_SHARED"
                                       : "NOT_FULLY_PHYSICALLY_SHARED") +
                      " entry=" + quote(First.name) +
                      " source=" + quote(First.source) +
                      " owner_generation=" + number(First.ownerGeneration) +
                      " opt=" + number(First.optLevel) + " " + identity(First) +
                      " members=" + number(G.latest.size()) +
                      " root=" + (Same ? number(Root) : "multiple") +
                      " body_equal_candidate=" + number(SameBody));
  }
  uint64_t ComparableFunctions = 0, SharedFunctions = 0, PartialFunctions = 0;
  uint64_t IndependentFunctions = 0, UnknownFunctions = 0, SingleFunctions = 0;
  uint64_t BodyFunctions = 0;
  std::vector<std::string> SharedNames;
  // Only compare roots inside each scope. Function coverage requires every
  // current-epoch scope to be complete and multiversion, even across
  // generations.
  for (const auto &Item : Functions) {
    const auto &F = Item.second;
    if (!F.multi) {
      ++SingleFunctions;
      continue;
    }
    if (F.single || !F.known) {
      ++UnknownFunctions;
      continue;
    }
    ++ComparableFunctions;
    BodyFunctions += F.allBodyEqual;
    if (F.allShared) {
      ++SharedFunctions;
      SharedNames.push_back(Item.first);
    } else if (F.anyShared)
      ++PartialFunctions;
    else
      ++IndependentFunctions;
  }
  if (!V.line(
          "OVERVIEW functions_seen=" + number(Functions.size()) +
          " comparable_multiversion_functions=" + number(ComparableFunctions) +
          " fully_physically_shared_functions=" + number(SharedFunctions) +
          " partial_physically_shared_functions=" + number(PartialFunctions) +
          " independent_functions=" + number(IndependentFunctions) +
          " unknown_functions=" + number(UnknownFunctions) +
          " single_only_functions=" + number(SingleFunctions) +
          " physical_function_rate=" + number(SharedFunctions) + "/" +
          number(ComparableFunctions) +
          (ComparableFunctions ? "" : " unavailable") +
          " normalized_body_equal_candidate_functions=" +
          number(BodyFunctions) + " observed_T2_only=1"))
    return;
  for (const auto &SharedName : SharedNames)
    if (!printSharedFunction(V, SharedName))
      return;
  if (!V.header("summary"))
    return;
  for (const auto &Detail : Details)
    if (!V.line(Detail))
      return;
  V.line("summary entries=" + number(Functions.size()) +
         " scopes=" + number(V.groups.size()) +
         " completed_comparable_multiversion_scopes=" + number(Complete) +
         " fully_physically_shared_scopes=" + number(Shared) +
         " physical_scope_rate=" + number(Shared) + "/" + number(Complete) +
         (Complete ? "" : " unavailable") +
         " normalized_body_equal_candidate_scopes=" + number(Body) +
         " unknown_multiversion_scopes=" + number(Unknown) +
         " unknown_identity_scopes=" + number(UnknownIdentity) +
         " single_member_scopes=" + number(Single) +
         " (scope rate, not function rate)");
}

void llvm::ejit::printFoldSnapshotDifferences(const char *Name, uint32_t Start,
                                              uint32_t Limit) {
  View V;
  if (!V.load(Name) || !V.header("differences", Start, Limit))
    return;
  uint32_t Printed = 0, Next = Start;
  for (size_t I = 0; I < V.rows.size(); ++I) {
    const auto &M = V.rows[I];
    if (M.index < Start)
      continue;
    const auto &G = V.groups.find(scope(M.record))->second;
    if (G.latest.find(member(M.record))->second != I)
      continue;
    if (G.base != SIZE_MAX && root(M.record) &&
        root(M.record) == root(V.rows[G.base].record))
      continue;
    if (Limit && Printed == Limit)
      break;
    ++Printed;
    Next = M.index + 1;
    if (G.base == SIZE_MAX) {
      if (!V.line("MEMBER row=" + number(M.index) +
                  " entry=" + quote(M.record.name) + " " + identity(M.record) +
                  " BASE_UNAVAILABLE unknown" +
                  (knownScope(M.record) ? "" : " UNKNOWN_SCOPE_IDENTITY")))
        return;
    } else
      differences(V, V.rows[G.base], M);
    if (V.aborted)
      return;
  }
  if (!Limit || Printed < Limit)
    Next = std::max(Start, V.hashes.count);
  V.line("page matched_versions=" + number(Printed) + " next=" + number(Next));
}

void llvm::ejit::printFoldSnapshotValues(const char *Name, uint32_t Start,
                                         uint32_t Limit) {
  View V;
  if (!V.load(Name) || !V.header("values", Start, Limit))
    return;
  uint32_t Printed = 0, Next = Start;
  for (size_t I = 0; I < V.rows.size(); ++I) {
    const auto &R = V.rows[I];
    if (R.index < Start)
      continue;
    if (Limit && Printed == Limit)
      break;
    ++Printed;
    Next = R.index + 1;
    const auto &G = V.groups.find(scope(R.record))->second;
    if (!V.line("VERSION row=" + number(R.index) +
                " entry=" + quote(R.record.name) + " " + identity(R.record) +
                " BASE=" + number(G.base == I) +
                " source=" + quote(R.record.source) +
                " owner_generation=" + number(R.record.ownerGeneration) +
                " opt=" + number(R.record.optLevel)) ||
        !snapshotStatus(V, "SNAPSHOT", R.snapshot))
      return;
    if (R.snapshot)
      for (const auto &F : R.snapshot->fields)
        if (!V.line("VALUE " + field(F)))
          return;
  }
  if (!Limit || Printed < Limit)
    Next = std::max(Start, V.hashes.count);
  V.line("page matched_versions=" + number(Printed) + " next=" + number(Next));
}
