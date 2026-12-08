// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "llvm/AsmParser/Parser.h"
#include "llvm/ExecutionEngine/EJIT/EJitFoldSnapshot.h"
#include "llvm/ExecutionEngine/EJIT/EJitOptimizer.h"
#include "llvm/ExecutionEngine/EJIT/EJitPreservedFieldPass.h"
#include "llvm/ExecutionEngine/EJIT/EJitRuntime.h"
#include "llvm/ExecutionEngine/EJIT/EJitVersionHashes.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Transforms/Utils/Cloning.h"
#include "gtest/gtest.h"
#include <atomic>
#include <thread>
#include <type_traits>
using namespace llvm;
using namespace llvm::ejit;
static_assert(!std::is_copy_constructible<EJitFoldSnapshot>::value);
static_assert(!std::is_copy_assignable<EJitFoldSnapshot>::value);

namespace {
class EJitFoldSnapshotTest : public testing::Test {
protected:
  void SetUp() override {
    ASSERT_EQ(ejit_fold_snapshot_config(1, 0), 0);
    resetVersionHashes();
  }
  void TearDown() override {
    configureFoldSnapshots(false);
    configureVersionHashes(false);
    resetVersionHashes();
  }
  static SpecializationContext context() {
    SpecializationContext C;
    C.fnName = "f";
    C.tier = CompileTier::PGOUse;
    C.dimensions = {{"cell", 2}};
    C.diagnosticSource = foldSnapshotSource("test-bitcode");
    C.diagnosticGeneration = 3;
    C.diagnosticVersions = {7};
    return C;
  }
  static std::unique_ptr<Module> module(LLVMContext &C) {
    SMDiagnostic D;
    return parseAssemblyString(R"(
      target datalayout = "e-p:64:64-i64:64-n32:64-S128"
      @cfg = external global [6 x i32], !ejit.metadata !0
      define i32 @f(i64 %cell, i32 %x) !ejit.metadata !3 {
        %p = getelementptr [6 x i32], ptr @cfg, i64 0, i64 %cell
        %v = load i32, ptr %p, !ejit.period_const !6
        %c = trunc i64 %cell to i32
        %sum = add i32 %x, %v
        %ret = add i32 %sum, %c
        ret i32 %ret
      }
      !0 = !{!1, !2}
      !1 = !{!"ejit_group_indexed", !"cell", i64 6}
      !2 = !{!"ejit_period_const_field", i64 0}
      !3 = !{!4, !5}
      !4 = !{!"ejit_entry"}
      !5 = !{!"ejit_dim", !"cell", i32 0}
      !6 = !{}
    )", D, C);
  }
  static EJitFoldValue value(uint64_t Site = 1) {
    EJitFoldValue V;
    V.site = Site;
    V.function = "f";
    V.object = "global:cfg";
    V.type = "i32";
    V.value = "47";
    V.offsetKnown = true;
    return V;
  }
};

TEST_F(EJitFoldSnapshotTest, CapturesActualPreservedFoldWithoutChangingArgument) {
  LLVMContext C;
  auto M = module(C);
  ASSERT_TRUE(M);
  auto Ctx = context();
  int32_t Data[6] = {1,2,47,4,5,6};
  PeriodArrayRegistry R;
  R.registerArray("cell", "cfg", Data, 6);
  Ctx.foldSnapshot = beginFoldSnapshot(*M, Ctx);
  ASSERT_TRUE(Ctx.foldSnapshot);
  EJitPreservedFieldPass Pass(R, Ctx.boundPointers, Ctx.fnName);
  Pass.setPreservedDimensions(Ctx);
  Pass.valueCapture = Ctx.foldSnapshot.get();
  Pass.initFromModule(*M);
  FunctionAnalysisManager AM;
  Pass.run(*M->getFunction("f"), AM);
  ASSERT_EQ(Ctx.foldSnapshot->fields.size(), 1u);
  const auto &V = Ctx.foldSnapshot->fields.front();
  EXPECT_EQ(V.value, "47");
  EXPECT_EQ(V.object, "global:cfg");
  EXPECT_TRUE(V.offsetKnown);
  EXPECT_EQ(V.offset, 8u);
  EXPECT_FALSE(M->getFunction("f")->getArg(0)->use_empty());
  finishFoldSnapshot(*M);
  EXPECT_FALSE(verifyModule(*M, &errs()));
  const auto Seq = captureVersionIR(*M, Ctx, "captured");
  auto Saved = getFoldSnapshot(Seq);
  ASSERT_TRUE(Saved);
  EXPECT_EQ(Saved->fields.front().value, "47");
  Data[2] = 99;
  EXPECT_EQ(Saved->fields.front().value, "47");
  VersionHashRecord Hash;
  ASSERT_TRUE(getVersionHash(0, Hash));
  EXPECT_EQ(Hash.ownerGeneration, 3u);
  EXPECT_EQ(Hash.versions[0], 7u);
  EXPECT_EQ(StringRef(Hash.source), Ctx.diagnosticSource);
}

TEST_F(EJitFoldSnapshotTest, DisabledAndTierOneDoNotCaptureOrTag) {
  LLVMContext C;
  auto M = module(C);
  auto Ctx = context();
  Ctx.tier = CompileTier::Instrumented;
  EXPECT_FALSE(beginFoldSnapshot(*M, Ctx));
  Ctx.tier = CompileTier::PGOUse;
  configureFoldSnapshots(false);
  EXPECT_FALSE(beginFoldSnapshot(*M, Ctx));
  for (const auto &I : instructions(M->getFunction("f")))
    EXPECT_FALSE(I.hasMetadata(FoldSnapshotSiteMD));
}

TEST_F(EJitFoldSnapshotTest, InlinedArgumentLabelUsesResolvedGlobalOffset) {
  LLVMContext C;
  auto M = module(C);
  ASSERT_TRUE(M);
  auto *F = M->getFunction("f");
  LoadInst *Old = nullptr;
  for (auto &I : instructions(F))
    if (auto *LI = dyn_cast<LoadInst>(&I))
      Old = LI;
  ASSERT_NE(Old, nullptr);
  auto *Helper = Function::Create(
      FunctionType::get(Type::getInt32Ty(C), {PointerType::getUnqual(C)}, false),
      GlobalValue::InternalLinkage, "helper", *M);
  IRBuilder<> HB(BasicBlock::Create(C, "entry", Helper));
  auto *Load = HB.CreateLoad(Type::getInt32Ty(C), Helper->getArg(0));
  Load->setMetadata("ejit.period_const", MDNode::get(C, {}));
  HB.CreateRet(Load);
  IRBuilder<> FB(Old);
  auto *Call = FB.CreateCall(Helper, {Old->getPointerOperand()});
  Old->replaceAllUsesWith(Call);
  Old->eraseFromParent();
  auto Ctx = context();
  Ctx.foldSnapshot = beginFoldSnapshot(*M, Ctx);
  ASSERT_TRUE(Ctx.foldSnapshot);
  InlineFunctionInfo IFI;
  ASSERT_TRUE(InlineFunction(*Call, IFI).isSuccess());
  int32_t Data[6] = {1,2,47,4,5,6};
  PeriodArrayRegistry R;
  R.registerArray("cell", "cfg", Data, 6);
  EJitPreservedFieldPass Pass(R, Ctx.boundPointers, Ctx.fnName);
  Pass.setPreservedDimensions(Ctx);
  Pass.valueCapture = Ctx.foldSnapshot.get();
  Pass.initFromModule(*M);
  FunctionAnalysisManager AM;
  Pass.run(*F, AM);
  ASSERT_EQ(Ctx.foldSnapshot->fields.size(), 1u);
  const auto &V = Ctx.foldSnapshot->fields.front();
  EXPECT_EQ(V.function, "helper");
  EXPECT_EQ(V.object, "global:cfg");
  EXPECT_TRUE(V.offsetKnown);
  EXPECT_EQ(V.offset, 8u);
  finishFoldSnapshot(*M);
}

TEST_F(EJitFoldSnapshotTest, PipelineOnOffHasIdenticalFinalIR) {
  for (bool Preserved : {false, true}) {
    std::string Text[2];
    for (unsigned Enabled = 0; Enabled != 2; ++Enabled) {
      configureFoldSnapshots(Enabled);
      LLVMContext C;
      auto M = module(C);
      ASSERT_TRUE(M);
      auto Ctx = context();
      int32_t Data[6] = {1,2,47,4,5,6};
      PeriodArrayRegistry R;
      R.registerArray("cell", "cfg", Data, 6);
      EJitOptimizer O(R, Preserved);
      O.runPipeline(*M, Ctx);
      EXPECT_FALSE(verifyModule(*M, &errs()));
      raw_string_ostream OS(Text[Enabled]);
      M->print(OS, nullptr);
      EXPECT_EQ(Text[Enabled].find(FoldSnapshotSiteMD), std::string::npos);
      if (Enabled) {
        ASSERT_TRUE(Ctx.foldSnapshot);
        ASSERT_FALSE(Ctx.foldSnapshot->fields.empty());
        EXPECT_EQ(Ctx.foldSnapshot->fields.front().value, "47");
      } else {
        EXPECT_FALSE(Ctx.foldSnapshot);
      }
    }
    EXPECT_EQ(Text[0], Text[1]);
  }
}

TEST_F(EJitFoldSnapshotTest, BudgetAndDuplicateSitesAreExplicitlyIncomplete) {
  EJitFoldSnapshot S;
  S.budget = 2048;
  S.record(value());
  S.record(value());
  EXPECT_FALSE(S.complete);
  EXPECT_TRUE(S.fields.front().ambiguous);
  for (unsigned I = 2; I < 100; ++I)
    S.record(value(I));
  EXPECT_GT(S.omitted, 0u);
  EXPECT_LE(S.bytes, S.budget);
  EXPECT_FALSE(configureFoldSnapshots(true, 1));
  EXPECT_FALSE(configureFoldSnapshots(true, (1ull << 30) + 1));
}

TEST_F(EJitFoldSnapshotTest, UnknownSiteKeepsActualValueWithoutClaimingPairing) {
  EJitFoldSnapshot S;
  S.budget = 4096;
  S.record(value(0));
  S.record(value(0));
  ASSERT_EQ(S.fields.size(), 2u);
  EXPECT_EQ(S.omitted, 0u);
  EXPECT_FALSE(S.complete);
  EXPECT_TRUE(S.fields.front().ambiguous);
  EXPECT_EQ(S.fields.front().value, "47");
}

TEST_F(EJitFoldSnapshotTest, ResetRejectsInflightAndPreservesRetainedReader) {
  LLVMContext C;
  auto M = module(C);
  auto Ctx = context();
  auto S = beginFoldSnapshot(*M, Ctx);
  ASSERT_TRUE(S);
  S->record(value());
  retainFoldSnapshot(10, S);
  auto Reader = getFoldSnapshot(10);
  ASSERT_TRUE(Reader);
  resetFoldSnapshots();
  EXPECT_FALSE(getFoldSnapshot(10));
  retainFoldSnapshot(11, S);
  EXPECT_FALSE(getFoldSnapshot(11));
  EXPECT_EQ(foldSnapshotStats().stale, 1u);
  EXPECT_EQ(Reader->fields.front().value, "47");
}

TEST_F(EJitFoldSnapshotTest, HashResetClearsSnapshotsAndScopeDigestIsStable) {
  LLVMContext C;
  auto M = module(C);
  auto Ctx = context();
  auto S = beginFoldSnapshot(*M, Ctx);
  ASSERT_TRUE(S);
  retainFoldSnapshot(1, S);
  resetVersionHashes();
  EXPECT_FALSE(getFoldSnapshot(1));
  EXPECT_EQ(foldSnapshotSource("abc"), foldSnapshotSource("abc"));
  EXPECT_NE(foldSnapshotSource("abc"), foldSnapshotSource("abd"));
  EXPECT_EQ(foldSnapshotSource("abc").size(), 64u);
}

TEST_F(EJitFoldSnapshotTest, ConcurrentCapturesAndReadersKeepBudgetReserved) {
  ASSERT_TRUE(configureFoldSnapshots(true, 2048));
  LLVMContext C;
  auto M = module(C);
  auto Ctx = context();
  auto A = beginFoldSnapshot(*M, Ctx);
  auto B = beginFoldSnapshot(*M, Ctx);
  ASSERT_TRUE(A);
  ASSERT_FALSE(B);
  EXPECT_EQ(foldSnapshotStats().reservedBytes, 2048u);
  EXPECT_EQ(foldSnapshotStats().dropped, 1u);
  EXPECT_EQ(Ctx.diagnosticSnapshotEpoch, foldSnapshotStats().epoch);
  A->record(value());
  finishFoldSnapshot(*M);
  A->finishCapture();
  retainFoldSnapshot(10, A);
  auto Reader = getFoldSnapshot(10);
  ASSERT_TRUE(Reader);
  A.reset();
  resetFoldSnapshots();
  EXPECT_GT(foldSnapshotStats().reservedBytes, 0u);
  Reader.reset();
  EXPECT_EQ(foldSnapshotStats().reservedBytes, 0u);
}

TEST_F(EJitFoldSnapshotTest, EmptyDirectCapturesCannotBypassBudget) {
  ASSERT_TRUE(configureFoldSnapshots(true, 1024));
  for (unsigned I = 0; I != 3; ++I) {
    auto S = std::make_shared<EJitFoldSnapshot>();
    S->epoch = foldSnapshotStats().epoch;
    retainFoldSnapshot(I + 1, S);
  }
  EXPECT_EQ(foldSnapshotStats().snapshots, 2u);
  EXPECT_EQ(foldSnapshotStats().bytes, 1024u);
  EXPECT_EQ(foldSnapshotStats().reservedBytes, 1024u);
  EXPECT_EQ(foldSnapshotStats().dropped, 1u);
}

TEST_F(EJitFoldSnapshotTest, SubminimumRemainingSpaceRejectsBeforeAllocation) {
  ASSERT_TRUE(configureFoldSnapshots(true, 1024));
  auto S = std::make_shared<EJitFoldSnapshot>();
  S->epoch = foldSnapshotStats().epoch;
  retainFoldSnapshot(1, S);
  LLVMContext C;
  auto M = module(C);
  auto Ctx = context();
  EXPECT_FALSE(beginFoldSnapshot(*M, Ctx));
  EXPECT_EQ(foldSnapshotStats().reservedBytes, 512u);
  EXPECT_EQ(foldSnapshotStats().dropped, 1u);
}

TEST_F(EJitFoldSnapshotTest, ConcurrentAdmissionResetAndRelease) {
  ASSERT_TRUE(configureFoldSnapshots(true, 4096));
  std::atomic<unsigned> Ready{0}, Accepted{0};
  std::atomic<bool> Release{false};
  std::vector<std::thread> Threads;
  for (unsigned I = 0; I != 4; ++I)
    Threads.emplace_back([&] {
      LLVMContext C;
      auto M = module(C);
      auto Ctx = context();
      auto S = beginFoldSnapshot(*M, Ctx);
      if (S)
        ++Accepted;
      ++Ready;
      while (!Release.load())
        std::this_thread::yield();
    });
  while (Ready.load() != 4)
    std::this_thread::yield();
  EXPECT_EQ(Accepted.load(), 1u);
  EXPECT_EQ(foldSnapshotStats().reservedBytes, 4096u);
  resetFoldSnapshots();
  EXPECT_EQ(foldSnapshotStats().reservedBytes, 4096u);
  Release.store(true);
  for (auto &Thread : Threads)
    Thread.join();
  EXPECT_EQ(foldSnapshotStats().reservedBytes, 0u);
}
} // namespace
