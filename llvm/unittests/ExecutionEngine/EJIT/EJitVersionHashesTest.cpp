//===----------------------------------------------------------------------===//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//===----------------------------------------------------------------------===//

#include "llvm/ExecutionEngine/EJIT/EJitVersionHashes.h"
#include "llvm/ExecutionEngine/EJIT/EJitFoldSnapshot.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/AsmParser/Parser.h"
#include "llvm/Bitcode/BitcodeWriter.h"
#include "llvm/ExecutionEngine/EJIT/EJitOrcEngine.h"
#include "llvm/ExecutionEngine/EJIT/EJitProfileMerge.h"
#include "llvm/ExecutionEngine/EJIT/EJitDiag.h"
#include "llvm/ExecutionEngine/EJIT/EJitRuntime.h"
#include "llvm/ExecutionEngine/EJIT/EJitRuntimeState.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/SHA256.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/raw_ostream.h"
#include "gtest/gtest.h"
#include <cstring>
#include <set>

using namespace llvm;
using namespace llvm::ejit;

namespace {
class EJitVersionHashes : public testing::Test {
protected:
  void SetUp() override {
    ASSERT_TRUE(configureVersionHashes(true));
    resetVersionHashes();
  }
  void TearDown() override {
    configureVersionHashes(false);
    resetVersionHashes();
  }
  static std::unique_ptr<Module> module(LLVMContext &C,
                                        StringRef Name = "entry") {
    SMDiagnostic D;
    auto M = parseAssemblyString(
        "define i32 @" + Name.str() +
            R"((i64 %cell, i64 %trp, i32 %x) !ejit.metadata !0 {
          %c = trunc i64 %cell to i32
          %t = trunc i64 %trp to i32
          %a = mul i32 %c, 100
          %b = add i32 %a, %t
          %s = add i32 %x, %b
          ret i32 %s
        }
        !0 = !{!1, !2, !3}
        !1 = !{!"ejit_entry"}
        !2 = !{!"ejit_dim", !"cell", i32 0}
        !3 = !{!"ejit_dim", !"trp", i32 1}
        )",
        D, C);
    return M;
  }
  static uint64_t bodyRecord(
      StringRef Name, uint64_t Key, uint8_t Cell, uint8_t Code,
      VersionHashStage Stage = VersionHashStage::Linked,
      CompileTier Tier = CompileTier::PGOUse, unsigned Opt = 2,
      bool Normalized = true, StringRef Dylib = "summary",
      StringRef Period = "cell") {
    LLVMContext C;
    auto M = module(C, Name);
    if (!M) {
      ADD_FAILURE() << "invalid summary fixture";
      return 0;
    }
    SpecializationContext Ctx;
    Ctx.fnName = Name.str();
    Ctx.cacheKey = Key;
    Ctx.dimensions = {{Period.str(), Cell}};
    Ctx.tier = Tier;
    Ctx.optLevel = static_cast<ejit::OptimizationLevel>(Opt);
    const auto Seq = captureVersionIR(*M, Ctx, Dylib);
    VersionMachineHashes Machine;
    Machine.entryPresent = Machine.valid = true;
    Machine.normalizedValid = Normalized;
    Machine.entryBytes = Machine.codeBytes = 4;
    Machine.entryRaw[0] = Cell;
    Machine.normalized[0] = Code;
    completeVersionHash(Seq, Machine, Stage);
    return Seq;
  }
#if defined(EJIT_DIAG_ENABLE) && GTEST_HAS_STREAM_REDIRECTION
  static std::string records(const char *Name, uint32_t Start, uint32_t Limit) {
    const auto OldLevel = gEJitDiagLevel;
    gEJitDiagLevel = EJIT_LOG_LVL_INFO;
    testing::internal::CaptureStdout();
    printVersionHashes(Name, Start, Limit);
    auto Output = testing::internal::GetCapturedStdout();
    gEJitDiagLevel = OldLevel;
    return Output;
  }
  static std::string summary(const char *Name = nullptr) {
    const auto OldLevel = gEJitDiagLevel;
    gEJitDiagLevel = EJIT_LOG_LVL_INFO;
    testing::internal::CaptureStdout();
    printVersionHashSummary(Name);
    auto Output = testing::internal::GetCapturedStdout();
    gEJitDiagLevel = OldLevel;
    return Output;
  }
#endif
};
} // namespace

#if defined(EJIT_DIAG_ENABLE) && GTEST_HAS_STREAM_REDIRECTION
TEST_F(EJitVersionHashes, PrintLimitCountsVersionsNotFunctions) {
  for (unsigned I = 0; I != 65; ++I) {
    const auto Name = "print_entry_" + std::to_string(I);
    bodyRecord(Name, I, 0, 10, VersionHashStage::Linked,
               CompileTier::Instrumented);
    bodyRecord(Name, I, 0, 10);
  }
  const auto First = records(nullptr, 0, 128);
  EXPECT_NE(First.find("start=0 limit=128"), std::string::npos);
  EXPECT_NE(First.find("printed=128 next=128 done=0"), std::string::npos);
  EXPECT_NE(First.find("row=127 "), std::string::npos);
  EXPECT_EQ(First.find("row=128 "), std::string::npos);
  const auto Last = records(nullptr, 128, 128);
  EXPECT_NE(Last.find("row=128 "), std::string::npos);
  EXPECT_NE(Last.find("printed=2 next=130 done=1"), std::string::npos);
}

TEST_F(EJitVersionHashes, PrintAllAndExplicitLimitsExceedOldPageCap) {
  for (unsigned I = 0; I != 300; ++I)
    bodyRecord(I % 2 ? "odd" : "even", I, 0, 10);
  for (uint32_t Limit : {0u, 300u, UINT32_MAX}) {
    const auto Output = records(nullptr, 0, Limit);
    EXPECT_NE(Output.find("row=299 "), std::string::npos);
    EXPECT_NE(Output.find("printed=300 next=300 done=1"), std::string::npos);
  }
  EXPECT_NE(records("*", 0, 0).find("printed=300 next=300 done=1"),
            std::string::npos);
  const auto Filtered = records("odd", 0, 0);
  EXPECT_EQ(Filtered.find("entry=even "), std::string::npos);
  EXPECT_NE(Filtered.find("printed=150 next=300 done=1"), std::string::npos);
  const auto Page = records("odd", 0, 128);
  EXPECT_NE(Page.find("printed=128 next=256 done=0"), std::string::npos);
  EXPECT_NE(records("odd", 256, 0).find("printed=22 next=300 done=1"),
            std::string::npos);
  EXPECT_NE(records(nullptr, 256, 0).find("printed=44 next=300 done=1"),
            std::string::npos);
}

TEST_F(EJitVersionHashes, PrintAllHandlesEmptyMissingAndPastEnd) {
  EXPECT_NE(records(nullptr, 0, 0).find("printed=0 next=0 done=1"),
            std::string::npos);
  bodyRecord("entry", 1, 0, 10);
  EXPECT_NE(records("missing", 0, 0).find("printed=0 next=1 done=1"),
            std::string::npos);
  for (uint32_t Start : {1u, UINT32_MAX}) {
    const auto Output = records(nullptr, Start, UINT32_MAX);
    EXPECT_EQ(Output.find("[VERSION_HASH] row="), std::string::npos);
    EXPECT_NE(Output.find("printed=0 next=" + std::to_string(Start) + " done=1"),
              std::string::npos);
  }
}

TEST_F(EJitVersionHashes, OverviewStartsWithFunctionBodyCandidateCounts) {
  bodyRecord("all", 1, 0, 10);
  bodyRecord("all", 2, 1, 10);
  bodyRecord("partial", 1, 0, 10);
  bodyRecord("partial", 2, 1, 10);
  bodyRecord("partial", 3, 2, 20);
  bodyRecord("different", 1, 0, 10);
  bodyRecord("different", 2, 1, 20);
  bodyRecord("single", 1, 0, 10);
  bodyRecord("incomplete", 1, 0, 10);
  bodyRecord("incomplete", 2, 1, 10, VersionHashStage::Failed);
  bodyRecord("no_t2", 1, 0, 10, VersionHashStage::Linked,
             CompileTier::Instrumented);
  bodyRecord("reused", 1, 0, 10);
  bodyRecord("reused", 2, 1, 10, VersionHashStage::Reused);
  const auto Output = summary();
  EXPECT_EQ(Output.find(
                "[VERSION_HASH_OVERVIEW] T2 functions=7 body_candidates=3/7 "
                "all_equal=2 partial_equal=1 different=1 single=1 unknown=2\n"),
            0u) << Output;
  EXPECT_NE(Output.find("basis=normalized_entry_code"), std::string::npos);
  EXPECT_NE(Output.find("candidates != actual reuse"), std::string::npos);
  EXPECT_NE(Output.find("[VERSION_HASH_ALL_EQUAL] functions=2 "
                        "evidence=body-match-only"),
            std::string::npos);
  EXPECT_NE(Output.find("[VERSION_HASH_ALL_EQUAL] entry=all t2_members=2 "
                        "body_groups=1"),
            std::string::npos);
  EXPECT_NE(Output.find("[VERSION_HASH_ALL_EQUAL] entry=reused t2_members=2 "
                        "body_groups=1"),
            std::string::npos);
  for (const char *Name :
       {"partial", "different", "single", "incomplete", "no_t2"})
    EXPECT_EQ(Output.find(std::string("[VERSION_HASH_ALL_EQUAL] entry=") +
                          Name + " "),
              std::string::npos);
  EXPECT_LT(Output.find("[VERSION_HASH_ALL_EQUAL]"),
            Output.find("[VERSION_HASH_SUMMARY]"));
  EXPECT_NE(Output.find("[VERSION_HASH_SUMMARY]"), std::string::npos);
}

TEST_F(EJitVersionHashes, OverviewListsAllEqualLatestMembersOnce) {
  bodyRecord("zulu", 1, 0, 10);
  bodyRecord("zulu", 2, 1, 10);
  bodyRecord("zulu", 3, 2, 10);
  bodyRecord("alpha", 1, 0, 10);
  bodyRecord("alpha", 2, 1, 10);
  bodyRecord("alpha", 2, 1, 10);
  bodyRecord("alpha", 2, 1, 99, VersionHashStage::Linked,
             CompileTier::Instrumented);
  bodyRecord("unsupported", 1, 0, 10);
  bodyRecord("unsupported", 2, 1, 10, VersionHashStage::Linked,
             CompileTier::PGOUse, 2, false);
  const std::string Alpha =
      "[VERSION_HASH_ALL_EQUAL] entry=alpha t2_members=2 body_groups=1";
  const std::string Zulu =
      "[VERSION_HASH_ALL_EQUAL] entry=zulu t2_members=3 body_groups=1";
  const auto Output = summary();
  const auto AlphaPos = Output.find(Alpha), ZuluPos = Output.find(Zulu);
  ASSERT_NE(AlphaPos, std::string::npos);
  ASSERT_NE(ZuluPos, std::string::npos);
  EXPECT_LT(AlphaPos, ZuluPos);
  EXPECT_EQ(Output.find(Alpha, AlphaPos + Alpha.size()), std::string::npos);
  EXPECT_EQ(Output.find("[VERSION_HASH_ALL_EQUAL] entry=unsupported "),
            std::string::npos);
  const auto Filtered = summary("zulu");
  EXPECT_NE(Filtered.find("[VERSION_HASH_ALL_EQUAL] functions=1 "),
            std::string::npos);
  EXPECT_NE(Filtered.find(Zulu), std::string::npos);
  EXPECT_EQ(Filtered.find(Alpha), std::string::npos);
  EXPECT_NE(summary("missing").find("[VERSION_HASH_ALL_EQUAL] functions=0 "),
            std::string::npos);
  bodyRecord("alpha", 2, 1, 20);
  EXPECT_EQ(summary().find(Alpha), std::string::npos);
  bodyRecord("alpha", 2, 1, 10, VersionHashStage::Failed);
  EXPECT_EQ(summary().find(Alpha), std::string::npos);
  bodyRecord("alpha", 2, 1, 10);
  EXPECT_NE(summary().find(Alpha), std::string::npos);
  resetVersionHashes();
  const auto Empty = summary();
  EXPECT_NE(Empty.find("[VERSION_HASH_ALL_EQUAL] functions=0 "),
            std::string::npos);
  EXPECT_EQ(Empty.find("[VERSION_HASH_ALL_EQUAL] entry="), std::string::npos);
}

TEST_F(EJitVersionHashes, OverviewUsesLatestT2PerKeyAndDimensions) {
  bodyRecord("entry", 1, 0, 10);
  bodyRecord("entry", 1, 0, 20);
  EXPECT_NE(summary().find("single=1 unknown=0"), std::string::npos);
  bodyRecord("entry", 1, 1, 20);
  bodyRecord("entry", 1, 0, 99, VersionHashStage::Linked,
             CompileTier::Instrumented);
  EXPECT_NE(summary().find("body_candidates=1/1 all_equal=1"), std::string::npos);
  for (auto Stage : {VersionHashStage::IR, VersionHashStage::Failed,
                     VersionHashStage::Unavailable}) {
    bodyRecord("entry", 1, 1, 20, Stage);
    EXPECT_NE(summary().find("body_candidates=0/1 all_equal=0"), std::string::npos);
    EXPECT_NE(summary().find("unknown=1"), std::string::npos);
  }
  bodyRecord("entry", 1, 1, 20, VersionHashStage::Linked,
             CompileTier::PGOUse, 2, false);
  EXPECT_NE(summary().find("unknown=1"), std::string::npos);
  bodyRecord("entry", 1, 1, 20);
  EXPECT_NE(summary().find("body_candidates=1/1 all_equal=1"), std::string::npos);
  bodyRecord("entry", 1, 1, 20, VersionHashStage::Linked,
             CompileTier::PGOUse, 3);
  EXPECT_NE(summary().find("unknown=1"), std::string::npos);
}

TEST_F(EJitVersionHashes, OverviewFiltersResetAndTruncatedLabels) {
  bodyRecord("one", 1, 0, 1);
  bodyRecord("two", 1, 0, 1);
  bodyRecord("two", 2, 1, 1);
  EXPECT_NE(summary("one").find("functions=1 body_candidates=0/1"),
            std::string::npos);
  EXPECT_NE(summary("two").find("functions=1 body_candidates=1/1"),
            std::string::npos);
  EXPECT_NE(summary("missing").find("functions=0 body_candidates=0/0"),
            std::string::npos);
  EXPECT_EQ(summary("*"), summary(""));
  EXPECT_EQ(summary("*"), summary());
  resetVersionHashes();
  const std::string LongName(200, 'n');
  bodyRecord(LongName, 1, 0, 1);
  bodyRecord(LongName, 2, 1, 1);
  EXPECT_NE(summary().find("body_candidates=0/1"), std::string::npos);
  EXPECT_NE(summary().find("unknown=1"), std::string::npos);
  EXPECT_NE(summary().find("truncated_records=2"), std::string::npos);
  bodyRecord(LongName.substr(0, 191), 1, 0, 1);
  bodyRecord(LongName.substr(0, 191), 2, 1, 1);
  EXPECT_NE(summary().find("body_candidates=0/1"), std::string::npos);
  EXPECT_NE(summary().find("unknown=1"), std::string::npos);
  resetVersionHashes();
  EXPECT_NE(summary().find("functions=0 body_candidates=0/0"),
            std::string::npos);
}

TEST_F(EJitVersionHashes, OverviewDoesNotReuseOldBodiesWithAnUnnamedRow) {
  bodyRecord("entry", 1, 0, 10);
  bodyRecord("entry", 2, 1, 10);
  EXPECT_NE(summary().find("body_candidates=1/1"), std::string::npos);
  LLVMContext C;
  auto M = module(C);
  ASSERT_TRUE(M);
  SpecializationContext Unidentified;
  ASSERT_NE(captureVersionIR(*M, Unidentified, "unnamed"), 0u);
  for (const char *Filter : {static_cast<const char *>(nullptr), "entry"}) {
    const auto Output = summary(Filter);
    EXPECT_NE(Output.find("functions=1 body_candidates=0/1"), std::string::npos);
    EXPECT_NE(Output.find("unknown=1"), std::string::npos);
    EXPECT_NE(Output.find("unnamed_records=1"), std::string::npos);
  }
}

TEST_F(EJitVersionHashes, OverviewIgnoresOldAndOtherTierTruncation) {
  const std::string LongDylib(200, 'd');
  bodyRecord("entry", 1, 0, 10, VersionHashStage::Linked,
             CompileTier::Instrumented, 2, true, LongDylib);
  bodyRecord("entry", 1, 0, 10);
  bodyRecord("entry", 2, 1, 10);
  EXPECT_NE(summary().find("body_candidates=1/1"), std::string::npos);
  bodyRecord("entry", 2, 1, 10, VersionHashStage::Linked,
             CompileTier::PGOUse, 2, true, LongDylib);
  EXPECT_NE(summary().find("unknown=1"), std::string::npos);
  bodyRecord("entry", 2, 1, 10);
  EXPECT_NE(summary().find("body_candidates=1/1"), std::string::npos);
  EXPECT_NE(summary().find("truncated_records=2"), std::string::npos);
}

TEST_F(EJitVersionHashes, OverviewCannotOverwriteTruncatedMemberIdentity) {
  const std::string LongPeriod(40, 'p'), Prefix = LongPeriod.substr(0, 31);
  bodyRecord("entry", 1, 0, 10, VersionHashStage::Linked,
             CompileTier::PGOUse, 2, true, "summary", LongPeriod);
  bodyRecord("entry", 1, 0, 10, VersionHashStage::Linked,
             CompileTier::PGOUse, 2, true, "summary", Prefix);
  bodyRecord("entry", 2, 1, 10);
  EXPECT_NE(summary().find("body_candidates=0/1"), std::string::npos);
  EXPECT_NE(summary().find("unknown=1"), std::string::npos);
}
#endif

TEST_F(EJitVersionHashes, NormalizedIRIgnoresDumpNamesNotSemantics) {
  LLVMContext C;
  auto M = module(C);
  ASSERT_TRUE(M);
  SpecializationContext Ctx;
  Ctx.fnName = "entry";
  M->setModuleIdentifier("spec_1");
  captureVersionIR(*M, Ctx, "one");
  M->setModuleIdentifier("spec_2");
  M->getFunction("entry")->getArg(0)->setName("different");
  captureVersionIR(*M, Ctx, "two");
  VersionHashRecord A, B;
  ASSERT_TRUE(getVersionHash(0, A));
  ASSERT_TRUE(getVersionHash(1, B));
  EXPECT_NE(A.irRaw, B.irRaw);
  EXPECT_EQ(A.irNormalized, B.irNormalized);
  EXPECT_EQ(A.irEntryNormalized, B.irEntryNormalized);
  EXPECT_TRUE(A.irValid);
}

TEST_F(EJitVersionHashes, CapacityResetAndLateCallbacksAreExplicit) {
  LLVMContext C;
  auto M = module(C);
  ASSERT_TRUE(M);
  SpecializationContext Ctx;
  Ctx.fnName = "entry";
  const auto Old = captureVersionIR(*M, Ctx, "same-jd");
  const auto Snapshot = versionHashStats();
  resetVersionHashes();
  const auto New = captureVersionIR(*M, Ctx, "same-jd");
  EXPECT_GT(New, Old);
  VersionMachineHashes Machine;
  Machine.valid = true;
  completeVersionHash(Old, Machine);
  VersionHashRecord R;
  EXPECT_FALSE(getVersionHash(0, R, Snapshot.generation));
  ASSERT_TRUE(findVersionHash("same-jd", R));
  EXPECT_EQ(R.sequence, New);
  EXPECT_FALSE(R.machine.valid);
  EXPECT_EQ(versionHashStats().stale, 1u);
  for (uint32_t I = 1; I < VersionHashCapacity; ++I)
    ASSERT_NE(captureVersionIR(*M, Ctx, "fill"), 0u);
  EXPECT_EQ(captureVersionIR(*M, Ctx, "overflow"), 0u);
  EXPECT_EQ(captureVersionIR(*M, Ctx, "fill"), 0u);
  EXPECT_EQ(versionHashStats().count, VersionHashCapacity);
  EXPECT_EQ(versionHashStats().full, 2u);
  ASSERT_TRUE(findVersionHash("fill", R));
  completeVersionHash(R.sequence, Machine);
  EXPECT_FALSE(findVersionHash("fill", R));
  ASSERT_TRUE(getVersionHash(0, R));
  EXPECT_EQ(R.sequence, New);
}

TEST_F(EJitVersionHashes, DisabledCaptureAndTruncationCannotMisassociate) {
  LLVMContext C;
  auto M = module(C);
  SpecializationContext Ctx;
  Ctx.fnName = "entry";
  configureVersionHashes(false);
  EXPECT_EQ(captureVersionIR(*M, Ctx, "disabled"), 0u);
  configureVersionHashes(true);
  captureVersionIR(*M, Ctx, std::string(200, 'd'));
  VersionHashRecord R;
  ASSERT_TRUE(getVersionHash(0, R));
  EXPECT_TRUE(R.truncated);
  EXPECT_FALSE(findVersionHash(R.dylib, R));
}

TEST_F(EJitVersionHashes, SupersededAndDisabledRequestsNeverClaimAnOlderIR) {
  LLVMContext C;
  auto M = module(C);
  SpecializationContext Ctx;
  Ctx.fnName = "entry";
  const auto Old = captureVersionIR(*M, Ctx, "same-jd");
  const auto New = captureVersionIR(*M, Ctx, "same-jd");
  VersionHashRecord R;
  ASSERT_TRUE(findVersionHash("same-jd", R));
  EXPECT_EQ(R.sequence, New);
  EXPECT_NE(R.sequence, Old);
  EXPECT_FALSE(findVersionHash("same-jd", R));
  captureVersionIR(*M, Ctx, "pending");
  configureVersionHashes(false);
  configureVersionHashes(true);
  EXPECT_TRUE(findVersionHash("pending", R));
  EXPECT_FALSE(findVersionHash("pending", R));
  captureVersionIR(*M, Ctx, "no-context");
  discardPendingVersionIR("no-context");
  EXPECT_FALSE(findVersionHash("no-context", R));
}

TEST_F(EJitVersionHashes, UncapturedRetryUsesANewDylibIdentity) {
  LLVMContext C;
  auto M = module(C);
  SpecializationContext Ctx;
  Ctx.fnName = "entry";
  auto A = "same-key-attempt-" + std::to_string(nextVersionCodeAttempt());
  auto B = "same-key-attempt-" + std::to_string(nextVersionCodeAttempt());
  captureVersionIR(*M, Ctx, A);
  configureVersionHashes(false);
  EXPECT_EQ(captureVersionIR(*M, Ctx, B), 0u);
  configureVersionHashes(true);
  VersionHashRecord R;
  EXPECT_FALSE(findVersionHash(B, R));
  ASSERT_TRUE(getVersionHash(0, R));
  EXPECT_FALSE(R.machine.valid);
  EXPECT_EQ(R.stage, VersionHashStage::IR);
}

TEST_F(EJitVersionHashes, UncapturedNamesNeverFallBackToRetainedHistory) {
  LLVMContext C;
  auto M = module(C);
  ASSERT_TRUE(M);
  SpecializationContext Ctx;
  Ctx.fnName = "entry";
  VersionHashRecord R;
  constexpr unsigned History = 256;
  for (unsigned I = 0; I != History; ++I) {
    auto JD = "old-" + std::to_string(I);
    ASSERT_NE(captureVersionIR(*M, Ctx, JD), 0u);
    if (I % 2)
      ASSERT_TRUE(findVersionHash(JD, R));
    else
      discardPendingVersionIR(JD);
  }
  const auto Live = captureVersionIR(*M, Ctx, "live");
  ASSERT_NE(Live, 0u);
  ASSERT_TRUE(configureVersionHashes(false));
  for (unsigned I = 0; I != 4096; ++I) {
    auto JD = "uncaptured-" + std::to_string(I);
    ASSERT_EQ(captureVersionIR(*M, Ctx, JD), 0u);
    ASSERT_FALSE(findVersionHash(JD, R));
    discardPendingVersionIR(JD);
    ASSERT_FALSE(findVersionHash("old-" + std::to_string(I % History), R));
  }
  ASSERT_TRUE(findVersionHash("live", R));
  EXPECT_EQ(R.sequence, Live);
  EXPECT_FALSE(findVersionHash("live", R));
  EXPECT_EQ(versionHashStats().count, History + 1);
}

TEST_F(EJitVersionHashes, RealPGO130FunctionsSixCellsSixTrps) {
  ASSERT_TRUE(configureFoldSnapshots(true));
  auto DisableSnapshots = make_scope_exit([] { configureFoldSnapshots(false); });
#ifdef EJIT_SRE_CODE_POOL
  GTEST_SKIP()
      << "Native untrimmed ORC execution test; board path checked separately";
#else
  EJitRuntimeState State;
  Config Cfg;
  Cfg.preserveDimensions = true;
  Cfg.enableVersionHashes = true;
  auto Created = EJitOrcEngine::Create(Cfg, State.getRegistry(), State);
  ASSERT_TRUE(bool(Created)) << toString(Created.takeError());
  auto Engine = std::move(*Created);
  using Fn = int (*)(uint64_t, uint64_t, int);
  uint64_t Dispatches = 0;
  std::set<void *> IndependentT2;
  std::vector<unsigned> CapturedT2Members(130, 0);
  for (unsigned F = 0; F != 130; ++F) {
    const std::string Name = "hash_entry_" + std::to_string(F);
    LLVMContext LC;
    auto M = module(LC, Name);
    ASSERT_TRUE(M);
    std::string BC;
    raw_string_ostream OS(BC);
    WriteBitcodeToFile(*M, OS);
    for (unsigned Cell = 0; Cell != 6; ++Cell) {
      for (unsigned Trp = 0; Trp != 6; ++Trp) {
        const uint64_t Key = (uint64_t(F + 1) << 32) | (Cell << 8) | Trp;
        SpecializationContext Ctx;
        Ctx.fnName = Name;
        Ctx.diagnosticSource = foldSnapshotSource(BC);
        Ctx.diagnosticGeneration = 1;
        Ctx.diagnosticVersions = {1, 1};
        Ctx.cacheKey = Key;
        Ctx.dimensions = {{"cell", uint8_t(Cell)}, {"trp", uint8_t(Trp)}};
        Ctx.tier = CompileTier::Instrumented;
        Engine->setActiveContext(&Ctx);
        if (auto E = Engine->loadBitcodeModule(BC, Key, Name))
          FAIL() << toString(std::move(E));
        auto T1 = Engine->lookup(Key, Name);
        ASSERT_TRUE(bool(T1)) << toString(T1.takeError());
        auto Call = reinterpret_cast<Fn>(*T1);
        for (unsigned I = 0; I != 64; ++I) {
          EXPECT_EQ(Call(Cell, Trp, 7), int(Cell * 100 + Trp + 7));
          ++Dispatches;
        }
        std::vector<PgoCounterRef> Refs;
        for (const std::string &Counter : Engine->getLastCounterNames()) {
          auto C = Engine->lookup(Key, "__profc_" + Counter);
          auto D = Engine->lookup(Key, "__profd_" + Counter);
          ASSERT_TRUE(bool(C)) << toString(C.takeError());
          ASSERT_TRUE(bool(D)) << toString(D.takeError());
          Refs.push_back({Counter.c_str(), reinterpret_cast<uintptr_t>(*C),
                          reinterpret_cast<uintptr_t>(*D)});
        }
        Ctx.profileData = synthesizeProfileBuffer(Refs);
        ASSERT_FALSE(Ctx.profileData.empty());
        Ctx.tier = CompileTier::PGOUse;
        const auto BeforeT2 = versionHashStats();
        if (auto E = Engine->loadBitcodeModule(BC, Key, Name))
          FAIL() << toString(std::move(E));
        auto T2 = Engine->lookup(Key, Name);
        ASSERT_TRUE(bool(T2)) << toString(T2.takeError());
        EXPECT_TRUE(IndependentT2.insert(*T2).second);
        // These are deliberately not the specialization's dimension values.
        EXPECT_EQ(reinterpret_cast<Fn>(*T2)(9, 8, 7), 915);
        if (BeforeT2.count == VersionHashCapacity) {
          EXPECT_EQ(versionHashStats().count, VersionHashCapacity);
          EXPECT_EQ(versionHashStats().full, BeforeT2.full + 1);
          continue;
        }
        ++CapturedT2Members[F];
        VersionHashRecord R;
        ASSERT_TRUE(getVersionHash(versionHashStats().count - 1, R));
        ASSERT_EQ(R.key, Key);
        ASSERT_EQ(R.tier, 2u);
        ASSERT_TRUE(getFoldSnapshot(R.sequence));
        EXPECT_EQ(R.foldSnapshotEpoch, foldSnapshotStats().epoch);
        ASSERT_TRUE(R.irValid);
        ASSERT_TRUE(R.machine.valid);
        ASSERT_TRUE(R.machine.normalizedValid);
        ASSERT_EQ(R.machine.entryAddress, reinterpret_cast<uintptr_t>(*T2));
        const auto Raw = SHA256::hash({reinterpret_cast<const uint8_t *>(*T2),
                                       size_t(R.machine.entryBytes)});
        EXPECT_EQ(R.machine.entryRaw, Raw);
      }
    }
  }
  Engine->setActiveContext(nullptr);
  EXPECT_EQ(Dispatches, 130u * 36 * 64);
  const unsigned Retained = std::min(130u * 36 * 2, VersionHashCapacity);
  EXPECT_EQ(versionHashStats().count, Retained);
  EXPECT_EQ(IndependentT2.size(), 130u * 36);
  EXPECT_EQ(versionHashStats().full, 130u * 36 * 2 - Retained);
  EXPECT_EQ(versionHashStats().failed, 0u);
#if defined(EJIT_DIAG_ENABLE) && GTEST_HAS_STREAM_REDIRECTION
  const auto Overview = summary();
  const auto Functions = std::count_if(CapturedT2Members.begin(),
                                       CapturedT2Members.end(),
                                       [](unsigned N) { return N != 0; });
  const auto Candidates = std::count_if(CapturedT2Members.begin(),
                                        CapturedT2Members.end(),
                                        [](unsigned N) { return N > 1; });
  const auto FunctionCount = std::to_string(Functions);
  const auto CandidateCount = std::to_string(Candidates);
  EXPECT_EQ(Overview.find("[VERSION_HASH_OVERVIEW] T2 functions=" +
                         FunctionCount + " body_candidates=" + CandidateCount +
                         "/" + FunctionCount + " all_equal=" + CandidateCount +
                         " partial_equal=0 different=0 single=" +
                         std::to_string(Functions - Candidates) +
                         " unknown=0\n"),
            0u) << Overview.substr(0, 1024);
  EXPECT_NE(Overview.find("[VERSION_HASH_ALL_EQUAL] functions=" + CandidateCount +
                         " "),
            std::string::npos);
  for (unsigned I = 0; I != 130; ++I)
    if (CapturedT2Members[I] > 1)
      EXPECT_NE(Overview.find("[VERSION_HASH_ALL_EQUAL] entry=hash_entry_" +
                             std::to_string(I) + " t2_members=" +
                             std::to_string(CapturedT2Members[I]) +
                             " body_groups=1"),
                std::string::npos);
#endif
  printVersionHashSummary("hash_entry_0");
  printVersionHashes("hash_entry_0", 0, 2);
#endif
}

static int hashResolvedTarget() { return 42; }

TEST_F(EJitVersionHashes, FailureBeforeGraphPluginConsumesPendingTicketOnce) {
  LLVMContext C;
  auto M = module(C);
  SpecializationContext Ctx;
  Ctx.fnName = "entry";
  const auto Seq = captureVersionIR(*M, Ctx, "pre-plugin-failure");
  ASSERT_NE(Seq, 0u);
  failPendingVersionIR("pre-plugin-failure");
  failPendingVersionIR("pre-plugin-failure");
  VersionHashRecord R;
  EXPECT_FALSE(findVersionHash("pre-plugin-failure", R));
  ASSERT_TRUE(getVersionHash(0, R));
  EXPECT_EQ(R.stage, VersionHashStage::Failed);
  EXPECT_EQ(versionHashStats().failed, 1u);
}

TEST_F(EJitVersionHashes, SecondAutomaticOwnerDoesNotUndoExplicitDisable) {
  ASSERT_TRUE(acquireAutomaticVersionHashes());
  configureVersionHashes(false);
  ASSERT_TRUE(acquireAutomaticVersionHashes());
  releaseAutomaticVersionHashes();
  EXPECT_FALSE(versionHashStats().enabled);
  releaseAutomaticVersionHashes();
  EXPECT_FALSE(versionHashStats().enabled);
}

TEST_F(EJitVersionHashes,
       AutomaticCaptureEndsWithEngineButExplicitArmingSurvives) {
#ifdef EJIT_SRE_CODE_POOL
  GTEST_SKIP() << "Native ORC engine fixture";
#else
  configureVersionHashes(false);
  EJitRuntimeState State;
  Config Cfg;
  Cfg.enableVersionHashes = true;
  auto Auto = EJitOrcEngine::Create(Cfg, State.getRegistry(), State);
  ASSERT_TRUE(bool(Auto)) << toString(Auto.takeError());
  EXPECT_TRUE(versionHashStats().enabled);
  Auto->reset();
  EXPECT_FALSE(versionHashStats().enabled);
  Cfg.enableVersionHashes = false;
  auto Ordinary = EJitOrcEngine::Create(Cfg, State.getRegistry(), State);
  ASSERT_TRUE(bool(Ordinary)) << toString(Ordinary.takeError());
  LLVMContext C;
  auto M = module(C);
  std::string BC;
  raw_string_ostream OS(BC);
  WriteBitcodeToFile(*M, OS);
  SpecializationContext Ctx;
  Ctx.fnName = "entry";
  (*Ordinary)->setActiveContext(&Ctx);
  if (auto E = (*Ordinary)->loadBitcodeModule(BC, 0, "entry"))
    FAIL() << toString(std::move(E));
  auto Fn = (*Ordinary)->lookup(0, "entry");
  ASSERT_TRUE(bool(Fn)) << toString(Fn.takeError());
  EXPECT_EQ(versionHashStats().count, 0u);
  Ordinary->reset();
  configureVersionHashes(true);
  Cfg.enableVersionHashes = true;
  auto Explicit = EJitOrcEngine::Create(Cfg, State.getRegistry(), State);
  ASSERT_TRUE(bool(Explicit)) << toString(Explicit.takeError());
  Explicit->reset();
  EXPECT_TRUE(versionHashStats().enabled);
  configureVersionHashes(false);
  EXPECT_FALSE(versionHashStats().enabled);
#endif
}

TEST_F(EJitVersionHashes, InitCannotSilentlyChangePreservationPolicy) {
  ejit_config_t Cfg{};
  Cfg.compileMode = EJIT_COMPILE_OFF;
  Cfg.optLevel = EJIT_OPT_L2;
  EXPECT_EQ(ejit_init_pgo_preserved(&Cfg), EJIT_OK);
  EXPECT_EQ(ejit_init_pgo_preserved(&Cfg), EJIT_OK);
  EXPECT_EQ(ejit_init_pgo(&Cfg), EJIT_ERR_INVALID_PARAM);
  ejit_shutdown();
  EXPECT_EQ(ejit_init_pgo(&Cfg), EJIT_OK);
  EXPECT_EQ(ejit_init_pgo_preserved(&Cfg), EJIT_ERR_INVALID_PARAM);
  ejit_shutdown();
}

TEST_F(EJitVersionHashes, LinkFailureAndRetryKeepSeparateRecords) {
#ifdef EJIT_SRE_CODE_POOL
  GTEST_SKIP() << "Native ORC linking fixture";
#else
  EJitRuntimeState State;
  Config Cfg;
  auto Created = EJitOrcEngine::Create(Cfg, State.getRegistry(), State);
  ASSERT_TRUE(bool(Created)) << toString(Created.takeError());
  auto Engine = std::move(*Created);
  LLVMContext C;
  auto M = module(C);
  auto *Ret = M->getFunction("entry")->back().getTerminator();
  IRBuilder<> B(Ret);
  auto Callee = M->getOrInsertFunction("hash_missing_target", B.getInt32Ty());
  Ret->setOperand(0, B.CreateCall(Callee));
  std::string BC;
  raw_string_ostream OS(BC);
  WriteBitcodeToFile(*M, OS);
  SpecializationContext Ctx;
  Ctx.fnName = "entry";
  Ctx.cacheKey = 91;
  Engine->setActiveContext(&Ctx);
  if (auto E = Engine->loadBitcodeModule(BC, 91, "entry"))
    FAIL() << toString(std::move(E));
  auto Failed = Engine->lookup(91, "entry");
  EXPECT_FALSE(bool(Failed));
  consumeError(Failed.takeError());
  VersionHashRecord R;
  ASSERT_TRUE(getVersionHash(0, R));
  EXPECT_EQ(R.stage, VersionHashStage::Failed);
  Engine->addUserSymbol("hash_missing_target",
                        reinterpret_cast<void *>(&hashResolvedTarget));
  if (auto E = Engine->loadBitcodeModule(BC, 91, "entry"))
    FAIL() << toString(std::move(E));
  auto Ready = Engine->lookup(91, "entry");
  ASSERT_TRUE(bool(Ready)) << toString(Ready.takeError());
  EXPECT_EQ(reinterpret_cast<int (*)(uint64_t, uint64_t, int)>(*Ready)(0, 0, 0),
            42);
  ASSERT_TRUE(getVersionHash(1, R));
  EXPECT_EQ(R.stage, VersionHashStage::Linked);
  EXPECT_TRUE(R.machine.valid);
  EXPECT_EQ(versionHashStats().failed, 1u);
  Engine->setActiveContext(nullptr);
#endif
}
