//===----------------------------------------------------------------------===//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//===----------------------------------------------------------------------===//

#include "llvm/AsmParser/Parser.h"
#include "llvm/ExecutionEngine/EJIT/EJitOptimizer.h"
#include "llvm/ExecutionEngine/EJIT/EJitPreservedFieldPass.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/SourceMgr.h"
#include "gtest/gtest.h"
#include <array>
#include <vector>
#if defined(__unix__) && !defined(EJIT_FREESTANDING)
#include <sys/mman.h>
#include <unistd.h>
#endif

using namespace llvm;
using namespace llvm::ejit;

namespace {
enum Kind {
  Array, Pointer, AbsoluteArray, IntegerPointer, NestedPointer,
  PointerArray, HelperInteger, HelperPointer, DimPhi, DimSelect,
  SlotLocal, SlotPhi, SlotPhiDifferent, Flattened, Unmarked,
  Volatile, NestedUnmarked, AbsoluteStatic, RowPointer, HelperInline, Atomic,
  StaticSymbol, FlatArray
};
static const char *Names[] = {
  "array-control", "pointer-control", "absolute-array", "integer-pointer",
  "nested-pointer", "pointer-array", "helper-integer", "helper-pointer",
  "dim-phi", "dim-select", "slot-local", "slot-phi-equal",
  "slot-phi-different", "flattened-cell-slot", "unmarked-control",
  "volatile-control", "nested-unmarked", "absolute-static",
  "row-pointer-control", "helper-inline-control", "atomic-control",
  "static-symbol-control", "flattened-direct-array"
};

struct Fixture {
  Kind K;
  std::array<uint32_t, 6> Values{};
  std::array<std::array<uint32_t, 5>, 6> Rows{};
  std::array<uint32_t *, 6> Nodes{};
  void *Root = nullptr;
  uint8_t Seen = 0;
  uint16_t SeenSlot = 0;
  explicit Fixture(Kind KindValue) : K(KindValue) {
    for (unsigned C = 0; C != 6; ++C) {
      Values[C] = 7 + C;
      Nodes[C] = &Values[C];
      for (unsigned S = 0; S != 5; ++S)
        Rows[C][S] = 7 + C + (K == SlotPhiDifferent ? S : 0);
    }
    Root = nested() ? static_cast<void *>(Nodes.data())
                   : slots() ? static_cast<void *>(Rows.data()) : Values.data();
  }
  bool nested() const { return K == NestedPointer || K == NestedUnmarked; }
  bool slots() const {
    return K == SlotLocal || K == SlotPhi || K == SlotPhiDifferent || K == Flattened ||
           K == RowPointer || K == FlatArray;
  }
  unsigned arraySize() const { return pointer() ? 0 : K == FlatArray ? 30 : 6; }
  bool pointer() const {
    return K == Pointer || K == IntegerPointer || nested() || K == Flattened ||
           K == RowPointer;
  }
  void *binding() {
    return pointer() ? &Root : K == PointerArray ? static_cast<void *>(Nodes.data())
                              : slots() ? static_cast<void *>(Rows.data())
                                        : Values.data();
  }
  uint32_t expected(unsigned C, unsigned S, bool Flag) const {
    return K == SlotPhiDifferent ? Rows[C][Flag ? S % 5 : 1] : Values[C];
  }
  std::string source() const {
    std::string Text;
    raw_string_ostream O(Text);
    O << "%R = type { [5 x i32] }\n@seen = external global i8\n"
         "@seen_slot = external global i16\n@cfg = external global ";
    O << (pointer() ? "ptr" : K == FlatArray ? "[30 x i32]"
                            : K == PointerArray ? "[6 x ptr]"
                            : slots() ? "[6 x %R]" : "[6 x i32]");
    O << ", !ejit.metadata !0\n"
         "declare void @touch_a()\ndeclare void @touch_b()\n"
         "declare i16 @__ejit_local_free_dim_v1_i16(i16) #1\n";
    if (K == HelperInteger || K == HelperPointer || K == HelperInline) {
      O << "define internal i32 @helper(";
      O << (K == HelperInteger ? "i8 %cell" : "ptr %field") << ") #0 {\n";
      if (K == HelperInteger)
        O << " %ci = zext i8 %cell to i64\n"
             " %field = getelementptr [6 x i32], ptr @cfg, i64 0, i64 %ci\n";
      O << " %value = load i32, ptr %field, align 4, !ejit.period_const !7\n"
           " ret i32 %value\n}\n";
    }
    O << "define i32 @probe(i8 %cell, i16 %slot, i1 %flag, ptr %slotptr) "
         "!ejit.metadata !3 {\nentry:\n"
         " store i8 %cell, ptr @seen\n store i16 %slot, ptr @seen_slot\n"
         " %ci = zext i8 %cell to i64\n";
    if (K == HelperInteger) {
      O << " %value = call i32 @helper(i8 %cell)\n ret i32 %value\n}\n";
    } else {
      if (pointer())
        O << " %root = load ptr, ptr @cfg, align 8\n";
      if (K == DimPhi) {
        O << " %cond = icmp eq i8 %cell, 1\n"
             " br i1 %cond, label %yes, label %no\nyes:\n"
             " call void @touch_a()\n br label %join\nno:\n"
             " call void @touch_b()\n br label %join\njoin:\n"
             " %selected = phi i64 [1, %yes], [%ci, %no]\n"
             " %field = getelementptr [6 x i32], ptr @cfg, i64 0, i64 %selected\n";
      } else if (K == DimSelect) {
        O << " %cond = icmp eq i8 %cell, 1\n"
             " %selected = select i1 %cond, i64 1, i64 %ci\n"
             " %field = getelementptr [6 x i32], ptr @cfg, i64 0, i64 %selected\n";
      } else if (K == AbsoluteArray || K == AbsoluteStatic) {
        O << " %field = getelementptr i32, ptr inttoptr (i64 "
          << reinterpret_cast<uintptr_t>(Values.data()) << " to ptr), i64 %ci\n";
      } else if (K == IntegerPointer) {
        O << " %addr = ptrtoint ptr %root to i64\n"
             " %off = mul i64 %ci, 4\n %sum = add i64 %addr, %off\n"
             " %field = inttoptr i64 %sum to ptr\n";
      } else if (nested() || K == PointerArray) {
        if (nested())
          O << " %slotaddr = getelementptr ptr, ptr %root, i64 %ci\n";
        else
          O << " %slotaddr = getelementptr [6 x ptr], ptr @cfg, i64 0, i64 %ci\n";
        O << " %field = load ptr, ptr %slotaddr, align 8";
        if (K != NestedUnmarked)
          O << ", !ejit.period_const !7";
        O << "\n";
      } else if (slots()) {
        O << " %raw = load i16, ptr %slotptr, align 2\n";
        if (K != SlotPhiDifferent)
          O << " %marked = call i16 @__ejit_local_free_dim_v1_i16(i16 %raw)\n";
        O << " %mod = urem i16 " << (K == SlotPhiDifferent ? "%raw" : "%marked")
          << ", 5\n %si = zext i16 %mod to i64\n";
        if (K == SlotPhi || K == SlotPhiDifferent)
          O << " br i1 %flag, label %yes, label %no\nyes:\n"
               " call void @touch_a()\n br label %join\nno:\n"
               " call void @touch_b()\n br label %join\njoin:\n"
               " %chosen = phi i64 [%si, %yes], [1, %no]\n";
        if (K == Flattened || K == FlatArray) {
          O << " %scaled = mul i64 %ci, 5\n %index = add i64 %scaled, %si\n";
          if (K == FlatArray)
            O << " %field = getelementptr inbounds [30 x i32], ptr @cfg, i64 0, i64 %index\n";
          else
            O << " %field = getelementptr i32, ptr %root, i64 %index\n";
        } else if (K == RowPointer)
          O << " %field = getelementptr %R, ptr %root, i64 %ci, i32 0, i64 %si\n";
        else
          O << " %field = getelementptr [6 x %R], ptr @cfg, i64 0, i64 %ci, i32 0, i64 "
            << ((K == SlotPhi || K == SlotPhiDifferent) ? "%chosen" : "%si") << "\n";
      } else if (K == Pointer)
        O << " %field = getelementptr i32, ptr %root, i64 %ci\n";
      else
        O << " %field = getelementptr [6 x i32], ptr @cfg, i64 0, i64 %ci\n";
      if (K == HelperPointer || K == HelperInline)
        O << " %value = call i32 @helper(ptr %field)\n";
      else {
        O << " %value = load " << (K == Volatile ? "volatile " : K == Atomic ? "atomic " : "")
          << "i32, ptr %field" << (K == Atomic ? " monotonic" : "") << ", align 4";
        if (K != Unmarked)
          O << ", !ejit.period_const !7";
        O << "\n";
      }
      O << " ret i32 %value\n}\n";
    }
    O << "attributes #0 = { " << (K == HelperInline ? "alwaysinline" : "noinline") << " }\n"
         "attributes #1 = { nounwind willreturn memory(none) nocallback nosync "
         "\"ejit.local_free_dim\"=\"v1\" }\n!0 = !{!1";
    if (K != Unmarked && K != NestedUnmarked) {
      if (pointer())
        O << ", !2";
      else if (K == FlatArray)
        O << ", !20";
      else
        for (unsigned S = 0; S != (slots() ? 5u : (K == AbsoluteStatic || K == StaticSymbol) ? 6u : 1u); ++S)
          O << ", !" << 20 + S;
    }
    O << "}\n!1 = !{";
    if (K == AbsoluteStatic || K == StaticSymbol)
      O << "!\"ejit_group\", !\"static\"";
    else
      O << "!\"ejit_group_indexed\", !\"cell\", i32 " << arraySize();
    O << "}\n!2 = !{!\"ejit_pointer_layout\", i64 " << (nested() ? 8 : K == RowPointer ? 20 : 4)
      << ", !40";
    if (K == RowPointer) O << ", !41, !42, !43, !44";
    O << "}\n!40 = !{i64 0, i64 " << (nested() ? 8 : 4) << "}\n"
         "!3 = !{!4, !5}\n!4 = !{!\"ejit_entry\"}\n"
         "!5 = !{!\"ejit_dim\", !\"cell\", i32 0}\n!7 = !{}\n";
    for (unsigned S = 0; S != 6; ++S)
      O << "!" << 20 + S << " = !{!\"ejit_period_const_field\", i64 " << S * 4 << "}\n";
    for (unsigned S = 1; S != 5; ++S)
      O << "!" << 40 + S << " = !{i64 " << S * 4 << ", i64 4}\n";
    return Text;
  }
};


static unsigned countFieldLoads(const Module &M) {
  unsigned Count = 0;
  for (const Function &F : M)
    if (!F.isDeclaration())
      for (const Instruction &I : instructions(F))
        if (const auto *L = dyn_cast<LoadInst>(&I))
          Count += L->getType()->isIntegerTy(32);
  return Count;
}

static void checkScenario(Kind K, unsigned Cell, bool Preserve,
                          ejit::OptimizationLevel Level, bool BigEndian = false,
                          unsigned FlatWidth = 5, bool Bounded = true,
                          StringRef Period = "cell", unsigned FlatShape = 0) {
  SCOPED_TRACE(::testing::Message()
               << Names[K] << " cell=" << Cell << " preserved=" << Preserve
               << " level=" << unsigned(Level) << " big_endian=" << BigEndian
               << " row_width=" << FlatWidth << " bounded=" << Bounded
               << " period=" << Period.str() << " shape=" << FlatShape);
  Fixture F(K);
  std::array<std::array<uint32_t, 10>, 6> WideRows{};
  if (K == Flattened && FlatWidth == 10) {
    for (unsigned C = 0; C != 6; ++C)
      WideRows[C].fill(F.Values[C]);
    F.Root = WideRows.data();
  }
  LLVMContext C;
  SMDiagnostic Error;
  auto M = parseAssemblyString(F.source(), Error, C);
  ASSERT_NE(M, nullptr) << Error.getMessage().str();
  if (K == Flattened && FlatWidth != 5)
    for (Instruction &I : instructions(M->getFunction("probe")))
      if (I.getName() == "scaled" || I.getName() == "mod")
        I.setOperand(1, ConstantInt::get(I.getType(), FlatWidth));
  if (K == Flattened && FlatShape == 4) {
    for (auto &Row : F.Rows)
      Row.fill(F.Values[Cell]);
    Value *Marked = nullptr;
    for (Instruction &I : instructions(M->getFunction("probe"))) {
      if (I.getName() == "marked")
        Marked = &I;
      if (I.getName() == "field") {
        ASSERT_NE(Marked, nullptr);
        IRBuilder<> B(&I);
        I.setOperand(1, B.CreateAdd(I.getOperand(1),
                                    B.CreateZExt(Marked, B.getInt64Ty())));
      }
    }
  } else if (K == Flattened && FlatShape) {
    Value *CI = nullptr, *SI = nullptr;
    GetElementPtrInst *Field = nullptr;
    for (Instruction &I : instructions(M->getFunction("probe"))) {
      if (I.getName() == "ci")
        CI = &I;
      if (I.getName() == "si")
        SI = &I;
      if (I.getName() == "field")
        Field = cast<GetElementPtrInst>(&I);
    }
    ASSERT_NE(Field, nullptr);
    ASSERT_NE(CI, nullptr);
    ASSERT_NE(SI, nullptr);
    IRBuilder<> B(Field);
    Value *Offset =
        FlatShape == 2 ? B.CreateMul(Field->getOperand(1), B.getInt64(4))
        : FlatShape == 3
            ? B.CreateAdd(B.CreateMul(B.getInt64(FlatWidth * 4), CI),
                          B.CreateMul(B.getInt64(4), SI))
            : B.CreateAdd(B.CreateMul(CI, B.getInt64(FlatWidth * 4)),
                          B.CreateMul(SI, B.getInt64(4)));
    Field->setSourceElementType(B.getInt8Ty());
    Field->setOperand(1, Offset);
  }
  if (BigEndian && F.pointer()) {
    // This host-side test simulates target scalar bytes, not a foreign-ABI
    // registry pointer slot. Materialize the live root before BE field folding.
    for (Instruction &I :
         make_early_inc_range(instructions(M->getFunction("probe"))))
      if (I.getName() == "root") {
        I.replaceAllUsesWith(ConstantExpr::getIntToPtr(
            ConstantInt::get(Type::getInt64Ty(C),
                             reinterpret_cast<uintptr_t>(F.Root)),
            I.getType()));
        I.eraseFromParent();
      }
  }
  if (Period != "cell") {
    auto *Group = cast<MDNode>(M->getGlobalVariable("cfg")
                                   ->getMetadata("ejit.metadata")
                                   ->getOperand(0));
    Group->replaceOperandWith(1, MDString::get(C, Period));
    auto *Dim = cast<MDNode>(
        M->getFunction("probe")->getMetadata("ejit.metadata")->getOperand(1));
    Dim->replaceOperandWith(1, MDString::get(C, Period));
  }
  M->setDataLayout(BigEndian ? "E-p:64:64-i64:64-n8:16:32:64-S128"
                            : "e-p:64:64-i64:64-n8:16:32:64-S128");
  M->setTargetTriple(Triple(BigEndian ? "aarch64_be-unknown-linux-gnu"
                                     : "aarch64-unknown-linux-gnu"));
  PeriodArrayRegistry R;
  if (K == AbsoluteStatic || K == StaticSymbol)
    R.registerStaticVar("cfg", F.Values.data());
  else
    R.registerArray(Period.str(), "cfg", F.binding(), F.arraySize());
  if (F.pointer() && !F.nested() && Bounded)
    ASSERT_TRUE(R.registerPointerPeriodBounds("cfg", F.Root,
                                              K == Flattened && FlatWidth == 10
                                                  ? sizeof(WideRows)
                                              : F.slots() ? sizeof(F.Rows)
                                                          : sizeof(F.Values)));
  if (F.nested() || K == PointerArray)
    ASSERT_TRUE(R.registerPointerPeriodBounds("leaf", F.Values.data(), sizeof(F.Values)));
  SpecializationContext Spec;
  Spec.fnName = "probe";
  Spec.dimensions.push_back({Period.str(), static_cast<uint8_t>(Cell)});
  if (K == AbsoluteStatic || K == StaticSymbol)
    Spec.dimensions.push_back({"static", 0});
  Spec.optLevel = Level;
  EJitOptimizer Opt(R, Preserve);
  Opt.runPipeline(*M, Spec);
  ASSERT_FALSE(verifyModule(*M, &errs()));
  bool Keep = K == SlotPhiDifferent || K == Unmarked || K == Volatile ||
              K == Atomic || K == NestedUnmarked ||
              (K == AbsoluteStatic && Cell != 0);
  EXPECT_EQ(countFieldLoads(*M), Keep ? 1u : 0u);
  if (!Keep) {
    unsigned ConstantReturns = 0;
    for (const Function &Fn : *M)
      if (!Fn.isDeclaration())
        for (const Instruction &I : instructions(Fn))
          if (const auto *Ret = dyn_cast<ReturnInst>(&I))
            if (const auto *Value = dyn_cast_or_null<ConstantInt>(Ret->getReturnValue())) {
              EXPECT_EQ(Value->getZExtValue(), BigEndian
                  ? support::endian::read32be(&F.Values[Cell]) : F.Values[Cell]);
              ++ConstantReturns;
            }
    EXPECT_GT(ConstantReturns, 0u);
  }
  if (Preserve) {
    auto *Entry = M->getFunction("probe");
    bool LiveCell = false;
    for (const Instruction &I : instructions(Entry))
      if (const auto *Store = dyn_cast<StoreInst>(&I))
        if (Store->getPointerOperand() == M->getGlobalVariable("seen"))
          LiveCell |= Store->getValueOperand() == Entry->getArg(0);
    EXPECT_TRUE(LiveCell);
  }
}

#define ADDRESS_CASE(Name, Scenario)                                          \
  TEST(EJitPreservedAddress, Name) {                                           \
    for (auto Level : {ejit::OptimizationLevel::L2, ejit::OptimizationLevel::L3})\
      for (unsigned Cell : {0u, 1u, 5u})                                      \
        for (bool Preserve : {false, true})                                   \
          checkScenario(Scenario, Cell, Preserve, Level);                     \
  }

ADDRESS_CASE(DirectArray, Array)
ADDRESS_CASE(DirectPointer, Pointer)
ADDRESS_CASE(AbsoluteArray, AbsoluteArray)
ADDRESS_CASE(IntegerAddress, IntegerPointer)
ADDRESS_CASE(MarkedPointerChain, NestedPointer)
ADDRESS_CASE(IndexedPointerTable, PointerArray)
ADDRESS_CASE(IntegerHelper, HelperInteger)
ADDRESS_CASE(PointerHelper, HelperPointer)
ADDRESS_CASE(DimensionPhi, DimPhi)
ADDRESS_CASE(DimensionSelect, DimSelect)
ADDRESS_CASE(LocalFreeDim, SlotLocal)
ADDRESS_CASE(EqualPhiFields, SlotPhi)
ADDRESS_CASE(UnequalPhiFields, SlotPhiDifferent)
ADDRESS_CASE(FlattenedRowsMatchOrdinarySpecialization, Flattened)
ADDRESS_CASE(UnmarkedLoad, Unmarked)
ADDRESS_CASE(VolatileLoad, Volatile)
ADDRESS_CASE(UnmarkedPointerHop, NestedUnmarked)
ADDRESS_CASE(AbsoluteStatic, AbsoluteStatic)
ADDRESS_CASE(TypedRows, RowPointer)
ADDRESS_CASE(InlinedHelper, HelperInline)
ADDRESS_CASE(AtomicLoad, Atomic)
ADDRESS_CASE(SymbolicStatic, StaticSymbol)
#undef ADDRESS_CASE

TEST(EJitPreservedAddress, BigEndianScalarWitnesses) {
  for (Kind K : {AbsoluteArray, HelperPointer, DimPhi, SlotPhi, Flattened})
    for (auto Level : {ejit::OptimizationLevel::L2, ejit::OptimizationLevel::L3})
      for (unsigned Cell : {0u, 1u, 5u})
        for (bool Preserve : {false, true})
          checkScenario(K, Cell, Preserve, Level, true);
}

TEST(EJitPreservedAddress,
     FlattenedCellTrpRowsMatchOrdinaryWithAndWithoutBounds) {
  for (auto Level : {ejit::OptimizationLevel::L2, ejit::OptimizationLevel::L3})
    for (unsigned Cell : {0u, 1u, 2u, 3u, 4u, 5u})
      for (bool Preserve : {false, true})
        for (unsigned Width : {5u, 10u})
          for (bool Bounded : {false, true})
            for (StringRef Period : {StringRef("cell"), StringRef("trp")})
              checkScenario(Flattened, Cell, Preserve, Level, false, Width,
                            Bounded, Period);
}

TEST(EJitPreservedAddress, DirectFlattenedArrayMatchesOrdinary) {
  for (auto Level : {ejit::OptimizationLevel::L2, ejit::OptimizationLevel::L3})
    for (unsigned Cell : {0u, 2u, 5u})
      for (bool Preserve : {false, true})
        for (bool BigEndian : {false, true})
          for (StringRef Period : {StringRef("cell"), StringRef("trp")})
            checkScenario(FlatArray, Cell, Preserve, Level, BigEndian, 5, true,
                          Period);
}

TEST(EJitPreservedAddress, FlattenedByteArithmeticMatchesElementAddressing) {
  for (auto Level : {ejit::OptimizationLevel::L2, ejit::OptimizationLevel::L3})
    for (unsigned Cell : {1u, 5u})
      for (bool Preserve : {false, true})
        for (unsigned Width : {5u, 10u})
          for (unsigned Shape : {1u, 2u, 3u})
            checkScenario(Flattened, Cell, Preserve, Level, false, Width, true,
                          "cell", Shape);
}

TEST(EJitPreservedAddress, LegacyElementZeroScalarWitnessContractIsUnchanged) {
  // The new row proof extends acceptance; it does not tighten the preexisting
  // scalar value-invariance contract when element zero already matched.
  for (auto Level : {ejit::OptimizationLevel::L2, ejit::OptimizationLevel::L3})
    for (bool Preserve : {false, true})
      for (bool Bounded : {false, true})
        checkScenario(Flattened, 0, Preserve, Level, false, 5, Bounded, "cell",
                      4);
}

static Instruction *named(Module &M, StringRef Name) {
  for (Instruction &I : instructions(M.getFunction("probe")))
    if (I.getName() == Name)
      return &I;
  return nullptr;
}

TEST(EJitPreservedAddress, RegisteredPointerFieldRecoversMissingLoadTag) {
  for (unsigned Cell : {0u, 1u, 5u})
    for (auto Level :
         {ejit::OptimizationLevel::L2, ejit::OptimizationLevel::L3})
      for (bool Layout : {false, true})
        for (bool MarkLeaf : {false, true}) {
          Fixture F(Layout ? NestedPointer : NestedUnmarked);
          LLVMContext C;
          SMDiagnostic Error;
          auto M = parseAssemblyString(F.source(), Error, C);
          ASSERT_TRUE(M) << Error.getMessage().str();
          M->setDataLayout("e-p:64:64-i64:64-n8:16:32:64-S128");
          M->setTargetTriple(Triple("aarch64-unknown-linux-gnu"));
          named(*M, "field")->setMetadata(MD_EJIT_PERIOD_CONST, nullptr);
          if (!MarkLeaf)
            named(*M, "value")->setMetadata(MD_EJIT_PERIOD_CONST, nullptr);
          PeriodArrayRegistry R;
          R.registerArray("cell", "cfg", &F.Root, 0);
          ASSERT_TRUE(R.registerPointerPeriodBounds("leaf", F.Values.data(),
                                                    sizeof(F.Values)));
          SpecializationContext Spec;
          Spec.fnName = "probe";
          Spec.dimensions.push_back({"cell", static_cast<uint8_t>(Cell)});
          Spec.optLevel = Level;
          EJitOptimizer Opt(R, true);
          Opt.runPipeline(*M, Spec);
          ASSERT_FALSE(verifyModule(*M, &errs()));
          EXPECT_EQ(countFieldLoads(*M), Layout && MarkLeaf ? 0u : 1u);
          if (Layout && MarkLeaf) {
            auto *Ret = cast<ReturnInst>(
                M->getFunction("probe")->back().getTerminator());
            auto *Value = dyn_cast<ConstantInt>(Ret->getReturnValue());
            ASSERT_NE(Value, nullptr);
            EXPECT_EQ(Value->getZExtValue(), F.Values[Cell]);
          }
          bool LiveCell = false;
          for (Instruction &I : instructions(M->getFunction("probe")))
            if (auto *Store = dyn_cast<StoreInst>(&I))
              if (Store->getPointerOperand() == M->getGlobalVariable("seen"))
                LiveCell |= Store->getValueOperand() ==
                            M->getFunction("probe")->getArg(0);
          EXPECT_TRUE(LiveCell);
        }
}

TEST(EJitPreservedAddress, StableRootRefreshDoesNotFreezeLiveCellAddress) {
  for (unsigned Generation : {1u, 2u}) {
    Fixture F(Pointer);
    std::array<uint32_t, 6> Replacement{17, 18, 19, 20, 21, 22};
    if (Generation == 2)
      F.Root = Replacement.data();
    LLVMContext C;
    SMDiagnostic Error;
    auto M = parseAssemblyString(F.source(), Error, C);
    ASSERT_TRUE(M);
    M->setDataLayout("e-p:64:64-i64:64-n8:16:32:64-S128");
    PeriodArrayRegistry R;
    R.registerArray("cell", "cfg", &F.Root, 0);
    SpecializationContext Spec;
    Spec.fnName = "probe";
    Spec.dimensions.push_back({"cell", 5});
    auto *Field = cast<GetElementPtrInst>(named(*M, "field"));
    IRBuilder<> B(named(*M, "value"));
    auto Observe = M->getOrInsertFunction(
        "observe_ptr",
        FunctionType::get(B.getVoidTy(), {Field->getType()}, false));
    B.CreateCall(Observe, {Field});
    EJitPreservedFieldPass Pass(R);
    Pass.setPreservedDimensions(Spec);
    Pass.initFromModule(*M);
    FunctionAnalysisManager AM;
    Pass.run(*M->getFunction("probe"), AM);
    ASSERT_FALSE(verifyModule(*M, &errs()));
    EXPECT_EQ(named(*M, "root"), nullptr);
    auto *Base = dyn_cast<ConstantExpr>(Field->getPointerOperand());
    ASSERT_NE(Base, nullptr);
    EXPECT_EQ(cast<ConstantInt>(Base->getOperand(0))->getZExtValue(),
              reinterpret_cast<uintptr_t>(F.Root));
    EXPECT_EQ(Field->getOperand(1), named(*M, "ci"));
    EXPECT_EQ(named(*M, "ci")->getOperand(0),
              M->getFunction("probe")->getArg(0));
  }
}

static void checkRejection(
    Kind K, unsigned Cell,
    function_ref<void(Module &, Fixture &, PeriodArrayRegistry &)> Change,
    bool Preserve = true) {
  for (auto Level : {ejit::OptimizationLevel::L2, ejit::OptimizationLevel::L3}) {
    Fixture F(K);
    LLVMContext C;
    SMDiagnostic Error;
    auto M = parseAssemblyString(F.source(), Error, C);
    ASSERT_NE(M, nullptr) << Error.getMessage().str();
    M->setDataLayout("e-p:64:64-i64:64-n8:16:32:64-S128");
    M->setTargetTriple(Triple("aarch64-unknown-linux-gnu"));
    PeriodArrayRegistry R;
    R.registerArray("cell", "cfg", F.binding(), F.arraySize());
    if (F.nested() || K == PointerArray)
      ASSERT_TRUE(R.registerPointerPeriodBounds("leaf", F.Values.data(), sizeof(F.Values)));
    Change(*M, F, R);
    ASSERT_FALSE(verifyModule(*M, &errs()));
    SpecializationContext Spec;
    Spec.fnName = "probe";
    Spec.dimensions.push_back({"cell", static_cast<uint8_t>(Cell)});
    Spec.optLevel = Level;
    EJitOptimizer Opt(R, Preserve);
    Opt.runPipeline(*M, Spec);
    ASSERT_FALSE(verifyModule(*M, &errs()));
    EXPECT_GE(countFieldLoads(*M), 1u);
  }
}

TEST(EJitPreservedAddress, RejectsPointerHopFromAnotherCell) {
  checkRejection(NestedPointer, 0, [](Module &M, Fixture &, PeriodArrayRegistry &) {
    auto *GEP = cast<GetElementPtrInst>(named(M, "slotaddr"));
    GEP->setOperand(1, ConstantInt::get(Type::getInt64Ty(M.getContext()), 1));
  });
}

TEST(EJitPreservedAddress, RejectsNullPointerHop) {
  Fixture F(NestedPointer);
  F.Nodes[0] = nullptr;
  LLVMContext C;
  SMDiagnostic Error;
  auto M = parseAssemblyString(F.source(), Error, C);
  ASSERT_NE(M, nullptr);
  M->setDataLayout("e-p:64:64-i64:64-n32:64-S128");
  PeriodArrayRegistry R;
  R.registerArray("cell", "cfg", F.binding(), 0);
  ASSERT_TRUE(R.registerPointerPeriodBounds("leaf", F.Values.data(), sizeof(F.Values)));
  SpecializationContext Spec;
  Spec.fnName = "probe";
  Spec.dimensions.push_back({"cell", 0});
  EJitPreservedFieldPass Pass(R);
  Pass.setPreservedDimensions(Spec);
  Pass.initFromModule(*M);
  FunctionAnalysisManager AM;
  Pass.run(*M->getFunction("probe"), AM);
  // The authorized pointer value can fold to null, but never read through it.
  // Check before LLVM eliminates the now-provably-undefined null dereference.
  EXPECT_GE(countFieldLoads(*M), 1u);
  EXPECT_FALSE(verifyModule(*M, &errs()));
}

TEST(EJitPreservedAddress, RejectsPointerHopWithoutReadableExtent) {
  checkRejection(NestedPointer, 0, [](Module &, Fixture &F, PeriodArrayRegistry &R) {
    R = PeriodArrayRegistry();
    R.registerArray("cell", "cfg", F.binding(), 0);
  });
}

TEST(EJitPreservedAddress, RejectsOnePastPointerHop) {
  checkRejection(NestedPointer, 0, [](Module &, Fixture &F, PeriodArrayRegistry &) {
    F.Nodes[0] = F.Values.data() + F.Values.size();
  });
}

TEST(EJitPreservedAddress, PointerSlotHonorsContainingOnePastBounds) {
  checkRejection(NestedPointer, 0, [](Module &, Fixture &F, PeriodArrayRegistry &R) {
    ASSERT_TRUE(R.registerPointerPeriodBounds("short_alias", F.Nodes.data(),
                                              sizeof(F.Nodes[0])));
    F.Root = F.Nodes.data() + 1;
  });
}

TEST(EJitPreservedAddress, DirectPointerTableHonorsContainingOnePastBounds) {
  checkRejection(PointerArray, 1, [](Module &, Fixture &F, PeriodArrayRegistry &R) {
    ASSERT_TRUE(R.registerPointerPeriodBounds("short_alias", F.Nodes.data(),
                                              sizeof(F.Nodes[0])));
  });
}

TEST(EJitPreservedAddress, PointerHopPreservesSpecificSlotRejection) {
  Fixture F(PointerArray);
  LLVMContext C;
  SMDiagnostic Error;
  auto M = parseAssemblyString(F.source(), Error, C);
  ASSERT_NE(M, nullptr);
  M->setDataLayout("e-p:64:64-i64:64-n32:64-S128");
  PeriodArrayRegistry R;
  R.registerArray("cell", "cfg", F.binding(), 6);
  ASSERT_TRUE(R.registerPointerPeriodBounds("leaf", F.Values.data(), sizeof(F.Values)));
  ASSERT_TRUE(R.registerPointerPeriodBounds("short_alias", F.Nodes.data(), sizeof(F.Nodes[0])));
  SpecializationContext Spec;
  Spec.fnName = "probe";
  Spec.dimensions.push_back({"cell", 1});
  EJitPreservedFieldPass Pass(R);
  Pass.setPreservedDimensions(Spec);
  Pass.initFromModule(*M);
  FunctionAnalysisManager AM;
  Pass.run(*M->getFunction("probe"), AM);
  // Both the pointer slot and its dependent scalar load are considered now.
  EXPECT_EQ(Pass.preservedRejections().lookup("explicit-alias-bounds"), 2u);
  EXPECT_EQ(Pass.preservedRejections().lookup("unresolved-pointer-hop"), 0u);
}

TEST(EJitPreservedAddress, SuccessfulPhiRetryDoesNotCountAsRejected) {
  Fixture F(DimPhi);
  LLVMContext C;
  SMDiagnostic Error;
  auto M = parseAssemblyString(F.source(), Error, C);
  ASSERT_NE(M, nullptr);
  M->setDataLayout("e-p:64:64-i64:64-n32:64-S128");
  PeriodArrayRegistry R;
  R.registerArray("cell", "cfg", F.binding(), 6);
  SpecializationContext Spec;
  Spec.fnName = "probe";
  Spec.dimensions.push_back({"cell", 1});
  EJitPreservedFieldPass Pass(R);
  Pass.setPreservedDimensions(Spec);
  Pass.initFromModule(*M);
  FunctionAnalysisManager AM;
  Pass.run(*M->getFunction("probe"), AM);
  EXPECT_TRUE(Pass.preservedRejections().empty());
  auto *Ret = cast<ReturnInst>(M->getFunction("probe")->back().getTerminator());
  auto *Value = dyn_cast<ConstantInt>(Ret->getReturnValue());
  ASSERT_NE(Value, nullptr);
  EXPECT_EQ(Value->getZExtValue(), F.Values[1]);
}

TEST(EJitPreservedAddress, ChildVectorLaneUsesPackedStoreStride) {
  LLVMContext C;
  SMDiagnostic Error;
  auto M = parseAssemblyString(R"(
    target datalayout = "e-p:64:64-i24:32-i64:64-n32:64-S128"
    @cfg = external global [1 x ptr], !ejit.metadata !0
    define i8 @probe(i8 %cell) !ejit.metadata !3 {
      %ci = zext i8 %cell to i64
      %slot = getelementptr [1 x ptr], ptr @cfg, i64 0, i64 %ci
      %child = load ptr, ptr %slot, !ejit.period_const !7
      %p = getelementptr <4 x i24>, ptr %child, i64 0, i64 1
      %v = load i8, ptr %p, !ejit.period_const !7
      ret i8 %v
    }
    !0 = !{!1}
    !1 = !{!"ejit_group_indexed", !"cell", i64 1}
    !3 = !{!4, !5}
    !4 = !{!"ejit_entry"}
    !5 = !{!"ejit_dim", !"cell", i32 0}
    !7 = !{}
  )", Error, C);
  ASSERT_NE(M, nullptr) << Error.getMessage().str();
  alignas(64) uint8_t Bytes[16] = {0, 0, 0, 37, 99};
  alignas(64) void *Slot = Bytes;
  PeriodArrayRegistry R;
  R.registerArray("cell", "cfg", &Slot, 1);
  ASSERT_TRUE(R.registerPointerPeriodBounds("child", Bytes, sizeof(Bytes)));
  SpecializationContext Spec;
  Spec.fnName = "probe";
  Spec.dimensions.push_back({"cell", 0});
  EJitPreservedFieldPass Pass(R);
  Pass.setPreservedDimensions(Spec);
  Pass.initFromModule(*M);
  FunctionAnalysisManager AM;
  Pass.run(*M->getFunction("probe"), AM);
  ASSERT_FALSE(verifyModule(*M, &errs()));
  auto *Ret = cast<ReturnInst>(M->getFunction("probe")->back().getTerminator());
  auto *Value = dyn_cast<ConstantInt>(Ret->getReturnValue());
  ASSERT_NE(Value, nullptr);
  EXPECT_EQ(Value->getZExtValue(), 37u);
}

TEST(EJitPreservedAddress, PointerHopUsesExistingAllocationLookup) {
  for (unsigned Cell : {0u, 1u, 5u})
    for (uint64_t Bytes : {0u, 1u, 4u}) {
      SCOPED_TRACE(::testing::Message() << "cell=" << Cell << " extent=" << Bytes);
      Fixture F(NestedPointer);
      LLVMContext C;
      SMDiagnostic Error;
      auto M = parseAssemblyString(F.source(), Error, C);
      ASSERT_NE(M, nullptr);
      M->setDataLayout("e-p:64:64-i64:64-n8:16:32:64-S128");
      M->setTargetTriple(Triple("aarch64-unknown-linux-gnu"));
      PeriodArrayRegistry R;
      R.registerArray("cell", "cfg", F.binding(), 0);
      struct Lookup {
        const void *Base;
        uint64_t Bytes;
      } Data{F.Nodes[Cell], Bytes};
      R.setAllocationSizeLookup({[](const void *Base, void *Context) -> uint64_t {
        auto &Data = *static_cast<Lookup *>(Context);
        return Base == Data.Base ? Data.Bytes : 0;
      }, &Data});
      SpecializationContext Spec;
      Spec.fnName = "probe";
      Spec.dimensions.push_back({"cell", static_cast<uint8_t>(Cell)});
      EJitOptimizer Opt(R, true);
      Opt.runPipeline(*M, Spec);
      ASSERT_FALSE(verifyModule(*M, &errs()));
      EXPECT_EQ(countFieldLoads(*M), Bytes == 4 ? 0u : 1u);
      if (Bytes == 4) {
        auto *Ret = cast<ReturnInst>(M->getFunction("probe")->back().getTerminator());
        auto *Value = dyn_cast<ConstantInt>(Ret->getReturnValue());
        ASSERT_NE(Value, nullptr);
        EXPECT_EQ(Value->getZExtValue(), F.Values[Cell]);
      }
    }
}

TEST(EJitPreservedAddress, ExplicitOnePastBoundsPreventAllocatorFallback) {
  std::array<uint32_t, 2> Data{};
  PeriodArrayRegistry R;
  ASSERT_TRUE(R.registerPointerPeriodBounds("first", Data.data(), sizeof(uint32_t)));
  ASSERT_TRUE(R.registerPointerPeriodBounds("second", Data.data() + 1, sizeof(uint32_t)));
  unsigned Calls = 0;
  R.setAllocationSizeLookup({[](const void *, void *Context) -> uint64_t {
    ++*static_cast<unsigned *>(Context);
    return 4096;
  }, &Calls});
  auto Bounds = R.resolvePointerPointeeBounds(Data.data() + 1);
  ASSERT_TRUE(Bounds);
  EXPECT_EQ(Bounds->base, Data.data() + 1);
  EXPECT_EQ(Bounds->size, 0u);
  EXPECT_EQ(Calls, 0u);
  EXPECT_FALSE(R.isWithinExplicitPointerBounds(Data.data() + 1,
      reinterpret_cast<uintptr_t>(Data.data() + 1), sizeof(uint32_t)));
}

TEST(EJitPreservedAddress, InteriorPointerHonorsContainingAlias) {
  checkRejection(NestedPointer, 0, [](Module &, Fixture &F, PeriodArrayRegistry &R) {
    F.Nodes[0] = F.Values.data() + 1;
    ASSERT_TRUE(R.registerPointerPeriodBounds("short_alias", F.Values.data(), sizeof(uint32_t)));
  });
}

#if defined(__unix__) && !defined(EJIT_FREESTANDING)
TEST(EJitPreservedAddress, RejectsUnreadablePointerBeforeDereference) {
  size_t Size = static_cast<size_t>(sysconf(_SC_PAGESIZE));
  void *Page = mmap(nullptr, Size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  ASSERT_NE(Page, MAP_FAILED);
  checkRejection(NestedPointer, 0, [Page](Module &, Fixture &F, PeriodArrayRegistry &) {
    F.Nodes[0] = static_cast<uint32_t *>(Page);
  });
  EXPECT_EQ(munmap(Page, Size), 0);
}
#endif

TEST(EJitPreservedAddress, RejectsVolatilePointerHop) {
  checkRejection(NestedPointer, 0, [](Module &M, Fixture &, PeriodArrayRegistry &) {
    cast<LoadInst>(named(M, "field"))->setVolatile(true);
  });
}

TEST(EJitPreservedAddress, RejectsAtomicPointerHop) {
  checkRejection(NestedPointer, 0, [](Module &M, Fixture &, PeriodArrayRegistry &) {
    cast<LoadInst>(named(M, "field"))->setAtomic(AtomicOrdering::Monotonic);
  });
}

TEST(EJitPreservedAddress, PointerHopHonorsRootBounds) {
  checkRejection(NestedPointer, 1, [](Module &, Fixture &F, PeriodArrayRegistry &R) {
    ASSERT_TRUE(R.registerPointerPeriodBounds("cfg", F.Root, sizeof(void *)));
  });
}

TEST(EJitPreservedAddress, PointerHopHonorsChildAliasBounds) {
  checkRejection(NestedPointer, 0, [](Module &, Fixture &F, PeriodArrayRegistry &R) {
    R.registerArray("cell", "child_alias", &F.Nodes[0], 0);
    ASSERT_TRUE(R.registerPointerPeriodBounds("child_alias", F.Nodes[0], 1));
  });
}

TEST(EJitPreservedAddress, RejectsUnboundedChildFreeDimWitness) {
  checkRejection(NestedPointer, 0, [](Module &M, Fixture &, PeriodArrayRegistry &) {
    auto *F = M.getFunction("probe");
    auto *L = cast<LoadInst>(named(M, "value"));
    IRBuilder<> B(L);
    Value *Marked = B.CreateCall(M.getFunction("__ejit_local_free_dim_v1_i16"),
                                 {F->getArg(1)});
    Value *Offset = B.CreateZExt(B.CreateURem(Marked, B.getInt16(5)), B.getInt64Ty());
    L->setOperand(0, B.CreateGEP(B.getInt32Ty(), L->getPointerOperand(), Offset));
  });
}

TEST(EJitPreservedAddress, RejectsHelperWithDifferentPointerCallers) {
  checkRejection(HelperPointer, 0, [](Module &M, Fixture &, PeriodArrayRegistry &) {
    auto *Ret = cast<ReturnInst>(M.getFunction("probe")->back().getTerminator());
    IRBuilder<> B(Ret);
    Value *Other = B.CreateGEP(B.getInt32Ty(), named(M, "field"), B.getInt64(1));
    Value *V = B.CreateCall(M.getFunction("helper"), {Other});
    Ret->setOperand(0, B.CreateAdd(Ret->getReturnValue(), V));
  });
}

TEST(EJitPreservedAddress, RejectsAddressTakenHelper) {
  checkRejection(HelperPointer, 0, [](Module &M, Fixture &, PeriodArrayRegistry &) {
    auto *Sink = new GlobalVariable(M, PointerType::getUnqual(M.getContext()),
        false, GlobalValue::ExternalLinkage, nullptr, "escaped_helper");
    IRBuilder<> B(&M.getFunction("probe")->getEntryBlock().front());
    B.CreateStore(M.getFunction("helper"), Sink);
  });
}

TEST(EJitPreservedAddress, RejectsByvalHelperAlias) {
  checkRejection(HelperPointer, 0, [](Module &M, Fixture &, PeriodArrayRegistry &) {
    auto *Helper = M.getFunction("helper");
    Attribute Byval = Attribute::getWithByValType(M.getContext(), Type::getInt32Ty(M.getContext()));
    Helper->addParamAttr(0, Byval);
    cast<CallBase>(named(M, "value"))->addParamAttr(0, Byval);
    IRBuilder<> B(&Helper->getEntryBlock().front());
    FunctionCallee Modify = M.getOrInsertFunction("modify_copy",
        FunctionType::get(B.getVoidTy(), {B.getPtrTy()}, false));
    B.CreateCall(Modify, {Helper->getArg(0)});
  });
}

TEST(EJitPreservedAddress, RejectsInferredCrossCellStride) {
  checkRejection(Pointer, 1, [](Module &M, Fixture &F, PeriodArrayRegistry &R) {
    ASSERT_TRUE(R.registerPointerPeriodBounds("cfg", F.Root, sizeof(F.Values)));
    auto *GEP = cast<GetElementPtrInst>(named(M, "field"));
    IRBuilder<> B(GEP);
    GEP->setOperand(1, B.CreateMul(GEP->getOperand(1), B.getInt64(2)));
  });
}

TEST(EJitPreservedAddress, DirectFlattenedArrayRequiresCompleteMatchingRow) {
  auto Reject = [](unsigned Cell, auto Change) {
    for (bool Preserve : {false, true})
      checkRejection(FlatArray, Cell, Change, Preserve);
  };
  // The slot-zero witness fits at 28, but the rest of row [28, 35) does not.
  Reject(4, [](Module &M, Fixture &, PeriodArrayRegistry &) {
    for (StringRef Name : {"scaled", "mod"}) {
      auto *I = named(M, Name);
      I->setOperand(1, ConstantInt::get(I->getType(), 7));
    }
  });
  Reject(2, [](Module &M, Fixture &, PeriodArrayRegistry &) {
    auto *Mod = named(M, "mod");
    Mod->setOperand(1, ConstantInt::get(Mod->getType(), 6));
  });
  Reject(2, [](Module &M, Fixture &, PeriodArrayRegistry &) {
    auto *Mod = named(M, "mod");
    Mod->setOperand(0, named(M, "raw")); // No free-dim witness.
  });
  Reject(2, [](Module &M, Fixture &, PeriodArrayRegistry &) {
    auto *GEP = cast<GetElementPtrInst>(named(M, "field"));
    IRBuilder<> B(GEP);
    GEP->setOperand(2, B.CreateAdd(GEP->getOperand(2), B.getInt64(5)));
  });
}

TEST(EJitPreservedAddress, RejectsFlattenedWrongRow) {
  checkRejection(Flattened, 1, [](Module &M, Fixture &F, PeriodArrayRegistry &R) {
    ASSERT_TRUE(R.registerPointerPeriodBounds("cfg", F.Root, sizeof(F.Rows)));
    auto *GEP = cast<GetElementPtrInst>(named(M, "field"));
    IRBuilder<> B(GEP);
    GEP->setOperand(1, B.CreateAdd(GEP->getOperand(1), B.getInt64(5)));
  });
}

TEST(EJitPreservedAddress, RejectsFlattenedInnerRangeCrossingRow) {
  checkRejection(
      Flattened, 1, [](Module &M, Fixture &F, PeriodArrayRegistry &R) {
        ASSERT_TRUE(
            R.registerPointerPeriodBounds("cfg", F.Root, sizeof(F.Rows)));
        auto *GEP = cast<GetElementPtrInst>(named(M, "field"));
        IRBuilder<> B(GEP);
        GEP->setOperand(1, B.CreateAdd(GEP->getOperand(1), B.getInt64(1)));
      });
}

TEST(EJitPreservedAddress,
     RejectsDimensionScaledInnerRemainderBothOperandOrders) {
  for (bool Commute : {false, true})
    checkRejection(
        Flattened, 1, [Commute](Module &M, Fixture &F, PeriodArrayRegistry &R) {
          ASSERT_TRUE(
              R.registerPointerPeriodBounds("cfg", F.Root, sizeof(F.Rows)));
          auto *Index = cast<BinaryOperator>(named(M, "index"));
          IRBuilder<> B(Index);
          Value *Factor = B.CreateAdd(named(M, "ci"), B.getInt64(1));
          Value *Remainder = named(M, "si");
          Index->setOperand(1, Commute ? B.CreateMul(Remainder, Factor)
                                       : B.CreateMul(Factor, Remainder));
        });
}

TEST(EJitPreservedAddress, RejectsFlattenedMismatchedRemainderWidth) {
  checkRejection(Flattened, 1,
                 [](Module &M, Fixture &F, PeriodArrayRegistry &R) {
                   ASSERT_TRUE(R.registerPointerPeriodBounds("cfg", F.Root,
                                                             sizeof(F.Rows)));
                   auto *Mod = cast<BinaryOperator>(named(M, "mod"));
                   Mod->setOperand(1, ConstantInt::get(Mod->getType(), 10));
                 });
}

TEST(EJitPreservedAddress, RejectsUnboundedFreeDimAlongsideBoundedRemainder) {
  for (bool Multiply : {false, true})
    checkRejection(
        Flattened, 1,
        [Multiply](Module &M, Fixture &F, PeriodArrayRegistry &R) {
          ASSERT_TRUE(
              R.registerPointerPeriodBounds("cfg", F.Root, sizeof(F.Rows)));
          auto *Index = cast<BinaryOperator>(named(M, "index"));
          IRBuilder<> B(Index);
          Value *Raw = B.CreateZExt(named(M, "marked"), B.getInt64Ty());
          Value *Bounded = named(M, "si");
          Index->setOperand(
              1, Multiply
                     ? B.CreateMul(Bounded, B.CreateAdd(Raw, B.getInt64(1)))
                     : B.CreateAdd(Bounded, Raw));
        });
}

TEST(EJitPreservedAddress, FlattenedRowsRespectImplicitGEPIndexSignExtension) {
  for (bool ExplicitZExt : {false, true}) {
    Fixture F(Flattened);
    std::vector<uint32_t> Rows(80000, 7);
    F.Root = Rows.data();
    LLVMContext C;
    SMDiagnostic Error;
    auto M = parseAssemblyString(F.source(), Error, C);
    ASSERT_NE(M, nullptr);
    M->setDataLayout("e-p:64:64-i64:64-n8:16:32:64-S128");
    auto *Mod = cast<BinaryOperator>(named(*M, "mod"));
    Mod->setOperand(1, ConstantInt::get(Mod->getType(), 40000));
    auto *Scaled = cast<BinaryOperator>(named(*M, "scaled"));
    Scaled->setOperand(1, ConstantInt::get(Scaled->getType(), 40000));
    auto *Field = cast<GetElementPtrInst>(named(*M, "field"));
    IRBuilder<> B(Field);
    Field->setOperand(0,
                      B.CreateGEP(B.getInt32Ty(), named(*M, "root"), Scaled));
    Field->setOperand(1, ExplicitZExt ? named(*M, "si") : Mod);
    ASSERT_FALSE(verifyModule(*M, &errs()));
    PeriodArrayRegistry R;
    R.registerArray("cell", "cfg", F.binding(), 0);
    ASSERT_TRUE(R.registerPointerPeriodBounds("cfg", F.Root, Rows.size() * 4));
    SpecializationContext Spec;
    Spec.fnName = "probe";
    Spec.dimensions.push_back({"cell", 1});
    EJitPreservedFieldPass Pass(R);
    Pass.setPreservedDimensions(Spec);
    Pass.initFromModule(*M);
    FunctionAnalysisManager AM;
    Pass.run(*M->getFunction("probe"), AM);
    EXPECT_EQ(countFieldLoads(*M), ExplicitZExt ? 0u : 1u);
    EXPECT_FALSE(verifyModule(*M, &errs()));
  }
}

TEST(EJitPreservedAddress, RejectsFlattenedNegativeRowOffset) {
  checkRejection(Flattened, 1, [](Module &M, Fixture &F, PeriodArrayRegistry &R) {
    ASSERT_TRUE(R.registerPointerPeriodBounds("cfg", F.Root, sizeof(F.Rows)));
    auto *GEP = cast<GetElementPtrInst>(named(M, "field"));
    IRBuilder<> B(GEP);
    GEP->setOperand(1, B.CreateSub(GEP->getOperand(1), B.getInt64(1)));
  });
}

TEST(EJitPreservedAddress, RejectsNonlinearRowIdentity) {
  checkRejection(Flattened, 1, [](Module &M, Fixture &F, PeriodArrayRegistry &R) {
    ASSERT_TRUE(R.registerPointerPeriodBounds("cfg", F.Root, sizeof(F.Rows)));
    auto *Scaled = cast<BinaryOperator>(named(M, "scaled"));
    IRBuilder<> B(Scaled);
    Scaled->setOperand(0, B.CreateMul(named(M, "ci"), named(M, "ci")));
  });
}

TEST(EJitPreservedAddress, FlattenedRowsHonorExplicitBounds) {
  checkRejection(Flattened, 1, [](Module &, Fixture &F, PeriodArrayRegistry &R) {
    ASSERT_TRUE(R.registerPointerPeriodBounds("cfg", F.Root, sizeof(F.Rows[0])));
  });
}

TEST(EJitPreservedAddress, IntegerAddressHonorsExplicitBounds) {
  checkRejection(IntegerPointer, 1, [](Module &, Fixture &F, PeriodArrayRegistry &R) {
    ASSERT_TRUE(R.registerPointerPeriodBounds("cfg", F.Root, sizeof(uint32_t)));
  });
}

TEST(EJitPreservedAddress, RejectsIntegerAddressWrap) {
  checkRejection(IntegerPointer, 1, [](Module &M, Fixture &, PeriodArrayRegistry &) {
    auto *Sum = cast<BinaryOperator>(named(M, "sum"));
    Sum->setOperand(1, ConstantInt::get(Type::getInt64Ty(M.getContext()), UINT64_MAX));
  });
}

TEST(EJitPreservedAddress, RejectsUnmarkedPhiSibling) {
  checkRejection(SlotPhi, 0, [](Module &M, Fixture &, PeriodArrayRegistry &) {
    auto *Phi = cast<PHINode>(named(M, "chosen"));
    IRBuilder<> B(M.getFunction("probe")->getEntryBlock().getTerminator());
    Phi->setIncomingValue(1, B.CreateZExt(named(M, "raw"), B.getInt64Ty()));
  });
}

TEST(EJitPreservedAddress, RejectsUnequalResolvedPhiFields) {
  checkRejection(SlotPhiDifferent, 0, [](Module &M, Fixture &, PeriodArrayRegistry &) {
    auto *Phi = cast<PHINode>(named(M, "chosen"));
    Phi->setIncomingValue(0, ConstantInt::get(Type::getInt64Ty(M.getContext()), 0));
  });
}

TEST(EJitPreservedAddress, RejectsPoisonPhiWitness) {
  checkRejection(SlotPhi, 0, [](Module &M, Fixture &, PeriodArrayRegistry &) {
    auto *Phi = cast<PHINode>(named(M, "chosen"));
    IRBuilder<> B(Phi->getIncomingBlock(0)->getTerminator());
    Phi->setIncomingValue(0, B.CreateSub(Phi->getIncomingValue(0), B.getInt64(1),
                                        "underflow", true));
  });
}

TEST(EJitPreservedAddress, CorrelatesPhisFromTheSameMerge) {
  Fixture F(SlotPhi);
  LLVMContext C;
  SMDiagnostic Error;
  auto M = parseAssemblyString(F.source(), Error, C);
  ASSERT_NE(M, nullptr);
  M->setDataLayout("e-p:64:64-i64:64-n8:16:32:64-S128");
  auto *Phi = cast<PHINode>(named(*M, "chosen"));
  IRBuilder<> PB(Phi);
  auto *Other = PB.CreatePHI(PB.getInt64Ty(), 2);
  Phi->setIncomingValue(0, PB.getInt64(0));
  Phi->setIncomingValue(1, PB.getInt64(4));
  Other->addIncoming(PB.getInt64(4), Phi->getIncomingBlock(0));
  Other->addIncoming(PB.getInt64(0), Phi->getIncomingBlock(1));
  auto *GEP = cast<GetElementPtrInst>(named(*M, "field"));
  IRBuilder<> B(GEP);
  GEP->setOperand(GEP->getNumOperands() - 1, B.CreateAdd(Phi, Other));
  ASSERT_FALSE(verifyModule(*M, &errs()));
  PeriodArrayRegistry R;
  R.registerArray("cell", "cfg", F.binding(), 6);
  SpecializationContext Spec;
  Spec.fnName = "probe";
  Spec.dimensions.push_back({"cell", 0});
  EJitPreservedFieldPass Pass(R);
  Pass.setPreservedDimensions(Spec);
  Pass.initFromModule(*M);
  FunctionAnalysisManager AM;
  Pass.run(*M->getFunction("probe"), AM);
  EXPECT_EQ(countFieldLoads(*M), 0u);
  ASSERT_FALSE(verifyModule(*M, &errs()));
}

TEST(EJitPreservedAddress, RejectsWrongKnownIncomingEdge) {
  Fixture F(Array);
  LLVMContext C;
  SMDiagnostic Error;
  auto M = parseAssemblyString(F.source(), Error, C);
  ASSERT_NE(M, nullptr);
  M->setDataLayout("e-p:64:64-i64:64-n8:16:32:64-S128");
  auto *Fn = M->getFunction("probe");
  auto *GEP = cast<GetElementPtrInst>(named(*M, "field"));
  BasicBlock *Entry = &Fn->getEntryBlock();
  BasicBlock *Merge = Entry->splitBasicBlock(GEP, "merge");
  BasicBlock *Middle = BasicBlock::Create(C, "middle", Fn, Merge);
  Entry->getTerminator()->eraseFromParent();
  IRBuilder<> B(Entry);
  B.CreateCondBr(B.CreateICmpEQ(Fn->getArg(0), B.getInt8(1)), Merge, Middle);
  B.SetInsertPoint(Middle);
  B.CreateBr(Merge);
  B.SetInsertPoint(GEP);
  auto *Phi = B.CreatePHI(B.getInt64Ty(), 2);
  Phi->addIncoming(B.getInt64(1), Entry);
  Phi->addIncoming(named(*M, "ci"), Middle);
  GEP->setOperand(2, Phi);
  ASSERT_FALSE(verifyModule(*M, &errs()));
  PeriodArrayRegistry R;
  R.registerArray("cell", "cfg", F.binding(), 6);
  SpecializationContext Spec;
  Spec.fnName = "probe";
  Spec.dimensions.push_back({"cell", 0});
  EJitPreservedFieldPass Pass(R);
  Pass.setPreservedDimensions(Spec);
  Pass.initFromModule(*M);
  FunctionAnalysisManager AM;
  Pass.run(*Fn, AM);
  EXPECT_EQ(countFieldLoads(*M), 0u);
  ASSERT_FALSE(verifyModule(*M, &errs()));
}
TEST(EJitPreservedAddress, RejectsPhisFromDifferentLoopIterations) {
  Fixture F(SlotPhi);
  F.Rows[0][1] = 9;
  LLVMContext C;
  SMDiagnostic Error;
  auto M = parseAssemblyString(F.source(), Error, C);
  ASSERT_NE(M, nullptr);
  M->setDataLayout("e-p:64:64-i64:64-n8:16:32:64-S128");
  auto *Fn = M->getFunction("probe");
  Fn->deleteBody();
  auto *Entry = BasicBlock::Create(C, "entry", Fn);
  auto *Header = BasicBlock::Create(C, "header", Fn);
  auto *Latch = BasicBlock::Create(C, "latch", Fn);
  auto *Exit = BasicBlock::Create(C, "exit", Fn);
  IRBuilder<> B(Entry);
  B.CreateBr(Header);
  B.SetInsertPoint(Header);
  auto *A = B.CreatePHI(B.getInt64Ty(), 2, "a");
  auto *PreviousA = B.CreatePHI(B.getInt64Ty(), 2, "previous_a");
  A->addIncoming(B.getInt64(0), Entry);
  A->addIncoming(B.getInt64(1), Latch);
  PreviousA->addIncoming(B.getInt64(0), Entry);
  PreviousA->addIncoming(A, Latch);
  auto *GV = M->getGlobalVariable("cfg");
  auto *Field = B.CreateGEP(GV->getValueType(), GV,
      {B.getInt64(0), B.CreateZExt(Fn->getArg(0), B.getInt64Ty()),
       B.getInt32(0), B.CreateSub(A, PreviousA)});
  auto *Value = B.CreateAlignedLoad(B.getInt32Ty(), Field, Align(4));
  Value->setMetadata("ejit.period_const", MDNode::get(C, {}));
  B.CreateCondBr(Fn->getArg(2), Latch, Exit);
  B.SetInsertPoint(Latch);
  B.CreateBr(Header);
  B.SetInsertPoint(Exit);
  B.CreateRet(Value);
  ASSERT_FALSE(verifyModule(*M, &errs()));
  PeriodArrayRegistry R;
  R.registerArray("cell", "cfg", F.binding(), 6);
  SpecializationContext Spec;
  Spec.fnName = "probe";
  Spec.dimensions.push_back({"cell", 0});
  EJitPreservedFieldPass Pass(R);
  Pass.setPreservedDimensions(Spec);
  Pass.initFromModule(*M);
  FunctionAnalysisManager AM;
  Pass.run(*Fn, AM);
  EXPECT_EQ(countFieldLoads(*M), 1u);
  ASSERT_FALSE(verifyModule(*M, &errs()));
}
} // namespace
