//===-- EJitDsanTest.cpp - Worker-only substitution checks ------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "EJitDsan.h"
#include "EJitDsanState.h"
#include "llvm/AsmParser/Parser.h"
#include "llvm/ExecutionEngine/EJIT/EJitOptimizer.h"
#include "llvm/ExecutionEngine/EJIT/EJitOrcEngine.h"
#include "llvm/ExecutionEngine/EJIT/EJitRuntime.h"
#include "llvm/ExecutionEngine/EJIT/EJitSharedTaskPool.h"
#include "llvm/ExecutionEngine/JITSymbol.h"
#include "llvm/ExecutionEngine/Orc/Core.h"
#include "llvm/ExecutionEngine/Orc/LLJIT.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/TargetSelect.h"
#include "gtest/gtest.h"
#include <array>
#include <atomic>
#include <cstring>
#include <set>
#include <sstream>
#include <thread>

using namespace llvm;
using namespace llvm::ejit;

namespace {
std::unique_ptr<Module> makeProbe(LLVMContext &C, bool Local, unsigned Mod) {
  std::string IR = R"(
    target datalayout = "e-p:64:64-i64:64-n8:16:32:64-S128"
    @cfg = external global [2 x [10 x i32]], !ejit.metadata !0
    declare i16 @__ejit_local_free_dim_v1_i16(i16) #0
    define i32 @probe(i32 %cell, i16 %slot) !ejit.metadata !3 {
  )";
  if (Local)
    IR += "%local = call i16 @__ejit_local_free_dim_v1_i16(i16 %slot)\n";
  IR += std::string("%r = urem i16 ") + (Local ? "%local, " : "%slot, ") +
        std::to_string(Mod) + "\n";
  IR += R"(
      %ci = zext i32 %cell to i64
      %ri = zext i16 %r to i64
      %p = getelementptr inbounds [2 x [10 x i32]], ptr @cfg,
                                  i64 0, i64 %ci, i64 %ri
      %v = load i32, ptr %p, align 4, !ejit.period_const !7
      ret i32 %v
    }
    attributes #0 = { nounwind willreturn memory(none) nocallback nosync "ejit.local_free_dim"="v1" }
    !0 = !{!1, !2}
    !1 = !{!"ejit_group_indexed", !"cell", i64 2}
    !2 = !{!"ejit_period_const_field", i64 0}
    !3 = distinct !{!4, !5, !6}
    !4 = !{!"ejit_entry"}
    !5 = !{!"ejit_dim", !"cell", i32 0}
    !6 = !{!"ejit_free_dim", !"", i32 1}
    !7 = !{}
  )";
  SMDiagnostic Err;
  return parseAssemblyString(IR, Err, C);
}

std::string printModule(const Module &M) {
  std::string S;
  raw_string_ostream OS(S);
  M.print(OS, nullptr);
  return S;
}

void codeMarker() {}
} // namespace

TEST(EJitDsan, CapturesEveryResidueWithoutChangingIR) {
  for (bool Local : {false, true})
    for (unsigned Mod : {5u, 10u}) {
      SCOPED_TRACE(::testing::Message() << Local << ':' << Mod);
      uint32_t Data[2][10];
      for (unsigned I = 0; I < 10; ++I) {
        Data[0][I] = 7;
        Data[1][I] = I == Mod - 1 ? 13 : 11;
      }
      PeriodArrayRegistry Registry;
      Registry.registerArray("cell", "cfg", Data, 2);
      LLVMContext WithContext, WithoutContext;
      auto With = makeProbe(WithContext, Local, Mod);
      auto Without = makeProbe(WithoutContext, Local, Mod);
      ASSERT_TRUE(With);
      ASSERT_TRUE(Without);
      SpecializationContext Ctx;
      Ctx.fnName = "probe";
      Ctx.dimensions.push_back({"cell", 1});
      EJitOptimizer Reference(Registry);
      Reference.runPipeline(*Without, Ctx);
      EJitDsanCapture Capture;
      Ctx.dsanCapture = &Capture;
      EJitOptimizer Observed(Registry);
      Observed.runPipeline(*With, Ctx);
      EXPECT_EQ(printModule(*With), printModule(*Without));
      EXPECT_EQ(Capture.uncovered, 0u);
      ASSERT_EQ(Capture.watches.size(), 1u);
      const auto &W = Capture.watches.front();
      EXPECT_EQ(W.period, "cell");
      EXPECT_EQ(W.object, "cfg");
      EXPECT_EQ(W.objectBase, reinterpret_cast<uintptr_t>(Data));
      EXPECT_EQ(W.freeArg, 1);
      EXPECT_EQ(W.expected, 11u);
      ASSERT_EQ(W.addresses.size(), Mod);
      for (unsigned R = 0; R < Mod; ++R)
        EXPECT_EQ(W.addresses[R], reinterpret_cast<uintptr_t>(&Data[1][R]));
    }
}

TEST(EJitDsan, CapturesPhiWitnessFoldUnderWitnessBinding) {
  // A period_const load whose byte-offset GEP chain passes through a merge
  // PHI only folds via the phi-witness path: every feasible PHI binding
  // must fold to the same constant, and the fold exports the binding it
  // proved. Capture must keep up — the residue-domain walk consults
  // Assumed.phiInputs instead of rejecting every such fold as uncovered.
  // The fixture mirrors the proven EJitPhiWitness shapes: a static-root
  // object, a local-free-dim slot urem, and two constant PHI edges
  // (records 0 and 1) whose members repeat, so both bindings agree.
  constexpr unsigned RecordSize = 1240, Slots = 5;
  constexpr unsigned FieldOffset = 12, FieldAlign = 4;
  const uint64_t Expected = 1234;
  alignas(64) std::array<uint8_t, 19 * RecordSize * Slots> Data{};
  for (unsigned I = 0; I < 19; ++I)
    for (unsigned S = 0; S < Slots; ++S)
      for (unsigned B = 0; B < 4; ++B)
        Data[I * RecordSize * Slots + S * RecordSize + FieldOffset + B] =
            Expected >> (8 * B);

  auto Build = [&](LLVMContext &C, std::unique_ptr<Module> &Out) {
    std::ostringstream IR;
    IR << "target datalayout = \"e-p:64:64-i64:64-n8:16:32:64-S128\"\n"
          "%R = type { [12 x i8], i32, [5 x i8], i8, i8, [1217 x i8] }\n"
          "@root = external global [18 x [5 x %R]], !ejit.metadata !0\n"
          "declare i16 @__ejit_local_free_dim_v1_i16(i16) #0\n"
          "declare void @consume(i32, i16, ptr)\n"
          "define void @probe(i8 %cell, ptr %ctx, ptr %flags) !ejit.metadata "
          "!5 { ret void }\n"
          "attributes #0 = { nounwind willreturn memory(none) nocallback "
          "nosync \"ejit.local_free_dim\"=\"v1\" }\n"
          "!0 = !{!1";
    for (unsigned I = 0; I < 18 * Slots; ++I)
      IR << ", !" << 100 + I;
    IR << "}\n"
          "!1 = !{!\"ejit_group\", !\"static\"}\n"
          "!5 = distinct !{!6, !7}\n"
          "!6 = !{!\"ejit_entry\"}\n"
          "!7 = !{!\"ejit_dim\", !\"cell\", i32 0}\n";
    for (unsigned I = 0; I < 18 * Slots; ++I)
      IR << "!" << 100 + I << " = !{!\"ejit_period_const_field\", i64 "
         << I * RecordSize + FieldOffset << "}\n";
    SMDiagnostic Err;
    Out = parseAssemblyString(IR.str(), Err, C);
    ASSERT_TRUE(Out);
    Function *F = Out->getFunction("probe");
    F->getEntryBlock().eraseFromParent();
    IRBuilder<> B(C);
    auto Block = [&](const char *Name) {
      return BasicBlock::Create(C, Name, F);
    };
    BasicBlock *Entry = Block("entry"), *Default = Block("default"),
               *Dynamic = Block("dynamic"), *Valid = Block("valid"),
               *Merge = Block("merge"), *Exit = Block("exit");
    B.SetInsertPoint(Entry);
    Value *SlotP = B.CreateGEP(B.getInt8Ty(), F->getArg(1), B.getInt64(20));
    Value *RawSlot = B.CreateAlignedLoad(B.getInt16Ty(), SlotP, Align(4));
    Value *Slot = B.CreateCall(
        Out->getFunction("__ejit_local_free_dim_v1_i16"), {RawSlot});
    Slot = B.CreateZExt(B.CreateURem(Slot, B.getInt16(Slots)),
                        B.getInt64Ty());
    Value *Flag = B.CreateAlignedLoad(B.getInt8Ty(), F->getArg(2), Align(1));
    Value *Cond = B.CreateICmpNE(Flag, B.getInt8(0));
    B.CreateCondBr(Cond, Dynamic, Default);
    B.SetInsertPoint(Default);
    B.CreateBr(Merge);
    B.SetInsertPoint(Dynamic);
    Value *InputP = B.CreateGEP(B.getInt8Ty(), F->getArg(2), B.getInt64(17));
    Value *Raw = B.CreateAlignedLoad(B.getInt8Ty(), InputP, Align(1));
    B.CreateCondBr(B.CreateICmpULT(Raw, B.getInt8(18)), Valid, Exit);
    B.SetInsertPoint(Valid);
    B.CreateBr(Merge);
    B.SetInsertPoint(Merge);
    auto *Index = B.CreatePHI(B.getInt64Ty(), 2, "choice");
    // Record 1 on the default edge, record 0 on the guarded edge: constant
    // incoming values, so every feasible binding is enumerable, and the two
    // records repeat the same field value so the fold proves them equal.
    Index->addIncoming(B.getInt64(RecordSize * Slots), Default);
    Index->addIncoming(B.getInt64(0), Valid);
    Value *Ptr =
        B.CreateInBoundsGEP(B.getInt8Ty(), Out->getGlobalVariable("root"),
                            Index);
    Ptr = B.CreateInBoundsGEP(StructType::getTypeByName(C, "R"), Ptr, Slot);
    Ptr = B.CreateInBoundsGEP(B.getInt8Ty(), Ptr, B.getInt64(FieldOffset));
    auto *Load = B.CreateAlignedLoad(B.getInt32Ty(), Ptr, Align(FieldAlign));
    Load->setMetadata("ejit.period_const", MDNode::get(C, {}));
    B.CreateCall(Out->getFunction("consume"), {Load, RawSlot, Ptr});
    B.CreateBr(Exit);
    B.SetInsertPoint(Exit);
    B.CreateRetVoid();
    ASSERT_FALSE(verifyModule(*Out, &errs()));
  };

  LLVMContext WithContext, WithoutContext;
  std::unique_ptr<Module> With, Without;
  Build(WithContext, With);
  Build(WithoutContext, Without);
  PeriodArrayRegistry Registry;
  Registry.registerStaticVar("root", Data.data());
  SpecializationContext Ctx;
  Ctx.fnName = "probe";
  Ctx.dimensions.push_back({"cell", 0});
  Ctx.optLevel = OptimizationLevel::L2;
  Ctx.tier = CompileTier::Baseline;
  EJitOptimizer Reference(Registry);
  Reference.runPipeline(*Without, Ctx);
  EJitDsanCapture Capture;
  Ctx.dsanCapture = &Capture;
  EJitOptimizer Observed(Registry);
  Observed.runPipeline(*With, Ctx);
  EXPECT_EQ(printModule(*With), printModule(*Without));
  EXPECT_EQ(Capture.uncovered, 0u);
  ASSERT_EQ(Capture.watches.size(), 1u);
  const auto &W = Capture.watches.front();
  EXPECT_EQ(W.function, "probe");
  EXPECT_EQ(W.period, "static");
  EXPECT_EQ(W.object, "root");
  EXPECT_EQ(W.objectBase, reinterpret_cast<uintptr_t>(Data.data()));
  // The slot dimension is driven by a local free-dim marker wrapping a
  // load, not a function argument: the row reports src=const.
  EXPECT_EQ(W.freeArg, 0xFF);
  EXPECT_EQ(W.expected, Expected);
  // The residue enumeration evaluates under the exported witness binding
  // (record 0), so the probed addresses are record 0's slots.
  ASSERT_EQ(W.addresses.size(), Slots);
  for (unsigned R = 0; R < Slots; ++R)
    EXPECT_EQ(W.addresses[R],
              reinterpret_cast<uintptr_t>(Data.data() + R * RecordSize +
                                         FieldOffset));
}

TEST(EJitDsan, ReportsTailResidueOnlyAfterPublication) {
  auto State = std::make_unique<EJitSharedTaskPoolState>();
  EJitSharedTaskPool Pool;
  Pool.bind(State.get());
  Pool.setMode(EJitCompileMode::Async);
  EJitDsan Verifier;
  uint32_t Data[5] = {7, 7, 7, 7, 7};
  uintptr_t Root = reinterpret_cast<uintptr_t>(Data);
  struct Context {
    EJitDsan &verifier;
    uint32_t (&data)[5];
    uintptr_t &root;
  } Ctx{Verifier, Data, Root};
  Pool.setCompiler(
      [](void *Ptr, const EJitCompileRequest &Req, void **Out) {
        auto &C = *static_cast<Context *>(Ptr);
        EJitDsanCapture Capture;
        auto &W = Capture.watches.emplace_back();
        W.function = "probe";
        W.object = "cfg";
        W.period = "cell";
        W.objectBase = reinterpret_cast<uintptr_t>(C.data);
        W.freeArg = 0;
        W.width = 32;
        W.expected = 7;
        uint32_t Endian = 1;
        W.littleEndian = *reinterpret_cast<uint8_t *>(&Endian) != 0;
        for (auto &Value : C.data)
          W.addresses.push_back(reinterpret_cast<uintptr_t>(&Value));
        EJitDsanWatch Leaf;
        Leaf.function = "probe";
        Leaf.object = "pointer_cfg";
        Leaf.period = "cell";
        Leaf.objectBase = C.root;
        Leaf.width = 32;
        Leaf.expected = 7;
        Leaf.littleEndian = W.littleEndian;
        Leaf.rootSlot = reinterpret_cast<uintptr_t>(&C.root);
        Leaf.expectedRoot = C.root;
        Leaf.addresses.push_back(C.root);
        Capture.watches.push_back(std::move(Leaf));
        *Out = reinterpret_cast<void *>(&codeMarker);
        C.verifier.onCompiled(Req, reinterpret_cast<uintptr_t>(*Out),
                             std::move(Capture));
        return true;
      },
      &Ctx);
  Pool.setPublishCallback(
      [](void *Ptr, const EJitCompileRequest &Req, bool Published) {
        static_cast<Context *>(Ptr)->verifier.onPublished(Req, Published);
      },
      &Ctx);
  ASSERT_EQ(Pool.init(), EJitSharedTaskPool::InitResult::BecameOwner);
  ASSERT_TRUE(Pool.setInstanceEnabled(0, 1, true));
  const EJitDimPair Dim{0, 1};
  ASSERT_EQ(Pool.compileOrGet(44, &Dim, 1,
                             reinterpret_cast<void *>(&codeMarker)).status,
            EJitCompileOrGetStatus::EnqueuedPending);
  auto Level = ejit_get_log_level();
  ejit_set_log_level(EJIT_LOG_INFO);
  auto Dump = [&] {
    testing::internal::CaptureStdout();
    EXPECT_TRUE(Verifier.dumpNow(Pool));
    return testing::internal::GetCapturedStdout();
  };
  EXPECT_NE(Dump().find("checks=0"), std::string::npos);
  ASSERT_TRUE(Pool.pollOne());
  auto Live = Dump();
  EXPECT_NE(Live.find("checked_active=6/6"), std::string::npos);
  EXPECT_NE(Live.find("watches=2/81920"), std::string::npos);
  __atomic_store_n(&Data[4], 9u, __ATOMIC_RELEASE);
  auto Mismatch = Dump();
  EXPECT_NE(Mismatch.find("residue=4/5 kind=value"), std::string::npos);
  EXPECT_NE(Mismatch.find("expected=0x7 first=0x9"), std::string::npos);
  EXPECT_NE(Mismatch.find("object=cfg@0x"), std::string::npos);
  EXPECT_NE(Mismatch.find("offset=0x10"), std::string::npos);
  EXPECT_NE(Mismatch.find("src=arg0 "), std::string::npos);
  // The rate is the location's lifetime ratio (samples accumulate from
  // before the first mismatch too), so its exact value depends on scan
  // rotation; assert presence and a non-zero ratio instead of an exact one.
  EXPECT_NE(Mismatch.find("count="), std::string::npos);
  EXPECT_NE(Mismatch.find("rate="), std::string::npos);
  EXPECT_EQ(Mismatch.find("rate=0.0%"), std::string::npos);
  // Sticky records: the recorded location re-reports on every dump; it is
  // not unregistered while still mismatching.
  EXPECT_NE(Dump().find("residue=4/5"), std::string::npos);
  __atomic_store_n(&Root, uintptr_t(1), __ATOMIC_RELEASE);
  auto ChangedRoot = Dump();
  EXPECT_NE(ChangedRoot.find("object=pointer_cfg@0x"), std::string::npos);
  EXPECT_NE(ChangedRoot.find("kind=pointer-root"), std::string::npos);
  EXPECT_NE(ChangedRoot.find("first=0x1"), std::string::npos);
  EXPECT_EQ(ChangedRoot.find("blocked_root=0"), std::string::npos);
  // Recovery does not unregister a recorded location either: the rows stay
  // listed with their frozen counts while samples keep growing, so the
  // printed rate drops below 100%.
  __atomic_store_n(&Data[4], 7u, __ATOMIC_RELEASE);
  __atomic_store_n(&Root, reinterpret_cast<uintptr_t>(Data),
                   __ATOMIC_RELEASE);
  auto Recovered = Dump();
  EXPECT_NE(Recovered.find("residue=4/5"), std::string::npos);
  EXPECT_NE(Recovered.find("residue=0/1"), std::string::npos);
  EXPECT_EQ(Recovered.find("rate=100.0%"), std::string::npos);
  EXPECT_TRUE(Pool.setInstanceEnabled(0, 1, false));
  EXPECT_NE(Dump().find("versions=0 staged=0 watches=0/81920"),
            std::string::npos);
  ejit_set_log_level(Level);
  Pool.ownerShutdown();
}

//===----------------------------------------------------------------------===//
// Entry instrumentation: shared blob, rotation gate, mismatch hook, stub
// emission, and end-to-end execution. The blob is process-global state, so
// every test below resets it first for determinism.
//===----------------------------------------------------------------------===//

namespace {
// One constant-offset bound fold through a bound_ptr argument: the shape the
// entry stub covers (modulus == 1). The metadata mirrors what Clang emits
// for ejit_bound_ptr (see the EJitPointerPeriod loop-unroll fixture): a
// single field node {i64 offset, i64 size}.
constexpr uint32_t kBoundFieldOffset = 4;
constexpr uint32_t kBoundExpected = 0x11223344u;

std::unique_ptr<Module> makeBoundFoldModule(LLVMContext &C) {
  SMDiagnostic Err;
  auto M = parseAssemblyString(R"(
    declare void @observe(i32)
    define i32 @probe(i8 %cell, ptr %cfg) !ejit.metadata !0 {
    entry:
      %p = getelementptr inbounds i8, ptr %cfg, i64 4
      %v = load i32, ptr %p, !ejit.period_const !7
      ret i32 %v
    }
    !0 = !{!1, !2, !3}
    !1 = !{!"ejit_entry"}
    !2 = !{!"ejit_dim", !"cell", i32 0}
    !3 = !{!"ejit_bound_ptr", !"cell", i32 1, i64 8, !4}
    !4 = !{i64 4, i64 4}
    !7 = !{}
  )",
                               Err, C);
  if (!M)
    ADD_FAILURE() << "bad test IR: " << Err.getMessage().str();
  return M;
}

void resetDsanBlob() {
  // The shared blob is loader-zero-filled in production; reset it the same
  // way here so tests are order-independent. The state is fixed-width
  // scalars and atomics only, so the byte-zeroing is the loader's own.
  // The reset IS the product default: entry checks stay OFF until a test
  // enables them.
  std::memset(static_cast<void *>(&gEJitDsanState), 0,
              sizeof(gEJitDsanState));
  std::memset(static_cast<void *>(gEJitDsanHostCells), 0,
              sizeof(gEJitDsanHostCells));
}


// LLJIT (the end-to-end test) needs the native target registered once per
// process, mirroring EJitVpScalarSpecTest.
static const bool kTargetsInitialized = [] {
  InitializeNativeTarget();
  InitializeNativeTargetAsmPrinter();
  InitializeNativeTargetAsmParser();
  return true;
}();

unsigned countCallsTo(const Module &M, StringRef Callee) {
  unsigned N = 0;
  for (const Function &F : M)
    for (const Instruction &I : instructions(F))
      if (auto *Call = dyn_cast<CallInst>(&I))
        if (Call->getCalledFunction() &&
            Call->getCalledFunction()->getName() == Callee)
          ++N;
  return N;
}
} // namespace

TEST(EJitDsan, GateScansOnSkipCadenceAndRotatesRanks) {
  // The explicit early scans and the handoff arithmetic assume a budget of
  // at least three scans.
  if (EJIT_DSAN_SCANS_PER_FUNCTION < 3)
    GTEST_SKIP() << "test assumes EJIT_DSAN_SCANS_PER_FUNCTION >= 3";
  resetDsanBlob();
  const uint32_t SlotA = ejitDsanClaimSlot("fn_a");
  const uint32_t SlotDead = ejitDsanClaimSlot("fn_dead");
  const uint32_t SlotB = ejitDsanClaimSlot("fn_b");
  ASSERT_EQ(SlotA, 0u);
  ASSERT_EQ(SlotDead, 1u);
  ASSERT_EQ(SlotB, 2u);
  ejitDsanSetSlotBound(SlotA, 2);
  ejitDsanSetSlotBound(SlotB, 1);

  EJitCoreId::setCurrentForTest(0);
  // A dead slot (claimed, never registered) never arms.
  EXPECT_EQ(__ejit_dsan_gate(SlotDead), -1);
  // Idle core: the first call ARMS the caller's live slot and scans at
  // once — rank 0 of A. Every scan serves one argument; between two scans
  // the core skips EJIT_DSAN_SCAN_INTERVAL calls.
  const unsigned I = EJIT_DSAN_SCAN_INTERVAL;
  EXPECT_EQ(__ejit_dsan_gate(SlotA), 0);
  for (unsigned K = 0; K < I; ++K)
    EXPECT_EQ(__ejit_dsan_gate(SlotA), -1);
  EXPECT_EQ(__ejit_dsan_gate(SlotA), 1);
  for (unsigned K = 0; K < I; ++K)
    EXPECT_EQ(__ejit_dsan_gate(SlotA), -1);
  EXPECT_EQ(__ejit_dsan_gate(SlotA), 0);
  EXPECT_EQ(gEJitDsanState.slots[SlotA].scans.loadRelaxed(), 3u);
  EXPECT_EQ(gEJitDsanHostCells[0].checks, 3u);

  // Complete A's budget; the ranks keep alternating on every scan. The
  // dead slot sits between A and B in the table.
  for (unsigned S = 3; S < EJIT_DSAN_SCANS_PER_FUNCTION; ++S) {
    for (unsigned K = 0; K < I; ++K)
      EXPECT_EQ(__ejit_dsan_gate(SlotA), -1);
    EXPECT_EQ(__ejit_dsan_gate(SlotA), static_cast<int32_t>(S & 1u));
  }
  // Budget done: the handoff SKIPS the dead slot and lands on B; A is
  // dormant and B's first call scans immediately.
  EXPECT_EQ(__ejit_dsan_gate(SlotA), -1);
  EXPECT_EQ(__ejit_dsan_gate(SlotB), 0);
  EXPECT_EQ(gEJitDsanHostCells[0].active, SlotB + 1u);
  EXPECT_EQ(gEJitDsanHostCells[0].checks,
            EJIT_DSAN_SCANS_PER_FUNCTION + 1u);
  EXPECT_EQ(gEJitDsanHostCells[0].sweeps, 0u);

  // B's budget: single-argument ranks stay 0; its handoff wraps the table
  // (no later live slot) and re-arms A — one sweep completed.
  for (unsigned S = 1; S < EJIT_DSAN_SCANS_PER_FUNCTION; ++S) {
    for (unsigned K = 0; K < I; ++K)
      EXPECT_EQ(__ejit_dsan_gate(SlotB), -1);
    EXPECT_EQ(__ejit_dsan_gate(SlotB), 0);
  }
  EXPECT_EQ(__ejit_dsan_gate(SlotB), -1);
  EXPECT_EQ(__ejit_dsan_gate(SlotA), 0);
  EXPECT_EQ(gEJitDsanHostCells[0].sweeps, 1u);

  // The schedule is per core: core 1 is independent — its first call arms
  // its own caller's slot with a fresh skip countdown.
  EJitCoreId::setCurrentForTest(1);
  EXPECT_EQ(__ejit_dsan_gate(SlotB), 0);
  EXPECT_EQ(gEJitDsanHostCells[1].scans, 1u);
  // The per-slot aggregate counts every core's scans of the function:
  // A served its full budget plus the re-arming scan, B the same plus core
  // 1's scan.
  EXPECT_EQ(gEJitDsanState.slots[SlotA].scans.loadRelaxed(),
            EJIT_DSAN_SCANS_PER_FUNCTION + 1u);
  EXPECT_EQ(gEJitDsanState.slots[SlotB].scans.loadRelaxed(),
            EJIT_DSAN_SCANS_PER_FUNCTION + 1u);

  // Cores beyond the cell capacity are safely degraded: never active.
  EJitCoreId::setCurrentForTest(EJIT_DSAN_MAX_CORES);
  EXPECT_EQ(__ejit_dsan_gate(SlotA), -1);
  EJitCoreId::resetForTest();
}

TEST(EJitDsan, GateWatchdogToleratesMultiFunctionRoundRobin) {
  // With the board's 6400-call interval, eight other functions bounce
  // 51200 times before rank 1. Those calls must not evict an active slot.
  constexpr unsigned N = 9;
  if (EJIT_DSAN_MAX_SLOTS < N || EJIT_DSAN_WATCHDOG_CALLS < N ||
      EJIT_DSAN_SCAN_INTERVAL == 0 || EJIT_DSAN_SCANS_PER_FUNCTION < 2)
    GTEST_SKIP() << "requires nine slots and two scans before handoff";
  resetDsanBlob();
  uint32_t Slots[N];
  for (unsigned I = 0; I < N; ++I) {
    Slots[I] = ejitDsanClaimSlot("rr_" + std::to_string(I));
    ejitDsanSetSlotBound(Slots[I], 2);
  }
  EJitCoreId::setCurrentForTest(0);
  EXPECT_EQ(__ejit_dsan_gate(Slots[0]), 0);
  for (unsigned Round = 0; Round < EJIT_DSAN_SCAN_INTERVAL; ++Round) {
    for (unsigned I = 1; I < N; ++I)
      EXPECT_EQ(__ejit_dsan_gate(Slots[I]), -1);
    // Exercise the near-trip case even on hosts with a short interval.
    if (Round == 0)
      gEJitDsanHostCells[0].watchdog = EJIT_DSAN_WATCHDOG_CALLS - 1;
    EXPECT_EQ(__ejit_dsan_gate(Slots[0]), -1);
  }
  for (unsigned I = 1; I < N; ++I)
    EXPECT_EQ(__ejit_dsan_gate(Slots[I]), -1);
  EXPECT_EQ(__ejit_dsan_gate(Slots[0]), 1);
  EJitCoreId::resetForTest();
}

TEST(EJitDsan, GateWatchdogRotatesOffStalledFunction) {
  // The stall watchdog fires only with a nonzero threshold.
  if (EJIT_DSAN_WATCHDOG_CALLS == 0)
    GTEST_SKIP() << "test assumes EJIT_DSAN_WATCHDOG_CALLS >= 1";
  resetDsanBlob();
  const uint32_t SlotA = ejitDsanClaimSlot("fn_a");
  const uint32_t SlotB = ejitDsanClaimSlot("fn_b");
  ejitDsanSetSlotBound(SlotA, 1);
  ejitDsanSetSlotBound(SlotB, 1);
  EJitCoreId::setCurrentForTest(0);
  // Core 0 arms and scans fn_a; fn_a then stops being called entirely.
  EXPECT_EQ(__ejit_dsan_gate(SlotA), 0);
  EXPECT_EQ(gEJitDsanHostCells[0].active, SlotA + 1u);
  // Bounced calls accumulate on the host gate's reject path; one short of
  // the threshold the schedule is still wedged on fn_a.
  gEJitDsanHostCells[0].watchdog = EJIT_DSAN_WATCHDOG_CALLS - 2;
  EXPECT_EQ(__ejit_dsan_gate(SlotB), -1);
  EXPECT_EQ(gEJitDsanHostCells[0].active, SlotA + 1u);
  EXPECT_EQ(gEJitDsanHostCells[0].watchdog, EJIT_DSAN_WATCHDOG_CALLS - 1);
  // The threshold-crossing bounce force-rotates to the next live slot and
  // resets the watchdog; the bouncing call itself still serves nothing.
  EXPECT_EQ(__ejit_dsan_gate(SlotB), -1);
  EXPECT_EQ(gEJitDsanHostCells[0].active, SlotB + 1u);
  EXPECT_EQ(gEJitDsanHostCells[0].watchdog, 0u);
  EXPECT_EQ(gEJitDsanHostCells[0].countdown, 0u); // Next fn_b call scans.
  EJitCoreId::resetForTest();
}

TEST(EJitDsan, GateWatchdogResetOnScan) {
  if (EJIT_DSAN_WATCHDOG_CALLS == 0 || EJIT_DSAN_SCAN_INTERVAL == 0)
    GTEST_SKIP() << "test assumes nonzero watchdog and interval";
  resetDsanBlob();
  const uint32_t Slot = ejitDsanClaimSlot("fn");
  ejitDsanSetSlotBound(Slot, 1);
  EJitCoreId::setCurrentForTest(0);
  EXPECT_EQ(__ejit_dsan_gate(Slot), 0); // Arm + first scan.
  // A scan is progress: the accumulated pressure restarts from zero, so a
  // progressing schedule never trips the watchdog.
  gEJitDsanHostCells[0].watchdog = EJIT_DSAN_WATCHDOG_CALLS - 1;
  for (unsigned K = 0; K < EJIT_DSAN_SCAN_INTERVAL; ++K)
    EXPECT_EQ(__ejit_dsan_gate(Slot), -1);
  EXPECT_EQ(__ejit_dsan_gate(Slot), 0); // The next scan.
  EXPECT_EQ(gEJitDsanHostCells[0].watchdog, 0u);
  EJitCoreId::resetForTest();
}

TEST(EJitDsan, GateBoundsRankRotationByArmedSnapshot) {
  // The one-scan-short loop and the single-handoff assertions assume a
  // budget of at least three scans.
  if (EJIT_DSAN_SCANS_PER_FUNCTION < 3)
    GTEST_SKIP() << "test assumes EJIT_DSAN_SCANS_PER_FUNCTION >= 3";
  resetDsanBlob();
  const uint32_t Slot = ejitDsanClaimSlot("fn");
  ejitDsanSetSlotBound(Slot, 1);
  EJitCoreId::setCurrentForTest(0);
  const unsigned I = EJIT_DSAN_SCAN_INTERVAL;
  // The arming snapshots the argument count: with one registered argument
  // every scan serves rank 0.
  EXPECT_EQ(__ejit_dsan_gate(Slot), 0);
  // A raise mid-service does not re-arm: the snapshot keeps every scan on
  // rank 0 until the budget completes. Drive to one scan short of the
  // budget.
  ejitDsanSetSlotBound(Slot, 2);
  for (unsigned S = 1; S + 1 < EJIT_DSAN_SCANS_PER_FUNCTION; ++S) {
    for (unsigned K = 0; K < I; ++K)
      EXPECT_EQ(__ejit_dsan_gate(Slot), -1);
    EXPECT_EQ(__ejit_dsan_gate(Slot), 0);
  }
  EXPECT_EQ(gEJitDsanHostCells[0].bound, 1u);
  // The budget's LAST scan still serves the snapshot's rank 0 and hands the
  // slot over: the only live slot re-arms itself with the raised count —
  // one sweep — and the ranks now alternate.
  for (unsigned K = 0; K < I; ++K)
    EXPECT_EQ(__ejit_dsan_gate(Slot), -1);
  EXPECT_EQ(__ejit_dsan_gate(Slot), 0);
  EXPECT_EQ(gEJitDsanHostCells[0].bound, 2u);
  EXPECT_EQ(__ejit_dsan_gate(Slot), 0);
  EXPECT_EQ(gEJitDsanHostCells[0].bound, 2u);
  EXPECT_EQ(gEJitDsanHostCells[0].sweeps, 1u);
  for (unsigned K = 0; K < I; ++K)
    EXPECT_EQ(__ejit_dsan_gate(Slot), -1);
  EXPECT_EQ(__ejit_dsan_gate(Slot), 1);
  // Monotonic maximum: a smaller count never shrinks the snapshot.
  ejitDsanSetSlotBound(Slot, 1);
  EXPECT_EQ(gEJitDsanHostCells[0].bound, 2u);
  EJitCoreId::resetForTest();
}

TEST(EJitDsan, MismatchHookFreezesFirstRecord) {
  resetDsanBlob();
  const uint32_t Slot = ejitDsanClaimSlot("probe");
  const uint32_t Site = ejitDsanPublishSite(Slot, "probe", "cell",
                                            kEJitDsanKindFolded,
                                            /*tier=*/0, /*argNo=*/1,
                                            /*width=*/32, /*align=*/4,
                                            kBoundFieldOffset, kBoundExpected);
  ASSERT_NE(Site, kEJitDsanNoSite);

  uint32_t Buffer = 0x55667788u;
  __ejit_dsan_mismatch(Site, &Buffer, 0x55667788u);
  __ejit_dsan_mismatch(Site, &Buffer, 0x99aabbccu);

  const EJitDsanSticky &R = gEJitDsanState.sticky[Site];
  EXPECT_EQ(R.recorded.loadRelaxed(), 2u);
  // The FIRST mismatch froze the seen value and the actual argument pointer
  // (the family member that diverged); the second only grew the count.
  EXPECT_EQ(R.firstValue, 0x55667788u);
  EXPECT_EQ(R.firstArg, reinterpret_cast<uint64_t>(&Buffer));
  EXPECT_EQ(R.count.loadRelaxed(), 2u);
  EXPECT_EQ(gEJitDsanState.slots[Slot].activeSites.loadRelaxed(), 1u);

  // An unpublishable site id is ignored (stale stub in a recycled slot).
  __ejit_dsan_mismatch(Site + 1, &Buffer, 1u);
  EXPECT_EQ(gEJitDsanState.sticky[Site + 1].recorded.loadRelaxed(), 0u);
}

TEST(EJitDsan, MismatchHookDriftProtocolObservesAndFreezes) {
  resetDsanBlob();
  const uint32_t Slot = ejitDsanClaimSlot("probe");
  const uint32_t Site = ejitDsanPublishSite(Slot, "probe", "cell",
                                            kEJitDsanKindDrift,
                                            /*tier=*/0, /*argNo=*/1,
                                            /*width=*/32, /*align=*/4,
                                            kBoundFieldOffset, kBoundExpected);
  ASSERT_NE(Site, kEJitDsanNoSite);
  const EJitDsanSticky &R = gEJitDsanState.sticky[Site];
  uint32_t Buffer = 0;

  // A same-value observation counts a sample only; the publish-seeded
  // baseline prevents a pseudo-change on the first observation.
  __ejit_dsan_mismatch(Site, &Buffer, kBoundExpected);
  EXPECT_EQ(R.samples.loadRelaxed(), 1u);
  EXPECT_EQ(R.driftChanges.loadRelaxed(), 0u);
  EXPECT_EQ(R.lastSeen.loadRelaxed(), kBoundExpected);
  EXPECT_EQ(R.recorded.loadRelaxed(), 0u);

  // A changed value transfers lastSeen, counts one change, and freezes
  // the first change with the diverging call's pointer.
  __ejit_dsan_mismatch(Site, &Buffer, 0x12345678u);
  EXPECT_EQ(R.samples.loadRelaxed(), 2u);
  EXPECT_EQ(R.driftChanges.loadRelaxed(), 1u);
  EXPECT_EQ(R.lastSeen.loadRelaxed(), 0x12345678u);
  EXPECT_EQ(R.recorded.loadRelaxed(), 2u);
  EXPECT_EQ(R.firstValue, 0x12345678u);
  EXPECT_EQ(R.firstArg, reinterpret_cast<uint64_t>(&Buffer));

  // Later changes keep counting; the frozen record stays.
  __ejit_dsan_mismatch(Site, &Buffer, 0x9u);
  EXPECT_EQ(R.driftChanges.loadRelaxed(), 2u);
  EXPECT_EQ(R.lastSeen.loadRelaxed(), 0x9u);
  EXPECT_EQ(R.firstValue, 0x12345678u);

  // Re-observing the current value samples without counting a change.
  __ejit_dsan_mismatch(Site, &Buffer, 0x9u);
  EXPECT_EQ(R.samples.loadRelaxed(), 4u);
  EXPECT_EQ(R.driftChanges.loadRelaxed(), 2u);
}

TEST(EJitDsan, BudgetExhaustedCompileCountsItsDroppedFolds) {
  // The exact-exhaustion case: the site table filled up before this
  // compile. The watermark pre-check drops the whole capture BEFORE
  // ejitDsanPublishSite can count it, so the emitter itself must count
  // the wholesale drop — otherwise entry_sites_dropped stays 0 and the
  // FULL marker never lights despite a fully un-instrumented function.
  resetDsanBlob();
  auto C = std::make_unique<LLVMContext>();
  auto M = makeBoundFoldModule(*C);
  ASSERT_TRUE(M);
  uint64_t Object[1] = {uint64_t(kBoundExpected) << 32};
  PeriodArrayRegistry Registry;
  SpecializationContext Ctx;
  Ctx.fnName = "probe";
  Ctx.dimensions.push_back({"cell", 1});
  Ctx.boundPointers.push_back({reinterpret_cast<const uint8_t *>(Object),
                                /*size=*/8, /*argIndex=*/1, /*instance=*/1});
  Ctx.dsanMode = true;
  EJitDsanCapture Capture;
  Ctx.dsanCapture = &Capture;

  gEJitDsanState.siteCounter.storeRelaxed(EJIT_DSAN_MAX_SITES);
  EJitOptimizer(Registry).runPipeline(*M, Ctx);
  ASSERT_FALSE(verifyModule(*M, &errs()));

  EXPECT_EQ(gEJitDsanState.slotsUsed.loadRelaxed(), 0u); // no slot parked
  EXPECT_GT(gEJitDsanState.sitesDropped.loadRelaxed(), 0u);
  EXPECT_EQ(gEJitDsanState.slotsDropped.loadRelaxed(), 0u);
  // No stub was emitted: no gate call site exists.
  EXPECT_EQ(countCallsTo(*M, "__ejit_dsan_gate"), 0u);
}

TEST(EJitDsan, DumpNowRejectsAReentrantReport) {
  // A second synchronous report while the first is still printing (the
  // reentry happens at a yield point inside the first print) must fail
  // without printing — and with the boolean now propagating through the
  // pool callback, that failure reaches ejit_dsan_dump as
  // EJIT_ERR_NOT_ACTIVE instead of a false OK.
  resetDsanBlob();
  auto C = std::make_unique<LLVMContext>();
  auto M = makeBoundFoldModule(*C);
  ASSERT_TRUE(M);
  uint64_t Object[1] = {uint64_t(kBoundExpected) << 32};
  PeriodArrayRegistry Registry;
  SpecializationContext Ctx;
  Ctx.fnName = "probe";
  Ctx.dimensions.push_back({"cell", 1});
  Ctx.boundPointers.push_back({reinterpret_cast<const uint8_t *>(Object),
                                /*size=*/8, /*argIndex=*/1, /*instance=*/1});
  Ctx.dsanMode = true;
  EJitDsanCapture Capture;
  Ctx.dsanCapture = &Capture;
  EJitOptimizer(Registry).runPipeline(*M, Ctx);

  EJitCompileRequest Req{};
  Req.funcIndex = 1;
  Req.generation = 1;
  Req.numDims = 1;
  Req.dims[0] = {0, 1};
  Req.versions[0] = 1;
  EJitSharedTaskPool Pool;
  EJitDsan Verifier;
  Verifier.onCompiled(Req, 0, std::move(Capture));
  static EJitDsan *ReentryTarget;
  static const EJitSharedTaskPool *ReentryPool;
  static bool InnerResult;
  static unsigned Reentered;
  ReentryTarget = &Verifier;
  ReentryPool = &Pool;
  InnerResult = true;
  Reentered = 0;
  EJitDsan::VerifyYieldFn ReenteringYield = [](void *, uint32_t) {
    if (Reentered++)
      return;
    InnerResult = ReentryTarget->dumpNow(*ReentryPool);
  };
  EXPECT_TRUE(Verifier.dumpNow(Pool, ReenteringYield));
  EXPECT_EQ(Reentered, 1u);
  EXPECT_FALSE(InnerResult); // the nested report was rejected
}

TEST(EJitDsan, EmitsDriftObservationStubForBoundField) {
  for (bool Enabled : {false, true}) {
    SCOPED_TRACE(Enabled);
    resetDsanBlob();
    auto C = std::make_unique<LLVMContext>();
    auto M = makeBoundFoldModule(*C);
    ASSERT_TRUE(M);
    uint64_t Object[1] = {uint64_t(kBoundExpected) << 32};
    PeriodArrayRegistry Registry;
    SpecializationContext Ctx;
    Ctx.fnName = "probe";
    Ctx.dimensions.push_back({"cell", 1});
    Ctx.boundPointers.push_back({reinterpret_cast<const uint8_t *>(Object),
                                  /*size=*/8, /*argIndex=*/1, /*instance=*/1});
    Ctx.dsanMode = Enabled;
    EJitDsanCapture Capture;
    Ctx.dsanCapture = &Capture;

    EJitOptimizer(Registry).runPipeline(*M, Ctx);
    ASSERT_FALSE(verifyModule(*M, &errs()));

    ReturnInst *Ret = nullptr;
    for (Instruction &I : instructions(M->getFunction("probe")))
      if (auto *R = dyn_cast<ReturnInst>(&I))
        Ret = R;

    if (!Enabled) {
      // Mode off: the annotation folds as always — the entry returns the
      // baked constant — and no stub or site exists.
      auto *Baked = dyn_cast_or_null<ConstantInt>(Ret->getReturnValue());
      ASSERT_NE(Baked, nullptr);
      EXPECT_EQ(Baked->getZExtValue(), kBoundExpected);
      ASSERT_EQ(Capture.entryFolds.size(), 1u);
      const auto &EF = Capture.entryFolds.front();
      EXPECT_EQ(EF.folded, true);
      EXPECT_EQ(countCallsTo(*M, "__ejit_dsan_gate"), 0u);
      EXPECT_EQ(countCallsTo(*M, "__ejit_dsan_mismatch"), 0u);
      EXPECT_EQ(EF.siteId, kEJitDsanNoSite);
      EXPECT_EQ(gEJitDsanState.siteCounter.loadRelaxed(), 0u);
      continue;
    }

    // Mode on: the version is annotation-blind — the load SURVIVES, the
    // entry returns the REAL loaded value, and the stub observes the field
    // through the current argument instead of comparing a baked constant.
    auto *Live = dyn_cast_or_null<LoadInst>(Ret->getReturnValue());
    ASSERT_NE(Live, nullptr);
    ASSERT_EQ(Capture.entryFolds.size(), 1u);
    const auto &EF = Capture.entryFolds.front();
    EXPECT_EQ(EF.folded, false);
    EXPECT_EQ(EF.argNo, 1u);
    EXPECT_EQ(EF.byteOffset, kBoundFieldOffset);
    EXPECT_EQ(EF.expected, kBoundExpected); // The observed baseline.
    EXPECT_EQ(EF.width, 32u);
    EXPECT_EQ(countCallsTo(*M, "__ejit_dsan_gate"), 1u);
    EXPECT_EQ(countCallsTo(*M, "__ejit_dsan_mismatch"), 1u);
    ASSERT_NE(EF.siteId, kEJitDsanNoSite);
    ASSERT_LT(EF.siteId, EJIT_DSAN_MAX_SITES);
    const EJitDsanSite &S = gEJitDsanState.sites[EF.siteId];
    EXPECT_EQ(S.published.loadRelaxed(), 1u);
    // Slim sites join through the slot table.
    ASSERT_LT(S.slot, EJIT_DSAN_MAX_SLOTS);
    EXPECT_STREQ(gEJitDsanState.slots[S.slot].name, "probe");
    EXPECT_STREQ(gEJitDsanState.slots[S.slot].periods[S.periodId], "cell");
    EXPECT_EQ(S.kind, kEJitDsanKindDrift);
    EXPECT_EQ(S.argNo, 1u);
    EXPECT_EQ(S.byteOffset, kBoundFieldOffset);
    EXPECT_EQ(S.expected, kBoundExpected);
    EXPECT_EQ(S.width, 32u);
    EXPECT_EQ(S.slot, 0u);
    EXPECT_EQ(gEJitDsanState.slots[0].activeSites.loadRelaxed(), 1u);
    EXPECT_EQ(gEJitDsanState.slots[0].boundCount.loadRelaxed(), 1u);
    // Publish seeded the drift baseline so the first observation cannot
    // report a pseudo-change.
    EXPECT_EQ(gEJitDsanState.sticky[EF.siteId].lastSeen.loadRelaxed(),
              kBoundExpected);
    bool SawCheck = false;
    for (Instruction &I : instructions(M->getFunction("probe")))
      if (auto *Cmp = dyn_cast<ICmpInst>(&I))
        if (Cmp->getPredicate() == ICmpInst::ICMP_EQ)
          if (auto *K = dyn_cast<ConstantInt>(Cmp->getOperand(1)))
            if (K->getZExtValue() == kBoundExpected)
              SawCheck = true;
    EXPECT_FALSE(SawCheck); // Observation only: nothing is compared.
  }
}

TEST(EJitDsan, UnrolledLoopBoundSurvivorsGetDriftStubs) {
  // Same bound machinery as EJitPointerPeriod's loop-unroll fixture. The
  // loop carries llvm.loop.unroll.full: the PHI induction variable is gone
  // and each unrolled copy has a CONSTANT offset. DSAN mode keeps the four
  // annotated loads real (annotation-blind version); the drift walk
  // captures each as an observation site with its own offset and observed
  // baseline behind ONE gate call at the function entry.
  resetDsanBlob();
  LLVMContext C;
  SMDiagnostic Err;
  auto M = parseAssemblyString(R"(
    declare void @observe(i8, i16)
    define void @probe(i8 %cell, i16 %slot, ptr %cfg) !ejit.metadata !0 {
    entry:
      br label %loop
    loop:
      %i = phi i64 [0, %entry], [%next, %loop]
      %p = getelementptr inbounds i8, ptr %cfg, i64 %i
      %v = load i8, ptr %p, !ejit.period_const !7
      call void @observe(i8 %v, i16 %slot)
      %next = add nuw nsw i64 %i, 1
      %more = icmp ult i64 %next, 4
      br i1 %more, label %loop, label %exit, !llvm.loop !8
    exit:
      ret void
    }
    !0 = !{!1, !2, !3}
    !1 = !{!"ejit_entry"}
    !2 = !{!"ejit_dim", !"cell", i32 0}
    !3 = !{!"ejit_bound_ptr", !"cell", i32 2, i64 4, !4, !5, !6, !10}
    !4 = !{i64 0, i64 1}
    !5 = !{i64 1, i64 1}
    !6 = !{i64 2, i64 1}
    !7 = !{}
    !8 = distinct !{!8, !9}
    !9 = !{!"llvm.loop.unroll.full"}
    !10 = !{i64 3, i64 1}
  )",
                               Err, C);
  ASSERT_TRUE(M);
  const uint8_t Data[] = {7, 9, 11, 13};
  PeriodArrayRegistry Registry;
  SpecializationContext Ctx;
  Ctx.fnName = "probe";
  Ctx.dimensions.push_back({"cell", 1});
  Ctx.boundPointers.push_back({Data, sizeof(Data), /*argIndex=*/2,
                                /*instance=*/1});
  Ctx.dsanMode = true;
  EJitDsanCapture Capture;
  Ctx.dsanCapture = &Capture;

  EJitOptimizer(Registry).runPipeline(*M, Ctx);
  ASSERT_FALSE(verifyModule(*M, &errs()));
  ASSERT_EQ(Capture.entryFolds.size(), 4u);
  // One gate call for the whole entry; one observation (and one hook call)
  // per unrolled survivor.
  EXPECT_EQ(countCallsTo(*M, "__ejit_dsan_gate"), 1u);
  EXPECT_EQ(countCallsTo(*M, "__ejit_dsan_mismatch"), 4u);
  std::set<uint64_t> Offsets, Expecteds;
  for (const auto &EF : Capture.entryFolds) {
    EXPECT_EQ(EF.folded, false);
    EXPECT_EQ(EF.argNo, 2u);
    EXPECT_EQ(EF.width, 8u);
    EXPECT_NE(EF.siteId, kEJitDsanNoSite);
    EXPECT_EQ(gEJitDsanState.sites[EF.siteId].kind, kEJitDsanKindDrift);
    Offsets.insert(EF.byteOffset);
    Expecteds.insert(EF.expected);
  }
  EXPECT_EQ(Offsets, (std::set<uint64_t>{0, 1, 2, 3}));
  EXPECT_EQ(Expecteds, (std::set<uint64_t>{7, 9, 11, 13}));
  EXPECT_EQ(gEJitDsanState.slots[0].activeSites.loadRelaxed(), 4u);
  // All four folds share one bound argument: one scan case.
  EXPECT_EQ(gEJitDsanState.slots[0].boundCount.loadRelaxed(), 1u);
}

TEST(EJitDsan, DsanModeBoundProbeReturnsRealValueAndRecordsDrift) {
  // The business-immunity contract, end to end: the DSAN-mode version is
  // annotation-blind, so a divergent family member returns the REAL field
  // value (never a baked constant), and the stub's scan records the
  // annotation-breaking transfer as drift evidence.
  resetDsanBlob();
  EJitCoreId::setCurrentForTest(0);
  auto C = std::make_unique<LLVMContext>();
  auto M = makeBoundFoldModule(*C);
  ASSERT_TRUE(M);
  // The snapshot the compile observed (field at +4 = expected value).
  uint64_t Good[1] = {uint64_t(kBoundExpected) << 32};
  // A divergent family member: same field offset, different value. The
  // field is the u32 at offset 4, so 0x77abcdef occupies bytes 4..7.
  uint64_t Bad[1] = {0x77abcdef00000000ULL};

  PeriodArrayRegistry Registry;
  SpecializationContext Ctx;
  Ctx.fnName = "probe";
  Ctx.dimensions.push_back({"cell", 1});
  Ctx.boundPointers.push_back({reinterpret_cast<const uint8_t *>(Good),
                               /*size=*/8, /*argIndex=*/1, /*instance=*/1});
  Ctx.dsanMode = true;
  EJitDsanCapture Capture;
  Ctx.dsanCapture = &Capture;
  EJitOptimizer(Registry).runPipeline(*M, Ctx);
  ASSERT_FALSE(verifyModule(*M, &errs()));
  ASSERT_EQ(Capture.entryFolds.size(), 1u);
  ASSERT_EQ(Capture.entryFolds.front().folded, false);
  const uint32_t Site = Capture.entryFolds.front().siteId;
  ASSERT_NE(Site, kEJitDsanNoSite);

  // Execute the specialized function for real: resolve the two hooks as
  // absolute symbols in the LLJIT dylib (the same link shape the EJIT
  // engine produces on the board).
  auto J = cantFail(orc::LLJITBuilder().create());
  orc::SymbolMap Syms;
  Syms[J->mangleAndIntern("__ejit_dsan_gate")] = orc::ExecutorSymbolDef(
      orc::ExecutorAddr::fromPtr(&__ejit_dsan_gate), JITSymbolFlags::Exported);
  Syms[J->mangleAndIntern("__ejit_dsan_mismatch")] =
      orc::ExecutorSymbolDef(orc::ExecutorAddr::fromPtr(&__ejit_dsan_mismatch),
                             JITSymbolFlags::Exported);
  cantFail(J->getMainJITDylib().define(orc::absoluteSymbols(std::move(Syms))));
  cantFail(J->addIRModule(
      orc::ThreadSafeModule(std::move(M), std::move(C))));
  auto Sym = cantFail(J->lookup("probe"));
  auto *Probe =
      jitTargetAddressToFunction<int32_t (*)(uint8_t, void *)>(Sym.getValue());

  // First call: fresh core arms this function's slot and scans. The entry
  // returns the REAL divergent value — annotation errors cannot corrupt
  // the business computation — and the hook records the transfer against
  // the compile-time baseline.
  EXPECT_EQ(Probe(1, Bad), 0x77abcdef);
  const EJitDsanSticky &R = gEJitDsanState.sticky[Site];
  EXPECT_EQ(R.recorded.loadRelaxed(), 2u);
  EXPECT_EQ(R.firstValue, 0x77abcdefu);
  // LE host: the stub's typed load of the field at +4 of the divergent
  // buffer sees the u32 formed by bytes 4..7.
  EXPECT_EQ(R.firstArg, reinterpret_cast<uint64_t>(Bad));
  EXPECT_EQ(R.samples.loadRelaxed(), 1u);
  EXPECT_EQ(R.driftChanges.loadRelaxed(), 1u);
  EXPECT_EQ(R.lastSeen.loadRelaxed(), 0x77abcdefu);
  // The skip cadence: the next EJIT_DSAN_SCAN_INTERVAL calls are skipped
  // and the consistent member's next scan observes the baseline again — a
  // second transfer back (lastSeen returns to the compile-time value).
  for (unsigned K = 0; K <= EJIT_DSAN_SCAN_INTERVAL; ++K)
    EXPECT_EQ(Probe(1, Good), static_cast<int32_t>(kBoundExpected));
  EXPECT_EQ(R.samples.loadRelaxed(), 2u);
  EXPECT_EQ(R.driftChanges.loadRelaxed(), 2u);
  EXPECT_EQ(R.lastSeen.loadRelaxed(), kBoundExpected);
  EXPECT_EQ(gEJitDsanHostCells[0].checks, 2u);
  EJitCoreId::resetForTest();
}

TEST(EJitDsan, DsanModeGlobalFieldFollowsRealValueAndReportsDrift) {
  // The global-field half of business immunity: the DSAN-mode version keeps
  // the annotated GV load real, so the business value follows the live data
  // (an annotation error cannot bake a stale constant), and the worker's
  // full-scope scan reports the transfer as drift evidence.
  resetDsanBlob();
  uint32_t Data[2][10];
  for (unsigned I = 0; I < 10; ++I) {
    Data[0][I] = 7;
    Data[1][I] = 11;
  }
  PeriodArrayRegistry Registry;
  Registry.registerArray("cell", "cfg", Data, 2);
  auto C = std::make_unique<LLVMContext>();
  SMDiagnostic Err;
  auto M = parseAssemblyString(R"(
    @cfg = external global [2 x [10 x i32]], !ejit.metadata !0
    define i32 @probe(i8 %cell) !ejit.metadata !3 {
    entry:
      %p = getelementptr inbounds [2 x [10 x i32]], ptr @cfg, i64 0, i64 1, i64 0
      %v = load i32, ptr %p, align 4, !ejit.period_const !7
      ret i32 %v
    }
    !0 = !{!1, !2}
    !1 = !{!"ejit_group_indexed", !"cell", i64 2}
    !2 = !{!"ejit_period_const_field", i64 0}
    !3 = distinct !{!4, !5}
    !4 = !{!"ejit_entry"}
    !5 = !{!"ejit_dim", !"cell", i32 0}
    !7 = !{}
  )",
                               Err, *C);
  ASSERT_TRUE(M);
  SpecializationContext Ctx;
  Ctx.fnName = "probe";
  Ctx.dimensions.push_back({"cell", 1});
  Ctx.dsanMode = true;
  EJitDsanCapture Capture;
  Ctx.dsanCapture = &Capture;
  EJitOptimizer(Registry).runPipeline(*M, Ctx);
  ASSERT_FALSE(verifyModule(*M, &errs()));
  // The annotated load SURVIVED the pipeline (no stub: no bound argument),
  // and the drift walk reports it fold-suppressed while the GV enumeration
  // keeps the field itself watched.
  ReturnInst *Ret = nullptr;
  for (Instruction &I : instructions(M->getFunction("probe")))
    if (auto *R = dyn_cast<ReturnInst>(&I))
      Ret = R;
  ASSERT_NE(Ret, nullptr);
  EXPECT_NE(dyn_cast_or_null<LoadInst>(Ret->getReturnValue()), nullptr);
  EXPECT_EQ(Capture.entryFolds.size(), 0u);
  EXPECT_EQ(Capture.driftUncovered, 1u);
  ASSERT_EQ(Capture.annotatedFields.size(), 1u);
  ASSERT_EQ(Capture.annotatedFields.front().base,
            reinterpret_cast<uintptr_t>(Data));

  // Execute the specialized function for real: the annotated FIELD load
  // stayed real, so the returned value follows the live data. (The fixture
  // hard-codes the instance index — the dim-substitution-adjacent-to-
  // suppression interaction is not exercised here.) Resolve the registered
  // array as the module's external @cfg so the JIT'd load reads the very
  // memory the verifier watches.
  auto J = cantFail(orc::LLJITBuilder().create());
  orc::SymbolMap Syms;
  Syms[J->mangleAndIntern("cfg")] = orc::ExecutorSymbolDef(
      orc::ExecutorAddr::fromPtr(&Data), JITSymbolFlags::Exported);
  cantFail(J->getMainJITDylib().define(orc::absoluteSymbols(std::move(Syms))));
  cantFail(J->addIRModule(
      orc::ThreadSafeModule(std::move(M), std::move(C))));
  auto Sym = cantFail(J->lookup("probe"));
  auto *Probe =
      jitTargetAddressToFunction<int32_t (*)(uint8_t)>(Sym.getValue());
  EXPECT_EQ(Probe(0), 11);
  __atomic_store_n(&Data[1][0], 9u, __ATOMIC_RELEASE);
  EXPECT_EQ(Probe(0), 9);

  // The worker's full-scope scan reports the transfer as drift evidence.
  EJitCompileRequest Req{};
  Req.funcIndex = 44;
  Req.generation = 1;
  Req.numDims = 1;
  Req.dims[0] = {0, 1};
  Req.versions[0] = 1;
  EJitSharedTaskPool Pool;
  EJitDsan Verifier;
  Verifier.onCompiled(Req, reinterpret_cast<uintptr_t>(&codeMarker),
                      std::move(Capture));
  auto Level = ejit_get_log_level();
  ejit_set_log_level(EJIT_LOG_INFO);
  auto Dump = [&] {
    testing::internal::CaptureStdout();
    EXPECT_TRUE(Verifier.dumpNow(Pool));
    return testing::internal::GetCapturedStdout();
  };
  // Baseline: both instances directly watched (nothing is folded-covered in
  // DSAN mode), nothing changed yet.
  auto First = Dump();
  EXPECT_EQ(First.find("src=metadata kind=drift"), std::string::npos);
  EXPECT_NE(First.find("fullscope_sites=2/4096"), std::string::npos);
  EXPECT_NE(First.find("fullscope_folded=0"), std::string::npos);
  EXPECT_NE(First.find("fullscope_changed=0"), std::string::npos);
  // The transfer on the served instance reports a DRIFT row.
  __atomic_store_n(&Data[1][0], 13u, __ATOMIC_RELEASE);
  auto Drifted = Dump();
  EXPECT_NE(Drifted.find("instance=1/2 src=metadata"), std::string::npos);
  EXPECT_NE(Drifted.find("kind=drift"), std::string::npos);
  EXPECT_NE(Drifted.find("initial=0x9 last=0xd"), std::string::npos);
  ejit_set_log_level(Level);
}

TEST(EJitDsan, DumpReportsEntryRowsAndStats) {
  resetDsanBlob();
  const uint32_t Slot = ejitDsanClaimSlot("probe");
  const uint32_t Site = ejitDsanPublishSite(Slot, "probe", "cell",
                                            kEJitDsanKindFolded,
                                            /*tier=*/0, /*argNo=*/1,
                                            /*width=*/32, /*align=*/4,
                                            kBoundFieldOffset, kBoundExpected);
  ASSERT_NE(Site, kEJitDsanNoSite);
  ejitDsanSetSlotBound(Slot, 1);
  EJitCoreId::setCurrentForTest(0);
  EXPECT_EQ(__ejit_dsan_gate(Slot), 0); // Serve one check on this core.
  EJitCoreId::resetForTest();
  uint32_t Buffer = 0xdeadbeefu;
  __ejit_dsan_mismatch(Site, &Buffer, 0xdeadbeefu);

  // The dump is driven directly (no pool needed with no probe watches).
  EJitSharedTaskPool Pool;
  EJitDsan Verifier;
  auto Level = ejit_get_log_level();
  ejit_set_log_level(EJIT_LOG_INFO);
  testing::internal::CaptureStdout();
  EXPECT_TRUE(Verifier.dumpNow(Pool));
  const std::string Out = testing::internal::GetCapturedStdout();
  ejit_set_log_level(Level);

  EXPECT_NE(Out.find("kind=entry"), std::string::npos);
  EXPECT_NE(Out.find("object=bound@0x"), std::string::npos);
  EXPECT_NE(Out.find("src=bound1"), std::string::npos);
  EXPECT_NE(Out.find("fn=probe"), std::string::npos);
  EXPECT_NE(Out.find("expected=0x11223344"), std::string::npos);
  EXPECT_NE(Out.find("first=0xdeadbeef"), std::string::npos);
  EXPECT_NE(Out.find("entry_checks=1"), std::string::npos);
  EXPECT_NE(Out.find("entry_folded_sites=1"), std::string::npos);
}

TEST(EJitDsan, SkipsEntryFoldsOwnedByOtherEntries) {
  // The drift walk runs over every defined function of the module, and a
  // record reached through a second ejit_entry's bound FORMAL belongs to
  // THAT function's argument list, not to the specialized entry's. The
  // emitter must not index the specialized function's arguments with it:
  // pin the regression where this shape crashed the worker compile
  // (review P1: a second entry's bound record used to be emitted into
  // the specialized entry, indexing its argument list out of range).
  resetDsanBlob();
  LLVMContext C;
  SMDiagnostic Err;
  auto M = parseAssemblyString(R"(
    declare void @observe(i32)
    define i32 @probe(i8 %cell, ptr %cfg) !ejit.metadata !0 {
    entry:
      %r = call i32 @helper(i8 %cell, ptr %cfg)
      ret i32 %r
    }
    define i32 @helper(i8 %cell, ptr %h) !ejit.metadata !5 {
    entry:
      %p = getelementptr inbounds i8, ptr %h, i64 4
      %v = load i32, ptr %p, !ejit.period_const !7
      ret i32 %v
    }
    !0 = !{!1, !2, !8}
    !1 = !{!"ejit_entry"}
    !2 = !{!"ejit_dim", !"cell", i32 0}
    !5 = !{!6, !2, !10}
    !6 = !{!"ejit_entry"}
    !7 = !{}
    !8 = !{!"ejit_bound_ptr", !"cell", i32 1, i64 8, !9}
    !9 = !{i64 4, i64 4}
    !10 = !{!"ejit_bound_ptr", !"cell", i32 1, i64 8, !9}
  )",
                               Err, C);
  ASSERT_TRUE(M);
  uint64_t Object[1] = {uint64_t(kBoundExpected) << 32};
  PeriodArrayRegistry Registry;
  SpecializationContext Ctx;
  Ctx.fnName = "probe"; // The specialized entry: helper is NOT it.
  Ctx.dimensions.push_back({"cell", 1});
  Ctx.boundPointers.push_back({reinterpret_cast<const uint8_t *>(Object),
                                /*size=*/8, /*argIndex=*/1, /*instance=*/1});
  Ctx.dsanMode = true;
  EJitDsanCapture Capture;
  Ctx.dsanCapture = &Capture;

  EJitOptimizer(Registry).runPipeline(*M, Ctx);
  ASSERT_FALSE(verifyModule(*M, &errs()));
  // Helper's surviving annotated load IS captured by the drift walk (with
  // its own function name and argument index, baseline observed from the
  // shared view), and NOTHING is emitted into probe: no site, no stub.
  // (Before the fix this crashed inside the emitter with F->getArg(2) on
  // probe's two-argument list.)
  ASSERT_EQ(Capture.entryFolds.size(), 1u);
  const auto &EF = Capture.entryFolds.front();
  EXPECT_EQ(EF.function, "helper");
  EXPECT_EQ(EF.argNo, 1u);
  EXPECT_EQ(EF.folded, false);
  EXPECT_EQ(EF.siteId, kEJitDsanNoSite);
  EXPECT_EQ(countCallsTo(*M, "__ejit_dsan_gate"), 0u);
  EXPECT_EQ(countCallsTo(*M, "__ejit_dsan_mismatch"), 0u);
  EXPECT_EQ(gEJitDsanState.siteCounter.loadRelaxed(), 0u);
}

TEST(EJitDsan, DriftWalkCapturesUnfoldedBoundLoadAsDriftSite) {
  // An atomic period_const load through a bound_ptr argument never folds
  // (atomics are excluded from substitution), so it survives to the final
  // module — the unfolded group the drift walk exists to watch. The walk
  // records a folded=false entry with the value the compile saw, and the
  // IR is untouched.
  resetDsanBlob();
  auto C = std::make_unique<LLVMContext>();
  SMDiagnostic Err;
  auto M = parseAssemblyString(R"(
    declare void @observe(i32)
    define i32 @probe(i8 %cell, ptr %cfg) !ejit.metadata !0 {
    entry:
      %p = getelementptr inbounds i8, ptr %cfg, i64 4
      %v = load atomic i32, ptr %p acquire, align 4, !ejit.period_const !7
      ret i32 %v
    }
    !0 = !{!1, !2, !3}
    !1 = !{!"ejit_entry"}
    !2 = !{!"ejit_dim", !"cell", i32 0}
    !3 = !{!"ejit_bound_ptr", !"cell", i32 1, i64 8, !4}
    !4 = !{i64 4, i64 4}
    !7 = !{}
  )",
                               Err, *C);
  ASSERT_TRUE(M);
  uint64_t Object[1] = {0xCAFEBABE00000000ULL};
  PeriodArrayRegistry Registry;
  SpecializationContext Ctx;
  Ctx.fnName = "probe";
  Ctx.dimensions.push_back({"cell", 1});
  Ctx.boundPointers.push_back({reinterpret_cast<const uint8_t *>(Object),
                                /*size=*/8, /*argIndex=*/1, /*instance=*/1});
  EJitDsanCapture Capture;
  Ctx.dsanCapture = &Capture;

  EJitOptimizer(Registry).runPipeline(*M, Ctx);
  ASSERT_FALSE(verifyModule(*M, &errs()));
  bool SawAtomic = false;
  for (Instruction &I : instructions(M->getFunction("probe")))
    if (auto *LI = dyn_cast<LoadInst>(&I))
      SawAtomic |= LI->isAtomic();
  EXPECT_TRUE(SawAtomic);
  EXPECT_EQ(gEJitDsanState.siteCounter.loadRelaxed(), 0u);
  EXPECT_EQ(Capture.driftUncovered, 0u);
  ASSERT_EQ(Capture.entryFolds.size(), 1u);
  const auto &EF = Capture.entryFolds.front();
  EXPECT_FALSE(EF.folded);
  EXPECT_EQ(EF.function, "probe");
  EXPECT_EQ(EF.period, "cell");
  EXPECT_EQ(EF.argNo, 1u);
  EXPECT_EQ(EF.byteOffset, 4u);
  EXPECT_EQ(EF.width, 32u);
  // Baseline = the observed value at specialization time (LE host: the u32
  // at bytes 4..7 of the buffer).
  EXPECT_EQ(EF.expected, 0xCAFEBABEu);
  EXPECT_EQ(EF.siteId, kEJitDsanNoSite);
}

TEST(EJitDsan, DriftWalkRecognizesAtomicReadsWithoutMarker) {
  // The shape real Clang emits for an atomic read of an annotated bound
  // field: an atomic load with NO marker (atomics bypass the load
  // decoration). The walk recognizes it through the bound metadata's field
  // ranges and records the drift site.
  resetDsanBlob();
  auto C = std::make_unique<LLVMContext>();
  SMDiagnostic Err;
  auto M = parseAssemblyString(R"(
    declare void @observe(i32)
    define i32 @probe(i8 %cell, ptr %cfg) !ejit.metadata !0 {
    entry:
      %p = getelementptr inbounds i8, ptr %cfg, i64 4
      %v = load atomic i32, ptr %p acquire, align 4
      %q = getelementptr inbounds i8, ptr %cfg, i64 8
      %u = load i32, ptr %q, align 4
      %r = add i32 %v, %u
      ret i32 %r
    }
    !0 = !{!1, !2, !3}
    !1 = !{!"ejit_entry"}
    !2 = !{!"ejit_dim", !"cell", i32 0}
    !3 = !{!"ejit_bound_ptr", !"cell", i32 1, i64 16, !4}
    !4 = !{i64 4, i64 4}
    !7 = !{}
  )",
                               Err, *C);
  ASSERT_TRUE(M);
  uint64_t Object[2] = {0xCAFEBABE00000000ULL, 0x5566778855667788ULL};
  PeriodArrayRegistry Registry;
  SpecializationContext Ctx;
  Ctx.fnName = "probe";
  Ctx.dimensions.push_back({"cell", 1});
  Ctx.boundPointers.push_back({reinterpret_cast<const uint8_t *>(Object),
                                /*size=*/16, /*argIndex=*/1, /*instance=*/1});
  EJitDsanCapture Capture;
  Ctx.dsanCapture = &Capture;

  EJitOptimizer(Registry).runPipeline(*M, Ctx);
  ASSERT_FALSE(verifyModule(*M, &errs()));
  EXPECT_EQ(Capture.driftUncovered, 0u);
  // Only the annotated atomic read at +4 records a site: the plain load at
  // +8 sits in no listed field and stays invisible.
  ASSERT_EQ(Capture.entryFolds.size(), 1u);
  const auto &EF = Capture.entryFolds.front();
  EXPECT_FALSE(EF.folded);
  EXPECT_TRUE(EF.atomic);
  EXPECT_EQ(EF.argNo, 1u);
  EXPECT_EQ(EF.byteOffset, 4u);
  EXPECT_EQ(EF.expected, 0xCAFEBABEu);
  EXPECT_EQ(gEJitDsanState.siteCounter.loadRelaxed(), 0u);
}

TEST(EJitDsan, DriftWalkEnumeratesAnnotatedFields) {
  // The full-scope watch set is metadata driven: every annotated field of
  // every registered object is enumerated whether or not any load of it
  // survived. Here the probe's only load folds, and the field still shows
  // up for the boot-lifetime probe table.
  resetDsanBlob();
  uint32_t Data[2][10];
  for (unsigned I = 0; I < 10; ++I) {
    Data[0][I] = 7;
    Data[1][I] = 11;
  }
  PeriodArrayRegistry Registry;
  Registry.registerArray("cell", "cfg", Data, 2);
  auto C = std::make_unique<LLVMContext>();
  auto M = makeProbe(*C, /*Local=*/false, /*Mod=*/5);
  ASSERT_TRUE(M);
  SpecializationContext Ctx;
  Ctx.fnName = "probe";
  Ctx.dimensions.push_back({"cell", 1});
  EJitDsanCapture Capture;
  Ctx.dsanCapture = &Capture;

  EJitOptimizer(Registry).runPipeline(*M, Ctx);
  ASSERT_FALSE(verifyModule(*M, &errs()));
  ASSERT_EQ(Capture.annotatedFields.size(), 1u);
  const auto &AF = Capture.annotatedFields.front();
  EXPECT_EQ(AF.object, "cfg");
  EXPECT_EQ(AF.period, "cell");
  EXPECT_EQ(AF.offset, 0u);
  EXPECT_EQ(AF.instanceCount, 2u);
  EXPECT_EQ(AF.width, 32u);
  EXPECT_TRUE(AF.littleEndian);
}

TEST(EJitDsan, DriftWalkDerivesNestedStructFieldWidths) {
  // Nested struct members: the frontend expands inner arrays so the
  // metadata carries absolute element-relative offsets; the width
  // derivation must descend array levels (stride modulo) and struct
  // members (exact member start) to the innermost scalar. A mid-member
  // offset resolves to no scalar and is skipped with a reason.
  resetDsanBlob();
  struct Inner { uint32_t value; };
  struct Outer { Inner in[3]; uint32_t pad; };
  Outer Data[2] = {};
  PeriodArrayRegistry Registry;
  Registry.registerArray("cell", "nested", Data, 2);
  LLVMContext C;
  SMDiagnostic Err;
  auto M = parseAssemblyString(R"(
    target datalayout = "e-p:64:64-i64:64-n8:16:32:64-S128"
    %struct.Inner = type { i32 }
    %struct.Outer = type { [3 x %struct.Inner], i32 }
    @nested = external global [2 x %struct.Outer], !ejit.metadata !0
    define i32 @probe(i8 %cell) !ejit.metadata !5 {
    entry:
      ret i32 0
    }
    !0 = !{!1, !2, !3, !4, !8}
    !1 = !{!"ejit_group_indexed", !"cell", i64 2}
    !2 = !{!"ejit_period_const_field", i64 0}
    !3 = !{!"ejit_period_const_field", i64 4}
    !4 = !{!"ejit_period_const_field", i64 8}
    !8 = !{!"ejit_period_const_field", i64 6}
    !5 = !{!6, !7}
    !6 = !{!"ejit_entry"}
    !7 = !{!"ejit_dim", !"cell", i32 0}
  )",
                               Err, C);
  ASSERT_TRUE(M);
  SpecializationContext Ctx;
  Ctx.fnName = "probe";
  Ctx.dimensions.push_back({"cell", 1});
  EJitDsanCapture Capture;
  Ctx.dsanCapture = &Capture;

  EJitOptimizer(Registry).runPipeline(*M, Ctx);
  ASSERT_FALSE(verifyModule(*M, &errs()));
  // Offsets 0/4/8 are in[k].value scalars (32-bit); offset 6 lands mid
  // member and is skipped.
  ASSERT_EQ(Capture.annotatedFields.size(), 3u);
  const std::set<uint64_t> Offsets{0, 4, 8};
  std::set<uint64_t> Seen;
  for (const auto &AF : Capture.annotatedFields) {
    EXPECT_EQ(AF.object, "nested");
    EXPECT_EQ(AF.period, "cell");
    EXPECT_EQ(AF.instanceCount, 2u);
    EXPECT_EQ(AF.width, 32u);
    EXPECT_EQ(AF.base, reinterpret_cast<uintptr_t>(Data));
    EXPECT_EQ(AF.stride, 16u);
    Seen.insert(AF.offset);
  }
  EXPECT_EQ(Seen, Offsets);
}

TEST(EJitDsan, DriftWalkClassifiesUncoveredSurvivors) {
  // Survivors the entry cannot observe count into driftUncovered with a
  // reason: a volatile annotated load stays out (an observation load of our
  // own would change the access pattern the program promised); a global
  // load with a plain (non-free-dim) runtime index has no resolvable
  // offset; a residue-driven bound load (modulus 3 — a power-of-two
  // modulus would canonicalize the urem away — whose witness address lies
  // outside the view, so the fold declines) gets no stub site in v1; a
  // marker on an i128 field the GV's own metadata does not list (too
  // wide to materialize, so nothing folds it) is the
  // annotation-consistency smell; and an i64 load over a field the bound
  // metadata declares 4 bytes wide (the fold declines on the width
  // mismatch, the walk on the access not fitting the view) would read
  // past the exemplar both as a baseline and in the stub.
  resetDsanBlob();
  auto C = std::make_unique<LLVMContext>();
  SMDiagnostic Err;
  auto M = parseAssemblyString(R"(
    target datalayout = "e-p:64:64-i64:64-n8:16:32:64-S128"
    @cfg = external global [2 x [10 x i32]], !ejit.metadata !0
    @cfg2 = external global [2 x [10 x i32]], !ejit.metadata !11
    define i32 @probe(i8 %cell, i16 %j, i16 %k, ptr %b) !ejit.metadata !5 {
    entry:
      %p = getelementptr inbounds i8, ptr %b, i64 4
      %v = load volatile i32, ptr %p, !ejit.period_const !7
      %p8 = getelementptr inbounds i8, ptr %b, i64 4
      %v8 = load i64, ptr %p8, !ejit.period_const !7
      %q = getelementptr inbounds [2 x [10 x i32]], ptr @cfg, i64 0, i64 1, i16 %k
      %w = load i32, ptr %q, !ejit.period_const !7
      %idx = urem i16 %j, 3
      %idxz = zext i16 %idx to i64
      %mul = mul i64 %idxz, 4
      %s = getelementptr inbounds i8, ptr %b, i64 %mul
      %s2 = getelementptr inbounds i8, ptr %s, i64 8
      %u = load i32, ptr %s2, !ejit.period_const !7
      %q2 = getelementptr inbounds [2 x [10 x i32]], ptr @cfg2, i64 0, i64 0, i64 0
      %w2 = load i128, ptr %q2, align 4, !ejit.period_const !7
      %x2 = add i128 %w2, 1
      %lo = trunc i128 %x2 to i32
      %lo8 = trunc i64 %v8 to i32
      %r1 = add i32 %v, %w
      %r2 = add i32 %r1, %u
      %r3 = add i32 %r2, %lo
      %r4 = add i32 %r3, %lo8
      ret i32 %r4
    }
    !0 = !{!1, !2}
    !1 = !{!"ejit_group_indexed", !"cell", i64 2}
    !2 = !{!"ejit_period_const_field", i64 0}
    !11 = !{!12}
    !12 = !{!"ejit_group_indexed", !"cell", i64 2}
    !5 = !{!6, !8, !9, !13}
    !6 = !{!"ejit_entry"}
    !8 = !{!"ejit_dim", !"cell", i32 0}
    !9 = !{!"ejit_bound_ptr", !"cell", i32 3, i64 8, !10}
    !10 = !{i64 4, i64 4}
    !13 = !{!"ejit_free_dim", !"", i32 1}
    !7 = !{}
  )",
                               Err, *C);
  ASSERT_TRUE(M);
  uint32_t Data[2][10] = {};
  uint32_t Data2[2][10] = {};
  PeriodArrayRegistry Registry;
  Registry.registerArray("cell", "cfg", Data, 2);
  Registry.registerArray("cell", "cfg2", Data2, 2);
  uint64_t Object[1] = {0x1122334400000000ULL};
  SpecializationContext Ctx;
  Ctx.fnName = "probe";
  Ctx.dimensions.push_back({"cell", 1});
  Ctx.boundPointers.push_back({reinterpret_cast<const uint8_t *>(Object),
                                /*size=*/8, /*argIndex=*/3, /*instance=*/1});
  EJitDsanCapture Capture;
  Ctx.dsanCapture = &Capture;

  auto Level = ejit_get_log_level();
  ejit_set_log_level(EJIT_LOG_VERBOSE);
  testing::internal::CaptureStdout();
  EJitOptimizer(Registry).runPipeline(*M, Ctx);
  const std::string Out = testing::internal::GetCapturedStdout();
  ejit_set_log_level(Level);

  ASSERT_FALSE(verifyModule(*M, &errs()));
  EXPECT_EQ(Capture.entryFolds.size(), 0u);
  EXPECT_EQ(Capture.driftUncovered, 5u);
  ASSERT_EQ(Capture.annotatedFields.size(), 1u);
  EXPECT_EQ(Capture.annotatedFields.front().object, "cfg");
  EXPECT_NE(Out.find("reason=volatile-annotated"), std::string::npos);
  EXPECT_NE(Out.find("reason=non-const-offset"), std::string::npos);
  EXPECT_NE(Out.find("reason=residue-driven-unfolded-bound"), std::string::npos);
  EXPECT_NE(Out.find("reason=offset-not-in-field-metadata"), std::string::npos);
  EXPECT_NE(Out.find("reason=invalid-bound-offset"), std::string::npos);
}

TEST(EJitDsan, EmitsMergedStubOfDriftObservations) {
  // One entry, two annotated fields through the same bound argument — one
  // plain load, one atomic. DSAN mode keeps both real (annotation-blind
  // version); the merged stub has ONE gate, ONE switch case for the single
  // bound argument, and an unconditional observation call per field, each
  // carrying its source's atomicity.
  resetDsanBlob();
  auto C = std::make_unique<LLVMContext>();
  SMDiagnostic Err;
  auto M = parseAssemblyString(R"(
    declare void @observe(i32)
    define i32 @probe(i8 %cell, ptr %cfg) !ejit.metadata !0 {
    entry:
      %p = getelementptr inbounds i8, ptr %cfg, i64 4
      %v = load i32, ptr %p, !ejit.period_const !7
      %q = getelementptr inbounds i8, ptr %cfg, i64 0
      %w = load atomic i32, ptr %q acquire, align 4, !ejit.period_const !7
      %r = add i32 %v, %w
      ret i32 %r
    }
    !0 = !{!1, !2, !3}
    !1 = !{!"ejit_entry"}
    !2 = !{!"ejit_dim", !"cell", i32 0}
    !3 = !{!"ejit_bound_ptr", !"cell", i32 1, i64 8, !4, !5}
    !4 = !{i64 0, i64 4}
    !5 = !{i64 4, i64 4}
    !7 = !{}
  )",
                               Err, *C);
  ASSERT_TRUE(M);
  // Field at +0 (atomic), field at +4 (plain): both observed, not folded.
  uint64_t Object[1] = {0x1122334400000000ULL | 0xCAFEBABE};
  PeriodArrayRegistry Registry;
  SpecializationContext Ctx;
  Ctx.fnName = "probe";
  Ctx.dimensions.push_back({"cell", 1});
  Ctx.boundPointers.push_back({reinterpret_cast<const uint8_t *>(Object),
                                /*size=*/8, /*argIndex=*/1, /*instance=*/1});
  Ctx.dsanMode = true;
  EJitDsanCapture Capture;
  Ctx.dsanCapture = &Capture;

  EJitOptimizer(Registry).runPipeline(*M, Ctx);
  ASSERT_FALSE(verifyModule(*M, &errs()));
  ASSERT_EQ(Capture.entryFolds.size(), 2u);
  const EJitDsanEntryFold *Atomic = nullptr, *Plain = nullptr;
  for (const auto &EF : Capture.entryFolds) {
    EXPECT_EQ(EF.folded, false);
    if (EF.byteOffset == 0u)
      Atomic = &EF;
    else
      Plain = &EF;
  }
  ASSERT_NE(Atomic, nullptr);
  ASSERT_NE(Plain, nullptr);
  EXPECT_EQ(Plain->byteOffset, 4u);
  EXPECT_EQ(Plain->expected, 0x11223344u);
  EXPECT_EQ(Atomic->byteOffset, 0u);
  EXPECT_EQ(Atomic->expected, 0xCAFEBABEu);
  EXPECT_TRUE(Atomic->atomic);
  EXPECT_FALSE(Plain->atomic);

  EXPECT_EQ(countCallsTo(*M, "__ejit_dsan_gate"), 1u);
  EXPECT_EQ(countCallsTo(*M, "__ejit_dsan_mismatch"), 2u);
  EXPECT_NE(Plain->siteId, kEJitDsanNoSite);
  EXPECT_NE(Atomic->siteId, kEJitDsanNoSite);
  EXPECT_EQ(gEJitDsanState.sites[Plain->siteId].kind, kEJitDsanKindDrift);
  EXPECT_EQ(gEJitDsanState.sites[Atomic->siteId].kind, kEJitDsanKindDrift);
  EXPECT_EQ(gEJitDsanState.slots[0].boundCount.loadRelaxed(), 1u);
  EXPECT_EQ(gEJitDsanState.slots[0].activeSites.loadRelaxed(), 2u);
  // Publish seeded each drift baseline so the first observation cannot
  // report a pseudo-change.
  EXPECT_EQ(gEJitDsanState.sticky[Atomic->siteId].lastSeen.loadRelaxed(),
            0xCAFEBABEu);
  EXPECT_EQ(gEJitDsanState.sticky[Plain->siteId].lastSeen.loadRelaxed(),
            0x11223344u);
  // One switch with one case (a single bound argument), keeping the
  // per-call cost to exactly one argument's checks.
  SwitchInst *Rot = nullptr;
  for (Instruction &I : instructions(M->getFunction("probe")))
    if (auto *Sw = dyn_cast<SwitchInst>(&I))
      Rot = Sw;
  ASSERT_NE(Rot, nullptr);
  EXPECT_EQ(Rot->getNumCases(), 1u);
  // Each observation load carries its source's atomicity (Acquire vs
  // plain). Trace each hook's value argument back through its zext to the
  // emitted load.
  unsigned AtomicVals = 0, PlainVals = 0;
  for (Instruction &I : instructions(M->getFunction("probe")))
    if (auto *CI = dyn_cast<CallInst>(&I))
      if (CI->getCalledFunction() &&
          CI->getCalledFunction()->getName() == "__ejit_dsan_mismatch") {
        Value *V = CI->getArgOperand(2);
        if (auto *Z = dyn_cast<ZExtInst>(V))
          V = Z->getOperand(0);
        auto *L = dyn_cast<LoadInst>(V);
        ASSERT_NE(L, nullptr);
        if (L->isAtomic()) {
          ++AtomicVals;
          EXPECT_EQ(L->getOrdering(), AtomicOrdering::Acquire);
        } else {
          ++PlainVals;
        }
      }
  EXPECT_EQ(AtomicVals, 1u);
  EXPECT_EQ(PlainVals, 1u);
}

TEST(EJitDsan, EmitsPerArgumentScanCases) {
  // A function with TWO bound_ptr arguments gets one stub whose switch
  // carries one case PER argument: one gate call per entry, and the gate's
  // returned rank selects which argument this scan checks (all of its
  // fields). The rank rotation lives in the gate; a call never pays for
  // more than one argument.
  resetDsanBlob();
  auto C = std::make_unique<LLVMContext>();
  SMDiagnostic Err;
  auto M = parseAssemblyString(R"(
    declare void @observe(i32)
    define i32 @probe(i8 %cell, ptr %a, ptr %b) !ejit.metadata !0 {
    entry:
      %pa = getelementptr inbounds i8, ptr %a, i64 0
      %va = load i32, ptr %pa, !ejit.period_const !7
      %pb = getelementptr inbounds i8, ptr %b, i64 4
      %vb = load i32, ptr %pb, !ejit.period_const !7
      %r = add i32 %va, %vb
      ret i32 %r
    }
    !0 = !{!1, !2, !3, !4}
    !1 = !{!"ejit_entry"}
    !2 = !{!"ejit_dim", !"cell", i32 0}
    !3 = !{!"ejit_bound_ptr", !"cell", i32 1, i64 8, !5}
    !4 = !{!"ejit_bound_ptr", !"cell", i32 2, i64 8, !6}
    !5 = !{i64 0, i64 4}
    !6 = !{i64 4, i64 4}
    !7 = !{}
  )",
                               Err, *C);
  ASSERT_TRUE(M);
  uint32_t Bufs[2][2] = {{0xAABBCCDDu, 0}, {0, 0xEEFF0011u}};
  PeriodArrayRegistry Registry;
  SpecializationContext Ctx;
  Ctx.fnName = "probe";
  Ctx.dimensions.push_back({"cell", 1});
  Ctx.boundPointers.push_back({reinterpret_cast<const uint8_t *>(Bufs[0]),
                                /*size=*/8, /*argIndex=*/1, /*instance=*/1});
  Ctx.boundPointers.push_back({reinterpret_cast<const uint8_t *>(Bufs[1]),
                                /*size=*/8, /*argIndex=*/2, /*instance=*/1});
  Ctx.dsanMode = true;
  EJitDsanCapture Capture;
  Ctx.dsanCapture = &Capture;

  auto Level = ejit_get_log_level();
  ejit_set_log_level(EJIT_LOG_VERBOSE);
  testing::internal::CaptureStdout();
  EJitOptimizer(Registry).runPipeline(*M, Ctx);
  const std::string Log = testing::internal::GetCapturedStdout();
  ejit_set_log_level(Level);

  ASSERT_FALSE(verifyModule(*M, &errs()));
  // Both arguments' folds are captured AND published — no narrowing.
  ASSERT_EQ(Capture.entryFolds.size(), 2u);
  EXPECT_EQ(countCallsTo(*M, "__ejit_dsan_gate"), 1u);
  EXPECT_EQ(countCallsTo(*M, "__ejit_dsan_mismatch"), 2u);
  EXPECT_EQ(gEJitDsanState.slots[0].boundCount.loadRelaxed(), 2u);
  EXPECT_EQ(Log.find("narrowed"), std::string::npos);

  SwitchInst *Rot = nullptr;
  for (Instruction &I : instructions(M->getFunction("probe")))
    if (auto *Sw = dyn_cast<SwitchInst>(&I))
      Rot = Sw;
  ASSERT_NE(Rot, nullptr);
  ASSERT_EQ(Rot->getNumCases(), 2u);
  Function *F = M->getFunction("probe");
  BasicBlock *Cont = Rot->getDefaultDest();
  // Each case's check chain (everything reachable before the switch
  // default) touches exactly its own bound argument, with its one hook.
  auto CaseArgs = [&](unsigned Rank) {
    std::set<const Argument *> Touched;
    std::set<BasicBlock *> Seen;
    SmallVector<BasicBlock *, 8> Work;
    unsigned Hooks = 0;
    auto Case = Rot->findCaseValue(
        ConstantInt::get(Type::getInt32Ty(M->getContext()), Rank));
    EXPECT_NE(Case, Rot->case_default());
    Work.push_back(Case->getCaseSuccessor());
    while (!Work.empty()) {
      BasicBlock *Cur = Work.pop_back_val();
      if (!Seen.insert(Cur).second || Cur == Cont)
        continue;
      for (Instruction &I : *Cur) {
        if (auto *Call = dyn_cast<CallInst>(&I))
          if (Call->getCalledFunction() &&
              Call->getCalledFunction()->getName() == "__ejit_dsan_mismatch")
            ++Hooks;
        for (Value *Op : I.operands())
          if (auto *A = dyn_cast<Argument>(Op->stripPointerCasts()))
            if (A->getParent() == F)
              Touched.insert(A);
      }
      Instruction *T = Cur->getTerminator();
      for (unsigned S = 0; S < T->getNumSuccessors(); ++S)
        Work.push_back(T->getSuccessor(S));
    }
    EXPECT_EQ(Hooks, 1u);
    return Touched;
  };
  auto Args0 = CaseArgs(0);
  ASSERT_EQ(Args0.size(), 1u);
  EXPECT_EQ((*Args0.begin())->getArgNo(), 1u);
  auto Args1 = CaseArgs(1);
  ASSERT_EQ(Args1.size(), 1u);
  EXPECT_EQ((*Args1.begin())->getArgNo(), 2u);
}

TEST(EJitDsan, EmitsAllFieldsUncapped) {
  // A scan checks the WHOLE served argument: every fold of the argument
  // publishes a site, with no per-compile field cap. The only bound is
  // the boot-wide site budget.
  resetDsanBlob();
  const unsigned Fields = 80;
  static uint8_t Buf[80 * 4];
  std::string Body, Chain;
  for (unsigned I = 0; I < Fields; ++I) {
    Body += "  %p" + std::to_string(I) +
            " = getelementptr inbounds i8, ptr %b, i64 " +
            std::to_string(I * 4) + "\n" + "  %v" + std::to_string(I) +
            " = load i32, ptr %p" + std::to_string(I) +
            ", !ejit.period_const !7\n";
    Chain += (I == 0 ? std::string("  %s0 = add i32 0, %v0\n")
                     : "  %s" + std::to_string(I) + " = add i32 %s" +
                           std::to_string(I - 1) + ", %v" +
                           std::to_string(I) + "\n");
  }
  const std::string IR =
      std::string("define i32 @probe(i8 %cell, ptr %b) !ejit.metadata !0 {\n"
                  "entry:\n") +
      Body + Chain + "  ret i32 %s" + std::to_string(Fields - 1) + "\n}\n" +
      "!0 = !{!1, !2, !3}\n"
      "!1 = !{!\"ejit_entry\"}\n"
      "!2 = !{!\"ejit_dim\", !\"cell\", i32 0}\n" +
      std::string("!3 = !{!\"ejit_bound_ptr\", !\"cell\", i32 1, i64 ") +
      std::to_string(Fields * 4) + ", !4}\n" +
      std::string("!4 = !{i64 0, i64 ") + std::to_string(Fields * 4) + "}\n" +
      "!7 = !{}\n";
  auto C = std::make_unique<LLVMContext>();
  SMDiagnostic Err;
  auto M = parseAssemblyString(IR, Err, *C);
  ASSERT_TRUE(M);
  PeriodArrayRegistry Registry;
  SpecializationContext Ctx;
  Ctx.fnName = "probe";
  Ctx.dimensions.push_back({"cell", 1});
  Ctx.boundPointers.push_back({Buf, Fields * 4, /*argIndex=*/1, /*instance=*/1});
  Ctx.dsanMode = true;
  EJitDsanCapture Capture;
  Ctx.dsanCapture = &Capture;

  testing::internal::CaptureStdout();
  EJitOptimizer(Registry).runPipeline(*M, Ctx);
  const std::string Log = testing::internal::GetCapturedStdout();

  ASSERT_FALSE(verifyModule(*M, &errs()));
  // Every field folded, was captured, and published — nothing dropped.
  ASSERT_EQ(Capture.entryFolds.size(), Fields);
  EXPECT_NE(Capture.entryFolds.back().siteId, kEJitDsanNoSite);
  EXPECT_EQ(countCallsTo(*M, "__ejit_dsan_gate"), 1u);
  EXPECT_EQ(countCallsTo(*M, "__ejit_dsan_mismatch"), Fields);
  EXPECT_EQ(gEJitDsanState.slots[0].activeSites.loadRelaxed(), Fields);
  EXPECT_EQ(gEJitDsanState.slots[0].boundCount.loadRelaxed(), 1u);
  EXPECT_EQ(Log.find("field cap"), std::string::npos);
}

TEST(EJitDsan, DriftStubEndToEndRecordsDivergentBuffer) {
  // The drift half of the stub, end to end: a scan's observation call
  // reports the field value seen through the CURRENT bound argument, and
  // the hook judges it against the baseline. Scans fire on the
  // skip-N-scan-1 cadence, so the test drives one full interval per
  // expected observation. The unfolded load still feeds the body, so the
  // call returns the REAL value — unlike a folded mismatch, nothing is
  // masked.
  resetDsanBlob();
  EJitCoreId::setCurrentForTest(0);
  auto C = std::make_unique<LLVMContext>();
  SMDiagnostic Err;
  auto M = parseAssemblyString(R"(
    declare void @observe(i32)
    define i32 @probe(i8 %cell, ptr %cfg) !ejit.metadata !0 {
    entry:
      %p = getelementptr inbounds i8, ptr %cfg, i64 4
      %v = load atomic i32, ptr %p acquire, align 4, !ejit.period_const !7
      ret i32 %v
    }
    !0 = !{!1, !2, !3}
    !1 = !{!"ejit_entry"}
    !2 = !{!"ejit_dim", !"cell", i32 0}
    !3 = !{!"ejit_bound_ptr", !"cell", i32 1, i64 8, !4}
    !4 = !{i64 4, i64 4}
    !7 = !{}
  )",
                               Err, *C);
  ASSERT_TRUE(M);
  uint64_t Good[1] = {uint64_t(0x11223344) << 32};
  uint64_t Bad[1] = {uint64_t(0x55aa55aa) << 32};

  PeriodArrayRegistry Registry;
  SpecializationContext Ctx;
  Ctx.fnName = "probe";
  Ctx.dimensions.push_back({"cell", 1});
  Ctx.boundPointers.push_back({reinterpret_cast<const uint8_t *>(Good),
                                /*size=*/8, /*argIndex=*/1, /*instance=*/1});
  Ctx.dsanMode = true;
  EJitDsanCapture Capture;
  Ctx.dsanCapture = &Capture;
  EJitOptimizer(Registry).runPipeline(*M, Ctx);
  ASSERT_FALSE(verifyModule(*M, &errs()));
  ASSERT_EQ(Capture.entryFolds.size(), 1u);
  const uint32_t Site = Capture.entryFolds.front().siteId;
  ASSERT_NE(Site, kEJitDsanNoSite);
  ASSERT_EQ(gEJitDsanState.sites[Site].kind, kEJitDsanKindDrift);

  auto J = cantFail(orc::LLJITBuilder().create());
  orc::SymbolMap Syms;
  Syms[J->mangleAndIntern("__ejit_dsan_gate")] = orc::ExecutorSymbolDef(
      orc::ExecutorAddr::fromPtr(&__ejit_dsan_gate), JITSymbolFlags::Exported);
  Syms[J->mangleAndIntern("__ejit_dsan_mismatch")] =
      orc::ExecutorSymbolDef(orc::ExecutorAddr::fromPtr(&__ejit_dsan_mismatch),
                             JITSymbolFlags::Exported);
  cantFail(J->getMainJITDylib().define(orc::absoluteSymbols(std::move(Syms))));
  cantFail(J->addIRModule(
      orc::ThreadSafeModule(std::move(M), std::move(C))));
  auto Sym = cantFail(J->lookup("probe"));
  auto *Probe =
      jitTargetAddressToFunction<int32_t (*)(uint8_t, void *)>(Sym.getValue());

  EJitSharedTaskPool Pool;
  EJitDsan Verifier;
  auto Level = ejit_get_log_level();
  auto DumpAt = [&](ejit_log_level_t Lvl) {
    ejit_set_log_level(Lvl);
    testing::internal::CaptureStdout();
    EXPECT_TRUE(Verifier.dumpNow(Pool));
    std::string S = testing::internal::GetCapturedStdout();
    ejit_set_log_level(Level);
    return S;
  };
  // Before any activation the drift site is never-changed: its row prints
  // at VERBOSE only, with the seeded baseline and no diverging member.
  EXPECT_EQ(DumpAt(EJIT_LOG_INFO).find("kind=drift"), std::string::npos);
  const std::string Pristine = DumpAt(EJIT_LOG_VERBOSE);
  EXPECT_NE(Pristine.find("kind=drift"), std::string::npos);
  EXPECT_NE(Pristine.find("changes=0 samples=0"), std::string::npos);
  // A never-changed drift site still counts as a site; only the changed
  // tally stays at zero.
  EXPECT_NE(Pristine.find("entry_drift_sites=1"), std::string::npos);
  EXPECT_NE(Pristine.find("entry_drift_changed=0"), std::string::npos);

  // Divergent member observed on the first scan (the arming call).
  EXPECT_EQ(Probe(1, Bad), 0x55aa55aa);
  const EJitDsanSticky &R = gEJitDsanState.sticky[Site];
  EXPECT_EQ(R.recorded.loadRelaxed(), 2u);
  EXPECT_EQ(R.firstValue, 0x55aa55aau);
  EXPECT_EQ(R.firstArg, reinterpret_cast<uint64_t>(Bad));
  EXPECT_EQ(R.driftChanges.loadRelaxed(), 1u);
  EXPECT_EQ(R.samples.loadRelaxed(), 1u);
  EXPECT_EQ(R.lastSeen.loadRelaxed(), 0x55aa55aau);
  // Same value again on the NEXT scan: a sample, no new change. One full
  // skip interval must pass first.
  const unsigned PerScan = EJIT_DSAN_SCAN_INTERVAL + 1;
  for (unsigned K = 0; K < PerScan; ++K)
    EXPECT_EQ(Probe(1, Bad), 0x55aa55aa);
  EXPECT_EQ(R.samples.loadRelaxed(), 2u);
  EXPECT_EQ(R.driftChanges.loadRelaxed(), 1u);
  // Back to the baseline member on the scan after: a second transfer.
  for (unsigned K = 0; K < PerScan; ++K)
    EXPECT_EQ(Probe(1, Good), 0x11223344);
  EXPECT_EQ(R.driftChanges.loadRelaxed(), 2u);
  EXPECT_EQ(R.lastSeen.loadRelaxed(), 0x11223344u);

  const std::string Out = DumpAt(EJIT_LOG_INFO);
  EXPECT_NE(Out.find("kind=drift"), std::string::npos);
  EXPECT_NE(Out.find("object=bound@0x"), std::string::npos);
  EXPECT_NE(Out.find("initial=0x11223344 last=0x11223344"), std::string::npos);
  EXPECT_NE(Out.find("changes=2 samples=3"), std::string::npos);
  EXPECT_NE(Out.find("entry_drift_sites=1"), std::string::npos);
  EXPECT_NE(Out.find("entry_drift_changed=1"), std::string::npos);
  EXPECT_NE(Out.find("entry_drift_checks=3"), std::string::npos);
  EXPECT_NE(Out.find("entry_folded_sites=0"), std::string::npos);
  // The forensic detail line is VERBOSE-only.
  EXPECT_EQ(Out.find("DRIFT-DETAIL"), std::string::npos);

  const std::string Verbose = DumpAt(EJIT_LOG_VERBOSE);
  EXPECT_NE(Verbose.find("DRIFT-DETAIL"), std::string::npos);
  EXPECT_NE(Verbose.find("first=0x55aa55aa"), std::string::npos);

  EJitCoreId::resetForTest();
}

TEST(EJitDsan, FullScopeProbeWatchesAnnotatedFields) {
  // The full-scope tier watches every registered instance of every
  // annotated field for the boot's lifetime, independent of versions: the
  // capture's folded watch covers the cell-1 instance (back-marked folded,
  // skipped by the drift scan), the cell-0 instance is sampled here and a
  // value transfer reports a DRIFT row.
  resetDsanBlob();
  uint32_t Data[2][10];
  for (unsigned I = 0; I < 10; ++I) {
    Data[0][I] = 7;
    Data[1][I] = 11;
  }
  PeriodArrayRegistry Registry;
  Registry.registerArray("cell", "cfg", Data, 2);
  auto C = std::make_unique<LLVMContext>();
  auto M = makeProbe(*C, /*Local=*/false, /*Mod=*/5);
  ASSERT_TRUE(M);
  SpecializationContext Ctx;
  Ctx.fnName = "probe";
  Ctx.dimensions.push_back({"cell", 1});
  EJitDsanCapture Capture;
  Ctx.dsanCapture = &Capture;
  EJitOptimizer(Registry).runPipeline(*M, Ctx);
  ASSERT_FALSE(verifyModule(*M, &errs()));
  ASSERT_EQ(Capture.annotatedFields.size(), 1u);
  ASSERT_EQ(Capture.annotatedFields.front().base,
            reinterpret_cast<uintptr_t>(Data));

  EJitCompileRequest Req{};
  Req.funcIndex = 44;
  Req.generation = 1;
  Req.numDims = 1;
  Req.dims[0] = {0, 1};
  Req.versions[0] = 1;
  EJitSharedTaskPool Pool;
  EJitDsan Verifier;
  Verifier.onCompiled(Req, reinterpret_cast<uintptr_t>(&codeMarker),
                      std::move(Capture));

  // A recompile of the same object merges nothing new: the table is
  // deduplicated by instance address for the boot's lifetime.
  {
    auto C2 = std::make_unique<LLVMContext>();
    auto M2 = makeProbe(*C2, /*Local=*/false, /*Mod=*/5);
    ASSERT_TRUE(M2);
    SpecializationContext Ctx2;
    Ctx2.fnName = "probe";
    Ctx2.dimensions.push_back({"cell", 1});
    EJitDsanCapture Capture2;
    Ctx2.dsanCapture = &Capture2;
    EJitOptimizer(Registry).runPipeline(*M2, Ctx2);
    ASSERT_FALSE(verifyModule(*M2, &errs()));
    ASSERT_EQ(Capture2.annotatedFields.size(), 1u);
    EJitCompileRequest Req2{};
    Req2.funcIndex = 44;
    Req2.generation = 2;
    Req2.numDims = 1;
    Req2.dims[0] = {0, 1};
    Req2.versions[0] = 2;
    Verifier.onCompiled(Req2, reinterpret_cast<uintptr_t>(&codeMarker),
                        std::move(Capture2));
  }

  auto Level = ejit_get_log_level();
  ejit_set_log_level(EJIT_LOG_INFO);
  auto Dump = [&] {
    testing::internal::CaptureStdout();
    EXPECT_TRUE(Verifier.dumpNow(Pool));
    return testing::internal::GetCapturedStdout();
  };
  // A slice runs the full step budget over the site table, so the one
  // un-folded site is sampled StepBudget/2 times per dump (the folded
  // sibling consumes the other half of the steps); the counts below scale
  // with the number of dumps run so far.
  const unsigned PerDump = EJIT_DSAN_STEP_BUDGET / 2;
  auto SamplesAfter = [&](unsigned Dumps) {
    return "fullscope_samples=" + std::to_string(PerDump * Dumps);
  };
  // Baseline scan: both instances merged, the folded one skipped, nothing
  // changed yet.
  auto First = Dump();
  EXPECT_EQ(First.find("src=metadata"), std::string::npos);
  EXPECT_NE(First.find("fullscope_sites=2/4096"), std::string::npos);
  EXPECT_NE(First.find("fullscope_folded=1"), std::string::npos);
  EXPECT_NE(First.find("fullscope_changed=0"), std::string::npos);
  EXPECT_NE(First.find(SamplesAfter(1)), std::string::npos);
  // The worker's full-scope sweep position: one slice advances the cursor
  // by the step budget, so 2 sites wrap PerDump times and the cursor
  // returns to the table head.
  EXPECT_NE(First.find("fullscope_sweeps=" + std::to_string(PerDump)),
            std::string::npos);
  EXPECT_NE(First.find("fullscope_cursor=0/2"), std::string::npos);
  EXPECT_NE(First.find("drift_uncovered=0"), std::string::npos);
  // Never-changed site: the full row prints at VERBOSE only.
  ejit_set_log_level(EJIT_LOG_VERBOSE);
  testing::internal::CaptureStdout();
  EXPECT_TRUE(Verifier.dumpNow(Pool));
  const std::string V0 = testing::internal::GetCapturedStdout();
  ejit_set_log_level(Level);
  EXPECT_NE(V0.find("instance=0/2 src=metadata"), std::string::npos);
  EXPECT_NE(V0.find("changes=0 samples=" + std::to_string(2 * PerDump)),
            std::string::npos);
  // The folded instance joins the VERBOSE roster as a bare row: named and
  // classified, no invented values (it is never sampled here).
  EXPECT_NE(V0.find("instance=1/2 src=metadata kind=folded-covered\n"),
            std::string::npos);
  // A value transfer on the un-folded instance reports a DRIFT row with
  // the registered-object identity; the folded instance never does at
  // INFO — its roster row carries no data at any level.
  __atomic_store_n(&Data[0][0], 9u, __ATOMIC_RELEASE);
  auto Drifted = Dump();
  EXPECT_NE(Drifted.find("instance=0/2 src=metadata"), std::string::npos);
  EXPECT_NE(Drifted.find("kind=drift"), std::string::npos);
  EXPECT_NE(Drifted.find("initial=0x7 last=0x9"), std::string::npos);
  EXPECT_NE(Drifted.find("changes=1 samples=" + std::to_string(3 * PerDump)),
            std::string::npos);
  EXPECT_NE(Drifted.find("fullscope_changed=1"), std::string::npos);
  EXPECT_NE(Drifted.find(SamplesAfter(3)), std::string::npos);
  EXPECT_EQ(Drifted.find("instance=1/2"), std::string::npos);
  EXPECT_EQ(Drifted.find("kind=folded-covered"), std::string::npos);

  ejit_set_log_level(EJIT_LOG_VERBOSE);
  testing::internal::CaptureStdout();
  EXPECT_TRUE(Verifier.dumpNow(Pool));
  const std::string Verbose = testing::internal::GetCapturedStdout();
  ejit_set_log_level(Level);
  EXPECT_NE(Verbose.find("DRIFT-DETAIL"), std::string::npos);
  EXPECT_NE(Verbose.find("first=0x9"), std::string::npos);
}

TEST(EJitDsan, BusyShadowIsUnavailableButChecksStillCount) {
  resetDsanBlob();
  auto &D = gEJitDsanState.cellShadow[0];
  D.checks.storeRelaxed(17);
  D.version.storeRelaxed(1); // Writer preempted with a partially updated row.
  D.active.storeRelaxed(1);
  EXPECT_FALSE(ejitDsanReadShadow(D));

  EJitSharedTaskPool Pool;
  EJitDsan Verifier;
  const auto Level = ejit_get_log_level();
  ejit_set_log_level(EJIT_LOG_INFO);
  testing::internal::CaptureStdout();
  EXPECT_EQ(ejit_dsan_rotation_status(), EJIT_OK);
  EXPECT_TRUE(Verifier.dumpNow(Pool));
  const std::string Out = testing::internal::GetCapturedStdout();
  ejit_set_log_level(Level);
  resetDsanBlob();
  EXPECT_NE(Out.find("rotation core=0 snapshot=unavailable"), std::string::npos);
  EXPECT_EQ(Out.find("rotation core=0 slot="), std::string::npos);
  EXPECT_NE(Out.find("entry_checks=17 "), std::string::npos);
}

TEST(EJitDsan, ConcurrentShadowReadsOnlyReturnCompleteScans) {
  EJitDsanCellShadow D{};
  auto Publish = [&](uint32_t N) {
    EJitDsanCell C{};
    C.active = 1;
    C.bound = 2;
    C.checks = N;
    C.scans = N % 128;
    C.nextRank = N % 2;
    C.sweeps = N / 128;
    ejitDsanPublishShadow(D, C);
  };
  Publish(1);
  constexpr uint32_t Last = 100000;
  std::atomic<bool> Start{false};
  std::thread Writer([&] {
    while (!Start.load(std::memory_order_acquire))
      std::this_thread::yield();
    for (uint32_t N = 2; N <= Last; ++N)
      Publish(N);
  });
  Start.store(true, std::memory_order_release);
  for (uint32_t I = 0; I < Last; ++I) {
    const auto S = ejitDsanReadShadow(D);
    if (!S)
      continue;
    if (!S->checks || S->active != 1 || S->bound != 2 ||
        S->scans != S->checks % 128 || S->nextRank != S->checks % 2 ||
        S->sweeps != S->checks / 128) {
      ADD_FAILURE() << "Mixed scan snapshot: checks=" << S->checks
                    << " scans=" << S->scans << " rank=" << S->nextRank;
      break;
    }
  }
  Writer.join();
  const auto Final = ejitDsanReadShadow(D);
  ASSERT_TRUE(Final);
  EXPECT_EQ(Final->checks, Last);
}

TEST(EJitDsan, RotationStatusPrintsPerFunctionScanState) {
  resetDsanBlob();
  const uint32_t Slot = ejitDsanClaimSlot("probe");
  ejitDsanSetSlotBound(Slot, 2);
  EJitCoreId::setCurrentForTest(0);
  EXPECT_EQ(__ejit_dsan_gate(Slot), 0); // Arm + first scan: rank 0.
  // Walk one call short of the next scan: the skip countdown is visible.
  for (unsigned K = 0; K + 1 < EJIT_DSAN_SCAN_INTERVAL; ++K)
    EXPECT_EQ(__ejit_dsan_gate(Slot), -1);
  const EJitDsanCell &C0 = gEJitDsanHostCells[0];
  EJitCoreId::resetForTest();

  auto Level = ejit_get_log_level();
  ejit_set_log_level(EJIT_LOG_INFO);
  testing::internal::CaptureStdout();
  EXPECT_EQ(ejit_dsan_rotation_status(), EJIT_OK);
  const std::string Out = testing::internal::GetCapturedStdout();
  ejit_set_log_level(Level);

  EXPECT_NE(Out.find("[EJIT-DSAN] rotation slots=1/"), std::string::npos);
  EXPECT_NE(Out.find("drift_sites=0"), std::string::npos);
  // The per-function scan status prints at INFO: one line per claimed
  // function with its aggregate scan count, joined with the serving
  // core's in-flight progress toward the handoff budget.
  EXPECT_NE(Out.find("[EJIT-DSAN] rotation slot=0(probe) bound=2 sites=0 "
                    "scans=" + std::to_string(C0.scans) +
                    " inflight=" + std::to_string(C0.scans) + "/" +
                    std::to_string(EJIT_DSAN_SCANS_PER_FUNCTION) + " core=0"),
            std::string::npos);
  // The per-core line: scan progress, sweep and volume. The skip countdown
  // and watchdog are live per-core state the scan-time mirror cannot
  // carry, so they are not printed at all.
  EXPECT_NE(Out.find("rotation core=0"), std::string::npos);
  EXPECT_NE(Out.find("slot=0(probe)"), std::string::npos);
  EXPECT_NE(Out.find("rank_next=1"), std::string::npos);
  EXPECT_EQ(Out.find("skip="), std::string::npos);
  EXPECT_EQ(Out.find("wd="), std::string::npos);
  EXPECT_NE(Out.find("scans=" + std::to_string(C0.scans) + "/" +
                     std::to_string(EJIT_DSAN_SCANS_PER_FUNCTION)),
            std::string::npos);
  EXPECT_NE(Out.find("sweeps=0"), std::string::npos);
  EXPECT_NE(Out.find("checks=1"), std::string::npos);
}

TEST(EJitDsan, InitDsanForcesEntryMode) {
  // The use gate, observable through the public surface: this variant's
  // runtime registers the pool's DSAN callbacks, so the synchronous dump is
  // served on the owner core. Plain ejit_init leaves the feature compiled-in
  // but inert.
  ASSERT_EQ(ejit_init_dsan(nullptr), EJIT_OK);
  EXPECT_EQ(ejit_dsan_dump(), EJIT_OK);
  ejit_shutdown();
  ASSERT_EQ(ejit_init(nullptr), EJIT_OK);
  EXPECT_EQ(ejit_dsan_dump(), EJIT_ERR_NOT_ACTIVE);
  ejit_shutdown();
}

TEST(EJitDsan, InitFamilyIsMutuallyExclusive) {
  // The first successful init fixes the boot's mode; a later DIFFERENT entry
  // point is a caller error, never a silent no-op. Otherwise e.g.
  // ejit_init_pgo followed by ejit_init_dsan would return OK while the
  // requested DSAN diagnostics never appear (the PGO tier flow stays armed).
  ASSERT_EQ(ejit_init_pgo(nullptr), EJIT_OK);
  EXPECT_EQ(ejit_init_dsan(nullptr), EJIT_ERR_INVALID_PARAM);
  EXPECT_EQ(ejit_init(nullptr), EJIT_ERR_INVALID_PARAM);
  EXPECT_EQ(ejit_init_pgo(nullptr), EJIT_OK); // same mode: still OK
  ejit_shutdown();

  ASSERT_EQ(ejit_init_dsan(nullptr), EJIT_OK);
  EXPECT_EQ(ejit_init_pgo(nullptr), EJIT_ERR_INVALID_PARAM);
  EXPECT_EQ(ejit_init(nullptr), EJIT_ERR_INVALID_PARAM);
  EXPECT_EQ(ejit_dsan_dump(), EJIT_OK); // the DSAN mode survived intact
  ejit_shutdown();
}

TEST(EJitDsan, DsanModeKeepsTieringUnarmed) {
  // The zero-tiering invariant, observable through the public surface: the
  // sample-interval entry arms nothing itself, it only succeeds when the
  // pool's PGO tier flow was armed at init — which DSAN mode must never do.
  ASSERT_EQ(ejit_init_dsan(nullptr), EJIT_OK);
  EXPECT_EQ(ejit_pgo_set_sample_interval(4), EJIT_ERR_NOT_ACTIVE);
  ejit_shutdown();

  ASSERT_EQ(ejit_init_pgo(nullptr), EJIT_OK); // control: PGO init arms it
  EXPECT_EQ(ejit_pgo_set_sample_interval(4), EJIT_OK);
  ejit_shutdown();
}
