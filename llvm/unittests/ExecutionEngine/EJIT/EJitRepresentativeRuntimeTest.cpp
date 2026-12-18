//===-- EJitRepresentativeRuntimeTest.cpp - production runtime path --------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Representative-PGO group sharing through the REAL runtime path:
//
//   * the runtime is initialized through the production C entry point
//     `ejit_init_representative` (the ordinary product default stays OFF);
//   * every Tier-1/Tier-2 request enters through the real business entry
//     `ejit_taskpool_compile_or_get` (the same call the AOT wrapper makes);
//   * the compile callback is the real `EJitCompileDriver::compileNow`, so the
//     real ORC/JITLink/optimizer path compiles Tier-1 and Tier-2;
//   * the group lifecycle (candidate grouping, representative election, waiter
//     join, quota, exactly-once publication) is driven by the production pool
//     admission hook and worker reconciliation of the shared dispatch quota,
//     never by a test-side call to recordRepresentativeDispatch;
//   * the 64 granted Tier-1 dispatches are consumed through the real entry, and
//     the ONE physical Tier-2 pointer is resolved from the real shared cache.
//
// Generated code executes with its production read token held.
// Worker progress belongs exclusively to the production worker.
//
//===----------------------------------------------------------------------===//

#include "llvm/ADT/ScopeExit.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Bitcode/BitcodeWriter.h"
#include "llvm/ExecutionEngine/EJIT/EJit.h"
#include "llvm/ExecutionEngine/EJIT/EJitCompileDriver.h"
#include "llvm/ExecutionEngine/EJIT/EJitDiag.h"
#include "llvm/ExecutionEngine/EJIT/EJitFuncRegistry.h"
#include "llvm/ExecutionEngine/EJIT/EJitLifecycleRegistry.h"
#include "llvm/ExecutionEngine/EJIT/EJitLibcallStubs.h"
#include "llvm/ExecutionEngine/EJIT/EJitModuleLoader.h"
#include "llvm/ExecutionEngine/EJIT/EJitOrcEngine.h"
#include "llvm/ExecutionEngine/EJIT/EJitRepresentativeGroup.h"
#include "llvm/ExecutionEngine/EJIT/EJitReuseDiagnostics.h"
#include "llvm/ExecutionEngine/EJIT/EJitRuntime.h"
#include "llvm/ExecutionEngine/EJIT/EJitRegistryEntry.h"
#include "llvm/ExecutionEngine/EJIT/EJitRuntimeState.h"
#include "llvm/ExecutionEngine/EJIT/EJitSharedTaskPool.h"
#include "llvm/ExecutionEngine/EJIT/EJitTaskPoolTypes.h"
#include "llvm/ExecutionEngine/EJIT/EJitVersionHashes.h"
#include "llvm/ExecutionEngine/EJIT/EJitFoldSnapshot.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"
#include "llvm/ProfileData/InstrProfReader.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Host.h"
#include "gtest/gtest.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace llvm;
using namespace llvm::ejit;

// The host component archives this worker links against do not ship
// LLVMX86AsmParser (the EJIT JIT never parses assembly: it compiles bitcode, so
// the only reference is EJitOrcEngine's not-freestanding fallback
// InitializeAllAsmParsers()). A weak fallback keeps the production TU unchanged
// and is only reachable if that fallback ever runs.
extern "C" LLVM_ATTRIBUTE_WEAK void LLVMInitializeX86AsmParser() {}

namespace llvm {
namespace ejit {

// Host stand-in for the freestanding libcall table (EJitLibcallStubs.cpp). That
// TU also defines __llvm_profile_instrument_target, which this build must take
// from EJitVpCollector.cpp (the real value-profile collector); MSVC/COFF has no
// weak definition, so the two cannot be linked together on this host. The table
// supplies the host memory libcalls as explicit effective bindings, including
// calls introduced by backend intrinsic lowering in the shared-code route.
ArrayRef<LibcallSymbol> getLibcallSymbols() {
  static const LibcallSymbol Symbols[] = {
    {"memcpy", reinterpret_cast<void *>(&std::memcpy)},
    {"memset", reinterpret_cast<void *>(&std::memset)},
    {"memmove", reinterpret_cast<void *>(&std::memmove)}
  };
  return Symbols;
}

} // namespace ejit
} // namespace llvm

extern "C" void ejit_register_period_array(const char *, const char *, void *, uint64_t);

namespace {

/// Six legal cells of ONE entry: the candidate identity (funcIdx + dim TYPES)
/// is shared, the per-cell instance id differs. `trp` is the second dimension.
constexpr uint32_t kCells = 14; // shared, cancelled, cold and budget-exhausted groups
constexpr uint32_t kQuota = kEJitRepresentativeDispatchQuota;
constexpr uint32_t kPressureEntries = 20;
constexpr uint32_t kPressureCells = 6;

std::atomic<bool> PauseLast{false}, LastEntered{false}, ResumeLast{false};
extern "C" void rep_runtime_pause() {
  if (!PauseLast.load(std::memory_order_acquire)) return;
  LastEntered.store(true, std::memory_order_release);
  while (!ResumeLast.load(std::memory_order_acquire)) std::this_thread::yield();
}

#ifdef EJIT_SRE_PGO_VALUE_PROFILE
extern "C" uint32_t rep_runtime_target(uint32_t X) { return X * 2 + 5; }
using ValueTarget = uint32_t (*)(uint32_t);
ValueTarget RuntimeTarget = &rep_runtime_target;
#endif

struct CellRow {
  uint32_t gain;
  uint32_t live[6];
};

/// Build the entry module of the runtime test: a real specialization-eligible
/// entry with a may_const field load, a dynamic branch and a dynamic loop, so a
/// genuine Instrumented Tier-1 has edge counters to profile.
std::unique_ptr<Module> buildEntryModule(LLVMContext &Ctx, StringRef Name,
                                         StringRef ConfigName = "cfg",
                                         bool Bound = false,
                                         bool FoldBound = false) {
  auto M = std::make_unique<Module>("ejit-representative-runtime", Ctx);
  M->setTargetTriple(Triple(sys::getDefaultTargetTriple()));

  new GlobalVariable(*M, Type::getInt32Ty(Ctx), false,
                     GlobalValue::ExternalLinkage, nullptr, "__llvm_profile_runtime");

  StructType *CfgTy = StructType::create(
      Ctx, {Type::getInt32Ty(Ctx), ArrayType::get(Type::getInt32Ty(Ctx), 6)},
      "Cfg");
  ArrayType *ArrTy = ArrayType::get(CfgTy, kCells);
  auto *Cfg = new GlobalVariable(
      *M, ArrTy, /*isConstant=*/false, GlobalValue::ExternalLinkage, nullptr,
      ConfigName);
  Cfg->setMetadata(
      "ejit.metadata",
      MDNode::get(Ctx,
                  {MDNode::get(Ctx, {MDString::get(Ctx, "ejit_group_indexed"),
                                     MDString::get(Ctx, "cell"),
                                     ConstantAsMetadata::get(
                                         ConstantInt::get(Type::getInt64Ty(Ctx),
                                                          kCells))}),
                   MDNode::get(Ctx, {MDString::get(Ctx, "ejit_period_const_field"),
                                     ConstantAsMetadata::get(
                                         ConstantInt::get(Type::getInt64Ty(Ctx),
                                                          0))})}));

  SmallVector<Type *, 4> Args = {Type::getInt64Ty(Ctx), Type::getInt64Ty(Ctx),
                                Type::getInt32Ty(Ctx)};
  if (Bound)
    Args.push_back(PointerType::getUnqual(Ctx));
  FunctionType *FnTy =
      FunctionType::get(Type::getInt32Ty(Ctx), Args, /*isVarArg=*/false);
  Function *F =
      Function::Create(FnTy, GlobalValue::ExternalLinkage, Name.str(), *M);
  F->setMetadata("ejit.metadata",
                 MDNode::get(Ctx,
                             {MDNode::get(Ctx,
                                          {MDString::get(Ctx, "ejit_entry")}),
                              MDNode::get(Ctx, {MDString::get(Ctx, "ejit_dim"),
                                                MDString::get(Ctx, "cell"),
                                                ConstantAsMetadata::get(
                                                    ConstantInt::get(
                                                        Type::getInt32Ty(Ctx),
                                                        0))}),
                              MDNode::get(Ctx, {MDString::get(Ctx, "ejit_dim"),
                                                MDString::get(Ctx, "trp"),
                                                ConstantAsMetadata::get(
                                                    ConstantInt::get(
                                                        Type::getInt32Ty(Ctx),
                                                        1))})}));
  if (Bound) {
    SmallVector<Metadata *, 4> Meta;
    for (const MDOperand &Op : F->getMetadata("ejit.metadata")->operands())
      Meta.push_back(Op.get());
    SmallVector<Metadata *, 5> BoundMeta = {
        MDString::get(Ctx, "ejit_bound_ptr"), MDString::get(Ctx, "cell"),
        ConstantAsMetadata::get(ConstantInt::get(Type::getInt32Ty(Ctx), 3)),
        ConstantAsMetadata::get(ConstantInt::get(Type::getInt64Ty(Ctx), 4))};
    if (FoldBound)
      BoundMeta.push_back(MDNode::get(Ctx, {
          ConstantAsMetadata::get(ConstantInt::get(Type::getInt64Ty(Ctx), 0)),
          ConstantAsMetadata::get(ConstantInt::get(Type::getInt64Ty(Ctx), 4))}));
    Meta.push_back(MDNode::get(Ctx, BoundMeta));
    F->setMetadata("ejit.metadata", MDNode::get(Ctx, Meta));
  }

  IRBuilder<> B(Ctx);
  B.SetInsertPoint(BasicBlock::Create(Ctx, "entry", F));
  B.CreateCall(M->getOrInsertFunction("rep_runtime_pause",
                                     FunctionType::get(B.getVoidTy(), false)));
  Value *Cell = F->getArg(0);
  Value *Trp = F->getArg(1);
  Value *X = F->getArg(2);
#ifdef EJIT_SRE_PGO_VALUE_PROFILE
  auto Target = M->getOrInsertFunction("rep_runtime_target",
                    FunctionType::get(B.getInt32Ty(), {B.getInt32Ty()}, false));
  auto *Slot = new GlobalVariable(*M, B.getPtrTy(), false,
                    GlobalValue::ExternalLinkage, nullptr, "rep_runtime_slot");
  auto *FP = B.CreateLoad(B.getPtrTy(), Slot);
  Value *Indirect = B.CreateCall(Target.getFunctionType(), FP, {X});
  Value *Direct = B.CreateCall(Target, {X});
  auto *Src = B.CreateAlloca(B.getInt32Ty(), B.getInt32(64));
  auto *Dst = B.CreateAlloca(B.getInt32Ty(), B.getInt32(64));
  B.CreateMemSet(Src, B.getInt8(0), 256, Align(4));
  B.CreateStore(X, Src);
  // Keep the synthetic value-profile memory site within the fixed 64-element
  // scratch buffers even when the unequal-binding probe uses a large business
  // input (X=101). The clamp preserves a real memcpy/value-profile site while
  // avoiding a test-module buffer overrun in VP builds.
  Value *CopyElems = B.CreateSelect(
      B.CreateICmpULT(X, B.getInt32(64)), X, B.getInt32(64));
  Value *Bytes = B.CreateMul(B.CreateZExt(CopyElems, B.getInt64Ty()),
                             B.getInt64(4));
  B.CreateMemCpy(Dst, Align(4), Src, Align(4), Bytes);
  Value *Copied = B.CreateLoad(B.getInt32Ty(), Dst);
  Value *VPExtra = B.CreateAdd(B.CreateAdd(Indirect, Direct), Copied);
#endif

  Value *GainPtr =
      B.CreateGEP(ArrTy, Cfg, {B.getInt64(0), Cell, B.getInt32(0)}, "gp");
  LoadInst *Gain = B.CreateLoad(Type::getInt32Ty(Ctx), GainPtr, "gain");
  Gain->setMetadata("ejit.period_const", MDNode::get(Ctx, {}));
  Value *Cmp = B.CreateICmpUGT(X, Gain, "cmp");
  BasicBlock *Hot = BasicBlock::Create(Ctx, "hot", F);
  BasicBlock *Cold = BasicBlock::Create(Ctx, "cold", F);
  BasicBlock *Join = BasicBlock::Create(Ctx, "join", F);
  BasicBlock *Loop = BasicBlock::Create(Ctx, "loop", F);
  BasicBlock *Exit = BasicBlock::Create(Ctx, "exit", F);
  B.CreateCondBr(Cmp, Hot, Cold);

  B.SetInsertPoint(Hot);
  Value *H = B.CreateMul(X, Gain, "h");
  B.CreateBr(Join);

  B.SetInsertPoint(Cold);
  Value *C = B.CreateAdd(X, Gain, "c");
  B.CreateBr(Join);

  B.SetInsertPoint(Join);
  PHINode *V = B.CreatePHI(Type::getInt32Ty(Ctx), 2, "v");
  V->addIncoming(H, Hot);
  V->addIncoming(C, Cold);
  B.CreateBr(Loop);

  B.SetInsertPoint(Loop);
  PHINode *I = B.CreatePHI(Type::getInt32Ty(Ctx), 1, "i");
  PHINode *Acc = B.CreatePHI(Type::getInt32Ty(Ctx), 1, "acc");
  Value *Acc1 = B.CreateAdd(Acc, I, "acc1");
  Value *I1 = B.CreateAdd(I, B.getInt32(1), "i1");
  Value *LC = B.CreateICmpULT(I1, X, "lc");
  B.CreateCondBr(LC, Loop, Exit);
  I->addIncoming(B.getInt32(0), Join);
  I->addIncoming(I1, Loop);
  Acc->addIncoming(V, Join);
  Acc->addIncoming(Acc1, Loop);

  B.SetInsertPoint(Exit);
  Value *LivePtr = B.CreateGEP(ArrTy, Cfg,
                               {B.getInt64(0), Cell, B.getInt32(1), Trp}, "lp");
  Value *Live = B.CreateLoad(Type::getInt32Ty(Ctx), LivePtr, "live");
  Value *Sum = B.CreateAdd(Acc1, Live, "sum");
#ifdef EJIT_SRE_PGO_VALUE_PROFILE
  Sum = B.CreateAdd(Sum, VPExtra);
#endif
  B.CreateStore(Sum, LivePtr);
  Value *Ci = B.CreateTrunc(Cell, Type::getInt32Ty(Ctx), "ci");
  Value *Result = B.CreateAdd(Sum, Ci, "result");
  if (Bound) {
    auto *BoundLoad = B.CreateLoad(B.getInt32Ty(), F->getArg(3), "bound.value");
    if (FoldBound)
      BoundLoad->setMetadata("ejit.may_const", MDNode::get(Ctx, {}));
    Result = B.CreateAdd(Result, BoundLoad);
  }
  B.CreateRet(Result);
  return M;
}

class RepresentativeRuntime {
public:
  static void initializeTargets() {
    static std::once_flag Once;
    std::call_once(Once, [] {
      InitializeNativeTarget();
      InitializeNativeTargetAsmPrinter();
    });
  }

  // ---- process-global registration (constructor phase, before ejit_init) ----
  static std::string &bitcode() {
    static std::string B;
    return B;
  }
  static uint32_t &funcIndex() {
    static uint32_t I = 0;
    return I;
  }
  static uint32_t &cellSlot() {
    static uint32_t S = 0;
    return S;
  }
  static uint32_t &trpSlot() {
    static uint32_t S = 0;
    return S;
  }
  static uint32_t &profileRuntime() {
    static uint32_t C = 0;
    return C;
  }
  static CellRow *rows() {
    static CellRow R[kCells] = {};
    return R;
  }
  static std::vector<std::string> &pressureEntryNames() {
    static std::vector<std::string> Names = [] {
      std::vector<std::string> V;
      V.reserve(kPressureEntries);
      for (uint32_t I = 0; I < kPressureEntries; ++I)
        V.push_back("entry_rep_pressure_" + std::to_string(I));
      return V;
    }();
    return Names;
  }
  static std::vector<std::string> &pressureConfigNames() {
    static std::vector<std::string> Names = [] {
      std::vector<std::string> V;
      V.reserve(kPressureEntries);
      for (uint32_t I = 0; I < kPressureEntries; ++I)
        V.push_back("cfg_rep_pressure_" + std::to_string(I));
      return V;
    }();
    return Names;
  }
  static std::vector<std::string> &pressureBitcodes() {
    static std::vector<std::string> Bitcodes(kPressureEntries);
    return Bitcodes;
  }
  static std::vector<uint32_t> &pressureFuncIndices() {
    static std::vector<uint32_t> Indices(kPressureEntries, 0);
    return Indices;
  }
  static std::vector<CellRow> &pressureRows() {
    static std::vector<CellRow> Rows(kPressureEntries * kCells);
    return Rows;
  }
  static const char *entryName() { return "entry_rep_runtime"; }
};

/// Register the whole test fixture through the production C ABI, then bring the
/// runtime up through ejit_init_representative.
void initRuntimeOnce() {
  RepresentativeRuntime::initializeTargets();
  static std::once_flag Once;
  std::call_once(Once, [] {
    LLVMContext Ctx;
    auto M = buildEntryModule(Ctx, RepresentativeRuntime::entryName());
    std::string Err;
    raw_string_ostream OS(Err);
    if (verifyModule(*M, &OS))
      ADD_FAILURE() << "entry module verify failed: " << OS.str();
    std::string BC;
    raw_string_ostream BOS(BC);
    WriteBitcodeToFile(*M, BOS);
    BOS.flush();
    RepresentativeRuntime::bitcode() = BC;

    for (uint32_t I = 0; I < kCells; ++I) {
      RepresentativeRuntime::rows()[I].gain = 7;
      RepresentativeRuntime::rows()[I].live[0] = 0;
      RepresentativeRuntime::rows()[I].live[1] = 0;
    }

    RepresentativeRuntime::rows()[6].gain = 13;
    RepresentativeRuntime::rows()[7].gain = 13;
    RepresentativeRuntime::rows()[8].gain = 17;
    RepresentativeRuntime::rows()[9].gain = 17;
    RepresentativeRuntime::rows()[10].gain = 23;
    RepresentativeRuntime::rows()[11].gain = 23;
    RepresentativeRuntime::rows()[12].gain = 29;

    ejit_register_period_array("cell", "cfg", RepresentativeRuntime::rows(), kCells);
    ejit_register_symbol("cfg", RepresentativeRuntime::rows());
    ejit_register_symbol("rep_runtime_pause", reinterpret_cast<void *>(&rep_runtime_pause));
#ifdef EJIT_SRE_PGO_VALUE_PROFILE
    ejit_register_symbol("rep_runtime_target", reinterpret_cast<void *>(&rep_runtime_target));
    ejit_register_symbol("rep_runtime_slot", &RuntimeTarget);
#endif
    ejit_register_symbol("__llvm_profile_runtime",
                         &RepresentativeRuntime::profileRuntime());
    ejit_register_bitcode(
        RepresentativeRuntime::entryName(),
        reinterpret_cast<const uint8_t *>(RepresentativeRuntime::bitcode().data()),
        RepresentativeRuntime::bitcode().size());
    ejit_register_funcindex(RepresentativeRuntime::entryName(),
                            &RepresentativeRuntime::funcIndex());

    // The pressure matrix uses twenty separately registered entry functions
    // and a private period-array backing store per entry.  All arrays share
    // the same lifecycle name, so activation semantics remain identical to an
    // AOT wrapper while each entry's effective binding and live stores stay
    // isolated.  Entry zero deliberately gives cell five a different gain to
    // exercise the unequal-member fallback path.
    auto &PressureRows = RepresentativeRuntime::pressureRows();
    auto &PressureNames = RepresentativeRuntime::pressureEntryNames();
    auto &PressureConfigNames = RepresentativeRuntime::pressureConfigNames();
    auto &PressureBitcodes = RepresentativeRuntime::pressureBitcodes();
    auto &PressureFuncIndices = RepresentativeRuntime::pressureFuncIndices();
    for (uint32_t Entry = 0; Entry < kPressureEntries; ++Entry) {
      for (uint32_t Cell = 0; Cell < kCells; ++Cell) {
        CellRow &Row = PressureRows[Entry * kCells + Cell];
        Row.gain = (Entry == 0 && Cell == 5) ? 101u : 7u;
        Row.live[0] = 0;
        Row.live[1] = 0;
      }
      LLVMContext PressureCtx;
      auto PressureModule =
          buildEntryModule(PressureCtx, PressureNames[Entry],
                           PressureConfigNames[Entry]);
      std::string PressureErr;
      raw_string_ostream PressureOS(PressureErr);
      if (verifyModule(*PressureModule, &PressureOS))
        ADD_FAILURE() << "pressure entry module verify failed: "
                      << PressureNames[Entry] << ": " << PressureOS.str();
      std::string PressureBC;
      raw_string_ostream PressureBOS(PressureBC);
      WriteBitcodeToFile(*PressureModule, PressureBOS);
      PressureBOS.flush();
      PressureBitcodes[Entry] = std::move(PressureBC);
      ejit_register_period_array(
          "cell", PressureConfigNames[Entry].c_str(),
          &PressureRows[Entry * kCells], kCells);
      ejit_register_bitcode(
          PressureNames[Entry].c_str(),
          reinterpret_cast<const uint8_t *>(PressureBitcodes[Entry].data()),
          PressureBitcodes[Entry].size());
      ejit_register_funcindex(PressureNames[Entry].c_str(),
                              &PressureFuncIndices[Entry]);
    }
    ejit_register_lifecycle("cell", &RepresentativeRuntime::cellSlot());
    ejit_register_lifecycle("trp", &RepresentativeRuntime::trpSlot());
  });
}

class EJitRepresentativeRuntimeTest : public ::testing::Test {
protected:
  // Some filtered runs omit PlainInitKeepsRepresentativeSharingOff. Do not
  // leave its predecessor's singleton attached for the cross-core suite.
  static void TearDownTestSuite() { ejit_shutdown(); }
  void SetUp() override {
    initRuntimeOnce();
  }
};

// The cross-core tests below use the production host worker entry.  CoreId is
// thread_local, so the worker establishes its own identity; this reset only
// prevents a test's caller identity from leaking into the next test.
struct CrossCoreReset {
  ~CrossCoreReset() { EJitCoreId::resetForTest(); }
};

struct CrossCoreOwnerShutdown {
  EJitSharedTaskPool *Pool = nullptr;
  ~CrossCoreOwnerShutdown() {
    if (Pool)
      Pool->ownerShutdown();
  }
};

void checkRejectedPrivateState(bool FailAdd) {
  LLVMContext Context;
  auto M = std::make_unique<Module>("private-prepared", Context);
  M->setTargetTriple(Triple(sys::getDefaultTargetTriple()));
  IRBuilder<> B(Context);
  auto *Counter = new GlobalVariable(*M, B.getInt32Ty(), false,
                                     GlobalValue::InternalLinkage,
                                     B.getInt32(0), "f.counter");
  auto *F = Function::Create(FunctionType::get(B.getInt32Ty(), false),
                             GlobalValue::ExternalLinkage, "f", *M);
  F->setMetadata(
      "ejit.metadata",
      MDNode::get(
          Context,
          {MDNode::get(Context, {MDString::get(Context, "ejit_entry")})}));
  B.SetInsertPoint(BasicBlock::Create(Context, "entry", F));
  auto *Old = B.CreateLoad(B.getInt32Ty(), Counter);
  Old->setVolatile(true);
  auto *Next = B.CreateAdd(Old, B.getInt32(1));
  B.CreateStore(Next, Counter)->setVolatile(true);
  B.CreateRet(Next);
  std::string BC;
  raw_string_ostream OS(BC);
  WriteBitcodeToFile(*M, OS);
  Config C;
  C.enableRepresentativeSharing = true;
  EJitRuntimeState State;
  auto EngineOrErr = EJitOrcEngine::Create(C, State.getRegistry(), State);
  ASSERT_TRUE(bool(EngineOrErr)) << toString(EngineOrErr.takeError());
  auto Engine = std::move(*EngineOrErr);
  SpecializationContext Spec;
  Spec.fnName = "f";
  Spec.tier = CompileTier::PGOUse;
  Spec.optLevel = OptimizationLevel::L2;
  EJitCodeIdentityScope Scope;
  Scope.source.fill(1);
  Scope.entry = "f";
  Scope.compilerPolicy = "test/independent-prepared";
  Scope.bindingGeneration = 1;
  Engine->setActiveContext(&Spec);
  std::array<void *, 6> Functions{};
  for (unsigned I = 0; I < Functions.size(); ++I) {
    orc::ThreadSafeModule Independent;
    auto Prepared =
        Engine->prepareFinalCode(BC, I + 1, "f", Scope, &Independent);
    ASSERT_FALSE(bool(Prepared));
    EXPECT_EQ(errorToErrorCode(Prepared.takeError()),
              std::make_error_code(std::errc::operation_not_supported));
    ASSERT_TRUE(bool(Independent));
    if (FailAdd && I == 0) {
      Independent.withModuleDo([](Module &M) {
        auto *I32 = Type::getInt32Ty(M.getContext());
        new GlobalVariable(M, I32, false, GlobalValue::ExternalLinkage,
                           ConstantInt::get(I32, 0), "memcpy");
      });
      auto Failure =
          Engine->loadOptimizedModule(std::move(Independent), 1, "f");
      ASSERT_TRUE(bool(Failure));
      consumeError(std::move(Failure));
      auto Retry = Engine->prepareFinalCode(BC, 1, "f", Scope, &Independent);
      ASSERT_FALSE(bool(Retry));
      consumeError(Retry.takeError());
      ASSERT_TRUE(bool(Independent));
    }
    auto Err = Engine->loadOptimizedModule(std::move(Independent), I + 1, "f");
    ASSERT_FALSE(bool(Err)) << toString(std::move(Err));
    auto Address = Engine->lookup(I + 1, "f");
    ASSERT_TRUE(bool(Address)) << toString(Address.takeError());
    Functions[I] = *Address;
#ifdef EJIT_SRE_CODE_POOL
    auto Flush = Engine->flushPendingCode();
    ASSERT_FALSE(bool(Flush)) << toString(std::move(Flush));
    ASSERT_TRUE(Engine->isCodeReady(Functions[I]));
#endif
    EXPECT_EQ(reinterpret_cast<uint32_t (*)()>(Functions[I])(), 1u);
  }
  for (void *Fn : Functions)
    EXPECT_EQ(reinterpret_cast<uint32_t (*)()>(Fn)(), 2u);
  const auto Counts = Engine->pipelineStats();
  EXPECT_EQ(Counts.final, FailAdd ? 7u : 6u);
  EXPECT_EQ(Counts.ordinary, 0u);
  EXPECT_EQ(Counts.independentPrepared, FailAdd ? 7u : 6u);
  EXPECT_EQ(Engine->preparedEmitterStats().codeObjects, 0u);
  Engine->setActiveContext(nullptr);
}

TEST(EJitPreparedRuntime, RejectedPrivateStateEmitsWithoutAnotherPipeline) {
  checkRejectedPrivateState(false);
}

TEST(EJitPreparedRuntime, IndependentAddFailureCanRetrySameKey) {
  checkRejectedPrivateState(true);
}

TEST(EJitPreparedRuntime, UnsupportedAotRegistrationsNeverCreatePrivateCopies) {
  for (bool TLS : {true, false}) {
    LLVMContext Context;
    auto M = std::make_unique<Module>("unsupported-aot-data", Context);
    M->setTargetTriple(Triple(sys::getDefaultTargetTriple()));
    IRBuilder<> B(Context);
    auto *Data = new GlobalVariable(*M, B.getInt32Ty(), false,
                                    GlobalValue::ExternalLinkage, B.getInt32(1),
                                    "aot_data", nullptr,
                                    TLS ? GlobalVariable::GeneralDynamicTLSModel
                                        : GlobalVariable::NotThreadLocal,
                                    TLS ? 0u : 1u);
    auto *F = Function::Create(FunctionType::get(B.getInt32Ty(), false),
                               GlobalValue::ExternalLinkage, "f", *M);
    B.SetInsertPoint(BasicBlock::Create(Context, "entry", F));
    B.CreateRet(B.CreateLoad(B.getInt32Ty(), Data));
    std::string BC;
    raw_string_ostream OS(BC);
    WriteBitcodeToFile(*M, OS);
    Config C;
    C.enableRepresentativeSharing = true;
    EJitRuntimeState State;
    auto EngineOrErr = EJitOrcEngine::Create(C, State.getRegistry(), State);
    ASSERT_TRUE(bool(EngineOrErr)) << toString(EngineOrErr.takeError());
    auto Engine = std::move(*EngineOrErr);
    uint32_t Original = 7;
    Engine->addUserSymbol("aot_data", &Original);
    SpecializationContext Spec;
    Spec.fnName = "f";
    Spec.tier = CompileTier::PGOUse;
    Engine->setActiveContext(&Spec);
    auto Err = Engine->loadBitcodeModule(BC, 1, "f");
    ASSERT_TRUE(bool(Err));
    consumeError(std::move(Err));
    EJitCodeIdentityScope Scope;
    Scope.source.fill(1);
    Scope.entry = "f";
    Scope.compilerPolicy = "test/unsupported-aot-data";
    Scope.bindingGeneration = 1;
    EJitCandidateDirectory Directory;
    auto Candidate = Engine->classifyCandidate(BC, Spec, Directory, Scope);
    ASSERT_FALSE(bool(Candidate));
    consumeError(Candidate.takeError());
    orc::ThreadSafeModule Independent;
    auto Final = Engine->prepareFinalCode(BC, 1, "f", Scope, &Independent);
    ASSERT_FALSE(bool(Final));
    consumeError(Final.takeError());
    EXPECT_FALSE(Independent);
    EXPECT_EQ(Engine->pipelineStats().candidate, 0u);
    EXPECT_EQ(Engine->pipelineStats().final, 0u);
    EXPECT_EQ(Engine->pipelineStats().ordinary, 0u);
  }
}

bool crossCoreHostCodeAlreadyExecutable(void *, const void *) { return true; }

bool crossCoreRoutingStatus(EJitCompileOrGetStatus Status) {
  return Status == EJitCompileOrGetStatus::EnqueuedPending ||
         Status == EJitCompileOrGetStatus::AlreadyPending ||
         Status == EJitCompileOrGetStatus::PgoAdmissionDeferred ||
         Status == EJitCompileOrGetStatus::CacheHit;
}

void registerCrossCoreOwnerSymbols(EJitCompileDriver &Owner) {
  Owner.registerSymbol("cfg", RepresentativeRuntime::rows());
  Owner.registerSymbol("rep_runtime_pause",
                       reinterpret_cast<void *>(&rep_runtime_pause));
  // This symbol is deliberately not referenced by the registered bitcode.
  // It exercises the real owner symbol table without entering the effective
  // binding set, so an unrelated registration cannot split an equal group.
  static uint32_t UnrelatedRegisteredSymbol = 0;
  Owner.registerSymbol("rep_runtime_unrelated_registered_symbol",
                       &UnrelatedRegisteredSymbol);
#ifdef EJIT_SRE_PGO_VALUE_PROFILE
  using InstrumentTargetFn = void (*)(uint64_t, void *, uint32_t);
  Owner.registerSymbol("rep_runtime_target",
                       reinterpret_cast<void *>(&rep_runtime_target));
  Owner.registerSymbol("rep_runtime_slot", &RuntimeTarget);
  Owner.registerSymbol(
      "__llvm_profile_instrument_target",
      reinterpret_cast<void *>(static_cast<InstrumentTargetFn>(
          &__llvm_profile_instrument_target)));
  Owner.registerSymbol(
      "__llvm_profile_instrument_memop",
      reinterpret_cast<void *>(&__llvm_profile_instrument_memop));
  Owner.registerSymbol("ejit_vp_record_scalar",
                       reinterpret_cast<void *>(&ejit_vp_record_scalar));
  Owner.registerSymbol(
      "ejit_vp_record_scalar_session",
      reinterpret_cast<void *>(&ejit_vp_record_scalar_session));
#endif
  Owner.registerSymbol("__llvm_profile_runtime",
                       &RepresentativeRuntime::profileRuntime());
}

/// The V1 gate: the opt-in is accepted only for Async + normal online PGO.
TEST_F(EJitRepresentativeRuntimeTest,
       InitRejectsRepresentativeSharingWithPgoOff) {
  // Real init rejection preserves the staged registrations for the next test.
  ejit_config_t Off{};
  Off.compileMode = EJIT_COMPILE_OFF;
  EXPECT_EQ(ejit_init_representative(&Off), EJIT_ERR_INVALID_PARAM);
  EXPECT_EQ(ejit_representative_test_pool(), nullptr);
  for (bool Audit : {false, true}) {
    Config C;
    C.enableRepresentativeSharing = true;
    C.compileMode = CompileMode::Async;
    C.enablePgo = false;
    C.enableProfileAudit = Audit;
    EJit Rejected(C);
    EXPECT_TRUE(Rejected.initFailed());
    EXPECT_EQ(Rejected.initError().code, EJIT_ERR_INVALID_PARAM);
    EXPECT_EQ(Rejected.compileDriver(), nullptr);
  }
  for (CompileMode Mode : {CompileMode::Off, CompileMode::Async}) {
    Config C;
    C.enableRepresentativeSharing = true;
    C.compileMode = Mode;
    C.enablePgo = true;
    C.enableProfileAudit = true;
    if (Mode == CompileMode::Async)
      C.representativeIdleTimeoutTicks = 0;
    EJit Rejected(C);
    EXPECT_TRUE(Rejected.initFailed());
    EXPECT_EQ(Rejected.initError().code, EJIT_ERR_INVALID_PARAM);
    EXPECT_EQ(Rejected.compileDriver(), nullptr);
  }
  EJitGroupAdmissionPolicy Policy;
  Policy.pgoEnabled = false;
  Policy.asyncService = true;
  Policy.normalOnlinePgo = true;
  Policy.dispatchQuota = kQuota;
  EXPECT_EQ(EJitRepresentativeGroupRegistry::admissionReject(Policy),
            EJitGroupAdmitReject::PgoDisabled);

  Policy.pgoEnabled = true;
  Policy.asyncService = false;
  EXPECT_EQ(EJitRepresentativeGroupRegistry::admissionReject(Policy),
            EJitGroupAdmitReject::NotAsync);

  Policy.asyncService = true;
  Policy.normalOnlinePgo = false;
  EXPECT_EQ(EJitRepresentativeGroupRegistry::admissionReject(Policy),
            EJitGroupAdmitReject::AuditOnly);

  Policy.normalOnlinePgo = true;
  Policy.modeChangeInFlight = true;
  EXPECT_EQ(EJitRepresentativeGroupRegistry::admissionReject(Policy),
            EJitGroupAdmitReject::ModeChangeInFlight);

  Policy.modeChangeInFlight = false;
  Policy.dispatchQuota = 0;
  EXPECT_EQ(EJitRepresentativeGroupRegistry::admissionReject(Policy),
            EJitGroupAdmitReject::ZeroQuota);
}

TEST_F(EJitRepresentativeRuntimeTest,
       TypedRepresentativeDiagnosticsKeepOutcomeAndReasonDistinct) {
  EXPECT_EQ(EJitCompileDriver::candidateDiagReasonForTest(
                "candidate directory budget exhausted"),
            EJitRepresentativeDiagReason::GroupBudget);
  EXPECT_EQ(EJitCompileDriver::candidateDiagOutcomeForTest(
                "candidate directory budget exhausted"),
            EJitRepresentativeDiagOutcome::Deferred);

  EXPECT_EQ(EJitCompileDriver::candidateDiagReasonForTest(
                "external binding is missing"),
            EJitRepresentativeDiagReason::Binding);
  EXPECT_EQ(EJitCompileDriver::candidateDiagOutcomeForTest(
                "external binding is missing"),
            EJitRepresentativeDiagOutcome::Failure);

  EXPECT_EQ(EJitCompileDriver::candidateDiagReasonForTest(
                "TLS cannot be shared by absolute binding"),
            EJitRepresentativeDiagReason::TLS);
  EXPECT_EQ(EJitCompileDriver::candidateDiagOutcomeForTest(
                "TLS cannot be shared by absolute binding"),
            EJitRepresentativeDiagOutcome::Independent);

  EXPECT_EQ(EJitCompileDriver::candidateDiagReasonForTest(
                "module contains address-observable private state"),
            EJitRepresentativeDiagReason::PrivateState);
  EXPECT_EQ(EJitCompileDriver::candidateDiagOutcomeForTest(
                "module contains address-observable private state"),
            EJitRepresentativeDiagOutcome::Independent);

  EXPECT_EQ(EJitCompileDriver::publishDiagOutcomeForTest(
                EJitPublishOutcome::AlreadyPublished),
            EJitRepresentativeDiagOutcome::Pending);
  EXPECT_EQ(EJitCompileDriver::publishDiagOutcomeForTest(
                EJitPublishOutcome::RetainedBundleBudget),
            EJitRepresentativeDiagOutcome::Deferred);
  EXPECT_EQ(EJitCompileDriver::publishDiagOutcomeForTest(
                EJitPublishOutcome::InvalidBundle),
            EJitRepresentativeDiagOutcome::Failure);
}

TEST_F(EJitRepresentativeRuntimeTest,
       InitAllowsOnlinePgoWithBuildDefaultAuditDiagnostics) {
#if defined(EJIT_SRE_PGO_BRANCH_AUDIT) && defined(EJIT_DIAG_ENABLE)
  EXPECT_TRUE(Config{}.enableProfileAudit);
#else
  EXPECT_FALSE(Config{}.enableProfileAudit);
#endif
  ejit_config_t Cfg{};
  Cfg.compileMode = EJIT_COMPILE_ASYNC;
  ASSERT_EQ(ejit_init_representative(&Cfg), EJIT_OK);
  ejit_representative_stats_t Stats{};
  ASSERT_EQ(ejit_representative_get_stats(&Stats), EJIT_OK);
  EXPECT_EQ(Stats.active, 1u);
  EXPECT_EQ(Stats.groups, 0u);
  auto *Pool = static_cast<EJitSharedTaskPool *>(ejit_representative_test_pool());
  ASSERT_NE(Pool, nullptr);
  EXPECT_EQ(Pool->pendingCount(), 0u);
  // Keep the one staged registration set for the generated-code tests below.
}

namespace {

/// The real business entry: exactly the call the AOT wrapper makes. Returns the
/// resolve status and captures the granted pointer / read token.
ejit_status_t entryCallFor(uint32_t funcIndex, uint32_t cell, uint32_t trp,
                            void **outFn, uint32_t *outBucket);

ejit_status_t entryCall(uint32_t cell, uint32_t trp, void **outFn,
                        uint32_t *outBucket) {
  return entryCallFor(RepresentativeRuntime::funcIndex(), cell, trp, outFn,
                      outBucket);
}

ejit_status_t entryCallFor(uint32_t funcIndex, uint32_t cell, uint32_t trp,
                            void **outFn, uint32_t *outBucket) {
  ejit_dim_pair_t Dims[2] = {{RepresentativeRuntime::cellSlot(), cell},
                             {RepresentativeRuntime::trpSlot(), trp}};
  *outFn = nullptr;
  *outBucket = 0;
  return ejit_taskpool_compile_or_get(funcIndex, Dims, 2, outFn, outBucket);
}

// AOT reference and observable store check; callers still own the read token.
void executeAndCheckRows(CellRow *Rows, void *Fn, uint32_t Cell,
                         uint32_t Trp, uint32_t X,
                         const uint32_t *Bound = nullptr,
                         uint32_t ExtraResult = 0) {
  auto &Row = Rows[Cell];
  const uint32_t Before = Row.live[Trp];
  uint32_t Expected = Before + (X > Row.gain ? X * Row.gain : X + Row.gain)
                            + X * (X - 1) / 2;
#ifdef EJIT_SRE_PGO_VALUE_PROFILE
  Expected += X * 5 + 10;
#endif
  if (Bound) {
    using Entry = uint32_t (*)(uint64_t, uint64_t, uint32_t, const uint32_t *);
    EXPECT_EQ(reinterpret_cast<Entry>(Fn)(Cell, Trp, X, Bound),
              Expected + Cell + *Bound + ExtraResult);
  } else {
    using Entry = uint32_t (*)(uint64_t, uint64_t, uint32_t);
    EXPECT_EQ(reinterpret_cast<Entry>(Fn)(Cell, Trp, X), Expected + Cell);
  }
  EXPECT_EQ(Row.live[Trp], Expected);
}

void executeAndCheck(void *Fn, uint32_t Cell, uint32_t Trp, uint32_t X) {
  executeAndCheckRows(RepresentativeRuntime::rows(), Fn, Cell, Trp, X);
}

void releaseIfHeld(uint32_t status, uint32_t bucket) {
  if (status == EJIT_OK)
    ejit_taskpool_release_read(bucket);
}

} // namespace

/// The production-path acceptance: ONE entry, six legal cells, ONE
/// representative Tier-1 whose 64 real granted dispatches freeze the group
/// quota once, and ONE shared Tier-2 object that every member resolves through
/// its own real PGOUse consumption of the group's published bundle.
TEST_F(EJitRepresentativeRuntimeTest,
       SixCellsShareOneRepresentativeTier1AndOneSharedTier2) {
  auto AwaitGrant = [](uint32_t Cell, void **Fn, uint32_t *Bucket) {
    ejit_status_t S = EJIT_PENDING;
    for (unsigned Try = 0; Try != 4000; ++Try) {
      S = entryCall(Cell, 1, Fn, Bucket);
      if (S != EJIT_PENDING)
        break;
      releaseIfHeld(S, *Bucket);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return S;
  };
  auto AwaitCount = [](uint32_t Group, uint64_t Count,
                       ejit_representative_stats_t &Stats) {
    for (unsigned Try = 0; Try != 4000; ++Try) {
      if (ejit_representative_get_group_stats(Group, &Stats) != EJIT_OK)
        return false;
      if (Stats.representativeDispatchCount == Count)
        return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
  };
  // The representative is the FIRST legal arrival, not a hardcoded cell 0: cell
  // 1 arrives first on purpose.
  ejit_config_t Cfg{};
  Cfg.compileMode = EJIT_COMPILE_ASYNC;
  ASSERT_EQ(ejit_init_representative(&Cfg), EJIT_OK)
      << "ejit_init_representative must accept Async + normal online PGO";
  // INFO retains group/bundle/audit events without serializing every dispatch
  // through stdout during the following concurrent pressure tests.
  ejit_set_log_level(EJIT_LOG_INFO);

  auto *ModePool = static_cast<EJitSharedTaskPool *>(ejit_representative_test_pool());
  ASSERT_NE(ModePool, nullptr);
  EXPECT_EQ(ModePool->pgoSampleInterval(), 10u);
  EXPECT_EQ(ModePool->getSharedMode(), EJitCompileMode::Async);
  EXPECT_EQ(ModePool->pendingCount(), 0u);

  ASSERT_EQ(ejit_activate("cell", 0), EJIT_OK);
  ASSERT_EQ(ejit_activate("cell", 1), EJIT_OK);
  ASSERT_EQ(ejit_activate("cell", 2), EJIT_OK);
  ASSERT_EQ(ejit_activate("cell", 3), EJIT_OK);
  ASSERT_EQ(ejit_activate("cell", 4), EJIT_OK);
  ASSERT_EQ(ejit_activate("cell", 5), EJIT_OK);
  ASSERT_EQ(ejit_activate("trp", 1), EJIT_OK);

  // Registration sanity: the SAME process-global funcIndex the wrapper would
  // bake into its request must resolve this entry's bitcode.
  {
    ejit_representative_stats_t Probe{};
    (void)ejit_representative_get_stats(&Probe);
    EXPECT_EQ(Probe.active, 1u)
        << "the representative opt-in must really drive this runtime; "
           "funcIndex=" << RepresentativeRuntime::funcIndex()
        << " cellSlot=" << RepresentativeRuntime::cellSlot()
        << " trpSlot=" << RepresentativeRuntime::trpSlot();
  }

  // ---- the representative's own Tier-1 request enters the real queue ----
  void *Fn = nullptr;
  uint32_t Bucket = 0;
  const ejit_status_t FirstStatus = entryCall(1, 1, &Fn, &Bucket);
  EXPECT_NE(FirstStatus, EJIT_ERR_INVALID_PARAM);
  // The worker is running in Async mode, so the first resolve either already
  // carries the Instrumented pointer or reports it pending; both mean the
  // request went through the real admission path.
  EXPECT_TRUE(FirstStatus == EJIT_OK || FirstStatus == EJIT_PENDING)
      << "status=" << FirstStatus;
  if (FirstStatus == EJIT_OK && Fn)
    executeAndCheck(Fn, 1, 1, 11);
  releaseIfHeld(FirstStatus, Bucket);

  // ---- settle the queued Instrumented compile (production worker) ----
  void *T1Fn = FirstStatus == EJIT_OK ? Fn : nullptr;
  for (unsigned Attempt = 0; Attempt < 4000 && !T1Fn; ++Attempt) {
    void *DispatchFn = nullptr;
    uint32_t DispatchBucket = 0;
    const ejit_status_t S = entryCall(1, 1, &DispatchFn, &DispatchBucket);
    if (S == EJIT_OK && DispatchFn) {
      T1Fn = DispatchFn;
      executeAndCheck(DispatchFn, 1, 1, 11);
    }
    releaseIfHeld(S, DispatchBucket);
    if (!T1Fn) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  }
  ASSERT_NE(T1Fn, nullptr)
      << "the representative's real Instrumented Tier-1 must be published by "
         "the production compile path";

  // Every non-representative is classified by the worker before admission.
  // All five stay on AOT and join without a private T1 or sample quota.
  uint32_t Joined = 0;
  for (uint32_t Cell : {0u, 2u, 3u, 4u, 5u}) {
    ejit_representative_stats_t St{};
    for (unsigned Attempt = 0; Attempt < 4000; ++Attempt) {
      void *F = nullptr;
      uint32_t B = 0;
      const auto S = entryCall(Cell, 1, &F, &B);
      EXPECT_EQ(F, nullptr);
      releaseIfHeld(S, B);
      EXPECT_EQ(ejit_representative_get_stats(&St), EJIT_OK);
      if (St.waitersJoined == Joined + 1) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_EQ(St.waitersJoined, ++Joined);
  }

  // Fail one real worker T2 compile before capture. The normal closed-quota
  // lookup must enqueue the retry without granting another T1 execution.
  ASSERT_EQ(ejit_representative_test_fail_next_tier2(), EJIT_OK);
  ASSERT_EQ(ejit_representative_test_fail_member_tier2(1), EJIT_OK);
  EJitSharedDiagnostics RetryBefore{};
  auto *RetryPool = static_cast<EJitSharedTaskPool *>(ejit_representative_test_pool());
  ASSERT_NE(RetryPool, nullptr);
  RetryPool->getDiagnostics(RetryBefore);
  RetryPool->failNextTier2QueuePushForTest();

  // ---- 64 REAL granted Tier-1 dispatches through the real entry ----
  uint32_t Granted = 1; // the settle call above was one granted dispatch
  for (uint32_t I = 1; I < kQuota; ++I) {
    void *DispatchFn = nullptr;
    uint32_t DispatchBucket = 0;
    const ejit_status_t S = AwaitGrant(1, &DispatchFn, &DispatchBucket);
    ASSERT_EQ(S, EJIT_OK) << "granted dispatch " << I << " status=" << S;
    ASSERT_NE(DispatchFn, nullptr) << "dispatch " << I;
    EXPECT_EQ(DispatchFn, T1Fn)
        << "every granted dispatch must resolve to the ONE representative "
           "Tier-1 object";
    if (I == kQuota - 1) {
      PauseLast.store(true, std::memory_order_release);
      std::thread Last([&] {
        // CoreId is thread_local on the host; generated-code execution must
        // declare the owner context instead of inheriting the caller's id.
        EJitCoreId::setCurrentForTest(6);
        executeAndCheck(DispatchFn, 1, 1, 3);
      });
      const auto Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
      while (!LastEntered.load(std::memory_order_acquire) &&
             std::chrono::steady_clock::now() < Deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      EXPECT_TRUE(LastEntered.load(std::memory_order_acquire));
      // T1 is inside generated code with its original read token still live.
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      ejit_representative_stats_t During{};
      EXPECT_EQ(ejit_representative_get_stats(&During), EJIT_OK);
      EXPECT_EQ(During.bundlePublications, 0u);
      ResumeLast.store(true, std::memory_order_release);
      Last.join();
      PauseLast.store(false, std::memory_order_release);
    } else {
      executeAndCheck(DispatchFn, 1, 1, I < 48 ? 11 : 3);
    }
    ++Granted;
    releaseIfHeld(S, DispatchBucket);
  }
  EXPECT_EQ(Granted, kQuota)
      << "the group quota must be met by the representative ALONE";

  // The production diagnostics must already agree with the real dispatches.
  {
    ejit_representative_stats_t St{};
    ASSERT_TRUE(AwaitCount(0, kQuota, St));
    ASSERT_EQ(ejit_representative_get_stats(&St), EJIT_OK);
    EXPECT_EQ(St.active, 1u) << "the opt-in must really drive the runtime";
    EXPECT_EQ(St.groups, 1u);
    EXPECT_EQ(St.representativesElected, 1u);
    EXPECT_EQ(St.representativeDispatches, kQuota)
        << "the pool's committed-dispatch hook must own the group quota";
    EXPECT_EQ(St.representativeDispatchCount, kQuota);
    EXPECT_EQ(St.representativeDispatchLimit, kQuota);
    EXPECT_EQ(St.logicalRequests, kQuota);
  }

  // The 64th real dispatch closed the admission and armed the Tier-2 request.
  // Drive the real queue until the shared Tier-2 is published.
  void *T2Fn = nullptr;
  for (unsigned Attempt = 0; Attempt < 4000 && !T2Fn; ++Attempt) {
    void *F = nullptr;
    uint32_t B = 0;
    const ejit_status_t S = entryCall(1, 1, &F, &B);
    if (S == EJIT_OK && F) {
      if (F != T1Fn) T2Fn = F;
      executeAndCheck(F, 1, 1, 9);
    }
    releaseIfHeld(S, B);
    if (!T2Fn) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  }
  {
    ejit_representative_stats_t St{};
    (void)ejit_representative_get_stats(&St);
    EXPECT_EQ(St.bundlePublications, 1u)
        << "the real Tier-2 request must publish the group bundle once "
           "(bundlesPublished="
        << St.bundlesPublished << " groups=" << St.groups
        << " pending=" << ejit_taskpool_pending_count() << ")";
    EXPECT_EQ(St.bundleDispatchCount, kQuota);
    EXPECT_EQ(St.bundleDispatchLimit, kQuota);
  }
  EXPECT_NE(T2Fn, nullptr)
      << "the real Tier-2 request must publish the shared final object";
  EXPECT_NE(T2Fn, T1Fn) << "Tier-1 and Tier-2 provenance must stay distinct";

  // Read the production frozen profile, not a synthetic writer input.
  size_t ProfileSize = 0;
  ASSERT_EQ(ejit_representative_copy_profile(nullptr, 0, &ProfileSize), EJIT_OK);
  ASSERT_GT(ProfileSize, 0u);
  std::string Profile(ProfileSize, '\0');
  ASSERT_EQ(ejit_representative_copy_profile(&Profile[0], Profile.size(),
                                             &ProfileSize), EJIT_OK);
  auto Reader = IndexedInstrProfReader::create(MemoryBuffer::getMemBufferCopy(Profile));
  ASSERT_TRUE(static_cast<bool>(Reader)) << toString(Reader.takeError());
  unsigned Records = 0;
  for (const auto &Record : **Reader) {
    ++Records;
    EXPECT_EQ(Record.Name, RepresentativeRuntime::entryName());
    std::vector<uint64_t> Counts = Record.Counts;
    std::sort(Counts.begin(), Counts.end());
    for (uint64_t C : Counts) llvm::outs() << "frozen edge counter=" << C << "\n";
    // IR-PGO stores hot edge, entry, and loop backedge. Cold is entry-hot:
    // 64-48=16, including the final call; backedges are 48*10 + 16*2=512.
    EXPECT_EQ(Counts, (std::vector<uint64_t>{48, 64, 512}));
#ifdef EJIT_SRE_PGO_VALUE_PROFILE
    ASSERT_EQ(Record.getNumValueSites(IPVK_IndirectCallTarget), 1u);
    ASSERT_EQ(Record.getNumValueSites(IPVK_MemOPSize), 1u);
    auto IC = Record.getValueArrayForSite(IPVK_IndirectCallTarget, 0);
    ASSERT_EQ(IC.size(), 1u);
    EXPECT_EQ(IC[0].Count, 64u);
    EXPECT_EQ(IC[0].Value, IndexedInstrProf::ComputeHash("rep_runtime_target"));
    auto Mem = Record.getValueArrayForSite(IPVK_MemOPSize, 0);
    ASSERT_EQ(Mem.size(), 2u);
    EXPECT_EQ(Mem[0].Value, 44u);
    EXPECT_EQ(Mem[0].Count, 48u);
    EXPECT_EQ(Mem[1].Value, 12u);
    EXPECT_EQ(Mem[1].Count, 16u);
#endif
  }
  EXPECT_EQ(Records, 1u);
  EXPECT_FALSE((*Reader)->hasError());
#ifdef EJIT_SRE_PGO_VALUE_PROFILE
  ejit_vp_stats_t VP{};
  ASSERT_EQ(ejit_vp_get_stats(&VP), EJIT_OK);
  EXPECT_EQ(VP.merges, 1u);
  EXPECT_EQ(VP.icValueSites, 1u);
  EXPECT_EQ(VP.memopValueSites, 1u);
  EXPECT_EQ(VP.scalarValueSites, 1u);
  size_t ScalarBytes = 0;
  ASSERT_EQ(ejit_representative_copy_scalar_profile(nullptr, 0, &ScalarBytes), EJIT_OK);
  ASSERT_EQ(ScalarBytes, sizeof(PgoScalarSite));
  PgoScalarSite Scalar{};
  ASSERT_EQ(ejit_representative_copy_scalar_profile(&Scalar, sizeof(Scalar), &ScalarBytes), EJIT_OK);
  EXPECT_EQ(Scalar.total, 64u);
  EXPECT_EQ(Scalar.topCount, 48u);
  EXPECT_EQ(Scalar.topValue, 11u);
  EXPECT_EQ(Scalar.funcHash, IndexedInstrProf::ComputeHash(RepresentativeRuntime::entryName()));
#endif

  // Owner scheduling must finish waiting members even without another member
  // dispatch. A completed final read releases each retained candidate borrow.
  for (unsigned A = 0; A < 4000; ++A) {
    ejit_representative_stats_t St{};
    ASSERT_EQ(ejit_representative_get_stats(&St), EJIT_OK);
    if (St.sharedPhysicalReuses == 5) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  {
    ejit_representative_stats_t St{};
    ASSERT_EQ(ejit_representative_get_stats(&St), EJIT_OK);
    EXPECT_EQ(St.sharedPhysicalReuses, 5u);
  }

  for (unsigned A = 0; A < 4000 && RetryPool->liveRequestAttemptCount(); ++A)
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  EXPECT_EQ(RetryPool->liveRequestAttemptCount(), 0u);
  EJitSharedDiagnostics RetryAfter{};
  RetryPool->getDiagnostics(RetryAfter);
  EXPECT_EQ(RetryAfter.compileFailed, RetryBefore.compileFailed + 2);
  EXPECT_EQ(RetryAfter.queueFull, RetryBefore.queueFull + 1);

  // ---- every member now consumes the SAME published bundle ----
  //
  // Each member must pass the production final-IR and binding comparison.
  for (uint32_t Cell : {0u, 2u, 3u, 4u, 5u}) {
    void *MemberFn = nullptr;
    for (unsigned Attempt = 0; Attempt < 4000 && !MemberFn; ++Attempt) {
      void *F = nullptr;
      uint32_t B = 0;
      const ejit_status_t S = entryCall(Cell, 1, &F, &B);
      if (S == EJIT_OK && F) {
        MemberFn = F;
        executeAndCheck(F, Cell, 1, Cell + 2);
      }
      releaseIfHeld(S, B);
      if (!MemberFn) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
    }
    ASSERT_NE(MemberFn, nullptr)
        << "member cell " << Cell
        << " must resolve through the real pool after publication";
    EXPECT_EQ(MemberFn, T2Fn)
        << "equal final IR and bindings must reuse physical T2 for cell " << Cell;
  }

  // The production diagnostics, read AFTER the members consumed the profile:
  // exactly ONE group, five waiters, ONE published bundle, and one physical
  // object shared by six separately dispatched logical members.
  {
    ejit_representative_stats_t St{};
    ASSERT_EQ(ejit_representative_get_stats(&St), EJIT_OK);
    EXPECT_EQ(St.groups, 1u);
    EXPECT_EQ(St.representativesElected, 1u);
    EXPECT_EQ(St.waitersJoined, 5u)
        << "the five non-representatives must join as waiters";
    EXPECT_EQ(St.bundlePublications, 1u)
        << "the immutable bundle must be published exactly once";
    EXPECT_EQ(St.bundleDispatchCount, kQuota);
    EXPECT_EQ(St.bundleDispatchLimit, kQuota);
    EXPECT_EQ(St.bundleGeneration, 1u);
    EXPECT_EQ(St.representativeDispatchCount, kQuota);
    EXPECT_EQ(St.sharedPhysicalReuses, 5u);
    EXPECT_EQ(St.physicalCodeObjects, 1u);
  }
  // Same entry, different may_const prefix: a SECOND sampling group.
  ASSERT_EQ(ejit_activate("cell", 6), EJIT_OK);
  ASSERT_EQ(ejit_activate("cell", 7), EJIT_OK);
  void *SecondT1 = nullptr;
  for (unsigned Attempt = 0; Attempt < 4000 && !SecondT1; ++Attempt) {
    void *F = nullptr;
    uint32_t B = 0;
    const auto S = entryCall(6, 1, &F, &B);
    if (S == EJIT_OK && F) {
      SecondT1 = F;
      executeAndCheck(F, 6, 1, 19);
    }
    releaseIfHeld(S, B);
    if (!SecondT1) std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  ASSERT_NE(SecondT1, nullptr);
  EXPECT_NE(SecondT1, T1Fn);
  ejit_representative_stats_t Second{};
  for (unsigned Attempt = 0; Attempt < 4000; ++Attempt) {
    void *F = nullptr;
    uint32_t B = 0;
    const auto S = entryCall(7, 1, &F, &B);
    EXPECT_EQ(F, nullptr);
    releaseIfHeld(S, B);
    ASSERT_EQ(ejit_representative_get_group_stats(1, &Second), EJIT_OK);
    if (Second.waitersLive == 1u) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  EXPECT_EQ(Second.waitersLive, 1u);
  EXPECT_EQ(Second.bundlePublications, 1u); // only the first group is frozen
  for (uint32_t I = 1; I < kQuota; ++I) {
    void *F = nullptr;
    uint32_t B = 0;
    auto S = AwaitGrant(6, &F, &B);
    ASSERT_EQ(S, EJIT_OK);
    EXPECT_EQ(F, SecondT1);
    executeAndCheck(F, 6, 1, I < 16 ? 19 : 5);
    releaseIfHeld(S, B);
    // Group one stays executable without reopening its profile or quota.
    S = entryCall(1, 1, &F, &B);
    ASSERT_EQ(S, EJIT_OK);
    EXPECT_EQ(F, T2Fn);
    executeAndCheck(F, 1, 1, 7);
    releaseIfHeld(S, B);
  }
  void *SecondT2 = nullptr;
  for (uint32_t Cell : {6u, 7u}) {
    void *Resolved = nullptr;
    for (unsigned Attempt = 0; Attempt < 4000 && !Resolved; ++Attempt) {
      void *F = nullptr;
      uint32_t B = 0;
      const auto S = entryCall(Cell, 1, &F, &B);
      if (S == EJIT_OK && F) {
        EXPECT_NE(F, SecondT1);
        Resolved = F;
        executeAndCheck(F, Cell, 1, Cell + 2);
      }
      releaseIfHeld(S, B);
      if (!Resolved) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_NE(Resolved, nullptr);
    if (!SecondT2) SecondT2 = Resolved;
    EXPECT_EQ(Resolved, SecondT2);
    EXPECT_NE(Resolved, T2Fn); // unequal final IR never aliases group one
  }
  ASSERT_EQ(ejit_representative_get_group_stats(1, &Second), EJIT_OK);
  ejit_representative_stats_t First{};
  ASSERT_EQ(ejit_representative_get_stats(&First), EJIT_OK);
  EXPECT_EQ(Second.groups, 2u);
  EXPECT_EQ(Second.bundlePublications, 2u);
  EXPECT_EQ(Second.physicalCodeObjects, 2u);
  EXPECT_EQ(Second.sharedPhysicalReuses, 6u);
  EXPECT_EQ(Second.representativeDispatches, 128u);
  EXPECT_EQ(First.representativeDispatchCount, 64u);
  EXPECT_EQ(Second.representativeDispatchCount, 64u);
  EXPECT_NE(First.representativeSamplingSessionId, Second.representativeSamplingSessionId);
  EXPECT_NE(First.representativeAttemptToken, Second.representativeAttemptToken);
  EXPECT_NE(First.bundleQuotaEnd, Second.bundleQuotaEnd);
  for (uint32_t Group : {0u, 1u}) {
    size_t Size = 0;
    ASSERT_EQ(ejit_representative_copy_group_profile(Group, false, nullptr, 0, &Size), EJIT_OK);
    std::string Data(Size, '\0');
    ASSERT_EQ(ejit_representative_copy_group_profile(Group, false, &Data[0], Data.size(), &Size), EJIT_OK);
    if (Group == 0) EXPECT_EQ(Data, Profile); // immutable across the second session
    auto R = IndexedInstrProfReader::create(MemoryBuffer::getMemBufferCopy(Data));
    ASSERT_TRUE(static_cast<bool>(R)) << toString(R.takeError());
    for (const auto &Rec : **R) {
      auto Counts = Rec.Counts;
      std::sort(Counts.begin(), Counts.end());
      EXPECT_EQ(Counts, Group == 0 ? (std::vector<uint64_t>{48,64,512})
                                 : (std::vector<uint64_t>{16,64,480}));
#ifdef EJIT_SRE_PGO_VALUE_PROFILE
      auto IC = Rec.getValueArrayForSite(IPVK_IndirectCallTarget, 0);
      ASSERT_EQ(IC.size(), 1u);
      EXPECT_EQ(IC[0].Count, 64u);
      auto Mem = Rec.getValueArrayForSite(IPVK_MemOPSize, 0);
      ASSERT_EQ(Mem.size(), 2u);
      EXPECT_EQ(Mem[0].Value, Group == 0 ? 44u : 20u);
      EXPECT_EQ(Mem[0].Count, 48u);
      EXPECT_EQ(Mem[1].Value, Group == 0 ? 12u : 76u);
      EXPECT_EQ(Mem[1].Count, 16u);
#endif
    }
#ifdef EJIT_SRE_PGO_VALUE_PROFILE
    PgoScalarSite Scalar{};
    ASSERT_EQ(ejit_representative_copy_group_profile(Group, true, &Scalar, sizeof(Scalar), &Size), EJIT_OK);
    EXPECT_EQ(Scalar.total, 64u);
    EXPECT_EQ(Scalar.topCount, 48u);
    EXPECT_EQ(Scalar.topValue, Group == 0 ? 11u : 5u);
#endif
  }

  // Cancel a real, partially sampled third representative through the pool.
  // Its replacement must use a fresh collector and exactly 64 new executions.
  ASSERT_EQ(ejit_activate("cell", 8), EJIT_OK);
  ASSERT_EQ(ejit_activate("cell", 9), EJIT_OK);
  auto *Pool = static_cast<EJitSharedTaskPool *>(ejit_representative_test_pool());
  ASSERT_NE(Pool, nullptr);
  uint64_t CancelToken = 0;
  uint32_t CancelBucket = kEJitSharedCacheBuckets;
  void *CancelledT1 = nullptr;
  for (unsigned A = 0; A < 4000 && !CancelledT1; ++A) {
    void *F = nullptr; uint32_t B = 0;
    auto S = entryCall(8, 1, &F, &B);
    if (S == EJIT_OK && F) {
      CancelledT1 = F;
      CancelBucket = B;
      // The real sampling read token pins this slot in either build variant.
      EXPECT_LT(B, kEJitSharedCacheBuckets);
      if (B < kEJitSharedCacheBuckets)
        for (const auto &Slot : Pool->state()->buckets[B].slots)
          if (Slot.fnPtr.loadAcquire() == reinterpret_cast<uintptr_t>(F))
            CancelToken = Slot.attemptToken;
    }
    if (!CancelledT1) releaseIfHeld(S, B);
    if (!CancelledT1) std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  ASSERT_NE(CancelledT1, nullptr);
  ASSERT_NE(CancelToken, 0u);
  ejit_representative_stats_t BeforeCancel{};
  ASSERT_TRUE(AwaitCount(2, 1, BeforeCancel));
  EXPECT_EQ(BeforeCancel.representativeDispatchCount, 1u);
  PauseLast.store(true, std::memory_order_release);
  LastEntered.store(false, std::memory_order_release);
  ResumeLast.store(false, std::memory_order_release);
  std::thread OldExecution([&] {
    EJitCoreId::setCurrentForTest(6);
    executeAndCheck(CancelledT1, 8, 1, 27);
  });
  const auto CancelDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!LastEntered.load(std::memory_order_acquire) &&
         std::chrono::steady_clock::now() < CancelDeadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  EXPECT_TRUE(LastEntered.load(std::memory_order_acquire));
  std::atomic<bool> CancelDone{false};
  bool CancelSucceeded = false;
  std::thread CancelWorker([&] {
    EJitCoreId::setCurrentForTest(16);
    CancelSucceeded = Pool->cancelRequestAttempt(CancelToken, EJitRequestAttemptReason::Cancelled);
    CancelDone.store(true, std::memory_order_release);
  });
#ifdef EJIT_SRE_TASKPOOL_NO_RECLAIM
  while (!CancelDone.load(std::memory_order_acquire) &&
         std::chrono::steady_clock::now() < CancelDeadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  EXPECT_TRUE(CancelDone.load(std::memory_order_acquire));
  // Retracted slot, still-running old root: enqueue the replacement now. Its
  // worker must not replace code/profile storage until this token is released.
  if (CancelDone.load(std::memory_order_acquire)) {
    void *F = nullptr; uint32_t B = 0;
    auto S = entryCall(8, 1, &F, &B);
    EXPECT_EQ(F, nullptr);
    releaseIfHeld(S, B);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    S = entryCall(8, 1, &F, &B);
    EXPECT_EQ(F, nullptr);
    releaseIfHeld(S, B);
  }
#else
  // Reclaiming cancellation waits on the original read token itself.
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  EXPECT_FALSE(CancelDone.load(std::memory_order_acquire));
#endif
  ResumeLast.store(true, std::memory_order_release);
  OldExecution.join();
  PauseLast.store(false, std::memory_order_release);
  Pool->releaseRead(CancelBucket);
  CancelWorker.join();
  EXPECT_TRUE(CancelSucceeded);
  EXPECT_FALSE(Pool->cancelRequestAttempt(CancelToken, EJitRequestAttemptReason::Cancelled));
  void *ReplacementT1 = nullptr;
  uint64_t ReplacementToken = 0;
  for (unsigned I = 0; I < kQuota; ++I) {
    bool Executed = false;
    for (unsigned A = 0; A < 4000 && !Executed; ++A) {
      void *F = nullptr; uint32_t B = 0;
      auto S = entryCall(8, 1, &F, &B);
      if (S == EJIT_OK && F) {
        if (!ReplacementT1) {
          ReplacementT1 = F;
          EXPECT_LT(B, kEJitSharedCacheBuckets);
          if (B < kEJitSharedCacheBuckets)
            for (const auto &Slot : Pool->state()->buckets[B].slots)
              if (Slot.fnPtr.loadAcquire() == reinterpret_cast<uintptr_t>(F))
                ReplacementToken = Slot.attemptToken;
        }
        EXPECT_EQ(F, ReplacementT1);
        executeAndCheck(F, 8, 1, I < 48 ? 21 : 3);
        Executed = true;
      }
      releaseIfHeld(S, B);
      if (!Executed) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(Executed) << "replacement sample " << I;
  }
  // A released address may be reused; lifecycle identity is the request token.
  EXPECT_NE(ReplacementToken, 0u);
  EXPECT_NE(ReplacementToken, CancelToken);
  void *ThirdT2 = nullptr;
  for (uint32_t Cell : {8u, 9u}) {
    void *Resolved = nullptr;
    for (unsigned A = 0; A < 4000 && !Resolved; ++A) {
      void *F = nullptr; uint32_t B = 0;
      auto S = entryCall(Cell, 1, &F, &B);
      if (S == EJIT_OK && F) {
        EXPECT_NE(F, ReplacementT1);
        executeAndCheck(F, Cell, 1, 7);
        Resolved = F;
      }
      releaseIfHeld(S, B);
      if (!Resolved) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_NE(Resolved, nullptr);
    if (!ThirdT2) ThirdT2 = Resolved;
    EXPECT_EQ(Resolved, ThirdT2);
    EXPECT_NE(Resolved, T2Fn);
    EXPECT_NE(Resolved, SecondT2);
  }
  ejit_representative_stats_t AfterCancel{};
  ASSERT_EQ(ejit_representative_get_group_stats(2, &AfterCancel), EJIT_OK);
  EXPECT_EQ(AfterCancel.bundleGeneration, 2u);
  EXPECT_EQ(AfterCancel.bundleDispatchCount, 64u);
  EXPECT_NE(AfterCancel.representativeSamplingSessionId,
            BeforeCancel.representativeSamplingSessionId);
  size_t ThirdSize = 0;
  ASSERT_EQ(ejit_representative_copy_group_profile(2, false, nullptr, 0, &ThirdSize), EJIT_OK);
  std::string ThirdProfile(ThirdSize, '\0');
  ASSERT_EQ(ejit_representative_copy_group_profile(2, false, &ThirdProfile[0], ThirdSize, &ThirdSize), EJIT_OK);
  auto ThirdReader = IndexedInstrProfReader::create(MemoryBuffer::getMemBufferCopy(ThirdProfile));
  ASSERT_TRUE(static_cast<bool>(ThirdReader)) << toString(ThirdReader.takeError());
  for (const auto &Rec : **ThirdReader) {
    auto Counts = Rec.Counts;
    std::sort(Counts.begin(), Counts.end());
    EXPECT_EQ(Counts, (std::vector<uint64_t>{48,64,992}));
  }
#ifdef EJIT_SRE_PGO_VALUE_PROFILE
  PgoScalarSite ThirdScalar{};
  ASSERT_EQ(ejit_representative_copy_group_profile(2, true, &ThirdScalar, sizeof(ThirdScalar), &ThirdSize), EJIT_OK);
  EXPECT_EQ(ThirdScalar.total, 64u);
  EXPECT_EQ(ThirdScalar.topCount, 48u);
  EXPECT_EQ(ThirdScalar.topValue, 21u);
#endif

  // A new logical lifecycle of an existing member must reacquire a waiter and
  // compare final IR/bindings again, then reuse the still-owned physical T2.
  ASSERT_EQ(ejit_deactivate("cell", 0), EJIT_OK);
  ASSERT_EQ(ejit_activate("cell", 0), EJIT_OK);
  void *Renewed = nullptr;
  for (unsigned A = 0; A < 4000 && !Renewed; ++A) {
    void *F = nullptr; uint32_t B = 0;
    auto S = entryCall(0, 1, &F, &B);
    if (S == EJIT_OK && F) {
      Renewed = F;
      executeAndCheck(F, 0, 1, 8);
    }
    releaseIfHeld(S, B);
    if (!Renewed) std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  ASSERT_EQ(Renewed, T2Fn);
  ejit_representative_stats_t RenewedStats{};
  ASSERT_EQ(ejit_representative_get_stats(&RenewedStats), EJIT_OK);
  EXPECT_EQ(RenewedStats.physicalCodeObjects, 3u);
  EXPECT_EQ(RenewedStats.bundlePublications, 3u);
  EXPECT_EQ(RenewedStats.bundleDispatchCount, 64u);

  // A cold representative calls once. Owner maintenance cancels it without
  // requiring another dispatch from that cell; a different member re-elects.
  auto Sample = [&](uint32_t Cell, uint32_t X) -> void * {
    for (unsigned A = 0; A < 4000; ++A) {
      void *F = nullptr; uint32_t B = 0;
      auto S = entryCall(Cell, 1, &F, &B);
      if (S == EJIT_OK && F) executeAndCheck(F, Cell, 1, X);
      releaseIfHeld(S, B);
      if (S == EJIT_OK && F) return F;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return nullptr;
  };
  ASSERT_EQ(ejit_activate("cell", 10), EJIT_OK);
  ASSERT_EQ(ejit_activate("cell", 11), EJIT_OK);
  ASSERT_NE(Sample(10, 31), nullptr);
  ejit_representative_stats_t ColdBefore{};
  ASSERT_TRUE(AwaitCount(3, 1, ColdBefore));
  EXPECT_EQ(ColdBefore.representativeDispatchCount, 1u);
  // Register the waiting peer while the default timeout is still generous.
  for (unsigned A = 0; A < 4000; ++A) {
    void *F = nullptr; uint32_t B = 0;
    auto S = entryCall(11, 1, &F, &B);
    EXPECT_EQ(F, nullptr);
    releaseIfHeld(S, B);
    ejit_representative_stats_t St{};
    ASSERT_EQ(ejit_representative_get_group_stats(3, &St), EJIT_OK);
    if (St.waitersJoined == ColdBefore.waitersJoined + 1) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  ASSERT_EQ(ejit_representative_test_timeout(100000000, 2), EJIT_OK);
  ejit_representative_stats_t Timed{};
  for (unsigned A = 0; A < 4000; ++A) {
    ASSERT_EQ(ejit_representative_get_group_stats(3, &Timed), EJIT_OK);
    if (Timed.representativeSamplingSessionId &&
        Timed.representativeSamplingSessionId != ColdBefore.representativeSamplingSessionId) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  ASSERT_NE(Timed.representativeSamplingSessionId, 0u);
  EXPECT_NE(Timed.representativeSamplingSessionId, ColdBefore.representativeSamplingSessionId);
  EXPECT_EQ(Timed.representativeDispatchCount, 0u); // election itself invents no sample
  ASSERT_EQ(ejit_representative_test_timeout(5000000000ULL, 2), EJIT_OK);
  void *ColdReplacement = nullptr;
  for (uint32_t I = 0; I < kQuota; ++I) {
    void *F = Sample(11, I < 48 ? 27 : 5);
    ASSERT_NE(F, nullptr);
    if (!ColdReplacement) ColdReplacement = F;
    EXPECT_EQ(F, ColdReplacement);
  }
  void *ColdT2 = Sample(11, 9);
  ASSERT_NE(ColdT2, nullptr);
  EXPECT_NE(ColdT2, ColdReplacement);
  EXPECT_EQ(Sample(10, 9), ColdT2);
  ASSERT_EQ(ejit_representative_get_group_stats(3, &Timed), EJIT_OK);
  EXPECT_EQ(Timed.bundleGeneration, 2u);
  EXPECT_EQ(Timed.bundleDispatchCount, 64u);
  EXPECT_NE(Timed.representativeSamplingSessionId, ColdBefore.representativeSamplingSessionId);
  size_t ColdSize = 0;
  ASSERT_EQ(ejit_representative_copy_group_profile(3, false, nullptr, 0, &ColdSize), EJIT_OK);
  std::string ColdProfile(ColdSize, '\0');
  ASSERT_EQ(ejit_representative_copy_group_profile(3, false, &ColdProfile[0], ColdSize, &ColdSize), EJIT_OK);
  auto ColdReader = IndexedInstrProfReader::create(MemoryBuffer::getMemBufferCopy(ColdProfile));
  ASSERT_TRUE(static_cast<bool>(ColdReader)) << toString(ColdReader.takeError());
  for (const auto &Rec : **ColdReader) {
    auto Counts = Rec.Counts;
    std::sort(Counts.begin(), Counts.end());
    EXPECT_EQ(Counts, (std::vector<uint64_t>{48,64,1312}));
  }

  // A zero-re-election budget terminates the cold group after its first round.
  // Subsequent requests stay on AOT and cannot reacquire a sampling admission.
  ASSERT_EQ(ejit_activate("cell", 12), EJIT_OK);
  ASSERT_NE(Sample(12, 31), nullptr);
  ASSERT_EQ(ejit_representative_test_timeout(20000000, 0), EJIT_OK);
  for (unsigned A = 0; A < 4000; ++A) {
    ASSERT_EQ(ejit_representative_get_group_stats(4, &Timed), EJIT_OK);
    if (!Timed.representativeSamplingSessionId) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  ASSERT_EQ(Timed.representativeSamplingSessionId, 0u);
  for (unsigned I = 0; I < 8; ++I) {
    void *F = nullptr; uint32_t B = 0;
    auto S = entryCall(12, 1, &F, &B);
    EXPECT_NE(S, EJIT_OK);
    EXPECT_EQ(F, nullptr);
    releaseIfHeld(S, B);
  }
  EXPECT_EQ(Pool->state()->pgoActiveFunctionCount.loadAcquire(), 0u);
  EXPECT_EQ(Pool->pendingCount(), 0u);
  ASSERT_EQ(ejit_representative_test_timeout(5000000000ULL, 2), EJIT_OK);

  // Compiler-source fence: stop a real prefix read, deactivate its lifecycle,
  // and prove cancellation is not completion while the worker still borrows.
  ejit_borrow_fence_t Scope{};
  ASSERT_EQ(ejit_representative_deactivate_begin("cell", 0, &Scope), EJIT_OK);
  ASSERT_EQ(ejit_representative_borrow_status(&Scope), EJIT_OK);
  ASSERT_EQ(ejit_activate("cell", 0), EJIT_OK);
  EXPECT_EQ(ejit_representative_borrow_status(&Scope), EJIT_ERR_INVALID_PARAM);
  ASSERT_EQ(ejit_representative_test_candidate_gate(1), 1u);
  void *GateFn = nullptr; uint32_t GateBucket = 0;
  const auto GateStatus = entryCall(0, 1, &GateFn, &GateBucket);
  EXPECT_EQ(GateFn, nullptr);
  releaseIfHeld(GateStatus, GateBucket);
  for (unsigned A = 0; A < 4000 && ejit_representative_test_candidate_gate(0) != 2; ++A)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  EXPECT_EQ(ejit_representative_test_candidate_gate(0), 2u);
  EXPECT_EQ(ejit_representative_deactivate_begin("cell", 0, &Scope), EJIT_OK);
  EXPECT_EQ(ejit_representative_borrow_status(&Scope), EJIT_PENDING);
  // Always release the worker gate before a fatal assertion/fixture shutdown.
  ejit_representative_test_candidate_gate(3);
  ejit_status_t Borrow = EJIT_PENDING;
  for (unsigned A = 0; A < 4000 && Borrow == EJIT_PENDING; ++A) {
    Borrow = ejit_representative_borrow_status(&Scope);
    if (Borrow == EJIT_PENDING) std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  ASSERT_EQ(Borrow, EJIT_OK);
  EXPECT_EQ(ejit_representative_borrow_status(&Scope), EJIT_OK); // idempotent observation
  EXPECT_EQ(ejit_representative_deactivate_begin("missing", 0, &Scope), EJIT_ERR_INVALID_PARAM);
  // Source mutation happens only after the old compiler borrow is confirmed.
  RepresentativeRuntime::rows()[0].gain = 31;
  ASSERT_EQ(ejit_activate("cell", 0), EJIT_OK);
  void *ChangedT1 = nullptr;
  for (uint32_t I = 0; I < kQuota; ++I) {
    void *F = Sample(0, I < 48 ? 35 : 3);
    ASSERT_NE(F, nullptr);
    if (!ChangedT1) ChangedT1 = F;
    EXPECT_EQ(F, ChangedT1);
  }
  void *ChangedT2 = Sample(0, 9);
  ASSERT_NE(ChangedT2, nullptr);
  EXPECT_NE(ChangedT2, ChangedT1);
  EXPECT_NE(ChangedT2, T2Fn);
  EXPECT_EQ(Sample(1, 9), T2Fn); // unaffected old group remains executable
  size_t ChangedSize = 0;
  ASSERT_EQ(ejit_representative_copy_group_profile(5, false, nullptr, 0, &ChangedSize), EJIT_OK);
  std::string ChangedProfile(ChangedSize, '\0');
  ASSERT_EQ(ejit_representative_copy_group_profile(5, false, &ChangedProfile[0], ChangedSize, &ChangedSize), EJIT_OK);
  auto ChangedReader = IndexedInstrProfReader::create(MemoryBuffer::getMemBufferCopy(ChangedProfile));
  ASSERT_TRUE(static_cast<bool>(ChangedReader)) << toString(ChangedReader.takeError());
  for (const auto &Rec : **ChangedReader) {
    auto Counts = Rec.Counts;
    std::sort(Counts.begin(), Counts.end());
    EXPECT_EQ(Counts, (std::vector<uint64_t>{48,64,1664}));
  }

  // A member has no personal T1/profile to retain after final-transform failure.
  // Exhausting its bounded retries ends both the actual attempts and its lease.
  EJitSharedDiagnostics FinalBefore{}, FinalAfter{};
  Pool->getDiagnostics(FinalBefore);
  ASSERT_EQ(ejit_representative_test_fail_member_tier2(3), EJIT_OK);
  ASSERT_EQ(ejit_activate("cell", 13), EJIT_OK);
  void *FailedMember = nullptr; uint32_t FailedBucket = 0;
  const auto FailedStatus = entryCall(13, 1, &FailedMember, &FailedBucket);
  EXPECT_EQ(FailedMember, nullptr);
  releaseIfHeld(FailedStatus, FailedBucket);
  for (unsigned A = 0; A < 4000; ++A) {
    Pool->getDiagnostics(FinalAfter);
    if (FinalAfter.compileFailed == FinalBefore.compileFailed + 3 &&
        Pool->liveRequestAttemptCount() == 0) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  EXPECT_EQ(FinalAfter.compileFailed, FinalBefore.compileFailed + 3);
  EXPECT_EQ(Pool->liveRequestAttemptCount(), 0u);
  for (unsigned I = 0; I < 5; ++I) {
    void *F = nullptr; uint32_t B = 0;
    const auto S = entryCall(13, 1, &F, &B);
    EXPECT_NE(S, EJIT_OK);
    EXPECT_EQ(F, nullptr);
    releaseIfHeld(S, B);
  }
  EXPECT_EQ(Pool->pendingCount(), 0u);
  ASSERT_EQ(ejit_representative_deactivate_begin("cell", 13, &Scope), EJIT_OK);
  EXPECT_EQ(ejit_representative_borrow_status(&Scope), EJIT_OK);

}

// R3 pressure and isolation acceptance: twenty independently registered
// entries each use six legal cells.  The first five cells of every entry share
// one real representative session and one physical Tier-2 object; entry zero's
// sixth cell has a different may_const binding and must compile independently.
// Sampling is driven by concurrent business callers while the production worker
// owns queue progress, freeze, profile publication and PGOUse.
TEST_F(EJitRepresentativeRuntimeTest,
       PressureTwentyEntriesSixCellsStayIsolatedAndShareOnlyEqualMembers) {
  ejit_representative_stats_t Before{};
  const auto BeforeStatus = ejit_representative_get_stats(&Before);
  ASSERT_TRUE(BeforeStatus == EJIT_OK || BeforeStatus == EJIT_ERR_NOT_ACTIVE);
  if (BeforeStatus == EJIT_ERR_NOT_ACTIVE || !Before.active) {
    ejit_config_t Cfg{};
    Cfg.compileMode = EJIT_COMPILE_ASYNC;
    ASSERT_EQ(ejit_init_representative(&Cfg), EJIT_OK);
    ASSERT_EQ(ejit_representative_get_stats(&Before), EJIT_OK);
  }
  ASSERT_EQ(Before.active, 1u);
  auto *Pool =
      static_cast<EJitSharedTaskPool *>(ejit_representative_test_pool());
  ASSERT_NE(Pool, nullptr);
#ifndef EJIT_SRE_CODE_POOL
  // Host ORC memory is already executable process-wide. Simulated peer cores
  // still require the same host adapter as the cross-core runtime tests.
  Pool->setPrepareCodeCallback(&crossCoreHostCodeAlreadyExecutable, nullptr);
#endif

  for (uint32_t Cell = 0; Cell < kPressureCells; ++Cell)
    ASSERT_EQ(ejit_activate("cell", Cell), EJIT_OK);
  ASSERT_EQ(ejit_activate("trp", 1), EJIT_OK);
  // Twenty entries are intentionally driven while earlier groups finish their
  // Tier-2 publication.  Keep the cold-representative maintenance window well
  // above this bounded host pressure run; this changes only the test knob.
  ASSERT_EQ(ejit_representative_test_timeout(5000000000ULL, 2), EJIT_OK);

  const auto &Names = RepresentativeRuntime::pressureEntryNames();
  const auto &FuncIndices = RepresentativeRuntime::pressureFuncIndices();
  auto &Rows = RepresentativeRuntime::pressureRows();
  ASSERT_EQ(Names.size(), kPressureEntries);
  ASSERT_EQ(FuncIndices.size(), kPressureEntries);
  for (uint32_t Entry = 0; Entry < kPressureEntries; ++Entry)
    ASSERT_LT(FuncIndices[Entry], EJIT_SRE_TASKPOOL_MAX_FUNC_INDEX)
        << Names[Entry];
  for (uint32_t I = 0; I < kPressureEntries; ++I)
    for (uint32_t J = I + 1; J < kPressureEntries; ++J)
      ASSERT_NE(FuncIndices[I], FuncIndices[J]);

  std::array<void *, kPressureEntries> T1{};
  std::atomic<bool> WorkersOk{true};
  std::mutex ErrorMutex;
  std::vector<std::string> WorkerErrors;
  auto recordError = [&](const std::string &Message) {
    WorkersOk.store(false, std::memory_order_release);
    std::lock_guard<std::mutex> Lock(ErrorMutex);
    WorkerErrors.push_back(Message);
  };
  auto executeNoAssert = [](CellRow *EntryRows, void *Fn, uint32_t Cell,
                            uint32_t Trp, uint32_t X) {
    auto &Row = EntryRows[Cell];
    const uint32_t BeforeLive = Row.live[Trp];
    uint32_t Expected =
        BeforeLive + (X > Row.gain ? X * Row.gain : X + Row.gain) +
        X * (X - 1) / 2;
#ifdef EJIT_SRE_PGO_VALUE_PROFILE
    Expected += X * 5 + 10;
#endif
    using Entry = uint32_t (*)(uint64_t, uint64_t, uint32_t);
    const uint32_t Actual = reinterpret_cast<Entry>(Fn)(Cell, Trp, X);
    return Actual == Expected + Cell && Row.live[Trp] == Expected;
  };
  std::vector<std::thread> Samplers;
  Samplers.reserve(kPressureEntries);

  // Establish each representative in deterministic entry order.  Member
  // calls are issued after all representative sessions have drained their
  // quotas; they remain AOT until the bundle is published and never receive a
  // private Tier-1 admission.
  for (uint32_t Entry = 0; Entry < kPressureEntries; ++Entry) {
    for (unsigned Attempt = 0; Attempt < 4000 && !T1[Entry]; ++Attempt) {
      void *Fn = nullptr;
      uint32_t Bucket = 0;
      const auto S = entryCallFor(FuncIndices[Entry], 0, 1, &Fn, &Bucket);
      if (S == EJIT_OK && Fn) {
        T1[Entry] = Fn;
        executeAndCheckRows(&Rows[Entry * kCells], Fn, 0, 1,
                            7u + Entry % 3u);
      }
      releaseIfHeld(S, Bucket);
      if (!T1[Entry])
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    if (!T1[Entry]) {
      recordError("entry " + std::to_string(Entry) +
                  " representative did not resolve");
      break;
    }
    Samplers.emplace_back([&, Entry] {
      // std::thread does not inherit the fixture thread's simulated core.
      EJitCoreId::setCurrentForTest(6);
      // The setup call above is sample zero; complete the remaining quota here.
      for (uint32_t Sample = 1; Sample < kQuota; ++Sample) {
        bool Executed = false;
        for (unsigned Attempt = 0; Attempt < 4000 && !Executed; ++Attempt) {
          void *Fn = nullptr;
          uint32_t Bucket = 0;
          const auto S = entryCallFor(FuncIndices[Entry], 0, 1, &Fn, &Bucket);
          if (S == EJIT_OK && Fn) {
            if (Fn != T1[Entry])
              recordError("entry " + std::to_string(Entry) +
                          " changed Tier-1 pointer before quota close");
            const uint32_t X = Sample < 48 ? (7u + Entry % 3u) : 3u;
            if (!executeNoAssert(&Rows[Entry * kCells], Fn, 0, 1, X))
              recordError("entry " + std::to_string(Entry) +
                          " representative result/live-store mismatch");
            Executed = true;
          }
          releaseIfHeld(S, Bucket);
          if (!Executed)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (!Executed) {
          recordError("entry " + std::to_string(Entry) +
                      " representative sample did not resolve");
          break;
        }
      }
    });
  }
  for (auto &Thread : Samplers)
    Thread.join();
  ASSERT_TRUE(WorkersOk.load(std::memory_order_acquire))
      << (WorkerErrors.empty() ? "worker failure" : WorkerErrors.front());

  std::array<void *, kPressureEntries> SharedT2{};
  for (uint32_t Entry = 0; Entry < kPressureEntries; ++Entry) {
    for (uint32_t Cell = 0; Cell < (Entry == 0 ? 5u : kPressureCells);
         ++Cell) {
      bool Resolved = false;
      for (unsigned Attempt = 0; Attempt < 4000 && !Resolved; ++Attempt) {
        void *Fn = nullptr;
        uint32_t Bucket = 0;
        const auto S = entryCallFor(FuncIndices[Entry], Cell, 1, &Fn, &Bucket);
        if (S == EJIT_OK && Fn && Fn != T1[Entry]) {
          if (!SharedT2[Entry])
            SharedT2[Entry] = Fn;
          EXPECT_EQ(Fn, SharedT2[Entry])
              << "equal member entry " << Entry << " cell " << Cell;
          const uint32_t X = 9u + (Entry % 4u);
          EXPECT_TRUE(executeNoAssert(&Rows[Entry * kCells], Fn, Cell, 1, X));
          Resolved = true;
        }
        releaseIfHeld(S, Bucket);
        if (!Resolved)
          std::this_thread::sleep_for(std::chrono::milliseconds(2));
      }
      ASSERT_TRUE(Resolved)
          << "shared Tier-2 did not resolve entry " << Entry << " cell "
          << Cell;
    }
    ASSERT_NE(SharedT2[Entry], nullptr) << Names[Entry];
  }

  // Unequal effective binding: entry zero's sixth cell belongs to a distinct
  // candidate group and therefore cannot reuse entry zero's physical code.
  void *UnequalT1 = nullptr;
  for (unsigned Attempt = 0; Attempt < 4000 && !UnequalT1; ++Attempt) {
    void *Fn = nullptr;
    uint32_t Bucket = 0;
    const auto S = entryCallFor(FuncIndices[0], 5, 1, &Fn, &Bucket);
    if (S == EJIT_OK && Fn) {
      UnequalT1 = Fn;
      executeAndCheckRows(&Rows[0], Fn, 5, 1, 101);
    }
    releaseIfHeld(S, Bucket);
    if (!UnequalT1)
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  ASSERT_NE(UnequalT1, nullptr);
  EXPECT_NE(UnequalT1, SharedT2[0]);
  for (uint32_t Sample = 1; Sample < kQuota; ++Sample) {
    bool Executed = false;
    for (unsigned Attempt = 0; Attempt < 4000 && !Executed; ++Attempt) {
      void *Fn = nullptr;
      uint32_t Bucket = 0;
      const auto S = entryCallFor(FuncIndices[0], 5, 1, &Fn, &Bucket);
      if (S == EJIT_OK && Fn) {
        EXPECT_EQ(Fn, UnequalT1);
        executeAndCheckRows(&Rows[0], Fn, 5, 1, Sample < 48 ? 101 : 3);
        Executed = true;
      }
      releaseIfHeld(S, Bucket);
      if (!Executed)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_TRUE(Executed) << "unequal member sample " << Sample;
  }
  void *UnequalT2 = nullptr;
  for (unsigned Attempt = 0; Attempt < 4000 && !UnequalT2; ++Attempt) {
    void *Fn = nullptr;
    uint32_t Bucket = 0;
    const auto S = entryCallFor(FuncIndices[0], 5, 1, &Fn, &Bucket);
    if (S == EJIT_OK && Fn && Fn != UnequalT1) {
      UnequalT2 = Fn;
      executeAndCheckRows(&Rows[0], Fn, 5, 1, 9);
    }
    releaseIfHeld(S, Bucket);
    if (!UnequalT2)
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  ASSERT_NE(UnequalT2, nullptr);
  EXPECT_NE(UnequalT2, SharedT2[0]);
  EXPECT_NE(UnequalT2, UnequalT1);

  // A published pointer may become visible before the worker retires its
  // exact source request. Observe bounded quiescence before checking leaks.
  for (unsigned Try = 0; Try != 4000 &&
       (Pool->liveRequestAttemptCount() || Pool->pendingCount()); ++Try)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));

  ejit_representative_stats_t After{};
  ASSERT_EQ(ejit_representative_get_stats(&After), EJIT_OK);
  EXPECT_EQ(After.groups - Before.groups, 21u);
  EXPECT_EQ(After.representativesElected - Before.representativesElected, 21u);
  EXPECT_EQ(After.representativeDispatches - Before.representativeDispatches,
            21u * kQuota);
  EXPECT_EQ(After.bundlePublications - Before.bundlePublications, 21u);
  EXPECT_EQ(After.physicalCodeObjects - Before.physicalCodeObjects, 21u);
  EXPECT_EQ(After.waitersJoined - Before.waitersJoined, 99u);
  EXPECT_EQ(After.sharedPhysicalReuses - Before.sharedPhysicalReuses, 99u);
#ifdef EJIT_SRE_PGO_VALUE_PROFILE
  EXPECT_EQ(After.completeProfiles - Before.completeProfiles, 21u);
#else
  EXPECT_EQ(After.edgeOnlyProfiles - Before.edgeOnlyProfiles, 21u);
#endif
  EXPECT_EQ(Pool->liveRequestAttemptCount(), 0u);
  EXPECT_EQ(Pool->pendingCount(), 0u);
}

// Board-shaped scheduling: one producer continuously services all identities,
// including already-admitted representatives, while later entries defer.
TEST_F(EJitRepresentativeRuntimeTest,
       RoundRobinTwentyEntriesRejoinSharedTier2AfterBorrowFence) {
  ejit_representative_stats_t Before{};
  if (ejit_representative_get_stats(&Before) != EJIT_OK || !Before.active) {
    ejit_config_t Cfg{};
    Cfg.compileMode = EJIT_COMPILE_ASYNC;
    ASSERT_EQ(ejit_init_representative(&Cfg), EJIT_OK);
  }
  ASSERT_EQ(ejit_representative_test_timeout(5000000000ULL, 2), EJIT_OK);
  // No preconfiguration: defaults must retain the unequal IR pair for a later
  // print, including across earlier shutdown/reinitialization in this suite.
  ASSERT_EQ(reuseDiagnosticStore().levelFor("entry_rep_pressure_0"), 2u);
  ASSERT_EQ(ejit_reuse_diag_reset(), EJIT_OK);
  const uint32_t OriginalCore = EJitCoreId::current();
  EJitCoreId::setCurrentForTest(OriginalCore + 1);
  EXPECT_EQ(ejit_reuse_diag_config("*", 0), EJIT_ERR_NOT_ACTIVE);
  EXPECT_EQ(ejit_reuse_diag_print(), EJIT_ERR_NOT_ACTIVE);
#ifdef EJIT_DIAG_ENABLE
  EXPECT_EQ(ejit_reuse_diag_print_summary(), EJIT_ERR_NOT_ACTIVE);
#endif
  EXPECT_EQ(ejit_reuse_diag_reset(), EJIT_ERR_NOT_ACTIVE);
  EJitCoreId::setCurrentForTest(OriginalCore);
  auto *Pool = static_cast<EJitSharedTaskPool *>(ejit_representative_test_pool());
  ASSERT_NE(Pool, nullptr);
  auto &Rows = RepresentativeRuntime::pressureRows();
  const auto &Indices = RepresentativeRuntime::pressureFuncIndices();
  auto DeactivateAndDrain = [](uint32_t Cell) {
    ejit_borrow_fence_t Fence{};
    if (ejit_representative_deactivate_begin("cell", Cell, &Fence) != EJIT_OK)
      return false;
    for (unsigned I = 0; I != 4000; ++I) {
      auto S = ejit_representative_borrow_status(&Fence);
      if (S == EJIT_OK) return true;
      if (S != EJIT_PENDING) return false;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
  };
  for (uint32_t Cell = 0; Cell < kPressureCells; ++Cell) {
    ASSERT_TRUE(DeactivateAndDrain(Cell));
    for (uint32_t Entry = 0; Entry < kPressureEntries; ++Entry)
      Rows[Entry * kCells + Cell].gain =
          Entry == 0 && Cell == 5 ? 201u : 40u + Entry;
    ASSERT_EQ(ejit_activate("cell", Cell), EJIT_OK);
  }
  ASSERT_EQ(ejit_activate("trp", 1), EJIT_OK);
  ASSERT_EQ(ejit_representative_get_stats(&Before), EJIT_OK);
  using Matrix = std::array<std::array<void *, kPressureCells>, kPressureEntries>;
  Matrix Initial{}, Updated{};
  void *UnequalT1 = nullptr;
  auto Drive = [&](Matrix &Pointers, bool Rejoined) {
    unsigned Stable = 0;
    // With one profile slot, 21 groups at 1/10 need at least 13,251
    // rounds. Drive one interval per tick while retaining the 8s deadline.
    const auto Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    const unsigned Interval = Pool->pgoSampleInterval();
    for (unsigned Round = 1; std::chrono::steady_clock::now() < Deadline; ++Round) {
      bool Complete = true;
      for (uint32_t Entry = 0; Entry < kPressureEntries; ++Entry) {
        for (uint32_t Cell = 0; Cell < kPressureCells; ++Cell) {
          void *Fn = nullptr;
          uint32_t Bucket = 0;
          const auto S = entryCallFor(Indices[Entry], Cell, 1, &Fn, &Bucket);
          // Never take a T1 admission just to inspect the pointer: execute
          // every granted function before releasing its exact read token.
          if (S == EJIT_OK && Fn)
            executeAndCheckRows(&Rows[Entry * kCells], Fn, Cell, 1,
                                Round % 63u + 1u);
          releaseIfHeld(S, Bucket);
          if (S != EJIT_OK && S != EJIT_PENDING && S != EJIT_ERR_QUEUE_FULL)
            return false;
          if (S == EJIT_OK && !Fn) return false;
          Complete &= S == EJIT_OK;
          Pointers[Entry][Cell] = Fn;
          if (!Rejoined && Entry == 0 && Cell == 5 && Fn && !UnequalT1)
            UnequalT1 = Fn;
        }
        for (uint32_t Cell = 1; Cell < kPressureCells; ++Cell) {
          if (!Rejoined && Entry == 0 && Cell == 5)
            Complete &= Pointers[Entry][Cell] &&
                        Pointers[Entry][Cell] != Pointers[Entry][0] &&
                        Pointers[Entry][Cell] != UnequalT1;
          else
            Complete &= Pointers[Entry][Cell] == Pointers[Entry][0];
        }
        if (Rejoined)
          for (uint32_t Cell = 0; Cell < kPressureCells; ++Cell)
            Complete &= Pointers[Entry][Cell] == Initial[Entry][0];
      }
      Complete &= Pool->pendingCount() == 0 && Pool->liveRequestAttemptCount() == 0;
      Stable = Complete ? Stable + 1 : 0;
      if (Stable == 4) return true;
      if (Round % Interval == 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
  };
  ASSERT_TRUE(Drive(Initial, false));
  ejit_representative_stats_t After{};
  ASSERT_EQ(ejit_representative_get_stats(&After), EJIT_OK);
  EXPECT_EQ(After.representativesElected - Before.representativesElected, 21u);
  EXPECT_EQ(After.representativeDispatches - Before.representativeDispatches,
            21u * kQuota);
  EXPECT_EQ(After.bundlePublications - Before.bundlePublications, 21u);
  EXPECT_EQ(After.physicalCodeObjects - Before.physicalCodeObjects, 21u);
  EXPECT_EQ(After.sharedPhysicalReuses - Before.sharedPhysicalReuses, 99u);
  ASSERT_TRUE(DeactivateAndDrain(5));
  Rows[5].gain = 40;
  ASSERT_EQ(ejit_activate("cell", 5), EJIT_OK);
  ASSERT_TRUE(Drive(Updated, true));
  ejit_representative_stats_t Final{};
  ASSERT_EQ(ejit_representative_get_stats(&Final), EJIT_OK);
  EXPECT_EQ(Final.physicalCodeObjects, After.physicalCodeObjects);
  EXPECT_EQ(Final.representativeDispatches, After.representativeDispatches);
  EXPECT_EQ(Final.sharedPhysicalReuses - After.sharedPhysicalReuses, 20u);
  EXPECT_EQ(Pool->pendingCount(), 0u);
  EXPECT_EQ(Pool->liveRequestAttemptCount(), 0u);
  EJitReuseDiagnosticStore::Snapshot Diag;
  ASSERT_TRUE(reuseDiagnosticStore().snapshot(Diag));
  bool FoundUnequal = false;
  for (unsigned I = 0; I < Diag.count; ++I) {
    const auto &R = Diag.records[I];
    if (StringRef(R.entry) == "entry_rep_pressure_0" &&
        StringRef(R.stage) == "CANDIDATE" &&
        StringRef(R.reason) == "PREFIX_IR_DIFF") {
      FoundUnequal = true;
      EXPECT_GT(R.peerGroup, 0u);
      EXPECT_STREQ(R.action, "NEW_GROUP");
      EXPECT_NE(R.left[0], 0);
      EXPECT_NE(R.right[0], 0);
      EXPECT_NE(StringRef(R.left), StringRef(R.right));
      EXPECT_TRUE(R.frozen.available);
      EXPECT_FALSE(R.frozen.incomplete);
      ASSERT_EQ(R.frozen.different, 1u);
      ASSERT_EQ(R.frozen.shown, 1u);
      // The oldest retained same-source group may come from the earlier
      // lifecycle case (7), or this case's initial group when run alone (40).
      EXPECT_TRUE(StringRef(R.frozen.differences[0].peer) == "i32 7" ||
                  StringRef(R.frozen.differences[0].peer) == "i32 40")
          << R.frozen.differences[0].peer;
      EXPECT_STREQ(R.frozen.differences[0].request, "i32 201");
    }
  }
  EXPECT_TRUE(FoundUnequal) << "real unequal candidate must explain its split";
  EXPECT_EQ(ejit_reuse_diag_print(), EJIT_OK);
#ifdef EJIT_DIAG_ENABLE
  EXPECT_EQ(ejit_reuse_diag_print_summary(), EJIT_OK);
#endif
  EXPECT_EQ(ejit_reuse_diag_reset(), EJIT_OK);
}

TEST(EJitCrossCoreRuntime, ObservationLookupDoesNotWaitForAttemptWriter) {
  auto State = std::make_unique<EJitSharedTaskPoolState>();
  EJitSharedTaskPool Pool;
  Pool.bind(State.get());
  EJitSharedTaskPool::RequestAttemptSnapshot Snapshot;
  State->attemptLock.storeRelease(1);
  bool Busy = false;
  EXPECT_FALSE(Pool.requestAttemptStatus(1, Snapshot, &Busy));
  EXPECT_TRUE(Busy);
  EXPECT_EQ(State->attemptLock.loadAcquire(), 1u);
  State->attemptLock.storeRelease(0);
  EXPECT_FALSE(Pool.requestAttemptStatus(1, Snapshot, &Busy));
  EXPECT_FALSE(Busy);
}

/// The default-off policy on the REAL runtime: an ordinary initialization never
/// creates a representative group (no opt-in, no group, no publication).
TEST_F(EJitRepresentativeRuntimeTest,
       PlainInitKeepsRepresentativeSharingOff) {
  ejit_shutdown();
  ejit_config_t Cfg{};
  Cfg.compileMode = EJIT_COMPILE_ASYNC;
  ASSERT_EQ(ejit_init(&Cfg), EJIT_OK);
  ejit_representative_stats_t St{};
  ASSERT_EQ(ejit_representative_get_stats(&St), EJIT_OK);
  EXPECT_EQ(St.active, 0u);
  EXPECT_EQ(St.groups, 0u);
  EXPECT_EQ(St.bundlePublications, 0u);
  EXPECT_EQ(ejit_taskpool_pending_count(), 0u);
  ejit_shutdown();

}

TEST(EJitCrossCoreRuntime, ReadyPoolAcceptsMatchingPeerProtocol) {
  CrossCoreReset Reset;
  auto State = std::make_unique<EJitSharedTaskPoolState>();
  EJitSharedTaskPool Owner, Peer;
  CrossCoreOwnerShutdown Shutdown{&Owner};

  EJitCoreId::setCurrentForTest(6);
  Owner.bind(State.get());
  Owner.setCodeSharingEnabled(true);
  Owner.setPgoEnabled(true, kQuota);
  ASSERT_TRUE(Owner.setRequestAttemptsEnabled(true));
  ASSERT_EQ(Owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);

  EJitCoreId::setCurrentForTest(16);
  Peer.bind(State.get());
  Peer.setCodeSharingEnabled(true);
  EXPECT_TRUE(Peer.setRequestAttemptsEnabled(true));
  EXPECT_FALSE(Peer.setRequestAttemptsEnabled(false));
  EXPECT_EQ(State->requestAttemptsEnabled.loadAcquire(), 1u);
  EXPECT_EQ(Peer.init(), EJitSharedTaskPool::InitResult::AttachedReady);
}

TEST(EJitCrossCoreRuntime, ReadyPoolRejectsRepresentativePolicyMismatch) {
  CrossCoreReset Reset;
  auto State = std::make_unique<EJitSharedTaskPoolState>();
  EJitSharedTaskPool Owner, Peer;
  CrossCoreOwnerShutdown Shutdown{&Owner};

  EJitCoreId::setCurrentForTest(6);
  Owner.bind(State.get());
  Owner.setRepresentativeSharingEnabled(true);
  ASSERT_TRUE(Owner.setRequestAttemptsEnabled(true));
  ASSERT_EQ(Owner.init(), EJitSharedTaskPool::InitResult::BecameOwner);

  EJitCoreId::setCurrentForTest(16);
  Peer.bind(State.get());
  Peer.setRepresentativeSharingEnabled(false);
  ASSERT_TRUE(Peer.setRequestAttemptsEnabled(true));
  EXPECT_EQ(Peer.init(), EJitSharedTaskPool::InitResult::PolicyMismatch);
  EXPECT_EQ(State->representativeSharingEnabled.loadAcquire(), 1u);
}

TEST(EJitCrossCoreRuntime, IndependentRuntimePeerKeepsRepresentativeSharing) {
  CrossCoreReset Reset;
  initRuntimeOnce();

  Config C;
  C.compileMode = CompileMode::Async;
  C.optLevel = OptimizationLevel::L2;
  C.enablePgo = true;
  C.enableRepresentativeSharing = true;
  ASSERT_TRUE(C.enableProfileAudit);

  EJitCoreId::setCurrentForTest(6);
  auto Owner = std::make_unique<EJit>(C);
  ASSERT_FALSE(Owner->initFailed());
  ASSERT_TRUE(Owner->compileDriver()->representativeSharingActive());
  ASSERT_EQ(Owner->sharedTaskPool()->state()->ownerCoreId.loadAcquire(), 6u);
  ASSERT_EQ(Owner->sharedTaskPool()->state()->requestAttemptsEnabled.loadAcquire(),
            1u);

  EJitCoreId::setCurrentForTest(16);
  auto Peer = std::make_unique<EJit>(C);
  ASSERT_FALSE(Peer->initFailed());
  ASSERT_EQ(Peer->sharedTaskPool()->state(), Owner->sharedTaskPool()->state());
  EXPECT_TRUE(Peer->compileDriver()->representativeSharingActive());
}

void checkPeerExecutes64T1AndConsumesOwnerTier2(
    bool Bound, bool PauseSampling = false, uint32_t FailureStage = 1,
    bool ShortFinalDeadline = false) {
  CrossCoreReset Reset;
  initRuntimeOnce();
  uint32_t BoundValue = 19;
  RepresentativeRuntime::rows()[0].gain = 7;
  RepresentativeRuntime::rows()[0].live[0] = 0;
  RepresentativeRuntime::rows()[0].live[1] = 0;
  if (PauseSampling)
    RepresentativeRuntime::rows()[1] = RepresentativeRuntime::rows()[0];

  Config C;
  C.compileMode = CompileMode::Async;
  C.optLevel = OptimizationLevel::L2;
  C.enablePgo = true;
  C.enableRepresentativeSharing = true;
  ASSERT_TRUE(C.enableProfileAudit);

  EJitRuntimeState OwnerState, PeerState;
  EJitModuleLoader OwnerLoader, PeerLoader;
  std::string BoundBC;
  if (Bound) {
    LLVMContext Ctx;
    auto M = buildEntryModule(Ctx, RepresentativeRuntime::entryName(), "cfg",
                              /*Bound=*/true);
    ASSERT_FALSE(verifyModule(*M, &errs()));
    raw_string_ostream OS(BoundBC);
    WriteBitcodeToFile(*M, OS);
  }
  const std::string &BC = Bound ? BoundBC : RepresentativeRuntime::bitcode();
  ASSERT_TRUE(OwnerLoader.registerBitcode(
      RepresentativeRuntime::entryName(),
      reinterpret_cast<const uint8_t *>(BC.data()), BC.size()));
  OwnerState.getRegistry().registerArray("cell", "cfg",
                                         RepresentativeRuntime::rows(), kCells);
  EJitCompileDriver Owner(C, OwnerState, OwnerLoader);
  EJitCompileDriver Peer(C, PeerState, PeerLoader);
  registerCrossCoreOwnerSymbols(Owner);

  auto *OP = Owner.sharedTaskPool();
  auto *PP = Peer.sharedTaskPool();
  OP->setCodeSharingEnabled(true);
  PP->setCodeSharingEnabled(true);
  OP->setPrepareCodeCallback(&crossCoreHostCodeAlreadyExecutable, nullptr);
  PP->setPrepareCodeCallback(&crossCoreHostCodeAlreadyExecutable, nullptr);
  OP->setPgoEnabled(true, kQuota);

  EJitCoreId::setCurrentForTest(6);
  ASSERT_TRUE(Owner.startSharedTaskPool());
  ASSERT_TRUE(OP->setInstanceEnabled(RepresentativeRuntime::cellSlot(), 0,
                                     true));
  ASSERT_TRUE(OP->setInstanceEnabled(RepresentativeRuntime::trpSlot(), 1,
                                     true));
  if (PauseSampling)
    ASSERT_TRUE(OP->setInstanceEnabled(RepresentativeRuntime::cellSlot(), 1,
                                       true));

  EJitCoreId::setCurrentForTest(16);
  ASSERT_TRUE(Peer.startSharedTaskPool());
  ASSERT_TRUE(Owner.representativeSharingActive());
  ASSERT_TRUE(Peer.representativeSharingActive());
  ASSERT_EQ(OP->state(), PP->state());
  CrossCoreOwnerShutdown Shutdown{OP};

  const EJitDimPair Dims[] = {{RepresentativeRuntime::cellSlot(), 0},
                              {RepresentativeRuntime::trpSlot(), 1}};
  auto Lookup = [&] {
    if (Bound)
      return PP->compileOrGet(RepresentativeRuntime::funcIndex(), Dims, 2,
                              nullptr, &BoundValue, sizeof(BoundValue), 3);
    return PP->compileOrGet(RepresentativeRuntime::funcIndex(), Dims, 2,
                            nullptr);
  };
  ASSERT_EQ(Owner.candidateGateForTest(1), 1u);
  EJitSharedTaskPool::CompileOrGetResult First{};
  std::atomic<bool> Returned{false};
  std::thread Producer([&] {
    EJitCoreId::setCurrentForTest(16);
    First = Lookup();
    Returned.store(true, std::memory_order_release);
  });
  for (unsigned Wait = 0; Wait != 500 &&
       (Owner.candidateGateForTest(0) != 2 ||
        !Returned.load(std::memory_order_acquire)); ++Wait)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  EXPECT_EQ(Owner.candidateGateForTest(0), 2u);
  const bool ReturnedWhileOwnerPaused = Returned.load(std::memory_order_acquire);
  EXPECT_TRUE(ReturnedWhileOwnerPaused);
  if (ReturnedWhileOwnerPaused) {
    EXPECT_EQ(First.status, EJitCompileOrGetStatus::EnqueuedPending);
    EXPECT_EQ(First.fnPtr, nullptr);
    if (First.hasReadToken)
      PP->releaseRead(First.bucketIndex);
    // Several hot callers must all coalesce while the worker is paused.
    for (unsigned I = 0; I < 32; ++I) {
      auto R = Lookup();
      EXPECT_EQ(R.status, EJitCompileOrGetStatus::AlreadyPending);
      EXPECT_EQ(R.fnPtr, nullptr);
      if (R.hasReadToken)
        PP->releaseRead(R.bucketIndex);
    }
    EXPECT_EQ(OP->liveRequestAttemptCount(), 1u);
  }
  Owner.candidateGateForTest(3);
  Producer.join();
  if (!ReturnedWhileOwnerPaused && First.hasReadToken)
    PP->releaseRead(First.bucketIndex);

  void *T1 = nullptr;
  unsigned ExecutedT1 = 0;
  for (unsigned Try = 0; Try != 8192 && ExecutedT1 != kQuota; ++Try) {
    EJitCoreId::setCurrentForTest(16);
    auto R = Lookup();
    auto Release = make_scope_exit([&] {
      if (R.hasReadToken)
        PP->releaseRead(R.bucketIndex);
    });
    ASSERT_TRUE(crossCoreRoutingStatus(R.status));
    if (R.fnPtr) {
      if (!T1)
        T1 = R.fnPtr;
      ASSERT_EQ(R.fnPtr, T1)
          << "Tier-2 appeared before the exact peer quota";
      ASSERT_EQ(R.status, EJitCompileOrGetStatus::CacheHit);
      executeAndCheckRows(RepresentativeRuntime::rows(), R.fnPtr, 0, 1,
                          ExecutedT1 + 1, Bound ? &BoundValue : nullptr);
      ++ExecutedT1;
      if (PauseSampling && ExecutedT1 == 1) {
        // Hold the real compiler worker in a different candidate request.
        // Every remaining T1 grant, including the closing grant, must return
        // without a mailbox reply from that worker.
        ASSERT_EQ(Owner.candidateGateForTest(1), 1u);
        const EJitDimPair MemberDims[] = {
            {RepresentativeRuntime::cellSlot(), 1},
            {RepresentativeRuntime::trpSlot(), 1}};
        auto ResumeWorker = make_scope_exit([&] { Owner.candidateGateForTest(3); });
        for (unsigned Wait = 0; Wait != 1000 &&
             Owner.candidateGateForTest(0) != 2; ++Wait) {
          // A try-lock miss is a terminal AOT result, not an accepted request.
          // Retry setup until the worker actually reaches the pause gate.
          auto M = PP->compileOrGet(RepresentativeRuntime::funcIndex(),
                                    MemberDims, 2, nullptr,
                                    Bound ? &BoundValue : nullptr,
                                    Bound ? sizeof(BoundValue) : 0, 3);
          EXPECT_TRUE(crossCoreRoutingStatus(M.status));
          EXPECT_EQ(M.fnPtr, nullptr);
          if (M.hasReadToken)
            PP->releaseRead(M.bucketIndex);
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        ASSERT_EQ(Owner.candidateGateForTest(0), 2u);

        EJitSharedTaskPool::CompileOrGetResult Last{};
        std::atomic<bool> SamplesReturned{false};
        std::thread Sampler([&] {
          EJitCoreId::setCurrentForTest(16);
          for (unsigned I = 1; I < kQuota; ++I) {
            auto Hit = Lookup();
            EXPECT_EQ(Hit.fnPtr, T1) << "sample=" << I + 1;
            EXPECT_TRUE(Hit.hasReadToken);
            if (!Hit.fnPtr) {
              if (Hit.hasReadToken)
                PP->releaseRead(Hit.bucketIndex);
              break;
            }
            if (I == kQuota - 1) {
              Last = Hit; // the last real execution has not happened yet
            } else {
              executeAndCheckRows(RepresentativeRuntime::rows(), Hit.fnPtr,
                                  0, 1, I + 1, Bound ? &BoundValue : nullptr);
              ++ExecutedT1;
              if (Hit.hasReadToken)
                PP->releaseRead(Hit.bucketIndex);
            }
          }
          SamplesReturned.store(true, std::memory_order_release);
        });
        for (unsigned Wait = 0; Wait != 500 &&
             !SamplesReturned.load(std::memory_order_acquire); ++Wait)
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        const bool Nonblocking = SamplesReturned.load(std::memory_order_acquire);
        EXPECT_TRUE(Nonblocking) << "representative T1 waited for the worker";
        if (!Nonblocking)
          Owner.candidateGateForTest(3);
        Sampler.join();
        auto ReleaseLast = make_scope_exit([&] {
          if (Last.hasReadToken)
            PP->releaseRead(Last.bucketIndex);
        });
        ASSERT_TRUE(Nonblocking);
        ASSERT_EQ(ExecutedT1, kQuota - 1);
        ASSERT_EQ(Last.fnPtr, T1);
        // Closed-quota misses must not enqueue or wait for the paused worker.
        for (unsigned I = 0; I < 32; ++I) {
          auto Closed = Lookup();
          EXPECT_EQ(Closed.fnPtr, nullptr);
          EXPECT_TRUE(Closed.fastPathTerminal);
          if (Closed.hasReadToken)
            PP->releaseRead(Closed.bucketIndex);
        }
        OP->failNextTier2QueuePushForTest();
        Owner.failNextRepresentativeTier2ForTest(FailureStage);
        Owner.candidateGateForTest(3);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        EJitGroupDiagnostics D;
        EJitGroupSnapshot S;
        EJitFrozenProfileBundle B;
        size_t Groups = 0;
        ASSERT_TRUE(Owner.representativeSnapshot(D, S, Groups, B));
        EXPECT_FALSE(S.hasBundle) << "profile read before the final T1 leave";
        executeAndCheckRows(RepresentativeRuntime::rows(), Last.fnPtr, 0, 1,
                            kQuota, Bound ? &BoundValue : nullptr);
        ++ExecutedT1;
        if (ShortFinalDeadline)
          Owner.setRepresentativeTimeoutForTest(1, 2);
      }
    } else {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }
  ASSERT_NE(T1, nullptr);
  ASSERT_EQ(ExecutedT1, kQuota);

  if (PauseSampling) {
    // No producer retries after sample 64: the worker owns queue-full and
    // compiler-failure recovery, even when the representative goes cold.
    EJitSharedDiagnostics Diag{};
    for (unsigned Wait = 0; Wait != 8192; ++Wait) {
      OP->getDiagnostics(Diag);
      if (Diag.tier2Compiles >= 2)
        break;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_GE(Diag.queueFull, 1u);
    EXPECT_GE(Diag.compileFailed, 1u);
    EXPECT_EQ(Diag.tier1Compiles, 1u);
    ASSERT_GE(Diag.tier2Compiles, 2u);
  }

  void *T2 = nullptr;
  for (unsigned Try = 0; Try != 8192 && !T2; ++Try) {
    EJitCoreId::setCurrentForTest(16);
    auto R = Lookup();
    auto Release = make_scope_exit([&] {
      if (R.hasReadToken)
        PP->releaseRead(R.bucketIndex);
    });
    ASSERT_TRUE(crossCoreRoutingStatus(R.status));
    if (R.fnPtr && R.fnPtr != T1) {
      T2 = R.fnPtr;
      ASSERT_EQ(R.status, EJitCompileOrGetStatus::CacheHit);
      executeAndCheckRows(RepresentativeRuntime::rows(), T2, 0, 1, 65,
                          Bound ? &BoundValue : nullptr);
    } else if (!T2) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }
  ASSERT_NE(T2, nullptr);
  EXPECT_NE(T1, T2);

  EJitGroupDiagnostics D;
  EJitGroupSnapshot S;
  EJitFrozenProfileBundle B;
  size_t Groups = 0;
  ASSERT_TRUE(Owner.representativeSnapshot(D, S, Groups, B));
  EXPECT_EQ(Groups, 1u);
  EXPECT_EQ(D.representativeSessions, 1u);
  EXPECT_EQ(D.representativeDispatches, kQuota);
  ASSERT_TRUE(S.valid);
  EXPECT_TRUE(S.hasBundle);
  EXPECT_EQ(S.bundleDispatchCount, kQuota);
  EXPECT_TRUE(S.hasPhysical);
  EXPECT_EQ(S.physicalFn, T2);
  ASSERT_TRUE(B);
  EXPECT_EQ(B->actualDispatchCount, kQuota);
  if (PauseSampling) {
    const EJitDimPair MemberDims[] = {{RepresentativeRuntime::cellSlot(), 1},
                                      {RepresentativeRuntime::trpSlot(), 1}};
    auto Member = PP->compileOrGet(RepresentativeRuntime::funcIndex(), MemberDims,
                                   2, nullptr, Bound ? &BoundValue : nullptr,
                                   Bound ? sizeof(BoundValue) : 0, 3);
    EXPECT_EQ(Member.fnPtr, T2);
    if (Member.fnPtr)
      executeAndCheckRows(RepresentativeRuntime::rows(), Member.fnPtr, 1, 1, 66,
                          Bound ? &BoundValue : nullptr);
    if (Member.hasReadToken)
      PP->releaseRead(Member.bucketIndex);
    EXPECT_EQ(D.representativeSessions, 1u);
    EXPECT_EQ(D.physicalCodeObjects, 1u);
  }
}

TEST(EJitCrossCoreRuntime, IndependentPeerExecutes64T1AndConsumesOwnerTier2) {
  checkPeerExecutes64T1AndConsumesOwnerTier2(/*Bound=*/false);
}

TEST(EJitCrossCoreRuntime, BoundPointerGroupExecutes64T1AndConsumesSharedTier2) {
  checkPeerExecutes64T1AndConsumesOwnerTier2(/*Bound=*/true);
}

TEST(EJitCrossCoreRuntime, BoundRepresentativeRetriesWithoutProducer) {
  checkPeerExecutes64T1AndConsumesOwnerTier2(true, true, 1);
}

TEST(EJitCrossCoreRuntime, BoundRepresentativeRetriesAfterBundleWithoutProducer) {
  checkPeerExecutes64T1AndConsumesOwnerTier2(true, true, 2);
}

TEST(EJitCrossCoreRuntime, FrozenProfileWaitersDoNotExpireUnderQueueDelay) {
  checkPeerExecutes64T1AndConsumesOwnerTier2(true, true, 2, true);
}

enum class PreparedDataCase {
  None, PrivateCounter, BoundAotCounter, FailFirstWindow
};
enum class PreservedAddressCase {
  Direct, Integer, PointerHelper, PointerChain, StaticScalar, StaticPointer,
  IndexedStaticPointer
};

// Both shapes read the same { guard, live } object. Only guard is authorized
// to fold. Neither cell nor the dynamic business input may be specialized.
void addStaticConfigGuard(Module &M, bool ViaPointer, bool Indexed) {
  auto &Ctx = M.getContext();
  auto *F = M.getFunction(RepresentativeRuntime::entryName());
  auto *Ret = cast<ReturnInst>(F->back().getTerminator());
  IRBuilder<> B(Ret);
  auto *Ty = StructType::get(Ctx, {B.getInt32Ty(), B.getInt32Ty()});
  Type *StorageTy = Ty;
  if (ViaPointer)
    StorageTy = B.getPtrTy();
  auto *GV = new GlobalVariable(M, StorageTy, false,
                                GlobalValue::ExternalLinkage, nullptr,
                                "rep_static_cfg");
  auto *Group = MDNode::get(
      Ctx, {MDString::get(Ctx, "ejit_group"), MDString::get(Ctx, "static")});
  if (Indexed)
    Group = MDNode::get(
        Ctx, {MDString::get(Ctx, "ejit_group_indexed"),
              MDString::get(Ctx, "static"), ConstantAsMetadata::get(B.getInt32(0))});
  auto *Offset = ConstantAsMetadata::get(B.getInt64(0));
  auto *Field = MDNode::get(
      Ctx, {MDString::get(Ctx, "ejit_period_const_field"), Offset});
  if (ViaPointer) {
    auto *Span =
        MDNode::get(Ctx, {Offset, ConstantAsMetadata::get(B.getInt64(4))});
    Field = MDNode::get(Ctx, {MDString::get(Ctx, "ejit_pointer_layout"),
                             ConstantAsMetadata::get(B.getInt64(8)), Span});
  }
  GV->setMetadata("ejit.metadata", MDNode::get(Ctx, {Group, Field}));
  Value *Root = GV;
  if (ViaPointer)
    Root = B.CreateLoad(B.getPtrTy(), GV, "static.root");
  auto *Guard = B.CreateLoad(B.getInt32Ty(), B.CreateStructGEP(Ty, Root, 0));
  Guard->setMetadata("ejit.period_const", MDNode::get(Ctx, {}));
  auto *Live = B.CreateLoad(B.getInt32Ty(), B.CreateStructGEP(Ty, Root, 1));
  auto *Selected = B.CreateSelect(B.CreateICmpNE(Guard, B.getInt32(0)),
                                  F->getArg(2),
                                  B.CreateTrunc(F->getArg(0), B.getInt32Ty()));
  Ret->setOperand(
      0, B.CreateAdd(Ret->getReturnValue(), B.CreateAdd(Selected, Live)));
}

void checkBoundPointerMemberSharing(
    bool FoldBound, bool Unequal, bool CancelBeforeSampling = false,
    bool RejectWrongFormal = false,
    PreparedDataCase Data = PreparedDataCase::None, bool GlobalPointer = false,
    bool PointerBounds = false,
    PreservedAddressCase AddressCase = PreservedAddressCase::Direct) {
  CrossCoreReset Reset;
  initRuntimeOnce();
  // Keep independent registrations away from one-past alias boundaries;
  // the address tests exercise those conservative rejection cases separately.
  alignas(64) std::array<uint32_t, 6> Values{};
  alignas(64) std::array<uint32_t *, 6> Pointers{};
  auto *Rows = RepresentativeRuntime::rows();
  for (unsigned Cell = 0; Cell < Values.size(); ++Cell) {
    Values[Cell] = FoldBound ? (Unequal && Cell == 5 ? 41 : 19) : 19 + Cell;
    Pointers[Cell] = &Values[Cell];
    Rows[Cell].gain = 7;
    Rows[Cell].live[0] = Rows[Cell].live[1] = 0;
  }
  LLVMContext Ctx;
  auto M = buildEntryModule(Ctx, RepresentativeRuntime::entryName(), "cfg",
                            true, FoldBound);
  const bool IndexedStaticPointer =
      AddressCase == PreservedAddressCase::IndexedStaticPointer;
  const bool StaticPointer =
      IndexedStaticPointer || AddressCase == PreservedAddressCase::StaticPointer;
  const bool StaticGuard =
      StaticPointer || AddressCase == PreservedAddressCase::StaticScalar;
  alignas(64) std::array<uint32_t, 2> StaticConfig{{1, 11}};
  uint32_t *StaticRoot = StaticConfig.data();
  void *StaticBinding = StaticPointer ? static_cast<void *>(&StaticRoot)
                                      : static_cast<void *>(StaticRoot);
  if (StaticGuard)
    addStaticConfigGuard(*M, StaticPointer, IndexedStaticPointer);
  const bool PointerChain = AddressCase == PreservedAddressCase::PointerChain;
  void *Pointer = PointerChain ? static_cast<void *>(Pointers.data())
                              : static_cast<void *>(Values.data());
  if (GlobalPointer) {
    auto *F = M->getFunction(RepresentativeRuntime::entryName());
    auto *GV = new GlobalVariable(*M, PointerType::getUnqual(Ctx), false,
                                  GlobalValue::ExternalLinkage, nullptr,
                                  "rep_pointer_cfg");
    auto *Field = MDNode::get(
        Ctx,
        {ConstantAsMetadata::get(ConstantInt::get(Type::getInt64Ty(Ctx), 0)),
         ConstantAsMetadata::get(ConstantInt::get(Type::getInt64Ty(Ctx),
                                                 PointerChain ? 8 : 4))});
    auto *Layout = MDNode::get(
        Ctx,
        {MDString::get(Ctx, "ejit_pointer_layout"),
         ConstantAsMetadata::get(ConstantInt::get(Type::getInt64Ty(Ctx),
                                                 PointerChain ? 8 : 4)),
         Field});
    auto *Group = MDNode::get(
        Ctx,
        {MDString::get(Ctx, "ejit_group_indexed"), MDString::get(Ctx, "cell"),
         ConstantAsMetadata::get(ConstantInt::get(Type::getInt64Ty(Ctx), 0))});
    GV->setMetadata("ejit.metadata", MDNode::get(Ctx, {Group, Layout}));
    LoadInst *FieldLoad = nullptr;
    for (auto &BB : *F)
      for (auto &I : BB)
        if (I.getName() == "bound.value")
          FieldLoad = dyn_cast<LoadInst>(&I);
    ASSERT_NE(FieldLoad, nullptr);
    IRBuilder<> B(FieldLoad);
    auto *Root = B.CreateLoad(PointerType::getUnqual(Ctx), GV);
    Value *Address = nullptr;
    if (AddressCase == PreservedAddressCase::Integer) {
      auto *Index = B.CreateZExt(F->getArg(0), B.getInt64Ty());
      Address = B.CreateIntToPtr(
          B.CreateAdd(B.CreatePtrToInt(Root, B.getInt64Ty()),
                      B.CreateMul(Index, B.getInt64(4))), B.getPtrTy());
    } else if (PointerChain) {
      auto *Slot = B.CreateGEP(B.getPtrTy(), Root, F->getArg(0));
      auto *Child = B.CreateAlignedLoad(B.getPtrTy(), Slot, Align(8));
      Child->setMetadata("ejit.period_const", MDNode::get(Ctx, {}));
      Address = Child;
    } else {
      Address = B.CreateGEP(B.getInt32Ty(), Root, F->getArg(0));
    }
    FieldLoad->setOperand(0, Address);
    FieldLoad->setMetadata("ejit.period_const", MDNode::get(Ctx, {}));
    if (AddressCase == PreservedAddressCase::PointerHelper) {
      auto *Helper = Function::Create(
          FunctionType::get(B.getInt32Ty(), {B.getPtrTy()}, false),
          GlobalValue::InternalLinkage, "read_preserved_field", M.get());
      Helper->addFnAttr(Attribute::NoInline);
      IRBuilder<> HB(BasicBlock::Create(Ctx, "entry", Helper));
      auto *Read = HB.CreateAlignedLoad(B.getInt32Ty(), Helper->getArg(0), Align(4));
      Read->setMetadata("ejit.period_const", MDNode::get(Ctx, {}));
      HB.CreateRet(Read);
      FieldLoad->replaceAllUsesWith(B.CreateCall(Helper, {Address}));
      FieldLoad->eraseFromParent();
    }
  }
  uint32_t AotCounter = 0;
  const bool FailFirstWindow = Data == PreparedDataCase::FailFirstWindow;
  if (Data == PreparedDataCase::PrivateCounter ||
      Data == PreparedDataCase::BoundAotCounter) {
    auto *F = M->getFunction(RepresentativeRuntime::entryName());
    IRBuilder<> B(&*F->getEntryBlock().getFirstInsertionPt());
    const bool Bind = Data == PreparedDataCase::BoundAotCounter;
    auto *Counter = new GlobalVariable(
        *M, B.getInt32Ty(), false,
        Bind ? GlobalValue::ExternalLinkage : GlobalValue::InternalLinkage,
        B.getInt32(0), Bind ? "rep_aot_counter" : "entry.private_counter");
    auto *Old = B.CreateLoad(B.getInt32Ty(), Counter);
    Old->setVolatile(true);
    B.CreateStore(B.CreateAdd(Old, B.getInt32(1)), Counter)->setVolatile(true);
  }
  ASSERT_FALSE(verifyModule(*M, &errs()));
  std::string BC;
  raw_string_ostream OS(BC);
  WriteBitcodeToFile(*M, OS);
  Config C;
  C.compileMode = CompileMode::Async;
  C.optLevel = OptimizationLevel::L2;
  C.enablePgo = C.enableRepresentativeSharing = true;
  C.preserveDimensions = StaticGuard;
  EJitRuntimeState OwnerState, PeerState;
  EJitModuleLoader OwnerLoader, PeerLoader;
  ASSERT_TRUE(OwnerLoader.registerBitcode(RepresentativeRuntime::entryName(),
      reinterpret_cast<const uint8_t *>(BC.data()), BC.size()));
  OwnerState.getRegistry().registerArray("cell", "cfg", Rows, kCells);
  if (StaticGuard) {
    if (IndexedStaticPointer)
      OwnerState.getRegistry().registerArray("static", "rep_static_cfg",
                                             StaticBinding, 0);
    else
      OwnerState.getRegistry().registerStaticVar("rep_static_cfg", StaticBinding);
    if (StaticPointer)
      ASSERT_TRUE(OwnerState.getRegistry().registerPointerPeriodBounds(
          "rep_static_cfg", StaticRoot, sizeof(StaticConfig)));
  }
  if (GlobalPointer) {
    OwnerState.getRegistry().registerArray("cell", "rep_pointer_cfg", &Pointer,
                                           0);
    if (PointerBounds)
      ASSERT_TRUE(OwnerState.getRegistry().registerPointerPeriodBounds(
          "rep_pointer_cfg", Pointer,
          PointerChain ? sizeof(Pointers) : sizeof(Values)));
    if (PointerChain)
      ASSERT_TRUE(OwnerState.getRegistry().registerPointerPeriodBounds(
          "rep_pointer_leaf", Values.data(), sizeof(Values)));
  }
  EJitCompileDriver Owner(C, OwnerState, OwnerLoader);
  EJitCompileDriver Peer(C, PeerState, PeerLoader);
  registerCrossCoreOwnerSymbols(Owner);
  if (StaticGuard)
    Owner.registerSymbol("rep_static_cfg", StaticBinding);
  if (GlobalPointer)
    Owner.registerSymbol("rep_pointer_cfg", &Pointer);
  if (Data == PreparedDataCase::BoundAotCounter)
    Owner.registerSymbol("rep_aot_counter", &AotCounter);
  if (FailFirstWindow) {
    // Install the one-shot fault before starting the real asynchronous owner.
    EJitCoreId::setCurrentForTest(6);
    ASSERT_TRUE(Owner.ensureJitEngine());
    auto *Emitter = Owner.getJitEngine()->preparedEmitter();
    ASSERT_NE(Emitter, nullptr);
    Emitter->failNextWindowAllocationForTest();
  }
  auto *OP = Owner.sharedTaskPool();
  auto *PP = Peer.sharedTaskPool();
  OP->setCodeSharingEnabled(true);
  PP->setCodeSharingEnabled(true);
  OP->setPrepareCodeCallback(&crossCoreHostCodeAlreadyExecutable, nullptr);
  PP->setPrepareCodeCallback(&crossCoreHostCodeAlreadyExecutable, nullptr);
  OP->setPgoEnabled(true, kQuota);
  EJitCoreId::setCurrentForTest(6);
  ASSERT_TRUE(Owner.startSharedTaskPool());
  for (unsigned Cell = 0; Cell < Values.size(); ++Cell)
    ASSERT_TRUE(OP->setInstanceEnabled(RepresentativeRuntime::cellSlot(), Cell, true));
  ASSERT_TRUE(OP->setInstanceEnabled(RepresentativeRuntime::trpSlot(), 1, true));
  EJitCoreId::setCurrentForTest(16);
  ASSERT_TRUE(Peer.startSharedTaskPool());
  CrossCoreOwnerShutdown Shutdown{OP};
  if (RejectWrongFormal) {
    const EJitDimPair Dims[] = {{RepresentativeRuntime::cellSlot(), 0},
                                {RepresentativeRuntime::trpSlot(), 1}};
    const EJitBoundPtrDescriptor Wrong{&Values[0], sizeof(Values[0]), 2};
    uint64_t Token = 0;
    for (unsigned I = 0; I < 8192 && !Token; ++I) {
      auto R = PP->compileOrGet(RepresentativeRuntime::funcIndex(), Dims, 2,
                                nullptr, &Wrong, 1, &Token);
      EXPECT_EQ(R.fnPtr, nullptr);
      if (R.hasReadToken) PP->releaseRead(R.bucketIndex);
      if (!Token) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_NE(Token, 0u);
    EJitSharedTaskPool::RequestAttemptSnapshot A;
    for (unsigned I = 0; I < 8192; ++I) {
      if (OP->requestAttemptStatus(Token, A) && A.retained) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_TRUE(A.retained);
    EXPECT_EQ(A.terminalReason, EJitRequestAttemptReason::CompileFailure);
    EXPECT_EQ(A.flags & EJitAttemptBorrowPending, 0u);
    EXPECT_EQ(Owner.representativeDriverMetadataForTest().groupHandles, 0u);
    EXPECT_EQ(OP->state()->pgoActiveFunctionCount.loadAcquire(), 0u);
  }
  uint64_t RetiredSessions = 0;
  if (CancelBeforeSampling) {
    const EJitDimPair RepDims[] = {{RepresentativeRuntime::cellSlot(), 0},
                                   {RepresentativeRuntime::trpSlot(), 1}};
    uint64_t RepToken = 0;
    for (unsigned I = 0; I < 8192 && !RepToken; ++I) {
      auto R = PP->compileOrGet(RepresentativeRuntime::funcIndex(), RepDims, 2,
                                nullptr, &Values[0], sizeof(Values[0]), 3);
      if (R.fnPtr && R.hasReadToken) {
        for (const auto &Slot : OP->state()->buckets[R.bucketIndex].slots)
          if (Slot.fnPtr.loadAcquire() == reinterpret_cast<uintptr_t>(R.fnPtr))
            RepToken = Slot.attemptToken;
        // No actual execution is needed: the attempt is about to be cancelled.
      }
      if (R.hasReadToken) PP->releaseRead(R.bucketIndex);
      if (!RepToken) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_NE(RepToken, 0u);
    const EJitDimPair WaitDims[] = {{RepresentativeRuntime::cellSlot(), 1},
                                    {RepresentativeRuntime::trpSlot(), 1}};
    for (unsigned I = 0; I < 8192 &&
         !Owner.representativeDriverMetadataForTest().waiters; ++I) {
      auto R = PP->compileOrGet(RepresentativeRuntime::funcIndex(), WaitDims, 2,
                                nullptr, &Values[1], sizeof(Values[1]), 3);
      EXPECT_EQ(R.fnPtr, nullptr);
      if (R.hasReadToken) PP->releaseRead(R.bucketIndex);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(Owner.representativeDriverMetadataForTest().waiters, 1u);
    const auto Old = Owner.representativeDriverMetadataForTest();
    ASSERT_TRUE(OP->cancelRequestAttempt(RepToken));
    for (unsigned I = 0; I < 8192 &&
         Owner.representativeDriverMetadataForTest().pendingCandidateBorrows; ++I)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    EXPECT_EQ(Owner.representativeDriverMetadataForTest().candidateBindings, 0u);
    for (uint64_t Token : Old.pendingCandidateAttempts) {
      EJitSharedTaskPool::RequestAttemptSnapshot A;
      if (OP->requestAttemptStatus(Token, A))
        EXPECT_EQ(A.flags & EJitAttemptBorrowPending, 0u);
    }
    EJitSharedDiagnostics Before{}, After{};
    OP->getDiagnostics(Before);
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    OP->getDiagnostics(After);
    EXPECT_EQ(After.tier1Compiles, Before.tier1Compiles);
    EXPECT_EQ(After.attemptLiveCount, 0u);
    RetiredSessions = 1;
  }
  std::array<void *, 6> Final{};
  uint32_t Executions = 0;
  auto Drive = [&] {
    for (unsigned Round = 0; Round < 8192; ++Round) {
      bool Complete = true;
      for (unsigned Cell = 0; Cell < Values.size(); ++Cell) {
        EJitDimPair Dims[] = {{RepresentativeRuntime::cellSlot(), Cell},
                              {RepresentativeRuntime::trpSlot(), 1}};
        auto R = PP->compileOrGet(RepresentativeRuntime::funcIndex(), Dims, 2,
                                  nullptr, &Values[Cell], sizeof(Values[Cell]), 3);
        EXPECT_TRUE(crossCoreRoutingStatus(R.status));
        Final[Cell] = R.fnPtr;
        Complete &= R.fnPtr != nullptr;
        if (R.fnPtr) {
          ++Executions;
          const uint32_t X = Round % 63 + 1;
          const uint32_t Extra =
              StaticGuard ? StaticConfig[1] + (StaticConfig[0] ? X : Cell) : 0;
          executeAndCheckRows(Rows, R.fnPtr, Cell, 1, X, &Values[Cell], Extra);
        }
        if (R.hasReadToken) PP->releaseRead(R.bucketIndex);
      }
      if (Complete && OP->liveRequestAttemptCount() == 0 &&
          OP->pendingCount() == 0)
        return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
  };
  ASSERT_TRUE(Drive());
  for (unsigned Cell = 1; Cell < 6; ++Cell) {
    if (FailFirstWindow) {
      EXPECT_NE(Final[Cell], Final[0]);
      EXPECT_EQ(Final[Cell], Final[1]);
    } else if (Data == PreparedDataCase::PrivateCounter || (Unequal && Cell == 5))
      EXPECT_NE(Final[Cell], Final[0]);
    else
      EXPECT_EQ(Final[Cell], Final[0]);
  }

  EJitGroupDiagnostics D;
  EJitGroupSnapshot S;
  EJitFrozenProfileBundle B;
  size_t Groups = 0;
  ASSERT_TRUE(Owner.representativeSnapshot(D, S, Groups, B));
  EXPECT_EQ(Groups, Unequal ? 2u : 1u);
  EXPECT_EQ(D.representativeSessions, Groups + RetiredSessions);
  EXPECT_GE(D.representativeDispatches, Groups * kQuota);
  EXPECT_LE(D.representativeDispatches, Groups * kQuota + RetiredSessions);
  EXPECT_EQ(D.physicalCodeObjects,
            Data == PreparedDataCase::PrivateCounter ? 0u : Groups);
  EJitSharedDiagnostics Pool{};
  OP->getDiagnostics(Pool);
  EXPECT_EQ(Pool.tier1Compiles, Groups + RetiredSessions);
  EXPECT_EQ(Pool.tier2Compiles, 6u);
  if (Data != PreparedDataCase::None) {
    const auto Counts = Owner.pipelineStats();
    EXPECT_EQ(Counts.candidate, 6u);
    EXPECT_EQ(Counts.final, 6u);
    // The fault also routes the representative T2 through ordinary emission.
    EXPECT_EQ(Counts.ordinary, FailFirstWindow ? 2u : 1u);
    if (FailFirstWindow)
      EXPECT_EQ(D.sharedPhysicalReuses, 4u);
    EXPECT_EQ(Counts.independentPrepared,
              Data == PreparedDataCase::PrivateCounter ? 6u : 0u);
    EXPECT_EQ(D.representativeDispatches, kQuota);
    EXPECT_EQ(Pool.compileFailed, 0u);
    EXPECT_EQ(OP->liveRequestAttemptCount(), 0u);
    if (Data == PreparedDataCase::BoundAotCounter)
      EXPECT_EQ(AotCounter, Executions);
    if (Data == PreparedDataCase::PrivateCounter) {
      std::atomic<bool> Stop{false}, Valid{true};
      std::thread Reader([&] {
        while (!Stop.load()) {
          auto S = Owner.pipelineStats();
          if (S.final != 6 || S.ordinary != 1 || S.independentPrepared != 6)
            Valid.store(false);
        }
      });
      OP->ownerShutdown();
      Stop.store(true);
      Reader.join();
      EXPECT_TRUE(Valid.load());
      EXPECT_EQ(Owner.pipelineStats().independentPrepared, 6u);
    }
  }

  if (StaticGuard) {
    const auto Original = Final;
    StaticConfig[1] = 37; // Unmarked: visible immediately in the settled T2.
    ASSERT_TRUE(Drive());
    EXPECT_EQ(Final, Original);

    // All six members use trp=1. Deactivate their common dimension before
    // updating the shared guard. The root, bindings and arguments stay put.
    EJitCoreId::setCurrentForTest(6);
    ASSERT_TRUE(OP->setInstanceEnabled(RepresentativeRuntime::trpSlot(), 1, false));
    StaticConfig[0] = 0;
    ASSERT_TRUE(OP->setInstanceEnabled(RepresentativeRuntime::trpSlot(), 1, true));
    EJitCoreId::setCurrentForTest(16);
    ASSERT_TRUE(Drive());
    for (void *Fn : Final)
      EXPECT_EQ(Fn, Final[0]);
    // A merely dynamic guard could return the right values, but would not
    // produce a different candidate identity and a second sampling group.
    ASSERT_TRUE(Owner.representativeSnapshot(D, S, Groups, B));
    EXPECT_EQ(Groups, 2u);
    EXPECT_EQ(D.representativeSessions, 2u);
    EXPECT_EQ(D.representativeDispatches, 2u * kQuota);
    EXPECT_EQ(D.physicalCodeObjects, 2u);
    OP->getDiagnostics(Pool);
    EXPECT_EQ(Pool.tier2Compiles, 12u);
    EXPECT_EQ(Pool.compileFailed, 0u);

    // Return to the first candidate from the peer. Its frozen profile still
    // exists, but no cell kept the first physical identity across the toggle.
    // Never accept that old code by group ID alone. The first late member
    // emits again; the other five reuse it after exact comparison.
    ASSERT_TRUE(PP->setInstanceEnabled(RepresentativeRuntime::trpSlot(), 1, false));
    StaticConfig[0] = 1;
    ASSERT_TRUE(PP->setInstanceEnabled(RepresentativeRuntime::trpSlot(), 1, true));
    ASSERT_TRUE(Drive());
    EXPECT_NE(Final[0], Original[0]);
    for (void *Fn : Final)
      EXPECT_EQ(Fn, Final[0]);
    ASSERT_TRUE(Owner.representativeSnapshot(D, S, Groups, B));
    EXPECT_EQ(Groups, 2u);
    EXPECT_EQ(D.representativeDispatches, 2u * kQuota);
    EXPECT_EQ(D.physicalCodeObjects, 3u);
    EXPECT_EQ(D.independentPhysicalObjects, 0u);
    EXPECT_EQ(D.sharedPhysicalReuses, 15u);
    OP->getDiagnostics(Pool);
    EXPECT_EQ(Pool.tier2Compiles, 18u);
    EXPECT_EQ(Pool.compileFailed, 0u);
  }

  if (FoldBound && !Unequal) {
    // Only an inactive version may replace the bound object's contents.
    void *OldShared = Final[0];
    EJitCoreId::setCurrentForTest(6);
    ASSERT_TRUE(OP->setInstanceEnabled(RepresentativeRuntime::cellSlot(), 5, false));
    Values[5] = 73;
    ASSERT_TRUE(OP->setInstanceEnabled(RepresentativeRuntime::cellSlot(), 5, true));
    EJitCoreId::setCurrentForTest(16);
    ASSERT_TRUE(Drive());
    EXPECT_EQ(Final[0], OldShared);
    EXPECT_NE(Final[5], OldShared);
    ASSERT_TRUE(Owner.representativeSnapshot(D, S, Groups, B));
    EXPECT_EQ(Groups, 2u);
    EXPECT_GE(D.representativeDispatches, 2u * kQuota);
    EXPECT_LE(D.representativeDispatches, 2u * kQuota + RetiredSessions);
    EXPECT_EQ(D.physicalCodeObjects, 2u);
  }
}

TEST(EJitCrossCoreRuntime, EqualBoundFieldsShareAcrossSixAddressesAndRebind) {
  checkBoundPointerMemberSharing(true, false);
}

TEST(EJitCrossCoreRuntime, DifferentBoundFieldsDoNotShareWrongConstants) {
  checkBoundPointerMemberSharing(true, true);
}

TEST(EJitCrossCoreRuntime, PreservedGlobalPointerFieldsShareAndRebind) {
  for (bool Bounds : {false, true}) {
    SCOPED_TRACE(Bounds);
    checkBoundPointerMemberSharing(true, false, false, false,
                                   PreparedDataCase::None, true, Bounds);
  }
}

TEST(EJitCrossCoreRuntime, DifferentPreservedGlobalPointerFieldsStaySeparate) {
  for (bool Bounds : {false, true}) {
    SCOPED_TRACE(Bounds);
    checkBoundPointerMemberSharing(true, true, false, false,
                                   PreparedDataCase::None, true, Bounds);
  }
}

TEST(EJitCrossCoreRuntime, PreservedAddressShapesShareAndRebind) {
  for (auto Shape : {PreservedAddressCase::Integer,
                     PreservedAddressCase::PointerHelper,
                     PreservedAddressCase::PointerChain}) {
    SCOPED_TRACE(static_cast<unsigned>(Shape));
    checkBoundPointerMemberSharing(true, false, false, false,
                                   PreparedDataCase::None, true, true, Shape);
  }
}

TEST(EJitCrossCoreRuntime, UnequalPreservedAddressShapesStaySeparate) {
  for (auto Shape : {PreservedAddressCase::Integer,
                     PreservedAddressCase::PointerHelper,
                     PreservedAddressCase::PointerChain}) {
    SCOPED_TRACE(static_cast<unsigned>(Shape));
    checkBoundPointerMemberSharing(true, true, false, false,
                                   PreparedDataCase::None, true, true, Shape);
  }
}

TEST(EJitCrossCoreRuntime, StaticScalarGuardSharesSixMembersAndRebinds) {
  checkBoundPointerMemberSharing(false, false, false, false,
                                 PreparedDataCase::None, false, false,
                                 PreservedAddressCase::StaticScalar);
}

TEST(EJitCrossCoreRuntime, StaticPointerGuardSharesSixMembersAndRebinds) {
  checkBoundPointerMemberSharing(false, false, false, false,
                                 PreparedDataCase::None, false, false,
                                 PreservedAddressCase::StaticPointer);
}

TEST(EJitCrossCoreRuntime, IndexedStaticPointerGuardSharesSixMembersAndRebinds) {
  checkBoundPointerMemberSharing(false, false, false, false,
                                 PreparedDataCase::None, false, false,
                                 PreservedAddressCase::IndexedStaticPointer);
}

TEST(EJitCrossCoreRuntime, UnannotatedBoundLoadsStayDynamicInSharedCode) {
  checkBoundPointerMemberSharing(false, false);
}

TEST(EJitCrossCoreRuntime, CancelledBoundWaitersRequireFreshDescriptors) {
  checkBoundPointerMemberSharing(true, false, true);
}

TEST(EJitCrossCoreRuntime, BoundDescriptorMustMatchAnAnnotatedPointerFormal) {
  checkBoundPointerMemberSharing(true, false, false, true);
}

TEST(EJitCrossCoreRuntime, PrivateStateFallbackReusesFinalIRForAllSixMembers) {
  checkBoundPointerMemberSharing(false, false, false, false,
                                 PreparedDataCase::PrivateCounter);
}

TEST(EJitCrossCoreRuntime, WindowAllocationFailureKeeps64SamplesAndLateSharing) {
  checkBoundPointerMemberSharing(false, false, false, false,
                                 PreparedDataCase::FailFirstWindow);
}

TEST(EJitCrossCoreRuntime,
     VersionHashesCoverSharingAndPreparedIndependentFallback) {
  ASSERT_TRUE(configureVersionHashes(true));
  auto Cleanup = make_scope_exit([] {
    configureVersionHashes(false);
    resetVersionHashes();
  });
  for (bool Private : {false, true}) {
    resetVersionHashes();
    checkBoundPointerMemberSharing(false, false, false, false,
                                   Private ? PreparedDataCase::PrivateCounter
                                           : PreparedDataCase::None);
    const auto Stats = versionHashStats();
    EXPECT_EQ(Stats.count, 7u); // One representative T1 and six logical T2s.
    unsigned Physical = 0, Reused = 0;
    bool ComparableT2 = true;
    for (unsigned I = 0; I != Stats.count; ++I) {
      VersionHashRecord R;
      ASSERT_TRUE(getVersionHash(I, R));
      EXPECT_TRUE(R.irValid);
      EXPECT_TRUE(R.machine.valid);
      if (R.tier != unsigned(CompileTier::PGOUse))
        continue;
      ComparableT2 &= !R.truncated && R.machine.normalizedValid;
      Physical += R.stage == VersionHashStage::Linked;
      Reused += R.stage == VersionHashStage::Reused;
      if (R.stage == VersionHashStage::Reused) {
        EXPECT_GT(R.reusedFrom, 0u);
        EXPECT_LT(R.reusedFrom, R.sequence);
      }
    }
    EXPECT_EQ(Physical, Private ? 6u : 1u);
    EXPECT_EQ(Reused, Private ? 0u : 5u);
#if defined(EJIT_DIAG_ENABLE) && GTEST_HAS_STREAM_REDIRECTION
    if (!Private) {
      const auto OldLevel = gEJitDiagLevel;
      gEJitDiagLevel = EJIT_LOG_LVL_INFO;
      testing::internal::CaptureStdout();
      printVersionHashSummary(nullptr);
      const auto Output = testing::internal::GetCapturedStdout();
      gEJitDiagLevel = OldLevel;
      const char *Expected = ComparableT2
          ? "[VERSION_HASH_OVERVIEW] T2 functions=1 body_candidates=1/1 "
            "all_equal=1 partial_equal=0 different=0 single=0 unknown=0\n"
          : "[VERSION_HASH_OVERVIEW] T2 functions=1 body_candidates=0/1 "
            "all_equal=0 partial_equal=0 different=0 single=0 unknown=1\n";
      EXPECT_EQ(Output.find(Expected), 0u) << Output;
    }
#endif
  }
}

TEST(EJitCrossCoreRuntime,
     AotBoundStatePersistsAcrossRepresentativeTiersAndCells) {
  checkBoundPointerMemberSharing(false, false, false, false,
                                 PreparedDataCase::BoundAotCounter);
}

static void checkPgoFirst130EntriesSixCellsSixTrps(bool ConcurrentPeers,
                                                   bool MixedPrivate = false) {
  CrossCoreReset Reset;
  initRuntimeOnce();
  ASSERT_EQ(ejit_fold_snapshot_config(1, 0), 0);
  resetVersionHashes();
  auto ResetSnapshots = make_scope_exit([] {
    configureFoldSnapshots(false);
    configureVersionHashes(false);
    resetVersionHashes();
  });
  constexpr unsigned Entries = 130, Cells = 6, Trps = 6;
  constexpr unsigned Identities = Entries * Cells * Trps;
  const unsigned PrivateEntries = MixedPrivate ? 36 : 0;
  std::vector<CellRow> Rows(Entries * kCells);
  std::vector<uint32_t> Values(Identities, 19);
  Values.back() = 41; // An unequal authorized field must not reuse wrong code.
  std::vector<std::string> Names(Entries), Configs(Entries), Bitcodes(Entries);
  std::vector<uint32_t> Indices(Entries);
  std::vector<
      std::array<uintptr_t, EJIT_ICACHE_DIM_SIZE * EJIT_ICACHE_DIM_SIZE>>
      Tables(Entries);
  ejitIcacheClearAll();
  auto ClearRegistrations = make_scope_exit([] { ejitIcacheClearAll(); });
  Config C;
  C.compileMode = CompileMode::Async;
  C.optLevel = OptimizationLevel::L2;
  C.enablePgo = C.enableRepresentativeSharing = true;
  EJitRuntimeState OwnerState, PeerState;
  EJitModuleLoader OwnerLoader, PeerLoader;
  for (unsigned E = 0; E < Entries; ++E) {
    Names[E] = "entry_pgo_first_" + std::to_string(E);
    Configs[E] = "cfg_pgo_first_" + std::to_string(E);
    for (unsigned Cell = 0; Cell < kCells; ++Cell)
      Rows[E * kCells + Cell].gain = 7 + E;
    LLVMContext Context;
    auto M = buildEntryModule(Context, Names[E], Configs[E], true, true);
    if (E < PrivateEntries) {
      auto *F = M->getFunction(Names[E]);
      IRBuilder<> B(&*F->getEntryBlock().getFirstInsertionPt());
      auto *Counter = new GlobalVariable(
          *M, B.getInt32Ty(), false, GlobalValue::InternalLinkage,
          B.getInt32(0), "entry.private_counter");
      auto *Old = B.CreateLoad(B.getInt32Ty(), Counter);
      Old->setVolatile(true);
      B.CreateStore(B.CreateAdd(Old, B.getInt32(1)), Counter)
          ->setVolatile(true);
    }
    ASSERT_FALSE(verifyModule(*M, &errs()));
    raw_string_ostream OS(Bitcodes[E]);
    WriteBitcodeToFile(*M, OS);
    ASSERT_TRUE(OwnerLoader.registerBitcode(
        Names[E], reinterpret_cast<const uint8_t *>(Bitcodes[E].data()),
        Bitcodes[E].size()));
    Indices[E] = EJitFuncRegistry::instance().lookup(Names[E]);
    OwnerState.getRegistry().registerArray("cell", Configs[E],
                                           &Rows[E * kCells], kCells);
    ASSERT_EQ(ejitIcacheRegisterSlot(Indices[E], Tables[E].data(), 2),
              EJitIcacheRegResult::Ok);
  }
  EJitCompileDriver Owner(C, OwnerState, OwnerLoader);
  EJitCompileDriver Peer(C, PeerState, PeerLoader);
  registerCrossCoreOwnerSymbols(Owner);
  for (unsigned E = 0; E < Entries; ++E)
    Owner.registerSymbol(Configs[E], &Rows[E * kCells]);
  auto *OP = Owner.sharedTaskPool();
  auto *PP = Peer.sharedTaskPool();
  OP->setCodeSharingEnabled(true);
  PP->setCodeSharingEnabled(true);
  OP->setPrepareCodeCallback(&crossCoreHostCodeAlreadyExecutable, nullptr);
  PP->setPrepareCodeCallback(&crossCoreHostCodeAlreadyExecutable, nullptr);
  OP->setPgoEnabled(true, kQuota, 4,
                    PrivateEntries ? EJitSharedTaskPool::DefaultSampleInterval : 1);
  struct SlowCompiler {
    EJitCompileDriver *Driver;
    unsigned Calls = 0;
    bool Failed = false;
  } Slow{&Owner};
  OP->setCompiler(
      +[](void *Ctx, const EJitCompileRequest &Req, void **Out) {
        auto &S = *static_cast<SlowCompiler *>(Ctx);
        ++S.Calls;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        if (!S.Failed && decodeReqTier(Req.funcIndex) == kEJitTierPgoUse &&
            Req.t1DispatchLimit) {
          S.Failed = true;
          S.Driver->failNextRepresentativeTier2ForTest(2);
        }
        *Out = S.Driver->compileNow(Req);
        return *Out != nullptr;
      },
      &Slow);
  EJitCoreId::setCurrentForTest(6);
  ASSERT_TRUE(Owner.startSharedTaskPool());
  for (unsigned I = 0; I < Cells; ++I)
    ASSERT_TRUE(
        OP->setInstanceEnabled(RepresentativeRuntime::cellSlot(), I, true));
  for (unsigned I = 0; I < Trps; ++I)
    ASSERT_TRUE(
        OP->setInstanceEnabled(RepresentativeRuntime::trpSlot(), I, true));
  EJitCoreId::setCurrentForTest(16);
  ASSERT_TRUE(Peer.startSharedTaskPool());
  CrossCoreOwnerShutdown Shutdown{OP};
  std::array<EJitRuntimeState, Cells - 1> ExtraStates;
  std::array<EJitModuleLoader, Cells - 1> ExtraLoaders;
  std::vector<std::unique_ptr<EJitCompileDriver>> ExtraPeers;
  std::array<EJitSharedTaskPool *, Cells> PeerPools{};
  PeerPools[0] = PP;
  if (ConcurrentPeers) {
    for (unsigned I = 1; I < Cells; ++I) {
      ExtraPeers.push_back(std::make_unique<EJitCompileDriver>(
          C, ExtraStates[I - 1], ExtraLoaders[I - 1]));
      auto *Pool = ExtraPeers.back()->sharedTaskPool();
      Pool->setCodeSharingEnabled(true);
      Pool->setPrepareCodeCallback(&crossCoreHostCodeAlreadyExecutable,
                                   nullptr);
      EJitCoreId::setCurrentForTest(16 + I);
      ASSERT_TRUE(ExtraPeers.back()->startSharedTaskPool());
      PeerPools[I] = Pool;
    }
  }
  std::vector<void *> Final(Identities, nullptr);
  std::vector<unsigned> Order(Identities);
  for (unsigned I = 0; I < Identities; ++I)
    Order[I] = I;
  std::mt19937 Shuffle(13066);
  std::shuffle(Order.begin(), Order.end(), Shuffle);
  std::atomic<unsigned> Done{0};
  std::atomic<unsigned> RetryFallbacks{0};
  const auto Start = std::chrono::steady_clock::now();
  const auto Deadline = Start + std::chrono::seconds(180);
  auto Call = [&](unsigned Caller) {
    EJitCoreId::setCurrentForTest(16 + Caller);
    auto *CallerPool = PeerPools[Caller];
    std::vector<unsigned> CallerOrder;
    for (unsigned N : Order)
      if (!ConcurrentPeers || (N / Trps) % Cells == Caller)
        CallerOrder.push_back(N);
    std::mt19937 CallerShuffle(13066 + Caller);
    for (unsigned Round = 0; Done.load() != Identities &&
                             std::chrono::steady_clock::now() < Deadline;
         ++Round) {
      for (unsigned N : CallerOrder) {
        const unsigned E = N / (Cells * Trps);
        const unsigned Cell = (N / Trps) % Cells;
        const unsigned Trp = N % Trps;
        if (Final[N])
          continue;
        const EJitDimPair Dims[] = {{RepresentativeRuntime::cellSlot(), Cell},
                                    {RepresentativeRuntime::trpSlot(), Trp}};
        const uint32_t X = Round % 31 + 1;
        void *Fast = nullptr;
        if (CallerPool->icacheTry(Indices[E], Dims, 2, &Fast)) {
          Final[N] = Fast;
          ++Done;
          executeAndCheckRows(&Rows[E * kCells], Fast, Cell, Trp, X,
                              &Values[N]);
          continue;
        }
        const uint64_t Resolve = CallerPool->icacheBeginResolve();
        auto R = CallerPool->compileOrGet(Indices[E], Dims, 2, nullptr,
                                          &Values[N], sizeof(Values[N]), 3);
#if defined(EJIT_SRE_TASKPOOL_NO_RECLAIM) && defined(EJIT_SRE_SHARED_CODE_POINTERS)
        // Shared members also prepare a cold peer outside the bucket lock.
        // Publication/revalidation races must retry just like private members;
        // abandoning this caller would strand its remaining identities.
        if (R.status == EJitCompileOrGetStatus::OffMode &&
            R.readyButNotShareable && R.fastPathTerminal && !R.fnPtr &&
            !R.hasReadToken) {
          RetryFallbacks.fetch_add(1, std::memory_order_relaxed);
          continue;
        }
#endif
        ASSERT_TRUE(crossCoreRoutingStatus(R.status) ||
                    R.status == EJitCompileOrGetStatus::QueueFullFallback)
            << "status=" << static_cast<unsigned>(R.status)
            << " readyButNotShareable=" << R.readyButNotShareable
            << " caller=" << Caller << " cell=" << Cell << " trp=" << Trp
            << " entry=" << Names[E] << " entryIndex=" << E
            << " funcIndex=" << Indices[E] << " identityIndex=" << N
            << " round=" << Round << " hasReadToken=" << R.hasReadToken
            << " bucketIndex=" << unsigned(R.bucketIndex)
            << " fastPathTerminal=" << R.fastPathTerminal
            << " resolveToken=" << Resolve;
        if (R.fnPtr) {
          executeAndCheckRows(&Rows[E * kCells], R.fnPtr, Cell, Trp, X,
                              &Values[N]);
          CallerPool->icacheFill(Indices[E], R.fnPtr, Dims, 2, Resolve);
        }
        if (R.hasReadToken)
          CallerPool->releaseRead(R.bucketIndex);
      }
      std::shuffle(CallerOrder.begin(), CallerOrder.end(), CallerShuffle);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  };
  if (ConcurrentPeers) {
    std::vector<std::thread> Callers;
    for (unsigned I = 0; I < Cells; ++I)
      Callers.emplace_back(Call, I);
    for (auto &Caller : Callers)
      Caller.join();
  } else {
    Call(0);
  }
  EJitCoreId::setCurrentForTest(16);
  EJitSharedDiagnostics Diag{};
  OP->getDiagnostics(Diag);
  const auto Millis = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - Start)
                          .count();
  ::testing::Test::RecordProperty("ready_identities", Done.load());
  ::testing::Test::RecordProperty("retry_fallbacks", RetryFallbacks.load());
  ::testing::Test::RecordProperty("elapsed_ms", Millis);
  ::testing::Test::RecordProperty("t1_compiles", Diag.tier1Compiles);
  ::testing::Test::RecordProperty("t2_publications", Diag.tier2Compiles);
  ::testing::Test::RecordProperty("attempt_highwater", Diag.attemptHighWater);
  ::testing::Test::RecordProperty("priority_serviced", Diag.ownerPgoServiced);
  EXPECT_EQ(Diag.executePrepareFailed, 0u);
  ASSERT_EQ(Done.load(), Identities)
      << "active=" << Diag.pgoActiveFunctionCount
      << " waiting=" << Diag.admissionWaiting << " queued=" << Diag.queueDepth
      << " failures=" << Diag.compileFailed;
  for (unsigned E = 0; E < Entries; ++E)
    for (unsigned I = 1; I < Cells * Trps; ++I)
      if (E < PrivateEntries || (E == Entries - 1 && I == Cells * Trps - 1))
        EXPECT_NE(Final[E * Cells * Trps + I], Final[E * Cells * Trps]);
      else
        EXPECT_EQ(Final[E * Cells * Trps + I], Final[E * Cells * Trps]);
  for (unsigned I = 0; I < 5000 && OP->liveRequestAttemptCount(); ++I)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  EJitGroupDiagnostics D;
  EJitGroupSnapshot S;
  EJitFrozenProfileBundle B;
  size_t Groups = 0;
  ASSERT_TRUE(Owner.representativeSnapshot(D, S, Groups, B));
  EXPECT_EQ(Groups, Entries + 1u);
  ::testing::Test::RecordProperty("representative_sessions",
                                  D.representativeSessions);
  ::testing::Test::RecordProperty("real_t1_dispatches",
                                  D.representativeDispatches);
  ::testing::Test::RecordProperty("physical_t2_objects", D.physicalCodeObjects);
  EXPECT_EQ(D.representativeSessions, Entries + 1u);
  EXPECT_EQ(D.representativeDispatches, (Entries + 1u) * kQuota);
  unsigned CapturedFinals = 0, CapturedProfiles = 0;
  const auto Hashes = versionHashStats();
  for (unsigned I = 0; I < Hashes.count; ++I) {
    VersionHashRecord R;
    ASSERT_TRUE(getVersionHash(I, R));
    if (R.tier == unsigned(CompileTier::Instrumented)) {
      EXPECT_EQ(R.stage, VersionHashStage::Linked);
      ++CapturedProfiles;
      continue;
    }
    if (R.tier != unsigned(CompileTier::PGOUse) ||
        (R.stage != VersionHashStage::Linked &&
         R.stage != VersionHashStage::Reused))
      continue;
    auto Snapshot = getFoldSnapshot(R.sequence);
    ASSERT_TRUE(Snapshot);
    EXPECT_FALSE(Snapshot->fields.empty());
    EXPECT_EQ(Snapshot->ownerGeneration, R.ownerGeneration);
    EXPECT_EQ(Snapshot->source, R.source);
    ++CapturedFinals;
  }
  // Compilation covers every identity even when diagnostic capture is full.
  const uint64_t ExpectedRecords = Identities + D.representativeSessions;
  EXPECT_EQ(Hashes.count, std::min<uint64_t>(ExpectedRecords, Hashes.capacity));
  EXPECT_EQ(Hashes.full, ExpectedRecords - Hashes.count);
  EXPECT_EQ(CapturedProfiles + CapturedFinals, Hashes.count);
  EXPECT_LE(CapturedProfiles, D.representativeSessions);
  EXPECT_GT(CapturedFinals, 0u);
  if (!Hashes.full)
    EXPECT_EQ(CapturedFinals, Identities);
  ::testing::Test::RecordProperty("captured_finals", CapturedFinals);
  ::testing::Test::RecordProperty("hash_capture_full", Hashes.full);
  EXPECT_EQ(foldSnapshotStats().dropped, 0u);
  EXPECT_EQ(D.physicalCodeObjects, Entries + 1u - PrivateEntries);
  EXPECT_EQ(D.bundlePublications, Entries + 1u);
  EXPECT_EQ(OP->liveRequestAttemptCount(), 0u);
  EXPECT_EQ(OP->pendingCount(), 0u);
  OP->getDiagnostics(Diag);
  EXPECT_EQ(Diag.pgoActiveFunctionCount, 0u);
  EXPECT_EQ(Diag.admissionWaiting, 0u);
  EXPECT_EQ(Diag.tier1Compiles, Entries + 1u);
  EXPECT_GE(Diag.ownerPgoServiced, Entries + 1u);
  EXPECT_GE(Diag.compileFailed, 1u);
  if (MixedPrivate) {
    EXPECT_EQ(Diag.executePrepareFailed, 0u);
    const auto Pipelines = Owner.pipelineStats();
    EXPECT_EQ(Pipelines.final, Identities);
    EXPECT_EQ(Pipelines.ordinary, Entries + 1u);
    EXPECT_EQ(Pipelines.independentPrepared, PrivateEntries * Cells * Trps);
    ::testing::Test::RecordProperty("final_pipelines", Pipelines.final);
    ::testing::Test::RecordProperty("ordinary_pipelines", Pipelines.ordinary);
    ::testing::Test::RecordProperty("independent_prepared",
                                    Pipelines.independentPrepared);
  }
  const uint64_t NextAttempt = OP->state()->nextAttemptToken.loadAcquire();
  for (unsigned E = 0; E < Entries; ++E)
    for (unsigned Cell = 0; Cell < Cells; ++Cell)
      for (unsigned Trp = 0; Trp < Trps; ++Trp) {
        const EJitDimPair Dims[] = {{RepresentativeRuntime::cellSlot(), Cell},
                                    {RepresentativeRuntime::trpSlot(), Trp}};
        void *Fast = nullptr;
        ASSERT_TRUE(PP->icacheTry(Indices[E], Dims, 2, &Fast));
        const unsigned N = (E * Cells + Cell) * Trps + Trp;
        EXPECT_EQ(Fast, Final[N]);
        executeAndCheckRows(&Rows[E * kCells], Fast, Cell, Trp, 5, &Values[N]);
      }
  EXPECT_EQ(OP->state()->nextAttemptToken.loadAcquire(), NextAttempt);
}

TEST(EJitCrossCoreRuntime, PgoFirst130EntriesSixCellsSixTrps) {
  checkPgoFirst130EntriesSixCellsSixTrps(false);
}

TEST(EJitCrossCoreRuntime, PgoFirst130EntriesSixConcurrentCellCallers) {
  checkPgoFirst130EntriesSixCellsSixTrps(true);
}

TEST(EJitCrossCoreRuntime, MixedSharing130EntriesSixConcurrentCellCallers) {
  checkPgoFirst130EntriesSixCellsSixTrps(true, true);
}

TEST(EJitCrossCoreRuntime,
     RepresentativeSamplingDoesNotWaitForWorkerAndRetriesWithoutProducer) {
  checkPeerExecutes64T1AndConsumesOwnerTier2(/*Bound=*/false,
                                          /*PauseSampling=*/true);
}

TEST(EJitCrossCoreRuntime, RepresentativeRetriesAfterBundleWithoutProducer) {
  checkPeerExecutes64T1AndConsumesOwnerTier2(false, true, 2);
}

TEST(EJitCrossCoreRuntime, RepresentativeRetriesAfterLinkWithoutProducer) {
  checkPeerExecutes64T1AndConsumesOwnerTier2(false, true, 3);
}

TEST(EJitCrossCoreRuntime,
     IndependentDriversExecute64T1AndPublishDistinctTier2PerMember) {
  CrossCoreReset Reset;
  initRuntimeOnce();
  auto *Rows = RepresentativeRuntime::rows();
  Rows[0].gain = 7;
  Rows[0].live[0] = Rows[0].live[1] = 0;
  Rows[6].gain = 13;
  Rows[6].live[0] = Rows[6].live[1] = 0;

  Config C;
  C.compileMode = CompileMode::Async;
  C.optLevel = OptimizationLevel::L2;
  C.enablePgo = true;
  C.enableRepresentativeSharing = true;
  ASSERT_TRUE(C.enableProfileAudit);

  EJitRuntimeState OwnerState, PeerState;
  EJitModuleLoader OwnerLoader, PeerLoader;
  const auto &BC = RepresentativeRuntime::bitcode();
  ASSERT_TRUE(OwnerLoader.registerBitcode(
      RepresentativeRuntime::entryName(),
      reinterpret_cast<const uint8_t *>(BC.data()), BC.size()));
  OwnerState.getRegistry().registerArray("cell", "cfg", Rows, kCells);
  EJitCompileDriver Owner(C, OwnerState, OwnerLoader);
  EJitCompileDriver Peer(C, PeerState, PeerLoader);
  registerCrossCoreOwnerSymbols(Owner);

  auto *OP = Owner.sharedTaskPool();
  auto *PP = Peer.sharedTaskPool();
  OP->setCodeSharingEnabled(true);
  PP->setCodeSharingEnabled(true);
  OP->setPrepareCodeCallback(&crossCoreHostCodeAlreadyExecutable, nullptr);
  PP->setPrepareCodeCallback(&crossCoreHostCodeAlreadyExecutable, nullptr);
  OP->setPgoEnabled(true, kQuota);

  EJitCoreId::setCurrentForTest(6);
  ASSERT_TRUE(Owner.startSharedTaskPool());
  ASSERT_TRUE(OP->setInstanceEnabled(RepresentativeRuntime::cellSlot(), 0,
                                     true));
  ASSERT_TRUE(OP->setInstanceEnabled(RepresentativeRuntime::cellSlot(), 6,
                                     true));
  ASSERT_TRUE(OP->setInstanceEnabled(RepresentativeRuntime::trpSlot(), 1,
                                     true));
  EJitCoreId::setCurrentForTest(16);
  ASSERT_TRUE(Peer.startSharedTaskPool());
  ASSERT_TRUE(Owner.representativeSharingActive());
  ASSERT_TRUE(Peer.representativeSharingActive());
  ASSERT_EQ(OP->state(), PP->state());
  CrossCoreOwnerShutdown Shutdown{OP};

  struct Path {
    void *T1 = nullptr;
    void *T2 = nullptr;
    unsigned Executed = 0;
  };

  auto RunMember = [&](uint32_t Cell, uint32_t Gain) {
    Path P;
    const EJitDimPair Dims[] = {{RepresentativeRuntime::cellSlot(), Cell},
                                {RepresentativeRuntime::trpSlot(), 1}};
    for (unsigned Try = 0; Try != 16384 && P.Executed != kQuota; ++Try) {
      EJitCoreId::setCurrentForTest(16);
      auto R = PP->compileOrGet(RepresentativeRuntime::funcIndex(), Dims, 2,
                                nullptr);
      EXPECT_TRUE(crossCoreRoutingStatus(R.status));
      if (R.fnPtr) {
        if (!P.T1)
          P.T1 = R.fnPtr;
        if (R.fnPtr == P.T1) {
          EXPECT_EQ(R.status, EJitCompileOrGetStatus::CacheHit);
          executeAndCheckRows(Rows, R.fnPtr, Cell, 1, P.Executed + 1);
          ++P.Executed;
        } else {
          ADD_FAILURE() << "member cell " << Cell
                        << " changed physical code before quota closure";
        }
      } else {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      if (R.hasReadToken)
        PP->releaseRead(R.bucketIndex);
    }
    EXPECT_EQ(P.Executed, kQuota)
        << "peer did not execute the full quota for cell " << Cell;

    for (unsigned Try = 0; Try != 16384 && !P.T2; ++Try) {
      EJitCoreId::setCurrentForTest(16);
      auto R = PP->compileOrGet(RepresentativeRuntime::funcIndex(), Dims, 2,
                                nullptr);
      EXPECT_TRUE(crossCoreRoutingStatus(R.status));
      if (R.fnPtr && R.fnPtr != P.T1) {
        P.T2 = R.fnPtr;
        EXPECT_EQ(R.status, EJitCompileOrGetStatus::CacheHit);
        executeAndCheckRows(Rows, P.T2, Cell, 1, 65);
      } else if (!P.T2) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      if (R.hasReadToken)
        PP->releaseRead(R.bucketIndex);
    }
    EXPECT_NE(P.T1, nullptr);
    EXPECT_NE(P.T2, nullptr)
        << "peer did not consume the owner Tier-2 for cell " << Cell;
    EXPECT_NE(P.T1, P.T2);
    EXPECT_EQ(Rows[Cell].gain, Gain);
    return P;
  };

  Path Cell0 = RunMember(0, 7);
  Path Cell6 = RunMember(6, 13);
  ASSERT_NE(Cell0.T1, nullptr);
  ASSERT_NE(Cell0.T2, nullptr);
  ASSERT_NE(Cell6.T1, nullptr);
  ASSERT_NE(Cell6.T2, nullptr);
  EXPECT_NE(Cell0.T1, Cell6.T1);
  EXPECT_NE(Cell0.T2, Cell6.T2);
  EXPECT_NE(Cell0.T2, Cell6.T1);
  EXPECT_NE(Cell6.T2, Cell0.T1);

  EJitGroupDiagnostics BeforeReentryD;
  EJitGroupSnapshot BeforeReentryS;
  EJitFrozenProfileBundle BeforeReentryB;
  size_t BeforeReentryGroups = 0;
  ASSERT_TRUE(Owner.representativeSnapshot(
      BeforeReentryD, BeforeReentryS, BeforeReentryGroups, BeforeReentryB));

  // Re-entry proves the old generation's Tier-2 is not reused and that the
  // updated binding reaches a new logical Tier-1 generation/output. The
  // instrumented Tier-1 pointer itself may be physically reused by the
  // non-reclaiming code pool, so physical T1 pointer inequality is not a
  // lifecycle contract. This intentionally stops at the new T1 boundary; it
  // does not claim a second post-update Tier-2 lifecycle.
  EJitCoreId::setCurrentForTest(6);
  ASSERT_TRUE(OP->setInstanceEnabled(RepresentativeRuntime::cellSlot(), 0,
                                     false));
  Rows[0].gain = 11;
  ASSERT_TRUE(OP->setInstanceEnabled(RepresentativeRuntime::cellSlot(), 0,
                                     true));
  const EJitDimPair ReboundDims[] = {{RepresentativeRuntime::cellSlot(), 0},
                                     {RepresentativeRuntime::trpSlot(), 1}};
  void *Rebound = nullptr;
  for (unsigned Try = 0; Try != 16384 && !Rebound; ++Try) {
    EJitCoreId::setCurrentForTest(16);
    auto R = PP->compileOrGet(RepresentativeRuntime::funcIndex(), ReboundDims,
                              2, nullptr);
    EXPECT_TRUE(crossCoreRoutingStatus(R.status));
    if (R.fnPtr) {
      Rebound = R.fnPtr;
      EXPECT_NE(Rebound, Cell0.T2);
      executeAndCheckRows(Rows, Rebound, 0, 1, 3);
    } else {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (R.hasReadToken)
      PP->releaseRead(R.bucketIndex);
  }
  EXPECT_NE(Rebound, nullptr);

  EJitGroupDiagnostics D;
  EJitGroupSnapshot S;
  EJitFrozenProfileBundle B;
  size_t Groups = 0;
  ASSERT_TRUE(Owner.representativeSnapshot(D, S, Groups, B));
  EXPECT_GT(D.representativeSessions, BeforeReentryD.representativeSessions);
  EXPECT_GT(Groups, BeforeReentryGroups);
  std::printf("[FORMAL-ROUTING-UNEQUAL64] peer-drivers=2 cell0-t1=%p "
              "cell0-t2=%p cell6-t1=%p cell6-t2=%p t1=64/64 groups=%zu "
              "rebound-t1=%p\n",
              Cell0.T1, Cell0.T2, Cell6.T1, Cell6.T2, Groups, Rebound);
}

// Explicit policies share the init and worker, but never the traditional
// entry's candidate state, optimizer, sampling quota or physical code.
void checkSelectiveRuntime(bool Sharing, bool Preserved) {
  CrossCoreReset Reset;
  initRuntimeOnce();
  auto *Rows = RepresentativeRuntime::rows();
  for (unsigned Cell = 0; Cell != 2; ++Cell) {
    Rows[Cell].gain = 7;
    for (auto &V : Rows[Cell].live) V = 0;
  }
  Config C;
  C.compileMode = CompileMode::Async;
  C.enablePgo = true;
  C.enableRepresentativeSharing = Sharing;
  C.preserveDimensions = Preserved;
  EJitRuntimeState OS, PS;
  EJitModuleLoader OL, PL;
  const std::string Names[] = {RepresentativeRuntime::entryName(),
                             RepresentativeRuntime::pressureEntryNames()[0]};
  const uint32_t Indices[] = {RepresentativeRuntime::funcIndex(),
                             RepresentativeRuntime::pressureFuncIndices()[0]};
  std::string BC[2];
  for (unsigned E = 0; E != 2; ++E) {
    LLVMContext Context;
    auto M = buildEntryModule(Context, Names[E]);
    raw_string_ostream Out(BC[E]);
    WriteBitcodeToFile(*M, Out);
    ASSERT_TRUE(OL.registerBitcode(Names[E],
        reinterpret_cast<const uint8_t *>(BC[E].data()), BC[E].size()));
    const uint32_t Policy = E ? EJIT_VERSION_POLICY_TRADITIONAL
                              : EJIT_VERSION_POLICY_SELECTED;
    ASSERT_TRUE(OL.registerVersionPolicy(Names[E], Policy));
    ASSERT_TRUE(PL.registerVersionPolicy(Names[E], Policy));
  }
  OS.getRegistry().registerArray("cell", "cfg", Rows, kCells);
  EJitCompileDriver Owner(C, OS, OL), Peer(C, PS, PL);
  registerCrossCoreOwnerSymbols(Owner);
  auto *OP = Owner.sharedTaskPool();
  auto *PP = Peer.sharedTaskPool();
  for (auto *P : {OP, PP}) {
    P->setCodeSharingEnabled(true);
    P->setPrepareCodeCallback(&crossCoreHostCodeAlreadyExecutable, nullptr);
    ASSERT_TRUE(P->setRequestAttemptsEnabled(true));
    P->setPgoEnabled(true, kQuota, 1);
  }
  EJitCoreId::setCurrentForTest(6);
  ASSERT_TRUE(Owner.startSharedTaskPool());
  CrossCoreOwnerShutdown Shutdown{OP};
  for (unsigned I = 0; I != 2; ++I) {
    ASSERT_TRUE(OP->setInstanceEnabled(RepresentativeRuntime::cellSlot(), I, true));
    ASSERT_TRUE(OP->setInstanceEnabled(RepresentativeRuntime::trpSlot(), I, true));
  }
  EJitCoreId::setCurrentForTest(16);
  ASSERT_TRUE(Peer.startSharedTaskPool());
  EXPECT_EQ(PP->representativeEntryEnabled(Indices[0]), Sharing);
  EXPECT_FALSE(PP->representativeEntryEnabled(Indices[1]));

  // A failed ordinary T1 must release the sole active-PGO admission. It must
  // not consume the representative failure hook or create a candidate borrow.
  struct Compiler {
    EJitCompileDriver *Driver;
    uint32_t Traditional;
    std::atomic<unsigned> FailT1{1}, FailT2{1};
    static bool run(void *Opaque, const EJitCompileRequest &Req, void **Fn) {
      auto &Self = *static_cast<Compiler *>(Opaque);
      if (stripReqTier(Req.funcIndex) == Self.Traditional) {
        auto &Fail = decodeReqTier(Req.funcIndex) == kEJitTierInstrumented
                         ? Self.FailT1 : Self.FailT2;
        if (Fail.exchange(0)) { *Fn = nullptr; return false; }
      }
      *Fn = Self.Driver->compileNow(Req);
      return *Fn != nullptr;
    }
  } Compile{&Owner, Indices[1]};
  OP->setCompiler(&Compiler::run, &Compile);
  std::vector<void *> TraditionalT2;
  void *SelectedT2 = nullptr;
  for (unsigned E : {1u, 0u}) {
    const auto Before = Owner.pipelineStats();
    for (unsigned Cell = 0; Cell != 2; ++Cell)
      for (unsigned Trp = 0; Trp != 2; ++Trp) {
        const EJitDimPair Dims[] = {{RepresentativeRuntime::cellSlot(), Cell},
                                   {RepresentativeRuntime::trpSlot(), Trp}};
        void *T1 = nullptr, *T2 = nullptr;
        unsigned Executed = 0;
        const bool SharedMember = !E && Sharing && SelectedT2;
        for (unsigned Try = 0; Try != 16384 && !T2; ++Try) {
          auto R = PP->compileOrGet(Indices[E], Dims, 2, nullptr);
          if (R.fnPtr) {
            if (SharedMember || (T1 && R.fnPtr != T1)) {
              T2 = R.fnPtr;
              executeAndCheckRows(Rows, T2, Cell, Trp, 17);
            } else {
              if (!T1) T1 = R.fnPtr;
              if (Executed < kQuota) {
                executeAndCheckRows(Rows, T1, Cell, Trp, ++Executed);
                // Another traditional identity cannot take this active slot
                // or park itself in the representative admission queue.
                if (E && Executed == 1 && Cell == 0 && Trp == 0) {
                  const EJitDimPair OtherDims[] = {
                      {RepresentativeRuntime::cellSlot(), 1},
                      {RepresentativeRuntime::trpSlot(), 1}};
                  auto Other = PP->compileOrGet(Indices[E], OtherDims, 2, nullptr);
                  EXPECT_EQ(Other.fnPtr, nullptr);
                  if (Other.hasReadToken) PP->releaseRead(Other.bucketIndex);
                }
              }
            }
          }
          if (R.hasReadToken) PP->releaseRead(R.bucketIndex);
          if (!T2 && (!R.fnPtr || Executed == kQuota))
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        ASSERT_NE(T2, nullptr) << E << ':' << Cell << ':' << Trp;
        EXPECT_EQ(Executed, SharedMember ? 0u : kQuota);
        if (E) {
          EXPECT_EQ(std::count(TraditionalT2.begin(), TraditionalT2.end(), T2), 0);
          TraditionalT2.push_back(T2);
        } else if (SelectedT2 && Sharing) {
          EXPECT_EQ(T2, SelectedT2);
        } else {
          SelectedT2 = T2;
        }
      }
    const auto After = Owner.pipelineStats();
    if (E) {
      EXPECT_EQ(After.candidate, Before.candidate);
      const auto Metadata = Owner.representativeDriverMetadataForTest();
      EXPECT_EQ(Metadata.candidateBudgetDefers, 0u);
      EXPECT_EQ(Metadata.candidateBindings, 0u);
      EXPECT_EQ(Metadata.waiters, 0u);
      EXPECT_EQ(Metadata.sessions, 0u);
      EXPECT_EQ(Metadata.groupHandles, 0u);
      EXPECT_EQ(OP->state()->admissionWaiting.loadAcquire(), 0u);
    }
  }
  EXPECT_EQ(Compile.FailT1.load(), 0u);
  EXPECT_EQ(Compile.FailT2.load(), 0u);
  EXPECT_EQ(OP->state()->pgoActiveFunctionCount.loadAcquire(), 0u);
  if (Sharing) {
    EJitGroupDiagnostics D;
    EJitGroupSnapshot S;
    EJitFrozenProfileBundle B;
    size_t Groups = 0;
    ASSERT_TRUE(Owner.representativeSnapshot(D, S, Groups, B));
    EXPECT_EQ(Groups, 1u);
    EXPECT_EQ(S.representative.dispatchCount, kQuota);
  } else {
    EXPECT_FALSE(Owner.representativeSharingActive());
    EXPECT_EQ(Owner.pipelineStats().candidate, 0u);
  }
  EJitCoreId::setCurrentForTest(6);
  OP->ownerShutdown();
  EXPECT_FALSE(Owner.hasTier1StateForTest());
}

TEST(EJitSelectiveRuntime, MixedRepresentativeAndTraditional64CellTrp) {
  checkSelectiveRuntime(true, false);
}
TEST(EJitSelectiveRuntime, MixedPreservedAndTraditional64CellTrp) {
  checkSelectiveRuntime(false, true);
}
TEST(EJitSelectiveRuntime, SelectedOrdinaryRemainsOrdinary64CellTrp) {
  checkSelectiveRuntime(false, false);
}

TEST(EJitSelectiveRuntime, OptimizerChoiceIsPerRequestAndPreservedIRIsDistinct) {
  RepresentativeRuntime::initializeTargets();
  LLVMContext Context;
  auto M = std::make_unique<Module>("selective-ir", Context);
  M->setTargetTriple(Triple(sys::getDefaultTargetTriple()));
  IRBuilder<> B(Context);
  auto *F = Function::Create(FunctionType::get(B.getInt32Ty(), {B.getInt32Ty()}, false),
                             GlobalValue::ExternalLinkage, "route_ir", *M);
  F->setMetadata("ejit.metadata", MDNode::get(Context, {
      MDNode::get(Context, {MDString::get(Context, "ejit_entry")}),
      MDNode::get(Context, {MDString::get(Context, "ejit_dim"),
                           MDString::get(Context, "cell"),
                           ConstantAsMetadata::get(B.getInt32(0))})}));
  B.SetInsertPoint(BasicBlock::Create(Context, "entry", F));
  B.CreateRet(B.CreateAdd(F->getArg(0), B.getInt32(3)));
  std::string BC;
  raw_string_ostream Out(BC);
  WriteBitcodeToFile(*M, Out);
  Config C;
  C.preserveDimensions = true;
  EJitRuntimeState State;
  auto Engine = EJitOrcEngine::Create(C, State.getRegistry(), State);
  ASSERT_TRUE(bool(Engine)) << toString(Engine.takeError());
  SpecializationContext Spec;
  Spec.fnName = "route_ir";
  Spec.dimensions.push_back({"cell", 5});
  EJitCodeIdentityScope Scope;
  Scope.entry = Spec.fnName;
  Scope.compilerPolicy = "selective-test";
  Scope.source.fill(1);
  std::string IR[3];
  for (unsigned I = 0; I != 3; ++I) {
    Spec.traditionalVersion = I == 1;
    (*Engine)->setActiveContext(&Spec);
    auto Prepared = (*Engine)->prepareFinalCode(BC, I + 1, Spec.fnName, Scope);
    ASSERT_TRUE(bool(Prepared)) << toString(Prepared.takeError());
    IR[I] = (*Prepared)->identity().canonicalIR().str();
  }
  EXPECT_EQ(IR[0], IR[2]);
  EXPECT_NE(IR[0], IR[1]);
  EXPECT_NE(IR[1].find("ret i32 8"), std::string::npos);
  (*Engine)->setActiveContext(nullptr);

  // A compile-time preserved default must not override either ordinary route.
  C.preserveDimensions = false;
  EJitRuntimeState OrdinaryState;
  auto Ordinary = EJitOrcEngine::Create(C, OrdinaryState.getRegistry(), OrdinaryState);
  ASSERT_TRUE(bool(Ordinary)) << toString(Ordinary.takeError());
  Spec.traditionalVersion = false;
  (*Ordinary)->setActiveContext(&Spec);
  auto Prepared = (*Ordinary)->prepareFinalCode(BC, 4, Spec.fnName, Scope);
  ASSERT_TRUE(bool(Prepared)) << toString(Prepared.takeError());
  EXPECT_EQ((*Prepared)->identity().canonicalIR(), IR[1]);
  (*Ordinary)->setActiveContext(nullptr);
}

TEST(EJitSelectiveRuntime, ContradictoryPoliciesRejectPeerAttach) {
  CrossCoreReset Reset;
  initRuntimeOnce();
  Config C;
  C.compileMode = CompileMode::Async;
  C.enablePgo = true;
  C.enableRepresentativeSharing = true;
  EJitRuntimeState OS, PS;
  EJitModuleLoader OL, PL;
  ASSERT_EQ(OL.versionPolicyFingerprint(), 0u);
  ASSERT_TRUE(OL.registerVersionPolicy(RepresentativeRuntime::entryName(),
                                      EJIT_VERSION_POLICY_SELECTED));
  ASSERT_TRUE(PL.registerVersionPolicy(RepresentativeRuntime::entryName(),
                                      EJIT_VERSION_POLICY_TRADITIONAL));
  EJitCompileDriver Owner(C, OS, OL), Peer(C, PS, PL);
  EJitCoreId::setCurrentForTest(6);
  ASSERT_TRUE(Owner.startSharedTaskPool());
  CrossCoreOwnerShutdown Shutdown{Owner.sharedTaskPool()};
  EJitCoreId::setCurrentForTest(16);
  EXPECT_FALSE(Peer.startSharedTaskPool());
}

TEST(EJitSelectiveRuntime, NoListPreservesLegacyAttachFingerprint) {
  CrossCoreReset Reset;
  initRuntimeOnce();
  Config C;
  C.compileMode = CompileMode::Async;
  C.enablePgo = true;
  C.enableRepresentativeSharing = true;
  EJitRuntimeState OS, PS;
  EJitModuleLoader OL, PL;
  EXPECT_EQ(OL.getVersionPolicy(RepresentativeRuntime::funcIndex()),
            EJIT_VERSION_POLICY_INHERIT);
  EXPECT_EQ(OL.versionPolicyFingerprint(), 0u);
  EJitCompileDriver Owner(C, OS, OL), Peer(C, PS, PL);
  EJitCoreId::setCurrentForTest(6);
  ASSERT_TRUE(Owner.startSharedTaskPool());
  CrossCoreOwnerShutdown Shutdown{Owner.sharedTaskPool()};
  EXPECT_EQ(Owner.sharedTaskPool()->state()->registrationFingerprint.loadAcquire(),
            sharedCompilePolicyFingerprint(
                EJitFuncRegistry::instance().fingerprint(),
                EJitLifecycleRegistry::instance().fingerprint(), C));
  EJitCoreId::setCurrentForTest(16);
  EXPECT_TRUE(Peer.startSharedTaskPool());
  EXPECT_TRUE(Peer.sharedTaskPool()->representativeEntryEnabled(
      RepresentativeRuntime::funcIndex()));
}

void checkCandidateAotFallback(EJitCandidateLimits Limits,
                               bool MissingBinding = false) {
  CrossCoreReset Reset;
  initRuntimeOnce();
  ASSERT_TRUE(reuseDiagnosticStore().configure("*", 2));
  auto *Rows = RepresentativeRuntime::rows();
  Rows[0].gain = 7;
  Rows[0].live[0] = Rows[0].live[1] = 0;

  Config C;
  C.compileMode = CompileMode::Async;
  C.optLevel = OptimizationLevel::L2;
  C.enablePgo = true;
  C.enableRepresentativeSharing = true;
  ASSERT_TRUE(C.enableProfileAudit);

  EJitRuntimeState OwnerState, PeerState;
  EJitModuleLoader OwnerLoader, PeerLoader;
  const auto &BC = RepresentativeRuntime::bitcode();
  ASSERT_TRUE(OwnerLoader.registerBitcode(
      RepresentativeRuntime::entryName(),
      reinterpret_cast<const uint8_t *>(BC.data()), BC.size()));
  OwnerState.getRegistry().registerArray("cell", "cfg", Rows, kCells);
  EJitCompileDriver Owner(C, OwnerState, OwnerLoader);
  EJitCompileDriver Peer(C, PeerState, PeerLoader);
  if (MissingBinding) {
    Owner.registerSymbol("cfg", Rows);
    Owner.registerSymbol("__llvm_profile_runtime",
                         &RepresentativeRuntime::profileRuntime());
  } else {
    registerCrossCoreOwnerSymbols(Owner);
  }
  Owner.setCandidateLimitsForTest(Limits);

  auto *OP = Owner.sharedTaskPool();
  auto *PP = Peer.sharedTaskPool();
  OP->setCodeSharingEnabled(true);
  PP->setCodeSharingEnabled(true);
  OP->setPrepareCodeCallback(&crossCoreHostCodeAlreadyExecutable, nullptr);
  PP->setPrepareCodeCallback(&crossCoreHostCodeAlreadyExecutable, nullptr);
  OP->setPgoEnabled(true, kQuota);

  EJitCoreId::setCurrentForTest(6);
  ASSERT_TRUE(Owner.startSharedTaskPool());
  ASSERT_TRUE(OP->setInstanceEnabled(RepresentativeRuntime::cellSlot(), 0,
                                     true));
  ASSERT_TRUE(OP->setInstanceEnabled(RepresentativeRuntime::trpSlot(), 1,
                                     true));
  EJitCoreId::setCurrentForTest(16);
  ASSERT_TRUE(Peer.startSharedTaskPool());
  CrossCoreOwnerShutdown Shutdown{OP};

  const EJitDimPair Dims[] = {{RepresentativeRuntime::cellSlot(), 0},
                              {RepresentativeRuntime::trpSlot(), 1}};
  EJitCoreId::setCurrentForTest(16);
  uint64_t BudgetToken = 0;
  auto Budget = PP->compileOrGet(RepresentativeRuntime::funcIndex(), Dims, 2,
                                 nullptr, nullptr, 0, &BudgetToken);
  ASSERT_EQ(Budget.status, EJitCompileOrGetStatus::EnqueuedPending);
  ASSERT_NE(BudgetToken, 0u);
  EXPECT_EQ(Budget.fnPtr, nullptr);
  EXPECT_FALSE(Budget.hasReadToken);
  if (Budget.hasReadToken)
    PP->releaseRead(Budget.bucketIndex);
  for (unsigned Wait = 0; Wait != 1000 && OP->liveRequestAttemptCount(); ++Wait)
    std::this_thread::sleep_for(std::chrono::milliseconds(1));

  auto OwnerMeta = Owner.representativeDriverMetadataForTest();
  if (MissingBinding)
    EXPECT_EQ(OwnerMeta.candidateBudgetDefers, 0u);
  else
    EXPECT_GE(OwnerMeta.candidateBudgetDefers, 1u);
  EXPECT_EQ(OwnerMeta.pendingCandidateBorrows, 0u);
  EXPECT_EQ(OwnerMeta.candidateBindings, 0u);
  EXPECT_EQ(OP->liveRequestAttemptCount(), 0u);
  EXPECT_EQ(OP->pendingCount(), 0u);
  if (!MissingBinding) {
    const uint64_t NextToken = OP->state()->nextAttemptToken.loadAcquire();
    for (unsigned I = 0; I < 10000; ++I) {
      uint64_t Token = UINT64_MAX;
      auto Retry = PP->compileOrGet(RepresentativeRuntime::funcIndex(), Dims, 2,
                                    nullptr, nullptr, 0, &Token);
      ASSERT_EQ(Retry.status, EJitCompileOrGetStatus::PgoAdmissionDeferred);
      ASSERT_EQ(Token, 0u);
    }
    EXPECT_EQ(OP->state()->nextAttemptToken.loadAcquire(), NextToken);
    EXPECT_EQ(Owner.representativeDriverMetadataForTest().candidateBudgetDefers,
              OwnerMeta.candidateBudgetDefers);
    EJitSharedDiagnostics Diag{};
    OP->getDiagnostics(Diag);
    EXPECT_EQ(Diag.candidateBudgetRetained, 1u);
    EXPECT_EQ(Diag.candidateBudgetSuppressed, 10000u);
    EXPECT_EQ(Diag.attemptLiveCount, 0u);
    EXPECT_EQ(Diag.queueDepth, 0u);
    EXPECT_EQ(Diag.pgoActiveFunctionCount, 0u);
    EJitSharedTaskPool::RequestAttemptSnapshot Attempt;
    ASSERT_TRUE(OP->requestAttemptStatus(BudgetToken, Attempt));
    EXPECT_EQ(Attempt.terminalReason,
              EJitRequestAttemptReason::CandidateBudget);

    ASSERT_TRUE(
        OP->setInstanceEnabled(RepresentativeRuntime::cellSlot(), 0, false));
    EXPECT_EQ(
        OP->instanceBorrowStatus(
            RepresentativeRuntime::cellSlot(), 0,
            OP->state()->generation.loadAcquire(),
            OP->instanceVersionPublic(RepresentativeRuntime::cellSlot(), 0)),
        EJitSharedTaskPool::BorrowScopeStatus::Complete);
    ASSERT_TRUE(
        OP->setInstanceEnabled(RepresentativeRuntime::cellSlot(), 0, true));
    uint64_t RetryToken = 0;
    ASSERT_EQ(PP->compileOrGet(RepresentativeRuntime::funcIndex(), Dims, 2,
                               nullptr, nullptr, 0, &RetryToken)
                  .status,
              EJitCompileOrGetStatus::EnqueuedPending);
    EXPECT_GT(RetryToken, BudgetToken);
    for (unsigned Wait = 0; Wait != 1000 && OP->liveRequestAttemptCount();
         ++Wait)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    ASSERT_EQ(OP->liveRequestAttemptCount(), 0u);
    EXPECT_EQ(Owner.representativeDriverMetadataForTest().candidateBudgetDefers,
              OwnerMeta.candidateBudgetDefers + 1);
    std::printf("[BUDGET-SUPPRESSION] cell=0 trp=1 calls=10000 "
                "new_attempts=0 reclassifications=0 lifecycle_retry=1\n");

    // New lifecycles may retry, but must not restart the console flood.
    for (unsigned Round = 0; Round != 5; ++Round) {
      ASSERT_TRUE(
          OP->setInstanceEnabled(RepresentativeRuntime::cellSlot(), 0, false));
      ASSERT_TRUE(
          OP->setInstanceEnabled(RepresentativeRuntime::cellSlot(), 0, true));
      uint64_t Token = 0;
      ASSERT_EQ(PP->compileOrGet(RepresentativeRuntime::funcIndex(), Dims, 2,
                                 nullptr, nullptr, 0, &Token).status,
                EJitCompileOrGetStatus::EnqueuedPending);
      for (unsigned Wait = 0; Wait != 1000 && OP->liveRequestAttemptCount();
           ++Wait)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      ASSERT_EQ(OP->liveRequestAttemptCount(), 0u);
      const auto Meta = Owner.representativeDriverMetadataForTest();
      EXPECT_EQ(Meta.candidateBudgetDefers, Round + 3u);
      EXPECT_EQ(Meta.candidateBudgetLogs, std::min(Round + 3u, 4u));
      uint64_t Next = OP->state()->nextAttemptToken.loadAcquire();
      for (unsigned Retry = 0; Retry != 100; ++Retry)
        ASSERT_EQ(PP->compileOrGet(RepresentativeRuntime::funcIndex(), Dims,
                                   2, nullptr).status,
                  EJitCompileOrGetStatus::PgoAdmissionDeferred);
      EXPECT_EQ(OP->state()->nextAttemptToken.loadAcquire(), Next);
    }
    EJitReuseDiagnosticStore::ReasonSummary Summary;
    ASSERT_TRUE(reuseDiagnosticStore().summarize(Summary));
    uint64_t BudgetEvents = 0;
    for (unsigned I = 0; I < Summary.count; ++I)
      if (StringRef(Summary.reasons[I].stage) == "CANDIDATE" &&
          (StringRef(Summary.reasons[I].reason) == "GROUP_BUDGET" ||
           StringRef(Summary.reasons[I].reason) == "IDENTITY_BUDGET"))
        BudgetEvents += Summary.reasons[I].observations;
    EXPECT_EQ(BudgetEvents, 7u);
    EJitReuseDiagnosticStore::Snapshot Snapshot;
    ASSERT_TRUE(reuseDiagnosticStore().snapshot(Snapshot));
    ASSERT_NE(Snapshot.count, 0u);
    EXPECT_NE(Snapshot.records[Snapshot.count - 1].detail[0], '\0');

    EJitCandidateLimits Restored;
    Restored.maxGroups = 1;
    Owner.setCandidateLimitsForTest(Restored);
    void *T1 = nullptr;
    void *T2 = nullptr;
    unsigned Samples = 0;
    for (unsigned Try = 0; Try < 16000 && !T2; ++Try) {
      auto Hit = PP->compileOrGet(RepresentativeRuntime::funcIndex(), Dims, 2,
                                  nullptr);
      ASSERT_TRUE(crossCoreRoutingStatus(Hit.status));
      if (Hit.fnPtr) {
        if (!T1)
          T1 = Hit.fnPtr;
        if (Hit.fnPtr == T1) {
          ++Samples;
          executeAndCheck(Hit.fnPtr, 0, 1, Samples);
        } else {
          T2 = Hit.fnPtr;
          executeAndCheck(T2, 0, 1, 65);
        }
      }
      if (Hit.hasReadToken)
        PP->releaseRead(Hit.bucketIndex);
      if (!Hit.fnPtr)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_NE(T2, nullptr);
    EXPECT_EQ(Samples, kQuota);

    Rows[1].gain = Rows[0].gain;
    Rows[1].live[0] = Rows[1].live[1] = 0;
    ASSERT_TRUE(
        OP->setInstanceEnabled(RepresentativeRuntime::cellSlot(), 1, true));
    const EJitDimPair MemberDims[] = {{RepresentativeRuntime::cellSlot(), 1},
                                      {RepresentativeRuntime::trpSlot(), 1}};
    void *Member = nullptr;
    for (unsigned Try = 0; Try < 16000 && !Member; ++Try) {
      auto Hit = PP->compileOrGet(RepresentativeRuntime::funcIndex(),
                                  MemberDims, 2, nullptr);
      ASSERT_TRUE(crossCoreRoutingStatus(Hit.status));
      if (Hit.fnPtr) {
        Member = Hit.fnPtr;
        executeAndCheck(Member, 1, 1, 7);
      }
      if (Hit.hasReadToken)
        PP->releaseRead(Hit.bucketIndex);
      if (!Member)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(Member, T2) << "an exact existing group must work at maxGroups";
  }
}

TEST(EJitCrossCoreRuntime, CandidateGroupBudgetUsesAotAdmission) {
  EJitCandidateLimits Limits;
  Limits.maxGroups = 0;
  checkCandidateAotFallback(Limits);
}

TEST(EJitCrossCoreRuntime, CandidateIdentityBudgetUsesAotAdmission) {
  EJitCandidateLimits Limits;
  Limits.maxIdentityBytes = 0;
  checkCandidateAotFallback(Limits);
}

TEST(EJitCrossCoreRuntime, CandidateMissingBindingUsesFailureAotFallback) {
  checkCandidateAotFallback(EJitCandidateLimits{}, true);
}

TEST(EJitCrossCoreRuntime,
     DriverRetiresAllWaiterBorrowsBeforeSameKeyReclassification) {
  CrossCoreReset Reset;
  initRuntimeOnce();
  auto *Rows = RepresentativeRuntime::rows();
  Rows[0].gain = Rows[1].gain = Rows[2].gain = Rows[3].gain = 7;
  for (uint32_t Cell : {0u, 1u, 2u, 3u})
    Rows[Cell].live[0] = Rows[Cell].live[1] = 0;

  Config C;
  C.compileMode = CompileMode::Async;
  C.optLevel = OptimizationLevel::L2;
  C.enablePgo = true;
  C.enableRepresentativeSharing = true;
  ASSERT_TRUE(C.enableProfileAudit);

  EJitRuntimeState OwnerState, PeerState;
  EJitModuleLoader OwnerLoader, PeerLoader;
  const auto &BC = RepresentativeRuntime::bitcode();
  ASSERT_TRUE(OwnerLoader.registerBitcode(
      RepresentativeRuntime::entryName(),
      reinterpret_cast<const uint8_t *>(BC.data()), BC.size()));
  OwnerState.getRegistry().registerArray("cell", "cfg", Rows, kCells);
  EJitCompileDriver Owner(C, OwnerState, OwnerLoader);
  EJitCompileDriver Peer(C, PeerState, PeerLoader);
  registerCrossCoreOwnerSymbols(Owner);

  auto *OP = Owner.sharedTaskPool();
  auto *PP = Peer.sharedTaskPool();
  OP->setCodeSharingEnabled(true);
  PP->setCodeSharingEnabled(true);
  OP->setPrepareCodeCallback(&crossCoreHostCodeAlreadyExecutable, nullptr);
  PP->setPrepareCodeCallback(&crossCoreHostCodeAlreadyExecutable, nullptr);
  OP->setPgoEnabled(true, kQuota);

  EJitCoreId::setCurrentForTest(6);
  ASSERT_TRUE(Owner.startSharedTaskPool());
  for (uint32_t Cell : {0u, 1u, 2u, 3u})
    ASSERT_TRUE(OP->setInstanceEnabled(RepresentativeRuntime::cellSlot(),
                                       Cell, true));
  ASSERT_TRUE(OP->setInstanceEnabled(RepresentativeRuntime::trpSlot(), 1,
                                     true));
  EJitCoreId::setCurrentForTest(16);
  ASSERT_TRUE(Peer.startSharedTaskPool());
  CrossCoreOwnerShutdown Shutdown{OP};

  const EJitDimPair RepDims[] = {{RepresentativeRuntime::cellSlot(), 0},
                                 {RepresentativeRuntime::trpSlot(), 1}};
  void *OldT1 = nullptr;
  uint32_t HeldBucket = kEJitSharedCacheBuckets;
  for (unsigned Try = 0; Try != 4096 && !OldT1; ++Try) {
    EJitCoreId::setCurrentForTest(16);
    auto R = PP->compileOrGet(RepresentativeRuntime::funcIndex(), RepDims, 2,
                              nullptr);
    if (R.fnPtr) {
      OldT1 = R.fnPtr;
      HeldBucket = R.bucketIndex;
      // Keep this exact read token while cancellation races the owner slot.
      ASSERT_TRUE(R.hasReadToken);
    } else if (R.hasReadToken) {
      PP->releaseRead(R.bucketIndex);
    }
    if (!OldT1)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  ASSERT_NE(OldT1, nullptr);

  const EJitDimPair WaiterDims[] = {{RepresentativeRuntime::cellSlot(), 1},
                                    {RepresentativeRuntime::trpSlot(), 1}};
  const EJitDimPair WaiterDims2[] = {{RepresentativeRuntime::cellSlot(), 2},
                                     {RepresentativeRuntime::trpSlot(), 1}};
  const EJitDimPair WaiterDims3[] = {{RepresentativeRuntime::cellSlot(), 3},
                                     {RepresentativeRuntime::trpSlot(), 1}};
  uint32_t ExpectedWaiters = 0;
  for (const auto *Dims : {WaiterDims, WaiterDims2, WaiterDims3}) {
    ++ExpectedWaiters;
    for (unsigned Try = 0; Try != 4096; ++Try) {
      EJitCoreId::setCurrentForTest(16);
      auto R = PP->compileOrGet(RepresentativeRuntime::funcIndex(), Dims, 2,
                                nullptr);
      if (R.hasReadToken)
        PP->releaseRead(R.bucketIndex);
      auto M = Owner.representativeDriverMetadataForTest();
      if (M.waiters >= ExpectedWaiters)
        break;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }
  auto Before = Owner.representativeDriverMetadataForTest();
  ASSERT_GE(Before.waiters, 3u);
  ASSERT_GE(Before.pendingCandidateBorrows, 3u);
  EJitGroupDiagnostics BeforeD;
  EJitGroupSnapshot BeforeS;
  EJitFrozenProfileBundle BeforeB;
  size_t BeforeGroups = 0;
  ASSERT_TRUE(Owner.representativeSnapshot(BeforeD, BeforeS, BeforeGroups,
                                           BeforeB));
  ASSERT_TRUE(BeforeS.hasRepresentative);
  uint64_t OldAttempt = 0;
  ASSERT_LT(HeldBucket, kEJitSharedCacheBuckets);
  for (const auto &Slot : OP->state()->buckets[HeldBucket].slots)
    if (Slot.fnPtr.loadAcquire() == reinterpret_cast<uintptr_t>(OldT1)) {
      OldAttempt = Slot.attemptToken;
      break;
    }
  ASSERT_NE(OldAttempt, 0u);
  const uint32_t OldPoolGeneration = OP->state()->generation.loadAcquire();

  std::atomic<bool> CancelDone{false};
  bool Cancelled = false;
  std::thread Canceller([&] {
    EJitCoreId::setCurrentForTest(16);
    Cancelled = OP->cancelRequestAttempt(
        OldAttempt, EJitRequestAttemptReason::Cancelled);
    CancelDone.store(true, std::memory_order_release);
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(10));
  PP->releaseRead(HeldBucket);
  Canceller.join();
  EXPECT_TRUE(CancelDone.load(std::memory_order_acquire));
  EXPECT_TRUE(Cancelled);

  EJitSharedTaskPool::RequestAttemptSnapshot OldStatus;
  ASSERT_TRUE(OP->requestAttemptStatus(OldAttempt, OldStatus));
  EXPECT_EQ(OldStatus.flags & EJitAttemptBorrowPending, 0u);

  // A stale observation from the retired session must not charge the new
  // generation. It travels through the same peer mailbox as a real observer.
  EJitSharedTaskPool::DispatchObservation Late;
  Late.funcIndex = RepresentativeRuntime::funcIndex();
  Late.attemptToken = OldAttempt;
  Late.generation = OldPoolGeneration;
  Late.count = 1;
  Late.limit = kQuota;
  EJitCoreId::setCurrentForTest(16);
  EXPECT_FALSE(PP->submitRepresentativeDispatch(Late));

  // No producer retries: worker maintenance must retire the cancelled session
  // and elect a surviving waiter even while peers only inspect cache state.
  void *NewT1 = nullptr;
  for (unsigned Try = 0; Try != 8192 && !NewT1; ++Try) {
    EJitCoreId::setCurrentForTest(16);
    EJitGroupDiagnostics D;
    EJitGroupSnapshot S;
    EJitFrozenProfileBundle B;
    size_t Groups = 0;
    if (Owner.representativeSnapshot(D, S, Groups, B) && S.hasRepresentative &&
        S.representative.generation > BeforeS.representative.generation) {
      const EJitDimPair ElectedDims[] = {
          {RepresentativeRuntime::cellSlot(),
           static_cast<uint32_t>(S.representative.logicalKey & 255)},
          {RepresentativeRuntime::trpSlot(), 1}};
      auto Elected = PP->tryCacheHit(RepresentativeRuntime::funcIndex(),
                                     ElectedDims, 2);
      NewT1 = Elected.fnPtr;
      if (Elected.hasReadToken)
        PP->releaseRead(Elected.bucketIndex);
    }
    if (!NewT1)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  ASSERT_NE(NewT1, nullptr);

  EJitGroupDiagnostics AfterD;
  EJitGroupSnapshot AfterS;
  EJitFrozenProfileBundle AfterB;
  size_t AfterGroups = 0;
  ASSERT_TRUE(Owner.representativeSnapshot(AfterD, AfterS, AfterGroups,
                                           AfterB));
  auto After = Owner.representativeDriverMetadataForTest();
  EXPECT_GE(AfterD.waitersCancelled, BeforeD.waitersCancelled + 3u);
  // Old waiters may be retried automatically. New-generation borrows are
  // legitimate; retaining either old token is not. Check identity, not only
  // the aggregate number of pending members.
  for (uint64_t Token : Before.pendingCandidateAttempts) {
    EJitSharedTaskPool::RequestAttemptSnapshot Status;
    if (OP->requestAttemptStatus(Token, Status))
      EXPECT_EQ(Status.flags & EJitAttemptBorrowPending, 0u);
    EXPECT_FALSE(OP->completeRequestBorrow(Token));
    EXPECT_EQ(std::count(After.pendingCandidateAttempts.begin(),
                         After.pendingCandidateAttempts.end(), Token), 0);
  }
  EXPECT_LE(After.pendingCandidateBorrows, 3u);
  EXPECT_LE(After.waiters, 2u);
  EXPECT_LE(After.tier1Bindings, 1u);
  EXPECT_LE(After.sessions, 1u);
  EXPECT_LE(After.candidateBindings, 3u);
  ASSERT_TRUE(AfterS.hasRepresentative);
  EXPECT_NE(AfterS.representative.attemptToken, OldAttempt);
  EXPECT_GT(AfterS.representative.generation,
            BeforeS.representative.generation);

  // Reuse the same owner and logical keys across many generations. Resetting
  // the runtime between rounds would hide accumulation in owner-private maps.
  for (unsigned Round = 0; Round != 128; ++Round) {
    SCOPED_TRACE(Round);
    EJitGroupDiagnostics D;
    EJitGroupSnapshot S;
    EJitFrozenProfileBundle B;
    size_t Groups = 0;
    ASSERT_TRUE(Owner.representativeSnapshot(D, S, Groups, B));
    ASSERT_TRUE(S.hasRepresentative);
    const uint32_t Cell = static_cast<uint32_t>(S.representative.logicalKey & 255);
    const uint64_t OldGeneration = S.representative.generation;
    const EJitDimPair CurrentDims[] = {
        {RepresentativeRuntime::cellSlot(), Cell},
        {RepresentativeRuntime::trpSlot(), 1}};
    uint64_t Token = 0;
    for (unsigned Try = 0; Try != 4096 && !Token; ++Try) {
      auto Current = PP->compileOrGet(RepresentativeRuntime::funcIndex(),
                                       CurrentDims, 2, nullptr);
      if (Current.hasReadToken) {
        for (const auto &Slot : OP->state()->buckets[Current.bucketIndex].slots)
          if (Slot.fnPtr.loadAcquire() == reinterpret_cast<uintptr_t>(Current.fnPtr))
            Token = Slot.attemptToken;
        PP->releaseRead(Current.bucketIndex);
      }
      if (!Token)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_NE(Token, 0u);
    for (unsigned Try = 0; Try != 512; ++Try) {
      // The async miss does not report which candidate the worker has
      // admitted. Keep offering all three exact identities until all joined.
      for (uint32_t Offset = 0; Offset != 4; ++Offset) {
        const uint32_t Other = (Try + Offset) % 4;
        if (Other == Cell)
          continue;
        const EJitDimPair Dims[] = {{RepresentativeRuntime::cellSlot(), Other},
                                    {RepresentativeRuntime::trpSlot(), 1}};
        auto R = PP->compileOrGet(RepresentativeRuntime::funcIndex(), Dims, 2,
                                   nullptr);
        if (R.hasReadToken)
          PP->releaseRead(R.bucketIndex);
        ASSERT_EQ(R.fnPtr, nullptr);
      }
      if (Owner.representativeDriverMetadataForTest().waiters >= 3)
        break;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const auto Old = Owner.representativeDriverMetadataForTest();
    ASSERT_GE(Old.waiters, 3u);
    ASSERT_TRUE(OP->cancelRequestAttempt(Token, EJitRequestAttemptReason::Cancelled));
    // Re-enter the cancelled key before maintenance finishes the other keys.
    auto Retry = PP->compileOrGet(RepresentativeRuntime::funcIndex(),
                                   CurrentDims, 2, nullptr);
    if (Retry.hasReadToken)
      PP->releaseRead(Retry.bucketIndex);
    bool Ready = false;
    for (unsigned Try = 0; Try != 2048 && !Ready; ++Try) {
      ASSERT_TRUE(Owner.representativeSnapshot(D, S, Groups, B));
      if (S.hasRepresentative && S.representative.generation > OldGeneration) {
        const EJitDimPair Dims[] = {
            {RepresentativeRuntime::cellSlot(),
             static_cast<uint32_t>(S.representative.logicalKey & 255)},
            {RepresentativeRuntime::trpSlot(), 1}};
        auto R = PP->compileOrGet(RepresentativeRuntime::funcIndex(), Dims, 2,
                                   nullptr);
        Ready = R.fnPtr != nullptr;
        if (R.hasReadToken)
          PP->releaseRead(R.bucketIndex);
      }
      if (!Ready)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_TRUE(Ready);
    for (uint64_t OldToken : Old.pendingCandidateAttempts) {
      EJitSharedTaskPool::RequestAttemptSnapshot Status;
      if (OP->requestAttemptStatus(OldToken, Status))
        EXPECT_EQ(Status.flags & EJitAttemptBorrowPending, 0u);
      EXPECT_FALSE(OP->completeRequestBorrow(OldToken));
    }
    Late.attemptToken = Token;
    EXPECT_FALSE(PP->submitRepresentativeDispatch(Late));
    const auto M = Owner.representativeDriverMetadataForTest();
    EXPECT_LE(M.waiters, 3u);
    EXPECT_LE(M.tier1Bindings, 1u);
    EXPECT_LE(M.sessions, 1u);
    EXPECT_LE(M.candidateBindings, 4u);
    EXPECT_LE(M.pendingCandidateBorrows, 4u);
    EXPECT_LE(M.groupHandles, 1u);
    EXPECT_LE(M.timeoutCounts, 1u);
    EXPECT_LE(M.retiringGroups, 1u);
    EXPECT_LE(M.failedGroups, 1u);
    EXPECT_LE(OP->liveRequestAttemptCount(), 6u);
  }
}

} // namespace
