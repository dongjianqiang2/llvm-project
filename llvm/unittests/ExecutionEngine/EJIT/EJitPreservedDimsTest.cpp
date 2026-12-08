//===-- EJitPreservedDimsTest.cpp - Load-only specialization tests --------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "llvm/AsmParser/Parser.h"
#include "llvm/ExecutionEngine/EJIT/EJitOptimizer.h"
#include "llvm/ExecutionEngine/EJIT/EJitPreservedScalar.h"
#include "llvm/ExecutionEngine/EJIT/EJitPreservedFieldPass.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Transforms/EmbeddedJIT/EJitFreeDim.h"
#include "gtest/gtest.h"
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

using namespace llvm;
using namespace llvm::ejit;

static std::string staticConfigIR(bool Pointer, StringRef Period = "static",
                                  bool Indexed = false, bool Layout = true,
                                  unsigned Element = 0) {
  return std::string(R"(
    target datalayout = "e-p:64:64-i64:64-n32:64-S128"
    %StaticCfg = type { i32, i32 }
    @static_cfg = external global )") +
      (Pointer ? "ptr" : Indexed ? "[2 x %StaticCfg]" : "%StaticCfg") +
      ", !ejit.metadata !0\n"
      "declare void @observe_static(i64, ptr)\n"
      "define i32 @f(i64 %cell, i64 %trp, i32 %x) !ejit.metadata !3 {\n" +
      (Pointer ? "  %root = load ptr, ptr @static_cfg\n" : "") +
      "  %p = getelementptr " +
      (Indexed && !Pointer ? "[2 x %StaticCfg], ptr @static_cfg, i64 0, i64 "
                           : std::string("%StaticCfg, ptr ") +
                                 (Pointer ? "%root" : "@static_cfg") + ", i64 ") +
      std::to_string(Element) +
      R"(, i32 1
        %v = load i32, ptr %p, align 4, !ejit.period_const !7
        call void @observe_static(i64 %cell, ptr %p)
        ret i32 %v
      }
      !0 = !{!1, !2)" + (Pointer && Layout ? std::string(", !8") : "") +
      "}\n!1 = !{!\"" + (Indexed ? "ejit_group_indexed" : "ejit_group") +
      "\", !\"" + Period.str() + "\"" +
      (Indexed ? std::string(Pointer ? ", i32 0" : ", i32 2") : "") +
      R"(}
      !2 = !{!"ejit_period_const_field", i64 4}
      !3 = !{!4, !5}
      !4 = !{!"ejit_entry"}
      !5 = !{!"ejit_dim", !"cell", i32 0}
      !7 = !{}
      !8 = !{!"ejit_pointer_layout", i64 8, !9}
      !9 = !{i64 4, i64 4}
      )";
}

namespace {

static const char *Metadata = R"(
!0 = !{!1, !2}
!1 = !{!"ejit_group_indexed", !"cell", i64 6}
!2 = !{!"ejit_period_const_field", i64 0}
!3 = !{!4, !5, !6}
!4 = !{!"ejit_entry"}
!5 = !{!"ejit_dim", !"cell", i32 0}
!6 = !{!"ejit_dim", !"trp", i32 1}
!7 = !{}
)";

static const char *DynamicBody = R"(
  %gp = getelementptr [6 x %Cfg], ptr @cfg, i64 0, i64 %cell, i32 0
  %gain = load i32, ptr %gp, !ejit.period_const !7
  %lp = getelementptr [6 x %Cfg], ptr @cfg, i64 0, i64 %cell, i32 1, i64 %trp
  %live = load i32, ptr %lp
  %product = mul i32 %x, %gain
  %sum = add i32 %product, %live
  store i32 %sum, ptr %lp
  %ci = trunc i64 %cell to i32
  %result = add i32 %sum, %ci
  ret i32 %result
)";

static SpecializationContext context(uint8_t Cell = 2) {
  SpecializationContext C;
  C.fnName = "f";
  C.dimensions.push_back({"cell", Cell});
  C.dimensions.push_back({"trp", 1});
  return C;
}

static std::unique_ptr<Module> parseIR(LLVMContext &C, StringRef IR) {
  SMDiagnostic Error;
  auto M = parseAssemblyString(IR, Error, C);
  if (!M)
    Error.print("EJitPreservedDimsTest", errs());
  return M;
}

static std::unique_ptr<Module> parse(LLVMContext &C, StringRef Body,
                                     StringRef Extra = "") {
  return parseIR(C, std::string(R"(
    target datalayout = "e-m:e-i64:64-i128:128-n32:64-S128"
    %Cfg = type { i32, [2 x i32] }
    @cfg = external global [6 x %Cfg], !ejit.metadata !0
  )") + Extra.str() + R"(
    define i32 @f(i64 %cell, i64 %trp, i32 %x) !ejit.metadata !3 {
  )" + Body.str() + "\n}\n" +
                        Metadata);
}

static unsigned markedLoads(const Module &M) {
  unsigned Count = 0;
  for (const Function &F : M)
    for (const Instruction &I : instructions(F))
      if (const auto *LI = dyn_cast<LoadInst>(&I))
        Count += LI->hasMetadata(MD_EJIT_PERIOD_CONST);
  return Count;
}

static unsigned loads(const Function &F) {
  unsigned Count = 0;
  for (const Instruction &I : instructions(F))
    Count += isa<LoadInst>(I);
  return Count;
}

static void replace(Module &M, PeriodArrayRegistry &R,
                    const SpecializationContext &C) {
  EJitPreservedFieldPass P(R, C.boundPointers, C.fnName);
  P.setPreservedDimensions(C);
  P.initFromModule(M);
  FunctionAnalysisManager AM;
  for (Function &F : M)
    if (!F.isDeclaration())
      P.run(F, AM);
  EXPECT_FALSE(verifyModule(M, &errs()));
}

TEST(PreservedStatic, ScalarFoldsWithoutDimension) {
  LLVMContext C;
  auto M = parseIR(C, staticConfigIR(false));
  ASSERT_TRUE(M);
  uint8_t Data[8] = {0, 0, 0, 0, 37, 0, 0, 0};
  PeriodArrayRegistry R;
  R.registerStaticVar("static_cfg", Data);
  replace(*M, R, context());
  EXPECT_EQ(markedLoads(*M), 0u);
  auto *Return = cast<ReturnInst>(M->getFunction("f")->back().getTerminator());
  auto *Value = dyn_cast<ConstantInt>(Return->getReturnValue());
  ASSERT_NE(Value, nullptr);
  EXPECT_EQ(Value->getZExtValue(), 37u);
}

static void checkStaticPointerField(bool Indexed, bool Bounds, bool Absolute) {
  LLVMContext C;
  auto M = parseIR(C, staticConfigIR(true, "static", Indexed));
  ASSERT_TRUE(M);
  uint8_t Data[8] = {0, 0, 0, 0, 43, 0, 0, 0};
  void *Pointer = Data;
  if (Absolute)
    for (Instruction &I : instructions(M->getFunction("f")))
      if (I.getName() == "v")
        I.setOperand(0, ConstantExpr::getIntToPtr(
            ConstantInt::get(Type::getInt64Ty(C),
                             reinterpret_cast<uintptr_t>(Data + 4)),
            PointerType::getUnqual(C)));
  PeriodArrayRegistry R;
  if (Indexed)
    R.registerArray("static", "static_cfg", &Pointer, 0);
  else
    R.registerStaticVar("static_cfg", &Pointer);
  if (Bounds)
    ASSERT_TRUE(R.registerPointerPeriodBounds("static_cfg", Pointer, sizeof(Data)));
  auto *F = M->getFunction("f");
  LoadInst *Root = nullptr;
  GetElementPtrInst *Address = nullptr;
  for (Instruction &I : instructions(F)) {
    if (I.getName() == "root")
      Root = cast<LoadInst>(&I);
    if (I.getName() == "p")
      Address = cast<GetElementPtrInst>(&I);
  }
  ASSERT_NE(Root, nullptr);
  ASSERT_NE(Address, nullptr);
  replace(*M, R, context());
  EXPECT_EQ(markedLoads(*M), 0u);
  EXPECT_EQ(loads(*M->getFunction("f")), 0u);
  for (Instruction &I : instructions(M->getFunction("f"))) {
    if (auto *Call = dyn_cast<CallBase>(&I)) {
      EXPECT_EQ(Call->getArgOperand(0), M->getFunction("f")->getArg(0));
      EXPECT_EQ(Call->getArgOperand(1), Address);
      auto *Base = dyn_cast<ConstantExpr>(Address->getPointerOperand());
      ASSERT_NE(Base, nullptr);
      ASSERT_EQ(Base->getOpcode(), Instruction::IntToPtr);
      EXPECT_EQ(cast<ConstantInt>(Base->getOperand(0))->getZExtValue(),
                reinterpret_cast<uintptr_t>(Data));
    }
    if (auto *Return = dyn_cast<ReturnInst>(&I)) {
      auto *Value = dyn_cast<ConstantInt>(Return->getReturnValue());
      ASSERT_NE(Value, nullptr);
      EXPECT_EQ(Value->getZExtValue(), 43u);
    }
  }
}

TEST(PreservedStatic, RegisteredStableRootAndFieldFoldTogether) {
  for (bool Indexed : {false, true})
    for (bool Bounds : {false, true})
      for (bool Absolute : {false, true}) {
        SCOPED_TRACE(Indexed);
        SCOPED_TRACE(Bounds);
        SCOPED_TRACE(Absolute);
        checkStaticPointerField(Indexed, Bounds, Absolute);
      }
}

TEST(PreservedStatic, RejectsMissingLifecycleRegistrationAndBounds) {
  struct Case {
    bool Pointer;
    const char *Period;
    bool Indexed;
    bool Layout;
    unsigned Element;
    bool Registered;
    unsigned Bounds;
    const char *Reason;
  };
  const Case Cases[] = {
      {false, "other", false, true, 0, true, 16,
       "missing-lifecycle-dependency"},
      {false, "static", true, true, 0, true, 16,
       "missing-lifecycle-dependency"},
      {false, "static", false, true, 0, false, 16,
       "witness-root-not-registered"},
      {true, "static", false, false, 0, true, 16,
       "missing-or-invalid-pointer-layout"},
      {true, "static", false, true, 1, true, 16, "untracked-pointer-element"},
      {true, "other", false, true, 0, true, 16, "missing-entry-contract"},
      {true, "static", true, false, 0, true, 16,
       "missing-or-invalid-pointer-layout"},
      {true, "static", true, true, 1, true, 16, "untracked-pointer-element"},
      {true, "other", true, true, 0, true, 16, "missing-entry-contract"},
      {true, "static", true, true, 0, false, 16, "witness-root-not-registered"},
      {true, "static", true, true, 0, true, 4, "explicit-alias-bounds"},
      {true, "static", false, true, 0, false, 16,
       "witness-root-not-registered"},
      {true, "static", false, true, 0, true, 4, "explicit-alias-bounds"}};
  for (const auto &Test : Cases) {
    SCOPED_TRACE(Test.Reason);
    LLVMContext C;
    auto M = parseIR(C, staticConfigIR(Test.Pointer, Test.Period, Test.Indexed,
                                      Test.Layout, Test.Element));
    ASSERT_TRUE(M);
    alignas(64) uint8_t Data[16] = {0, 0, 0, 0, 37};
    void *Pointer = Data;
    PeriodArrayRegistry R;
    if (Test.Registered) {
      void *Storage = Test.Pointer ? static_cast<void *>(&Pointer) : Data;
      if (Test.Indexed)
        R.registerArray(Test.Period, "static_cfg", Storage, Test.Pointer ? 0 : 2);
      else
        R.registerStaticVar("static_cfg", Storage);
    }
    if (Test.Pointer)
      ASSERT_TRUE(R.registerPointerPeriodBounds("static_cfg", Pointer, Test.Bounds));
    EJitPreservedFieldPass Pass(R);
    Pass.setPreservedDimensions(context());
    Pass.initFromModule(*M);
    FunctionAnalysisManager AM;
    Pass.run(*M->getFunction("f"), AM);
    EXPECT_EQ(markedLoads(*M), 1u);
    EXPECT_EQ(Pass.preservedRejections().lookup(Test.Reason), 1u);
    EXPECT_EQ(Pass.preservedRejections().size(), 1u);
  }
}

TEST(PreservedStatic, ScalarFoldEliminatesGuardedTraceCalls) {
  for (auto Level : {ejit::OptimizationLevel::L2, ejit::OptimizationLevel::L3}) {
    LLVMContext C;
    std::string IR = staticConfigIR(false);
    const std::string Return = "ret i32 %v";
    IR.replace(IR.find(Return), Return.size(), R"(
      %enabled = icmp ne i32 %v, 0
      br i1 %enabled, label %trace, label %done
    trace:
      call void @trace_callback()
      br label %done
    done:
      ret i32 %v
    )");
    IR += "\ndeclare void @trace_callback()\n";
    auto M = parseIR(C, IR);
    ASSERT_TRUE(M);
    uint8_t Data[8] = {};
    PeriodArrayRegistry R;
    R.registerStaticVar("static_cfg", Data);
    auto Spec = context();
    Spec.optLevel = Level;
    EJitOptimizer Optimizer(R, true);
    Optimizer.runPipeline(*M, Spec);
    EXPECT_FALSE(verifyModule(*M, &errs()));
    EXPECT_EQ(markedLoads(*M), 0u);
    for (Instruction &I : instructions(M->getFunction("f")))
      if (auto *Call = dyn_cast<CallBase>(&I)) {
        ASSERT_NE(Call->getCalledFunction(), nullptr);
        EXPECT_NE(Call->getCalledFunction()->getName(), "trace_callback");
        EXPECT_EQ(Call->getArgOperand(0), M->getFunction("f")->getArg(0));
      }
    Optimizer.clearAnalyses();
  }
}

static void checkStaticRootSlotBounds(bool Indexed) {
  for (bool Absolute : {false, true}) {
    LLVMContext C;
    auto M = parseIR(C, staticConfigIR(true, "static", Indexed));
    ASSERT_TRUE(M);
    alignas(64) uint8_t Data[16] = {0, 0, 0, 0, 43};
    alignas(64) void *Pointer = Data;
    if (Absolute)
      for (Instruction &I : instructions(M->getFunction("f")))
        if (I.getName() == "v")
          cast<LoadInst>(&I)->setOperand(0, ConstantExpr::getIntToPtr(
              ConstantInt::get(Type::getInt64Ty(C),
                               reinterpret_cast<uintptr_t>(Data + 4)),
              PointerType::getUnqual(C)));
    PeriodArrayRegistry R;
    if (Indexed)
      R.registerArray("static", "static_cfg", &Pointer, 0);
    else
      R.registerStaticVar("static_cfg", &Pointer);
    ASSERT_TRUE(R.registerPointerPeriodBounds("static_cfg", Data, sizeof(Data)));
    ASSERT_TRUE(R.registerPointerPeriodBounds("slot_alias", &Pointer, 1));
    EJitPreservedFieldPass Pass(R);
    Pass.setPreservedDimensions(context());
    Pass.initFromModule(*M);
    FunctionAnalysisManager AM;
    Pass.run(*M->getFunction("f"), AM);
    EXPECT_EQ(markedLoads(*M), 1u);
    EXPECT_EQ(Pass.preservedRejections().lookup("explicit-pointer-slot-bounds"), 1u);
  }
}

TEST(PreservedStatic, RootSlotBoundsVetoDirectAndAbsoluteReads) {
  checkStaticRootSlotBounds(false);
  checkStaticRootSlotBounds(true);
}

TEST(PreservedStatic, RegisteredRootSlotMayFollowSeparatePointeeObject) {
  struct Storage {
    uint8_t Bytes[8] = {0, 0, 0, 0, 43};
    void *Pointer = Bytes;
  } Data;
  ASSERT_EQ(reinterpret_cast<uintptr_t>(&Data.Pointer),
            reinterpret_cast<uintptr_t>(Data.Bytes) + sizeof(Data.Bytes));
  LLVMContext C;
  auto M = parseIR(C, staticConfigIR(true));
  ASSERT_TRUE(M);
  PeriodArrayRegistry R;
  R.registerStaticVar("static_cfg", &Data.Pointer);
  ASSERT_TRUE(R.registerPointerPeriodBounds("static_cfg", Data.Bytes, sizeof(Data.Bytes)));
  replace(*M, R, context());
  EXPECT_EQ(markedLoads(*M), 0u);
  auto *Ret = cast<ReturnInst>(M->getFunction("f")->back().getTerminator());
  auto *Value = dyn_cast<ConstantInt>(Ret->getReturnValue());
  ASSERT_NE(Value, nullptr);
  EXPECT_EQ(Value->getZExtValue(), 43u);
}

TEST(PreservedStatic, UnrelatedRootsDoNotOverwriteRelevantBoundsFailure) {
  for (bool NoiseFirst : {false, true}) {
    LLVMContext C;
    const std::string Noise = "\n@noise = external global ptr, !ejit.metadata !0\n";
    std::string IR = staticConfigIR(true);
    IR.insert(NoiseFirst ? IR.find("@static_cfg =") : IR.size(), Noise);
    auto M = parseIR(C, IR);
    ASSERT_TRUE(M);
    alignas(64) uint8_t Data[128] = {};
    alignas(64) void *Pointer = Data;
    alignas(64) void *Other = Data + 64;
    for (Instruction &I : instructions(M->getFunction("f")))
      if (I.getName() == "v")
        cast<LoadInst>(&I)->setOperand(0, ConstantExpr::getIntToPtr(
            ConstantInt::get(Type::getInt64Ty(C),
                             reinterpret_cast<uintptr_t>(Data + 4)),
            PointerType::getUnqual(C)));
    PeriodArrayRegistry R;
    R.registerStaticVar("static_cfg", &Pointer);
    R.registerStaticVar("noise", &Other);
    ASSERT_TRUE(R.registerPointerPeriodBounds("static_cfg", Data, 4));
    ASSERT_TRUE(R.registerPointerPeriodBounds("noise_slot", &Other, 1));
    EJitPreservedFieldPass Pass(R);
    Pass.setPreservedDimensions(context());
    Pass.initFromModule(*M);
    FunctionAnalysisManager AM;
    Pass.run(*M->getFunction("f"), AM);
    EXPECT_EQ(markedLoads(*M), 1u);
    EXPECT_EQ(Pass.preservedRejections().lookup("explicit-alias-bounds"), 1u);
    EXPECT_EQ(Pass.preservedRejections().size(), 1u);
  }
}

TEST(PreservedStatic, RejectionTallyExcludesUnmarkedLoadsAndResetsPerFunction) {
  LLVMContext C;
  auto M = parseIR(C, R"(
    target datalayout = "e-p:64:64"
    @unregistered = external global i8
    define i8 @f(i64 %cell) !ejit.metadata !0 {
      %v = load i8, ptr @unregistered, !ejit.period_const !3
      %u = load i8, ptr @unregistered
      %sum = add i8 %v, %u
      ret i8 %sum
    }
    define i8 @outside() {
      %v = load i8, ptr @unregistered, !ejit.period_const !3
      ret i8 %v
    }
    !0 = !{!1, !2}
    !1 = !{!"ejit_entry"}
    !2 = !{!"ejit_dim", !"cell", i32 0}
    !3 = !{}
  )");
  ASSERT_TRUE(M);
  PeriodArrayRegistry R;
  EJitPreservedFieldPass Pass(R);
  Pass.setPreservedDimensions(context());
  Pass.initFromModule(*M);
  FunctionAnalysisManager AM;
  Pass.run(*M->getFunction("f"), AM);
  EXPECT_EQ(Pass.preservedRejections().size(), 1u);
  EXPECT_EQ(Pass.preservedRejections().lookup("gv-not-period-registered"), 1u);
  Pass.run(*M->getFunction("outside"), AM);
  EXPECT_EQ(Pass.preservedRejections().size(), 1u);
  EXPECT_EQ(Pass.preservedRejections().lookup("outside-preserved-closure"), 1u);
}

TEST(PreservedStatic, InvalidContextFailureIsVisible) {
  LLVMContext C;
  auto M = parseIR(C, staticConfigIR(false));
  ASSERT_TRUE(M);
  auto Spec = context();
  while (Spec.dimensions.size() <= EJIT_ICACHE_MAX_DIMS)
    Spec.dimensions.push_back({"extra", 0});
  PeriodArrayRegistry R;
  EJitPreservedFieldPass Pass(R);
  Pass.setPreservedDimensions(Spec);
  Pass.initFromModule(*M);
  FunctionAnalysisManager AM;
  Pass.run(*M->getFunction("f"), AM);
  StringRef Reason = "context-invalid";
  EXPECT_EQ(Pass.preservedInitializationRejection(), Reason);
  EXPECT_EQ(Pass.preservedRejections().lookup(Reason), 1u);
  EXPECT_EQ(markedLoads(*M), 1u);
}

class PreservedDimsTest : public testing::Test {
protected:
  LLVMContext C;
  PeriodArrayRegistry R;
  // Target bytes, not host-endian integers.
  uint8_t Data[6 * 12] = {};
  void SetUp() override {
    for (unsigned I = 0; I != 6; ++I)
      Data[I * 12] = 7;
    R.registerArray("cell", "cfg", Data, 6);
  }
};

TEST_F(PreservedDimsTest, LoadOnlyKeepsDynamicAddressesAndCallArguments) {
  std::string Body = DynamicBody;
  Body.insert(Body.find("  ret i32 %result"),
              "  call void @observe(i64 %cell, i64 %trp, ptr %lp)\n");
  auto M = parse(C, Body, "declare void @observe(i64, i64, ptr)\n");
  ASSERT_TRUE(M);
  Function *F = M->getFunction("f");
  StoreInst *Store = nullptr;
  CallBase *Call = nullptr;
  for (Instruction &I : instructions(F)) {
    if (auto *S = dyn_cast<StoreInst>(&I))
      Store = S;
    if (auto *CB = dyn_cast<CallBase>(&I))
      Call = CB;
  }
  ASSERT_NE(Store, nullptr);
  ASSERT_NE(Call, nullptr);
  Value *Address = Store->getPointerOperand();
  replace(*M, R, context());
  EXPECT_EQ(markedLoads(*M), 0u);
  EXPECT_EQ(loads(*F), 1u);
  EXPECT_EQ(Store->getPointerOperand(), Address);
  EXPECT_EQ(Call->getArgOperand(0), F->getArg(0));
  EXPECT_EQ(Call->getArgOperand(1), F->getArg(1));
  EXPECT_EQ(Call->getArgOperand(2), Address);
}

TEST_F(PreservedDimsTest, SixCellsTwentyEntriesAndSingleFieldDifference) {
  Data[5 * 12] = 9;
  for (unsigned Entry = 0; Entry != 20; ++Entry)
    for (uint8_t Cell = 0; Cell != 6; ++Cell) {
      auto M = parse(C, R"(
        %p = getelementptr [6 x %Cfg], ptr @cfg, i64 0, i64 %cell, i32 0
        %v = load i32, ptr %p, !ejit.period_const !7
        ret i32 %v
      )");
      ASSERT_TRUE(M);
      std::string Name = "entry" + std::to_string(Entry);
      M->getFunction("f")->setName(Name);
      auto Spec = context(Cell);
      Spec.fnName = Name;
      replace(*M, R, Spec);
      auto *Ret =
          cast<ReturnInst>(M->getFunction(Name)->back().getTerminator());
      auto *V = dyn_cast<ConstantInt>(Ret->getReturnValue());
      ASSERT_NE(V, nullptr);
      EXPECT_EQ(V->getZExtValue(), Cell == 5 ? 9u : 7u);
    }
}

TEST_F(PreservedDimsTest, MissingDimensionAndOtherCellAreNotFolded) {
  auto M = parse(C, DynamicBody);
  ASSERT_TRUE(M);
  auto Spec = context();
  Spec.dimensions.clear();
  replace(*M, R, Spec);
  EXPECT_EQ(markedLoads(*M), 1u);
  auto Other = parse(C, R"(
    %next = add i64 %cell, 1
    %p = getelementptr [6 x %Cfg], ptr @cfg, i64 0, i64 %next, i32 0
    %v = load i32, ptr %p, !ejit.period_const !7
    ret i32 %v
  )");
  ASSERT_TRUE(Other);
  replace(*Other, R, context());
  EXPECT_EQ(markedLoads(*Other), 1u);
}

TEST_F(PreservedDimsTest, AtomicVolatileUnknownAndPoisonRemainLoads) {
  const char *Bodies[] = {
      R"(%p = getelementptr [6 x %Cfg], ptr @cfg, i64 0, i64 %cell, i32 0
         %v = load volatile i32, ptr %p, !ejit.period_const !7
         ret i32 %v)",
      R"(%p = getelementptr [6 x %Cfg], ptr @cfg, i64 0, i64 %cell, i32 0
         %v = load atomic i32, ptr %p monotonic, align 4, !ejit.period_const !7
         ret i32 %v)",
      R"(%b = icmp eq i32 %x, 0
         %i = select i1 %b, i64 %cell, i64 5
         %p = getelementptr [6 x %Cfg], ptr @cfg, i64 0, i64 %i, i32 0
         %v = load i32, ptr %p, !ejit.period_const !7
         ret i32 %v)",
      R"(%i = add nuw i64 %cell, -1
         %p = getelementptr [6 x %Cfg], ptr @cfg, i64 0, i64 %i, i32 0
         %v = load i32, ptr %p, !ejit.period_const !7
         ret i32 %v)"};
  for (const char *Body : Bodies) {
    auto M = parse(C, Body);
    ASSERT_TRUE(M);
    replace(*M, R, context());
    EXPECT_EQ(markedLoads(*M), 1u);
  }
}

TEST_F(PreservedDimsTest, RegisteredRootDoesNotAuthorizeUnboundedPointee) {
  auto M = parse(C, R"(
    %base = load ptr, ptr @pointer
    %p = getelementptr i32, ptr %base, i64 %cell
    %v = load i32, ptr %p, !ejit.period_const !7
    ret i32 %v
  )",
                 "@pointer = external global ptr, !ejit.metadata !0\n");
  ASSERT_TRUE(M);
  void *Pointer = Data;
  R.registerArray("cell", "pointer", &Pointer, 6);
  replace(*M, R, context());
  EXPECT_EQ(loads(*M->getFunction("f")), 2u);
  EXPECT_EQ(markedLoads(*M), 1u);
}

static const char *Helper = R"(
define internal i32 @helper(i64 %not_named_cell) noinline {
  %p = getelementptr [6 x %Cfg], ptr @cfg, i64 0, i64 %not_named_cell, i32 0
  %v = load i32, ptr %p, !ejit.period_const !7
  ret i32 %v
}
)";

TEST_F(PreservedDimsTest, HelperInferenceUsesAllDirectCallEdges) {
  const char *Body = "%v = call i32 @helper(i64 %cell)\nret i32 %v\n";
  auto M = parse(C, Body, Helper);
  ASSERT_TRUE(M);
  replace(*M, R, context());
  EXPECT_EQ(markedLoads(*M), 0u);
  auto Conflict = parse(C, R"(
    %next = add i64 %cell, 1
    %a = call i32 @helper(i64 %cell)
    %b = call i32 @helper(i64 %next)
    %r = add i32 %a, %b
    ret i32 %r
  )",
                        Helper);
  ASSERT_TRUE(Conflict);
  replace(*Conflict, R, context());
  EXPECT_EQ(markedLoads(*Conflict), 1u);
  auto Escaped =
      parse(C, Body, std::string(Helper) + "@escape = global ptr @helper\n");
  ASSERT_TRUE(Escaped);
  replace(*Escaped, R, context());
  EXPECT_EQ(markedLoads(*Escaped), 1u);
  auto Outside = parse(C, Body, std::string(Helper) + R"(
    define i32 @outside(i64 %unknown) {
      %v = call i32 @helper(i64 %unknown)
      ret i32 %v
    }
  )");
  ASSERT_TRUE(Outside);
  replace(*Outside, R, context());
  EXPECT_EQ(markedLoads(*Outside), 1u);
}

TEST_F(PreservedDimsTest, ReinitializationDiscardsDeletedIRMaps) {
  auto M = parse(C, DynamicBody);
  ASSERT_TRUE(M);
  EJitPreservedFieldPass P(R);
  P.setPreservedDimensions(context());
  P.initFromModule(*M);
  M.reset();
  auto Next = parse(C, DynamicBody);
  ASSERT_TRUE(Next);
  P.setPreservedDimensions(context(3));
  P.initFromModule(*Next);
  FunctionAnalysisManager AM;
  P.run(*Next->getFunction("f"), AM);
  EXPECT_FALSE(verifyModule(*Next, &errs()));
  EXPECT_EQ(markedLoads(*Next), 0u);
}

TEST_F(PreservedDimsTest, LastRoundAfterUnrollingRetainsContext) {
  auto M = parseIR(C, std::string(R"(
    target datalayout = "e-m:e-i64:64-i128:128-n32:64-S128"
    @cfg = external global [6 x [2 x i32]], !ejit.metadata !0
    define i32 @f(i64 %cell, i64 %trp, i32 %x) !ejit.metadata !3 {
    entry:
      br label %loop
    loop:
      %i = phi i64 [0, %entry], [%next, %loop]
      %sum = phi i32 [0, %entry], [%add, %loop]
      %p = getelementptr [6 x [2 x i32]], ptr @cfg, i64 0, i64 %cell, i64 %i
      %v = load i32, ptr %p, !ejit.period_const !7
      %add = add i32 %sum, %v
      %next = add nuw i64 %i, 1
      %again = icmp ult i64 %next, 2
      br i1 %again, label %loop, label %exit
    exit:
      ret i32 %add
    }
  )") + Metadata);
  ASSERT_TRUE(M);
  uint8_t Values[6 * 8] = {};
  Values[2 * 8] = 7;
  Values[2 * 8 + 4] = 9;
  PeriodArrayRegistry Local;
  Local.registerArray("cell", "cfg", Values, 6);
  auto Spec = context();
  replace(*M, Local, Spec);
  EXPECT_EQ(markedLoads(*M), 1u);
  Spec.optLevel = ejit::OptimizationLevel::L3;
  EJitOptimizer Optimizer(Local, true);
  Optimizer.runPipeline(*M, Spec);
  EXPECT_FALSE(verifyModule(*M, &errs()));
  EXPECT_EQ(markedLoads(*M), 0u);
  auto *Ret = dyn_cast<ReturnInst>(M->getFunction("f")->back().getTerminator());
  ASSERT_NE(Ret, nullptr);
  auto *V = dyn_cast<ConstantInt>(Ret->getReturnValue());
  ASSERT_NE(V, nullptr);
  EXPECT_EQ(V->getZExtValue(), 16u);
  Optimizer.clearAnalyses();
}

TEST_F(PreservedDimsTest, ExplicitLegacyPolicyStillSpecializesArguments) {
  auto M = parse(C, "%v = trunc i64 %cell to i32\nret i32 %v\n");
  ASSERT_TRUE(M);
  EJitOptimizer Optimizer(R, false);
  Optimizer.runPipeline(*M, context());
  auto *Ret = cast<ReturnInst>(M->getFunction("f")->back().getTerminator());
  auto *V = dyn_cast<ConstantInt>(Ret->getReturnValue());
  ASSERT_NE(V, nullptr);
  EXPECT_EQ(V->getZExtValue(), 2u);
  Optimizer.clearAnalyses();
}

TEST_F(PreservedDimsTest, BorrowedBoundsAndLifecycleAreChecked) {
  const std::string IR = std::string(R"(
    target datalayout = "e-m:e-i64:64-i128:128-n32:64-S128"
    define i32 @f(i64 %cell, i64 %trp, i32 %x, ptr %object)
        !ejit.metadata !8 {
      %v = load i32, ptr %object
      %p = getelementptr i8, ptr %object, i64 4
      %live = load i32, ptr %p
      %sum = add i32 %live, %v
      store i32 %sum, ptr %p
      ret i32 %sum
    }
    !8 = !{!4, !5, !6, !9}
    !9 = !{!"ejit_bound_ptr", !"cell", i32 3, i64 8, !10}
    !10 = !{i64 0, i64 4}
  )") + Metadata;
  uint8_t Object[8] = {7, 0, 0, 0, 3, 0, 0, 0};
  for (unsigned Case = 0; Case != 5; ++Case) {
    auto M = parseIR(C, IR);
    ASSERT_TRUE(M);
    auto Spec = context();
    Spec.boundPointers.push_back(
        {Object, Case == 1 ? 4u : 8u, 3, Case == 3 ? 3u : 2u});
    if (Case == 2)
      Spec.dimensions.clear();
    if (Case == 4)
      Spec.boundPointers.push_back(Spec.boundPointers.front());
    replace(*M, R, Spec);
    EXPECT_EQ(loads(*M->getFunction("f")), Case == 0 ? 1u : 2u);
    unsigned Stores = 0;
    for (Instruction &I : instructions(M->getFunction("f")))
      Stores += isa<StoreInst>(I);
    EXPECT_EQ(Stores, 1u);
  }
}

TEST_F(PreservedDimsTest, BigEndianFloatBitsAndNarrowIntegers) {
  struct TestCase {
    const char *Type;
    uint64_t Bits;
    unsigned Bytes;
  };
  const TestCase Cases[] = {{"double", UINT64_C(0x8000000000000000), 8},
                            {"double", UINT64_C(0x7ff8000000001234), 8},
                            {"float", UINT64_C(0x7fc00123), 4},
                            {"i7", UINT64_C(0x65), 1}};
  for (const TestCase &Case : Cases) {
    uint8_t Bytes[6 * 8] = {};
    for (unsigned I = 0; I != Case.Bytes; ++I)
      Bytes[2 * 8 + I] = Case.Bits >> ((Case.Bytes - I - 1) * 8);
    PeriodArrayRegistry Local;
    Local.registerArray("cell", "cfg", Bytes, 6);
    const std::string IR = std::string(R"(
      target datalayout = "E-m:e-i64:64-i128:128-n32:64-S128"
      @cfg = external global [6 x i64], !ejit.metadata !0
      define )") + Case.Type +
                           R"( @f(i64 %cell, i64 %trp, i32 %x)
          !ejit.metadata !3 {
        %p = getelementptr [6 x i64], ptr @cfg, i64 0, i64 %cell
        %v = load )" + Case.Type +
                           R"(, ptr %p, !ejit.period_const !7
        ret )" + Case.Type +
                           " %v\n}\n" + Metadata;
    auto M = parseIR(C, IR);
    ASSERT_TRUE(M);
    replace(*M, Local, context());
    auto *Ret = cast<ReturnInst>(M->getFunction("f")->back().getTerminator());
    if (Case.Type[0] == 'i') {
      auto *V = dyn_cast<ConstantInt>(Ret->getReturnValue());
      ASSERT_NE(V, nullptr);
      EXPECT_EQ(V->getZExtValue(), Case.Bits);
    } else {
      auto *V = dyn_cast<ConstantFP>(Ret->getReturnValue());
      ASSERT_NE(V, nullptr);
      EXPECT_EQ(V->getValueAPF().bitcastToAPInt().getZExtValue(), Case.Bits);
    }
  }
}

TEST_F(PreservedDimsTest, AmbiguousShapeAddressSpaceAndOverflowStayDynamic) {
  const char *Bodies[] = {
      R"(%p = getelementptr [6 x %Cfg], ptr @cfg, i64 0, i64 6, i32 0
         %v = load i32, ptr %p, !ejit.period_const !7
         ret i32 %v)",
      R"(%p = getelementptr [6 x %Cfg], ptr @cfg, i64 9223372036854775807
         %v = load i32, ptr %p, !ejit.period_const !7
         ret i32 %v)",
      R"(%p = addrspacecast ptr @cfg to ptr addrspace(1)
         %v = load i32, ptr addrspace(1) %p, !ejit.period_const !7
         ret i32 %v)",
      R"(%outer = getelementptr inbounds [6 x %Cfg], ptr @cfg, i64 100
         %p = getelementptr [6 x %Cfg], ptr %outer, i64 -100
         %v = load i32, ptr %p, !ejit.period_const !7
         ret i32 %v)"};
  for (const char *Body : Bodies) {
    auto M = parse(C, Body);
    ASSERT_TRUE(M);
    replace(*M, R, context(0));
    EXPECT_EQ(markedLoads(*M), 1u);
  }
  auto M = parse(C, DynamicBody);
  ASSERT_TRUE(M);
  auto Spec = context();
  Spec.dimensions.push_back({"cell", 3});
  replace(*M, R, Spec);
  EXPECT_EQ(markedLoads(*M), 1u);
  PeriodArrayRegistry Wrong;
  Wrong.registerArray("cell", "cfg", Data, 5);
  auto N = parse(C, DynamicBody);
  ASSERT_TRUE(N);
  replace(*N, Wrong, context());
  EXPECT_EQ(markedLoads(*N), 1u);
}

static std::string unrelatedBudgetIR() {
  std::string Extra;
  for (unsigned I = 0; I != 1100; ++I) {
    std::string Name = std::to_string(I);
    Extra += "declare void @unused" + Name + "()\n";
    Extra += "define void @unrelated" + Name + "(i64 %a, i64 %b) {\n";
    for (unsigned J = 0; J != 4; ++J)
      Extra += "call void @unused" + Name + "()\n";
    Extra += "ret void\n}\n";
  }
  return Extra;
}

TEST(PreservedStatic, UnrelatedModuleSizeDoesNotDisableGlobalFold) {
  LLVMContext C;
  auto M = parseIR(C, staticConfigIR(false) + unrelatedBudgetIR());
  ASSERT_TRUE(M);
  uint8_t Data[8] = {0, 0, 0, 0, 37, 0, 0, 0};
  PeriodArrayRegistry R;
  R.registerStaticVar("static_cfg", Data);
  replace(*M, R, context());
  EXPECT_EQ(markedLoads(*M), 0u);
  auto *Ret = cast<ReturnInst>(M->getFunction("f")->back().getTerminator());
  auto *V = dyn_cast<ConstantInt>(Ret->getReturnValue());
  ASSERT_NE(V, nullptr);
  EXPECT_EQ(V->getZExtValue(), 37u);
}

TEST_F(PreservedDimsTest, UnrelatedModuleSizeKeepsSixCellFolds) {
  Data[5 * 12] = 9;
  for (uint8_t Cell = 0; Cell != 6; ++Cell) {
    auto M = parse(
        C, std::string("%h = call i32 @helper(i64 %cell)\n") + DynamicBody,
        unrelatedBudgetIR() + Helper);
    ASSERT_TRUE(M);
    replace(*M, R, context(Cell));
    EXPECT_EQ(markedLoads(*M), 0u);
    EXPECT_EQ(loads(*M->getFunction("f")), 1u);
    auto *Ret =
        cast<ReturnInst>(M->getFunction("helper")->back().getTerminator());
    auto *V = dyn_cast<ConstantInt>(Ret->getReturnValue());
    ASSERT_NE(V, nullptr);
    EXPECT_EQ(V->getZExtValue(), Cell == 5 ? 9u : 7u);
    auto *Call = cast<CallBase>(&M->getFunction("f")->front().front());
    EXPECT_EQ(Call->getArgOperand(0), M->getFunction("f")->getArg(0));
  }
}

TEST_F(PreservedDimsTest, MoreThan256RelevantHelpersInferInCallOrder) {
  std::string Extra = Helper;
  for (unsigned I = 0; I != 300; ++I) {
    std::string Next = I == 299 ? "helper" : "chain" + std::to_string(I + 1);
    Extra += "define internal i32 @chain" + std::to_string(I) +
             "(i64 %cell) {\n%v = call i32 @" + Next +
             "(i64 %cell)\nret i32 %v\n}\n";
  }
  auto M = parse(C, "%v = call i32 @chain0(i64 %cell)\nret i32 %v\n", Extra);
  ASSERT_TRUE(M);
  replace(*M, R, context());
  EXPECT_EQ(markedLoads(*M), 0u);
  EXPECT_FALSE(M->getFunction("f")->getArg(0)->use_empty());
}

TEST_F(PreservedDimsTest, HelperEdgeBudgetExhaustionKeepsRootAndSiblingFacts) {
  // 128 * 129 incoming argument evaluations exceed the per-helper budget.
  // The first formal is proved; a127 is only partly checked, last not at all.
  std::string Formals, Actuals;
  for (unsigned I = 0; I != 128; ++I) {
    Formals += "i64 %a" + std::to_string(I) + ", ";
    Actuals += "i64 %cell, ";
  }
  std::string Extra =
      std::string(Helper) + "define internal i32 @expensive(" + Formals +
      "i64 %last) {\n"
      "%p = getelementptr [6 x %Cfg], ptr @cfg, i64 0, i64 %a0, i32 0\n"
      "%v = load i32, ptr %p, !ejit.period_const !7\n"
      "%q = getelementptr [6 x %Cfg], ptr @cfg, i64 0, i64 %last, i32 0\n"
      "%w = load i32, ptr %q, !ejit.period_const !7\n"
      "%r = getelementptr [6 x %Cfg], ptr @cfg, i64 0, i64 %a127, i32 0\n"
      "%u = load i32, ptr %r, !ejit.period_const !7\n"
      "%sum = add i32 %v, %w\n%result = add i32 %sum, %u\n"
      "ret i32 %result\n}\n";
  std::string Body;
  for (unsigned I = 0; I != 129; ++I)
    Body += "%call" + std::to_string(I) + " = call i32 @expensive(" + Actuals +
            "i64 %cell)\n";
  Body += "%h = call i32 @helper(i64 %cell)\n";
  auto M = parse(C, Body + DynamicBody, Extra);
  ASSERT_TRUE(M);
  replace(*M, R, context());
  EXPECT_EQ(markedLoads(*M), 2u);
  EXPECT_EQ(loads(*M->getFunction("expensive")), 2u);
  EXPECT_EQ(loads(*M->getFunction("helper")), 0u);
  EXPECT_EQ(loads(*M->getFunction("f")), 1u);
  EXPECT_FALSE(M->getFunction("f")->getArg(0)->use_empty());
}

TEST_F(PreservedDimsTest, RecursiveRegionStaysLiveWithoutDisablingRoot) {
  for (bool Mutual : {false, true}) {
    std::string Extra = R"(
      define internal i32 @recursive(i64 %cell) {
        %p = getelementptr [6 x %Cfg], ptr @cfg, i64 0, i64 %cell, i32 0
        %v = load i32, ptr %p, !ejit.period_const !7
    )";
    Extra += std::string("%r = call i32 @") + (Mutual ? "other" : "recursive") +
             "(i64 2)\nret i32 %v\n}\n";
    if (Mutual)
      Extra += "define internal i32 @other(i64 %cell) {\n"
               "%v = call i32 @recursive(i64 2)\nret i32 %v\n}\n";
    auto M =
        parse(C, std::string("%r = call i32 @recursive(i64 2)\n") + DynamicBody,
              Extra);
    ASSERT_TRUE(M);
    replace(*M, R, context());
    EXPECT_EQ(markedLoads(*M), 1u);
    EXPECT_EQ(loads(*M->getFunction("recursive")), 1u);
    EXPECT_EQ(loads(*M->getFunction("f")), 1u);
  }
}

TEST_F(PreservedDimsTest, ExcessiveHelperCallersDoNotDisableOtherFolds) {
  for (unsigned Calls : {5000u, 16385u}) {
    std::string Extra = std::string(Helper) + R"(
    define internal i32 @crowded(i64 %cell) {
      %p = getelementptr [6 x %Cfg], ptr @cfg, i64 0, i64 %cell, i32 0
      %v = load i32, ptr %p, !ejit.period_const !7
      ret i32 %v
    }
  )";
    std::string Body;
    for (unsigned I = 0; I != Calls; ++I)
      Body += "%call" + std::to_string(I) + " = call i32 @crowded(i64 %cell)\n";
    Body += "%h = call i32 @helper(i64 %cell)\n";
    auto M = parse(C, Body + DynamicBody, Extra);
    ASSERT_TRUE(M);
    replace(*M, R, context());
    EXPECT_EQ(markedLoads(*M), Calls == 5000 ? 0u : 1u);
    EXPECT_EQ(loads(*M->getFunction("crowded")), Calls == 5000 ? 0u : 1u);
    EXPECT_EQ(loads(*M->getFunction("helper")), 0u);
    EXPECT_EQ(loads(*M->getFunction("f")), 1u);
  }
}

TEST_F(PreservedDimsTest, LateDisagreeingCallerDoesNotPublishPartialProof) {
  std::string Body;
  for (unsigned I = 0; I != 5000; ++I)
    Body += "%call" + std::to_string(I) + " = call i32 @helper(i64 %cell)\n";
  auto M = parse(C, Body + DynamicBody, Helper);
  ASSERT_TRUE(M);
  // Place the disagreement last in the actual use-list traversal, independent
  // of the assembly parser's use-list order.
  CallBase *Last = nullptr;
  unsigned Callers = 0;
  for (User *U : M->getFunction("helper")->users()) {
    Last = dyn_cast<CallBase>(U);
    ASSERT_NE(Last, nullptr);
    ++Callers;
  }
  ASSERT_EQ(Callers, 5000u);
  ASSERT_NE(Last, nullptr);
  Last->setArgOperand(0, ConstantInt::get(Type::getInt64Ty(C), 3));
  replace(*M, R, context(2));
  EXPECT_EQ(markedLoads(*M), 1u);
  EXPECT_EQ(loads(*M->getFunction("helper")), 1u);
  EXPECT_EQ(loads(*M->getFunction("f")), 1u);
  EXPECT_FALSE(M->getFunction("f")->getArg(0)->use_empty());
}

TEST_F(PreservedDimsTest, LargeModuleForeignCallerKeepsHelperLive) {
  std::string Extra = unrelatedBudgetIR() + Helper + R"(
    define internal i32 @foreign(i64 %unknown) {
      %v = call i32 @helper(i64 %unknown)
      ret i32 %v
    }
  )";
  auto M =
      parse(C, std::string("%h = call i32 @helper(i64 %cell)\n") + DynamicBody,
            Extra);
  ASSERT_TRUE(M);
  EXPECT_TRUE(M->getFunction("foreign")->use_empty());
  replace(*M, R, context());
  EXPECT_EQ(markedLoads(*M), 1u);
  EXPECT_EQ(loads(*M->getFunction("helper")), 1u);
  EXPECT_EQ(loads(*M->getFunction("f")), 1u);
  auto *Call = cast<CallBase>(&M->getFunction("f")->front().front());
  EXPECT_EQ(Call->getArgOperand(0), M->getFunction("f")->getArg(0));
}

TEST_F(PreservedDimsTest, RecursiveCallerBlocksSharedDownstreamHelper) {
  std::string Extra = std::string(Helper) + R"(
    define internal i32 @recursive(i64 %cell) {
      %r = call i32 @recursive(i64 2)
      %v = call i32 @helper(i64 2)
      ret i32 %v
    }
  )";
  auto M = parse(C, std::string(R"(
    %h = call i32 @helper(i64 %cell)
    %r = call i32 @recursive(i64 2)
  )") + DynamicBody,
                 Extra);
  ASSERT_TRUE(M);
  replace(*M, R, context(2));
  EXPECT_EQ(markedLoads(*M), 1u);
  EXPECT_EQ(loads(*M->getFunction("helper")), 1u);
  EXPECT_EQ(loads(*M->getFunction("f")), 1u);
  auto *Call = cast<CallBase>(&M->getFunction("f")->front().front());
  EXPECT_EQ(Call->getArgOperand(0), M->getFunction("f")->getArg(0));
}

TEST_F(PreservedDimsTest, FreeDimWitnessIsLoadOnlyNotACallProof) {
  auto M = parseIR(C, std::string(R"(
    target datalayout = "e-m:e-i64:64-i128:128-n32:64-S128"
    @cfg = external global [6 x [2 x i32]], !ejit.metadata !0
    define i32 @f(i64 %cell, i64 %slot, i32 %x) !ejit.metadata !8 {
      %p = getelementptr [6 x [2 x i32]], ptr @cfg, i64 0, i64 %cell, i64 %slot
      %v = load i32, ptr %p, !ejit.period_const !7
      store i32 %x, ptr %p
      call void @observe(i64 %slot)
      %c = call i32 @helper(i64 %slot)
      %r = add i32 %c, %v
      ret i32 %r
    }
    declare void @observe(i64)
    define internal i32 @helper(i64 %unknown) noinline {
      %p = getelementptr [6 x [2 x i32]], ptr @cfg, i64 0, i64 2, i64 %unknown
      %v = load i32, ptr %p, !ejit.period_const !7
      ret i32 %v
    }
    !8 = !{!4, !5, !9}
    !9 = !{!"ejit_free_dim", !"", i32 1}
  )") + Metadata);
  ASSERT_TRUE(M);
  uint8_t Values[6 * 8] = {};
  Values[2 * 8] = 7;
  Values[2 * 8 + 4] = 7;
  PeriodArrayRegistry Local;
  Local.registerArray("cell", "cfg", Values, 6);
  auto Spec = context();
  Spec.dimensions.pop_back();
  replace(*M, Local, Spec);
  EXPECT_EQ(markedLoads(*M), 1u);
  EXPECT_EQ(loads(*M->getFunction("f")), 0u);
  EXPECT_EQ(loads(*M->getFunction("helper")), 1u);
  EXPECT_FALSE(M->getFunction("f")->getArg(1)->use_empty());
}

TEST_F(PreservedDimsTest, LocalWitnessFoldsOnlyTheMarkedAddress) {
  auto M = parse(C, R"(
    %slot = call i64 @__ejit_local_free_dim_v1_i64(i64 %trp)
    %base = getelementptr [6 x %Cfg], ptr @cfg, i64 0, i64 %cell, i32 0
    %p = getelementptr i32, ptr %base, i64 %slot
    %v = load i32, ptr %p, !ejit.period_const !7
    store i64 %slot, ptr @observed
    ret i32 %v
  )",
                 R"(
    @observed = external global i64
    declare i64 @__ejit_local_free_dim_v1_i64(i64) #0
    attributes #0 = { nounwind willreturn memory(none) "ejit.local_free_dim"="v1" }
  )");
  ASSERT_TRUE(M);
  auto Spec = context();
  Spec.dimensions.pop_back();
  replace(*M, R, Spec);
  Function *F = M->getFunction("f");
  EXPECT_EQ(loads(*F), 0u);
  EXPECT_TRUE(lowerEJitLocalFreeDims(*M));
  for (Instruction &I : instructions(*F))
    if (auto *Store = dyn_cast<StoreInst>(&I))
      EXPECT_EQ(Store->getValueOperand(), F->getArg(1));
  EXPECT_FALSE(verifyModule(*M, &errs()));
}

#ifndef EJIT_FREESTANDING
// Real LLVM optimization, CodeGen, JITLink, counters and generated execution.
// This is a pipeline test, NOT a group/session/publication or SRE-board test.
TEST(EJitPreservedDimsNative, RealGenUseAndDynamicStores) {
  ASSERT_FALSE(InitializeNativeTarget());
  ASSERT_FALSE(InitializeNativeTargetAsmPrinter());
  auto JOrErr = orc::LLJITBuilder().create();
  ASSERT_TRUE(static_cast<bool>(JOrErr));
  auto J = std::move(*JOrErr);
  if (!J->getTargetTriple().isOSBinFormatELF())
    GTEST_SKIP() << "The raw-LLJIT profile test currently requires an ELF host";
  struct ConfigRow {
    uint32_t Gain;
    uint32_t Live[2];
  } Rows[6] = {};
  for (auto &Row : Rows)
    Row.Gain = 7;
  PeriodArrayRegistry R;
  R.registerArray("cell", "cfg", Rows, 6);
  orc::SymbolMap Symbols;
  Symbols[J->mangleAndIntern("cfg")] = orc::ExecutorSymbolDef(
      orc::ExecutorAddr::fromPtr(Rows), JITSymbolFlags::Exported);
  cantFail(
      J->getMainJITDylib().define(orc::absoluteSymbols(std::move(Symbols))));

  auto TC = std::make_unique<LLVMContext>();
  auto T1 = parse(*TC, DynamicBody);
  ASSERT_TRUE(T1);
  T1->setDataLayout(J->getDataLayout());
  T1->setTargetTriple(J->getTargetTriple());
  auto Spec = context();
  Spec.tier = CompileTier::Instrumented;
  EJitOptimizer Optimizer(R, true);
  std::vector<std::string> Names;
  bool SawT1 = false;
  bool SawT2 = false;
  std::optional<uint64_t> T2Entries;
  unsigned T2MarkedLoads = 0;
  // Match EJitOrcEngine: instrumentation happens after the original module's
  // symbols are claimed; explicitly claim the newly generated counters.
  J->getIRTransformLayer().setTransform(
      [&](orc::ThreadSafeModule TSM, orc::MaterializationResponsibility &MR)
          -> Expected<orc::ThreadSafeModule> {
        orc::SymbolFlagsMap Flags;
        bool Invalid = false;
        TSM.withModuleDo([&](Module &M) {
          Optimizer.clearAnalyses();
          Optimizer.runPipeline(M, Spec);
          Invalid = verifyModule(M, &errs());
          if (Spec.tier == CompileTier::Instrumented) {
            SawT1 = true;
            Names.assign(Optimizer.getLastCounterNames().begin(),
                         Optimizer.getLastCounterNames().end());
            for (const std::string &Name : Names) {
              Flags[J->mangleAndIntern("__profc_" + Name)] =
                  JITSymbolFlags::Exported;
              Flags[J->mangleAndIntern("__profd_" + Name)] =
                  JITSymbolFlags::Exported;
            }
          } else {
            SawT2 = true;
            if (auto *F = M.getFunction("f"))
              if (auto Entries = F->getEntryCount())
                T2Entries = Entries->getCount();
            T2MarkedLoads = markedLoads(M);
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
                                   "Invalid preserved-dimension pipeline IR");
        if (!Flags.empty())
          if (auto Err = MR.defineMaterializing(std::move(Flags)))
            return std::move(Err);
        return std::move(TSM);
      });
  cantFail(J->addIRModule(orc::ThreadSafeModule(std::move(T1), std::move(TC))));
  using Fn = uint32_t (*)(uint64_t, uint64_t, uint32_t);
  Fn RunT1 = cantFail(J->lookup("f")).toPtr<Fn>();
  ASSERT_TRUE(SawT1);
  ASSERT_FALSE(Names.empty());
  for (unsigned I = 0; I != 64; ++I) {
    const uint32_t Before = Rows[2].Live[1];
    EXPECT_EQ(RunT1(2, 1, 3), Before + 21 + 2);
  }
  SmallVector<PgoCounterRef, 4> Counters;
  for (const std::string &Name : Names)
    Counters.push_back({Name.c_str(),
                        cantFail(J->lookup("__profc_" + Name)).getValue(),
                        cantFail(J->lookup("__profd_" + Name)).getValue()});
  Spec.profileData = synthesizeProfileBuffer(Counters);
  ASSERT_FALSE(Spec.profileData.empty());
  Spec.tier = CompileTier::PGOUse;
  TC = std::make_unique<LLVMContext>();
  auto T2 = parse(*TC, DynamicBody);
  ASSERT_TRUE(T2);
  T2->setDataLayout(J->getDataLayout());
  T2->setTargetTriple(J->getTargetTriple());
  auto &FinalJD = cantFail(J->createJITDylib("final"));
  FinalJD.addToLinkOrder(J->getMainJITDylib());
  cantFail(J->addIRModule(FinalJD,
                          orc::ThreadSafeModule(std::move(T2), std::move(TC))));
  Fn RunT2 = cantFail(J->lookup(FinalJD, "f")).toPtr<Fn>();
  ASSERT_TRUE(SawT2);
  ASSERT_TRUE(T2Entries.has_value());
  EXPECT_EQ(*T2Entries, 64u);
  EXPECT_EQ(T2MarkedLoads, 0u);
  for (unsigned Cell = 0; Cell != 6; ++Cell)
    for (unsigned TRP = 0; TRP != 2; ++TRP) {
      const uint32_t Before = Rows[Cell].Live[TRP];
      EXPECT_EQ(RunT2(Cell, TRP, 5), Before + 35 + Cell);
      EXPECT_EQ(Rows[Cell].Live[TRP], Before + 35);
    }
}
#endif

} // namespace
