//===-- EJitPreservedPointerTest.cpp
//---------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/AsmParser/Parser.h"
#include "llvm/ExecutionEngine/EJIT/EJitOptimizer.h"
#include "llvm/ExecutionEngine/EJIT/EJitFoldSnapshot.h"
#include "llvm/ExecutionEngine/EJIT/EJitPreservedFieldPass.h"
#include "llvm/ExecutionEngine/EJIT/EJitStructFieldPass.h"
#include "llvm/ExecutionEngine/Orc/LLJIT.h"
#include "llvm/ExecutionEngine/Orc/JITTargetMachineBuilder.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Target/TargetMachine.h"
#include "llvm/Transforms/Utils/Cloning.h"
#include "gtest/gtest.h"
#include <array>
#include <sstream>
#if defined(__unix__) && !defined(EJIT_FREESTANDING)
#include <sys/mman.h>
#include <unistd.h>
#endif

using namespace llvm;
using namespace llvm::ejit;

namespace {
enum class RootKind {
  Array,
  Pointer,
  Absolute,
  Bound,
  StaticPointer,
  FlattenedPointer
};

struct Probe {
  unsigned Slots;
  RootKind Root;
  bool Bounds;
  bool BigEndian;
  bool Annotated;
  bool RootAnnotated = false;
  bool RetainRoot = false;
  bool FreeSlot = true;
  alignas(64) std::array<uint8_t, 6 * 10 * 4> Data{};
  void *Pointer = Data.data();

  Probe(unsigned N, RootKind R, bool B, bool BE, bool A = true)
      : Slots(N), Root(R), Bounds(B), BigEndian(BE), Annotated(A) {
    for (unsigned Cell = 0; Cell != 6; ++Cell)
      for (unsigned Slot = 0; Slot != Slots; ++Slot)
        Data[(Cell * Slots + Slot) * 4 + (BigEndian ? 3 : 0)] = 7 + Cell;
  }

  std::string ir() const {
    std::ostringstream S;
    S << "target datalayout = \"" << (BigEndian ? 'E' : 'e')
      << "-p:64:64-i64:64-n8:16:32:64-S128\"\n"
         "%Row = type { ["
      << Slots << " x i32] }\n";
    if (Root != RootKind::Bound)
      S << "@cfg = external global "
        << (Root == RootKind::Array ? "[6 x %Row]" : "ptr")
        << ", !ejit.metadata !0\n";
    if (RetainRoot)
      S << "@llvm.used = appending global [1 x ptr] [ptr @probe], "
           "section \"llvm.metadata\"\n";
    S << "declare void @observe(i8, i16, ptr)\n";
    S << "define i32 @probe(i8 %cell, i16 %slot, ptr %object, i1 %flag) "
         "!ejit.metadata !3 {\nentry:\n"
         "  %cell64 = zext i8 %cell to i64\n";
    S << "  %phase = urem i16 %slot"
      << ", " << Slots << "\n  %s64 = zext i16 %phase to i64\n";
    if (Root == RootKind::Pointer || Root == RootKind::StaticPointer ||
        Root == RootKind::FlattenedPointer) {
      S << "  %root = load ptr, ptr @cfg";
      if (RootAnnotated)
        S << ", !" << MD_EJIT_PERIOD_CONST << " !7";
      S << '\n';
    }
    if (Root == RootKind::FlattenedPointer)
      S << "  %row = mul i64 %cell64, " << Slots
        << "\n  %index = add i64 %row, %s64\n";
    S << "  %p = getelementptr inbounds ";
    if (Root == RootKind::FlattenedPointer)
      S << "i32, ptr %root, i64 %index";
    else if (Root == RootKind::Array)
      S << "[6 x %Row], ptr @cfg, i64 0, i64 %cell64, i32 0, i64 %s64";
    else {
      S << "%Row, ptr ";
      if (Root == RootKind::Pointer || Root == RootKind::StaticPointer)
        S << "%root";
      else if (Root == RootKind::Bound)
        S << "%object";
      else
        S << "inttoptr (i64 " << reinterpret_cast<uintptr_t>(Data.data())
          << " to ptr)";
      S << ", i64 "
        << (Root == RootKind::Bound || Root == RootKind::StaticPointer ? "0"
                                                                     : "%cell64")
        << ", i32 0, i64 %s64";
    }
    S << "\n  %v = load i32, ptr %p, align 4";
    if (Annotated)
      S << ", !" << MD_EJIT_PERIOD_CONST << " !7";
    S << "\n  call void @observe(i8 %cell, i16 %slot, ptr %p)\n"
         "  ret i32 %v\n}\n!0 = !{!1";
    if (Annotated) {
      if (Root == RootKind::Array)
        for (unsigned I = 0; I != Slots; ++I)
          S << ", !" << 20 + I;
      else
        S << ", !8";
    }
    S << "}\n!1 = !{!\"ejit_group_indexed\", !\""
      << (Root == RootKind::StaticPointer ? "static" : "cell") << "\", i32 "
      << (Root == RootKind::Array ? 6 : 0)
      << "}\n"
         "!3 = !{!4, !5";
    if (FreeSlot)
      S << ", !6";
    if (Root == RootKind::Bound)
      S << ", !9";
    S << "}\n!4 = !{!\"ejit_entry\"}\n"
         "!5 = !{!\"ejit_dim\", !\"cell\", i32 0}\n"
         "!6 = !{!\"ejit_free_dim\", !\"\", i32 1}\n!7 = !{}\n"
         "!8 = !{!\"ejit_pointer_layout\", i64 "
      << (Root == RootKind::FlattenedPointer ? 4 : Slots * 4);
    for (unsigned I = 0; I != (Root == RootKind::FlattenedPointer ? 1 : Slots);
         ++I)
      S << ", !" << 40 + I;
    S << "}\n!9 = !{!\"ejit_bound_ptr\", !\"cell\", i32 2, i64 " << Slots * 4;
    if (Annotated)
      for (unsigned I = 0; I != Slots; ++I)
        S << ", !" << 40 + I;
    S << "}\n";
    for (unsigned I = 0; I != Slots; ++I)
      S << '!' << 20 + I << " = !{!\"ejit_period_const_field\", i64 " << I * 4
        << "}\n!" << 40 + I << " = !{i64 " << I * 4 << ", i64 4}\n";
    return S.str();
  }

  bool run(bool Preserve, unsigned Cell, CompileTier Tier,
           ejit::OptimizationLevel Level,
           function_ref<void(Module &, PeriodArrayRegistry &,
                             SpecializationContext &)>
               Adjust = {}) {
    LLVMContext C;
    SMDiagnostic Error;
    auto M = parseAssemblyString(ir(), Error, C);
    if (!M) {
      ADD_FAILURE() << Error.getMessage().str() << '\n' << ir();
      return false;
    }
    PeriodArrayRegistry R;
    if (Root != RootKind::Bound) {
      R.registerArray(Root == RootKind::StaticPointer ? "static" : "cell", "cfg",
                      Root == RootKind::Array ? static_cast<void *>(Data.data())
                                              : static_cast<void *>(&Pointer),
                      Root == RootKind::Array ? 6 : 0);
      if (Bounds && Root != RootKind::Array)
        EXPECT_TRUE(
            R.registerPointerPeriodBounds("cfg", Pointer, 6 * Slots * 4));
    }
    SpecializationContext Spec;
    Spec.fnName = "probe";
    Spec.dimensions.push_back({"cell", static_cast<uint8_t>(Cell)});
    Spec.tier = Tier;
    Spec.optLevel = Level;
    if (Root == RootKind::Bound)
      Spec.boundPointers.push_back(
          {Data.data() + Cell * Slots * 4, Slots * 4, 2, Cell});
    if (Adjust)
      Adjust(*M, R, Spec);
    EJitOptimizer Optimizer(R, Preserve);
    Optimizer.runPipeline(*M, Spec);
    EXPECT_FALSE(verifyModule(*M, &errs()));
    unsigned ConstantReturns = 0, Returns = 0;
    bool LiveCell = false, LiveSlot = false;
    for (Instruction &I : instructions(M->getFunction("probe"))) {
      if (const auto *Ret = dyn_cast<ReturnInst>(&I)) {
        ++Returns;
        if (const auto *Value = dyn_cast<ConstantInt>(Ret->getReturnValue())) {
          ++ConstantReturns;
          EXPECT_EQ(Value->getZExtValue(),
                    Root == RootKind::StaticPointer ? 7 : 7 + Cell);
        }
      }
      if (const auto *Call = dyn_cast<CallBase>(&I))
        if (const auto *Fn = Call->getCalledFunction())
          if (Fn->getName() == "observe") {
            LiveCell |=
                Call->getArgOperand(0) == M->getFunction("probe")->getArg(0);
            LiveSlot |=
                Call->getArgOperand(1) == M->getFunction("probe")->getArg(1);
          }
    }
    EXPECT_EQ(LiveCell, Preserve);
    EXPECT_TRUE(LiveSlot);
    Optimizer.clearAnalyses();
    return Returns && ConstantReturns == Returns;
  }
};
} // namespace

TEST(EJitPreservedPointer, MatchedPipelineMatrix) {
  for (RootKind Root : {RootKind::Array, RootKind::Pointer, RootKind::Absolute,
                        RootKind::Bound, RootKind::StaticPointer})
    for (bool Bounds : {false, true}) {
      if (Bounds && (Root == RootKind::Array || Root == RootKind::Bound))
        continue;
      for (unsigned Slots : {5u, 10u})
        for (unsigned Cell : {0u, 1u, 5u})
          for (bool BE : {false, true})
            for (CompileTier Tier :
                 {CompileTier::Baseline, CompileTier::Instrumented,
                  CompileTier::PGOUse})
              for (auto Level :
                   {ejit::OptimizationLevel::L2, ejit::OptimizationLevel::L3}) {
                // A host pointer slot is not a target-endian pointer slot.
                if (BE && (Root == RootKind::Pointer ||
                           Root == RootKind::StaticPointer))
                  continue;
                Probe P(Slots, Root, Bounds, BE);
                SCOPED_TRACE(P.ir());
                EXPECT_TRUE(P.run(false, Cell, Tier, Level));
                EXPECT_TRUE(P.run(true, Cell, Tier, Level));
              }
    }
}

TEST(EJitPreservedPointer, UnmarkedLoadsRemainLive) {
  for (RootKind Root : {RootKind::Array, RootKind::Pointer, RootKind::Bound,
                        RootKind::StaticPointer}) {
    Probe P(5, Root, true, false, false);
    EXPECT_FALSE(
        P.run(false, 1, CompileTier::Baseline, ejit::OptimizationLevel::L2));
    EXPECT_FALSE(
        P.run(true, 1, CompileTier::Baseline, ejit::OptimizationLevel::L2));
  }
}

TEST(EJitPreservedPointer, MarkedRootPipelineMatrix) {
  for (RootKind Root : {RootKind::Pointer, RootKind::StaticPointer})
    for (bool Bounds : {false, true})
      for (unsigned Cell : {0u, 1u, 5u})
        for (CompileTier Tier : {CompileTier::Baseline, CompileTier::Instrumented,
                                 CompileTier::PGOUse})
          for (auto Level : {ejit::OptimizationLevel::L2,
                              ejit::OptimizationLevel::L3}) {
            Probe P(5, Root, Bounds, false);
            P.RootAnnotated = true;
            EXPECT_TRUE(P.run(true, Cell, Tier, Level));
          }
}

namespace {
static std::unique_ptr<Module> parseValueIR(LLVMContext &C, StringRef IR) {
  SMDiagnostic Error;
  auto M = parseAssemblyString(IR, Error, C);
  if (!M)
    Error.print("preserved-value", errs());
  return M;
}

static SpecializationContext valueContext(uint8_t Cell = 0) {
  SpecializationContext S;
  S.fnName = "value";
  S.dimensions.push_back({"cell", Cell});
  return S;
}

static void tagValueSnapshot(Module &M) {
  auto &C = M.getContext();
  for (Instruction &I : instructions(M.getFunction("value")))
    if (auto *LI = dyn_cast<LoadInst>(&I))
      LI->setMetadata(FoldSnapshotSiteMD, MDNode::get(C, {
          ConstantAsMetadata::get(ConstantInt::get(Type::getInt64Ty(C), 1)),
          MDString::get(C, "value"), MDString::get(C, "global:cfg")}));
}

static std::optional<uint64_t> pointerBits(Value *V) {
  if (isa<ConstantPointerNull>(V))
    return 0;
  auto *CE = dyn_cast<ConstantExpr>(V);
  if (!CE || CE->getOpcode() != Instruction::IntToPtr)
    return std::nullopt;
  auto *Bits = dyn_cast<ConstantInt>(CE->getOperand(0));
  return Bits ? std::optional<uint64_t>(Bits->getZExtValue()) : std::nullopt;
}

static std::string rootValueIR(bool Marked, bool Static) {
  return std::string(R"(
    target datalayout = "e-p:64:64-i64:64"
    @cfg = external global ptr, !ejit.metadata !0
    declare void @observe(i8, i16, ptr)
    define ptr @value(i8 %cell, i16 %slot) !ejit.metadata !2 {
      %p = load ptr, ptr @cfg, align 8)") +
      (Marked ? ", !ejit.period_const !7" : "") + R"(
      call void @observe(i8 %cell, i16 %slot, ptr %p)
      ret ptr %p
    }
    !0 = !{!1}
    !1 = !{!)" + (Static ? std::string("\"ejit_group\", !\"static\"")
                         : std::string("\"ejit_group_indexed\", !\"cell\", i32 0")) + R"(}
    !2 = !{!3, !4, !5}
    !3 = !{!"ejit_entry"}
    !4 = !{!"ejit_dim", !"cell", i32 0}
    !5 = !{!"ejit_free_dim", !"", i32 1}
    !7 = !{}
  )";
}
} // namespace

TEST(EJitPreservedPointer, AuthorizedRootValuesIncludeNullAndKeepDimensions) {
  for (bool Static : {false, true})
    for (bool Marked : {false, true})
      for (unsigned Cell : {0u, 1u, 5u})
        for (bool Null : {false, true}) {
          LLVMContext C;
          auto M = parseValueIR(C, rootValueIR(Marked, Static));
          ASSERT_TRUE(M);
          uint32_t Object = 37;
          void *Slot = Null ? nullptr : &Object;
          PeriodArrayRegistry R;
          if (Static)
            R.registerStaticVar("cfg", &Slot);
          else
            R.registerArray("cell", "cfg", &Slot, 0);
          EJitPreservedFieldPass P(R);
          P.setPreservedDimensions(valueContext(Cell));
          EJitFoldSnapshot Snapshot;
          Snapshot.budget = 1024 * 1024;
          tagValueSnapshot(*M);
          P.valueCapture = &Snapshot;
          P.initFromModule(*M);
          FunctionAnalysisManager AM;
          Function &F = *M->getFunction("value");
          P.run(F, AM);
          ASSERT_FALSE(verifyModule(*M, &errs()));
          auto Bits = pointerBits(cast<ReturnInst>(F.back().getTerminator())
                                      ->getReturnValue());
          EXPECT_TRUE(Bits.has_value());
          EXPECT_EQ(Snapshot.fields.size(), 1u);
          EXPECT_TRUE(Snapshot.complete);
          if (Bits)
            EXPECT_EQ(*Bits, reinterpret_cast<uintptr_t>(Slot));
          for (Instruction &I : instructions(F))
            if (auto *Call = dyn_cast<CallBase>(&I)) {
              EXPECT_EQ(Call->getArgOperand(0), F.getArg(0));
              EXPECT_EQ(Call->getArgOperand(1), F.getArg(1));
            }
        }
}

TEST(EJitPreservedPointer, RootValueRequiresRegistrationAndSlotBounds) {
  for (bool Marked : {false, true})
    for (unsigned Case = 0; Case != 9; ++Case) {
      SCOPED_TRACE(Case);
      LLVMContext C;
      auto M = parseValueIR(C, rootValueIR(Marked, false));
      ASSERT_TRUE(M);
      uint32_t Object = 37;
      void *Slot = &Object;
      PeriodArrayRegistry R;
      auto Spec = valueContext();
      if (Case != 0)
        R.registerArray(Case >= 7 ? "trp" : "cell", "cfg", &Slot, 0);
      if (Case >= 7) {
        auto *Group = cast<MDNode>(M->getGlobalVariable("cfg")
                                       ->getMetadata(MD_EJIT_METADATA)
                                       ->getOperand(0));
        Group->replaceOperandWith(1, MDString::get(C, "trp"));
        if (Case == 8)
          Spec.dimensions.push_back({"trp", 1});
      }
      if (Case == 1)
        Spec.dimensions.clear();
      if (Case == 2)
        ASSERT_TRUE(R.registerPointerPeriodBounds("slot_alias", &Slot, 1));
      for (Instruction &I : instructions(M->getFunction("value")))
        if (auto *LI = dyn_cast<LoadInst>(&I)) {
          if (Case == 3)
            LI->setVolatile(true);
          if (Case == 4)
            LI->setAtomic(AtomicOrdering::Monotonic);
          if (Case == 5) {
            IRBuilder<> B(LI);
            LI->setOperand(0,
                           B.CreateGEP(B.getInt8Ty(), LI->getPointerOperand(),
                                       B.getInt64(1)));
          }
        }
      if (Case == 6)
        M->setDataLayout("E-p:64:64-i64:64");
      EJitPreservedFieldPass P(R);
      P.setPreservedDimensions(Spec);
      P.initFromModule(*M);
      FunctionAnalysisManager AM;
      P.run(*M->getFunction("value"), AM);
      EXPECT_EQ(
          pointerBits(
              cast<ReturnInst>(M->getFunction("value")->back().getTerminator())
                  ->getReturnValue())
              .has_value(), Case == 1 || Case >= 7);
      EXPECT_FALSE(verifyModule(*M, &errs()));
    }
}

TEST(EJitPreservedPointer, LegacyRootDoesNotRequireEntryPeriodDimension) {
  for (bool Marked : {false, true})
    for (bool Preserve : {false, true})
      for (bool EmptyContext : {false, true})
        for (auto Level : {ejit::OptimizationLevel::L2,
                           ejit::OptimizationLevel::L3}) {
          LLVMContext C;
          auto M = parseValueIR(C, rootValueIR(Marked, false));
          ASSERT_TRUE(M);
          auto *Group = cast<MDNode>(M->getGlobalVariable("cfg")
                                        ->getMetadata(MD_EJIT_METADATA)
                                        ->getOperand(0));
          Group->replaceOperandWith(1, MDString::get(C, "trp"));
          uint32_t Data[8]{};
          void *Slot = Data;
          PeriodArrayRegistry R;
          R.registerArray("trp", "cfg", &Slot, 0);
          Function *F = M->getFunction("value");
          for (Instruction &I : instructions(F))
            if (auto *Call = dyn_cast<CallBase>(&I)) {
              IRBuilder<> B(Call);
              Call->setArgOperand(2, B.CreateGEP(B.getInt32Ty(),
                  Call->getArgOperand(2), B.CreateZExt(F->getArg(0),
                                                     B.getInt64Ty())));
            }
          auto Spec = valueContext(5);
          if (EmptyContext)
            Spec.dimensions.clear();
          Spec.optLevel = Level;
          EJitOptimizer O(R, Preserve);
          O.runPipeline(*M, Spec);
          ASSERT_FALSE(verifyModule(*M, &errs()));
          auto Bits = pointerBits(cast<ReturnInst>(F->back().getTerminator())
                                      ->getReturnValue());
          ASSERT_TRUE(Bits.has_value()) << "preserved=" << Preserve;
          EXPECT_EQ(*Bits, reinterpret_cast<uintptr_t>(Slot));
          for (Instruction &I : instructions(F)) {
            EXPECT_FALSE(isa<LoadInst>(I));
            if (auto *Call = dyn_cast<CallBase>(&I)) {
              EXPECT_EQ(Call->getArgOperand(0) == F->getArg(0),
                        Preserve || EmptyContext);
              EXPECT_EQ(isa<Constant>(Call->getArgOperand(2)),
                        !Preserve && !EmptyContext);
            }
          }
        }
}

TEST(EJitPreservedPointer, LegacyMissingPeriodFieldContracts) {
  for (bool Preserve : {false, true})
    for (bool Helper : {false, true})
      for (bool Bounds : {false, true})
        for (unsigned IndexKind = 0; IndexKind != 4; ++IndexKind)
          for (bool Marked : {false, true}) {
            SCOPED_TRACE(::testing::Message()
                         << Preserve << ',' << Helper << ',' << Bounds << ','
                         << IndexKind << ',' << Marked);
            LLVMContext C;
            std::string IR = R"(
              target datalayout = "e-p:64:64-i64:64"
              @cfg = external global ptr, !ejit.metadata !0
              declare void @observe(i8, i16, ptr)
              define i32 @value(i8 %cell, i16 %slot) !ejit.metadata !2 {
                %root = load ptr, ptr @cfg, align 8
                %cell64 = zext i8 %cell to i64
                %phase = urem i16 %slot, 5
                %slot64 = zext i16 %phase to i64
            )";
            StringRef Index = IndexKind == 0 ? "3"
                               : IndexKind == 1 ? "%cell64" : "%slot64";
            if (Helper)
              IR += "  %v = call i32 @helper(ptr %root, i64 " +
                    Index.str() + ")\n";
            else
              IR += "  %p = getelementptr i32, ptr %root, i64 " +
                    Index.str() + "\n  %v = load i32, ptr %p, align 4" +
                    (Marked ? ", !ejit.period_const !7\n" : "\n");
            IR += R"(
                %live = getelementptr i32, ptr %root, i64 %cell64
                call void @observe(i8 %cell, i16 %slot, ptr %live)
                ret i32 %v
              }
            )";
            if (Helper)
              IR += R"(
                define internal i32 @helper(ptr %root, i64 %index) noinline {
                  %p = getelementptr i32, ptr %root, i64 %index
                  %v = load i32, ptr %p, align 4)" +
                    std::string(Marked ? ", !ejit.period_const !7\n" : "\n") +
                    "  ret i32 %v\n}\n";
            IR += R"(
              !0 = !{!1, !8}
              !1 = !{!"ejit_group_indexed", !"trp", i32 0}
              !2 = !{!3, !4)" + std::string(IndexKind == 3 ? ", !5" : "") + R"(}
              !3 = !{!"ejit_entry"}
              !4 = !{!"ejit_dim", !"cell", i32 0}
              !5 = !{!"ejit_free_dim", !"", i32 1}
              !7 = !{}
              !8 = !{!"ejit_pointer_layout", i64 4)";
            IR += Marked ? ", !9}\n!9 = !{i64 0, i64 4}\n" : "}\n";
            auto M = parseValueIR(C, IR);
            ASSERT_TRUE(M) << IR;
            uint32_t Data[8] = {7, 8, 9, 10, 11, 12, 13, 14};
            if (IndexKind == 3)
              std::fill(std::begin(Data), std::end(Data), 17u);
            void *Slot = Data;
            PeriodArrayRegistry R;
            R.registerArray("trp", "cfg", &Slot, 0);
            if (Bounds)
              ASSERT_TRUE(R.registerPointerPeriodBounds("cfg", Data,
                                                       sizeof(Data)));
            EJitOptimizer O(R, Preserve);
            O.runPipeline(*M, valueContext(5));
            ASSERT_FALSE(verifyModule(*M, &errs()));
            Function *F = M->getFunction("value");
            auto *Result = dyn_cast<ConstantInt>(
                cast<ReturnInst>(F->back().getTerminator())->getReturnValue());
            // Legacy does not fold this non-inlined helper fixture. Preserved
            // closure facts also support its fixed/real argument addresses.
            const bool Expected = Marked && !Bounds &&
                (Helper ? Preserve && IndexKind < 2 : IndexKind != 2);
            EXPECT_EQ(Result != nullptr, Expected);
            if (Result)
              EXPECT_EQ(Result->getZExtValue(),
                        IndexKind == 0 ? 10u : IndexKind == 1 ? 12u : 17u);
            for (Instruction &I : instructions(F))
              if (auto *Call = dyn_cast<CallBase>(&I))
                if (Call->getCalledFunction()->getName() == "observe") {
                  EXPECT_EQ(Call->getArgOperand(0) == F->getArg(0), Preserve);
                  EXPECT_EQ(isa<Constant>(Call->getArgOperand(2)), !Preserve);
                }
          }
}

TEST(EJitPreservedPointer, FreeDimWitnessCannotFreezePointerSelection) {
  LLVMContext C;
  auto M = parseValueIR(C, R"(
    target datalayout = "e-p:64:64"
    @cfg = external global [2 x ptr], !ejit.metadata !0
    define ptr @value(i8 %cell, i16 %slot) !ejit.metadata !2 {
      %idx = and i16 %slot, 1
      %wide = zext i16 %idx to i64
      %addr = getelementptr [2 x ptr], ptr @cfg, i64 0, i64 %wide
      %p = load ptr, ptr %addr, !ejit.period_const !7
      ret ptr %p
    }
    !0 = !{!1}
    !1 = !{!"ejit_group", !"static"}
    !2 = !{!3, !4, !5}
    !3 = !{!"ejit_entry"}
    !4 = !{!"ejit_dim", !"cell", i32 0}
    !5 = !{!"ejit_free_dim", !"", i32 1}
    !7 = !{}
  )");
  ASSERT_TRUE(M);
  uint32_t Objects[2] = {37, 59};
  void *Slots[2] = {&Objects[0], &Objects[1]};
  PeriodArrayRegistry R;
  R.registerStaticVar("cfg", Slots);
  EJitPreservedFieldPass P(R);
  P.setPreservedDimensions(valueContext());
  P.initFromModule(*M);
  FunctionAnalysisManager AM;
  P.run(*M->getFunction("value"), AM);
  EXPECT_FALSE(pointerBits(cast<ReturnInst>(M->getFunction("value")->back()
                                              .getTerminator())
                               ->getReturnValue()).has_value());
}

TEST(EJitPreservedPointer, MissingEntryPeriodCannotFreezeFreeDimPointer) {
  for (bool ActualIndex : {false, true}) {
    LLVMContext C;
    auto M = parseValueIR(C, R"(
      target datalayout = "e-p:64:64"
      @cfg = external global ptr, !ejit.metadata !0
      define ptr @value(i8 %cell, i16 %slot) !ejit.metadata !2 {
        %root = load ptr, ptr @cfg
        %idx = and i16 %slot, 1
        %wide = zext i16 %idx to i64
        %addr = getelementptr ptr, ptr %root, i64 %wide
        %p = load ptr, ptr %addr, !ejit.period_const !7
        ret ptr %p
      }
      !0 = !{!1, !8}
      !1 = !{!"ejit_group_indexed", !"trp", i32 0}
      !2 = !{!3, !4, !5}
      !3 = !{!"ejit_entry"}
      !4 = !{!"ejit_dim", !"cell", i32 0}
      !5 = !{!"ejit_free_dim", !"", i32 1}
      !7 = !{}
      !8 = !{!"ejit_pointer_layout", i64 8, !9}
      !9 = !{i64 0, i64 8}
    )");
    ASSERT_TRUE(M);
    uint32_t Objects[2] = {37, 59};
    void *Pointers[2] = {&Objects[0], &Objects[1]};
    void *Slot = Pointers;
    PeriodArrayRegistry R;
    R.registerArray("trp", "cfg", &Slot, 0);
    Function *F = M->getFunction("value");
    if (ActualIndex)
      for (Instruction &I : instructions(F))
        if (I.getName() == "addr") {
          IRBuilder<> B(&I);
          I.setOperand(1, B.CreateZExt(F->getArg(0), B.getInt64Ty()));
        }
    EJitOptimizer O(R, true);
    O.runPipeline(*M, valueContext(1));
    ASSERT_FALSE(verifyModule(*M, &errs()));
    auto Bits = pointerBits(cast<ReturnInst>(F->back().getTerminator())
                                ->getReturnValue());
    EXPECT_EQ(Bits.has_value(), ActualIndex);
    if (Bits)
      EXPECT_EQ(*Bits, reinterpret_cast<uintptr_t>(&Objects[1]));
  }
}

TEST(EJitPreservedPointer, MissingEntryPeriodRetainsRootValidation) {
  for (unsigned Case = 0; Case != 6; ++Case) {
    SCOPED_TRACE(Case);
    Probe P(5, RootKind::Pointer, false, false);
    EXPECT_FALSE(P.run(
        true, 5, CompileTier::PGOUse, ejit::OptimizationLevel::L3,
        [&](Module &M, PeriodArrayRegistry &R, SpecializationContext &) {
          auto &C = M.getContext();
          auto *GV = M.getGlobalVariable("cfg");
          auto *Layout = GV->getMetadata(MD_EJIT_METADATA)->getOperand(1).get();
          GV->setName("legacy_cfg");
          R.registerArray(Case == 2 ? "wrong" : "trp", "legacy_cfg",
                          &P.Pointer, Case == 3 ? 6 : 0);
          SmallVector<Metadata *, 3> TagOps{
              MDString::get(C, "ejit_group_indexed"), MDString::get(C, "trp")};
          if (Case != 4)
            TagOps.push_back(ConstantAsMetadata::get(
                ConstantInt::get(Type::getInt32Ty(C), 0)));
          auto *Tag = MDNode::get(C, TagOps);
          SmallVector<Metadata *, 3> Groups{Tag, Layout};
          if (Case == 1)
            Groups.push_back(Tag);
          GV->setMetadata(MD_EJIT_METADATA, MDNode::get(C, Groups));
          if (Case == 0)
            M.setDataLayout("E-p:64:64-i64:64");
          if (Case == 5)
            ASSERT_TRUE(R.registerPointerPeriodBounds("slot_alias", &P.Pointer, 1));
        }));
  }
}

TEST(EJitPreservedPointer, MalformedPointerSlotRegistrationStaysLive) {
  for (unsigned Case = 0; Case != 3; ++Case) {
    LLVMContext C;
    auto M = parseValueIR(C, rootValueIR(true, false));
    ASSERT_TRUE(M);
    SmallVector<Metadata *, 4> Tag{MDString::get(C, "ejit_group_indexed"),
                                  MDString::get(C, "cell")};
    if (Case == 1)
      Tag.push_back(MDString::get(C, "invalid"));
    if (Case == 2) {
      Tag.push_back(ConstantAsMetadata::get(ConstantInt::get(Type::getInt32Ty(C), 0)));
      Tag.push_back(MDString::get(C, "extra"));
    }
    M->getGlobalVariable("cfg")->setMetadata(
        MD_EJIT_METADATA, MDNode::get(C, MDNode::get(C, Tag)));
    uint32_t Object = 1;
    void *Slot = &Object;
    PeriodArrayRegistry R;
    R.registerArray("cell", "cfg", &Slot, 0);
    EJitPreservedFieldPass P(R);
    P.setPreservedDimensions(valueContext());
    P.initFromModule(*M);
    FunctionAnalysisManager AM;
    P.run(*M->getFunction("value"), AM);
    EXPECT_FALSE(pointerBits(cast<ReturnInst>(M->getFunction("value")
        ->back().getTerminator())->getReturnValue()).has_value());
  }
}

TEST(EJitPreservedPointer, FoldedPointerUpdatesCallerFirstHelperAlias) {
  LLVMContext C;
  auto M = parseValueIR(C, R"(
    target datalayout = "e-p:64:64"
    @cfg = external global ptr, !ejit.metadata !0
    define i32 @value(i8 %cell) !ejit.metadata !2 {
      %p = load ptr, ptr @cfg, !ejit.period_const !7
      %v = call i32 @helper(ptr %p)
      ret i32 %v
    }
    define internal i32 @helper(ptr %borrowed) {
      %v = load i32, ptr %borrowed, !ejit.period_const !7
      ret i32 %v
    }
    !0 = !{!1, !8}
    !1 = !{!"ejit_group", !"static"}
    !2 = !{!3, !4}
    !3 = !{!"ejit_entry"}
    !4 = !{!"ejit_dim", !"cell", i32 0}
    !7 = !{}
    !8 = !{!"ejit_pointer_layout", i64 4, !9}
    !9 = !{i64 0, i64 4}
  )");
  ASSERT_TRUE(M);
  uint32_t Object = 37;
  void *Slot = &Object;
  PeriodArrayRegistry R;
  R.registerStaticVar("cfg", &Slot);
  ASSERT_TRUE(R.registerPointerPeriodBounds("cfg", &Object, sizeof(Object)));
  EJitPreservedFieldPass P(R);
  P.setPreservedDimensions(valueContext());
  P.initFromModule(*M);
  FunctionAnalysisManager AM;
  P.run(*M->getFunction("value"), AM);
  for (Instruction &I : instructions(M->getFunction("value")))
    if (auto *Call = dyn_cast<CallBase>(&I))
      EXPECT_TRUE(isa<LoadInst>(Call->getArgOperand(0)));
  P.run(*M->getFunction("helper"), AM);
  auto *Folded = dyn_cast<ConstantInt>(cast<ReturnInst>(
      M->getFunction("helper")->back().getTerminator())->getReturnValue());
  ASSERT_NE(Folded, nullptr);
  EXPECT_EQ(Folded->getZExtValue(), 37u);
  P.run(*M->getFunction("value"), AM);
  for (Instruction &I : instructions(M->getFunction("value")))
    if (auto *Call = dyn_cast<CallBase>(&I))
      EXPECT_EQ(pointerBits(Call->getArgOperand(0)),
                reinterpret_cast<uintptr_t>(&Object));
  EXPECT_FALSE(verifyModule(*M, &errs()));
}

TEST(EJitPreservedPointer, WideIntegerFieldsUseTargetBytes) {
  for (bool Big : {false, true})
    for (unsigned Width : {65u, 127u, 128u})
      for (unsigned Cell : {0u, 1u, 5u}) {
        LLVMContext C;
        std::string Ty = "i" + std::to_string(Width);
        std::string IR = std::string("target datalayout = \"") +
            (Big ? "E" : "e") + R"(-p:64:64-i128:128"
          @cfg = external global [6 x i128], !ejit.metadata !0
          define )" + Ty + R"( @value(i8 %cell) !ejit.metadata !2 {
            %idx = zext i8 %cell to i64
            %p = getelementptr [6 x i128], ptr @cfg, i64 0, i64 %idx
            %v = load )" + Ty + R"(, ptr %p, !ejit.period_const !5
            ret )" + Ty + R"( %v
          }
          !0 = !{!1}
          !1 = !{!"ejit_group_indexed", !"cell", i32 6}
          !2 = !{!3, !4}
          !3 = !{!"ejit_entry"}
          !4 = !{!"ejit_dim", !"cell", i32 0}
          !5 = !{}
        )";
        auto M = parseValueIR(C, IR);
        ASSERT_TRUE(M);
        uint8_t Data[6 * 16] = {};
        const unsigned Bytes = (Width + 7) / 8;
        APInt Expected(Width, 0);
        for (unsigned I = 0; I != Bytes; ++I) {
          uint8_t Byte = 0x13u + I + Cell;
          Data[Cell * 16 + (Big ? Bytes - 1 - I : I)] = Byte;
          Expected |= APInt(Width, Byte).shl(I * 8);
        }
        PeriodArrayRegistry R;
        R.registerArray("cell", "cfg", Data, 6);
        EJitPreservedFieldPass P(R);
        P.setPreservedDimensions(valueContext(Cell));
        EJitFoldSnapshot Snapshot;
        Snapshot.budget = 1024 * 1024;
        tagValueSnapshot(*M);
        P.valueCapture = &Snapshot;
        P.initFromModule(*M);
        FunctionAnalysisManager AM;
        P.run(*M->getFunction("value"), AM);
        auto *V = dyn_cast<ConstantInt>(cast<ReturnInst>(
            M->getFunction("value")->back().getTerminator())->getReturnValue());
        ASSERT_NE(V, nullptr);
        EXPECT_EQ(V->getValue(), Expected);
        ASSERT_EQ(Snapshot.fields.size(), 1u);
        EXPECT_TRUE(Snapshot.complete);
        EXPECT_EQ(Snapshot.fields.front().type, Ty);
        EXPECT_FALSE(Snapshot.fields.front().value.empty());
        EXPECT_FALSE(verifyModule(*M, &errs()));
      }
}

TEST(EJitPreservedPointer, PointerFieldsKeepPerCellValuesAndBorrowLifetime) {
  for (bool Borrowed : {false, true})
    for (bool Equal : {false, true})
      for (unsigned Cell : {0u, 1u, 5u})
        for (bool Valid : {false, true}) {
          LLVMContext C;
          const std::string IR = std::string(R"(
            target datalayout = "e-p:64:64"
            @cfg = external global [6 x ptr], !ejit.metadata !0
            define ptr @value(i8 %cell, ptr %object) !ejit.metadata !2 {
          )") + (Borrowed ? "%addr = getelementptr i8, ptr %object, i64 0\n"
                           : "%idx = zext i8 %cell to i64\n"
                             "%addr = getelementptr [6 x ptr], ptr @cfg, i64 0, i64 %idx\n") + R"(
              %p = load ptr, ptr %addr, !ejit.period_const !7
              ret ptr %p
            }
            !0 = !{!1}
            !1 = !{!"ejit_group_indexed", !"cell", i32 6}
            !2 = !{!3, !4, !5}
            !3 = !{!"ejit_entry"}
            !4 = !{!"ejit_dim", !"cell", i32 0}
            !5 = !{!"ejit_bound_ptr", !"cell", i32 1, i64 8, !6}
            !6 = !{i64 0, i64 8}
            !7 = !{}
          )";
          auto M = parseValueIR(C, IR);
          ASSERT_TRUE(M);
          uint32_t Objects[6] = {};
          void *Slots[6];
          for (unsigned I = 0; I != 6; ++I)
            Slots[I] = &Objects[Equal ? 0 : I];
          PeriodArrayRegistry R;
          R.registerArray("cell", "cfg", Slots, 6);
          auto Spec = valueContext(Cell);
          if (Borrowed)
            Spec.boundPointers.push_back(
                {reinterpret_cast<const uint8_t *>(&Slots[Cell]),
                 Valid ? 8u : 4u, 1, Cell});
          else if (!Valid)
            Spec.dimensions.clear();
          EJitPreservedFieldPass P(R, Spec.boundPointers, Spec.fnName);
          P.setPreservedDimensions(Spec);
          P.initFromModule(*M);
          FunctionAnalysisManager AM;
          P.run(*M->getFunction("value"), AM);
          auto Bits = pointerBits(cast<ReturnInst>(M->getFunction("value")
              ->back().getTerminator())->getReturnValue());
          EXPECT_EQ(Bits.has_value(), Valid);
          if (Valid && Bits)
            EXPECT_EQ(*Bits, reinterpret_cast<uintptr_t>(Slots[Cell]));
          EXPECT_FALSE(verifyModule(*M, &errs()));
        }
}

TEST(EJitPreservedPointer, WideReadsRejectShortObjects) {
  LLVMContext C;
  auto M = parseValueIR(C, R"(
    target datalayout = "e-p:64:64-i128:128"
    @cfg = external global [15 x i8], !ejit.metadata !0
    define i128 @value(i8 %cell) !ejit.metadata !2 {
      %v = load i128, ptr @cfg, align 1, !ejit.period_const !7
      ret i128 %v
    }
    !0 = !{!1}
    !1 = !{!"ejit_group", !"static"}
    !2 = !{!3, !4}
    !3 = !{!"ejit_entry"}
    !4 = !{!"ejit_dim", !"cell", i32 0}
    !7 = !{}
  )");
  ASSERT_TRUE(M);
  uint8_t Bytes[15] = {};
  PeriodArrayRegistry R;
  R.registerStaticVar("cfg", Bytes);
  EJitPreservedFieldPass P(R);
  P.setPreservedDimensions(valueContext());
  P.initFromModule(*M);
  FunctionAnalysisManager AM;
  P.run(*M->getFunction("value"), AM);
  EXPECT_TRUE(isa<LoadInst>(cast<ReturnInst>(M->getFunction("value")
      ->back().getTerminator())->getReturnValue()));
}

TEST(EJitPreservedPointer, PhiPointerResultsRequireEqualLiveAlternatives) {
  for (bool DimensionBranch : {false, true})
    for (bool Equal : {false, true}) {
      LLVMContext C;
      std::string IR = std::string(R"(
        target datalayout = "e-p:64:64"
        @cfg = external global [2 x ptr], !ejit.metadata !0
        define ptr @value(i8 %cell, i16 %slot) !ejit.metadata !2 {
      )") + (DimensionBranch ? "%cond = icmp eq i8 %cell, 0\n"
                              : "%cond = icmp eq i16 %slot, 0\n") + R"(
          br i1 %cond, label %a, label %b
        a:
          br label %join
        b:
          br label %join
        join:
          %idx = phi i64 [0, %a], [1, %b]
          %addr = getelementptr [2 x ptr], ptr @cfg, i64 0, i64 %idx
          %p = load ptr, ptr %addr, !ejit.period_const !7
          ret ptr %p
        }
        !0 = !{!1}
        !1 = !{!"ejit_group", !"static"}
        !2 = !{!3, !4, !5}
        !3 = !{!"ejit_entry"}
        !4 = !{!"ejit_dim", !"cell", i32 0}
        !5 = !{!"ejit_free_dim", !"", i32 1}
        !7 = !{}
      )";
      auto M = parseValueIR(C, IR);
      ASSERT_TRUE(M);
      uint32_t Objects[2] = {37, 37};
      void *Slots[2] = {&Objects[0], &Objects[Equal ? 0 : 1]};
      PeriodArrayRegistry R;
      R.registerStaticVar("cfg", Slots);
      EJitPreservedFieldPass P(R);
      P.setPreservedDimensions(valueContext());
      P.initFromModule(*M);
      FunctionAnalysisManager AM;
      P.run(*M->getFunction("value"), AM);
      auto Bits = pointerBits(cast<ReturnInst>(M->getFunction("value")
          ->back().getTerminator())->getReturnValue());
      EXPECT_EQ(Bits.has_value(), Equal || DimensionBranch);
      if (Bits)
        EXPECT_EQ(*Bits, reinterpret_cast<uintptr_t>(&Objects[0]));
      EXPECT_FALSE(verifyModule(*M, &errs()));
    }
}

TEST(EJitPreservedPointer, StaticPointerBoundariesStayRejected) {
  for (unsigned Case = 0; Case != 12; ++Case) {
    SCOPED_TRACE(Case);
    Probe P(5, RootKind::StaticPointer, false, false);
    EXPECT_FALSE(P.run(
        true, 5, CompileTier::PGOUse, ejit::OptimizationLevel::L3,
        [&](Module &M, PeriodArrayRegistry &R, SpecializationContext &Spec) {
          auto *GV = M.getGlobalVariable("cfg");
          auto *MD = GV->getMetadata(MD_EJIT_METADATA);
          if (Case == 0) {
            P.Pointer = nullptr;
          } else if (Case == 1) {
            ASSERT_TRUE(R.registerPointerPeriodBounds("cfg", P.Pointer, 4));
          } else if (Case == 2) {
            GV->setMetadata(MD_EJIT_METADATA,
                            MDNode::get(M.getContext(), MD->getOperand(0).get()));
          } else if (Case == 3) {
            for (Instruction &I : instructions(M.getFunction("probe")))
              if (I.getName() == "p")
                I.setOperand(1, ConstantInt::get(Type::getInt64Ty(M.getContext()), 1));
          } else if (Case == 4) {
            GV->setName("cfg_nonzero");
            auto *Tag = MDNode::get(
                M.getContext(),
                {MDString::get(M.getContext(), "ejit_group_indexed"),
                 MDString::get(M.getContext(), "static"),
                 ConstantAsMetadata::get(ConstantInt::get(
                     Type::getInt32Ty(M.getContext()), 6))});
            GV->setMetadata(MD_EJIT_METADATA,
                            MDNode::get(M.getContext(), {Tag, MD->getOperand(1).get()}));
            R.registerArray("static", "cfg_nonzero", &P.Pointer, 6);
          } else if (Case == 5) {
            GV->setName("cfg_wrong_period");
            R.registerArray("other", "cfg_wrong_period", &P.Pointer, 0);
          } else if (Case == 6) {
            ASSERT_TRUE(R.registerPointerPeriodBounds("root_slot", &P.Pointer, 1));
          } else if (Case == 7) {
            GV->setName("cfg_wrong_count");
            R.registerArray("static", "cfg_wrong_count", &P.Pointer, 6);
          } else if (Case == 8) {
            GV->setName("cfg_wrong_shape");
            R.registerStaticVar("cfg_wrong_shape", &P.Pointer);
          } else if (Case == 9) {
            auto *Tag = MDNode::get(
                M.getContext(), {MDString::get(M.getContext(), "ejit_group_indexed"),
                                 MDString::get(M.getContext(), "static")});
            GV->setMetadata(MD_EJIT_METADATA,
                            MDNode::get(M.getContext(), {Tag, MD->getOperand(1).get()}));
          } else if (Case == 10) {
            Spec.dimensions.push_back({"static", 1});
            for (Instruction &I : instructions(M.getFunction("probe")))
              if (I.getName() == "p")
                I.setOperand(1, ConstantInt::get(Type::getInt64Ty(M.getContext()), 1));
          } else {
            auto *Tag = MDNode::get(
                M.getContext(), {MDString::get(M.getContext(), "ejit_group_indexed"),
                                 MDString::get(M.getContext(), "other"),
                                 ConstantAsMetadata::get(ConstantInt::get(
                                     Type::getInt32Ty(M.getContext()), 0))});
            GV->setMetadata(MD_EJIT_METADATA,
                            MDNode::get(M.getContext(), {Tag, MD->getOperand(1).get()}));
          }
        }));
  }
}

TEST(EJitPreservedPointer, RejectionsKeepLoadsAndLiveArguments) {
  for (RootKind Root : {RootKind::Pointer, RootKind::Absolute})
    for (unsigned Case = 0; Case != 10; ++Case) {
      SCOPED_TRACE(unsigned(Root));
      SCOPED_TRACE(Case);
      Probe P(5, Root, false, false);
      auto Adjust = [&](Module &M, PeriodArrayRegistry &R,
                        SpecializationContext &Spec) {
        Function *F = M.getFunction("probe");
        GlobalVariable *GV = M.getGlobalVariable("cfg");
        if (Case == 0)
          Spec.dimensions.clear();
        else if (Case == 1)
          P.Pointer = nullptr;
        else if (Case == 2)
          ASSERT_TRUE(R.registerPointerPeriodBounds("cfg", P.Pointer, 20));
        else if (Case == 3) {
          ASSERT_TRUE(R.registerPointerPeriodBounds("cfg", P.Pointer, 120));
          P.Pointer = P.Data.data() + 4;
        } else if (Case == 4) {
          MDNode *MD = F->getMetadata(MD_EJIT_METADATA);
          F->setMetadata(
              MD_EJIT_METADATA,
              MDNode::get(M.getContext(),
                          {MD->getOperand(0).get(), MD->getOperand(1).get()}));
        } else if (Case == 5) {
          GV->setMetadata(MD_EJIT_METADATA, nullptr);
        } else if (Case == 6 || Case == 7) {
          for (Instruction &I : instructions(F))
            if (auto *LI = dyn_cast<LoadInst>(&I))
              if (LI->getType()->isIntegerTy()) {
                if (Case == 6)
                  LI->setVolatile(true);
                else
                  LI->setAtomic(AtomicOrdering::Monotonic);
              }
        } else {
          auto *Alias = new GlobalVariable(M, GV->getValueType(), false,
                                           GlobalValue::ExternalLinkage,
                                           nullptr, "cfg_alias");
          Alias->setMetadata(MD_EJIT_METADATA,
                             GV->getMetadata(MD_EJIT_METADATA));
          R.registerArray("cell", "cfg_alias", &P.Pointer, 0);
          if (Case == 9)
            ASSERT_TRUE(R.registerPointerPeriodBounds("cfg", P.Pointer, 20));
        }
      };
      EXPECT_FALSE(P.run(true, 1, CompileTier::Baseline,
                         ejit::OptimizationLevel::L2, Adjust));
    }
}

TEST(EJitPreservedPointer, VolatileOrAtomicRootCannotAuthorizeAField) {
  for (bool Atomic : {false, true}) {
    Probe P(5, RootKind::Pointer, true, false);
    EXPECT_FALSE(
        P.run(true, 1, CompileTier::Baseline, ejit::OptimizationLevel::L2,
              [&](Module &M, PeriodArrayRegistry &, SpecializationContext &) {
                for (Instruction &I : instructions(M.getFunction("probe")))
                  if (auto *LI = dyn_cast<LoadInst>(&I))
                    if (LI->getType()->isPointerTy()) {
                      if (Atomic) {
                        LI->setAlignment(Align(8));
                        LI->setAtomic(AtomicOrdering::Monotonic);
                      } else
                        LI->setVolatile(true);
                    }
              }));
  }
}

TEST(EJitPreservedPointer, OtherCellAndMalformedRegistrationAreNotRescued) {
  for (RootKind Root : {RootKind::Pointer, RootKind::Absolute})
    for (bool Bounds : {false, true})
      for (unsigned Case = 0; Case != 5; ++Case) {
        Probe P(5, Root, Bounds, false);
        EXPECT_FALSE(P.run(
            true, 1, CompileTier::Baseline, ejit::OptimizationLevel::L2,
            [&](Module &M, PeriodArrayRegistry &, SpecializationContext &) {
              if (Case == 0) {
                for (Instruction &I : instructions(M.getFunction("probe")))
                  if (auto *GEP = dyn_cast<GetElementPtrInst>(&I)) {
                    IRBuilder<> B(GEP);
                    GEP->setOperand(
                        1, B.CreateAdd(GEP->getOperand(1), B.getInt64(1)));
                  }
              } else {
                auto *GV = M.getGlobalVariable("cfg");
                auto *MD = GV->getMetadata(MD_EJIT_METADATA);
                if (Case == 3) {
                  GV->setMetadata(
                      MD_EJIT_METADATA,
                      MDNode::get(
                          M.getContext(),
                          {MD->getOperand(0).get(), MD->getOperand(1).get(),
                           MDNode::get(M.getContext(),
                                       MDString::get(M.getContext(),
                                                     "ejit_group_indexed"))}));
                  return;
                }
                SmallVector<Metadata *, 3> Tag{
                    MDString::get(M.getContext(), "ejit_group_indexed"),
                    MDString::get(M.getContext(), "cell")};
                if (Case == 2)
                  Tag.push_back(MDString::get(M.getContext(), "invalid-size"));
                if (Case == 4)
                  Tag.push_back(ConstantAsMetadata::get(ConstantInt::get(
                      M.getContext(), APInt::getOneBitSet(128, 100))));
                GV->setMetadata(MD_EJIT_METADATA,
                                MDNode::get(M.getContext(),
                                            {MDNode::get(M.getContext(), Tag),
                                             MD->getOperand(1).get()}));
              }
            }));
      }
}

TEST(EJitPreservedPointer, OwnStaleBoundsCannotBorrowAnAliasProof) {
  Probe P(5, RootKind::Pointer, true, false);
  void *AliasPointer = P.Data.data() + 20;
  EXPECT_FALSE(P.run(
      true, 0, CompileTier::Baseline, ejit::OptimizationLevel::L2,
      [&](Module &M, PeriodArrayRegistry &R, SpecializationContext &) {
        auto *GV = M.getGlobalVariable("cfg");
        auto *Alias = new GlobalVariable(M, GV->getValueType(), false,
                                         GlobalValue::ExternalLinkage, nullptr,
                                         "cfg_alias");
        Alias->setMetadata(MD_EJIT_METADATA, GV->getMetadata(MD_EJIT_METADATA));
        R.registerArray("cell", "cfg_alias", &AliasPointer, 0);
        ASSERT_TRUE(
            R.registerPointerPeriodBounds("cfg_alias", AliasPointer, 100));
        P.Pointer = AliasPointer;
      }));
}

TEST(EJitPreservedPointer,
     RootMaterializationCannotBorrowAliasFieldPermission) {
  for (bool HelperReturn : {false, true})
    for (bool MissingEntryPeriod : {false, true})
    for (bool MarkRoot : {false, true}) {
      Probe P(5, RootKind::Pointer, !MissingEntryPeriod, false);
      P.RootAnnotated = MarkRoot;
      EXPECT_FALSE(P.run(
          true, 0, CompileTier::PGOUse, ejit::OptimizationLevel::L3,
          [&](Module &M, PeriodArrayRegistry &R, SpecializationContext &) {
            auto *GV = M.getGlobalVariable("cfg");
            auto *MD = GV->getMetadata(MD_EJIT_METADATA);
            auto *Alias = new GlobalVariable(M, GV->getValueType(), false,
                                             GlobalValue::ExternalLinkage,
                                             nullptr, "cfg_alias");
            Alias->setMetadata(MD_EJIT_METADATA, MD);
            R.registerArray("cell", "cfg_alias", &P.Pointer, 0);
            ASSERT_TRUE(
                R.registerPointerPeriodBounds("cfg_alias", P.Pointer, 120));
            auto *Layout = cast<MDNode>(MD->getOperand(1));
            auto *Narrow =
                MDNode::get(M.getContext(), {Layout->getOperand(0).get(),
                                             Layout->getOperand(1).get(),
                                             Layout->getOperand(3).get()});
            GV->setMetadata(
                MD_EJIT_METADATA,
                MDNode::get(M.getContext(), {MD->getOperand(0).get(), Narrow}));
            if (MissingEntryPeriod) {
              GV->setName("legacy_cfg");
              R.registerArray("trp", "legacy_cfg", &P.Pointer, 0);
              auto *Tag = MDNode::get(M.getContext(), {
                  MDString::get(M.getContext(), "ejit_group_indexed"),
                  MDString::get(M.getContext(), "trp"),
                  ConstantAsMetadata::get(ConstantInt::get(
                      Type::getInt32Ty(M.getContext()), 0))});
              GV->setMetadata(MD_EJIT_METADATA,
                              MDNode::get(M.getContext(), {Tag, Narrow}));
            }
            if (HelperReturn) {
              auto *Helper = Function::Create(
                  FunctionType::get(GV->getValueType(), {}, false),
                  GlobalValue::InternalLinkage, "root_helper", M);
              Helper->addFnAttr(Attribute::NoInline);
              IRBuilder<> H(
                  BasicBlock::Create(M.getContext(), "entry", Helper));
              auto *Root = H.CreateLoad(GV->getValueType(), GV);
              if (MarkRoot)
                Root->setMetadata(MD_EJIT_PERIOD_CONST,
                                  MDNode::get(M.getContext(), {}));
              H.CreateRet(Root);
              LoadInst *OldRoot = nullptr;
              for (Instruction &I : instructions(M.getFunction("probe")))
                if (I.getName() == "root")
                  OldRoot = cast<LoadInst>(&I);
              ASSERT_NE(OldRoot, nullptr);
              IRBuilder<> B(OldRoot);
              OldRoot->replaceAllUsesWith(B.CreateCall(Helper));
              OldRoot->eraseFromParent();
            }
          }));
    }
}

TEST(EJitPreservedPointer, ZeroOffsetFieldRetainsLayoutAuthorization) {
  for (RootKind Root : {RootKind::Pointer, RootKind::Absolute}) {
    Probe P(5, Root, false, false);
    EXPECT_TRUE(P.run(
        true, 0, CompileTier::Baseline, ejit::OptimizationLevel::L2,
        [&](Module &M, PeriodArrayRegistry &, SpecializationContext &) {
          for (Instruction &I : instructions(M.getFunction("probe")))
            if (auto *GEP = dyn_cast<GetElementPtrInst>(&I)) {
              GEP->setOperand(
                  1, ConstantInt::get(Type::getInt64Ty(M.getContext()), 0));
              GEP->setOperand(
                  3, ConstantInt::get(Type::getInt64Ty(M.getContext()), 0));
            }
        }));
  }
}

TEST(EJitPreservedPointer, ClosedPointerReturnKeepsLiveInstance) {
  enum Kind { Closed, ConflictingCaller, Escaped, DynamicArgument, Writes,
              VolatileRoot, Unregistered };
  for (Kind K : {Closed, ConflictingCaller, Escaped, DynamicArgument, Writes,
                 VolatileRoot, Unregistered})
    for (unsigned Cell : {0u, 5u})
      for (auto Tier : {CompileTier::Baseline, CompileTier::Instrumented,
                        CompileTier::PGOUse}) {
        SCOPED_TRACE(testing::Message() << K << ':' << Cell << ':' << int(Tier));
        Probe P(5, RootKind::Pointer, true, false);
        EXPECT_EQ(P.run(true, Cell, Tier, ejit::OptimizationLevel::L2,
            [&](Module &M, PeriodArrayRegistry &, SpecializationContext &) {
              auto &C = M.getContext();
              auto *Entry = M.getFunction("probe");
              GetElementPtrInst *Old = nullptr;
              for (Instruction &I : instructions(Entry))
                if (I.getName() == "p") Old = cast<GetElementPtrInst>(&I);
              ASSERT_NE(Old, nullptr);
              auto *GV = M.getGlobalVariable("cfg");
              auto *Helper = Function::Create(
                  FunctionType::get(PointerType::getUnqual(C),
                                    {Type::getInt8Ty(C)}, false),
                  GlobalValue::InternalLinkage,
                  "get_cfg", M);
              Helper->addFnAttr(Attribute::NoInline);
              IRBuilder<> H(BasicBlock::Create(C, "entry", Helper));
              if (K == Writes) {
                auto *State = new GlobalVariable(M, Type::getInt8Ty(C), false,
                    GlobalValue::ExternalLinkage, nullptr, "live_state");
                H.CreateStore(Helper->getArg(0), State);
              }
              auto *R = H.CreateLoad(GV->getValueType(), GV);
              R->setVolatile(K == VolatileRoot);
              auto *Index = H.CreateZExt(Helper->getArg(0), Type::getInt64Ty(C));
              H.CreateRet(H.CreateGEP(Old->getSourceElementType(), R, Index));
              IRBuilder<> B(Old);
              Value *Actual = Entry->getArg(0);
              if (K == DynamicArgument)
                Actual = B.CreateTrunc(Entry->getArg(1), Type::getInt8Ty(C));
              auto *Call = B.CreateCall(Helper, {Actual});
              if (K == Escaped)
                B.CreateCall(M.getFunction("observe"),
                             {Entry->getArg(0), Entry->getArg(1), Helper});
              Old->setOperand(0, Call);
              Old->setOperand(1, B.getInt64(0));
              if (K == ConflictingCaller) {
                auto *Other = B.CreateCall(Helper, {B.getInt8(Cell == 0 ? 5 : 0)});
                B.CreateCall(M.getFunction("observe"),
                             {Entry->getArg(0), Entry->getArg(1), Other});
              }
              if (K == Unregistered) GV->setName("unknown_cfg");
            }), K == Closed);
      }
}

TEST(EJitPreservedPointer, PostFoldAccessorCleanupRespectsEffects) {
  const char *Bodies[] = {
      "ret i32 9",
      "%v = load i32, ptr @live ret i32 %v",
      "store i32 9, ptr @live ret i32 9",
      "%v = load volatile i32, ptr @live ret i32 %v",
      "%v = call i32 @opaque() ret i32 %v",
      "br label %spin spin: br label %spin"};
  for (unsigned K = 0; K != std::size(Bodies); ++K)
    for (bool Preserve : {false, true})
      for (auto Tier : {CompileTier::Baseline, CompileTier::Instrumented,
                        CompileTier::PGOUse}) {
        SCOPED_TRACE(testing::Message() << K << ':' << Preserve << ':' << int(Tier));
        LLVMContext C;
        auto M = parseValueIR(C, std::string(R"(
          @live = external global i32
          declare i32 @opaque()
          define i32 @value(i8 %cell) !ejit.metadata !0 {
            %unused = call i32 @accessor()
            ret i32 7
          }
          define internal i32 @accessor() noinline {
          )") + Bodies[K] + R"(
          }
          !0 = !{!1, !2}
          !1 = !{!"ejit_entry"}
          !2 = !{!"ejit_dim", !"cell", i32 0}
        )");
        ASSERT_NE(M, nullptr);
        PeriodArrayRegistry R;
        EJitOptimizer O(R, Preserve);
        auto X = valueContext(5);
        X.tier = Tier;
        O.runPipeline(*M, X);
        EXPECT_FALSE(verifyModule(*M, &errs()));
        unsigned Calls = 0;
        for (Instruction &I : instructions(M->getFunction("value")))
          if (auto *CB = dyn_cast<CallBase>(&I))
            if (CB->getCalledFunction() &&
                CB->getCalledFunction()->getName() == "accessor") ++Calls;
        EXPECT_EQ(Calls, Tier != CompileTier::Instrumented && K < 2 ? 0u : 1u);
        O.clearAnalyses();
      }
}

TEST(EJitPreservedPointer, OppositeEndianPointerSlotRemainsLive) {
  const uint16_t One = 1;
  bool HostLittle = *reinterpret_cast<const uint8_t *>(&One) != 0;
  Probe P(5, RootKind::Pointer, true, HostLittle);
  EXPECT_FALSE(
      P.run(true, 1, CompileTier::Baseline, ejit::OptimizationLevel::L2));
}

TEST(EJitPreservedPointer, NonDefaultAddressSpacePointerSlotRemainsLive) {
  Probe P(5, RootKind::Absolute, true, false);
  EXPECT_FALSE(P.run(
      true, 1, CompileTier::Baseline, ejit::OptimizationLevel::L2,
      [&](Module &M, PeriodArrayRegistry &, SpecializationContext &) {
        M.setDataLayout(M.getDataLayoutStr() + "-p1:32:32");
        auto *Old = M.getGlobalVariable("cfg");
        auto *GV = new GlobalVariable(M, PointerType::get(M.getContext(), 1),
                                      false, GlobalValue::ExternalLinkage,
                                      nullptr, "new_cfg");
        GV->setMetadata(MD_EJIT_METADATA, Old->getMetadata(MD_EJIT_METADATA));
        GV->takeName(Old);
        Old->replaceAllUsesWith(GV);
        Old->eraseFromParent();
      }));
}

#if defined(__unix__) && !defined(EJIT_FREESTANDING)
TEST(EJitPreservedPointer, StrictAliasRejectsBeforeReadingGuardPage) {
  const long PageSize = sysconf(_SC_PAGESIZE);
  ASSERT_GT(PageSize, 20);
  struct Mapping {
    void *Address;
    size_t Bytes;
    ~Mapping() {
      if (Address != MAP_FAILED)
        munmap(Address, Bytes);
    }
  } Region{mmap(nullptr, 2 * PageSize, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0),
           size_t(2 * PageSize)};
  ASSERT_NE(Region.Address, MAP_FAILED);
  ASSERT_EQ(mprotect(static_cast<uint8_t *>(Region.Address) + PageSize,
                     PageSize, PROT_NONE),
            0);
  for (RootKind Root : {RootKind::Pointer, RootKind::Absolute})
    for (unsigned AliasStride : {20u, 40u})
      for (const char *Period : {"cell", "other"}) {
        SCOPED_TRACE(static_cast<unsigned>(Root));
        SCOPED_TRACE(AliasStride);
        SCOPED_TRACE(Period);
        Probe P(5, Root, false, false);
        P.Pointer = static_cast<uint8_t *>(Region.Address) + PageSize - 20;
        EXPECT_FALSE(P.run(
            true, 1, CompileTier::Baseline, ejit::OptimizationLevel::L2,
            [&](Module &M, PeriodArrayRegistry &R, SpecializationContext &) {
              auto &C = M.getContext();
              auto *GV = M.getGlobalVariable("cfg");
              auto *Alias = new GlobalVariable(M, GV->getValueType(), false,
                                               GlobalValue::ExternalLinkage,
                                               nullptr, "cfg_alias");
              auto *MD = GV->getMetadata(MD_EJIT_METADATA);
              auto *Layout = cast<MDNode>(MD->getOperand(1));
              SmallVector<Metadata *, 8> Ops;
              for (const MDOperand &Op : Layout->operands())
                Ops.push_back(Op.get());
              Ops[1] = ConstantAsMetadata::get(
                  ConstantInt::get(Type::getInt64Ty(C), AliasStride));
              auto *Group =
                  MDNode::get(C, {MDString::get(C, "ejit_group_indexed"),
                                  MDString::get(C, Period),
                                  ConstantAsMetadata::get(ConstantInt::get(
                                      Type::getInt32Ty(C), 0))});
              Alias->setMetadata(MD_EJIT_METADATA,
                                 MDNode::get(C, {Group, MDNode::get(C, Ops)}));
              R.registerArray(Period, "cfg_alias", &P.Pointer, 0);
              ASSERT_TRUE(
                  R.registerPointerPeriodBounds("cfg_alias", P.Pointer, 20));
              if (Root == RootKind::Absolute)
                for (Instruction &I : instructions(M.getFunction("probe")))
                  if (auto *GEP = dyn_cast<GetElementPtrInst>(&I))
                    GEP->setOperand(
                        0, ConstantExpr::getIntToPtr(
                               ConstantInt::get(
                                   Type::getInt64Ty(C),
                                   reinterpret_cast<uintptr_t>(P.Pointer)),
                               PointerType::getUnqual(C)));
            }));
      }
}
#endif

TEST(EJitPreservedPointer, DiscoveryCannotOverrideExplicitAliasExtent) {
  for (RootKind Root : {RootKind::Pointer, RootKind::Absolute}) {
    Probe P(5, Root, false, false);
    EXPECT_FALSE(
        P.run(true, 1, CompileTier::Baseline, ejit::OptimizationLevel::L2,
              [&](Module &M, PeriodArrayRegistry &R, SpecializationContext &) {
                auto *GV = M.getGlobalVariable("cfg");
                auto *Alias = new GlobalVariable(M, GV->getValueType(), false,
                                                 GlobalValue::ExternalLinkage,
                                                 nullptr, "cfg_alias");
                Alias->setMetadata(MD_EJIT_METADATA,
                                   GV->getMetadata(MD_EJIT_METADATA));
                R.registerArray("cell", "cfg_alias", &P.Pointer, 0);
                ASSERT_TRUE(
                    R.registerPointerPeriodBounds("cfg_alias", P.Pointer, 20));
                R.setAllocationSizeLookup(
                    {[](const void *Base, void *Context) -> uint64_t {
                       return Base == Context ? 40 : 0;
                     },
                     P.Pointer});
              }));
  }
}

TEST(EJitPreservedPointer, DisjointBoundedRegistrationDoesNotBlockFolding) {
  for (RootKind Root : {RootKind::Pointer, RootKind::Absolute})
    for (bool Bounds : {false, true}) {
      Probe P(5, Root, Bounds, false);
      std::array<uint32_t, 30> Other{};
      void *OtherPointer = Other.data();
      EXPECT_TRUE(P.run(
          true, 1, CompileTier::Baseline, ejit::OptimizationLevel::L2,
          [&](Module &M, PeriodArrayRegistry &R, SpecializationContext &) {
            auto *GV = M.getGlobalVariable("cfg");
            auto *Alias = new GlobalVariable(M, GV->getValueType(), false,
                                             GlobalValue::ExternalLinkage,
                                             nullptr, "cfg_other");
            Alias->setMetadata(MD_EJIT_METADATA,
                               GV->getMetadata(MD_EJIT_METADATA));
            R.registerArray("cell", "cfg_other", &OtherPointer, 0);
            ASSERT_TRUE(R.registerPointerPeriodBounds("cfg_other", OtherPointer,
                                                      sizeof(Other)));
          }));
    }
}

TEST(EJitPreservedPointer, FinalStableRootKeepsUnresolvedFieldDynamic) {
  for (auto Tier : {CompileTier::Baseline, CompileTier::PGOUse})
    for (bool Registered : {false, true}) {
      LLVMContext C;
      auto M = parseValueIR(C, R"(
        target datalayout = "e-p:64:64-i64:64"
        @cfg = external global ptr, !ejit.metadata !0
        declare void @observe(i8, i16, ptr)
        define i32 @value(i8 %cell, i16 %slot) !ejit.metadata !2 {
          %root = load ptr, ptr @cfg, !ejit.period_const !7
          %idx = and i16 %slot, 7
          %wide = zext i16 %idx to i64
          %p = getelementptr inbounds i32, ptr %root, i64 %wide
          %v = load i32, ptr %p, !ejit.period_const !7
          call void @observe(i8 %cell, i16 %slot, ptr %p)
          ret i32 %v
        }
        !0 = !{!1, !8}
        !1 = !{!"ejit_group_indexed", !"cell", i32 0}
        !2 = !{!3, !4}
        !3 = !{!"ejit_entry"}
        !4 = !{!"ejit_dim", !"cell", i32 0}
        !7 = !{}
        !8 = !{!"ejit_pointer_layout", i64 32, !9}
        !9 = !{i64 0, i64 32}
      )");
      ASSERT_TRUE(M);
      uint32_t Data[8] = {1, 3, 5, 7, 9, 11, 13, 15};
      void *Slot = Data;
      PeriodArrayRegistry R;
      if (Registered) {
        R.registerArray("cell", "cfg", &Slot, 0);
        ASSERT_TRUE(R.registerPointerPeriodBounds("cfg", Slot, sizeof(Data)));
      }
      auto Spec = valueContext(5);
      Spec.tier = Tier;
      EJitOptimizer O(R, true);
      O.runPipeline(*M, Spec);
      ASSERT_FALSE(verifyModule(*M, &errs()));
      unsigned Roots = 0, Fields = 0;
      for (Instruction &I : instructions(M->getFunction("value"))) {
        if (auto *LI = dyn_cast<LoadInst>(&I)) {
          Roots += LI->getType()->isPointerTy();
          Fields += LI->getType()->isIntegerTy(32);
        }
        if (auto *Call = dyn_cast<CallBase>(&I)) {
          EXPECT_EQ(Call->getArgOperand(0), M->getFunction("value")->getArg(0));
          EXPECT_EQ(Call->getArgOperand(1), M->getFunction("value")->getArg(1));
          EXPECT_FALSE(isa<Constant>(Call->getArgOperand(2)));
        }
      }
      EXPECT_EQ(Roots, Registered ? 0u : 1u);
      EXPECT_EQ(Fields, 1u);
    }
}

TEST(EJitPreservedPointer, PointerPhiChecksEveryOwningRoot) {
  for (unsigned Case = 0; Case != 11; ++Case) {
    SCOPED_TRACE(Case);
    LLVMContext C;
    auto M = parseValueIR(C, R"(
      target datalayout = "e-p:64:64-i64:64"
      @cfg = external global ptr, !ejit.metadata !0
      @other = external global ptr, !ejit.metadata !0
      define i32 @value(i8 %cell, i1 %choose) !ejit.metadata !2 {
      entry:
        br i1 %choose, label %left, label %right
      left:
        %a = load ptr, ptr @cfg
        br label %join
      right:
        %b = load ptr, ptr @other
        br label %join
      join:
        %p = phi ptr [ %a, %left ], [ %b, %right ]
        %v = load i32, ptr %p, !ejit.period_const !7
        ret i32 %v
      }
      !0 = !{!1, !8}
      !1 = !{!"ejit_group_indexed", !"cell", i32 0}
      !2 = !{!3, !4}
      !3 = !{!"ejit_entry"}
      !4 = !{!"ejit_dim", !"cell", i32 0}
      !7 = !{}
      !8 = !{!"ejit_pointer_layout", i64 4, !9}
      !9 = !{i64 0, i64 4}
    )");
    ASSERT_TRUE(M);
    alignas(64) uint32_t A = 37;
    alignas(64) uint32_t B = Case == 1 ? 41 : 37;
    void *Left = &A, *Right = Case == 4 ? nullptr : &B;
    if (Case == 5 || Case == 6)
      Right = Left;
    if (Case == 5)
      for (Instruction &I : instructions(M->getFunction("value")))
        if (I.getName() == "b")
          I.setOperand(0, M->getGlobalVariable("cfg"));
    LoadInst *RightLoad = nullptr;
    PHINode *PointerPhi = nullptr;
    for (Instruction &I : instructions(M->getFunction("value"))) {
      if (I.getName() == "b")
        RightLoad = cast<LoadInst>(&I);
      if (I.getName() == "p")
        PointerPhi = cast<PHINode>(&I);
    }
    ASSERT_TRUE(RightLoad && PointerPhi);
    if (Case == 8) {
      IRBuilder<> B(RightLoad->getParent()->getTerminator());
      auto *OtherAS = B.CreateAddrSpaceCast(RightLoad, PointerType::get(C, 1));
      PointerPhi->setIncomingValue(1,
          B.CreateAddrSpaceCast(OtherAS, PointerType::get(C, 0)));
    }
    if (Case == 9)
      RightLoad->setVolatile(true);
    if (Case == 10)
      RightLoad->setAtomic(AtomicOrdering::Monotonic);
    PeriodArrayRegistry R;
    R.registerArray("cell", "cfg", &Left, 0);
    if (Case != 7)
      ASSERT_TRUE(R.registerPointerPeriodBounds("cfg", Left, sizeof(A)));
    if (Case != 2 && Case != 5)
      R.registerArray("cell", "other", &Right, 0);
    if (Right && Case != 5 && Case != 7)
      ASSERT_TRUE(R.registerPointerPeriodBounds("other", Right,
                                                Case == 3 ? 1 : sizeof(B)));
    auto Full = CloneModule(*M);
    EJitPreservedFieldPass P(R);
    P.setPreservedDimensions(valueContext());
    P.initFromModule(*M);
    FunctionAnalysisManager AM;
    auto &F = *M->getFunction("value");
    P.run(F, AM);
    ASSERT_FALSE(verifyModule(*M, &errs()));
    auto *Value = dyn_cast<ConstantInt>(
        cast<ReturnInst>(F.back().getTerminator())->getReturnValue());
    std::string Rejections;
    for (const auto &Item : P.preservedRejections())
      Rejections += Item.getKey().str() + " ";
    EXPECT_EQ(Value != nullptr, Case == 0 || Case == 5 || Case == 7)
        << Rejections;
    if (Value)
      EXPECT_EQ(Value->getZExtValue(), 37u);
    EXPECT_EQ(cast<BranchInst>(F.front().getTerminator())->getCondition(),
              F.getArg(1));
    auto Spec = valueContext();
    Spec.tier = CompileTier::PGOUse;
    EJitOptimizer O(R, true);
    O.runPipeline(*Full, Spec);
    EXPECT_FALSE(verifyModule(*Full, &errs()));
    auto *FinalValue = dyn_cast<ConstantInt>(cast<ReturnInst>(
        Full->getFunction("value")->back().getTerminator())->getReturnValue());
    if ((Case == 0 || Case == 5 || Case == 7) && !FinalValue)
      Full->print(errs(), nullptr);
    // LLVM may erase a round-trip address-space cast before EJIT sees it.
    if (Case != 8)
      EXPECT_EQ(FinalValue != nullptr, Case == 0 || Case == 5 || Case == 7);
    if (FinalValue)
      EXPECT_EQ(FinalValue->getZExtValue(), 37u);
  }
}

TEST(EJitPreservedPointer, FinalRootCaptureTracksRepublishedPointer) {
  uint32_t Data[2] = {37, 41};
  void *Slot = &Data[0];
  for (unsigned Generation = 0; Generation != 2; ++Generation) {
    Slot = &Data[Generation];
    PeriodArrayRegistry R;
    R.registerArray("cell", "cfg", &Slot, 0);
    ASSERT_TRUE(R.registerPointerPeriodBounds("cfg", Slot, sizeof(uint32_t)));
    LLVMContext C;
    auto M = parseValueIR(C, R"(
      target datalayout = "e-p:64:64-i64:64"
      @cfg = external global ptr, !ejit.metadata !0
      declare void @escape(ptr)
      define i32 @value(i8 %cell, i64 %index) !ejit.metadata !2 {
        %root = load ptr, ptr @cfg
        %p = getelementptr i32, ptr %root, i64 %index
        %v = load i32, ptr %p, !ejit.period_const !7
        call void @escape(ptr %root)
        ret i32 %v
      }
      !0 = !{!1}
      !1 = !{!"ejit_group_indexed", !"cell", i32 0}
      !2 = !{!3, !4}
      !3 = !{!"ejit_entry"}
      !4 = !{!"ejit_dim", !"cell", i32 0}
      !7 = !{}
    )");
    ASSERT_TRUE(M);
    EJitPreservedFieldPass P(R);
    P.setPreservedDimensions(valueContext());
    EJitFoldSnapshot Snapshot;
    Snapshot.budget = 1024 * 1024;
    tagValueSnapshot(*M);
    P.valueCapture = &Snapshot;
    P.initFromModule(*M);
    FunctionAnalysisManager AM;
    P.run(*M->getFunction("value"), AM);
    EXPECT_TRUE(Snapshot.fields.empty());
    EXPECT_TRUE(P.materializeStablePointerRoots(*M));
    EXPECT_EQ(Snapshot.fields.size(), 1u);
    EXPECT_TRUE(Snapshot.complete);
    EXPECT_FALSE(P.materializeStablePointerRoots(*M));
    unsigned Fields = 0;
    for (Instruction &I : instructions(M->getFunction("value"))) {
      if (auto *LI = dyn_cast<LoadInst>(&I)) {
        EXPECT_TRUE(LI->getType()->isIntegerTy(32));
        ++Fields;
      }
      if (auto *Call = dyn_cast<CallBase>(&I)) {
        auto Bits = pointerBits(Call->getArgOperand(0));
        ASSERT_TRUE(Bits.has_value());
        EXPECT_EQ(*Bits, reinterpret_cast<uintptr_t>(Slot));
      }
    }
    EXPECT_EQ(Fields, 1u);
    EXPECT_FALSE(verifyModule(*M, &errs()));
  }
}

TEST(EJitPreservedPointer, CorrelatedPointerAndOffsetPhi) {
  for (bool Different : {false, true}) {
    LLVMContext C;
    auto M = parseValueIR(C, R"(
      target datalayout = "e-p:64:64-i64:64"
      @cfg = external global ptr, !ejit.metadata !0
      @other = external global ptr, !ejit.metadata !0
      define i32 @value(i8 %cell, i1 %choose) !ejit.metadata !2 {
      entry:
        br i1 %choose, label %left, label %right
      left:
        %a = load ptr, ptr @cfg
        br label %join
      right:
        %b = load ptr, ptr @other
        br label %join
      join:
        %p = phi ptr [ %a, %left ], [ %b, %right ]
        %offset = phi i64 [ 0, %left ], [ 1, %right ]
        %field = getelementptr inbounds i32, ptr %p, i64 %offset
        %v = load i32, ptr %field, !ejit.period_const !7
        ret i32 %v
      }
      !0 = !{!1, !8}
      !1 = !{!"ejit_group_indexed", !"cell", i32 0}
      !2 = !{!3, !4}
      !3 = !{!"ejit_entry"}
      !4 = !{!"ejit_dim", !"cell", i32 0}
      !7 = !{}
      !8 = !{!"ejit_pointer_layout", i64 8, !9}
      !9 = !{i64 0, i64 8}
    )");
    ASSERT_TRUE(M);
    alignas(64) uint32_t A[2] = {37, 99};
    alignas(64) uint32_t B[2] = {99, Different ? 41u : 37u};
    void *Left = A, *Right = B;
    PeriodArrayRegistry R;
    R.registerArray("cell", "cfg", &Left, 0);
    R.registerArray("cell", "other", &Right, 0);
    ASSERT_TRUE(R.registerPointerPeriodBounds("cfg", Left, sizeof(A)));
    ASSERT_TRUE(R.registerPointerPeriodBounds("other", Right, sizeof(B)));
    EJitPreservedFieldPass P(R);
    P.setPreservedDimensions(valueContext());
    P.initFromModule(*M);
    FunctionAnalysisManager AM;
    auto &F = *M->getFunction("value");
    P.run(F, AM);
    auto *V = dyn_cast<ConstantInt>(
        cast<ReturnInst>(F.back().getTerminator())->getReturnValue());
    EXPECT_EQ(V != nullptr, !Different);
    if (V)
      EXPECT_EQ(V->getZExtValue(), 37u);
    EXPECT_FALSE(verifyModule(*M, &errs()));
  }
}

TEST(EJitPreservedPointer, SelectChecksEveryOwningRootAndCorrelatedOffset) {
  // Select the loaded roots, or sink the load below a select of their slots.
  // The latter is an InstCombine form of the same pointer PHI.
  for (bool SelectSlots : {false, true})
    for (unsigned Case = 0; Case != 11; ++Case) {
      SCOPED_TRACE(::testing::Message() << SelectSlots << ',' << Case);
      LLVMContext C;
      auto M = parseValueIR(C, R"(
        target datalayout = "e-p:64:64-i64:64"
        @cfg = external global ptr, !ejit.metadata !0
        @other = external global ptr, !ejit.metadata !0
        define i32 @value(i8 %cell, i1 %choose) !ejit.metadata !2 {
          %a = load ptr, ptr @cfg
          %b = load ptr, ptr @other
          %root = select i1 %choose, ptr %a, ptr %b
          %offset = select i1 %choose, i64 0, i64 1
          %p = getelementptr inbounds i32, ptr %root, i64 %offset
          %v = load i32, ptr %p, !ejit.period_const !7
          ret i32 %v
        }
        !0 = !{!1, !8}
        !1 = !{!"ejit_group_indexed", !"cell", i32 0}
        !2 = !{!3, !4}
        !3 = !{!"ejit_entry"}
        !4 = !{!"ejit_dim", !"cell", i32 0}
        !7 = !{}
        !8 = !{!"ejit_pointer_layout", i64 8, !9}
        !9 = !{i64 0, i64 8}
      )");
      ASSERT_TRUE(M);
      Function &F = *M->getFunction("value");
      LoadInst *A = nullptr, *B = nullptr;
      SelectInst *Root = nullptr, *Offset = nullptr;
      for (Instruction &I : instructions(F)) {
        if (I.getName() == "a") A = cast<LoadInst>(&I);
        if (I.getName() == "b") B = cast<LoadInst>(&I);
        if (I.getName() == "root") Root = cast<SelectInst>(&I);
        if (I.getName() == "offset") Offset = cast<SelectInst>(&I);
      }
      ASSERT_TRUE(A && B && Root && Offset);
      if (SelectSlots) {
        IRBuilder<> Builder(Root);
        auto *Slots = Builder.CreateSelect(F.getArg(1),
            M->getGlobalVariable("cfg"), M->getGlobalVariable("other"));
        auto *Load = Builder.CreateLoad(Builder.getPtrTy(), Slots);
        Root->replaceAllUsesWith(Load);
        Root->eraseFromParent();
        A->eraseFromParent();
        B->eraseFromParent();
        A = B = Load;
      }
      if (Case == 5) B->setVolatile(true);
      if (Case == 6) B->setAtomic(AtomicOrdering::Monotonic);
      if (Case == 7) {
        // Marking the selector free_dim must not freeze a live pointer arm.
        MDNode *Free = MDNode::get(C, {MDString::get(C, "ejit_free_dim"),
                                     MDString::get(C, ""),
                                     ConstantAsMetadata::get(
                                         ConstantInt::get(Type::getInt32Ty(C), 1))});
        auto *MD = F.getMetadata(MD_EJIT_METADATA);
        SmallVector<Metadata *, 4> Ops;
        for (const MDOperand &Op : MD->operands()) Ops.push_back(Op.get());
        Ops.push_back(Free);
        F.setMetadata(MD_EJIT_METADATA, MDNode::get(C, Ops));
      }
      if (Case == 8) {
        // A real cell condition, unlike free_dim, can select one live arm.
        IRBuilder<> Builder(&F.getEntryBlock().front());
        F.getArg(1)->replaceAllUsesWith(Builder.CreateICmpEQ(
            F.getArg(0), Builder.getInt8(0)));
      }
      if (Case == 9) {
        // Same select is not enough when the offset has an independent
        // condition: the cross product includes a different field value.
        IRBuilder<> Builder(Offset);
        Offset->setCondition(Builder.CreateICmpEQ(F.getArg(0), Builder.getInt8(0)));
      }
      alignas(64) uint32_t LeftData[2] = {37, 99};
      alignas(64) uint32_t RightData[2] = {99, 37};
      if (Case == 1 || Case == 7 || Case == 8) RightData[1] = 41;
      void *Left = LeftData, *Right = Case == 4 ? nullptr : RightData;
      PeriodArrayRegistry R;
      R.registerArray("cell", "cfg", &Left, 0);
      ASSERT_TRUE(R.registerPointerPeriodBounds("cfg", Left, sizeof(LeftData)));
      if (Case != 2) R.registerArray("cell", "other", &Right, 0);
      if (Right)
        ASSERT_TRUE(R.registerPointerPeriodBounds("other", Right,
                        Case == 3 ? 4 : sizeof(RightData)));
      if (Case == 10) Right = Left; // Stale registered pointee, not a new proof.
      EJitPreservedFieldPass P(R);
      P.setPreservedDimensions(valueContext());
      P.initFromModule(*M);
      FunctionAnalysisManager AM;
      P.run(F, AM);
      EXPECT_FALSE(verifyModule(*M, &errs()));
      auto *V = dyn_cast<ConstantInt>(
          cast<ReturnInst>(F.back().getTerminator())->getReturnValue());
      EXPECT_EQ(V != nullptr, Case == 0 || Case == 8);
      if (V) EXPECT_EQ(V->getZExtValue(), 37u);
    }
}

TEST(EJitPreservedPointer, OrdinarySelectChecksAllAuthorizedArms) {
  enum Kind { Equal, Different, Unregistered, ShortBounds, Null,
              Volatile, Atomic, FreeSelector, IndependentOffset, Stale,
              Unaligned, Unmarked, UnknownOffset, KindCount };
  for (bool BigEndian : {false, true})
    for (unsigned Case = Equal; Case != KindCount; ++Case) {
      SCOPED_TRACE(::testing::Message() << BigEndian << ',' << Case);
      LLVMContext C;
      auto M = parseValueIR(C, R"(
        target datalayout = "e-p:64:64-i64:64"
        @cfg = external global ptr, !ejit.metadata !0
        @other = external global ptr, !ejit.metadata !0
        define i32 @value(i8 %cell, i1 %choose, i1 %otherChoice, i64 %runtime)
            !ejit.metadata !2 {
          %a = load ptr, ptr @cfg
          %b = load ptr, ptr @other
          %root = select i1 %choose, ptr %a, ptr %b
          %offset = select i1 %choose, i64 0, i64 1
          %p = getelementptr inbounds i32, ptr %root, i64 %offset
          %v = load i32, ptr %p, align 4, !ejit.period_const !7
          ret i32 %v
        }
        !0 = !{!1, !8}
        !1 = !{!"ejit_group_indexed", !"cell", i32 0}
        !2 = !{!3, !4}
        !3 = !{!"ejit_entry"}
        !4 = !{!"ejit_dim", !"cell", i32 0}
        !7 = !{}
        !8 = !{!"ejit_pointer_layout", i64 8, !9}
        !9 = !{i64 0, i64 8}
      )");
      ASSERT_TRUE(M);
      if (BigEndian) M->setDataLayout("E-p:64:64-i64:64");
      Function &F = *M->getFunction("value");
      LoadInst *A = nullptr, *B = nullptr, *Field = nullptr;
      SelectInst *Offset = nullptr;
      for (Instruction &I : instructions(F)) {
        if (I.getName() == "a") A = cast<LoadInst>(&I);
        if (I.getName() == "b") B = cast<LoadInst>(&I);
        if (I.getName() == "v") Field = cast<LoadInst>(&I);
        if (I.getName() == "offset") Offset = cast<SelectInst>(&I);
      }
      ASSERT_TRUE(A && B && Field && Offset);
      alignas(64) uint8_t LeftData[8]{};
      alignas(64) uint8_t RightData[8]{};
      unsigned Byte = BigEndian ? 3 : 0;
      LeftData[Byte] = RightData[4 + Byte] = 37;
      LeftData[4 + Byte] = RightData[Byte] = 99;
      if (Case == Different || Case == FreeSelector) RightData[4 + Byte] = 41;
      void *Left = LeftData, *Right = Case == Null ? nullptr : RightData;
      PeriodArrayRegistry R;
      R.registerArray("cell", "cfg", &Left, 0);
      ASSERT_TRUE(R.registerPointerPeriodBounds("cfg", Left, sizeof(LeftData)));
      if (Case != Unregistered) R.registerArray("cell", "other", &Right, 0);
      if (Right)
        ASSERT_TRUE(R.registerPointerPeriodBounds("other", Right,
                      Case == ShortBounds ? 4 : sizeof(RightData)));
      auto Address = [&](void *P) {
        return ConstantExpr::getIntToPtr(ConstantInt::get(Type::getInt64Ty(C),
                    reinterpret_cast<uintptr_t>(P)), PointerType::getUnqual(C));
      };
      // Model roots already materialized by ordinary specialization.
      A->replaceAllUsesWith(Address(Left));
      B->replaceAllUsesWith(Address(Case == Unaligned ? RightData + 1 : Right));
      A->eraseFromParent();
      B->eraseFromParent();
      if (Case == Stale) Right = Left;
      if (Case == Volatile) Field->setVolatile(true);
      if (Case == Atomic) Field->setAtomic(AtomicOrdering::Monotonic);
      if (Case == Unmarked) Field->setMetadata(MD_EJIT_PERIOD_CONST, nullptr);
      if (Case == IndependentOffset) Offset->setCondition(F.getArg(2));
      if (Case == UnknownOffset) Offset->setFalseValue(F.getArg(3));
      if (Case == FreeSelector) {
        SmallVector<Metadata *, 4> Ops;
        for (const MDOperand &Op : F.getMetadata(MD_EJIT_METADATA)->operands())
          Ops.push_back(Op.get());
        Ops.push_back(MDNode::get(C, {MDString::get(C, "ejit_free_dim"),
            MDString::get(C, ""), ConstantAsMetadata::get(
                ConstantInt::get(Type::getInt32Ty(C), 1))}));
        F.setMetadata(MD_EJIT_METADATA, MDNode::get(C, Ops));
      }
      EJitStructFieldPass P(R);
      P.initFromModule(*M);
      FunctionAnalysisManager AM;
      P.run(F, AM);
      EXPECT_FALSE(verifyModule(*M, &errs()));
      auto *V = dyn_cast<ConstantInt>(
          cast<ReturnInst>(F.back().getTerminator())->getReturnValue());
      EXPECT_EQ(V != nullptr, Case == Equal);
      if (V) EXPECT_EQ(V->getZExtValue(), 37u);
    }
}

#ifndef EJIT_FREESTANDING
TEST(EJitPreservedPointer, NativePipelinePointerPhiBecomesSelect) {
  ASSERT_FALSE(InitializeNativeTarget());
  ASSERT_FALSE(InitializeNativeTargetAsmPrinter());
  auto Builder = orc::JITTargetMachineBuilder::detectHost();
  ASSERT_TRUE(bool(Builder));
  auto Machine = Builder->createTargetMachine();
  ASSERT_TRUE(bool(Machine));
  for (bool Preserve : {false, true})
  for (bool Compound : {false, true})
  for (bool Different : {false, true})
    for (unsigned Cell : {0u, 5u})
      for (auto Level : {ejit::OptimizationLevel::L2,
                         ejit::OptimizationLevel::L3}) {
        SCOPED_TRACE(::testing::Message() << Preserve << ',' << Compound
                                        << ',' << Different
                                        << ',' << Cell << ',' << int(Level));
        LLVMContext C;
        auto M = parseValueIR(C, R"(
          %Cell = type { [6 x %Trp] }
          %Trp = type { i32, i32, [14 x i32] }
          @cfg = external global ptr, !ejit.metadata !0
          @other = external global ptr, !ejit.metadata !0
          define i32 @value(i8 %cell, i1 %choose) !ejit.metadata !2 {
          entry:
            %c = zext i8 %cell to i64
            br i1 %choose, label %left, label %right
          left:
            %a = load ptr, ptr @cfg
            br label %join
          right:
            %b = load ptr, ptr @other
            br label %join
          join:
            %root = phi ptr [ %a, %left ], [ %b, %right ]
            %p = getelementptr %Cell, ptr %root, i64 %c, i32 0, i64 0, i32 0
            %v = load i32, ptr %p, !ejit.period_const !7
            %enabled = icmp eq i32 %v, 37
            br i1 %enabled, label %yes, label %no
          yes:
            ret i32 19
          no:
            ret i32 23
          }
          !0 = !{!1, !8}
          !1 = !{!"ejit_group_indexed", !"cell", i32 0}
          !2 = !{!3, !4}
          !3 = !{!"ejit_entry"}
          !4 = !{!"ejit_dim", !"cell", i32 0}
          !7 = !{}
          !8 = !{!"ejit_pointer_layout", i64 384, !9}
          !9 = !{i64 0, i64 8}
        )");
        ASSERT_TRUE(M);
        M->setDataLayout((*Machine)->createDataLayout());
        M->setTargetTriple((*Machine)->getTargetTriple());
        if (Compound) {
          auto &F = *M->getFunction("value");
          LoadInst *Field = nullptr;
          for (Instruction &I : instructions(F))
            if (I.getName() == "v") Field = cast<LoadInst>(&I);
          ASSERT_NE(Field, nullptr);
          auto *Branch = cast<BranchInst>(Field->getParent()->getTerminator());
          IRBuilder<> IR(Branch);
          Value *GainPtr = IR.CreateGEP(IR.getInt8Ty(), Field->getPointerOperand(),
                                        IR.getInt64(4));
          auto *Gain = IR.CreateLoad(IR.getInt32Ty(), GainPtr);
          Gain->setMetadata(MD_EJIT_PERIOD_CONST, MDNode::get(C, {}));
          Branch->setCondition(IR.CreateAnd(Branch->getCondition(),
              IR.CreateICmpEQ(Gain, IR.getInt32(3))));
        }
        alignas(64) uint32_t LeftData[6 * 96]{};
        alignas(64) uint32_t RightData[6 * 96]{};
        for (unsigned I = 0; I != 6; ++I) {
          LeftData[I * 96] = 37;
          RightData[I * 96] = Different ? 41 : 37;
          LeftData[I * 96 + 1] = RightData[I * 96 + 1] = 3;
        }
        void *Left = LeftData, *Right = RightData;
        PeriodArrayRegistry R;
        R.registerArray("cell", "cfg", &Left, 0);
        R.registerArray("cell", "other", &Right, 0);
        ASSERT_TRUE(R.registerPointerPeriodBounds("cfg", Left, sizeof(LeftData)));
        ASSERT_TRUE(R.registerPointerPeriodBounds("other", Right, sizeof(RightData)));
        auto Spec = valueContext(Cell);
        Spec.tier = CompileTier::PGOUse;
        Spec.optLevel = Level;
        EJitOptimizer O(R, Preserve, Machine->get());
        O.runPipeline(*M, Spec);
        EXPECT_FALSE(verifyModule(*M, &errs()));
        unsigned Marked = 0;
        for (Instruction &I : instructions(M->getFunction("value")))
          if (auto *LI = dyn_cast<LoadInst>(&I))
            Marked += LI->hasMetadata(MD_EJIT_PERIOD_CONST);
        if (Marked != (Different ? 1u : 0u)) M->print(errs(), nullptr);
        EXPECT_EQ(Marked, Different ? 1u : 0u);
        if (!Different) {
          auto *V = dyn_cast<ConstantInt>(cast<ReturnInst>(
              M->getFunction("value")->back().getTerminator())->getReturnValue());
          EXPECT_NE(V, nullptr);
          if (V) EXPECT_EQ(V->getZExtValue(), 19u);
        }
      }
}
#endif

TEST(EJitPreservedPointer, LoopCarriedPointerPhiIsNotAFieldWitness) {
  LLVMContext C;
  auto M = parseValueIR(C, R"(
    target datalayout = "e-p:64:64-i64:64"
    @cfg = external global ptr, !ejit.metadata !0
    define i32 @value(i8 %cell, i1 %again) !ejit.metadata !2 {
    entry:
      %root = load ptr, ptr @cfg
      br label %loop
    loop:
      %p = phi ptr [ %root, %entry ], [ %next, %loop ]
      %v = load i32, ptr %p, !ejit.period_const !7
      %next = getelementptr i32, ptr %p, i64 1
      br i1 %again, label %loop, label %exit
    exit:
      ret i32 %v
    }
    !0 = !{!1, !8}
    !1 = !{!"ejit_group_indexed", !"cell", i32 0}
    !2 = !{!3, !4}
    !3 = !{!"ejit_entry"}
    !4 = !{!"ejit_dim", !"cell", i32 0}
    !7 = !{}
    !8 = !{!"ejit_pointer_layout", i64 4, !9}
    !9 = !{i64 0, i64 4}
  )");
  ASSERT_TRUE(M);
  uint32_t Data[2] = {37, 41};
  void *Slot = Data;
  PeriodArrayRegistry R;
  R.registerArray("cell", "cfg", &Slot, 0);
  ASSERT_TRUE(R.registerPointerPeriodBounds("cfg", Slot, sizeof(Data)));
  EJitPreservedFieldPass P(R);
  P.setPreservedDimensions(valueContext());
  P.initFromModule(*M);
  FunctionAnalysisManager AM;
  auto &F = *M->getFunction("value");
  P.run(F, AM);
  EXPECT_TRUE(isa<LoadInst>(
      cast<ReturnInst>(F.back().getTerminator())->getReturnValue()));
  EXPECT_FALSE(verifyModule(*M, &errs()));
}

TEST(EJitPreservedPointer, StaticConstantGepOffsetsFiveAndNinetyFive) {
  for (bool Preserve : {false, true})
    for (bool BigEndian : {false, true})
      for (auto Tier : {CompileTier::Baseline, CompileTier::PGOUse}) {
        LLVMContext C;
        auto M = parseValueIR(C, R"(
          target datalayout = "e-p:64:64-i64:64"
          @cap = external global [128 x i8], !ejit.metadata !0
          declare void @unexpected()
          define i32 @value(i8 %cell) !ejit.metadata !2 {
            %a = load i8, ptr getelementptr inbounds (i8, ptr @cap, i64 5),
                      align 1, !ejit.period_const !7
            %b = load i16, ptr getelementptr inbounds (i8, ptr @cap, i64 95),
                      align 1, !ejit.period_const !7
            %cond = icmp eq i8 %a, 0
            br i1 %cond, label %good, label %bad
          bad:
            call void @unexpected()
            ret i32 0
          good:
            %v = zext i16 %b to i32
            ret i32 %v
          }
          !0 = !{!1, !8, !9}
          !1 = !{!"ejit_group", !"static"}
          !2 = !{!3, !4}
          !3 = !{!"ejit_entry"}
          !4 = !{!"ejit_dim", !"cell", i32 0}
          !7 = !{}
          !8 = !{!"ejit_period_const_field", i64 5}
          !9 = !{!"ejit_period_const_field", i64 95}
        )");
        ASSERT_TRUE(M);
        if (BigEndian)
          M->setDataLayout("E-p:64:64-i64:64");
        uint8_t Data[128]{};
        Data[BigEndian ? 96 : 95] = 37;
        PeriodArrayRegistry R;
        R.registerStaticVar("cap", Data);
        auto Spec = valueContext(5);
        Spec.tier = Tier;
        EJitOptimizer O(R, Preserve);
        O.runPipeline(*M, Spec);
        ASSERT_FALSE(verifyModule(*M, &errs()));
        for (Instruction &I : instructions(M->getFunction("value"))) {
          EXPECT_FALSE((isa<LoadInst, BranchInst, CallBase>(I)));
          if (auto *Ret = dyn_cast<ReturnInst>(&I)) {
            auto *Value = dyn_cast<ConstantInt>(Ret->getReturnValue());
            ASSERT_NE(Value, nullptr);
            EXPECT_EQ(Value->getZExtValue(), 37u);
          }
        }
      }
}

#ifndef EJIT_FREESTANDING
namespace {
static uint8_t ObservedCell;
static uint16_t ObservedSlot;
static void *ObservedAddress;
static void observeProbe(uint8_t Cell, uint16_t Slot, void *Address) {
  ObservedCell = Cell;
  ObservedSlot = Slot;
  ObservedAddress = Address;
}
} // namespace

TEST(EJitPreservedPointer, Real64SampleT2Comparison) {
  ASSERT_FALSE(InitializeNativeTarget());
  ASSERT_FALSE(InitializeNativeTargetAsmPrinter());
  for (RootKind Root : {RootKind::Array, RootKind::Pointer, RootKind::Absolute,
                        RootKind::StaticPointer, RootKind::FlattenedPointer})
    for (unsigned Cell : {0u, 5u})
      for (bool MarkRoot : {false, true})
      for (bool MissingEntryPeriod : {false, true})
      for (bool DynamicSlot : {false, true})
      for (bool Preserve : {false, true}) {
        if (MissingEntryPeriod && Root != RootKind::Pointer)
          continue;
        if (DynamicSlot && Root != RootKind::Pointer)
          continue;
        SCOPED_TRACE(::testing::Message() << unsigned(Root) << ',' << Cell
                     << ',' << MarkRoot << ',' << MissingEntryPeriod
                     << ',' << Preserve << ',' << DynamicSlot);
        Probe P(5, Root, true, false);
        P.RootAnnotated = MarkRoot;
        P.RetainRoot = true;
        P.FreeSlot = !DynamicSlot;
        if (DynamicSlot)
          for (unsigned C = 0; C != 6; ++C)
            for (unsigned S = 0; S != P.Slots; ++S)
              P.Data[(C * P.Slots + S) * 4] += S;
        const unsigned ObjectCell = Root == RootKind::StaticPointer ? 0 : Cell;
        PeriodArrayRegistry R;
        R.registerArray(MissingEntryPeriod ? "trp" :
                        Root == RootKind::StaticPointer ? "static" : "cell", "cfg",
                        Root == RootKind::Array
                            ? static_cast<void *>(P.Data.data())
                            : static_cast<void *>(&P.Pointer),
                        Root == RootKind::Array ? 6 : 0);
        if (Root != RootKind::Array && !MissingEntryPeriod)
          ASSERT_TRUE(
              R.registerPointerPeriodBounds("cfg", P.Pointer, 6 * 5 * 4));
        auto JOrErr = orc::LLJITBuilder().create();
        ASSERT_TRUE(bool(JOrErr));
        auto J = std::move(*JOrErr);
        if (!J->getTargetTriple().isOSBinFormatELF())
          GTEST_SKIP() << "The raw profile fixture requires an ELF host";
        orc::SymbolMap Symbols;
        Symbols[J->mangleAndIntern("cfg")] = orc::ExecutorSymbolDef(
            orc::ExecutorAddr::fromPtr(Root == RootKind::Array
                                           ? static_cast<void *>(P.Data.data())
                                           : static_cast<void *>(&P.Pointer)),
            JITSymbolFlags::Exported);
        Symbols[J->mangleAndIntern("observe")] =
            orc::ExecutorSymbolDef(orc::ExecutorAddr::fromPtr(&observeProbe),
                                   JITSymbolFlags::Exported);
        cantFail(J->getMainJITDylib().define(
            orc::absoluteSymbols(std::move(Symbols))));
        SpecializationContext Spec;
        Spec.fnName = "probe";
        Spec.dimensions.push_back({"cell", static_cast<uint8_t>(Cell)});
        Spec.tier = CompileTier::Instrumented;
        Spec.optLevel = ejit::OptimizationLevel::L2;
        EJitOptimizer Optimizer(R, Preserve);
        std::vector<std::string> Names;
        unsigned FinalMarked = 0;
        unsigned FinalPointerLoads = 0;
        std::optional<uint64_t> Entries;
        J->getIRTransformLayer().setTransform(
            [&](orc::ThreadSafeModule TSM,
                orc::MaterializationResponsibility &MR)
                -> Expected<orc::ThreadSafeModule> {
              orc::SymbolFlagsMap Flags;
              bool Invalid = false;
              TSM.withModuleDo([&](Module &M) {
                Optimizer.clearAnalyses();
                Optimizer.runPipeline(M, Spec);
                Invalid = verifyModule(M, &errs());
                if (Spec.tier == CompileTier::Instrumented) {
                  Names.assign(Optimizer.getLastCounterNames().begin(),
                               Optimizer.getLastCounterNames().end());
                  for (const std::string &Name : Names) {
                    Flags[J->mangleAndIntern("__profc_" + Name)] =
                        JITSymbolFlags::Exported;
                    Flags[J->mangleAndIntern("__profd_" + Name)] =
                        JITSymbolFlags::Exported;
                  }
                } else {
                  if (auto Count = M.getFunction("probe")->getEntryCount())
                    Entries = Count->getCount();
                  for (Instruction &I : instructions(M.getFunction("probe")))
                    if (auto *LI = dyn_cast<LoadInst>(&I)) {
                      FinalMarked += LI->hasMetadata(MD_EJIT_PERIOD_CONST);
                      FinalPointerLoads += LI->getType()->isPointerTy();
                    }
                }
#if defined(EJIT_SRE_PGO_BRANCH_AUDIT) && defined(EJIT_DIAG_ENABLE)
                if (!Optimizer.getLastPeriodConstLoadSites().empty())
                  Flags[J->mangleAndIntern("__ejit_period_const_hits")] =
                      JITSymbolFlags::Exported;
#endif
                Optimizer.clearAnalyses();
              });
              if (Invalid)
                return createStringError(inconvertibleErrorCode(),
                                         "invalid parity IR");
              if (!Flags.empty())
                if (auto Err = MR.defineMaterializing(std::move(Flags)))
                  return std::move(Err);
              return std::move(TSM);
            });
        auto makeModule = [&]() {
          auto C = std::make_unique<LLVMContext>();
          SMDiagnostic Error;
          auto M = parseAssemblyString(P.ir(), Error, *C);
          EXPECT_NE(M, nullptr);
          if (MissingEntryPeriod) {
            auto *Group = cast<MDNode>(M->getGlobalVariable("cfg")
                                          ->getMetadata(MD_EJIT_METADATA)
                                          ->getOperand(0));
            Group->replaceOperandWith(1, MDString::get(*C, "trp"));
          }
          M->setDataLayout(J->getDataLayout());
          M->setTargetTriple(J->getTargetTriple());
          return orc::ThreadSafeModule(std::move(M), std::move(C));
        };
        cantFail(J->addIRModule(makeModule()));
        using Fn = uint32_t (*)(uint8_t, uint16_t, void *, bool);
        Fn T1 = cantFail(J->lookup("probe")).toPtr<Fn>();
        for (unsigned I = 0; I != 64; ++I) {
          EXPECT_EQ(T1(Cell, I, P.Data.data(), I & 1),
                    7 + ObjectCell + (DynamicSlot ? I % P.Slots : 0));
          EXPECT_EQ(ObservedCell, Cell);
          EXPECT_EQ(ObservedSlot, I);
          EXPECT_EQ(ObservedAddress, P.Data.data() + (ObjectCell * 5 + I % 5) * 4);
        }
        SmallVector<PgoCounterRef, 4> Counters;
        for (const std::string &Name : Names)
          Counters.push_back(
              {Name.c_str(), cantFail(J->lookup("__profc_" + Name)).getValue(),
               cantFail(J->lookup("__profd_" + Name)).getValue()});
        ASSERT_FALSE(Counters.empty());
        Spec.profileData = synthesizeProfileBuffer(Counters);
        ASSERT_FALSE(Spec.profileData.empty());
        Spec.tier = CompileTier::PGOUse;
        auto &JD = cantFail(J->createJITDylib("t2"));
        JD.addToLinkOrder(J->getMainJITDylib());
        cantFail(J->addIRModule(JD, makeModule()));
        Fn T2 = cantFail(J->lookup(JD, "probe")).toPtr<Fn>();
        ASSERT_TRUE(Entries.has_value());
        EXPECT_EQ(*Entries, 64u);
        EXPECT_EQ(FinalMarked, DynamicSlot ? 1u : 0u);
        EXPECT_EQ(FinalPointerLoads, 0u);
        for (unsigned I = 0; I != 64; ++I) {
          EXPECT_EQ(T2(Cell, I, P.Data.data(), I & 1),
                    7 + ObjectCell + (DynamicSlot ? I % P.Slots : 0));
          EXPECT_EQ(ObservedCell, Cell);
          EXPECT_EQ(ObservedSlot, I);
          EXPECT_EQ(ObservedAddress, P.Data.data() + (ObjectCell * 5 + I % 5) * 4);
        }
      }
}
#endif
