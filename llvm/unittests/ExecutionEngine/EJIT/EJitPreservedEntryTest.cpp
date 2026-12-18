//===-- EJitPreservedEntryTest.cpp ----------------------------------------===//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//===----------------------------------------------------------------------===//

#include "llvm/AsmParser/Parser.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ExecutionEngine/EJIT/EJitOptimizer.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/SourceMgr.h"
#include "gtest/gtest.h"
#include <array>
#include <string>

using namespace llvm;
using namespace llvm::ejit;

namespace {
struct EntryProbe {
  LLVMContext Context;
  PeriodArrayRegistry Registry;
  std::array<uint32_t, 6> Values{{11, 12, 13, 14, 15, 16}};

  std::unique_ptr<Module> run(StringRef Extra, StringRef Body = "",
                              bool Preserve = true) {
    std::string IR = R"(
target datalayout = "e-p:64:64-i64:64-n8:16:32:64-S128"
@cfg = external global [6 x i32], !ejit.metadata !0
declare void @observe(i8, ptr)
define i32 @probe(i8 %cell, ptr %out) noinline !ejit.metadata !3 {
  %idx = zext i8 %cell to i64
  %p = getelementptr [6 x i32], ptr @cfg, i64 0, i64 %idx
  %v = load i32, ptr %p, align 4, !ejit.period_const !7
  %dest = getelementptr i32, ptr %out, i64 %idx
  store i32 %v, ptr %dest
  call void @observe(i8 %cell, ptr %dest)
)";
    IR += Body.str();
    IR += R"(
  ret i32 %v
}
!0 = !{!1, !2}
!1 = !{!"ejit_group_indexed", !"cell", i32 6}
!2 = !{!"ejit_period_const_field", i64 0}
!3 = !{!4, !5}
!4 = !{!"ejit_entry"}
!5 = !{!"ejit_dim", !"cell", i32 0}
!7 = !{}
)";
    IR += Extra.str();
    SMDiagnostic Error;
    auto M = parseAssemblyString(IR, Error, Context);
    if (!M) {
      ADD_FAILURE() << Error.getMessage().str() << '\n' << IR;
      return nullptr;
    }
    EXPECT_FALSE(verifyModule(*M, &errs()));
    Registry.registerArray("cell", "cfg", Values.data(), 6);
    SpecializationContext Spec;
    Spec.fnName = "probe";
    Spec.dimensions.push_back({"cell", 5});
    Spec.tier = CompileTier::Baseline;
    Spec.optLevel = ejit::OptimizationLevel::L2;
    EJitOptimizer Optimizer(Registry, Preserve);
    Optimizer.runPipeline(*M, Spec);
    EXPECT_FALSE(verifyModule(*M, &errs()));
    return M;
  }
};

void expectResult(Module &M, bool Folded) {
  Function *F = M.getFunction("probe");
  ASSERT_NE(F, nullptr);
  unsigned Returns = 0;
  bool LiveCell = false, LiveAddress = false;
  for (Instruction &I : instructions(F)) {
    if (auto *Ret = dyn_cast<ReturnInst>(&I)) {
      ++Returns;
      auto *Value = dyn_cast<ConstantInt>(Ret->getReturnValue());
      EXPECT_EQ(Value != nullptr, Folded);
      if (Value)
        EXPECT_EQ(Value->getZExtValue(), 16u);
    }
    if (auto *Call = dyn_cast<CallBase>(&I))
      if (Call->getCalledFunction() &&
          Call->getCalledFunction()->getName() == "observe") {
        LiveCell |= Call->getArgOperand(0) == F->getArg(0);
        auto *GEP = dyn_cast<GetElementPtrInst>(Call->getArgOperand(1));
        LiveAddress |= GEP && !isa<Constant>(GEP->getOperand(1));
      }
  }
  EXPECT_NE(Returns, 0u);
  EXPECT_TRUE(LiveCell);
  EXPECT_TRUE(LiveAddress);
}

TEST(EJitPreservedEntry, UsedAndCompilerUsedAreNotExecutionContexts) {
  EntryProbe P;
  auto M = P.run(R"(
@llvm.used = appending global [1 x ptr] [ptr @probe], section "llvm.metadata"
@llvm.compiler.used = appending global [1 x ptr] [ptr @probe], section "llvm.metadata"
)");
  ASSERT_NE(M, nullptr);
  expectResult(*M, true);
  EXPECT_TRUE(M->getFunction("probe")->hasExternalLinkage());
}

TEST(EJitPreservedEntry, DeadInternalCallerChainDoesNotVetoEntry) {
  EntryProbe P;
  auto M = P.run(R"(
define internal i32 @dead_inner(ptr %p) {
  %r = call i32 @probe(i8 2, ptr %p)
  ret i32 %r
}
define internal i32 @dead_outer(ptr %p) {
  %r = call i32 @dead_inner(ptr %p)
  ret i32 %r
}
)");
  ASSERT_NE(M, nullptr);
  expectResult(*M, true);
  EXPECT_EQ(M->getFunction("dead_inner"), nullptr);
  EXPECT_EQ(M->getFunction("dead_outer"), nullptr);
}

TEST(EJitPreservedEntry, RetainedForeignCallerStillVetoesEntry) {
  EntryProbe P;
  auto M = P.run(R"(
@llvm.used = appending global [2 x ptr] [ptr @probe, ptr @foreign], section "llvm.metadata"
define i32 @foreign(ptr %p) noinline !ejit.metadata !8 {
  %r = call i32 @probe(i8 2, ptr %p)
  ret i32 %r
}
!8 = !{!4}
)");
  ASSERT_NE(M, nullptr);
  expectResult(*M, false);
}

TEST(EJitPreservedEntry, RecursiveDifferentDimensionStillVetoesEntry) {
  EntryProbe P;
  auto M = P.run("", R"(
  %next = add i8 %cell, 1
  %more = icmp ult i8 %cell, 5
  br i1 %more, label %recurse, label %done
recurse:
  %ignored = call i32 @probe(i8 %next, ptr %out)
  br label %done
done:
)");
  ASSERT_NE(M, nullptr);
  std::string FinalIR;
  raw_string_ostream OS(FinalIR);
  M->print(OS, nullptr);
  SCOPED_TRACE(FinalIR);
  Function *F = M->getFunction("probe");
  ASSERT_NE(F, nullptr);
  auto DependsOn = [](Value *From, Value *Target) {
    SmallVector<Value *, 16> Work{From};
    SmallPtrSet<Value *, 32> Seen;
    unsigned Budget = 256;
    while (!Work.empty() && Budget--) {
      Value *V = Work.pop_back_val();
      if (V == Target)
        return true;
      if (!Seen.insert(V).second)
        continue;
      if (auto *I = dyn_cast<Instruction>(V))
        for (Value *Operand : I->operands())
          Work.push_back(Operand);
    }
    return false;
  };
  unsigned MarkedLoads = 0;
  bool DynamicRecursion = false, DynamicObservation = false;
  for (Instruction &I : instructions(F)) {
    if (auto *Load = dyn_cast<LoadInst>(&I))
      MarkedLoads += Load->hasMetadata(MD_EJIT_PERIOD_CONST);
    if (auto *Call = dyn_cast<CallBase>(&I)) {
      if (Call->getCalledFunction() == F) {
        auto *Next = dyn_cast<BinaryOperator>(Call->getArgOperand(0));
        DynamicRecursion |= Next && Next->getOpcode() == Instruction::Add &&
                            !isa<Constant>(Next->getOperand(0));
      }
      if (Call->getCalledFunction() &&
          Call->getCalledFunction()->getName() == "observe")
        DynamicObservation |= !isa<Constant>(Call->getArgOperand(0));
    }
    // Tail-recursion elimination and induction widening may replace the i8
    // self-call argument with an i64 (or pointer) loop-carried recurrence.
    if (auto *Phi = dyn_cast<PHINode>(&I))
      if (DependsOn(Phi, F->getArg(0))) {
        bool HasRecurrence = false, DrivesRead = false, DrivesObservation = false;
        for (Value *V : Phi->incoming_values())
          HasRecurrence |= V != Phi && DependsOn(V, Phi);
        for (Instruction &Use : instructions(F)) {
          if (auto *Load = dyn_cast<LoadInst>(&Use))
            DrivesRead |= Load->hasMetadata(MD_EJIT_PERIOD_CONST) &&
                          DependsOn(Load->getPointerOperand(), Phi);
          if (auto *Call = dyn_cast<CallBase>(&Use))
            if (Call->getCalledFunction() &&
                Call->getCalledFunction()->getName() == "observe")
              DrivesObservation |= DependsOn(Call->getArgOperand(0), Phi);
        }
        DynamicRecursion |= HasRecurrence && DrivesRead && DrivesObservation;
      }
  }
  // Return-value simplification is not evidence of an illegal field fold.
  // Check the protected read and the changing recursive dimension directly.
  EXPECT_GE(MarkedLoads, 1u);
  EXPECT_TRUE(DynamicRecursion);
  EXPECT_TRUE(DynamicObservation);
}

TEST(EJitPreservedEntry, ObservableFunctionPointerStillVetoesEntry) {
  EntryProbe P;
  auto M = P.run(R"(
@escaped = global ptr @probe
@llvm.used = appending global [1 x ptr] [ptr @probe], section "llvm.metadata"
)");
  ASSERT_NE(M, nullptr);
  expectResult(*M, false);
  ASSERT_NE(M->getGlobalVariable("escaped"), nullptr);
}

TEST(EJitPreservedEntry, RetainedInternalCallerIsNotDead) {
  EntryProbe P;
  auto M = P.run(R"(
@llvm.compiler.used = appending global [1 x ptr] [ptr @retained], section "llvm.metadata"
define internal i32 @retained(ptr %p) noinline {
  %r = call i32 @probe(i8 2, ptr %p)
  ret i32 %r
}
)");
  ASSERT_NE(M, nullptr);
  expectResult(*M, false);
}

TEST(EJitPreservedEntry, OrdinaryModeDoesNotRemoveRetentionReferences) {
  EntryProbe P;
  auto M = P.run(R"(
@llvm.used = appending global [1 x ptr] [ptr @probe], section "llvm.metadata"
)", "", false);
  ASSERT_NE(M, nullptr);
  EXPECT_NE(M->getGlobalVariable("llvm.used"), nullptr);
}

TEST(EJitPreservedEntry, SharedHelperDoesNotInheritSelectedMemberFacts) {
  EntryProbe P;
  auto M = P.run(R"(
@llvm.used = appending global [2 x ptr] [ptr @probe, ptr @foreign], section "llvm.metadata"
define internal i32 @shared(i8 %cell, ptr %out) noinline {
  %idx = zext i8 %cell to i64
  %p = getelementptr [6 x i32], ptr @cfg, i64 0, i64 %idx
  %v = load i32, ptr %p, align 4, !ejit.period_const !7
  call void @observe(i8 %cell, ptr %p)
  ret i32 %v
}
define i32 @foreign(ptr %p) noinline !ejit.metadata !8 {
  %r = call i32 @shared(i8 2, ptr %p)
  ret i32 %r
}
!8 = !{!4}
)", "  %ignored = call i32 @shared(i8 %cell, ptr %out)\n");
  ASSERT_NE(M, nullptr);
  expectResult(*M, true);
  Function *Shared = M->getFunction("shared");
  ASSERT_NE(Shared, nullptr);
  bool HasLoad = false;
  for (Instruction &I : instructions(Shared))
    HasLoad |= isa<LoadInst>(I);
  EXPECT_TRUE(HasLoad);
}
} // namespace
