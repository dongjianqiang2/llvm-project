//===----------------------------------------------------------------------===//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//===----------------------------------------------------------------------===//

#include "llvm/AsmParser/Parser.h"
#include "llvm/ExecutionEngine/EJIT/EJitDiag.h"
#include "llvm/ExecutionEngine/EJIT/EJitFoldSnapshot.h"
#include "llvm/ExecutionEngine/EJIT/EJitOrcEngine.h"
#include "llvm/ExecutionEngine/EJIT/EJitVersionHashes.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/SourceMgr.h"
#include "gtest/gtest.h"
#include <algorithm>
#include <functional>

using namespace llvm;
using namespace llvm::ejit;

#if defined(EJIT_DIAG_ENABLE) && GTEST_HAS_STREAM_REDIRECTION
namespace {
class EJitFoldSnapshotDiagnostics : public testing::Test {
protected:
  void SetUp() override {
    ASSERT_TRUE(configureVersionHashes(true));
    resetVersionHashes();
    ASSERT_TRUE(configureFoldSnapshots(true, DefaultFoldSnapshotBudget));
    resetFoldSnapshots();
  }
  void TearDown() override {
    configureFoldSnapshots(false);
    resetFoldSnapshots();
    configureVersionHashes(false);
    resetVersionHashes();
  }
  static std::unique_ptr<Module> helperModule(LLVMContext &C, StringRef Name,
                                              unsigned IR = 1) {
    SMDiagnostic D;
    return parseAssemblyString("define i32 @" + Name.str() + "() { ret i32 " +
                                   std::to_string(IR) + " }",
                               D, C);
  }
  static std::vector<EJitFoldValue> fields(unsigned N, unsigned Value = 0) {
    std::vector<EJitFoldValue> Result;
    for (unsigned I = 0; I < N; ++I) {
      EJitFoldValue F;
      F.site = I + 1;
      F.function = "helper";
      F.object = "arg:0";
      F.offset = I * 4;
      F.offsetKnown = true;
      F.type = "i32";
      F.value = std::to_string(Value + I);
      Result.push_back(std::move(F));
    }
    return Result;
  }
  static uint64_t record(StringRef Name, uint64_t Key, uint8_t Dim,
                         std::vector<EJitFoldValue> Fields = fields(1),
                         unsigned Code = 1, unsigned IR = 1,
                         VersionHashStage Stage = VersionHashStage::Linked,
                         bool Snapshot = true, uint32_t Generation = 1,
                         StringRef Source = "source-a", uint32_t Version = 1,
                         CompileTier Tier = CompileTier::PGOUse,
                         bool Complete = true, uint32_t Omitted = 0,
                         bool Address = true, StringRef Period = "cell",
                         unsigned Opt = 2) {
    LLVMContext C;
    auto M = helperModule(C, Name, IR);
    if (!M) {
      ADD_FAILURE() << "invalid renderer fixture";
      return 0;
    }
    SpecializationContext Ctx;
    Ctx.fnName = Name.str();
    Ctx.cacheKey = Key;
    Ctx.dimensions = {{Period.str(), Dim}};
    Ctx.tier = Tier;
    Ctx.optLevel = static_cast<OptimizationLevel>(Opt);
    Ctx.diagnosticSource = Source.str();
    Ctx.diagnosticGeneration = Generation;
    Ctx.diagnosticVersions = {Version};
    auto S = std::make_shared<EJitFoldSnapshot>();
    S->epoch = foldSnapshotStats().epoch;
    S->hashGeneration = versionHashStats().generation;
    S->ownerGeneration = Generation;
    S->source = Source.str();
    S->budget = foldSnapshotStats().budget;
    S->complete = Complete;
    S->omitted = Omitted;
    for (auto &F : Fields)
      S->record(std::move(F));
    // Capture records the epoch even when the store cannot retain the values.
    if (!Snapshot)
      S->bytes = foldSnapshotStats().budget + 1;
    Ctx.foldSnapshot = S;
    auto Seq = captureVersionIR(*M, Ctx, "renderer-" + std::to_string(Key));
    VersionMachineHashes Machine;
    Machine.valid = Machine.entryPresent = Machine.normalizedValid = true;
    // Deliberately identical addresses: these are not proof of physical reuse.
    Machine.entryAddress = Address ? 0x1000 : 0;
    Machine.entryBytes = Machine.codeBytes = 4;
    Machine.normalized[0] = Code;
    completeVersionHash(Seq, Machine, Stage);
    return Seq;
  }
  static std::string output(const std::function<void()> &Print) {
    const auto Old = gEJitDiagLevel;
    gEJitDiagLevel = EJIT_LOG_LVL_INFO;
    testing::internal::CaptureStdout();
    Print();
    auto Text = testing::internal::GetCapturedStdout();
    gEJitDiagLevel = Old;
    return Text;
  }
  static std::string summary(const char *Name = nullptr) {
    return output([&] { printFoldSnapshotSummary(Name); });
  }
  static std::string diff(const char *Name = nullptr, uint32_t Start = 0,
                          uint32_t Limit = 0) {
    return output([&] { printFoldSnapshotDifferences(Name, Start, Limit); });
  }
  static std::string values(const char *Name = nullptr, uint32_t Start = 0,
                            uint32_t Limit = 0) {
    return output([&] { printFoldSnapshotValues(Name, Start, Limit); });
  }
  static size_t count(StringRef Text, StringRef Needle) {
    size_t N = 0, Pos = 0;
    while ((Pos = Text.find(Needle, Pos)) != StringRef::npos) {
      ++N;
      Pos += Needle.size();
    }
    return N;
  }
};

TEST_F(EJitFoldSnapshotDiagnostics,
       IndependentEqualBodiesAreNotPhysicalSharing) {
  record("entry", 1, 0, fields(1, 10));
  record("entry", 2, 1, fields(1, 20));
  auto S = summary();
  EXPECT_NE(S.find("physical_scope_rate=0/1"), std::string::npos);
  EXPECT_NE(S.find("normalized_body_equal_candidate_scopes=1"),
            std::string::npos);
  auto D = diff();
  EXPECT_NE(D.find("BODY_EQUAL_INDEPENDENT"), std::string::npos);
  EXPECT_NE(D.find("value=\"10\""), std::string::npos);
  EXPECT_NE(D.find("value=\"20\""), std::string::npos);
}

TEST_F(EJitFoldSnapshotDiagnostics, HeadersReportReservedBytes) {
  record("entry", 1, 0);
  auto Reserved =
      " reserved_bytes=" + std::to_string(foldSnapshotStats().reservedBytes) +
      " ";
  EXPECT_NE(summary().find(Reserved), std::string::npos);
  EXPECT_NE(diff().find(Reserved), std::string::npos);
  EXPECT_NE(values().find(Reserved), std::string::npos);
}

TEST_F(EJitFoldSnapshotDiagnostics, AllMembersAndAllFieldsWithoutLegacyCaps) {
  record("many", 0, 0, fields(40));
  for (unsigned I = 1; I <= 135; ++I)
    record("many", I, I, fields(40, 100), 2, 2);
  record("other", 900, 0);
  record("other", 901, 1);
  auto D = diff("many");
  EXPECT_EQ(count(D, "FIELD_DIFFERENCE MEMBER"), 135u * 40);
  EXPECT_EQ(count(D, "observed_reason=final_ir_diff"), 135u);
  EXPECT_NE(D.find("matched_versions=135"), std::string::npos);
  auto All = values("many");
  EXPECT_EQ(count(All, "VALUE site="), 136u * 40);
  EXPECT_EQ(count(All, "VERSION row="), 136u);
  EXPECT_NE(summary().find("physical_scope_rate=0/2"), std::string::npos);
}

TEST_F(EJitFoldSnapshotDiagnostics, PaginationUsesRawRowsAndMatchingVersions) {
  record("chosen", 1, 0);
  record("other", 2, 0);
  record("chosen", 3, 1);
  record("other", 4, 1);
  record("chosen", 5, 2);
  auto P = values("chosen", 1, 1);
  EXPECT_NE(P.find("VERSION row=2"), std::string::npos);
  EXPECT_EQ(count(P, "VERSION row="), 1u);
  EXPECT_NE(P.find("next=3"), std::string::npos);
  EXPECT_EQ(count(diff("chosen", 1, 1), "observed_reason="), 1u);
  EXPECT_EQ(count(diff("chosen", 3, 0), "observed_reason="), 1u);
  EXPECT_EQ(count(values("*"), "VERSION row="), 5u);
  EXPECT_EQ(count(values("missing"), "VERSION row="), 0u);
}

TEST_F(EJitFoldSnapshotDiagnostics, MissingEmptyAndOmittedAreNotEquality) {
  record("entry", 1, 0);
  record("entry", 2, 1, fields(1), 2, 2, VersionHashStage::Linked, false);
  record("entry", 3, 2, {}, 2, 2);
  record("entry", 4, 3, fields(1), 2, 2, VersionHashStage::Linked, true, 1,
         "source-a", 1, CompileTier::PGOUse, false, 3);
  auto D = diff();
  EXPECT_NE(D.find("SNAPSHOT_UNAVAILABLE incomplete"), std::string::npos);
  EXPECT_NE(D.find("NO_RECORDS_CAPTURED unavailable"), std::string::npos);
  EXPECT_NE(D.find("omitted=3"), std::string::npos);
  EXPECT_EQ(D.find("FOLDED_VALUES_EQUAL"), std::string::npos);
}

TEST_F(EJitFoldSnapshotDiagnostics, EqualFieldsCanHaveDifferentCode) {
  record("entry", 1, 0);
  record("entry", 2, 1, fields(1), 2, 2);
  EXPECT_NE(diff().find("FOLDED_VALUES_EQUAL_CODE_DIFF"), std::string::npos);
}

TEST_F(EJitFoldSnapshotDiagnostics, SameValueAtDifferentOffsetIsAddressOnly) {
  auto B = fields(1, 42);
  auto M = B;
  M[0].offset = 400;
  record("entry", 1, 0, B);
  record("entry", 2, 1, M, 2, 2);
  auto D = diff();
  EXPECT_EQ(count(D, "ADDRESS_DIFFERENCE BASE"), 1u);
  EXPECT_EQ(count(D, "ADDRESS_DIFFERENCE MEMBER"), 1u);
  EXPECT_NE(D.find("offset=0"), std::string::npos);
  EXPECT_NE(D.find("offset=400"), std::string::npos);
  EXPECT_EQ(D.find("FIELD_DIFFERENCE"), std::string::npos);
  EXPECT_NE(D.find("FOLDED_VALUES_EQUAL_CODE_DIFF"), std::string::npos);
}

TEST_F(EJitFoldSnapshotDiagnostics, OverviewFirstSeparatesFunctionCoverage) {
  record("independent", 1, 0);
  record("independent", 2, 1);
  record("unknown", 3, 0);
  record("unknown", 4, 1, fields(1), 1, 1, VersionHashStage::Failed);
  record("single", 5, 0);
  auto S = summary();
  EXPECT_EQ(S.find("[FOLD_SNAPSHOT] OVERVIEW functions_seen=3"), 0u);
  auto FirstLine = S.substr(0, S.find('\n'));
  EXPECT_NE(FirstLine.find("comparable_multiversion_functions=1"),
            std::string::npos);
  EXPECT_NE(FirstLine.find("fully_physically_shared_functions=0"),
            std::string::npos);
  EXPECT_NE(FirstLine.find("independent_functions=1"), std::string::npos);
  EXPECT_NE(FirstLine.find("unknown_functions=1"), std::string::npos);
  EXPECT_NE(FirstLine.find("single_only_functions=1"), std::string::npos);
  EXPECT_NE(FirstLine.find("physical_function_rate=0/1"), std::string::npos);
  EXPECT_EQ(count(S, "FULLY_SHARED_FUNCTION entry="), 0u);
  EXPECT_EQ(FirstLine.find("fully_shared_names="), std::string::npos);
  EXPECT_LE(FirstLine.size() + 1, 512u);
  EXPECT_NE(FirstLine.find("normalized_body_equal_candidate_functions=1"),
            std::string::npos);
}

TEST_F(EJitFoldSnapshotDiagnostics, FunctionMixedSingleAndMultiScopeIsUnknown) {
  record("entry", 1, 0);
  record("entry", 2, 1);
  record("entry", 3, 2, fields(1), 1, 1, VersionHashStage::Linked, true, 2);
  auto S = summary();
  EXPECT_NE(S.find("functions_seen=1"), std::string::npos);
  EXPECT_NE(S.find("unknown_functions=1"), std::string::npos);
  EXPECT_NE(S.find("comparable_multiversion_functions=0"), std::string::npos);
  EXPECT_NE(S.find("fully_physically_shared_functions=0"), std::string::npos);
  EXPECT_NE(S.find("single_only_functions=0"), std::string::npos);
  EXPECT_NE(S.find("physical_function_rate=0/0 unavailable"),
            std::string::npos);
  EXPECT_NE(S.find("completed_comparable_multiversion_scopes=1"),
            std::string::npos);
}

TEST_F(EJitFoldSnapshotDiagnostics, FunctionRateDoesNotCountScopesAsFunctions) {
  for (unsigned G = 1; G <= 2; ++G)
    for (unsigned M = 0; M < 2; ++M)
      record("entry", M, M, fields(1), 1, 1, VersionHashStage::Linked, true, G);
  auto S = summary();
  EXPECT_NE(S.find("functions_seen=1"), std::string::npos);
  EXPECT_NE(S.find("comparable_multiversion_functions=1"), std::string::npos);
  EXPECT_NE(S.find("independent_functions=1"), std::string::npos);
  EXPECT_NE(S.find("physical_function_rate=0/1"), std::string::npos);
  EXPECT_NE(S.find("physical_scope_rate=0/2"), std::string::npos);
}

TEST_F(EJitFoldSnapshotDiagnostics,
       ScopeSeparatesSourceOwnerVersionPeriodAndOpt) {
  record("entry", 1, 0);
  record("entry", 2, 1, fields(1), 1, 1, VersionHashStage::Linked, true, 2);
  record("entry", 3, 2, fields(1), 1, 1, VersionHashStage::Linked, true, 1,
         "source-b");
  record("entry", 4, 3, fields(1), 1, 1, VersionHashStage::Linked, true, 1,
         "source-a", 2);
  record("entry", 5, 4, fields(1), 1, 1, VersionHashStage::Linked, true, 1,
         "source-a", 1, CompileTier::PGOUse, true, 0, true, "trp");
  record("entry", 6, 5, fields(1), 1, 1, VersionHashStage::Linked, true, 1,
         "source-a", 1, CompileTier::PGOUse, true, 0, true, "cell", 3);
  auto S = summary();
  EXPECT_NE(S.find("entries=1 scopes=6"), std::string::npos);
  EXPECT_NE(S.find("single_member_scopes=6"), std::string::npos);
  EXPECT_NE(diff().find("matched_versions=0"), std::string::npos);
}

TEST_F(EJitFoldSnapshotDiagnostics, FirstSuccessRemainsBaseLatestRetryWins) {
  record("entry", 1, 0, fields(1, 8), 1, 1, VersionHashStage::Failed);
  auto Base = record("entry", 1, 0, fields(1, 10));
  record("entry", 2, 1, fields(1, 20));
  record("entry", 1, 0, fields(1, 30), 2, 2);
  auto D = diff();
  EXPECT_EQ(count(D, "BASE seq=" + std::to_string(Base) + " "), 2u);
  EXPECT_NE(D.find("value=\"10\""), std::string::npos);
  EXPECT_NE(D.find("value=\"30\""), std::string::npos);
  EXPECT_EQ(D.find("value=\"8\""), std::string::npos);
  record("entry", 2, 1, fields(1, 40), 2, 2, VersionHashStage::Failed);
  EXPECT_NE(summary().find("unknown_multiversion_scopes=1"), std::string::npos);
  EXPECT_NE(diff().find("observed_reason=unknown"), std::string::npos);
  EXPECT_EQ(count(values(), " BASE=1 "), 1u);
}

TEST_F(EJitFoldSnapshotDiagnostics, PendingLatestAndZeroAddressAreUnknown) {
  record("entry", 1, 0);
  record("entry", 2, 1);
  record("entry", 2, 1, fields(1), 1, 1, VersionHashStage::IR);
  EXPECT_NE(summary().find("unknown_multiversion_scopes=1"), std::string::npos);
  record("zero", 3, 0, fields(1), 1, 1, VersionHashStage::Linked, true, 1,
         "source-a", 1, CompileTier::PGOUse, true, 0, false);
  EXPECT_NE(diff("zero").find("BASE_UNAVAILABLE unknown"), std::string::npos);
}

TEST_F(EJitFoldSnapshotDiagnostics, ReusedWithoutRootIsUnknownNotShared) {
  record("entry", 1, 0, fields(1), 1, 1, VersionHashStage::Reused);
  record("entry", 2, 1, fields(1), 1, 1, VersionHashStage::Reused);
  EXPECT_NE(summary().find("unknown_multiversion_scopes=1"), std::string::npos);
  EXPECT_EQ(diff().find("BODY_EQUAL_INDEPENDENT"), std::string::npos);
}

TEST_F(EJitFoldSnapshotDiagnostics, PairsStableSitesAndDifferentOffsets) {
  auto B = fields(3);
  auto M = B;
  std::reverse(M.begin(), M.end());
  record("entry", 1, 0, B);
  record("entry", 2, 1, M, 2, 2);
  EXPECT_EQ(count(diff(), "FIELD_DIFFERENCE"), 0u);
  M[0].offset = 400;
  M[0].value = "999";
  record("entry", 2, 1, M, 2, 2);
  auto D = diff();
  EXPECT_EQ(count(D, "FIELD_DIFFERENCE MEMBER"), 1u);
  EXPECT_NE(D.find("offset=400"), std::string::npos);
  EXPECT_NE(D.find("offset=8"), std::string::npos);
  EXPECT_EQ(D.find("ONLY_RECORD"), std::string::npos);
}

TEST_F(EJitFoldSnapshotDiagnostics, OneSidedAndAmbiguousRecordsAreExplicit) {
  auto B = fields(2);
  auto M = fields(2);
  M[1].site = 99;
  M[0].ambiguous = true;
  record("entry", 1, 0, B);
  record("entry", 2, 1, M);
  auto D = diff();
  EXPECT_NE(D.find("BASE_ONLY_RECORD"), std::string::npos);
  EXPECT_NE(D.find("MEMBER_ONLY_RECORD"), std::string::npos);
  EXPECT_NE(D.find("ambiguous=1"), std::string::npos);
  EXPECT_NE(D.find("FOLDED_COMPARISON_INCOMPLETE"), std::string::npos);
}

TEST_F(EJitFoldSnapshotDiagnostics,
       RepeatedSiteRemainsAmbiguousDespiteOffsets) {
  auto B = fields(3);
  for (auto &F : B)
    F.site = 1;
  auto M = B;
  std::reverse(M.begin(), M.end());
  record("entry", 1, 0, B);
  record("entry", 2, 1, M, 2, 2);
  auto D = diff();
  EXPECT_EQ(D.find("FOLDED_VALUES_EQUAL"), std::string::npos);
  EXPECT_NE(D.find("FOLDED_COMPARISON_INCOMPLETE"), std::string::npos);
  EXPECT_EQ(count(D, "FIELD_DIFFERENCE MEMBER"), 0u);
  EXPECT_EQ(count(D, "AMBIGUOUS_RECORD MEMBER"), 3u);
  EXPECT_EQ(count(D, "ambiguous=1"), 6u);
  M[1].value = "77";
  record("entry", 2, 1, M, 2, 2);
  D = diff();
  EXPECT_EQ(count(D, "FIELD_DIFFERENCE MEMBER"), 1u);
  EXPECT_EQ(count(D, "AMBIGUOUS_RECORD MEMBER"), 3u);
  EXPECT_NE(D.find("FOLDED_COMPARISON_INCOMPLETE"), std::string::npos);
  EXPECT_EQ(D.find("FOLDED_VALUES_EQUAL"), std::string::npos);
  EXPECT_NE(D.find("value=\"77\""), std::string::npos);
}

TEST_F(EJitFoldSnapshotDiagnostics, SnapshotLoad130Functions36Members40Fields) {
  constexpr uint64_t Budget = 128ull * 1024 * 1024;
  const unsigned Retained = std::min(130u * 36, VersionHashCapacity);
  const unsigned Entries = (Retained + 35) / 36;
  ASSERT_TRUE(configureFoldSnapshots(true, Budget));
  for (unsigned F = 0; F < 130; ++F) {
    auto Name = "load_entry_" + std::to_string(F);
    for (unsigned M = 0; M < 36; ++M) {
      auto Seq = record(Name, F * 36 + M, M, fields(40, M));
      if (F * 36 + M >= Retained) {
        EXPECT_EQ(Seq, 0u);
        continue;
      }
      ASSERT_NE(Seq, 0u);
      auto Snapshot = getFoldSnapshot(Seq, foldSnapshotStats().epoch);
      ASSERT_TRUE(Snapshot);
      ASSERT_TRUE(Snapshot->complete);
      ASSERT_EQ(Snapshot->fields.size(), 40u);
    }
  }
  auto Stats = foldSnapshotStats();
  EXPECT_EQ(Stats.snapshots, Retained);
  EXPECT_EQ(Stats.dropped, 0u);
  EXPECT_GT(Stats.bytes, 0u);
  EXPECT_LE(Stats.bytes, Budget);
  EXPECT_EQ(versionHashStats().count, Retained);
  EXPECT_EQ(versionHashStats().full, 130u * 36 - Retained);
  auto S = summary();
  const auto EntryCount = std::to_string(Entries);
  EXPECT_NE(S.find("entries=" + EntryCount + " scopes=" + EntryCount),
            std::string::npos);
  EXPECT_NE(S.find("completed_comparable_multiversion_scopes=" + EntryCount),
            std::string::npos);
  EXPECT_NE(S.find("physical_scope_rate=0/" + EntryCount), std::string::npos);
  EXPECT_NE(S.find("physical_function_rate=0/" + EntryCount), std::string::npos);
  EXPECT_NE(S.find("independent_functions=" + EntryCount), std::string::npos);
  EXPECT_NE(S.find("fully_physically_shared_scopes=0"), std::string::npos);
  EXPECT_NE(S.find("unknown_multiversion_scopes=0"), std::string::npos);
  EXPECT_EQ(count(S, "NOT_FULLY_PHYSICALLY_SHARED entry="), Entries);
  EXPECT_EQ(count(S, "] FULLY_PHYSICALLY_SHARED entry="), 0u);
}

TEST_F(EJitFoldSnapshotDiagnostics, DifferentHelperObjectAndTypeStayOneSided) {
  auto B = fields(3);
  auto M = B;
  M[0].function = "other_helper";
  M[1].object = "arg:1";
  M[2].type = "i64";
  record("entry", 1, 0, B);
  record("entry", 2, 1, M);
  auto D = diff();
  EXPECT_EQ(count(D, "BASE_ONLY_RECORD"), 3u);
  EXPECT_EQ(count(D, "MEMBER_ONLY_RECORD"), 3u);
  EXPECT_EQ(count(D, "FIELD_DIFFERENCE"), 0u);
}

TEST_F(EJitFoldSnapshotDiagnostics, MemberIdentityIncludesDimensions) {
  record("entry", 1, 0);
  record("entry", 1, 1);
  record("entry", 1, 1);
  EXPECT_NE(summary().find("members=2"), std::string::npos);
  EXPECT_EQ(count(diff(), "observed_reason="), 1u);
}

TEST_F(EJitFoldSnapshotDiagnostics, FullValuesPreserveCapturedTextAndOffsets) {
  auto F = fields(1);
  F[0].type = "<2 x i32>";
  F[0].value = "<i32 11, i32 -7>";
  F[0].offsetKnown = false;
  F[0].object = "bound-object";
  record("entry", 1, 0, F);
  auto Text = values();
  EXPECT_NE(Text.find("type=\"<2 x i32>\""), std::string::npos);
  EXPECT_NE(Text.find("value=\"<i32 11, i32 -7>\""), std::string::npos);
  EXPECT_NE(Text.find("object=\"bound-object\" offset=unknown"),
            std::string::npos);
}

TEST_F(EJitFoldSnapshotDiagnostics,
       TierOneIgnoredAndResetSnapshotsUnavailable) {
  record("entry", 1, 0, fields(1), 1, 1, VersionHashStage::Linked, true, 1,
         "source-a", 1, CompileTier::Instrumented);
  record("entry", 2, 1);
  EXPECT_EQ(count(values(), "VERSION row="), 1u);
  EXPECT_NE(summary().find("single_member_scopes=1"), std::string::npos);
  resetFoldSnapshots();
  EXPECT_NE(values().find("old_epoch_rows=1"), std::string::npos);
  EXPECT_EQ(count(values(), "VERSION row="), 0u);
  resetVersionHashes();
  record("new_entry", 3, 0);
  EXPECT_EQ(values().find("entry=\"entry\""), std::string::npos);
}

TEST_F(EJitFoldSnapshotDiagnostics, BaseUsesFirstSuccessNotCaptureOrder) {
  auto Earlier =
      record("entry", 1, 0, fields(1, 10), 1, 1, VersionHashStage::IR);
  auto Base = record("entry", 2, 1, fields(1, 20));
  ASSERT_LT(Earlier, Base);
  EXPECT_NE(diff().find("BASE seq=" + std::to_string(Base) + " "),
            std::string::npos);
  VersionHashRecord R;
  auto Stats = versionHashStats();
  ASSERT_TRUE(
      getVersionHash(Earlier - Stats.firstSequence, R, Stats.generation));
  EXPECT_EQ(R.successSequence, 0u);
  completeVersionHash(Earlier, R.machine);
  auto D = diff();
  EXPECT_NE(D.find("BASE seq=" + std::to_string(Base) + " "),
            std::string::npos);
  EXPECT_EQ(D.find("BASE seq=" + std::to_string(Earlier) + " "),
            std::string::npos);
  EXPECT_NE(D.find("matched_versions=1"), std::string::npos);
  VersionHashRecord B;
  ASSERT_TRUE(getVersionHash(Base - Stats.firstSequence, B, Stats.generation));
  ASSERT_TRUE(
      getVersionHash(Earlier - Stats.firstSequence, R, Stats.generation));
  ASSERT_GT(B.successSequence, 0u);
  EXPECT_LT(B.successSequence, R.successSequence);
  completeVersionHash(Base, B.machine);
  EXPECT_NE(diff().find("BASE seq=" + std::to_string(Base) + " "),
            std::string::npos);
}

TEST_F(EJitFoldSnapshotDiagnostics,
       SnapshotResetSelectsNewBaseWithoutHashReset) {
  record("entry", 1, 0, fields(1, 10));
  record("entry", 2, 1, fields(1, 20));
  auto Generation = versionHashStats().generation;
  resetFoldSnapshots();
  EXPECT_EQ(versionHashStats().generation, Generation);
  EXPECT_NE(summary().find("old_epoch_rows=2"), std::string::npos);
  EXPECT_NE(summary().find("entries=0 scopes=0"), std::string::npos);
  auto Base = record("entry", 1, 0, fields(1, 30));
  record("entry", 2, 1, fields(1, 40));
  auto D = diff();
  EXPECT_NE(D.find("BASE seq=" + std::to_string(Base) + " "),
            std::string::npos);
  EXPECT_NE(D.find("matched_versions=1"), std::string::npos);
  EXPECT_EQ(D.find("value=\"10\""), std::string::npos);
  EXPECT_NE(D.find("value=\"30\""), std::string::npos);
  EXPECT_EQ(count(values(), "VERSION row="), 2u);
  EXPECT_NE(summary().find("physical_scope_rate=0/1"), std::string::npos);
  EXPECT_NE(values("entry", 0, 1).find("VERSION row=2"), std::string::npos);
  EXPECT_NE(values("entry", 0, 1).find("next=3"), std::string::npos);
}

TEST_F(EJitFoldSnapshotDiagnostics, ConfigurationResetExcludesOldBase) {
  record("entry", 1, 0);
  ASSERT_TRUE(configureFoldSnapshots(true, DefaultFoldSnapshotBudget));
  auto Base = record("entry", 2, 1);
  record("entry", 3, 2);
  EXPECT_NE(diff().find("BASE seq=" + std::to_string(Base) + " "),
            std::string::npos);
  EXPECT_NE(summary().find("old_epoch_rows=1"), std::string::npos);
  EXPECT_EQ(count(values(), "VERSION row="), 2u);
}

TEST_F(EJitFoldSnapshotDiagnostics,
       MissingEpochExcludedButDroppedValuesRemain) {
  LLVMContext C;
  auto M = helperModule(C, "entry");
  ASSERT_TRUE(M);
  SpecializationContext Ctx;
  Ctx.fnName = "entry";
  Ctx.tier = CompileTier::PGOUse;
  Ctx.diagnosticSource = "source-a";
  Ctx.diagnosticGeneration = 1;
  Ctx.diagnosticVersions = {1};
  Ctx.dimensions = {{"cell", 0}};
  auto NoEpoch = captureVersionIR(*M, Ctx, "no-snapshot-epoch");
  VersionMachineHashes Machine;
  Machine.valid = Machine.entryPresent = Machine.normalizedValid = true;
  Machine.entryAddress = 0x1000;
  completeVersionHash(NoEpoch, Machine);
  auto Base = record("entry", 1, 1);
  auto Dropped =
      record("entry", 2, 2, fields(1), 1, 1, VersionHashStage::Linked, false);
  EXPECT_FALSE(getFoldSnapshot(Dropped, foldSnapshotStats().epoch));
  auto D = diff();
  EXPECT_NE(D.find("no_epoch_rows=1"), std::string::npos);
  EXPECT_NE(D.find("BASE seq=" + std::to_string(Base) + " "),
            std::string::npos);
  EXPECT_NE(D.find("SNAPSHOT_UNAVAILABLE incomplete"), std::string::npos);
  EXPECT_NE(D.find("matched_versions=1"), std::string::npos);
  EXPECT_EQ(count(values(), "VERSION row="), 2u);
}

TEST_F(EJitFoldSnapshotDiagnostics, MissingScopeIdentityIsUnknown) {
  for (unsigned I = 0; I < 2; ++I) {
    record("no_source", I, I, fields(1), 1, 1, VersionHashStage::Linked, true,
           1, "");
    record("no_owner", I + 2, I, fields(1), 1, 1, VersionHashStage::Linked,
           true, 0);
  }
  auto S = summary();
  EXPECT_NE(S.find("unknown_identity_scopes=2"), std::string::npos);
  EXPECT_NE(S.find("unknown_multiversion_scopes=2"), std::string::npos);
  EXPECT_NE(S.find("physical_scope_rate=0/0 unavailable"), std::string::npos);
  EXPECT_EQ(count(diff(), "BASE_UNAVAILABLE unknown UNKNOWN_SCOPE_IDENTITY"),
            4u);
  EXPECT_EQ(count(values(), " BASE=1 "), 0u);
}

// The stacked tree exposes completeVersionHashReuse unconditionally and has
// no representative-sharing feature macro. This header is absent in BASE.
#if __has_include("llvm/ExecutionEngine/EJIT/EJitRepresentativeGroup.h")
static void reuse(uint64_t Member, uint64_t Root) {
  completeVersionHashReuse(Member, Root,
                           reinterpret_cast<const void *>(uintptr_t(0x1000)));
  VersionHashRecord R;
  const auto Stats = versionHashStats();
  ASSERT_GE(Member, Stats.firstSequence);
  ASSERT_TRUE(
      getVersionHash(Member - Stats.firstSequence, R, Stats.generation));
  ASSERT_EQ(R.stage, VersionHashStage::Reused);
  ASSERT_EQ(R.reusedFrom, Root);
}

TEST_F(EJitFoldSnapshotDiagnostics,
       PhysicalSharingAllMembersDespiteFoldValues) {
  auto Root = record("entry", 1, 0, fields(1, 10));
  reuse(record("entry", 2, 1, fields(1, 20)), Root);
  reuse(record("entry", 3, 2, fields(1, 30)), Root);
  auto S = summary();
  EXPECT_NE(S.find("] FULLY_PHYSICALLY_SHARED entry=\"entry\""),
            std::string::npos);
  EXPECT_NE(S.find("members=3 root=" + std::to_string(Root)),
            std::string::npos);
  EXPECT_NE(S.find("physical_scope_rate=1/1"), std::string::npos);
  EXPECT_NE(S.find("fully_physically_shared_functions=1"), std::string::npos);
  EXPECT_NE(S.find("physical_function_rate=1/1"), std::string::npos);
  EXPECT_EQ(count(S, "FULLY_SHARED_FUNCTION entry=\"entry\"\n"), 1u);
  EXPECT_NE(diff().find("matched_versions=0"), std::string::npos);
  EXPECT_NE(values().find("value=\"20\""), std::string::npos);
}

TEST_F(EJitFoldSnapshotDiagnostics, PhysicalSharingPartialGroupIsNotFull) {
  auto Root = record("entry", 1, 0);
  reuse(record("entry", 2, 1), Root);
  auto Independent = record("entry", 3, 2);
  auto S = summary();
  EXPECT_NE(S.find("NOT_FULLY_PHYSICALLY_SHARED"), std::string::npos);
  EXPECT_NE(S.find("partial_physically_shared_functions=1"), std::string::npos);
  EXPECT_NE(S.find("physical_scope_rate=0/1"), std::string::npos);
  auto D = diff();
  EXPECT_NE(D.find("matched_versions=1"), std::string::npos);
  EXPECT_NE(D.find("seq=" + std::to_string(Independent) + " "),
            std::string::npos);
  EXPECT_NE(D.find("BODY_EQUAL_INDEPENDENT"), std::string::npos);
}

TEST_F(EJitFoldSnapshotDiagnostics, PhysicalSharingFailedLatestRetryIsUnknown) {
  auto Root = record("entry", 1, 0);
  reuse(record("entry", 2, 1), Root);
  EXPECT_NE(summary().find("physical_scope_rate=1/1"), std::string::npos);
  auto Failed =
      record("entry", 2, 1, fields(1), 1, 1, VersionHashStage::Failed);
  auto S = summary();
  EXPECT_NE(S.find("unknown_multiversion_scopes=1"), std::string::npos);
  EXPECT_NE(S.find("fully_physically_shared_scopes=0"), std::string::npos);
  auto D = diff();
  EXPECT_NE(D.find("seq=" + std::to_string(Failed) + " "), std::string::npos);
  EXPECT_NE(D.find("observed_reason=unknown"), std::string::npos);
  EXPECT_NE(D.find("matched_versions=1"), std::string::npos);
}

TEST_F(EJitFoldSnapshotDiagnostics, PhysicalSharingDoesNotCombineGenerations) {
  auto Root = record("entry", 1, 0);
  reuse(record("entry", 2, 1), Root);
  // The low-level API accepts this; renderer scopes must still separate it.
  reuse(
      record("entry", 3, 2, fields(1), 1, 1, VersionHashStage::Linked, true, 2),
      Root);
  auto S = summary();
  EXPECT_NE(S.find("entries=1 scopes=2"), std::string::npos);
  EXPECT_NE(S.find("physical_scope_rate=1/1"), std::string::npos);
  EXPECT_NE(S.find("single_member_scopes=1"), std::string::npos);
  EXPECT_NE(S.find("unknown_functions=1"), std::string::npos);
  EXPECT_NE(S.find("fully_physically_shared_functions=0"), std::string::npos);
  EXPECT_NE(S.find("physical_function_rate=0/0 unavailable"),
            std::string::npos);
  EXPECT_EQ(count(S, "FULLY_SHARED_FUNCTION entry="), 0u);
  EXPECT_EQ(S.find("members=3"), std::string::npos);
  EXPECT_EQ(count(values(), " BASE=1 "), 2u);
}

TEST_F(EJitFoldSnapshotDiagnostics, FunctionFullRequiresEveryScopeShared) {
  for (unsigned G = 1; G <= 2; ++G) {
    auto Root = record("entry", 1, 0, fields(1), 1, 1, VersionHashStage::Linked,
                       true, G);
    reuse(record("entry", 2, 1, fields(1), 1, 1, VersionHashStage::Linked, true,
                 G),
          Root);
  }
  auto S = summary();
  EXPECT_NE(S.find("fully_physically_shared_functions=1"), std::string::npos);
  EXPECT_NE(S.find("physical_function_rate=1/1"), std::string::npos);
  EXPECT_NE(S.find("physical_scope_rate=2/2"), std::string::npos);
  record("entry", 2, 1, fields(1), 1, 1, VersionHashStage::Failed, true, 2);
  S = summary();
  EXPECT_NE(S.find("unknown_functions=1"), std::string::npos);
  EXPECT_NE(S.find("fully_physically_shared_functions=0"), std::string::npos);
  EXPECT_NE(S.find("physical_function_rate=0/0 unavailable"),
            std::string::npos);
  EXPECT_EQ(count(S, "FULLY_SHARED_FUNCTION entry="), 0u);
}

TEST_F(EJitFoldSnapshotDiagnostics,
       FunctionFullAndIndependentScopesArePartial) {
  auto Root = record("entry", 1, 0);
  reuse(record("entry", 2, 1), Root);
  for (unsigned M = 0; M < 2; ++M)
    record("entry", M, M, fields(1), 1, 1, VersionHashStage::Linked, true, 2);
  auto S = summary();
  EXPECT_NE(S.find("partial_physically_shared_functions=1"), std::string::npos);
  EXPECT_NE(S.find("fully_physically_shared_functions=0"), std::string::npos);
  EXPECT_NE(S.find("physical_function_rate=0/1"), std::string::npos);
  EXPECT_NE(S.find("physical_scope_rate=1/2"), std::string::npos);
}

TEST_F(EJitFoldSnapshotDiagnostics,
       SharedFunctionNamesUseBoundedSeparateLines) {
  std::vector<std::string> Names;
  for (unsigned I = 0; I < 130; ++I) {
    auto Name = "shared_" + std::string(170, 'x') + "_" + std::to_string(I);
    Names.push_back(Name);
    auto Root = record(Name, 2 * I, 0);
    reuse(record(Name, 2 * I + 1, 1), Root);
  }
  auto S = summary();
  auto FirstLine = S.substr(0, S.find('\n'));
  EXPECT_EQ(FirstLine.find("[FOLD_SNAPSHOT] OVERVIEW"), 0u);
  EXPECT_NE(FirstLine.find("physical_function_rate=130/130"),
            std::string::npos);
  EXPECT_EQ(FirstLine.find("fully_shared_names="), std::string::npos);
  EXPECT_EQ(count(S, "FULLY_SHARED_FUNCTION entry="), Names.size());
  EXPECT_LE(FirstLine.size() + 1, 512u);
  for (const auto &Name : Names) {
    auto Line =
        "[FOLD_SNAPSHOT] FULLY_SHARED_FUNCTION entry=\"" + Name + "\"\n";
    EXPECT_EQ(count(S, Line), 1u);
    EXPECT_LE(Line.size(), 512u);
  }
  EXPECT_EQ(count(S, "] FULLY_PHYSICALLY_SHARED entry="), Names.size());
}

TEST_F(EJitFoldSnapshotDiagnostics, PhysicalRootDoesNotProveMissingIdentity) {
  for (unsigned I = 0; I < 2; ++I) {
    const auto Name = I ? "no_owner" : "no_source";
    const auto Source = I ? "source-a" : "";
    const auto Generation = I ? 0u : 1u;
    auto Root = record(Name, 1, 0, fields(1), 1, 1, VersionHashStage::Linked,
                       true, Generation, Source);
    reuse(record(Name, 2, 1, fields(1), 1, 1, VersionHashStage::Linked, true,
                 Generation, Source),
          Root);
  }
  auto S = summary();
  EXPECT_NE(S.find("unknown_identity_scopes=2"), std::string::npos);
  EXPECT_NE(S.find("unknown_multiversion_scopes=2"), std::string::npos);
  EXPECT_NE(S.find("physical_scope_rate=0/0 unavailable"), std::string::npos);
  EXPECT_EQ(S.find("] FULLY_PHYSICALLY_SHARED"), std::string::npos);
  EXPECT_EQ(count(diff(), "UNKNOWN_SCOPE_IDENTITY"), 4u);
}
#endif
} // namespace
#endif
