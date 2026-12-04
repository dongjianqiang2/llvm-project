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
#include "llvm/ExecutionEngine/Orc/LLJIT.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/TargetSelect.h"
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
         "!3 = !{!4, !5, !6";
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
          EXPECT_EQ(Bits.has_value(), Marked);
          EXPECT_EQ(Snapshot.fields.size(), Marked ? 1u : 0u);
          EXPECT_TRUE(Snapshot.complete);
          if (Marked && Bits)
            EXPECT_EQ(*Bits, reinterpret_cast<uintptr_t>(Slot));
          for (Instruction &I : instructions(F))
            if (auto *Call = dyn_cast<CallBase>(&I)) {
              EXPECT_EQ(Call->getArgOperand(0), F.getArg(0));
              EXPECT_EQ(Call->getArgOperand(1), F.getArg(1));
            }
        }
}

TEST(EJitPreservedPointer, RootValueRequiresRegistrationLifecycleAndSlotBounds) {
  for (unsigned Case = 0; Case != 7; ++Case) {
    SCOPED_TRACE(Case);
    LLVMContext C;
    auto M = parseValueIR(C, rootValueIR(true, false));
    ASSERT_TRUE(M);
    uint32_t Object = 37;
    void *Slot = &Object;
    PeriodArrayRegistry R;
    auto Spec = valueContext();
    if (Case != 0)
      R.registerArray("cell", "cfg", &Slot, 0);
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
          LI->setOperand(0, B.CreateGEP(B.getInt8Ty(), LI->getPointerOperand(),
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
    EXPECT_FALSE(pointerBits(cast<ReturnInst>(M->getFunction("value")->back()
                                                .getTerminator())
                                 ->getReturnValue()).has_value());
    EXPECT_FALSE(verifyModule(*M, &errs()));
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
      EXPECT_EQ(pointerBits(Call->getArgOperand(0)),
                reinterpret_cast<uintptr_t>(&Object));
  P.run(*M->getFunction("helper"), AM);
  auto *Folded = dyn_cast<ConstantInt>(cast<ReturnInst>(
      M->getFunction("helper")->back().getTerminator())->getReturnValue());
  ASSERT_NE(Folded, nullptr);
  EXPECT_EQ(Folded->getZExtValue(), 37u);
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
      for (bool Preserve : {false, true}) {
        Probe P(5, Root, true, false);
        P.RootAnnotated = MarkRoot;
        const unsigned ObjectCell = Root == RootKind::StaticPointer ? 0 : Cell;
        PeriodArrayRegistry R;
        R.registerArray(Root == RootKind::StaticPointer ? "static" : "cell", "cfg",
                        Root == RootKind::Array
                            ? static_cast<void *>(P.Data.data())
                            : static_cast<void *>(&P.Pointer),
                        Root == RootKind::Array ? 6 : 0);
        if (Root != RootKind::Array)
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
                    if (auto *LI = dyn_cast<LoadInst>(&I))
                      FinalMarked += LI->hasMetadata(MD_EJIT_PERIOD_CONST);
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
          M->setDataLayout(J->getDataLayout());
          M->setTargetTriple(J->getTargetTriple());
          return orc::ThreadSafeModule(std::move(M), std::move(C));
        };
        cantFail(J->addIRModule(makeModule()));
        using Fn = uint32_t (*)(uint8_t, uint16_t, void *, bool);
        Fn T1 = cantFail(J->lookup("probe")).toPtr<Fn>();
        for (unsigned I = 0; I != 64; ++I) {
          EXPECT_EQ(T1(Cell, I, P.Data.data(), I & 1), 7 + ObjectCell);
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
        EXPECT_EQ(FinalMarked, 0u);
        for (unsigned I = 0; I != 64; ++I) {
          EXPECT_EQ(T2(Cell, I, P.Data.data(), I & 1), 7 + ObjectCell);
          EXPECT_EQ(ObservedCell, Cell);
          EXPECT_EQ(ObservedSlot, I);
          EXPECT_EQ(ObservedAddress, P.Data.data() + (ObjectCell * 5 + I % 5) * 4);
        }
      }
}
#endif
