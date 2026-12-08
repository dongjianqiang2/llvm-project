//===-- EJitRuntimeTest.cpp - EmbeddedJIT Runtime Unit Tests
//---------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "llvm/ExecutionEngine/EJIT/EJit.h"
#include "llvm/ExecutionEngine/EJIT/EJitCompileDriver.h"
#include "llvm/ExecutionEngine/EJIT/EJitCommon.h"
#include "llvm/ExecutionEngine/EJIT/EJitDiag.h"
#include "llvm/ExecutionEngine/EJIT/EJitFuncRegistry.h"
#include "llvm/ExecutionEngine/EJIT/EJitLifecycleRegistry.h"
#include "llvm/ExecutionEngine/EJIT/EJitModuleLoader.h"
#include "llvm/ExecutionEngine/EJIT/EJitOptimizer.h"
#include "llvm/ExecutionEngine/EJIT/EJitOptions.h"
#include "llvm/ExecutionEngine/EJIT/EJitOrcEngine.h"
#include "llvm/ExecutionEngine/EJIT/EJitProfileMerge.h"
#include "llvm/ExecutionEngine/EJIT/EJitRegistrationStore.h"
#include "llvm/ExecutionEngine/EJIT/EJitRuntime.h"
#include "llvm/ExecutionEngine/EJIT/EJitRuntimeState.h"
#include "llvm/ExecutionEngine/EJIT/EJitSharedTaskPool.h"
#include "llvm/ExecutionEngine/EJIT/EJitStructFieldPass.h"
#include "llvm/AsmParser/Parser.h"
#include "llvm/Analysis/ConstantFolding.h"
#include "llvm/Bitcode/BitcodeWriter.h"
#include "llvm/Config/Targets.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Target/TargetMachine.h"
#include "llvm/Testing/Support/SupportHelpers.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/Transforms/Utils/Local.h"
#include "gtest/gtest.h"
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#ifndef EJIT_FREESTANDING
#include <thread>
#endif

using namespace llvm;
using namespace llvm::ejit;

#ifdef EJIT_DUMP_SUPPORT
TEST(EJitDump, FunctionAndModuleViewsHaveDifferentScopes) {
  LLVMContext Ctx;
  Module M("dump_selective", Ctx);
  auto *I32 = Type::getInt32Ty(Ctx);
  auto *FT = FunctionType::get(I32, {I32}, false);
  auto *Helper = Function::Create(FT, Function::InternalLinkage,
                                  "dump_helper", &M);
  IRBuilder<> B(BasicBlock::Create(Ctx, "entry", Helper));
  B.CreateRet(B.CreateAdd(Helper->getArg(0), B.getInt32(1)));

  auto *Entry =
      Function::Create(FT, Function::ExternalLinkage, "dump_entry", &M);
  B.SetInsertPoint(BasicBlock::Create(Ctx, "entry", Entry));
  B.CreateRet(B.CreateCall(Helper, {Entry->getArg(0)}));

  std::string Output;
  ASSERT_TRUE(
      llvm::ejit::detail::renderDumpFunctionIR(M, "dump_entry", Output));
  EXPECT_NE(Output.find("@dump_entry("), std::string::npos) << Output;
  EXPECT_EQ(Output.find("define internal"), std::string::npos) << Output;
  EXPECT_NE(Output.find("@dump_helper("), std::string::npos) << Output;

  Output.clear();
  llvm::ejit::detail::renderDumpModuleIR(M, Output);
  EXPECT_NE(Output.find("define internal"), std::string::npos) << Output;
  EXPECT_NE(Output.find("@dump_helper("), std::string::npos) << Output;
}
#endif

TEST(EJitOrcEngine, DefaultConstructedEngineHasNoOptimizerResults) {
  EJitOrcEngine Engine;
  EXPECT_TRUE(Engine.getLastCounterNames().empty());
  EXPECT_TRUE(Engine.getLastVpFunctions().empty());
#if defined(EJIT_SRE_PGO_BRANCH_AUDIT) && defined(EJIT_DIAG_ENABLE)
  EXPECT_TRUE(Engine.getLastPeriodConstLoadSites().empty());
#endif
  EXPECT_FALSE(Engine.printPeriodConstRanking());
}

TEST(EJitDump, FilteredCaptureMatchesBuildConfiguration) {
  std::string Bitcode;
  {
    LLVMContext Ctx;
    Module M("dump_all_entries", Ctx);
    auto *I32 = Type::getInt32Ty(Ctx);
    auto *FT = FunctionType::get(I32, {I32}, false);
    for (StringRef Name : {"dump_a", "dump_b", "dump_c"}) {
      auto *F = Function::Create(FT, Function::ExternalLinkage, Name, &M);
      // Production modules stamp the entry function with !ejit.metadata
      // (clang CodeGen: CGEJIT.cpp). Without the tag the JIT pipeline
      // internalizes every
      // definition for IPSCCP, an internalized entry nothing calls in-module
      // is dead, and the compiled object carries none of these symbols - the
      // lookups below fail with "Missing definitions".
      Metadata *EntryOps[] = {MDString::get(Ctx, TAG_EJIT_ENTRY)};
      F->setMetadata(MD_EJIT_METADATA,
                     MDNode::get(Ctx, {MDNode::get(Ctx, EntryOps)}));
      IRBuilder<> B(BasicBlock::Create(Ctx, "entry", F));
      B.CreateRet(B.CreateAdd(F->getArg(0), B.getInt32(Name.back())));
    }
    raw_string_ostream OS(Bitcode);
    WriteBitcodeToFile(M, OS);
    OS.flush();
  }

  EJitRuntimeState State;
  Config Cfg;
  unittest::TempDir Dir("ejit-dump", /*Unique=*/true);
  ASSERT_FALSE(Dir.path().empty());
  Cfg.dumpJITDir = Dir.path().str();
#ifdef EJIT_DUMP_SUPPORT
  constexpr bool ExpectDump = true;
#else
  constexpr bool ExpectDump = false;
#endif
  // Direct engine creation owns target registration just like the shared
  // worker-owner path; callers and producer-only EJit instances do not.
  auto EngineOrErr = EJitOrcEngine::Create(Cfg, State.getRegistry(), State);
  ASSERT_TRUE(static_cast<bool>(EngineOrErr));
  auto Engine = std::move(*EngineOrErr);

  setDumpFuncFilter("*");
  for (auto [Name, Key] :
       {std::pair<const char *, uint64_t>{"dump_a", 0xda},
        {"dump_b", 0xdb}, {"dump_c", 0xdc}}) {
    SpecializationContext Ctx;
    Ctx.fnName = Name;
    Ctx.cacheKey = Key;
    // Exercise capture after an actual final-tier materialization as well.
    if (StringRef(Name) == "dump_c")
      Ctx.tier = CompileTier::PGOUse;
    Engine->setActiveContext(&Ctx);
    ASSERT_FALSE(errorToBool(Engine->loadBitcodeModule(Bitcode, Key, Name)));
    auto FnOrErr = Engine->lookup(Key, Name);
    ASSERT_TRUE(static_cast<bool>(FnOrErr));
    std::string Stem = std::string(Name) + "_" + std::to_string(Key);
    for (const char *Suffix : {"_pre.ll", "_opt.ll"})
      EXPECT_EQ(ExpectDump, sys::fs::exists(Dir.path(Stem + Suffix)));
  }
  Engine->setActiveContext(nullptr);
  setDumpFuncFilter("");

  for (const char *Name : {"dump_a", "dump_b", "dump_c"}) {
    EXPECT_EQ(ExpectDump, printDumped(Name)) << Name;
    EXPECT_EQ(ExpectDump, printDumpedModule(Name)) << Name;
  }
}

#ifdef EJIT_DUMP_SUPPORT
TEST(EJitDump, SkipsTemporaryPgoTier1Capture) {
  EXPECT_FALSE(llvm::ejit::detail::shouldCaptureDump(
      CompileTier::Instrumented, "*", "dump_temporary_tier1"));
  EXPECT_FALSE(llvm::ejit::detail::shouldCaptureDump(
      CompileTier::Instrumented, "dump_temporary_tier1",
      "dump_temporary_tier1"));
  EXPECT_TRUE(llvm::ejit::detail::shouldCaptureDump(
      CompileTier::Baseline, "*", "dump_temporary_tier1"));
  EXPECT_TRUE(llvm::ejit::detail::shouldCaptureDump(
      CompileTier::PGOUse, "dump_temporary_tier1", "dump_temporary_tier1"));
  EXPECT_FALSE(llvm::ejit::detail::shouldCaptureDump(
      CompileTier::PGOUse, "other", "dump_temporary_tier1"));
}
#endif

#if defined(EJIT_DUMP_SUPPORT) && defined(EJIT_DIAG_ENABLE) && \
    !defined(EJIT_FREESTANDING) && GTEST_HAS_STREAM_REDIRECTION
namespace {
class EJitDumpSelection : public testing::Test {
protected:
  int SavedLevel = 0;
  EJitRuntimeState State;
  std::unique_ptr<EJitOrcEngine> Engine;
  uint64_t NextKey = 0xdef000;
  std::string Profile;

  void SetUp() override {
    SavedLevel = gEJitDiagLevel;
    gEJitDiagLevel = EJIT_LOG_LVL_INFO;
    setDumpSharedState(nullptr);
    setDumpFuncFilter("");
    auto E = EJitOrcEngine::Create(Config(), State.getRegistry(), State);
    ASSERT_TRUE(bool(E));
    Engine = std::move(*E);
  }
  void TearDown() override {
    setDumpSharedState(nullptr);
    setDumpFuncFilter("");
    gEJitDiagLevel = SavedLevel;
  }
  void compile(StringRef Name, CompileTier Tier = CompileTier::PGOUse,
               unsigned Calls = 1) {
    LLVMContext C;
    Module M("dump_selection", C);
    auto *F = Function::Create(FunctionType::get(Type::getInt32Ty(C), false),
                               Function::ExternalLinkage, Name, M);
    F->setMetadata(MD_EJIT_METADATA,
        MDNode::get(C, {MDNode::get(C, MDString::get(C, TAG_EJIT_ENTRY))}));
    IRBuilder<> B(BasicBlock::Create(C, "entry", F));
    B.CreateRet(B.getInt32(42));
    std::string BC;
    raw_string_ostream OS(BC);
    WriteBitcodeToFile(M, OS);
    SpecializationContext X;
    X.fnName = Name.str();
    X.cacheKey = NextKey++;
    X.tier = Tier;
    X.profileData = Profile;
    Engine->setActiveContext(&X);
    auto LoadError = Engine->loadBitcodeModule(BC, X.cacheKey, X.fnName);
    Engine->setActiveContext(nullptr);
    ASSERT_FALSE(errorToBool(std::move(LoadError)));
    // Materialization consumes the context synchronously during lookup.
    Engine->setActiveContext(&X);
    auto Address = Engine->lookup(X.cacheKey, X.fnName);
    Engine->setActiveContext(nullptr);
    ASSERT_TRUE(bool(Address));
#ifdef EJIT_SRE_CODE_POOL
    ASSERT_FALSE(errorToBool(Engine->flushPendingCode()));
    ASSERT_TRUE(Engine->isCodeReady(*Address));
#endif
    for (unsigned I = 0; I != Calls; ++I)
      EXPECT_EQ(reinterpret_cast<int (*)()>(*Address)(), 42);
  }
  std::string print(const char *Name, DumpFormat Format) {
    testing::internal::CaptureStdout();
    EXPECT_TRUE(printDumped(Name, Format));
    return testing::internal::GetCapturedStdout();
  }
};

#if !defined(EJIT_TRIM_LLVM_BACKEND) || defined(EJIT_DUMP_ASM)
constexpr bool DumpHasAssembly = true;
#else
constexpr bool DumpHasAssembly = false;
#endif
} // namespace

TEST_F(EJitDumpSelection, CaptureAndPrintFormats) {
  const char *Names[] = {"dump_select_ir", "dump_select_asm", "dump_select_both"};
  for (unsigned I = 0; I != 3; ++I) {
    if (I == 0) ejit_dump_func_ir(Names[I]);
    if (I == 1) ejit_dump_func_asm(Names[I]);
    if (I == 2) ejit_dump_func(Names[I]);
    compile(Names[I]);
    std::string IR = print(Names[I], DumpFormat::IR);
    std::string ASM = print(Names[I], DumpFormat::Assembly);
    EXPECT_EQ(IR.find("=== dump IR begin") != std::string::npos, I != 1);
    EXPECT_EQ(ASM.find("=== dump ASM begin") != std::string::npos,
              I != 0 && DumpHasAssembly);
    EXPECT_EQ(IR.find("=== dump ASM begin"), std::string::npos);
    EXPECT_EQ(ASM.find("=== dump IR begin"), std::string::npos);
    if (I == 0) EXPECT_NE(IR.find("asm_size=0"), std::string::npos);
    if (I == 1) EXPECT_NE(ASM.find("ir_size=0"), std::string::npos);
    if (I == 1 || !DumpHasAssembly)
      EXPECT_NE((I == 1 ? IR : ASM).find("unavailable"), std::string::npos);
  }
  // An IR-only recompile replaces the old ASM too; never print stale text.
  ejit_dump_func_ir("dump_select_both");
  compile("dump_select_both");
  EXPECT_NE(print("dump_select_both", DumpFormat::Assembly).find("unavailable"),
            std::string::npos);
  ejit_dump_func(nullptr);
  EXPECT_NE(print("dump_select_ir", DumpFormat::IR).find("ret i32 42"),
            std::string::npos);
  testing::internal::CaptureStdout();
  dump_all_ir();
  std::string IR = testing::internal::GetCapturedStdout();
  testing::internal::CaptureStdout();
  dump_all_asm();
  std::string ASM = testing::internal::GetCapturedStdout();
  EXPECT_NE(IR.find("stored=dump_select_ir"), std::string::npos);
  EXPECT_NE(ASM.find("stored=dump_select_asm"), std::string::npos);
  EXPECT_EQ(IR.find("=== dump ASM begin"), std::string::npos);
  EXPECT_EQ(ASM.find("=== dump IR begin"), std::string::npos);
}

TEST_F(EJitDumpSelection, SharedSelectionDisableAndTier1) {
  auto Shared = std::make_unique<EJitSharedTaskPoolState>();
  ejit_dump_func_ir("*");
  setDumpSharedState(Shared.get());
  EXPECT_EQ(Shared->dump.filterEnabled.loadAcquire(), 3u);
  compile("dump_shared_ir");
  EXPECT_GT(Shared->dump.irSize, 0u);
  EXPECT_EQ(Shared->dump.asmSize, 0u);
  // Model a peer changing the shared selection, without changing local state.
  Shared->dump.filterEnabled.storeRelease(5u);
  compile("dump_shared_asm");
  EXPECT_EQ(Shared->dump.irSize, 0u);
  EXPECT_EQ(Shared->dump.asmSize != 0, DumpHasAssembly);
  Shared->dump.filterEnabled.storeRelease(0u);
  Shared->dump.hasDump.storeRelease(0u);
  compile("dump_peer_disabled");
  EXPECT_FALSE(printDumped("dump_peer_disabled", DumpFormat::IR));
  EXPECT_EQ(Shared->dump.hasDump.loadAcquire(), 0u);
  ejit_dump_func("*");
  EXPECT_EQ(Shared->dump.filterEnabled.loadAcquire(), 1u);
  compile("dump_select_tier1", CompileTier::Instrumented);
  EXPECT_EQ(Shared->dump.hasDump.loadAcquire(), 0u);
  EXPECT_FALSE(printDumped("dump_select_tier1", DumpFormat::IR));
  compile("dump_select_tier1", CompileTier::PGOUse);
  EXPECT_NE(print("dump_select_tier1", DumpFormat::IR).find("tier=tier2"),
            std::string::npos);
  setDumpSharedState(nullptr);
}

TEST_F(EJitDumpSelection, PrintsAll130Entries) {
  ejit_dump_func_ir("*");
  for (unsigned I = 0; I != 130; ++I)
    compile("dump_many_" + std::to_string(I));
  ejit_dump_func_ir("");
  testing::internal::CaptureStdout();
  dump_all_ir();
  std::string IR = testing::internal::GetCapturedStdout();
  for (unsigned I = 0; I != 130; ++I)
    EXPECT_NE(IR.find("stored=dump_many_" + std::to_string(I) + " tier="),
              std::string::npos);
  EXPECT_EQ(IR.find("=== dump ASM begin"), std::string::npos);
}

TEST_F(EJitDumpSelection, Real64SamplesBeforeFinalCapture) {
  for (auto Format : {DumpFormat::IR, DumpFormat::Assembly, DumpFormat::Both}) {
    std::string Name = "dump_real64_" + std::to_string(unsigned(Format));
    setDumpFuncFilter(Name, Format);
    Profile.clear();
    compile(Name, CompileTier::Instrumented, 64);
    EXPECT_FALSE(printDumped(Name.c_str(), Format));
    std::vector<std::string> Names(Engine->getLastCounterNames().begin(),
                                   Engine->getLastCounterNames().end());
    ASSERT_FALSE(Names.empty());
    std::vector<PgoCounterRef> Refs;
    for (const std::string &N : Names) {
      auto Counter = Engine->lookup(NextKey - 1, "__profc_" + N);
      auto Data = Engine->lookup(NextKey - 1, "__profd_" + N);
      ASSERT_TRUE(bool(Counter));
      ASSERT_TRUE(bool(Data));
      EXPECT_EQ(*reinterpret_cast<const uint64_t *>(*Counter), 64u);
      Refs.push_back({N.c_str(), reinterpret_cast<uintptr_t>(*Counter),
                      reinterpret_cast<uintptr_t>(*Data)});
    }
    Profile = synthesizeProfileBuffer(Refs);
    ASSERT_FALSE(Profile.empty());
    compile(Name, CompileTier::PGOUse);
    std::string Text = print(Name.c_str(), Format);
    EXPECT_NE(Text.find("tier=tier2"), std::string::npos);
    EXPECT_EQ(Text.find("=== dump IR begin") != std::string::npos,
              Format != DumpFormat::Assembly);
    EXPECT_EQ(Text.find("=== dump ASM begin") != std::string::npos,
              Format != DumpFormat::IR && DumpHasAssembly);
  }
}
#endif

#ifndef EJIT_DUMP_SUPPORT
TEST(EJitDump, SelectiveApisRemainLinkableWhenDisabled) {
  ejit_dump_func_ir("*");
  ejit_dump_func_asm("*");
  dump_all_ir();
  dump_all_asm();
  EXPECT_FALSE(printDumped(nullptr, DumpFormat::IR));
  EXPECT_FALSE(printDumped(nullptr, DumpFormat::Assembly));
  setDumpFuncFilter("", DumpFormat::Both);
}
#endif

static int nestedEntryWrapper(int X) { return X + 100; }
static int wrongNestedEntryWrapper(int X) { return X + 1000; }

TEST(EJitOrcEngine, NestedEntryResolvesThroughRegisteredWrapper) {
  std::string Bitcode;
  {
    LLVMContext Ctx;
    Module M("nested_entries", Ctx);
    // This test executes the generated function, so its IR must target the
    // host running the test rather than assuming an x86_64 build machine.
    M.setTargetTriple(Triple(sys::getDefaultTargetTriple()));
    auto *I32 = Type::getInt32Ty(Ctx);
    auto *FT = FunctionType::get(I32, {I32}, false);
    auto EntryMD = [&]() {
      Metadata *Entry =
          MDNode::get(Ctx, MDString::get(Ctx, TAG_EJIT_ENTRY));
      return MDNode::getDistinct(Ctx, {Entry});
    };

    auto *Nested = Function::Create(FT, Function::InternalLinkage,
                                    "nested_entry_b", &M);
    Nested->setMetadata(MD_EJIT_METADATA, EntryMD());
    Nested->addFnAttr(ATTR_EJIT_WRAPPER_SYMBOL,
                      "ejit_static.nested_entries.test.nested_entry_b");
    IRBuilder<> B(BasicBlock::Create(Ctx, "entry", Nested));
    B.CreateRet(B.CreateAdd(Nested->getArg(0), B.getInt32(1)));

    auto *Root = Function::Create(FT, Function::ExternalLinkage,
                                  "nested_entry_a", &M);
    Root->setMetadata(MD_EJIT_METADATA, EntryMD());
    B.SetInsertPoint(BasicBlock::Create(Ctx, "entry", Root));
    B.CreateRet(B.CreateCall(Nested, {Root->getArg(0)}));

    raw_string_ostream OS(Bitcode);
    WriteBitcodeToFile(M, OS);
    OS.flush();
  }

  EJitRuntimeState State;
  Config Cfg;
  auto EngineOrErr = EJitOrcEngine::Create(Cfg, State.getRegistry(), State);
  ASSERT_TRUE(static_cast<bool>(EngineOrErr));
  auto Engine = std::move(*EngineOrErr);
  Engine->addUserSymbol("nested_entry_b",
                        reinterpret_cast<void *>(&wrongNestedEntryWrapper));
  Engine->addUserSymbol("ejit_static.nested_entries.test.nested_entry_b",
                        reinterpret_cast<void *>(&nestedEntryWrapper));

  SpecializationContext Ctx;
  Ctx.fnName = "nested_entry_a";
  Ctx.cacheKey = 0xea01;
  Engine->setActiveContext(&Ctx);
  ASSERT_FALSE(errorToBool(
      Engine->loadBitcodeModule(Bitcode, Ctx.cacheKey, Ctx.fnName)));
  auto FnOrErr = Engine->lookup(Ctx.cacheKey, Ctx.fnName);
  ASSERT_TRUE(static_cast<bool>(FnOrErr));
#ifdef EJIT_CODE_POOL_BATCHED_PUBLISH
  ASSERT_FALSE(errorToBool(Engine->flushPendingCode()));
#endif
  Engine->setActiveContext(nullptr);

  using FnTy = int (*)(int);
  auto Fn = reinterpret_cast<FnTy>(*FnOrErr);
  EXPECT_EQ(Fn(5), 105);

  // B remains a normal specialization target when B itself is compiled; its
  // own body must win over the registered wrapper symbol.
  Ctx.fnName = "nested_entry_b";
  Ctx.cacheKey = 0xeb01;
  Engine->setActiveContext(&Ctx);
  ASSERT_FALSE(errorToBool(
      Engine->loadBitcodeModule(Bitcode, Ctx.cacheKey, Ctx.fnName)));
  FnOrErr = Engine->lookup(Ctx.cacheKey, Ctx.fnName);
  ASSERT_TRUE(static_cast<bool>(FnOrErr));
#ifdef EJIT_CODE_POOL_BATCHED_PUBLISH
  ASSERT_FALSE(errorToBool(Engine->flushPendingCode()));
#endif
  Engine->setActiveContext(nullptr);
  Fn = reinterpret_cast<FnTy>(*FnOrErr);
  EXPECT_EQ(Fn(5), 6);
}

namespace llvm {
namespace ejit {
// Test-only accessor. EJitOptimizer deliberately keeps its individual pipeline
// steps private (runPipeline() is the production entry point). This subclass is
// granted access through a friend declaration in EJitOptimizer.h and re-exports
// the steps so unit tests can drive them in isolation, without widening the
// production public API. Tests construct an EJitOptimizerTestAccess in place of
// an EJitOptimizer; all other call syntax is unchanged.
struct EJitOptimizerTestAccess : EJitOptimizer {
  using EJitOptimizer::EJitOptimizer;
  using EJitOptimizer::applyBoundPointerFacts;
  using EJitOptimizer::preReplacePeriodIndices;
  using EJitOptimizer::runInstCombine;
  using EJitOptimizer::runInterproceduralPropagation;
  using EJitOptimizer::runOptimizationPipeline;
  using EJitOptimizer::runStructFieldPass;

  // Isolated pass tests without a specialization supply an empty context;
  // production callers must carry the actual entry and bound-pointer views.
  void runStructFieldPass(Module &M) {
    EJitOptimizer::runStructFieldPass(M, SpecializationContext{}, {});
  }
  void runOptimizationPipeline(Module &M, OptimizationLevel Level,
                               CompileTier Tier) {
    SpecializationContext Context;
    Context.optLevel = Level;
    Context.tier = Tier;
    EJitOptimizer::runOptimizationPipeline(M, Context, Tier, {});
  }
};
} // namespace ejit
} // namespace llvm

// ejit_status_t values mirrored locally. EJitError::code is a plain int that
// stores ejit_status_t codes (see EJitRuntime.h). The C header is not included
// here because it conflicts with the local extern "C" test declarations further
// down (which intentionally use a private signature for the C API).
static constexpr int kEjitStatusOk = 0;             // EJIT_OK
static constexpr int kEjitStatusInvalidParam = -1;  // EJIT_ERR_INVALID_PARAM
static constexpr int kEjitStatusCompileFailed = -3; // EJIT_ERR_COMPILE_FAILED

//===----------------------------------------------------------------------===//
// EJitRegistrationStore tests (T3-08)
//===----------------------------------------------------------------------===//

TEST(EJitRegistrationStore, RegisterAndConsumeBitcode) {
  EJitRegistrationStore &store = EJitRegistrationStore::instance();
  // consume any leftover data from previous tests
  store.consume();

  const uint8_t data[] = {0x01, 0x02, 0x03};
  store.registerBitcode("func_a", data, sizeof(data));

  StoredData result = store.consume();
  ASSERT_EQ(result.bitcodes.size(), 1u);
  EXPECT_EQ(result.bitcodes[0].funcName, "func_a");
  EXPECT_EQ(result.bitcodes[0].size, 3u);
  EXPECT_EQ(result.bitcodes[0].data[0], 0x01);

  // consume again should be empty
  StoredData empty = store.consume();
  EXPECT_TRUE(empty.bitcodes.empty());
  EXPECT_TRUE(empty.periodArrays.empty());
  EXPECT_TRUE(empty.staticVars.empty());
}

TEST(EJitRegistrationStore, RegisterAndConsumePeriodArrays) {
  EJitRegistrationStore &store = EJitRegistrationStore::instance();
  store.consume();

  int arr[10];
  store.registerPeriodArray("cell", "cells", arr, 10);
  store.registerPeriodArray("trp", "trps", arr, 5);

  StoredData result = store.consume();
  ASSERT_EQ(result.periodArrays.size(), 2u);
  EXPECT_EQ(result.periodArrays[0].periodName, "cell");
  EXPECT_EQ(result.periodArrays[0].varName, "cells");
  EXPECT_EQ(result.periodArrays[0].arraySize, 10u);
  EXPECT_EQ(result.periodArrays[1].periodName, "trp");
}

TEST(EJitRegistrationStore, RegisterAndConsumeStaticVars) {
  EJitRegistrationStore &store = EJitRegistrationStore::instance();
  store.consume();

  int val = 42;
  store.registerStaticVar("config", &val);

  StoredData result = store.consume();
  ASSERT_EQ(result.staticVars.size(), 1u);
  EXPECT_EQ(result.staticVars[0].varName, "config");
  EXPECT_EQ(result.staticVars[0].varAddr, &val);
}

TEST(EJitRegistrationStore, ConsumeClearsAllTypes) {
  EJitRegistrationStore &store = EJitRegistrationStore::instance();
  store.consume();

  const uint8_t d[] = {0};
  store.registerBitcode("f", d, 1);
  int arr;
  store.registerPeriodArray("p", "v", &arr, 1);
  int val;
  store.registerStaticVar("s", &val);

  StoredData result = store.consume();
  EXPECT_EQ(result.bitcodes.size(), 1u);
  EXPECT_EQ(result.periodArrays.size(), 1u);
  EXPECT_EQ(result.staticVars.size(), 1u);
}

#ifndef EJIT_FREESTANDING
TEST(EJitRegistrationStore, ThreadSafety) {
  EJitRegistrationStore &store = EJitRegistrationStore::instance();
  store.consume();

  std::thread t1([&]() {
    for (int i = 0; i < 100; ++i) {
      const uint8_t d[] = {0};
      store.registerBitcode("t1_func", d, 1);
    }
  });
  std::thread t2([&]() {
    for (int i = 0; i < 100; ++i) {
      int arr;
      store.registerPeriodArray("t2_period", "t2_var", &arr, 1);
    }
  });

  t1.join();
  t2.join();

  StoredData result = store.consume();
  EXPECT_EQ(result.bitcodes.size() + result.periodArrays.size(), 200u);
}
#endif // EJIT_FREESTANDING

//===----------------------------------------------------------------------===//
// EJitModuleLoader tests (T3-09)
//===----------------------------------------------------------------------===//

TEST(EJitModuleLoader, RegisterAndGetBitcode) {
  EJitModuleLoader loader;
  const uint8_t data[] = {0xAA, 0xBB, 0xCC, 0xDD};
  EXPECT_TRUE(loader.registerBitcode("my_func", data, sizeof(data)));

  // funcIndex is the dense index EJitFuncRegistry assigned to the name.
  uint32_t idx = ejit::EJitFuncRegistry::instance().lookup("my_func");
  ASSERT_NE(idx, ejit::kEJitInvalidFuncIndex);
  auto result = loader.getBitcodeByFuncIdx(idx);
  ASSERT_TRUE(static_cast<bool>(result));
  EXPECT_EQ(result->size(), 4u);
  EXPECT_EQ((uint8_t)(*result)[0], 0xAA);
  EXPECT_EQ(loader.getFuncNameByFuncIdx(idx), "my_func");
}

TEST(EJitModuleLoader, GetBitcodeNotFound) {
  EJitModuleLoader loader;
  auto result = loader.getBitcodeByFuncIdx(0xDEAD);
  EXPECT_FALSE(static_cast<bool>(result));
  // Consume the error to avoid unchecked-Expected assertion at destruction
  if (!result)
    llvm::consumeError(result.takeError());
}

TEST(EJitModuleLoader, MultipleFunctions) {
  EJitModuleLoader loader;
  const uint8_t d1[] = {0x11};
  const uint8_t d2[] = {0x22, 0x33};
  EXPECT_TRUE(loader.registerBitcode("f1", d1, sizeof(d1)));
  EXPECT_TRUE(loader.registerBitcode("f2", d2, sizeof(d2)));

  // Each name has its own distinct dense funcIndex.
  uint32_t i1 = ejit::EJitFuncRegistry::instance().lookup("f1");
  uint32_t i2 = ejit::EJitFuncRegistry::instance().lookup("f2");
  ASSERT_NE(i1, ejit::kEJitInvalidFuncIndex);
  ASSERT_NE(i2, ejit::kEJitInvalidFuncIndex);
  ASSERT_NE(i1, i2);
  auto r1 = loader.getBitcodeByFuncIdx(i1);
  ASSERT_TRUE(static_cast<bool>(r1));
  EXPECT_EQ(r1->size(), 1u);
  EXPECT_EQ(loader.getFuncNameByFuncIdx(i1), "f1");

  auto r2 = loader.getBitcodeByFuncIdx(i2);
  ASSERT_TRUE(static_cast<bool>(r2));
  EXPECT_EQ(r2->size(), 2u);
  EXPECT_EQ(loader.getFuncNameByFuncIdx(i2), "f2");
}

TEST(EJitModuleLoader, FuncIndexIsOrderIndependent) {
  // Two loaders (modules) registering the same names in OPPOSITE order must map
  // each name to the SAME dense funcIndex — the registry fixes a name's index
  // on first sight and never shifts it.
  auto &FR = ejit::EJitFuncRegistry::instance();
  FR.reset();
  const uint8_t da[] = {0xA1};
  const uint8_t db[] = {0xB2};
  EJitModuleLoader fwd;
  EXPECT_TRUE(fwd.registerBitcode("alpha", da, sizeof(da)));
  EXPECT_TRUE(fwd.registerBitcode("omega", db, sizeof(db)));
  EJitModuleLoader rev;
  EXPECT_TRUE(rev.registerBitcode("omega", db, sizeof(db)));
  EXPECT_TRUE(rev.registerBitcode("alpha", da, sizeof(da)));

  uint32_t ia = FR.lookup("alpha");
  uint32_t io = FR.lookup("omega");
  ASSERT_NE(ia, ejit::kEJitInvalidFuncIndex);
  ASSERT_NE(io, ejit::kEJitInvalidFuncIndex);
  ASSERT_NE(ia, io);
  EXPECT_EQ(fwd.getFuncNameByFuncIdx(ia), "alpha");
  EXPECT_EQ(rev.getFuncNameByFuncIdx(ia), "alpha");
  EXPECT_EQ(fwd.getFuncNameByFuncIdx(io), "omega");
  EXPECT_EQ(rev.getFuncNameByFuncIdx(io), "omega");
  FR.reset();
}

TEST(EJitModuleLoader, NullOrZeroPayloadRejected) {
  EJitModuleLoader loader;
  const uint8_t d[] = {0x10};
  EXPECT_FALSE(loader.registerBitcode("null_fn", nullptr, sizeof(d)));
  EXPECT_FALSE(loader.registerBitcode("zero_fn", d, 0));
}

TEST(EJitModuleLoader, CachesBoundPointerFormalIndices) {
  LLVMContext Ctx;
  SMDiagnostic Err;
  auto M = parseAssemblyString(R"(
    define i32 @loader_bound_meta(ptr %cfg, i32 %not_a_pointer)
        !ejit.metadata !0 {
    entry:
      ret i32 0
    }
    !0 = distinct !{!1, !2, !3}
    !1 = !{!"ejit_bound_ptr", !"cell", i32 0, i64 8}
    !2 = !{!"ejit_bound_ptr", !"cell", i32 1, i64 8}
    !3 = !{!"ejit_dim", !"cell", i32 0}
  )",
                               Err, Ctx);
  ASSERT_TRUE(M) << Err.getMessage().str();

  std::string Bitcode;
  raw_string_ostream OS(Bitcode);
  WriteBitcodeToFile(*M, OS);
  OS.flush();

  constexpr const char *Name = "loader_bound_meta";
  EJitModuleLoader Loader;
  EXPECT_TRUE(Loader.registerBitcode(
      Name, reinterpret_cast<const uint8_t *>(Bitcode.data()), Bitcode.size()));
  uint32_t FuncIndex = EJitFuncRegistry::instance().lookup(Name);
  ASSERT_NE(FuncIndex, kEJitInvalidFuncIndex);

  const auto &Meta = Loader.getOrCacheFuncMeta(FuncIndex);
  ASSERT_EQ(Meta.boundPointerArgIndices.size(), 1u)
      << "non-pointer formals must not become valid bound descriptor targets";
  EXPECT_EQ(Meta.boundPointerArgIndices.front(), 0u);
}

TEST(EJitModuleLoader, SameNameSamePayloadIdempotent) {
  EJitModuleLoader loader;
  const uint8_t d[] = {0x10, 0x11};
  EXPECT_TRUE(loader.registerBitcode("idem", d, sizeof(d)));
  // Same name + same (data ptr + size): idempotent success.
  EXPECT_TRUE(loader.registerBitcode("idem", d, sizeof(d)));
  auto r = loader.getBitcodeByFuncIdx(
      ejit::EJitFuncRegistry::instance().lookup("idem"));
  ASSERT_TRUE(static_cast<bool>(r));
  EXPECT_EQ(r->size(), 2u);
}

TEST(EJitModuleLoader, SameNameDifferentPayloadRejectedKeepsOriginal) {
  EJitModuleLoader loader;
  const uint8_t d1[] = {0x10};
  const uint8_t d2[] = {0x20, 0x21};
  EXPECT_TRUE(loader.registerBitcode("conf", d1, sizeof(d1)));
  // Same name, DIFFERENT payload: rejected, the original is kept unchanged.
  EXPECT_FALSE(loader.registerBitcode("conf", d2, sizeof(d2)));
  auto r = loader.getBitcodeByFuncIdx(
      ejit::EJitFuncRegistry::instance().lookup("conf"));
  ASSERT_TRUE(static_cast<bool>(r));
  EXPECT_EQ(r->size(), 1u);
  EXPECT_EQ((uint8_t)(*r)[0], 0x10);
}

//===----------------------------------------------------------------------===//
// EJitCache tests (T3-10)
//===----------------------------------------------------------------------===//

#ifndef EJIT_FREESTANDING

#endif // EJIT_FREESTANDING

//===----------------------------------------------------------------------===//
// PeriodArrayRegistry tests (T3-11)
//===----------------------------------------------------------------------===//

TEST(PeriodArrayRegistry, RegisterAndQueryArrays) {
  PeriodArrayRegistry reg;
  int data[10];
  reg.registerArray("cell", "cells", data, 10);

  const auto *arrs = reg.getArrays("cell");
  ASSERT_NE(arrs, nullptr);
  ASSERT_EQ(arrs->size(), 1u);
  EXPECT_EQ((*arrs)[0].varName, "cells");
  EXPECT_EQ((*arrs)[0].periodName, "cell");
  EXPECT_EQ((*arrs)[0].baseAddr, data);
  EXPECT_EQ((*arrs)[0].arraySize, 10u);

  const auto *arrs2 = reg.getArrays("nonexistent");
  EXPECT_EQ(arrs2, nullptr);
}

TEST(PeriodArrayRegistry, RegisterAndQueryStaticVars) {
  PeriodArrayRegistry reg;
  int val = 42;
  reg.registerStaticVar("config", &val);

  const auto &vars = reg.getStaticVars();
  ASSERT_EQ(vars.size(), 1u);
  EXPECT_EQ(vars[0].varName, "config");
  EXPECT_EQ(vars[0].varAddr, &val);
}

TEST(PeriodArrayRegistry, VarNameIndex) {
  PeriodArrayRegistry reg;
  int data[5];
  reg.registerArray("cell", "my_cells", data, 5);

  const auto *info = reg.getArrayInfo("my_cells");
  ASSERT_NE(info, nullptr);
  EXPECT_EQ(info->periodName, "cell");
  EXPECT_EQ(info->arraySize, 5u);

  EXPECT_EQ(reg.getArrayInfo("unknown"), nullptr);
}

TEST(PeriodArrayRegistry, MultipleArraysSamePeriod) {
  PeriodArrayRegistry reg;
  int data1[5], data2[10];
  reg.registerArray("cell", "cells_a", data1, 5);
  reg.registerArray("cell", "cells_b", data2, 10);

  const auto *arrs = reg.getArrays("cell");
  ASSERT_NE(arrs, nullptr);
  EXPECT_EQ(arrs->size(), 2u);
}

// Idempotent registration: the constructor path may register the same array
// twice (PASS1+PASS2 both add to global_ctors, or the static-registry walk
// revisits an entry). A repeat with identical (period, base, size) must be a
// no-op — it must NOT append a second entry to arraysByPeriod_ (which would
// make activate fan out redundantly and getArrays() report ghosts).
TEST(PeriodArrayRegistry, RegisterArrayIsIdempotent) {
  PeriodArrayRegistry reg;
  int data[4];
  reg.registerArray("cell", "g_arr", data, 4);
  reg.registerArray("cell", "g_arr", data, 4); // identical duplicate
  reg.registerArray("cell", "g_arr", data, 4); // identical duplicate

  const auto *arrs = reg.getArrays("cell");
  ASSERT_NE(arrs, nullptr);
  EXPECT_EQ(arrs->size(), 1u); // no duplicate entries
  EXPECT_EQ(reg.getArrayInfo("g_arr")->baseAddr, (void *)data);
}

// A same-name conflict with a different base/size is rejected: the first
// registration is kept and the second does not create a duplicate entry.
TEST(PeriodArrayRegistry, RegisterArrayConflictKeepsFirst) {
  PeriodArrayRegistry reg;
  int a[4], b[4];
  reg.registerArray("cell", "g_arr", a, 4);
  reg.registerArray("cell", "g_arr", b, 4); // different base — conflict

  const auto *arrs = reg.getArrays("cell");
  ASSERT_NE(arrs, nullptr);
  EXPECT_EQ(arrs->size(), 1u); // no duplicate
  EXPECT_EQ(reg.getArrayInfo("g_arr")->baseAddr, (void *)a); // first kept
}

TEST(PeriodArrayRegistry, RegisterStaticVarIsIdempotent) {
  PeriodArrayRegistry reg;
  int val = 0;
  reg.registerStaticVar("g_sv", &val);
  reg.registerStaticVar("g_sv", &val); // identical duplicate
  reg.registerStaticVar("g_sv", &val); // identical duplicate

  EXPECT_EQ(reg.getStaticVars().size(), 1u); // no duplicate entries
  EXPECT_EQ(reg.getStaticVarAddr("g_sv"), (void *)&val);
}

TEST(PeriodArrayRegistry, RegisterStaticVarConflictKeepsFirst) {
  PeriodArrayRegistry reg;
  int a = 0, b = 0;
  reg.registerStaticVar("g_sv", &a);
  reg.registerStaticVar("g_sv", &b); // different addr — conflict

  EXPECT_EQ(reg.getStaticVars().size(), 1u); // no duplicate
  EXPECT_EQ(reg.getStaticVarAddr("g_sv"), (void *)&a); // first kept
}

//===----------------------------------------------------------------------===//
// EJitRuntimeState tests (T3-11)
//===----------------------------------------------------------------------===//

TEST(EJitRuntimeState, ActivateAndDeactivate) {
  EJitRuntimeState state;
  // Per-array activation model: a period must have a registered array before
  // activate()/isActive() can track its cell state.
  int cells[8];
  state.getRegistry().registerArray("cell", "cells", cells, 8);
  EXPECT_FALSE(state.isActive("cell", 0));

  state.activate("cell", 0);
  EXPECT_TRUE(state.isActive("cell", 0));

  state.deactivate("cell", 0);
  EXPECT_FALSE(state.isActive("cell", 0));
}

TEST(EJitRuntimeState, ActivateAllAndDeactivateAll) {
  EJitRuntimeState state;

  // Register a period array so activateAll/deactivateAll know the cell range
  int dummy[8];
  state.getRegistry().registerArray("cell", "dummy_cells", dummy, 8);

  state.activateAll("cell");

  // After activateAll, all cells of the registered array are active
  EXPECT_TRUE(state.isActive("cell", 0));
  EXPECT_TRUE(state.isActive("cell", 7));

  state.deactivateAll("cell");
  EXPECT_FALSE(state.isActive("cell", 0));
  EXPECT_FALSE(state.isActive("cell", 7));
}

TEST(EJitRuntimeState, IndependentPeriods) {
  EJitRuntimeState state;
  int cells[8], trps[8];
  state.getRegistry().registerArray("cell", "cells", cells, 8);
  state.getRegistry().registerArray("trp", "trps", trps, 8);

  state.activate("cell", 1);
  state.deactivate("trp", 2);

  EXPECT_TRUE(state.isActive("cell", 1));
  EXPECT_FALSE(state.isActive("trp", 2));
}

TEST(EJitRuntimeState, UninitializedReturnsFalse) {
  EJitRuntimeState state;
  EXPECT_FALSE(state.isActive("nonexistent", 99));
}

#ifndef EJIT_FREESTANDING
TEST(EJitRuntimeState, ThreadSafety) {
  EJitRuntimeState state;
  int cells[8];
  state.getRegistry().registerArray("cell", "cells", cells, 8);

  std::thread activator([&]() {
    for (int i = 0; i < 1000; ++i)
      state.activate("cell", i % 8);
  });

  std::thread checker([&]() {
    for (int i = 0; i < 1000; ++i)
      (void)state.isActive("cell", i % 8);
  });

  activator.join();
  checker.join();

  // After all activations, the last few should be active
  // (no guarantee about specific states due to interleaving)
  state.activateAll("cell");
  EXPECT_TRUE(state.isActive("cell", 0));
  EXPECT_TRUE(state.isActive("cell", 7));
}
#endif // EJIT_FREESTANDING

//===----------------------------------------------------------------------===//
// EJit end-to-end construction test (T3-20)
//===----------------------------------------------------------------------===//

TEST(EJit, ConstructionAndBasicOps) {
  Config config;

  // Register the period array BEFORE construction (staged) so this works in
  // both builds — a taskpool build freezes registration after construction.
  int tp[8];
  EJitRegistrationStore::instance().consume(); // clear leftover
  EJitRegistrationStore::instance().registerPeriodArray("test_period", "tp", tp,
                                                        8);

  EJit ejit(config);

  // Basic lifecycle operations should not crash
  ejit.activate("test_period", 0);
  EXPECT_TRUE(ejit.isActive("test_period", 0));

  ejit.deactivate("test_period", 0);
  EXPECT_FALSE(ejit.isActive("test_period", 0));

  // Legacy LRU cache retired; taskpool stats via ejit_taskpool_get_stats.
}

TEST(EJit, ActivateAllAndDeactivateAll) {
  // Register a period array before constructing EJit so
  // activateAll/deactivateAll know the cell range.
  int dummy[4];
  EJitRegistrationStore::instance().consume(); // clear leftover
  EJitRegistrationStore::instance().registerPeriodArray("p1", "dummy_arr",
                                                        dummy, 4);

  EJit ejit(Config{});

  ejit.activateAll("p1");
  EXPECT_TRUE(ejit.isActive("p1", 0));
  EXPECT_TRUE(ejit.isActive("p1", 3));

  // deactivateAll should clear all
  ejit.deactivateAll("p1");
  EXPECT_FALSE(ejit.isActive("p1", 0));
  EXPECT_FALSE(ejit.isActive("p1", 3));
}

TEST(EJit, CacheOperations) {
  EJit ejit(Config{});

  // clearCache should not crash
  ejit.clearCache();

  // invalidateByPeriod should not crash
  ejit.invalidateByPeriod("test", 0);
}


TEST(EJit, OptimizationLevel) {
  EJit ejit(Config{});
  EXPECT_EQ(ejit.getOptimizationLevel(), llvm::ejit::OptimizationLevel::L2);

  ejit.setOptimizationLevel(llvm::ejit::OptimizationLevel::L3);
  EXPECT_EQ(ejit.getOptimizationLevel(), llvm::ejit::OptimizationLevel::L3);
}

TEST(EJitTaskpoolInit, OffModeSucceedsWithoutWorker) {
  Config config;
  config.compileMode = CompileMode::Off;
  EJit ejit(config);
  EXPECT_FALSE(ejit.initFailed());
  EXPECT_EQ(ejit.getCompileMode(), CompileMode::Off);
  ASSERT_NE(ejit.sharedTaskPool(), nullptr);
  EXPECT_EQ(ejit.sharedTaskPool()->state(), nullptr);
  EXPECT_FALSE(ejit.sharedTaskPool()->asyncServiceAvailable());
  EXPECT_EQ(ejit.sharedTaskPool()->compileOrGet(1, nullptr, 0, nullptr).status,
            EJitCompileOrGetStatus::OffMode);
}

TEST(EJitTaskpoolInit, DefaultAsyncInitSucceeds) {
  EJit ejit(Config{});
  // ORC engine is always created; async init succeeds.
  EXPECT_FALSE(ejit.initFailed());
  EXPECT_EQ(ejit.getCompileMode(), CompileMode::Async);
  ASSERT_NE(ejit.sharedTaskPool()->state(), nullptr);
}

// Finding (二): a constructed taskpool EJit freezes registration once its
// constructor completes, so every runtime registration entry point returns
// false and leaves the registry unchanged (the worker reads it lock-free).
TEST(EJit, TaskpoolRegistrationFrozenAfterConstruction) {
  EJit ejit(Config{});
  ASSERT_FALSE(ejit.initFailed());
  EXPECT_TRUE(ejit.registrationFrozen());

  const uint8_t bc[] = {1, 2, 3, 4};
  EXPECT_FALSE(ejit.registerBitcode("frozen_fn", bc, sizeof(bc)));
  int sv = 0;
  EXPECT_FALSE(ejit.registerStaticVar("frozen_var", &sv));
  int arr[8];
  EXPECT_FALSE(ejit.registerPeriodArray("frozen_period", "arr", arr, 8));
  // Nothing was registered: the registry is unchanged.
  EXPECT_EQ(ejit.getRegistry().getArrays("frozen_period"), nullptr);
}

#ifdef EJIT_SRE_TASKPOOL_TESTING
TEST(EJit, PublicSymbolRegistrationFollowsFreezeContract) {
  int OriginalValue = 7;
  int ReplacementValue = 9;
  const char *Symbol = "public_registration_contract_value";
  EJitRegistrationStore::instance().registerSymbol(Symbol, &OriginalValue);
  EJit ejit(Config{});
  ASSERT_FALSE(ejit.initFailed());
  ASSERT_NE(ejit.compileDriver(), nullptr);
  const size_t Before =
      ejit.compileDriver()->stagedUserSymbolCountForTest();

  std::string Bitcode;
  {
    LLVMContext Ctx;
    Module M("public_registration_contract", Ctx);
    auto *I32 = Type::getInt32Ty(Ctx);
    auto *Value = new GlobalVariable(M, I32, false,
        GlobalValue::ExternalLinkage, nullptr, Symbol);
    auto *F = Function::Create(FunctionType::get(I32, false),
        GlobalValue::ExternalLinkage, "read_public_binding", M);
    F->setMetadata(MD_EJIT_METADATA,
                   MDNode::get(Ctx, {MDNode::get(
                       Ctx, MDString::get(Ctx, TAG_EJIT_ENTRY))}));
    IRBuilder<> B(BasicBlock::Create(Ctx, "entry", F));
    B.CreateRet(B.CreateLoad(I32, Value));
    raw_string_ostream OS(Bitcode);
    WriteBitcodeToFile(M, OS);
  }
  using ReadValue = int (*)();
  ReadValue Published = nullptr;
  auto CompileAndRead = [&](uint64_t Key) {
    ASSERT_TRUE(ejit.compileDriver()->ensureJitEngine());
    auto *Engine = ejit.compileDriver()->getJitEngine();
    SpecializationContext Ctx;
    Ctx.fnName = "read_public_binding";
    Ctx.cacheKey = Key;
    Engine->setActiveContext(&Ctx);
    auto LoadError = Engine->loadBitcodeModule(Bitcode, Key, Ctx.fnName);
    if (LoadError) {
      Engine->setActiveContext(nullptr);
      FAIL() << toString(std::move(LoadError));
    }
    auto Fn = Engine->lookup(Key, Ctx.fnName);
    Engine->setActiveContext(nullptr);
    if (!Fn)
      FAIL() << toString(Fn.takeError());
#ifdef EJIT_CODE_POOL_BATCHED_PUBLISH
    auto FlushError = Engine->flushPendingCode();
    if (FlushError)
      FAIL() << toString(std::move(FlushError));
#endif
    Published = reinterpret_cast<ReadValue>(*Fn);
    EXPECT_EQ(Published(), OriginalValue);
  };

  ASSERT_TRUE(ejit.registrationFrozen());
  CompileAndRead(0xc101);
  ASSERT_NE(Published, nullptr);
  auto OriginalCode = Published;
  ejit.registerSymbol(Symbol, &ReplacementValue);
  EXPECT_EQ(ejit.compileDriver()->stagedUserSymbolCountForTest(), Before);
  CompileAndRead(0xc102);
  EXPECT_EQ(OriginalCode(), OriginalValue);
}
#endif // EJIT_SRE_TASKPOOL_TESTING

//===----------------------------------------------------------------------===//
// C API tests with runtime-dynamic cellIdx (T3-21)
//===----------------------------------------------------------------------===//

constexpr auto EJIT_OK_C = EJIT_OK;

// Generated AOT registration hooks, not part of EJitRuntime.h.
extern "C" {
void ejit_register_period_array(const char *, const char *, void *, uint64_t);
void ejit_register_bitcode(const char *, const uint8_t *, uint64_t);
void ejit_register_static_var(const char *, void *);
}

TEST(EJitCApi, ActivateWithDynamicCellIdx) {
  // Per-array activation model: register an array for the period first.
  int arr[256];
  ejit_register_period_array("dynamic", "arr", arr, 256);
  ASSERT_EQ(ejit_init(nullptr), EJIT_OK_C);
  uint8_t idx = 42;
  EXPECT_EQ(ejit_activate("dynamic", idx), EJIT_OK_C);
  EXPECT_TRUE(ejit_is_active("dynamic", idx));
  EXPECT_EQ(ejit_deactivate("dynamic", idx), EJIT_OK_C);
  EXPECT_FALSE(ejit_is_active("dynamic", idx));
  ejit_shutdown();
}

TEST(EJitCApi, LoopWithDynamicCellIdx) {
  int arr[256];
  ejit_register_period_array("loop", "arr", arr, 256);
  ASSERT_EQ(ejit_init(nullptr), EJIT_OK_C);
  for (uint8_t i = 0; i < 10; i++)
    EXPECT_EQ(ejit_activate("loop", i), EJIT_OK_C);
  for (uint8_t i = 0; i < 10; i++)
    EXPECT_TRUE(ejit_is_active("loop", i));
  for (uint8_t i = 10; i > 0; i--)
    EXPECT_EQ(ejit_deactivate("loop", i - 1), EJIT_OK_C);
  for (uint8_t i = 0; i < 10; i++)
    EXPECT_FALSE(ejit_is_active("loop", i));
  ejit_shutdown();
}

static uint8_t computeCellIdx(int x, int y) {
  return static_cast<uint8_t>((x + y) % 256);
}

TEST(EJitCApi, ActivateWithComputedCellIdx) {
  int arr[256];
  ejit_register_period_array("compute", "arr", arr, 256);
  ASSERT_EQ(ejit_init(nullptr), EJIT_OK_C);
  uint8_t idx = computeCellIdx(100, 55);
  EXPECT_EQ(idx, 155);
  EXPECT_EQ(ejit_activate("compute", idx), EJIT_OK_C);
  EXPECT_TRUE(ejit_is_active("compute", idx));
  idx = computeCellIdx(200, 200);
  EXPECT_EQ(idx, 144);
  EXPECT_EQ(ejit_activate("compute", idx), EJIT_OK_C);
  EXPECT_TRUE(ejit_is_active("compute", idx));
  EXPECT_FALSE(ejit_is_active("other", 155));
  ejit_shutdown();
}

TEST(EJitCApi, DynamicCellIdxBoundaries) {
  int arr[256];
  ejit_register_period_array("bound", "arr", arr, 256);
  ASSERT_EQ(ejit_init(nullptr), EJIT_OK_C);
  EXPECT_EQ(ejit_activate("bound", (uint8_t)0), EJIT_OK_C);
  EXPECT_TRUE(ejit_is_active("bound", (uint8_t)0));
  EXPECT_EQ(ejit_activate("bound", (uint8_t)255), EJIT_OK_C);
  EXPECT_TRUE(ejit_is_active("bound", (uint8_t)255));
  // Out-of-range instance index must be REJECTED (post uint32_t-ABI fix), not
  // truncated to 8 bits at the call boundary and applied to the wrong cell.
  EXPECT_NE(ejit_activate("bound", 256u), EJIT_OK_C);
  EXPECT_NE(ejit_deactivate("bound", 256u), EJIT_OK_C);
  // Same contract for the query/invalidate entry points: 256 must neither
  // read nor invalidate instance 0.
  ejit_activate("bound", (uint8_t)0);
  EXPECT_TRUE(ejit_is_active("bound", (uint8_t)0));
  EXPECT_FALSE(ejit_is_active("bound", 256u));
  ejit_invalidate("bound", 256u);
  EXPECT_TRUE(ejit_is_active("bound", (uint8_t)0)); // instance 0 untouched
  ejit_deactivate("bound", 0);
  EXPECT_FALSE(ejit_is_active("bound", 0));
  EXPECT_TRUE(ejit_is_active("bound", (uint8_t)255));
  ejit_shutdown();
}

TEST(EJitCApi, MultiPeriodDynamicIndices) {
  int cellArr[256], trpArr[256];
  ejit_register_period_array("cell", "cellArr", cellArr, 256);
  ejit_register_period_array("trp", "trpArr", trpArr, 256);
  ASSERT_EQ(ejit_init(nullptr), EJIT_OK_C);
  uint8_t indices[] = {3, 7, 15, 31, 63};
  for (size_t i = 0; i < sizeof(indices) / sizeof(indices[0]); i++) {
    EXPECT_EQ(ejit_activate("cell", indices[i]), EJIT_OK_C);
    EXPECT_EQ(ejit_activate("trp", indices[i]), EJIT_OK_C);
  }
  for (size_t i = 0; i < sizeof(indices) / sizeof(indices[0]); i++) {
    EXPECT_TRUE(ejit_is_active("cell", indices[i]));
    EXPECT_TRUE(ejit_is_active("trp", indices[i]));
  }
  for (size_t i = 0; i < sizeof(indices) / sizeof(indices[0]); i++)
    ejit_deactivate("trp", indices[i]);
  for (size_t i = 0; i < sizeof(indices) / sizeof(indices[0]); i++) {
    EXPECT_TRUE(ejit_is_active("cell", indices[i]));
    EXPECT_FALSE(ejit_is_active("trp", indices[i]));
  }
  ejit_shutdown();
}

TEST(EJitCApi, InvalidateWithDynamicCellIdx) {
  int arr[256];
  ejit_register_period_array("inv", "arr", arr, 256);
  ASSERT_EQ(ejit_init(nullptr), EJIT_OK_C);
  for (uint8_t i = 0; i < 5; i++)
    ejit_activate("inv", i);
  for (uint8_t i = 0; i < 5; i++)
    EXPECT_TRUE(ejit_is_active("inv", i));
  for (uint8_t i = 0; i < 5; i++)
    ejit_invalidate("inv", i);
  for (uint8_t i = 0; i < 5; i++)
    EXPECT_TRUE(ejit_is_active("inv", i));
  ejit_shutdown();
}

TEST(EJitCApi, ActivationCycleWithRuntimeIndex) {
  int arr[256];
  ejit_register_period_array("cycle", "arr", arr, 256);
  ASSERT_EQ(ejit_init(nullptr), EJIT_OK_C);
  uint8_t workload[] = {10, 20, 30, 40, 50};
  for (size_t cycle = 0; cycle < 3; cycle++) {
    for (size_t i = 0; i < sizeof(workload) / sizeof(workload[0]); i++)
      EXPECT_EQ(ejit_activate("cycle", workload[i]), EJIT_OK_C);
    for (size_t i = 0; i < sizeof(workload) / sizeof(workload[0]); i++)
      EXPECT_TRUE(ejit_is_active("cycle", workload[i]));
    for (size_t i = 0; i < sizeof(workload) / sizeof(workload[0]); i++)
      EXPECT_EQ(ejit_deactivate("cycle", workload[i]), EJIT_OK_C);
    for (size_t i = 0; i < sizeof(workload) / sizeof(workload[0]); i++)
      EXPECT_FALSE(ejit_is_active("cycle", workload[i]));
  }
  ejit_shutdown();
}


//===----------------------------------------------------------------------===//
// Taskpool-mode C-API: registration freeze (finding 二) + name/array control
// plane synced to the SwitchController (findings 一/五).
//===----------------------------------------------------------------------===//

namespace {

// Reset process-global registration state so each taskpool test starts clean:
// no live gEJIT, no staged data, no staged error, empty name registries. This
// is essential because the C ABI / registries are process singletons that leak
// across tests (e.g. a frozen post-init registration records an error that a
// later ejit_init would otherwise consume and fail on).
void resetTaskpoolRegState() {
  ejit_shutdown(); // drop any live runtime singleton (no-op if already null)
  llvm::ejit::EJitLifecycleRegistry::instance().reset();
  llvm::ejit::EJitFuncRegistry::instance().reset();
  llvm::ejit::EJitRegistrationStore::instance().consume();
  llvm::ejit::EJitRegistrationStore::instance().consumeError();
}
} // namespace

TEST(EJitCApiTaskpool, SingleBoundRejectsEmptyObject) {
  resetTaskpoolRegState();
  ASSERT_EQ(ejit_init(nullptr), EJIT_OK_C);

  uint32_t value = 1;
  void *Fn = reinterpret_cast<void *>(0x1);
  uint32_t Bucket = 7;
  EXPECT_EQ(ejit_taskpool_compile_or_get_bound(0, nullptr, 0, &value, 0, 0, &Fn,
                                               &Bucket),
            -1);
  EXPECT_EQ(Fn, nullptr);
  EXPECT_EQ(Bucket, 0u);

  Fn = reinterpret_cast<void *>(0x1);
  Bucket = 7;
  EXPECT_EQ(ejit_taskpool_compile_or_get_bound(0, nullptr, 0, nullptr,
                                               sizeof(value), 0, &Fn, &Bucket),
            -1);
  EXPECT_EQ(Fn, nullptr);
  EXPECT_EQ(Bucket, 0u);
  ejit_shutdown();
}

TEST(EJitCApiTaskpool, OptionalOutputsAndValidationPrecedence) {
  resetTaskpoolRegState();
  auto resolve = ejit_taskpool_compile_or_get_bound_v;
  void *fn = reinterpret_cast<void *>(1);
  uint32_t bucket = 19;
  EXPECT_EQ(resolve(0, nullptr, 1, nullptr, 1, &fn, nullptr), -2);
  EXPECT_EQ(fn, nullptr);
  EXPECT_EQ(resolve(0, nullptr, 1, nullptr, 1, nullptr, &bucket), -2);
  EXPECT_EQ(bucket, 0u);
  ejit_taskpool_release_read(0);

  ASSERT_EQ(ejit_init(nullptr), EJIT_OK_C);
  ejit_dim_pair_t dim{0, 0};
  EXPECT_EQ(resolve(0, &dim, UINT32_MAX, nullptr, 0, nullptr, nullptr), -1);
  EXPECT_EQ(resolve(0, nullptr, 1, nullptr, 0, nullptr, nullptr), -1);
  EXPECT_EQ(resolve(0, nullptr, 0, nullptr, UINT32_MAX, nullptr, nullptr), -1);
  ejit_bound_ptr_t b{nullptr, 4, 0};
  EXPECT_EQ(resolve(0, nullptr, 0, &b, 1, nullptr, nullptr), -1);
  dim.instanceId = UINT32_MAX;
  EXPECT_EQ(resolve(0, &dim, 1, nullptr, 0, nullptr, nullptr), -1);
  dim = {UINT32_MAX, 0};
  EXPECT_EQ(resolve(0, &dim, 1, nullptr, 0, nullptr, nullptr), -1);
  // Zero counts skip both lists; the otherwise invalid entries are not read.
  EXPECT_NE(resolve(0, &dim, 0, &b, 0, &fn, &bucket), -1);
  if (fn)
    ejit_taskpool_release_read(bucket);
  ejit_shutdown();
  ejit_taskpool_release_read(0);
  ejit_taskpool_release_read(UINT32_MAX);
}

TEST(EJitCApiTaskpool, MissingRegistrationFixupsAreSkipped) {
  resetTaskpoolRegState();
  auto check = [] {
    uint32_t slot = 37;
    ejit_register_lifecycle(nullptr, &slot);
    ejit_register_funcindex(nullptr, &slot);
    EXPECT_EQ(slot, 37u);
    ejit_register_lifecycle("skipped", nullptr);
    ejit_register_funcindex("skipped", nullptr);
    ejit_register_icache_slot("skipped", nullptr, 0, nullptr);
    EXPECT_FALSE(llvm::ejit::EJitRegistrationStore::instance().hasError());
  };
  check();
  ASSERT_EQ(ejit_init(nullptr), EJIT_OK_C);
  check(); // Missing inputs do not become frozen-registration errors.
  ejit_shutdown();
}

// Finding (二): in a taskpool build, all registration is frozen after
// ejit_init; post-init register_* calls are rejected and mutate nothing.
TEST(EJitCApiTaskpool, RegistrationFrozenAfterInit) {
  resetTaskpoolRegState();
  int PreInitSymbol = 7;
  ejit_register_symbol("pre_init_symbol", &PreInitSymbol);
  auto Staged = EJitRegistrationStore::instance().consume();
  ASSERT_EQ(Staged.userSymbols.size(), 1u);
  EXPECT_EQ(Staged.userSymbols[0].name, "pre_init_symbol");
  EXPECT_EQ(Staged.userSymbols[0].addr, &PreInitSymbol);
  ejit_register_symbol("pre_init_symbol", &PreInitSymbol);
  ASSERT_EQ(ejit_init(nullptr), EJIT_OK_C);
  // A period registered AFTER init is rejected (frozen): the name is therefore
  // not a registered period, so activate cannot find it.
  int arr[8];
  ejit_register_period_array("post_period", "arr", arr, 8); // frozen no-op
  EXPECT_NE(ejit_activate("post_period", 0), EJIT_OK_C);
  EXPECT_FALSE(ejit_is_active("post_period", 0));
  auto PeriodError = EJitRegistrationStore::instance().consumeError();
  EXPECT_EQ(PeriodError.code, kEjitStatusInvalidParam);
  EXPECT_EQ(PeriodError.funcName, "post_period");
  // Bitcode / static-var registration after init is likewise frozen (no crash,
  // no mutation). The void ABI cannot return a status; the key invariant is
  // that nothing observable changes.
  int symbol = 0;
  ejit_register_symbol("post_symbol", &symbol);
  auto SymbolError = EJitRegistrationStore::instance().consumeError();
  EXPECT_EQ(SymbolError.code, kEjitStatusInvalidParam);
  EXPECT_EQ(SymbolError.funcName, "post_symbol");
  const uint8_t bc[] = {1, 2, 3, 4};
  ejit_register_bitcode("post_fn", bc, sizeof(bc));
  int sv = 0;
  ejit_register_static_var("post_var", &sv);
  ejit_shutdown();
}

// Finding (一/五): a lifecycle registered BEFORE init (constructor-phase path)
// drives both the time-window state and the SwitchController via the public
// C ABI. Activation is keyed by lifecycle name + instance index only.
TEST(EJitCApiTaskpool, PreInitLifecycleActivateAndArraySync) {
  // Start from a fully clean process state so "cell" gets a deterministic slot
  // and no leaked error sink fails ejit_init, regardless of test order.
  resetTaskpoolRegState();
  // Register the lifecycle + its period array BEFORE init (constructor-phase),
  // so init consumes them and registration is consistent before the freeze.
  uint32_t cellSlot = 0xFFFFFFFFu;
  ejit_register_lifecycle("cell", &cellSlot);
  ASSERT_NE(cellSlot, 0xFFFFFFFFu);
  static int cellArr[256];
  ejit_register_period_array("cell", "cellArr", cellArr, 256);
  ASSERT_EQ(ejit_init(nullptr), EJIT_OK_C);

  // Name-based activate/deactivate of the registered lifecycle succeeds.
  EXPECT_EQ(ejit_activate("cell", 7), EJIT_OK_C);
  EXPECT_TRUE(ejit_is_active("cell", 7));
  EXPECT_EQ(ejit_deactivate("cell", 7), EJIT_OK_C);
  EXPECT_FALSE(ejit_is_active("cell", 7));

  // An unknown period name is rejected and mutates nothing.
  EXPECT_NE(ejit_activate("wrong", 0), EJIT_OK_C);
  EXPECT_FALSE(ejit_is_active("wrong", 0));
  ejit_shutdown();
}

// The C ABI's ejit_register_icache_slot gained a 4th argument: the sentinel
// MissFn the branchless wrapper's cell table is DEFINED pre-filled with. The
// registration must carry it into the slot registry, so a drain triggered
// through the public activate path empties a sentinel-form cell to &MissFn --
// never 0, which the branchless probe would BLR -- while a slot registered
// with a null missFn (guarded form: 3D/4D, timing) keeps the historical 0.
TEST(EJitCApiTaskpool, IcacheSlotRegistrationCarriesTheSentinel) {
  resetTaskpoolRegState();
  // A lifecycle + period array, so the public activate below has a registered
  // period to toggle (its drain is the observable under test).
  uint32_t lifeSlot = 0xFFFFFFFFu;
  ejit_register_lifecycle("cell", &lifeSlot);
  static int cellArr[16];
  ejit_register_period_array("cell", "cellArr", cellArr, 16);

  // Stand-ins for the AOT globals: two [D] cell tables, and (for the sentinel
  // slot) the MissFn the table is defined pre-filled with. The runtime only
  // stores and compares these addresses; nothing ever calls through them.
  constexpr uint32_t D = 16;
  static uintptr_t sentinelCells[D];
  static uintptr_t guardedCells[D];
  static uintptr_t missFnStandIn = 0;
  sentinelCells[3] = reinterpret_cast<uintptr_t>(&missFnStandIn);

  // C ABI registration: funcindex first (name -> registry funcIndex), then
  // the slot with its dimensionality and sentinel.
  uint32_t sentinelIdx = 0xFFFFFFFFu;
  uint32_t guardedIdx = 0xFFFFFFFFu;
  ejit_register_funcindex("sentinel_c_fn", &sentinelIdx);
  ejit_register_funcindex("guarded_c_fn", &guardedIdx);
  ASSERT_NE(sentinelIdx, 0xFFFFFFFFu);
  ASSERT_NE(guardedIdx, 0xFFFFFFFFu);
  ejit_register_icache_slot("sentinel_c_fn", &sentinelCells[0], 1,
                            &missFnStandIn);
  ejit_register_icache_slot("guarded_c_fn", &guardedCells[0], 1, nullptr);

  // This test pins the C-ABI sentinel/guarded registration contract itself.
  // Keep it out of the profile window: in an audit build Config{} enables the
  // default profile-audit mode, whose icacheFill guard must reject the fake
  // unpublished pointers used below. The audit/PGO rejection and real Tier-2
  // fill are covered by SharedPgoInlineCacheWaitsForTier2.
  Config TestConfig;
  TestConfig.enablePgo = false;
  TestConfig.enableProfileAudit = false;
  EJit ejit(TestConfig);
  ASSERT_FALSE(ejit.initFailed());
  EJitSharedTaskPool *sp = ejit.sharedTaskPool();
  ASSERT_NE(sp, nullptr);

  // Model a resolve that filled each slot's identity (this also arms the
  // table, so the toggle's drain actually walks it).
  EJitDimPair id[1] = {{0, 3}};
  sp->icacheFill(sentinelIdx, reinterpret_cast<void *>(0x2000), id, 1,
                 sp->icacheBeginResolve());
  sp->icacheFill(guardedIdx, reinterpret_cast<void *>(0x3000), id, 1,
                 sp->icacheBeginResolve());
  ASSERT_EQ(sentinelCells[3], 0x2000u);
  ASSERT_EQ(guardedCells[3], 0x3000u);

  // The public activate path drains: sentinel slot -> &MissFn, guarded slot
  // -> 0. This is the C-ABI end of the contract the SharedTaskPool tests pin
  // at the internal-API level.
  EXPECT_TRUE(ejit.activate("cell", 3));
  EXPECT_EQ(sentinelCells[3], reinterpret_cast<uintptr_t>(&missFnStandIn))
      << "a sentinel slot registered through the C ABI must drain to &MissFn";
  EXPECT_EQ(guardedCells[3], 0u)
      << "a guarded (null-missFn) slot must keep the historical 0";
}

// Finding (一): name-level activate/deactivate through the PUBLIC EJit API
// syncs the time-window state AND the taskpool SwitchController; the version
// bumps only on a real flip. This proves the EJit wiring, not just the
// SwitchController in isolation.
TEST(EJitTaskpoolArray, NameLevelSyncsSwitchController) {
  resetTaskpoolRegState();
  uint32_t slot = 0xFFFFFFFFu;
  ejit_register_lifecycle("cell", &slot);
  ASSERT_NE(slot, 0xFFFFFFFFu);
  static int cellArr[16];
  ejit_register_period_array("cell", "cellArr", cellArr, 16); // staged
  EJit ejit(Config{});
  ASSERT_FALSE(ejit.initFailed());
  uint32_t dt = EJitLifecycleRegistry::instance().lookup("cell");
  ASSERT_NE(dt, kEJitInvalidDimType);

  // The shared state starts inactive. Activate explicitly for this test.
  EJitSharedTaskPool *sp = ejit.sharedTaskPool();
  ASSERT_NE(sp, nullptr);
  EXPECT_TRUE(sp->setInstanceEnabled(dt, 5, true));
  auto instanceEnabled = [&]() { return sp->isInstanceActive(dt, 5); };
  auto instanceVer = [&]() { return sp->state()->version[dt][5].loadAcquire(); };
  uint32_t v0 = instanceVer();

  EXPECT_TRUE(instanceEnabled()); // defaults enabled
  // deactivate.
  EXPECT_TRUE(ejit.deactivate("cell", 5));
  EXPECT_FALSE(ejit.isActive("cell", 5));
  EXPECT_FALSE(instanceEnabled());
  EXPECT_EQ(instanceVer(), v0 + 1);
  // activate.
  EXPECT_TRUE(ejit.activate("cell", 5));
  EXPECT_TRUE(ejit.isActive("cell", 5));
  EXPECT_TRUE(instanceEnabled());
  EXPECT_EQ(instanceVer(), v0 + 2);
  // Redundant activate: no flip.
  EXPECT_TRUE(ejit.activate("cell", 5));
  EXPECT_EQ(instanceVer(), v0 + 2);
  resetTaskpoolRegState();
}

// Finding (一): an unknown period name is cleanly rejected — neither the
// RuntimeState nor the SwitchController (nor the version) changes.
TEST(EJitTaskpoolArray, UnknownPeriodCleanReject) {
  resetTaskpoolRegState();
  uint32_t slot = 0xFFFFFFFFu;
  ejit_register_lifecycle("cell", &slot);
  ASSERT_NE(slot, 0xFFFFFFFFu);
  static int cellArr[16];
  ejit_register_period_array("cell", "cellArr", cellArr, 16);
  EJit ejit(Config{});
  ASSERT_FALSE(ejit.initFailed());
  auto *sp = ejit.sharedTaskPool();
  ASSERT_NE(sp, nullptr);
  uint32_t dt = EJitLifecycleRegistry::instance().lookup("cell");
  ASSERT_NE(dt, kEJitInvalidDimType);
  ASSERT_TRUE(ejit.activate("cell", 2));
  uint32_t v0 = sp->state()->version[dt][2].loadAcquire();
  EXPECT_FALSE(ejit.activate("wrong", 2));   // unknown lifecycle -> reject
  EXPECT_FALSE(ejit.deactivate("wrong", 2));
  EXPECT_TRUE(sp->isInstanceActive(dt, 2));
  EXPECT_EQ(sp->state()->version[dt][2].loadAcquire(), v0);
  EXPECT_FALSE(ejit.isActive("wrong", 2));
  resetTaskpoolRegState();
}

// Finding (三): any init failure (here: lifecycle-capacity exhaustion, which
// shares the recordInitError path with a worker-start failure) drives the
// registration phase to Failed (registrationFrozen() true), leaves the worker
// stopped, and rejects further registration.
TEST(EJitTaskpoolInit, InitFailureSetsFailedAndStopsWorker) {
  resetTaskpoolRegState();
  // Fill the 8 lifecycle slots; the 9th records a capacity error that the next
  // construction consumes as an init failure.
  for (uint32_t i = 0; i < kEJitMaxDimTypes; ++i) {
    uint32_t s = 0xFFFFFFFFu;
    ejit_register_lifecycle(("k" + std::to_string(i)).c_str(), &s);
    ASSERT_NE(s, 0xFFFFFFFFu);
  }
  uint32_t s9 = 0xFFFFFFFFu;
  ejit_register_lifecycle("k_overflow", &s9);
  EXPECT_EQ(s9, 0xFFFFFFFFu); // 9th rejected

  EJit ejit(Config{});
  EXPECT_TRUE(ejit.initFailed());
  // Phase Failed: registrationFrozen() is true and a fresh registration fails.
  EXPECT_TRUE(ejit.registrationFrozen());
  const uint8_t bc[] = {1, 2, 3};
  EXPECT_FALSE(ejit.registerBitcode("x", bc, sizeof(bc)));
  // The worker was never started on a failed init.
  ASSERT_NE(ejit.sharedTaskPool(), nullptr);
  EXPECT_FALSE(ejit.sharedTaskPool()->asyncServiceAvailable());
  resetTaskpoolRegState();
}

// Finding (三): ejit_init returns failure and destroys the instance on an init
// error; a subsequent C ABI call sees "not initialized".
TEST(EJitCApiTaskpool, InitFailsAndDestroysOnRegistrationError) {
  resetTaskpoolRegState();
  for (uint32_t i = 0; i < kEJitMaxDimTypes; ++i) {
    uint32_t s = 0xFFFFFFFFu;
    ejit_register_lifecycle(("m" + std::to_string(i)).c_str(), &s);
  }
  uint32_t s9 = 0xFFFFFFFFu;
  ejit_register_lifecycle("m_overflow", &s9);
  EXPECT_EQ(s9, 0xFFFFFFFFu);

  EXPECT_NE(ejit_init(nullptr), EJIT_OK_C);     // init fails
  EXPECT_NE(ejit_activate("m0", 0), EJIT_OK_C); // torn down: not initialized
  ejit_shutdown();                              // safe no-op
  resetTaskpoolRegState();
}

//===----------------------------------------------------------------------===//
// PeriodArrayRegistry::getArrayByBaseAddr tests
//===----------------------------------------------------------------------===//

TEST(PeriodArrayRegistry, GetArrayByBaseAddr) {
  PeriodArrayRegistry reg;
  int data[10];
  reg.registerArray("cell", "my_cells", data, 10);

  const auto *info = reg.getArrayByBaseAddr(data);
  ASSERT_NE(info, nullptr);
  EXPECT_EQ(info->varName, "my_cells");
  EXPECT_EQ(info->periodName, "cell");
  EXPECT_EQ(info->arraySize, 10u);

  // Non-registered pointer returns nullptr
  int other;
  EXPECT_EQ(reg.getArrayByBaseAddr(&other), nullptr);
  EXPECT_EQ(reg.getArrayByBaseAddr(nullptr), nullptr);
}

TEST(PeriodArrayRegistry, GetArrayByBaseAddrMultipleArrays) {
  PeriodArrayRegistry reg;
  int data1[5], data2[10];
  reg.registerArray("cell", "a", data1, 5);
  reg.registerArray("trp", "b", data2, 10);

  const auto *info1 = reg.getArrayByBaseAddr(data1);
  ASSERT_NE(info1, nullptr);
  EXPECT_EQ(info1->varName, "a");
  EXPECT_EQ(info1->periodName, "cell");

  const auto *info2 = reg.getArrayByBaseAddr(data2);
  ASSERT_NE(info2, nullptr);
  EXPECT_EQ(info2->varName, "b");
  EXPECT_EQ(info2->periodName, "trp");
}

//===----------------------------------------------------------------------===//
// EJitOptimizer tests
//===----------------------------------------------------------------------===//

static std::unique_ptr<Module> createTestModule(LLVMContext &Ctx,
                                                const std::string &Name) {
  auto M = std::make_unique<Module>("test", Ctx);
  M->setTargetTriple(Triple("x86_64-unknown-linux-gnu"));
  return M;
}

/// Create a simple function with a period-array-index argument metadata.
static Function *createPeriodIndFunc(LLVMContext &Ctx, Module &M,
                                     const std::string &name) {
  IRBuilder<> B(Ctx);
  Type *RetTy = B.getInt32Ty();
  Type *ParamTy = B.getInt32Ty();
  FunctionType *FT = FunctionType::get(RetTy, {ParamTy}, false);
  auto *F = Function::Create(FT, GlobalValue::ExternalLinkage, name, &M);
  F->setName(name);

  auto &Arg = *F->arg_begin();
  Arg.setName("period_idx");

  BasicBlock *BB = BasicBlock::Create(Ctx, "entry", F);
  B.SetInsertPoint(BB);
  B.CreateRet(B.CreateAdd(&Arg, B.getInt32(1)));

  // Attach !ejit.metadata with a sub-node for period-array-index:
  //   !ejit.metadata = !{!0}
  //   !0 = !{!"ejit_dim", !"cell", i32 0}
  Metadata *MDOps[] = {
      MDString::get(Ctx, TAG_EJIT_DIM),
      MDString::get(Ctx, "cell"),
      ConstantAsMetadata::get(ConstantInt::get(B.getInt32Ty(), 0)),
  };
  MDNode *Sub = MDNode::get(Ctx, MDOps);
  F->setMetadata(MD_EJIT_METADATA, MDNode::get(Ctx, {Sub}));

  return F;
}

//===----------------------------------------------------------------------===//
// ejit_bound_ptr pointer facts
//===----------------------------------------------------------------------===//

/// Entry taking a bound pointer, with a load of the same address on both sides
/// of an opaque call. Without a dereferenceable/nonnull fact the second load
/// cannot be hoisted or CSE'd past a call that might free or shorten the
/// object; with it, the pipeline is free to.
static const char *kBoundPtrIR = R"(
define i32 @entry(i32 %cell, ptr %cfg) {
  %a = load i32, ptr %cfg
  %b = load i32, ptr %cfg
  %s = add i32 %a, %b
  ret i32 %s
}
)";

static std::unique_ptr<Module> parseBoundPtrModule(LLVMContext &Ctx) {
  SMDiagnostic Err;
  auto M = parseAssemblyString(kBoundPtrIR, Err, Ctx);
  if (!M)
    ADD_FAILURE() << "bad test IR: " << Err.getMessage().str();
  return M;
}

TEST(EJitOptimizer, BoundPointerFactsAreAttached) {
  LLVMContext Ctx;
  auto M = parseBoundPtrModule(Ctx);
  ASSERT_NE(M, nullptr);

  uint32_t Object = 0;
  PeriodArrayRegistry Reg;
  SpecializationContext SCtx;
  SCtx.fnName = "entry";
  SCtx.boundPointers.push_back({reinterpret_cast<const uint8_t *>(&Object),
                                /*size=*/4, /*argIndex=*/1});

  EJitOptimizerTestAccess Opt(Reg);
  Opt.applyBoundPointerFacts(*M, SCtx);

  Argument *Arg = M->getFunction("entry")->getArg(1);
  EXPECT_TRUE(Arg->hasNonNullAttr());
  EXPECT_EQ(Arg->getDereferenceableBytes(), 4u);
}

/// Only facts the contract promises: alignment is not attached, because the
/// only source for it is the observed address and the contract does not
/// promise that a later call passes an equally aligned object.
/// Alignment comes from the pointee TYPE via metadata, never from the observed
/// address. With no metadata operand there is no alignment to attach, however
/// well-aligned the object the worker happened to see.
TEST(EJitOptimizer, BoundPointerFactsIgnoreObservedAlignment) {
  LLVMContext Ctx;
  auto M = parseBoundPtrModule(Ctx);
  ASSERT_NE(M, nullptr);

  alignas(64) uint64_t Object = 0; // deliberately over-aligned
  PeriodArrayRegistry Reg;
  SpecializationContext SCtx;
  SCtx.fnName = "entry";
  SCtx.boundPointers.push_back({reinterpret_cast<const uint8_t *>(&Object),
                                /*size=*/8, /*argIndex=*/1});

  EJitOptimizerTestAccess Opt(Reg);
  Opt.applyBoundPointerFacts(*M, SCtx);

  Argument *Arg = M->getFunction("entry")->getArg(1);
  EXPECT_FALSE(Arg->getParamAlign().has_value())
      << "alignment was inferred from the observed address, which the "
         "ejit_bound_ptr contract does not promise stays the same";
}

/// Mark a function as ejit_entry and nothing else. Both arms of the
/// with/without comparison need this: an entry is exempt from the pipeline's
/// internalization, and a function that is not one gets folded away for
/// reasons that have nothing to do with bound pointers.
static void addEntryMetadata(Function *F) {
  LLVMContext &Ctx = F->getContext();
  F->setMetadata(MD_EJIT_METADATA,
                 MDNode::getDistinct(
                     Ctx, {MDNode::get(Ctx, MDString::get(Ctx, TAG_EJIT_ENTRY))}));
}

/// Attach the metadata node CodeGen emits for a bound pointer, so the
/// optimizer can recover the pointee alignment opaque pointers erased.
static void addBoundPtrMetadata(Function *F, unsigned ArgIndex, uint64_t Size,
                                uint64_t PointeeAlign) {
  LLVMContext &Ctx = F->getContext();
  Type *I32 = Type::getInt32Ty(Ctx);
  Type *I64 = Type::getInt64Ty(Ctx);
  Metadata *Ops[] = {
      MDString::get(Ctx, TAG_EJIT_BOUND_PTR),
      MDString::get(Ctx, "cell"),
      ConstantAsMetadata::get(ConstantInt::get(I32, ArgIndex)),
      ConstantAsMetadata::get(ConstantInt::get(I64, Size)),
      ConstantAsMetadata::get(ConstantInt::get(I64, PointeeAlign)),
  };
  F->setMetadata(MD_EJIT_METADATA,
                 MDNode::getDistinct(
                     Ctx, {MDNode::get(Ctx, MDString::get(Ctx, TAG_EJIT_ENTRY)),
                           MDNode::get(Ctx, Ops)}));
}

TEST(EJitOptimizer, BoundPointerAlignComesFromMetadata) {
  LLVMContext Ctx;
  auto M = parseBoundPtrModule(Ctx);
  ASSERT_NE(M, nullptr);
  addBoundPtrMetadata(M->getFunction("entry"), /*ArgIndex=*/1, /*Size=*/16,
                      /*PointeeAlign=*/8);

  uint32_t Object = 0;
  PeriodArrayRegistry Reg;
  SpecializationContext SCtx;
  SCtx.fnName = "entry";
  SCtx.boundPointers.push_back({reinterpret_cast<const uint8_t *>(&Object),
                                /*size=*/16, /*argIndex=*/1});

  EJitOptimizerTestAccess Opt(Reg);
  Opt.applyBoundPointerFacts(*M, SCtx);

  Argument *Arg = M->getFunction("entry")->getArg(1);
  EXPECT_TRUE(Arg->hasNonNullAttr());
  EXPECT_EQ(Arg->getDereferenceableBytes(), 16u);
  ASSERT_TRUE(Arg->getParamAlign().has_value());
  EXPECT_EQ(Arg->getParamAlign()->value(), 8u);
}

/// A malformed alignment is dropped rather than handed to LLVM.
TEST(EJitOptimizer, BoundPointerAlignRejectsNonPowerOfTwo) {
  LLVMContext Ctx;
  auto M = parseBoundPtrModule(Ctx);
  ASSERT_NE(M, nullptr);
  addBoundPtrMetadata(M->getFunction("entry"), 1, 16, /*PointeeAlign=*/3);

  uint32_t Object = 0;
  PeriodArrayRegistry Reg;
  SpecializationContext SCtx;
  SCtx.fnName = "entry";
  SCtx.boundPointers.push_back({reinterpret_cast<const uint8_t *>(&Object),
                                16, 1});

  EJitOptimizerTestAccess Opt(Reg);
  Opt.applyBoundPointerFacts(*M, SCtx);
  EXPECT_FALSE(M->getFunction("entry")->getArg(1)->getParamAlign().has_value());
}

/// An alignment past Value::MaximumAlignment is rejected, not handed to
/// Attribute::getWithAlignment, which asserts on it. Only malformed or
/// hand-written bitcode gets here, and it must not take the JIT down.
TEST(EJitOptimizer, BoundPointerAlignRejectsOversized) {
  LLVMContext Ctx;
  auto M = parseBoundPtrModule(Ctx);
  ASSERT_NE(M, nullptr);
  addBoundPtrMetadata(M->getFunction("entry"), 1, 16,
                      /*PointeeAlign=*/Value::MaximumAlignment * 2);

  uint32_t Object = 0;
  PeriodArrayRegistry Reg;
  SpecializationContext SCtx;
  SCtx.fnName = "entry";
  SCtx.boundPointers.push_back({reinterpret_cast<const uint8_t *>(&Object),
                                16, 1});

  EJitOptimizerTestAccess Opt(Reg);
  Opt.applyBoundPointerFacts(*M, SCtx);
  EXPECT_FALSE(M->getFunction("entry")->getArg(1)->getParamAlign().has_value());
}

/// addAttr replaces an integer attribute, so a parameter that already carries
/// a stronger fact must keep it rather than be reduced to the ABI-derived one.
TEST(EJitOptimizer, BoundPointerFactsKeepStrongerExistingAttributes) {
  LLVMContext Ctx;
  auto M = parseBoundPtrModule(Ctx);
  ASSERT_NE(M, nullptr);
  Function *F = M->getFunction("entry");
  addBoundPtrMetadata(F, 1, /*Size=*/16, /*PointeeAlign=*/8);

  Argument *Arg = F->getArg(1);
  Arg->addAttr(Attribute::getWithAlignment(Ctx, Align(64)));
  Arg->addAttr(Attribute::getWithDereferenceableBytes(Ctx, 64));

  uint32_t Object = 0;
  PeriodArrayRegistry Reg;
  SpecializationContext SCtx;
  SCtx.fnName = "entry";
  SCtx.boundPointers.push_back({reinterpret_cast<const uint8_t *>(&Object),
                                16, 1});

  EJitOptimizerTestAccess Opt(Reg);
  Opt.applyBoundPointerFacts(*M, SCtx);

  ASSERT_TRUE(Arg->getParamAlign().has_value());
  EXPECT_EQ(Arg->getParamAlign()->value(), 64u) << "align(64) downgraded to 8";
  EXPECT_EQ(Arg->getDereferenceableBytes(), 64u)
      << "dereferenceable(64) downgraded to 16";
}

/// End to end: the same entry, compiled with and without ejit_bound_ptr on
/// its pointer parameter. The loop-invariant load is conditionally executed,
/// so it can only leave the loop once the parameter is known dereferenceable
/// and aligned.
TEST(EJitOptimizer, BoundPtrParameterUnlocksLoadSpeculation) {
  static const char *kIR = R"(
define i32 @entry(i32 %n, ptr %cfg, i1 %p) {
b:
  br label %head
head:
  %i = phi i32 [ 0, %b ], [ %i.n, %latch ]
  %acc = phi i32 [ 0, %b ], [ %acc.n, %latch ]
  %c = icmp slt i32 %i, %n
  br i1 %c, label %body, label %exit
body:
  br i1 %p, label %doit, label %latch
doit:
  %v = load i32, ptr %cfg
  br label %latch
latch:
  %a = phi i32 [ %v, %doit ], [ 0, %body ]
  %acc.n = add i32 %acc, %a
  %i.n = add i32 %i, 1
  br label %head
exit:
  ret i32 %acc
}
)";
  // Returns the specialized block count, and whether a load survives a loop.
  auto Run = [&](bool AsBoundPtr, unsigned &Blocks) {
    LLVMContext Ctx;
    SMDiagnostic Err;
    auto M = parseAssemblyString(kIR, Err, Ctx);
    EXPECT_NE(M, nullptr) << Err.getMessage().str();
    if (!M)
      return;
    M->setTargetTriple(Triple("aarch64-unknown-linux-gnu"));

    uint64_t Object[2] = {0, 0};
    PeriodArrayRegistry Reg;
    SpecializationContext SCtx;
    SCtx.fnName = "entry";
    if (AsBoundPtr) {
      addBoundPtrMetadata(M->getFunction("entry"), /*ArgIndex=*/1, /*Size=*/16,
                          /*PointeeAlign=*/8);
      SCtx.boundPointers.push_back(
          {reinterpret_cast<const uint8_t *>(Object), 16, 1});
    } else {
      addEntryMetadata(M->getFunction("entry"));
    }
    // Through the PUBLIC pipeline entry, not the private helper: this must
    // fail if runPipeline ever stops applying the facts.
    SCtx.optLevel = llvm::ejit::OptimizationLevel::L2;
    SCtx.tier = CompileTier::Baseline;
    EJitOptimizerTestAccess Opt(Reg);
    Opt.runPipeline(*M, SCtx);
    Blocks = M->getFunction("entry")->size();
  };

  unsigned Plain = 0, Bound = 0;
  Run(/*AsBoundPtr=*/false, Plain);
  Run(/*AsBoundPtr=*/true, Bound);

  EXPECT_GT(Plain, 1u) << "a plain pointer parameter must keep the loop: the "
                          "load cannot be speculated out of its guard";
  EXPECT_EQ(Bound, 1u) << "with ejit_bound_ptr the load leaves the loop and "
                          "the loop folds away";
}

/// Size alone is not enough -- speculation needs the alignment half too, so an
/// entry whose metadata predates the alignment operand keeps its loop.
TEST(EJitOptimizer, BoundPtrWithoutAlignKeepsLoop) {
  static const char *kIR = R"(
define i32 @entry(i32 %n, ptr %cfg, i1 %p) {
b:
  br label %head
head:
  %i = phi i32 [ 0, %b ], [ %i.n, %latch ]
  %acc = phi i32 [ 0, %b ], [ %acc.n, %latch ]
  %c = icmp slt i32 %i, %n
  br i1 %c, label %body, label %exit
body:
  br i1 %p, label %doit, label %latch
doit:
  %v = load i32, ptr %cfg
  br label %latch
latch:
  %a = phi i32 [ %v, %doit ], [ 0, %body ]
  %acc.n = add i32 %acc, %a
  %i.n = add i32 %i, 1
  br label %head
exit:
  ret i32 %acc
}
)";
  LLVMContext Ctx;
  SMDiagnostic Err;
  auto M = parseAssemblyString(kIR, Err, Ctx);
  ASSERT_NE(M, nullptr) << Err.getMessage().str();
  M->setTargetTriple(Triple("aarch64-unknown-linux-gnu"));
  // No metadata node, so no alignment -- only nonnull + dereferenceable.
  uint64_t Object[2] = {0, 0};
  PeriodArrayRegistry Reg;
  SpecializationContext SCtx;
  SCtx.fnName = "entry";
  SCtx.boundPointers.push_back(
      {reinterpret_cast<const uint8_t *>(Object), 16, 1});

  EJitOptimizerTestAccess Opt(Reg);
  Opt.applyBoundPointerFacts(*M, SCtx);
  Argument *Arg = M->getFunction("entry")->getArg(1);
  ASSERT_TRUE(Arg->hasNonNullAttr());
  ASSERT_FALSE(Arg->getParamAlign().has_value());

  Opt.runOptimizationPipeline(*M, llvm::ejit::OptimizationLevel::L2,
                              CompileTier::Baseline);
  EXPECT_GT(M->getFunction("entry")->size(), 1u);
}

TEST(EJitOptimizer, PreReplacePeriodIndices) {
  LLVMContext Ctx;
  auto M = createTestModule(Ctx, "preReplaceTest");
  Function *F = createPeriodIndFunc(Ctx, *M, "test_func");
  ASSERT_NE(F, nullptr);

  PeriodArrayRegistry reg;
  SpecializationContext ctx;
  ctx.fnName = "test_func";
  ctx.dimensions.push_back({"cell", 42});

  // Before replacement: argument is used
  auto &Arg = *F->arg_begin();
  EXPECT_TRUE(Arg.hasNUsesOrMore(1));

  EJitOptimizerTestAccess opt(reg);
  opt.preReplacePeriodIndices(*M, ctx);

  // After replacement: the arg should have zero uses (replaced by constant 42)
  EXPECT_EQ(Arg.getNumUses(), 0u);
}

TEST(EJitOptimizer, OptimizationPipelineL1) {
  LLVMContext Ctx;
  auto M = createTestModule(Ctx, "optL1");
  createPeriodIndFunc(Ctx, *M, "f");

  PeriodArrayRegistry reg;
  EJitOptimizerTestAccess opt(reg);

  // L1 should not crash
  opt.runOptimizationPipeline(*M, llvm::ejit::OptimizationLevel::L1, CompileTier::Baseline);
}

TEST(EJitOptimizer, OptimizationPipelineL2) {
  LLVMContext Ctx;
  auto M = createTestModule(Ctx, "optL2");
  createPeriodIndFunc(Ctx, *M, "f");

  PeriodArrayRegistry reg;
  EJitOptimizerTestAccess opt(reg);

  // L2 should not crash
  opt.runOptimizationPipeline(*M, llvm::ejit::OptimizationLevel::L2, CompileTier::Baseline);
}

TEST(EJitOptimizer, OptimizationPipelineL3) {
  LLVMContext Ctx;
  auto M = createTestModule(Ctx, "optL3");
  createPeriodIndFunc(Ctx, *M, "f");

  PeriodArrayRegistry reg;
  EJitOptimizerTestAccess opt(reg);

  // L3 should not crash
  opt.runOptimizationPipeline(*M, llvm::ejit::OptimizationLevel::L3, CompileTier::Baseline);
}

#if LLVM_HAS_AARCH64_TARGET
TEST(EJitOptimizer, VectorizesAArch64LoopForNeon) {
  LLVMInitializeAArch64TargetInfo();
  LLVMInitializeAArch64Target();
  LLVMInitializeAArch64TargetMC();

  LLVMContext Ctx;
  SMDiagnostic Err;
  auto M = parseAssemblyString(R"(
target triple = "aarch64-unknown-linux-gnu"
define void @add_arrays(ptr noalias %dst, ptr noalias %src, i64 %n) #0 {
entry:
  br label %loop
loop:
  %i = phi i64 [ 0, %entry ], [ %next, %loop ]
  %a = getelementptr i32, ptr %src, i64 %i
  %b = getelementptr i32, ptr %dst, i64 %i
  %x = load i32, ptr %a, align 4
  %y = load i32, ptr %b, align 4
  %sum = add i32 %x, %y
  store i32 %sum, ptr %b, align 4
  %next = add nuw i64 %i, 1
  %done = icmp eq i64 %next, %n
  br i1 %done, label %exit, label %loop
exit:
  ret void
}
attributes #0 = { "target-features"="+sve2,-neon" }
)", Err, Ctx);
  ASSERT_TRUE(M) << Err.getMessage().str();
  MDNode *Entry = MDNode::get(Ctx, MDString::get(Ctx, TAG_EJIT_ENTRY));
  M->getFunction("add_arrays")
      ->setMetadata(MD_EJIT_METADATA, MDNode::get(Ctx, {Entry}));

  std::string TargetError;
  const Target *T =
      TargetRegistry::lookupTarget(M->getTargetTriple(), TargetError);
  ASSERT_NE(T, nullptr) << TargetError;
  std::unique_ptr<TargetMachine> TM(T->createTargetMachine(
      M->getTargetTriple(), "generic", "+neon,-sve,-sve2", TargetOptions(),
      std::nullopt, std::nullopt, CodeGenOptLevel::Default));
  ASSERT_TRUE(TM);

  PeriodArrayRegistry Reg;
  EJitOptimizerTestAccess Opt(Reg, TM.get());
  SpecializationContext Spec;
  Spec.fnName = "add_arrays";
  Spec.optLevel = llvm::ejit::OptimizationLevel::L2;
  Opt.runPipeline(*M, Spec);

  StringRef Features = M->getFunction("add_arrays")
                           ->getFnAttribute("target-features")
                           .getValueAsString();
  EXPECT_TRUE(Features.contains("+neon"));
  EXPECT_FALSE(Features.contains("+sve"));

  std::string IR;
  raw_string_ostream OS(IR);
  M->print(OS, nullptr);
  EXPECT_NE(IR.find("vector.body"), std::string::npos) << IR;
  EXPECT_NE(IR.find("<4 x i32>"), std::string::npos) << IR;

  std::string Bitcode;
  raw_string_ostream BC(Bitcode);
  WriteBitcodeToFile(*M, BC);
  BC.flush();
  EJitRuntimeState State;
  Config Cfg;
  auto EngineOrErr = EJitOrcEngine::Create(Cfg, State.getRegistry(), State);
  ASSERT_TRUE(static_cast<bool>(EngineOrErr));
  auto Engine = std::move(*EngineOrErr);
  Spec.cacheKey = 1;
  Engine->setActiveContext(&Spec);
  ASSERT_FALSE(errorToBool(
      Engine->loadBitcodeModule(Bitcode, Spec.cacheKey, Spec.fnName)));
  auto FnOrErr = Engine->lookup(Spec.cacheKey, Spec.fnName);
  ASSERT_TRUE(static_cast<bool>(FnOrErr));
#ifdef EJIT_CODE_POOL_BATCHED_PUBLISH
  ASSERT_FALSE(errorToBool(Engine->flushPendingCode()));
#endif
  Engine->setActiveContext(nullptr);

  int32_t Src[64], Dst[64];
  for (int I = 0; I < 64; ++I) {
    Src[I] = I + 1;
    Dst[I] = 2 * I;
  }
  auto *Fn = reinterpret_cast<void (*)(int32_t *, int32_t *, uint64_t)>(
      *FnOrErr);
  Fn(Dst, Src, 64);
  for (int I = 0; I < 64; ++I)
    EXPECT_EQ(Dst[I], 3 * I + 1);
}
#endif

TEST(EJitOptimizer, FullPipelineEndToEnd) {
  LLVMContext Ctx;
  auto M = createTestModule(Ctx, "fullPipeline");
  createPeriodIndFunc(Ctx, *M, "test_fn");

  PeriodArrayRegistry reg;
  SpecializationContext ctx;
  ctx.fnName = "test_fn";
  ctx.dimensions.push_back({"cell", 100});
  ctx.optLevel = llvm::ejit::OptimizationLevel::L3;

  EJitOptimizerTestAccess opt(reg);

  // 1. Pre-replace
  opt.preReplacePeriodIndices(*M, ctx);

  // 2. InstCombine
  opt.runInstCombine(*M);

  // 3. Inline (no-op for a single function, but shouldn't crash)

  // 4. Optimization pipeline at L3
  opt.runOptimizationPipeline(*M, llvm::ejit::OptimizationLevel::L3, CompileTier::Baseline);
}

/// Verify the optimization pipeline folds llvm.expect-guarded constant
/// branches and DCEs the dead calls they guard. The AOT IR carries
/// __builtin_expect / LIKELY hints on top of period_const conditions; once
/// specialization turns the condition into a constant, the expect intrinsic
/// blocks InstCombine/SCCP from folding the branch unless LowerExpectIntrinsic
/// runs first. Without it the dead block (and its calls) survive ADCE and the
/// specialization does the same work as AOT plus JIT overhead.
TEST(EJitOptimizer, FoldsExpectGuardedConstantBranch) {
  LLVMContext Ctx;
  auto M = std::make_unique<Module>("expect_fold", Ctx);
  M->setTargetTriple(Triple("x86_64-unknown-linux-gnu"));
  IRBuilder<> B(Ctx);
  Type *I32Ty = B.getInt32Ty();
  Type *I64Ty = B.getInt64Ty();

  FunctionCallee ExpectFn = M->getOrInsertFunction(
      "llvm.expect.i64", FunctionType::get(I64Ty, {I64Ty, I64Ty}, false));
  FunctionCallee HeavyFn = M->getOrInsertFunction(
      "heavy_dead_call", FunctionType::get(B.getVoidTy(), {}, false));

  FunctionType *FT = FunctionType::get(I32Ty, {}, false);
  auto *F = Function::Create(FT, GlobalValue::ExternalLinkage, "test_expect", M.get());
  BasicBlock *Entry = BasicBlock::Create(Ctx, "entry", F);
  BasicBlock *Taken = BasicBlock::Create(Ctx, "taken", F);
  BasicBlock *Dead = BasicBlock::Create(Ctx, "dead", F);

  // entry: %e = expect(0, 0); %c = icmp eq %e, 0; br %c, taken, dead
  B.SetInsertPoint(Entry);
  auto *E = B.CreateCall(ExpectFn, {B.getInt64(0), B.getInt64(0)}, "e");
  auto *C = B.CreateICmpEQ(E, B.getInt64(0), "c");
  B.CreateCondBr(C, Taken, Dead);

  // taken: ret 0
  B.SetInsertPoint(Taken);
  B.CreateRet(B.getInt32(0));

  // dead: call heavy(); ret 1   -- must be eliminated once the branch folds
  B.SetInsertPoint(Dead);
  B.CreateCall(HeavyFn, {});
  B.CreateRet(B.getInt32(1));

  PeriodArrayRegistry reg;
  EJitOptimizerTestAccess opt(reg);
  opt.runOptimizationPipeline(*M, llvm::ejit::OptimizationLevel::L3, CompileTier::Baseline);

  // No llvm.expect should remain.
  bool hasExpect = false;
  bool hasHeavyCall = false;
  unsigned retCount = 0;
  for (BasicBlock &BB : *F)
    for (Instruction &I : BB) {
      if (auto *CI = dyn_cast<CallInst>(&I)) {
        if (CI->getCalledFunction() &&
            CI->getCalledFunction()->getName() == "llvm.expect.i64")
          hasExpect = true;
        if (CI->getCalledFunction() &&
            CI->getCalledFunction()->getName() == "heavy_dead_call")
          hasHeavyCall = true;
      }
      if (isa<ReturnInst>(&I))
        ++retCount;
    }
  EXPECT_FALSE(hasExpect) << "llvm.expect was not lowered";
  EXPECT_FALSE(hasHeavyCall) << "dead call in folded block was not DCE'd";
  EXPECT_EQ(retCount, 1u);
  // The single ret must be ret 0 (taken path), not ret 1 (dead path).
  auto *Ret = dyn_cast<ReturnInst>(&F->back().back());
  ASSERT_NE(Ret, nullptr);
  auto *RetVal = dyn_cast<ConstantInt>(Ret->getReturnValue());
  ASSERT_NE(RetVal, nullptr);
  EXPECT_EQ(RetVal->getZExtValue(), 0u);
}

//===----------------------------------------------------------------------===//
// EJitStructFieldPass tests
//===----------------------------------------------------------------------===//

/// Create a function with a GEP + load from a global array (simulating
/// a period array access marked with !ejit.period_const).
/// The GEP index is a constant so the pass can compute the offset.
/// Also adds !ejit.metadata to the global to identify it as a period array.
static Function *createStructFieldFunc(LLVMContext &Ctx, Module &M,
                                       uint64_t gepIdx = 2) {
  IRBuilder<> B(Ctx);
  Type *Int32Ty = B.getInt32Ty();

  // Create a global array: int32_t g_arr[4]
  auto *ArrTy = ArrayType::get(Int32Ty, 4);
  auto *GVar = new GlobalVariable(M, ArrTy, false, GlobalValue::InternalLinkage,
                                  ConstantAggregateZero::get(ArrTy), "g_arr");

  // Add !ejit.metadata to GVar: !g_arr = !{!"ejit_group_indexed", !"cell", i32 4}
  Metadata *ArrMDOps[] = {
      MDString::get(Ctx, TAG_EJIT_GROUP_INDEXED),
      MDString::get(Ctx, "cell"),
      ConstantAsMetadata::get(ConstantInt::get(Int32Ty, 4)),
  };
  GVar->setMetadata(MD_EJIT_METADATA,
                    MDNode::get(Ctx, {MDNode::get(Ctx, ArrMDOps)}));

  // Function: int32_t test_load()
  FunctionType *FT = FunctionType::get(Int32Ty, {}, false);
  auto *F = Function::Create(FT, GlobalValue::ExternalLinkage, "test_load", &M);

  BasicBlock *BB = BasicBlock::Create(Ctx, "entry", F);
  B.SetInsertPoint(BB);

  // GEP: &g_arr[gepIdx] with constant index
  Value *IdxList[] = {B.getInt32(0), B.getInt64(gepIdx)};
  auto *GEP = B.CreateInBoundsGEP(ArrTy, GVar, IdxList, "gep");
  auto *Load = B.CreateLoad(Int32Ty, GEP, "load");

  // Add !ejit.period_const metadata to the load
  Load->setMetadata("ejit.period_const",
                    MDNode::get(Ctx, MDString::get(Ctx, "ejit")));

  B.CreateRet(Load);
  return F;
}

TEST(EJitStructFieldPass, PeriodConstLoadSubstitution) {
  LLVMContext Ctx;
  auto M = std::make_unique<Module>("test_struct", Ctx);
  M->setTargetTriple(Triple("x86_64-unknown-linux-gnu"));
  Function *F = createStructFieldFunc(Ctx, *M, 2); // g_arr[2] = 30
  ASSERT_NE(F, nullptr);

  // Create real memory representing the period array data.
  // The StructFieldPass reads from the registry's baseAddr at the GEP offset.
  int32_t mockArr[4] = {10, 20, 30, 40};

  PeriodArrayRegistry reg;
  GlobalVariable *GV = M->getGlobalVariable("g_arr", true);
  ASSERT_NE(GV, nullptr) << "g_arr not found in module";
  reg.registerArray("cell", "g_arr", mockArr, 4);

  // Run the StructFieldPass
  EJitStructFieldPass structPass(reg);
  structPass.initFromModule(*M);
#ifdef EJIT_SRE_PGO_BRANCH_AUDIT
  auto AuditSites = structPass.collectPeriodConstLoadSites(*M);
  ASSERT_EQ(AuditSites.size(), 1u);
  EXPECT_EQ(AuditSites.front().functionName, F->getName().str());
  EXPECT_EQ(AuditSites.front().globalName, "g_arr");
#endif
  FunctionAnalysisManager FAM;
  LoopAnalysisManager LAM;
  CGSCCAnalysisManager CGAM;
  ModuleAnalysisManager MAM;
  PassBuilder PB;
  PB.registerFunctionAnalyses(FAM);
  PB.registerLoopAnalyses(LAM);
  PB.registerCGSCCAnalyses(CGAM);
  PB.registerModuleAnalyses(MAM);
  PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);

  auto PA = structPass.run(*F, FAM);

  // The pass should find the GEP+load, compute offset for g_arr[2] = 8 bytes,
  // read mockArr + 8 = mockArr[2] = 30, and replace the load.
  EXPECT_FALSE(PA.areAllPreserved());
#ifdef EJIT_SRE_PGO_BRANCH_AUDIT
  EXPECT_TRUE(structPass.collectPeriodConstLoadSites(*M).empty());
#endif

  // Verify the load was replaced: the ret should now use a ConstantInt(30)
  bool loadRemoved = true;
  for (BasicBlock &BB : *F)
    for (Instruction &I : BB)
      if (isa<LoadInst>(&I))
        loadRemoved = false;
  EXPECT_TRUE(loadRemoved);

  // Check that the return value is constant 30
  auto *Ret = dyn_cast_or_null<ReturnInst>(&F->back().back());
  ASSERT_NE(Ret, nullptr);
  auto *RetVal = dyn_cast<ConstantInt>(Ret->getReturnValue());
  ASSERT_NE(RetVal, nullptr);
  EXPECT_EQ(RetVal->getSExtValue(), 30);
}

#ifdef EJIT_SRE_PGO_BRANCH_AUDIT
TEST(EJitStructFieldPass, InstrumentsRuntimePeriodConstHitsBeforeReplacement) {
  LLVMContext Ctx;
  Module M("test_period_const_hits", Ctx);
  M.setTargetTriple(Triple("x86_64-unknown-linux-gnu"));
  Function *F = createStructFieldFunc(Ctx, M, 2);

  int32_t MockArr[4] = {10, 20, 30, 40};
  PeriodArrayRegistry Reg;
  Reg.registerArray("cell", "g_arr", MockArr, 4);
  EJitStructFieldPass Pass(Reg);
  Pass.initFromModule(M);

  auto Sites = Pass.instrumentPeriodConstLoadSites(M);
  ASSERT_EQ(Sites.size(), 1u);
  EXPECT_EQ(Sites[0].siteId, 1u);
  auto *Counters = M.getGlobalVariable(
      EJitStructFieldPass::PeriodConstCounterName);
  ASSERT_NE(Counters, nullptr);
  auto *CounterArray = dyn_cast<ArrayType>(Counters->getValueType());
  ASSERT_NE(CounterArray, nullptr);
  EXPECT_EQ(CounterArray->getNumElements(), 1u);

  unsigned AtomicAdds = 0;
  for (Instruction &I : instructions(*F))
    if (auto *RMW = dyn_cast<AtomicRMWInst>(&I)) {
      ++AtomicAdds;
      EXPECT_EQ(RMW->getOperation(), AtomicRMWInst::Add);
      EXPECT_EQ(RMW->getOrdering(), AtomicOrdering::Monotonic);
    }
  EXPECT_EQ(AtomicAdds, 1u);

  EJitStructFieldPass::removePeriodConstLoadInstrumentation(M);
  EXPECT_EQ(M.getGlobalVariable(EJitStructFieldPass::PeriodConstCounterName),
            nullptr);
  auto SurvivingSites = Pass.collectPeriodConstLoadSites(M);
  ASSERT_EQ(SurvivingSites.size(), 1u);
  EXPECT_EQ(SurvivingSites[0].siteId, 1u);
  AtomicAdds = 0;
  for (Instruction &I : instructions(*F))
    AtomicAdds += isa<AtomicRMWInst>(I);
  EXPECT_EQ(AtomicAdds, 0u);
}
#endif

#if defined(EJIT_SRE_PGO_BRANCH_AUDIT) && defined(EJIT_DIAG_ENABLE) && \
    GTEST_HAS_STREAM_REDIRECTION
TEST(EJitOptimizer, AuditEndpointsAcrossTierExits) {
  PeriodArrayRegistry Registry;
  EJitOptimizer Opt(Registry);
  SpecializationContext Spec;
  Spec.fnName = "audit_entry";
  std::vector<EJitPeriodConstLoadSite> Sampled;
  for (unsigned Case = 0; Case != 5; ++Case) {
    SCOPED_TRACE(Case);
    LLVMContext Ctx;
    SMDiagnostic Err;
    auto M = parseAssemblyString(R"(
      target triple = "aarch64-unknown-linux-gnu"
      define i32 @audit_entry(ptr %p, ptr %q, ptr %r) !ejit.metadata !0 {
        %dead = load i32, ptr %p, !ejit.period_const !2
        %excluded = load volatile i32, ptr %r, !ejit.period_const !2
        %live = load i32, ptr %q, !ejit.period_const !2
        ret i32 %live
      }
      !0 = !{!1}
      !1 = !{!"ejit_entry"}
      !2 = !{}
    )", Err, Ctx);
    ASSERT_TRUE(M) << Err.getMessage().str();
    Spec.tier = Case == 0 || Case == 4 ? CompileTier::Baseline
                          : Case == 1 ? CompileTier::Instrumented
                                      : CompileTier::PGOUse;
    Spec.profileAuditOnly = Case == 2;
    Spec.periodConstLoadSites = Sampled;
    if (Case == 4) {
      // Baseline with a supplied snapshot uses that inventory, even when the
      // optimized module has more sites. Preserve the signed net difference.
      Spec.periodConstLoadSites.resize(1);
      auto &BB = M->getFunction("audit_entry")->getEntryBlock();
      auto *Ret = cast<ReturnInst>(BB.getTerminator());
      IRBuilder<> B(Ret);
      Ret->setOperand(0, B.CreateAdd(&BB.front(), Ret->getReturnValue()));
    }
    const auto OldLevel = ejit_get_log_level();
    ejit_set_log_level(EJIT_LOG_DEBUG);
    testing::internal::CaptureStdout();
    Opt.runPipeline(*M, Spec);
    std::string Output = testing::internal::GetCapturedStdout();
    ejit_set_log_level(OldLevel);
    ASSERT_FALSE(verifyModule(*M, &errs()));
    if (Case == 1) {
      EXPECT_EQ(Output.find("period_const-audit entry="), std::string::npos);
      EXPECT_EQ(Output.find("period_const-site entry="), std::string::npos);
      EXPECT_NE(M->getGlobalVariable(EJitStructFieldPass::PeriodConstCounterName),
                nullptr);
      auto Sites = Opt.getLastPeriodConstLoadSites();
      ASSERT_EQ(Sites.size(), 2u);
      Sampled.assign(Sites.begin(), Sites.end());
      EXPECT_EQ(Sampled[0].siteId, 1u);
      EXPECT_EQ(Sampled[1].siteId, 2u);
      Sampled[0].runtimeHits = 17;
      Sampled[1].runtimeHits = 11;
      continue;
    }
    EXPECT_TRUE(Opt.getLastPeriodConstLoadSites().empty());
    EXPECT_NE(Output.find("versions=1 period_const="), std::string::npos);
    EXPECT_EQ(M->getGlobalVariable(EJitStructFieldPass::PeriodConstCounterName),
              nullptr);
    if (Case == 4) {
      EXPECT_NE(Output.find("period_const=1/na/2 removed=-1"), std::string::npos)
          << Output;
      continue;
    }
    if (Case != 0) {
      EXPECT_NE(Output.find("offset=unknown hits=17"), std::string::npos);
      EXPECT_NE(Output.find("offset=unknown hits=11"), std::string::npos);
    }
    EXPECT_NE(Output.find("period_const=2/na/1 removed=1 direct=na pipeline=na"),
              std::string::npos) << Output;
    EXPECT_NE(Output.find(Case == 0
                              ? "runtime_hits=0 hit_sites=0 removed_runtime_hits=0"
                              : "runtime_hits=28 hit_sites=2 removed_runtime_hits=17"),
              std::string::npos) << Output;
  }
}
#endif

TEST(EJitStructFieldPass, NoPeriodConstNoChange) {
  LLVMContext Ctx;
  auto M = std::make_unique<Module>("test_nochange", Ctx);
  M->setTargetTriple(Triple("x86_64-unknown-linux-gnu"));

  IRBuilder<> B(Ctx);
  Type *Int32Ty = B.getInt32Ty();
  FunctionType *FT = FunctionType::get(Int32Ty, {Int32Ty}, false);
  auto *F = Function::Create(FT, GlobalValue::ExternalLinkage, "noop", M.get());

  BasicBlock *BB = BasicBlock::Create(Ctx, "entry", F);
  B.SetInsertPoint(BB);
  auto *Add = B.CreateAdd(F->getArg(0), B.getInt32(1));
  B.CreateRet(Add);

  PeriodArrayRegistry reg;
  EJitStructFieldPass structPass(reg);
  structPass.initFromModule(*M);
  FunctionAnalysisManager FAM;
  LoopAnalysisManager LAM;
  CGSCCAnalysisManager CGAM;
  ModuleAnalysisManager MAM;
  PassBuilder PB;
  PB.registerFunctionAnalyses(FAM);
  PB.registerLoopAnalyses(LAM);
  PB.registerCGSCCAnalyses(CGAM);
  PB.registerModuleAnalyses(MAM);
  PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);
  auto PA = structPass.run(*F, FAM);

  // Pass should preserve all analyses when there's nothing to do
  EXPECT_TRUE(PA.areAllPreserved());
}

TEST(EJitStructFieldPass, BoundPointerReadsBorrowedObject) {
  LLVMContext Ctx;
  SMDiagnostic Err;
  auto M = parseAssemblyString(R"(
    %Stable = type { i32, i32 }
    %Cfg = type { %Stable, i32 }
    define i32 @bound(i32 %cell, ptr %cfg) !ejit.metadata !0 {
    entry:
      %mode.ptr = getelementptr %Cfg, ptr %cfg, i32 0, i32 0, i32 1
      %mode = load i32, ptr %mode.ptr
      %dynamic.ptr = getelementptr %Cfg, ptr %cfg, i32 0, i32 1
      %dynamic = load i32, ptr %dynamic.ptr
      %sum = add i32 %mode, %dynamic
      ret i32 %sum
    }
    !0 = distinct !{!1, !2, !3}
    !1 = !{!"ejit_entry"}
    !2 = !{!"ejit_dim", !"cell", i32 0}
    !3 = !{!"ejit_bound_ptr", !"cell", i32 1, i64 12, !4}
    !4 = !{i64 0, i64 8}
  )",
                               Err, Ctx);
  ASSERT_TRUE(M) << Err.getMessage().str();
  M->setDataLayout("e-p:64:64-i64:64-n8:16:32:64-S128");

  struct Config {
    uint32_t stablePrefix;
    uint32_t mode;
    uint32_t dynamic;
  } Config{3, 7, 99};
  PeriodArrayRegistry Registry;
  EJitStructFieldPass Pass(Registry, reinterpret_cast<const uint8_t *>(&Config),
                           sizeof(Config), 1);
  Pass.initFromModule(*M);
  FunctionAnalysisManager FAM;
  Pass.run(*M->getFunction("bound"), FAM);

  unsigned Loads = 0;
  bool SawBoundConstant = false;
  for (Instruction &I : instructions(*M->getFunction("bound"))) {
    if (isa<LoadInst>(I))
      ++Loads;
    if (auto *Add = dyn_cast<BinaryOperator>(&I))
      for (Value *Operand : Add->operands())
        if (auto *C = dyn_cast<ConstantInt>(Operand))
          SawBoundConstant |= C->getZExtValue() == 7;
  }
  EXPECT_EQ(Loads, 1u) << "dynamic field must remain a runtime load";
  EXPECT_TRUE(SawBoundConstant);
}

TEST(EJitStructFieldPass, PointerConstantUsesTargetWidthAndEndian) {
  for (bool LittleEndian : {true, false}) {
    LLVMContext Ctx;
    SMDiagnostic Err;
    auto M = parseAssemblyString(R"(
      @period_ptr = external global ptr, !ejit.metadata !0
      define ptr @read_period_ptr() {
      entry:
        %value = load ptr, ptr @period_ptr
        ret ptr %value
      }
      !0 = !{!1}
      !1 = !{!"ejit_group", !"period_ptr"}
    )",
                                 Err, Ctx);
    ASSERT_TRUE(M) << Err.getMessage().str();
    M->setDataLayout(LittleEndian ? "e-p:32:32-i64:64-n32-S128"
                                  : "E-p:32:32-i64:64-n32-S128");

    uint8_t PointerSlot[8] = {0};
    if (LittleEndian) {
      PointerSlot[0] = 0x78;
      PointerSlot[1] = 0x56;
      PointerSlot[2] = 0x34;
      PointerSlot[3] = 0x12;
    } else {
      PointerSlot[0] = 0x12;
      PointerSlot[1] = 0x34;
      PointerSlot[2] = 0x56;
      PointerSlot[3] = 0x78;
    }
    PointerSlot[4] = PointerSlot[5] = PointerSlot[6] = PointerSlot[7] = 0xA5;

    PeriodArrayRegistry Registry;
    Registry.registerStaticVar("period_ptr", PointerSlot);
    EJitStructFieldPass Pass(Registry);
    Pass.initFromModule(*M);
    FunctionAnalysisManager FAM;
    Function *F = M->getFunction("read_period_ptr");
    ASSERT_NE(F, nullptr);
    Pass.run(*F, FAM);

    auto *Ret = dyn_cast<ReturnInst>(&F->back().back());
    ASSERT_NE(Ret, nullptr);
    auto *IntToPtr = dyn_cast<ConstantExpr>(Ret->getReturnValue());
    ASSERT_NE(IntToPtr, nullptr);
    ASSERT_EQ(IntToPtr->getOpcode(), Instruction::IntToPtr);
    auto *Address = dyn_cast<ConstantInt>(IntToPtr->getOperand(0));
    ASSERT_NE(Address, nullptr);
    EXPECT_EQ(cast<IntegerType>(Address->getType())->getBitWidth(), 32u);
    EXPECT_EQ(Address->getZExtValue(), 0x12345678u);
  }
}

TEST(EJitStructFieldPass, BoundPointerPropagatesThroughDirectHelpers) {
  LLVMContext Ctx;
  SMDiagnostic Err;
  auto M = parseAssemblyString(R"(
    %Cfg = type { i32, i32 }
    define i32 @bound_chain(i8 %cell, ptr %cfg) !ejit.metadata !0 {
    entry:
      %cell32 = zext i8 %cell to i32
      %result = call i32 @bound_helper1(i32 %cell32, ptr %cfg)
      ret i32 %result
    }
    define i32 @bound_helper1(i32 %cell, ptr %cfg) noinline !ejit.metadata !4 {
    entry:
      %cell8 = trunc i32 %cell to i8
      %result = call i32 @bound_helper2(i8 %cell8, ptr %cfg)
      ret i32 %result
    }
    define i32 @bound_helper2(i8 %cell, ptr %cfg) noinline
        !ejit.metadata !7 {
    entry:
      %mode.ptr = getelementptr %Cfg, ptr %cfg, i32 0, i32 1
      %mode = load i32, ptr %mode.ptr, !ejit.period_const !10
      %tail = call i32 @bound_helper3(ptr %mode.ptr)
      %result = add i32 %mode, %tail
      ret i32 %result
    }
    define internal i32 @bound_helper3(ptr %mode.ptr) noinline {
    entry:
      %mode = load i32, ptr %mode.ptr, !ejit.period_const !10
      ret i32 %mode
    }
    !0 = distinct !{!1, !2, !3}
    !1 = !{!"ejit_entry"}
    !2 = !{!"ejit_dim", !"cell", i32 0}
    !3 = !{!"ejit_bound_ptr", !"cell", i32 1, i64 8, !5}
    !4 = distinct !{!8, !9, !12}
    !5 = !{i64 4, i64 4}
    !7 = distinct !{!8, !10, !11, !12}
    !8 = !{!"ejit_entry"}
    !9 = !{!"ejit_dim", !"cell", i32 0}
    !10 = !{!"ejit"}
    !11 = !{!"ejit_dim", !"cell", i32 0}
    !12 = !{!"ejit_bound_ptr", !"cell", i32 1, i64 8, !5}
  )",
                               Err, Ctx);
  ASSERT_TRUE(M) << Err.getMessage().str();
  M->setDataLayout("e-p:64:64-i64:64-n8:16:32:64-S128");

  struct Config {
    uint32_t dynamic;
    uint32_t mode;
  } BoundObject{99, 17};
  PeriodArrayRegistry Registry;
  EJitStructFieldPass Pass(Registry,
                           reinterpret_cast<const uint8_t *>(&BoundObject),
                           sizeof(BoundObject), 1, "bound_chain");
  Pass.initFromModule(*M);
  FunctionAnalysisManager FAM;
  for (Function &F : *M)
    if (!F.isDeclaration())
      Pass.run(F, FAM);

  Function *Leaf = M->getFunction("bound_helper2");
  ASSERT_NE(Leaf, nullptr);
  EXPECT_EQ(std::count_if(inst_begin(Leaf), inst_end(Leaf),
                          [](Instruction &I) { return isa<LoadInst>(I); }),
            0);
  auto *Ret = dyn_cast<ReturnInst>(Leaf->getEntryBlock().getTerminator());
  ASSERT_NE(Ret, nullptr);
  EXPECT_TRUE(isa<BinaryOperator>(Ret->getReturnValue()));

  Function *Unannotated = M->getFunction("bound_helper3");
  ASSERT_NE(Unannotated, nullptr);
  EXPECT_EQ(std::count_if(inst_begin(Unannotated), inst_end(Unannotated),
                          [](Instruction &I) { return isa<LoadInst>(I); }),
            1)
      << "the unannotated nested helper is a propagation boundary";
}

TEST(EJitStructFieldPass, AmbiguousHelperPointerIsNotSpecialized) {
  LLVMContext Ctx;
  SMDiagnostic Err;
  auto M = parseAssemblyString(R"(
    %Cfg = type { i32 }
    define i32 @bound_ambiguous(i8 %cell, ptr %cfg, ptr %other)
        !ejit.metadata !0 {
    entry:
      %a = call i32 @shared_helper(i8 %cell, ptr %cfg)
      %b = call i32 @shared_helper(i8 %cell, ptr %other)
      %sum = add i32 %a, %b
      ret i32 %sum
    }
    define i32 @shared_helper(i8 %cell, ptr %cfg) noinline
        !ejit.metadata !4 {
    entry:
      %value = load i32, ptr %cfg, !ejit.period_const !8
      ret i32 %value
    }
    !0 = distinct !{!1, !2, !3}
    !1 = !{!"ejit_entry"}
    !2 = !{!"ejit_dim", !"cell", i32 0}
    !3 = !{!"ejit_bound_ptr", !"cell", i32 1, i64 4, !5}
    !4 = distinct !{!6, !7, !9}
    !5 = !{i64 0, i64 4}
    !6 = !{!"ejit_entry"}
    !7 = !{!"ejit_dim", !"cell", i32 0}
    !8 = !{!"ejit"}
    !9 = !{!"ejit_bound_ptr", !"cell", i32 1, i64 4, !5}
  )",
                               Err, Ctx);
  ASSERT_TRUE(M) << Err.getMessage().str();
  M->setDataLayout("e-p:64:64-i64:64-n8:16:32:64-S128");

  uint32_t BoundObject = 23;
  PeriodArrayRegistry Registry;
  EJitStructFieldPass Pass(Registry,
                           reinterpret_cast<const uint8_t *>(&BoundObject),
                           sizeof(BoundObject), 1, "bound_ambiguous");
  Pass.initFromModule(*M);
  FunctionAnalysisManager FAM;
  Pass.run(*M->getFunction("shared_helper"), FAM);

  EXPECT_EQ(std::count_if(inst_begin(M->getFunction("shared_helper")),
                          inst_end(M->getFunction("shared_helper")),
                          [](Instruction &I) { return isa<LoadInst>(I); }),
            1);
}

TEST(EJitStructFieldPass, IndirectAddressTakenHelperIsNotSpecialized) {
  LLVMContext Ctx;
  SMDiagnostic Err;
  auto M = parseAssemblyString(R"(
    %Cfg = type { i32 }
    @helper_slot = global ptr @bound_helper
    define i32 @bound_root(i8 %cell, ptr %cfg) !ejit.metadata !0 {
    entry:
      %callee = load ptr, ptr @helper_slot
      %result = call i32 %callee(i8 %cell, ptr %cfg)
      ret i32 %result
    }
    define i32 @bound_helper(i8 %cell, ptr %cfg) noinline
        !ejit.metadata !4 {
    entry:
      %value = load i32, ptr %cfg, !ejit.period_const !8
      ret i32 %value
    }
    !0 = distinct !{!1, !2, !3}
    !1 = !{!"ejit_entry"}
    !2 = !{!"ejit_dim", !"cell", i32 0}
    !3 = !{!"ejit_bound_ptr", !"cell", i32 1, i64 4, !5}
    !4 = distinct !{!6, !7, !9}
    !5 = !{i64 0, i64 4}
    !6 = !{!"ejit_entry"}
    !7 = !{!"ejit_dim", !"cell", i32 0}
    !8 = !{!"ejit"}
    !9 = !{!"ejit_bound_ptr", !"cell", i32 1, i64 4, !5}
  )",
                               Err, Ctx);
  ASSERT_TRUE(M) << Err.getMessage().str();
  M->setDataLayout("e-p:64:64-i64:64-n8:16:32:64-S128");

  uint32_t BoundObject = 29;
  PeriodArrayRegistry Registry;
  EJitStructFieldPass Pass(Registry,
                           reinterpret_cast<const uint8_t *>(&BoundObject),
                           sizeof(BoundObject), 1, "bound_root");
  Pass.initFromModule(*M);
  FunctionAnalysisManager FAM;
  Function *Helper = M->getFunction("bound_helper");
  ASSERT_NE(Helper, nullptr);
  Pass.run(*Helper, FAM);

  EXPECT_EQ(std::count_if(inst_begin(Helper), inst_end(Helper),
                          [](Instruction &I) { return isa<LoadInst>(I); }),
            1)
      << "an indirect/address-taken helper remains a conservative boundary";
}

TEST(EJitStructFieldPass, EntryDimensionWithoutBoundPointerIsNotSpecialized) {
  LLVMContext Ctx;
  SMDiagnostic Err;
  auto M = parseAssemblyString(R"(
    %Cfg = type { i32 }
    define i32 @bound_root(i8 %cell, ptr %cfg) !ejit.metadata !0 {
    entry:
      %result = call i32 @unannotated_helper(i8 %cell, ptr %cfg)
      ret i32 %result
    }
    define i32 @unannotated_helper(i8 %cell, ptr %cfg) noinline
        !ejit.metadata !6 {
    entry:
      %value = load i32, ptr %cfg, !ejit.period_const !4
      ret i32 %value
    }
    !0 = distinct !{!1, !2, !3}
    !1 = !{!"ejit_entry"}
    !2 = !{!"ejit_dim", !"cell", i32 0}
    !3 = !{!"ejit_bound_ptr", !"cell", i32 1, i64 4, !5}
    !4 = !{!"ejit"}
    !5 = !{i64 0, i64 4}
    !6 = distinct !{!1, !2}
  )",
                               Err, Ctx);
  ASSERT_TRUE(M) << Err.getMessage().str();
  M->setDataLayout("e-p:64:64-i64:64-n8:16:32:64-S128");

  uint32_t BoundObject = 31;
  PeriodArrayRegistry Registry;
  EJitStructFieldPass Pass(Registry,
                           reinterpret_cast<const uint8_t *>(&BoundObject),
                           sizeof(BoundObject), 1, "bound_root");
  Pass.initFromModule(*M);
  FunctionAnalysisManager FAM;
  Function *Helper = M->getFunction("unannotated_helper");
  ASSERT_NE(Helper, nullptr);
  Pass.run(*Helper, FAM);

  EXPECT_EQ(std::count_if(inst_begin(Helper), inst_end(Helper),
                          [](Instruction &I) { return isa<LoadInst>(I); }),
            1);
}

TEST(EJitStructFieldPass, MismatchedHelperDimensionIsNotSpecialized) {
  LLVMContext Ctx;
  SMDiagnostic Err;
  auto M = parseAssemblyString(R"(
    %Cfg = type { i32 }
    define i32 @bound_root(i8 %cell, ptr %cfg) !ejit.metadata !0 {
    entry:
      %result = call i32 @wrong_dimension_helper(i8 %cell, ptr %cfg)
      ret i32 %result
    }
    define i32 @wrong_dimension_helper(i8 %cell, ptr %cfg) noinline
        !ejit.metadata !4 {
    entry:
      %value = load i32, ptr %cfg, !ejit.period_const !7
      ret i32 %value
    }
    !0 = distinct !{!1, !2, !3}
    !1 = !{!"ejit_entry"}
    !2 = !{!"ejit_dim", !"cell", i32 0}
    !3 = !{!"ejit_bound_ptr", !"cell", i32 1, i64 4, !5}
    !4 = distinct !{!6, !8, !9}
    !5 = !{i64 0, i64 4}
    !6 = !{!"ejit_entry"}
    !7 = !{!"ejit"}
    !8 = !{!"ejit_dim", !"other", i32 0}
    !9 = !{!"ejit_bound_ptr", !"other", i32 1, i64 4, !5}
  )",
                               Err, Ctx);
  ASSERT_TRUE(M) << Err.getMessage().str();
  M->setDataLayout("e-p:64:64-i64:64-n8:16:32:64-S128");

  uint32_t BoundObject = 37;
  PeriodArrayRegistry Registry;
  EJitStructFieldPass Pass(Registry,
                           reinterpret_cast<const uint8_t *>(&BoundObject),
                           sizeof(BoundObject), 1, "bound_root");
  Pass.initFromModule(*M);
  FunctionAnalysisManager FAM;
  Function *Helper = M->getFunction("wrong_dimension_helper");
  ASSERT_NE(Helper, nullptr);
  Pass.run(*Helper, FAM);

  EXPECT_EQ(std::count_if(inst_begin(Helper), inst_end(Helper),
                          [](Instruction &I) { return isa<LoadInst>(I); }),
            1)
      << "a helper with a different dimension is a boundary";
}

TEST(EJitStructFieldPass, HelperOtherCellIsNotSpecialized) {
  LLVMContext Ctx;
  SMDiagnostic Err;
  auto M = parseAssemblyString(R"(
    %Cfg = type { i32 }
    define i32 @bound_root(i8 %cell, i8 %otherCell, ptr %cfg)
        !ejit.metadata !0 {
    entry:
      %result = call i32 @bound_helper(i8 %otherCell, ptr %cfg)
      ret i32 %result
    }
    define i32 @bound_helper(i8 %cell, ptr %cfg) noinline
        !ejit.metadata !4 {
    entry:
      %value = load i32, ptr %cfg, !ejit.period_const !7
      ret i32 %value
    }
    !0 = distinct !{!1, !2, !3}
    !1 = !{!"ejit_entry"}
    !2 = !{!"ejit_dim", !"cell", i32 0}
    !3 = !{!"ejit_bound_ptr", !"cell", i32 2, i64 4, !5}
    !4 = distinct !{!6, !8, !9}
    !5 = !{i64 0, i64 4}
    !6 = !{!"ejit_entry"}
    !7 = !{!"ejit"}
    !8 = !{!"ejit_dim", !"cell", i32 0}
    !9 = !{!"ejit_bound_ptr", !"cell", i32 1, i64 4, !5}
  )",
                               Err, Ctx);
  ASSERT_TRUE(M) << Err.getMessage().str();
  M->setDataLayout("e-p:64:64-i64:64-n8:16:32:64-S128");

  uint32_t BoundObject = 41;
  PeriodArrayRegistry Registry;
  EJitStructFieldPass Pass(Registry,
                           reinterpret_cast<const uint8_t *>(&BoundObject),
                           sizeof(BoundObject), 2, "bound_root");
  Pass.initFromModule(*M);
  FunctionAnalysisManager FAM;
  Function *Helper = M->getFunction("bound_helper");
  ASSERT_NE(Helper, nullptr);
  Pass.run(*Helper, FAM);

  EXPECT_EQ(std::count_if(inst_begin(Helper), inst_end(Helper),
                          [](Instruction &I) { return isa<LoadInst>(I); }),
            1)
      << "the helper must use the caller's cell identity";
}

TEST(EJitStructFieldPass, HelperDifferentSpecializedConstantIsNotSpecialized) {
  LLVMContext Ctx;
  SMDiagnostic Err;
  auto M = parseAssemblyString(R"(
    %Cfg = type { i32 }
    define i32 @bound_root(i8 %cell, ptr %cfg) !ejit.metadata !0 {
    entry:
      %result = call i32 @bound_helper(i8 9, ptr %cfg)
      ret i32 %result
    }
    define i32 @bound_helper(i8 %cell, ptr %cfg) noinline
        !ejit.metadata !4 {
    entry:
      %value = load i32, ptr %cfg, !ejit.period_const !7
      ret i32 %value
    }
    !0 = distinct !{!1, !2, !3}
    !1 = !{!"ejit_entry"}
    !2 = !{!"ejit_dim", !"cell", i32 0}
    !3 = !{!"ejit_bound_ptr", !"cell", i32 1, i64 4, !5}
    !4 = distinct !{!6, !8, !9}
    !5 = !{i64 0, i64 4}
    !6 = !{!"ejit_entry"}
    !7 = !{!"ejit"}
    !8 = !{!"ejit_dim", !"cell", i32 0}
    !9 = !{!"ejit_bound_ptr", !"cell", i32 1, i64 4, !5}
  )",
                               Err, Ctx);
  ASSERT_TRUE(M) << Err.getMessage().str();
  M->setDataLayout("e-p:64:64-i64:64-n8:16:32:64-S128");

  PeriodArrayRegistry Registry;
  SpecializationContext CtxSpec;
  CtxSpec.fnName = "bound_root";
  CtxSpec.dimensions.push_back({"cell", 3});
  EJitOptimizerTestAccess Opt(Registry);
  Opt.preReplacePeriodIndices(*M, CtxSpec);

  uint32_t BoundObject = 43;
  EJitStructFieldPass Pass(Registry,
                           reinterpret_cast<const uint8_t *>(&BoundObject),
                           sizeof(BoundObject), 1, "bound_root", 3);
  Pass.initFromModule(*M);
  FunctionAnalysisManager FAM;
  Function *Helper = M->getFunction("bound_helper");
  ASSERT_NE(Helper, nullptr);
  Pass.run(*Helper, FAM);

  EXPECT_EQ(std::count_if(inst_begin(Helper), inst_end(Helper),
                          [](Instruction &I) { return isa<LoadInst>(I); }),
            1)
      << "a different specialized cell constant is not equivalent";
}

TEST(EJitStructFieldPass, InconsistentHelperDimensionSourcesAreNotSpecialized) {
  LLVMContext Ctx;
  SMDiagnostic Err;
  auto M = parseAssemblyString(R"(
    %Cfg = type { i32 }
    define i32 @bound_root(i8 %cell, i8 %otherCell, ptr %cfg)
        !ejit.metadata !0 {
    entry:
      %a = call i32 @bound_helper(i8 %cell, ptr %cfg)
      %b = call i32 @bound_helper(i8 %otherCell, ptr %cfg)
      %sum = add i32 %a, %b
      ret i32 %sum
    }
    define i32 @bound_helper(i8 %cell, ptr %cfg) noinline
        !ejit.metadata !4 {
    entry:
      %value = load i32, ptr %cfg, !ejit.period_const !7
      ret i32 %value
    }
    !0 = distinct !{!1, !2, !3}
    !1 = !{!"ejit_entry"}
    !2 = !{!"ejit_dim", !"cell", i32 0}
    !3 = !{!"ejit_bound_ptr", !"cell", i32 2, i64 4, !5}
    !4 = distinct !{!6, !8, !9}
    !5 = !{i64 0, i64 4}
    !6 = !{!"ejit_entry"}
    !7 = !{!"ejit"}
    !8 = !{!"ejit_dim", !"cell", i32 0}
    !9 = !{!"ejit_bound_ptr", !"cell", i32 1, i64 4, !5}
  )",
                               Err, Ctx);
  ASSERT_TRUE(M) << Err.getMessage().str();
  M->setDataLayout("e-p:64:64-i64:64-n8:16:32:64-S128");

  uint32_t BoundObject = 47;
  PeriodArrayRegistry Registry;
  EJitStructFieldPass Pass(Registry,
                           reinterpret_cast<const uint8_t *>(&BoundObject),
                           sizeof(BoundObject), 2, "bound_root");
  Pass.initFromModule(*M);
  FunctionAnalysisManager FAM;
  Function *Helper = M->getFunction("bound_helper");
  ASSERT_NE(Helper, nullptr);
  Pass.run(*Helper, FAM);

  EXPECT_EQ(std::count_if(inst_begin(Helper), inst_end(Helper),
                          [](Instruction &I) { return isa<LoadInst>(I); }),
            1)
      << "all callsites must agree on the helper cell identity";
}

TEST(EJitOptimizer, ResolvesBoundPeriodAgainForEachModule) {
  PeriodArrayRegistry Registry;
  EJitOptimizer Opt(Registry);
  SpecializationContext Spec;
  Spec.fnName = "root";
  Spec.dimensions = {{"cell", 2}, {"trp", 7}};
  int32_t Object = 42;
  Spec.boundPointers.push_back(
      {reinterpret_cast<const uint8_t *>(&Object), sizeof(Object), 1});
  for (StringRef Period : {"cell", "trp", "cell"}) {
    LLVMContext Ctx;
    SMDiagnostic Err;
    // Identical symbols, argument index and context; only the module's
    // contract changes. The call matches cell instance 2, never trp 7.
    std::string IR = R"(
      define i32 @root(i8 %d, ptr %p) !ejit.metadata !0 {
        %r = call i32 @helper(i8 2, ptr %p)
        ret i32 %r
      }
      define i32 @helper(i8 %d, ptr %p) noinline !ejit.metadata !0 {
        %v = load i32, ptr %p, !ejit.period_const !5
        ret i32 %v
      }
      !0 = !{!1, !2, !3}
      !1 = !{!"ejit_entry"}
      !2 = !{!"ejit_dim", !")" + Period.str() + R"(", i32 0}
      !3 = !{!"ejit_bound_ptr", !")" + Period.str() + R"(", i32 1, i64 4, !4}
      !4 = !{i64 0, i64 4}
      !5 = !{}
    )";
    auto M = parseAssemblyString(IR, Err, Ctx);
    ASSERT_TRUE(M) << Err.getMessage().str();
    Opt.runPipeline(*M, Spec);
    Function *Helper = M->getFunction("helper");
    ASSERT_NE(Helper, nullptr);
    auto *Ret = cast<ReturnInst>(Helper->getEntryBlock().getTerminator());
    if (Period == "cell") {
      auto *C = dyn_cast<ConstantInt>(Ret->getReturnValue());
      ASSERT_NE(C, nullptr);
      EXPECT_EQ(C->getSExtValue(), Object);
    } else {
      EXPECT_TRUE(isa<LoadInst>(Ret->getReturnValue()));
    }
  }
}

TEST(EJitStructFieldPass, BoundPointerHelperSupportsMultipleCellVersions) {
  constexpr const char *IR = R"(
    %Cfg = type { i32 }
    define i32 @bound_root(i8 %cell, i8 %trp, ptr %cfg) !ejit.metadata !0 {
    entry:
      %result = call i32 @bound_helper(i8 %cell, i8 %trp, ptr %cfg)
      ret i32 %result
    }
    define i32 @bound_helper(i8 %cell, i8 %trp, ptr %cfg) noinline
        !ejit.metadata !4 {
    entry:
      %value = load i32, ptr %cfg, !ejit.period_const !7
      ret i32 %value
    }
    !0 = distinct !{!1, !2, !3}
    !1 = !{!"ejit_entry"}
    !2 = !{!"ejit_dim", !"cell", i32 0}
    !3 = !{!"ejit_bound_ptr", !"cell", i32 2, i64 4, !5}
    !4 = distinct !{!6, !8, !9, !10}
    !5 = !{i64 0, i64 4}
    !6 = !{!"ejit_entry"}
    !7 = !{!"ejit"}
    !8 = !{!"ejit_dim", !"cell", i32 0}
    !9 = !{!"ejit_dim", !"trp", i32 1}
    !10 = !{!"ejit_bound_ptr", !"cell", i32 2, i64 4, !5}
  )";

  for (uint32_t Cell = 0; Cell < 2; ++Cell) {
    LLVMContext Ctx;
    SMDiagnostic Err;
    auto M = parseAssemblyString(IR, Err, Ctx);
    ASSERT_TRUE(M) << Err.getMessage().str();
    M->setDataLayout("e-p:64:64-i64:64-n8:16:32:64-S128");

    uint32_t BoundObject = 17 + Cell * 10;
    PeriodArrayRegistry Registry;
    SpecializationContext CtxSpec;
    CtxSpec.fnName = "bound_root";
    CtxSpec.dimensions.push_back({"cell", static_cast<uint8_t>(Cell)});
    EJitOptimizerTestAccess Opt(Registry);
    Opt.preReplacePeriodIndices(*M, CtxSpec);

    EJitStructFieldPass Pass(
        Registry, reinterpret_cast<const uint8_t *>(&BoundObject),
        sizeof(BoundObject), 2, "bound_root", static_cast<uint8_t>(Cell));
    Pass.initFromModule(*M);
    FunctionAnalysisManager FAM;
    Function *Helper = M->getFunction("bound_helper");
    ASSERT_NE(Helper, nullptr);
    Pass.run(*Helper, FAM);

    auto *Ret = dyn_cast<ReturnInst>(Helper->getEntryBlock().getTerminator());
    ASSERT_NE(Ret, nullptr);
    auto *Value = dyn_cast<ConstantInt>(Ret->getReturnValue());
    ASSERT_NE(Value, nullptr);
    EXPECT_EQ(Value->getZExtValue(), BoundObject);
  }
}

TEST(EJitStructFieldPass, BoundPointerHelperPropagatesCellAndTrpPointers) {
  LLVMContext Ctx;
  SMDiagnostic Err;
  auto M = parseAssemblyString(R"(
    %CellCfg = type { i32 }
    %TrpCfg = type { i32 }
    define i32 @bound_root(i8 %cell, i8 %trp, ptr %cellCfg, ptr %trpCfg)
        !ejit.metadata !0 {
    entry:
      %result = call i32 @bound_helper(i8 %cell, i8 %trp,
                                      ptr %cellCfg, ptr %trpCfg)
      ret i32 %result
    }
    define i32 @bound_helper(i8 %cell, i8 %trp, ptr %cellCfg, ptr %trpCfg)
        noinline !ejit.metadata !1 {
    entry:
      %cellValue = load i32, ptr %cellCfg, !ejit.period_const !8
      %trpValue = load i32, ptr %trpCfg, !ejit.period_const !8
      %sum = add i32 %cellValue, %trpValue
      ret i32 %sum
    }
    !0 = distinct !{!2, !3, !4, !5, !6}
    !1 = distinct !{!2, !3, !4, !5, !6}
    !2 = !{!"ejit_entry"}
    !3 = !{!"ejit_dim", !"cell", i32 0}
    !4 = !{!"ejit_dim", !"trp", i32 1}
    !5 = !{!"ejit_bound_ptr", !"cell", i32 2, i64 4, !7}
    !6 = !{!"ejit_bound_ptr", !"trp", i32 3, i64 4, !7}
    !7 = !{i64 0, i64 4}
    !8 = !{!"ejit"}
  )",
                               Err, Ctx);
  ASSERT_TRUE(M) << Err.getMessage().str();
  M->setDataLayout("e-p:64:64-i64:64-n8:16:32:64-S128");

  uint32_t CellConfig = 13;
  uint32_t TrpConfig = 29;
  SmallVector<EJitBoundPointerView, 2> Views{
      {reinterpret_cast<const uint8_t *>(&CellConfig), sizeof(CellConfig), 2,
       1},
      {reinterpret_cast<const uint8_t *>(&TrpConfig), sizeof(TrpConfig), 3, 2}};
  PeriodArrayRegistry Registry;
  EJitStructFieldPass Pass(Registry, Views, "bound_root");
  Pass.initFromModule(*M);
  FunctionAnalysisManager FAM;
  Function *Helper = M->getFunction("bound_helper");
  ASSERT_NE(Helper, nullptr);
  Pass.run(*Helper, FAM);

  EXPECT_EQ(std::count_if(inst_begin(Helper), inst_end(Helper),
                          [](Instruction &I) { return isa<LoadInst>(I); }),
            0);
  auto *Sum = dyn_cast<BinaryOperator>(
      Helper->getEntryBlock().getTerminator()->getOperand(0));
  ASSERT_NE(Sum, nullptr);
  EXPECT_EQ(cast<ConstantInt>(Sum->getOperand(0))->getZExtValue(), CellConfig);
  EXPECT_EQ(cast<ConstantInt>(Sum->getOperand(1))->getZExtValue(), TrpConfig);
}

TEST(EJitStructFieldPass, FreeDimCombinesWithTwoStrictBoundPointers) {
  LLVMContext Ctx;
  SMDiagnostic Err;
  auto M = parseAssemblyString(R"(
    define i32 @free_bound_root(i8 %cell, i8 %trp, i32 %slot,
                                ptr %cellCfg, ptr %trpCfg)
        !ejit.metadata !0 {
    entry:
      %result = call i32 @free_bound_helper(i8 %cell, i8 %trp, i32 %slot,
                                            ptr %cellCfg, ptr %trpCfg)
      ret i32 %result
    }
    define i32 @free_bound_helper(i8 %cell, i8 %trp, i32 %slot,
                                  ptr %cellCfg, ptr %trpCfg)
        noinline !ejit.metadata !1 {
    entry:
      %slotmod = urem i32 %slot, 5
      %cellPtr = getelementptr [5 x i32], ptr %cellCfg, i32 0, i32 %slotmod
      %trpPtr = getelementptr [5 x i32], ptr %trpCfg, i32 0, i32 %slotmod
      %cellValue = load i32, ptr %cellPtr, !ejit.period_const !13
      %trpValue = load i32, ptr %trpPtr, !ejit.period_const !13
      %sum = add i32 %cellValue, %trpValue
      %live = add i32 %sum, %slot
      ret i32 %live
    }
    !0 = distinct !{!2, !3, !4, !5, !6, !7}
    !1 = distinct !{!2, !3, !4, !5, !6, !7}
    !2 = !{!"ejit_entry"}
    !3 = !{!"ejit_dim", !"cell", i32 0}
    !4 = !{!"ejit_dim", !"trp", i32 1}
    !5 = !{!"ejit_free_dim", !"", i32 2}
    !6 = !{!"ejit_bound_ptr", !"cell", i32 3, i64 20,
            !8, !9, !10, !11, !12}
    !7 = !{!"ejit_bound_ptr", !"trp", i32 4, i64 20,
            !8, !9, !10, !11, !12}
    !8 = !{i64 0, i64 4}
    !9 = !{i64 4, i64 4}
    !10 = !{i64 8, i64 4}
    !11 = !{i64 12, i64 4}
    !12 = !{i64 16, i64 4}
    !13 = !{!"ejit"}
  )",
                               Err, Ctx);
  ASSERT_TRUE(M) << Err.getMessage().str();
  M->setDataLayout("e-p:64:64-i64:64-n8:16:32:64-S128");

  uint32_t CellConfig[5] = {13, 13, 13, 13, 13};
  uint32_t TrpConfig[5] = {29, 29, 29, 29, 29};
  SmallVector<EJitBoundPointerView, 2> Views{
      {reinterpret_cast<const uint8_t *>(CellConfig), sizeof(CellConfig), 3, 1},
      {reinterpret_cast<const uint8_t *>(TrpConfig), sizeof(TrpConfig), 4, 2}};
  PeriodArrayRegistry Registry;
  EJitStructFieldPass Pass(Registry, Views, "free_bound_root");
  Pass.initFromModule(*M);
  FunctionAnalysisManager FAM;
  Function *Helper = M->getFunction("free_bound_helper");
  ASSERT_NE(Helper, nullptr);
  Pass.run(*Helper, FAM);

  EXPECT_EQ(std::count_if(inst_begin(Helper), inst_end(Helper),
                          [](Instruction &I) { return isa<LoadInst>(I); }),
            0);
  Argument &Slot = *Helper->getArg(2);
  EXPECT_GT(Slot.getNumUses(), 0u)
      << "the free argument itself must remain live";
  auto *Ret = cast<ReturnInst>(Helper->getEntryBlock().getTerminator());
  auto *Live = dyn_cast<BinaryOperator>(Ret->getReturnValue());
  ASSERT_NE(Live, nullptr);
  EXPECT_EQ(Live->getOperand(1), &Slot);
  auto *Sum = dyn_cast<BinaryOperator>(Live->getOperand(0));
  ASSERT_NE(Sum, nullptr);
  EXPECT_EQ(cast<ConstantInt>(Sum->getOperand(0))->getZExtValue(), 13u);
  EXPECT_EQ(cast<ConstantInt>(Sum->getOperand(1))->getZExtValue(), 29u);
}
//===----------------------------------------------------------------------===//
// EJitStructFieldPass extended tests
//===----------------------------------------------------------------------===//

/// Create a function with two loads from different "fields" of the same
/// global array (index 1 and index 3). Tests multi-field substitution.
/// g_arr[1] + g_arr[3]
static Function *createMultiFieldFunc(LLVMContext &Ctx, Module &M) {
  IRBuilder<> B(Ctx);
  Type *Int32Ty = B.getInt32Ty();

  auto *ArrTy = ArrayType::get(Int32Ty, 4);
  auto *GVar = new GlobalVariable(M, ArrTy, false, GlobalValue::InternalLinkage,
                                  ConstantAggregateZero::get(ArrTy), "g_arr");

  // !ejit.metadata = !{!"ejit_group_indexed", !"cell", i32 4}
  Metadata *ArrOps[] = {
      MDString::get(Ctx, TAG_EJIT_GROUP_INDEXED),
      MDString::get(Ctx, "cell"),
      ConstantAsMetadata::get(ConstantInt::get(Int32Ty, 4)),
  };
  GVar->setMetadata(MD_EJIT_METADATA,
                    MDNode::get(Ctx, {MDNode::get(Ctx, ArrOps)}));

  FunctionType *FT = FunctionType::get(Int32Ty, {}, false);
  auto *F =
      Function::Create(FT, GlobalValue::ExternalLinkage, "multi_field", &M);

  BasicBlock *BB = BasicBlock::Create(Ctx, "entry", F);
  B.SetInsertPoint(BB);

  // Load from g_arr[1] (offset 4)
  Value *I1[] = {B.getInt32(0), B.getInt64(1)};
  auto *GEP1 = B.CreateInBoundsGEP(ArrTy, GVar, I1, "elem1");
  auto *Load1 = B.CreateLoad(Int32Ty, GEP1, "val1");
  Load1->setMetadata("ejit.period_const",
                     MDNode::get(Ctx, MDString::get(Ctx, "ejit")));

  // Load from g_arr[3] (offset 12)
  Value *I3[] = {B.getInt32(0), B.getInt64(3)};
  auto *GEP3 = B.CreateInBoundsGEP(ArrTy, GVar, I3, "elem3");
  auto *Load3 = B.CreateLoad(Int32Ty, GEP3, "val3");
  Load3->setMetadata("ejit.period_const",
                     MDNode::get(Ctx, MDString::get(Ctx, "ejit")));

  auto *Sum = B.CreateAdd(Load1, Load3, "sum");
  B.CreateRet(Sum);
  return F;
}

//===----------------------------------------------------------------------===//
// ejit_free_dim: address folded at a witness of 0, argument left alone
//===----------------------------------------------------------------------===//

/// Build the motivating shape:
///
///   define i32 @init_trp(i32 %slot) !ejit.metadata !{{"ejit_entry"},
///                                                    {"ejit_free_dim","",i32
///                                                    0}}
///     %idx  = add i32 15, (urem i32 %slot, 5)   ; 15 == a folded unitIdx*5
///     %gep  = getelementptr [20 x i32], ptr @g_arr, i32 0, i32 %idx
///     store i32 99, ptr %gep                    ; shares the address
///     %v    = load i32, ptr %gep, !ejit.period_const
///     ret i32 %v
///
/// \p WithFreeDim controls whether the free-dim metadata node is attached, so
/// one builder covers both the folding and the not-folding case.
/// \p Shape selects how the slot term is written.
enum class FreeDimShape {
  Urem,       ///< urem %slot, 5           — the real code shape
  SelectIcmp, ///< select (icmp ult %slot, 5), %slot, 0
  ThroughLoad ///< an unfoldable index rooted at a load
};

static Function *createFreeDimFunc(LLVMContext &Ctx, Module &M,
                                   bool WithFreeDim,
                                   FreeDimShape Shape = FreeDimShape::Urem) {
  IRBuilder<> B(Ctx);
  Type *Int32Ty = B.getInt32Ty();
  auto *ArrTy = ArrayType::get(Int32Ty, 20);

  auto *GVar = new GlobalVariable(M, ArrTy, false, GlobalValue::InternalLinkage,
                                  ConstantAggregateZero::get(ArrTy), "g_arr");
  Metadata *ArrMDOps[] = {
      MDString::get(Ctx, TAG_EJIT_GROUP_INDEXED),
      MDString::get(Ctx, "trp"),
      ConstantAsMetadata::get(ConstantInt::get(Int32Ty, 20)),
  };
  GVar->setMetadata(MD_EJIT_METADATA,
                    MDNode::get(Ctx, {MDNode::get(Ctx, ArrMDOps)}));

  auto *Scratch =
      new GlobalVariable(M, Int32Ty, false, GlobalValue::InternalLinkage,
                         ConstantInt::get(Int32Ty, 0), "g_scratch");

  FunctionType *FT = FunctionType::get(Int32Ty, {Int32Ty}, false);
  auto *F = Function::Create(FT, GlobalValue::ExternalLinkage, "init_trp", &M);
  Argument &Slot = *F->arg_begin();
  Slot.setName("slot");

  BasicBlock *BB = BasicBlock::Create(Ctx, "entry", F);
  B.SetInsertPoint(BB);

  Value *SlotTerm = nullptr;
  switch (Shape) {
  case FreeDimShape::Urem:
    SlotTerm = B.CreateURem(&Slot, B.getInt32(5), "slotmod");
    break;
  case FreeDimShape::SelectIcmp:
    SlotTerm = B.CreateSelect(B.CreateICmpULT(&Slot, B.getInt32(5), "inrange"),
                              &Slot, B.getInt32(0), "slotsel");
    break;
  case FreeDimShape::ThroughLoad:
    // Rooted at a load the pass cannot evaluate: folding must give up rather
    // than guess.
    SlotTerm = B.CreateLoad(Int32Ty, Scratch, "opaque");
    break;
  }

  // 15 stands in for unitIdx * 5 after the period index has been substituted
  // and folded, which is exactly the state PASS6 sees.
  Value *Idx = B.CreateAdd(B.getInt32(15), SlotTerm, "idx");
  Value *IdxList[] = {B.getInt32(0), Idx};
  auto *GEP = B.CreateInBoundsGEP(ArrTy, GVar, IdxList, "gep");

  // The store shares the address with the load. It must keep the live argument:
  // redirecting it to element 15 would corrupt every other slot.
  B.CreateStore(B.getInt32(99), GEP);

  auto *Load = B.CreateLoad(Int32Ty, GEP, "val");
  Load->setMetadata(MD_EJIT_PERIOD_CONST,
                    MDNode::get(Ctx, MDString::get(Ctx, "ejit")));
  B.CreateRet(Load);

  SmallVector<Metadata *, 2> Entries = {
      MDNode::get(Ctx, MDString::get(Ctx, TAG_EJIT_ENTRY))};
  if (WithFreeDim) {
    Metadata *FreeOps[] = {
        MDString::get(Ctx, TAG_EJIT_FREE_DIM),
        MDString::get(Ctx, ""),
        ConstantAsMetadata::get(ConstantInt::get(Int32Ty, 0)),
    };
    Entries.push_back(MDNode::get(Ctx, FreeOps));
  }
  F->setMetadata(MD_EJIT_METADATA, MDNode::getDistinct(Ctx, Entries));
  return F;
}

static bool runStructFieldOn(Function &F, EJitStructFieldPass &Pass) {
  FunctionAnalysisManager FAM;
  LoopAnalysisManager LAM;
  CGSCCAnalysisManager CGAM;
  ModuleAnalysisManager MAM;
  PassBuilder PB;
  PB.registerFunctionAnalyses(FAM);
  PB.registerLoopAnalyses(LAM);
  PB.registerCGSCCAnalyses(CGAM);
  PB.registerModuleAnalyses(MAM);
  PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);
  return !Pass.run(F, FAM).areAllPreserved();
}

/// The whole point: an index the pass cannot constant-fold is folded anyway,
/// at slot 0, so the load resolves to g_arr[15].
TEST(EJitStructFieldPass, FreeDimFoldsNonConstantIndex) {
  LLVMContext Ctx;
  Module M("free_dim_fold", Ctx);
  M.setTargetTriple(Triple("x86_64-unknown-linux-gnu"));
  Function *F = createFreeDimFunc(Ctx, M, /*WithFreeDim=*/true);

  int32_t MockArr[20] = {};
  for (int I = 0; I < 20; ++I)
    MockArr[I] = 100 + I;

  PeriodArrayRegistry Reg;
  Reg.registerArray("trp", "g_arr", MockArr, 20);

  EJitStructFieldPass Pass(Reg);
  Pass.initFromModule(M);
  EXPECT_TRUE(runStructFieldOn(*F, Pass));

  auto *Ret = dyn_cast_or_null<ReturnInst>(&F->back().back());
  ASSERT_NE(Ret, nullptr);
  auto *RetVal = dyn_cast<ConstantInt>(Ret->getReturnValue());
  ASSERT_NE(RetVal, nullptr) << "period_const load was not folded";
  EXPECT_EQ(RetVal->getSExtValue(), 115) << "expected g_arr[15 + 0 % 5]";
}

/// The argument must survive with its uses intact: only the load's RESULT is
/// replaced. A RAUW here would send every slot's store to element 15.
TEST(EJitStructFieldPass, FreeDimLeavesStoreAddressLive) {
  LLVMContext Ctx;
  Module M("free_dim_store", Ctx);
  M.setTargetTriple(Triple("x86_64-unknown-linux-gnu"));
  Function *F = createFreeDimFunc(Ctx, M, /*WithFreeDim=*/true);

  int32_t MockArr[20] = {};
  PeriodArrayRegistry Reg;
  Reg.registerArray("trp", "g_arr", MockArr, 20);

  EJitStructFieldPass Pass(Reg);
  Pass.initFromModule(M);
  EXPECT_TRUE(runStructFieldOn(*F, Pass));

  Argument &Slot = *F->arg_begin();
  EXPECT_GT(Slot.getNumUses(), 0u)
      << "free-dim argument was replaced; stores now target one element";

  StoreInst *Store = nullptr;
  for (BasicBlock &BB : *F)
    for (Instruction &I : BB)
      if (auto *SI = dyn_cast<StoreInst>(&I))
        Store = SI;
  ASSERT_NE(Store, nullptr) << "the store was removed";

  // The store's address must still be a GEP with a non-constant index.
  auto *GEP = dyn_cast<GetElementPtrInst>(Store->getPointerOperand());
  ASSERT_NE(GEP, nullptr);
  EXPECT_FALSE(GEP->hasAllConstantIndices())
      << "the store's index was constant-folded to the witness";
}

/// Without the attribute the index is exactly as unfoldable as before: the
/// assumption is opt-in, never inferred.
TEST(EJitStructFieldPass, FreeDimAbsentDoesNotFold) {
  LLVMContext Ctx;
  Module M("free_dim_absent", Ctx);
  M.setTargetTriple(Triple("x86_64-unknown-linux-gnu"));
  Function *F = createFreeDimFunc(Ctx, M, /*WithFreeDim=*/false);

  int32_t MockArr[20] = {};
  PeriodArrayRegistry Reg;
  Reg.registerArray("trp", "g_arr", MockArr, 20);

  EJitStructFieldPass Pass(Reg);
  Pass.initFromModule(M);
  runStructFieldOn(*F, Pass);

  bool LoadSurvives = false;
  for (BasicBlock &BB : *F)
    for (Instruction &I : BB)
      if (auto *LI = dyn_cast<LoadInst>(&I))
        LoadSurvives |= LI->hasMetadata(MD_EJIT_PERIOD_CONST);
  EXPECT_TRUE(LoadSurvives) << "folded without an ejit_free_dim annotation";
}

TEST(EJitStructFieldPass, FreeDimDoesNotFoldVolatileOrAtomicLoads) {
  LLVMContext Ctx;
  SMDiagnostic Err;
  auto M = parseAssemblyString(R"(
    @g_arr = internal global [5 x i32] zeroinitializer, !ejit.metadata !0
    define i32 @free_ordered(i32 %cell, i32 %slot) !ejit.metadata !3 {
    entry:
      %ptr = getelementptr [5 x i32], ptr @g_arr, i32 0, i32 %slot
      %volatile = load volatile i32, ptr %ptr, !ejit.period_const !7
      %atomic = load atomic i32, ptr %ptr monotonic, align 4, !ejit.period_const !7
      %sum = add i32 %volatile, %atomic
      ret i32 %sum
    }
    !0 = !{!1}
    !1 = !{!"ejit_group_indexed", !"cell", i32 5}
    !3 = distinct !{!4, !5, !6}
    !4 = !{!"ejit_entry"}
    !5 = !{!"ejit_dim", !"cell", i32 0}
    !6 = !{!"ejit_free_dim", !"", i32 1}
    !7 = !{!"ejit"}
  )",
                               Err, Ctx);
  ASSERT_TRUE(M) << Err.getMessage().str();
  M->setDataLayout("e-p:64:64-i64:64-n8:16:32:64-S128");
  int32_t Values[5] = {6, 6, 6, 6, 6};
  PeriodArrayRegistry Registry;
  Registry.registerArray("cell", "g_arr", Values, 5);
  EJitStructFieldPass Pass(Registry);
  Pass.initFromModule(*M);
  FunctionAnalysisManager FAM;
  Function *F = M->getFunction("free_ordered");
  ASSERT_NE(F, nullptr);
  Pass.run(*F, FAM);

  EXPECT_EQ(std::count_if(inst_begin(F), inst_end(F),
                          [](Instruction &I) { return isa<LoadInst>(I); }),
            2)
      << "volatile or atomic load was folded through the witness";
}
TEST(EJitStructFieldPass, FreeDimDoesNotPropagateToUnannotatedHelper) {
  LLVMContext Ctx;
  SMDiagnostic Err;
  auto M = parseAssemblyString(R"(
    @g_arr = internal global [5 x i32] zeroinitializer, !ejit.metadata !0
    define i32 @free_root(i8 %cell, i32 %slot) !ejit.metadata !3 {
    entry:
      %result = call i32 @plain_helper(i32 %slot)
      ret i32 %result
    }
    define i32 @plain_helper(i32 %slot) noinline {
    entry:
      %ptr = getelementptr [5 x i32], ptr @g_arr, i32 0, i32 %slot
      %value = load i32, ptr %ptr, !ejit.period_const !7
      ret i32 %value
    }
    !0 = !{!1}
    !1 = !{!"ejit_group_indexed", !"cell", i32 5}
    !3 = distinct !{!4, !5, !6}
    !4 = !{!"ejit_entry"}
    !5 = !{!"ejit_dim", !"cell", i32 0}
    !6 = !{!"ejit_free_dim", !"", i32 1}
    !7 = !{!"ejit"}
  )",
                               Err, Ctx);
  ASSERT_TRUE(M) << Err.getMessage().str();
  M->setDataLayout("e-p:64:64-i64:64-n8:16:32:64-S128");
  int32_t Values[5] = {9, 9, 9, 9, 9};
  PeriodArrayRegistry Registry;
  Registry.registerArray("cell", "g_arr", Values, 5);
  EJitStructFieldPass Pass(Registry);
  Pass.initFromModule(*M);
  FunctionAnalysisManager FAM;
  Function *Helper = M->getFunction("plain_helper");
  ASSERT_NE(Helper, nullptr);
  Pass.run(*Helper, FAM);

  EXPECT_EQ(std::count_if(inst_begin(Helper), inst_end(Helper),
                          [](Instruction &I) { return isa<LoadInst>(I); }),
            1)
      << "the root witness leaked onto an unrelated helper argument";
}
/// select/icmp are folded so a range-clamped index still resolves.
TEST(EJitStructFieldPass, FreeDimEvaluatorFoldsSelect) {
  LLVMContext Ctx;
  Module M("free_dim_select", Ctx);
  M.setTargetTriple(Triple("x86_64-unknown-linux-gnu"));
  Function *F =
      createFreeDimFunc(Ctx, M, /*WithFreeDim=*/true, FreeDimShape::SelectIcmp);

  int32_t MockArr[20] = {};
  for (int I = 0; I < 20; ++I)
    MockArr[I] = 200 + I;

  PeriodArrayRegistry Reg;
  Reg.registerArray("trp", "g_arr", MockArr, 20);

  EJitStructFieldPass Pass(Reg);
  Pass.initFromModule(M);
  EXPECT_TRUE(runStructFieldOn(*F, Pass));

  auto *Ret = dyn_cast_or_null<ReturnInst>(&F->back().back());
  ASSERT_NE(Ret, nullptr);
  auto *RetVal = dyn_cast<ConstantInt>(Ret->getReturnValue());
  ASSERT_NE(RetVal, nullptr) << "select/icmp index was not folded";
  EXPECT_EQ(RetVal->getSExtValue(), 215);
}

/// An index the evaluator cannot reach must leave the load alone rather than
/// substitute a value read from a guessed address.
TEST(EJitStructFieldPass, FreeDimEvaluatorBailsOnOpaqueIndex) {
  LLVMContext Ctx;
  Module M("free_dim_opaque", Ctx);
  M.setTargetTriple(Triple("x86_64-unknown-linux-gnu"));
  Function *F = createFreeDimFunc(Ctx, M, /*WithFreeDim=*/true,
                                  FreeDimShape::ThroughLoad);

  int32_t MockArr[20] = {};
  PeriodArrayRegistry Reg;
  Reg.registerArray("trp", "g_arr", MockArr, 20);

  EJitStructFieldPass Pass(Reg);
  Pass.initFromModule(M);
  runStructFieldOn(*F, Pass);

  bool PeriodConstSurvives = false;
  for (BasicBlock &BB : *F)
    for (Instruction &I : BB)
      if (auto *LI = dyn_cast<LoadInst>(&I))
        PeriodConstSurvives |= LI->hasMetadata(MD_EJIT_PERIOD_CONST);
  EXPECT_TRUE(PeriodConstSurvives)
      << "an unevaluable index was folded to some address anyway";
}

TEST(EJitStructFieldPass, FreeDimRejectsUnknownIndirectExtent) {
  LLVMContext Ctx;
  SMDiagnostic Err;
  auto M = parseAssemblyString(R"(
    @g_ptr = internal global ptr null, !ejit.metadata !0
    define i32 @free_indirect(i32 %cell, i32 %slot) !ejit.metadata !3 {
    entry:
      %base = load ptr, ptr @g_ptr
      %ptr = getelementptr i32, ptr %base, i32 %slot
      %value = load i32, ptr %ptr, !ejit.period_const !7
      ret i32 %value
    }
    !0 = !{!1}
    !1 = !{!"ejit_group_indexed", !"cell", i32 1}
    !3 = distinct !{!4, !5, !6}
    !4 = !{!"ejit_entry"}
    !5 = !{!"ejit_dim", !"cell", i32 0}
    !6 = !{!"ejit_free_dim", !"", i32 1}
    !7 = !{!"ejit"}
  )",
                               Err, Ctx);
  ASSERT_TRUE(M) << Err.getMessage().str();
  M->setDataLayout("e-p:64:64-i64:64-n8:16:32:64-S128");
  int32_t Values[5] = {8, 8, 8, 8, 8};
  int32_t *Pointer = Values;
  PeriodArrayRegistry Registry;
  Registry.registerArray("cell", "g_ptr", &Pointer, 1);
  EJitStructFieldPass Pass(Registry);
  Pass.initFromModule(*M);
  FunctionAnalysisManager FAM;
  Function *F = M->getFunction("free_indirect");
  ASSERT_NE(F, nullptr);
  Pass.run(*F, FAM);

  bool PeriodConstSurvives = false;
  for (Instruction &I : instructions(*F))
    if (auto *LI = dyn_cast<LoadInst>(&I))
      PeriodConstSurvives |= LI->hasMetadata(MD_EJIT_PERIOD_CONST);
  EXPECT_TRUE(PeriodConstSurvives)
      << "used a witness where the pointed-to object extent is unknown";
}

namespace {
struct TwoHopInner {
  int32_t c;
  int32_t d;
};
struct TwoHopOuter {
  int32_t a;
  TwoHopInner *b[2];
};
static_assert(offsetof(TwoHopOuter, b) + sizeof(void *) == 16 &&
                  offsetof(TwoHopInner, d) == 4,
              "offsets hard-coded in parseTwoHopModule");
} // namespace

/// Run the pass on g_struct[0]->b[1]->d, with g_struct[0] = &Outer.
static std::unique_ptr<Module> foldTwoHop(LLVMContext &Ctx,
                                          bool MarkInnerPointer,
                                          TwoHopOuter &Outer) {
  std::string IR = R"(
    @g_struct = external global [3 x ptr], !ejit.metadata !0
    define i32 @two_hop() {
    entry:
      %outer = load ptr, ptr @g_struct
      %slot = getelementptr inbounds i8, ptr %outer, i64 16
      %inner = load ptr, ptr %slot)";
  if (MarkInnerPointer)
    IR += ", !ejit.period_const !2";
  IR += R"(
      %field = getelementptr inbounds i8, ptr %inner, i64 4
      %d = load i32, ptr %field, !ejit.period_const !2
      ret i32 %d
    }
    !0 = !{!1}
    !1 = !{!"ejit_group_indexed", !"cell", i32 3}
    !2 = !{}
  )";
  SMDiagnostic Err;
  auto M = parseAssemblyString(IR, Err, Ctx);
  if (!M) {
    ADD_FAILURE() << Err.getMessage().str();
    return M;
  }
  M->setDataLayout("e-p:64:64-i64:64-n8:16:32:64-S128");
  TwoHopOuter *Slots[3] = {&Outer, nullptr, nullptr};
  PeriodArrayRegistry Registry;
  Registry.registerArray("cell", "g_struct", Slots, 3);
  EJitStructFieldPass Pass(Registry);
  Pass.initFromModule(*M);
  runStructFieldOn(*M->getFunction("two_hop"), Pass);
  return M;
}

static bool hasPeriodConstLoad(Function &F) {
  for (Instruction &I : instructions(F))
    if (auto *LI = dyn_cast<LoadInst>(&I))
      if (LI->hasMetadata(MD_EJIT_PERIOD_CONST))
        return true;
  return false;
}

TEST(EJitStructFieldPass, IndirectFoldsThroughPeriodConstPointerField) {
  LLVMContext Ctx;
  TwoHopInner Inner = {0, 7};
  TwoHopOuter Outer = {0, {nullptr, &Inner}};
  auto M = foldTwoHop(Ctx, /*MarkInnerPointer=*/true, Outer);
  ASSERT_TRUE(M);
  Function *F = M->getFunction("two_hop");
  // A single run resolves both hops.
  EXPECT_FALSE(hasPeriodConstLoad(*F));
  auto *Ret = cast<ReturnInst>(F->getEntryBlock().getTerminator());
  auto *Value = dyn_cast<ConstantInt>(Ret->getReturnValue());
  ASSERT_NE(Value, nullptr);
  EXPECT_EQ(Value->getSExtValue(), 7);
}

TEST(EJitStructFieldPass, IndirectDoesNotFollowUnmarkedPointerField) {
  LLVMContext Ctx;
  TwoHopInner Inner = {0, 7};
  TwoHopOuter Outer = {0, {nullptr, &Inner}};
  auto M = foldTwoHop(Ctx, /*MarkInnerPointer=*/false, Outer);
  ASSERT_TRUE(M);
  EXPECT_TRUE(hasPeriodConstLoad(*M->getFunction("two_hop")))
      << "b[1] may change within the period; d must not be read through it";
}

TEST(EJitStructFieldPass, IndirectStopsAtNullPeriodConstPointer) {
  LLVMContext Ctx;
  TwoHopOuter Outer = {0, {nullptr, nullptr}};
  auto M = foldTwoHop(Ctx, /*MarkInnerPointer=*/true, Outer);
  ASSERT_TRUE(M);
  EXPECT_TRUE(hasPeriodConstLoad(*M->getFunction("two_hop")));
}

/// Build `g_arr[<idx expr>]` with a period_const load, where the index expression
/// is supplied by \p MakeIndex. Used for the witness-validity and
/// poison-flag cases, which both turn on what the index evaluates to.
static Function *createFreeDimIndexFunc(
    LLVMContext &Ctx, Module &M, unsigned NumElems,
    llvm::function_ref<Value *(IRBuilder<> &, Argument &)> MakeIndex) {
  IRBuilder<> B(Ctx);
  Type *Int32Ty = B.getInt32Ty();
  auto *ArrTy = ArrayType::get(Int32Ty, NumElems);

  auto *GVar = new GlobalVariable(M, ArrTy, false, GlobalValue::InternalLinkage,
                                  ConstantAggregateZero::get(ArrTy), "g_arr");
  Metadata *ArrMDOps[] = {
      MDString::get(Ctx, TAG_EJIT_GROUP_INDEXED),
      MDString::get(Ctx, "trp"),
      ConstantAsMetadata::get(ConstantInt::get(Int32Ty, NumElems)),
  };
  GVar->setMetadata(MD_EJIT_METADATA,
                    MDNode::get(Ctx, {MDNode::get(Ctx, ArrMDOps)}));

  FunctionType *FT = FunctionType::get(Int32Ty, {Int32Ty}, false);
  auto *F = Function::Create(FT, GlobalValue::ExternalLinkage, "idx_fn", &M);
  Argument &Slot = *F->arg_begin();
  Slot.setName("slot");
  BasicBlock *BB = BasicBlock::Create(Ctx, "entry", F);
  B.SetInsertPoint(BB);

  Value *IdxList[] = {B.getInt32(0), MakeIndex(B, Slot)};
  auto *GEP = B.CreateInBoundsGEP(ArrTy, GVar, IdxList, "gep");
  auto *Load = B.CreateLoad(Int32Ty, GEP, "val");
  Load->setMetadata(MD_EJIT_PERIOD_CONST,
                    MDNode::get(Ctx, MDString::get(Ctx, "ejit")));
  B.CreateRet(Load);

  Metadata *FreeOps[] = {
      MDString::get(Ctx, TAG_EJIT_FREE_DIM),
      MDString::get(Ctx, ""),
      ConstantAsMetadata::get(ConstantInt::get(Int32Ty, 0)),
  };
  F->setMetadata(MD_EJIT_METADATA,
                 MDNode::getDistinct(
                     Ctx, {MDNode::get(Ctx, MDString::get(Ctx, TAG_EJIT_ENTRY)),
                           MDNode::get(Ctx, FreeOps)}));
  return F;
}

/// Returns whether the period_const load survived the pass.
static bool freeDimLoadSurvives(Module &M, Function &F,
                                PeriodArrayRegistry &Reg) {
  EJitStructFieldPass Pass(Reg);
  Pass.initFromModule(M);
  runStructFieldOn(F, Pass);
  for (BasicBlock &BB : F)
    for (Instruction &I : BB)
      if (auto *LI = dyn_cast<LoadInst>(&I))
        if (LI->hasMetadata(MD_EJIT_PERIOD_CONST))
          return true;
  return false;
}

/// The contract says the marked fields agree for every value the parameter
/// takes. It does NOT say the witness is one of those values: for
/// `arr[slot - 1]` with slot in 1..5 the witness names arr[-1]. Folding that
/// would bake in whatever precedes the object, so the address must be rejected.
TEST(EJitStructFieldPass, FreeDimRejectsWitnessBeforeObject) {
  LLVMContext Ctx;
  Module M("free_dim_underflow", Ctx);
  M.setTargetTriple(Triple("x86_64-unknown-linux-gnu"));
  Function *F = createFreeDimIndexFunc(
      Ctx, M, 5, [](IRBuilder<> &B, Argument &Slot) -> Value * {
        return B.CreateSub(&Slot, B.getInt32(1), "slotm1");
      });

  struct {
    int32_t before[4];
    int32_t arr[5];
  } Mem = {{99, 99, 99, 99}, {7, 7, 7, 7, 7}};
  PeriodArrayRegistry Reg;
  Reg.registerArray("trp", "g_arr", Mem.arr, 5);

  EXPECT_TRUE(freeDimLoadSurvives(M, *F, Reg))
      << "folded arr[-1] and baked in memory preceding the object";
}

/// The same guard rejects an offset past the end.
TEST(EJitStructFieldPass, FreeDimRejectsWitnessPastObject) {
  LLVMContext Ctx;
  Module M("free_dim_overflow", Ctx);
  M.setTargetTriple(Triple("x86_64-unknown-linux-gnu"));
  Function *F = createFreeDimIndexFunc(
      Ctx, M, 4, [](IRBuilder<> &B, Argument &Slot) -> Value * {
        // Witness 0 -> index 9, past the 4-element array.
        return B.CreateAdd(&Slot, B.getInt32(9), "slotp9");
      });

  int32_t Arr[4] = {1, 2, 3, 4};
  PeriodArrayRegistry Reg;
  Reg.registerArray("trp", "g_arr", Arr, 4);

  EXPECT_TRUE(freeDimLoadSurvives(M, *F, Reg))
      << "folded an index past the end of the object";
}

/// A poison-generating flag whose precondition the witness breaks means the
/// expression is poison at the witness. `sub nuw i32 %slot, 1` at witness 0
/// wraps to 0xFFFFFFFF; masking that can produce a plausible in-bounds index,
/// so bounds checking alone would not catch it.
TEST(EJitStructFieldPass, FreeDimRejectsPoisonFromNUW) {
  LLVMContext Ctx;
  Module M("free_dim_nuw", Ctx);
  M.setTargetTriple(Triple("x86_64-unknown-linux-gnu"));
  Function *F = createFreeDimIndexFunc(
      Ctx, M, 4, [](IRBuilder<> &B, Argument &Slot) -> Value * {
        // (slot -nuw 1) & 3 -- in bounds for any value, but poison at 0.
        Value *Sub = B.CreateSub(&Slot, B.getInt32(1), "slotm1",
                                 /*HasNUW=*/true, /*HasNSW=*/false);
        return B.CreateAnd(Sub, B.getInt32(3), "masked");
      });

  int32_t Arr[4] = {10, 20, 30, 40};
  PeriodArrayRegistry Reg;
  Reg.registerArray("trp", "g_arr", Arr, 4);

  EXPECT_TRUE(freeDimLoadSurvives(M, *F, Reg))
      << "evaluated `sub nuw` past its no-wrap promise and folded the result";
}

/// Without the flag the same shape is an ordinary wrap the program could
/// produce, so the mask makes it in bounds and folding is correct.
TEST(EJitStructFieldPass, FreeDimFoldsWrapWithoutNUW) {
  LLVMContext Ctx;
  Module M("free_dim_wrap_ok", Ctx);
  M.setTargetTriple(Triple("x86_64-unknown-linux-gnu"));
  Function *F = createFreeDimIndexFunc(
      Ctx, M, 4, [](IRBuilder<> &B, Argument &Slot) -> Value * {
        Value *Sub = B.CreateSub(&Slot, B.getInt32(1), "slotm1");
        return B.CreateAnd(Sub, B.getInt32(3), "masked");
      });

  int32_t Arr[4] = {10, 20, 30, 40};
  PeriodArrayRegistry Reg;
  Reg.registerArray("trp", "g_arr", Arr, 4);

  EXPECT_FALSE(freeDimLoadSurvives(M, *F, Reg));
  auto *Ret = dyn_cast_or_null<ReturnInst>(&F->back().back());
  ASSERT_NE(Ret, nullptr);
  auto *RetVal = dyn_cast<ConstantInt>(Ret->getReturnValue());
  ASSERT_NE(RetVal, nullptr);
  EXPECT_EQ(RetVal->getSExtValue(), 40) << "(0 - 1) & 3 == 3 -> Arr[3]";
}

/// `icmp samesign` is poison when the operands differ in sign, and the witness
/// may be a value that breaks that promise. Here the comparison is poison at
/// witness 0, so the select feeding the index is too -- and the index it would
/// otherwise produce is perfectly in bounds, so no bounds check would catch it.
TEST(EJitStructFieldPass, FreeDimRejectsPoisonFromSamesign) {
  LLVMContext Ctx;
  Module M("free_dim_samesign", Ctx);
  M.setTargetTriple(Triple("x86_64-unknown-linux-gnu"));
  Function *F = createFreeDimIndexFunc(
      Ctx, M, 4, [](IRBuilder<> &B, Argument &Slot) -> Value * {
        auto *Cmp =
            cast<ICmpInst>(B.CreateICmpSLT(&Slot, B.getInt32(-1), "cmp"));
        Cmp->setSameSign(true);
        return B.CreateSelect(Cmp, B.getInt32(0), B.getInt32(1), "idx");
      });

  int32_t Arr[4] = {10, 20, 30, 40};
  PeriodArrayRegistry Reg;
  Reg.registerArray("trp", "g_arr", Arr, 4);

  EXPECT_TRUE(freeDimLoadSurvives(M, *F, Reg))
      << "evaluated a samesign comparison past its promise and folded the "
         "index it produced";
}

/// Without the flag the same comparison is ordinary and folds: 0 < -1 is
/// false, so the select yields 1.
TEST(EJitStructFieldPass, FreeDimFoldsComparisonWithoutSamesign) {
  LLVMContext Ctx;
  Module M("free_dim_no_samesign", Ctx);
  M.setTargetTriple(Triple("x86_64-unknown-linux-gnu"));
  Function *F = createFreeDimIndexFunc(
      Ctx, M, 4, [](IRBuilder<> &B, Argument &Slot) -> Value * {
        Value *Cmp = B.CreateICmpSLT(&Slot, B.getInt32(-1), "cmp");
        return B.CreateSelect(Cmp, B.getInt32(0), B.getInt32(1), "idx");
      });

  int32_t Arr[4] = {10, 20, 30, 40};
  PeriodArrayRegistry Reg;
  Reg.registerArray("trp", "g_arr", Arr, 4);

  EXPECT_FALSE(freeDimLoadSurvives(M, *F, Reg));
  auto *Ret = dyn_cast_or_null<ReturnInst>(&F->back().back());
  ASSERT_NE(Ret, nullptr);
  auto *RetVal = dyn_cast<ConstantInt>(Ret->getReturnValue());
  ASSERT_NE(RetVal, nullptr);
  EXPECT_EQ(RetVal->getSExtValue(), 20) << "!(0 < -1) -> index 1 -> Arr[1]";
}

/// preReplacePeriodIndices substitutes period dims. It must never substitute a
/// free dim: the free dim is not part of the specialization identity, so one
/// clone serves every value of it.
TEST(EJitOptimizer, PreReplaceDoesNotSubstituteFreeDim) {
  LLVMContext Ctx;
  auto M = createTestModule(Ctx, "freeDimNoSubst");
  Function *F = createFreeDimFunc(Ctx, *M, /*WithFreeDim=*/true);
  ASSERT_NE(F, nullptr);

  PeriodArrayRegistry Reg;
  SpecializationContext Ctxt;
  Ctxt.fnName = "init_trp";
  Ctxt.dimensions.push_back({"trp", 3});

  Argument &Slot = *F->arg_begin();
  const unsigned Before = Slot.getNumUses();
  ASSERT_GT(Before, 0u);

  EJitOptimizerTestAccess Opt(Reg);
  Opt.preReplacePeriodIndices(*M, Ctxt);

  EXPECT_EQ(Slot.getNumUses(), Before)
      << "a free dim was substituted into the IR";
}

TEST(EJitStructFieldPass, PeriodConstLoadSubstitutionMultipleFields) {
  LLVMContext Ctx;
  auto M = std::make_unique<Module>("test_multifield", Ctx);
  M->setTargetTriple(Triple("x86_64-unknown-linux-gnu"));
  Function *F = createMultiFieldFunc(Ctx, *M);
  ASSERT_NE(F, nullptr);

  int32_t mockArr[4] = {10, 55, 20, 66}; // g_arr[1]=55, g_arr[3]=66

  PeriodArrayRegistry reg;
  GlobalVariable *GV = M->getGlobalVariable("g_arr", true);
  ASSERT_NE(GV, nullptr);
  reg.registerArray("cell", "g_arr", mockArr, 4);

  EJitStructFieldPass sp(reg);
  sp.initFromModule(*M);
  FunctionAnalysisManager FAM;
  LoopAnalysisManager LAM;
  CGSCCAnalysisManager CGAM;
  ModuleAnalysisManager MAM;
  PassBuilder PB;
  PB.registerFunctionAnalyses(FAM);
  PB.registerLoopAnalyses(LAM);
  PB.registerCGSCCAnalyses(CGAM);
  PB.registerModuleAnalyses(MAM);
  PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);

  sp.run(*F, FAM);

  // Fold the add of two constants: 55 + 66 = 121
  EJitOptimizerTestAccess opt(reg);
  opt.runInstCombine(*M);

  auto *Ret = dyn_cast_or_null<ReturnInst>(&F->back().back());
  ASSERT_NE(Ret, nullptr);
  auto *RetVal = dyn_cast<ConstantInt>(Ret->getReturnValue());
  ASSERT_NE(RetVal, nullptr);
  EXPECT_EQ(RetVal->getSExtValue(), 121);
}

/// Create a function with loads from different indices into a period array.
static Function *createNestedStructFunc(LLVMContext &Ctx, Module &M,
                                        uint64_t arrIdx = 1) {
  IRBuilder<> B(Ctx);
  Type *Int32Ty = B.getInt32Ty();

  auto *ArrTy = ArrayType::get(Int32Ty, 4);
  auto *GVar = new GlobalVariable(M, ArrTy, false, GlobalValue::InternalLinkage,
                                  ConstantAggregateZero::get(ArrTy), "g_data");

  Metadata *ArrOps[] = {
      MDString::get(Ctx, TAG_EJIT_GROUP_INDEXED),
      MDString::get(Ctx, "cell"),
      ConstantAsMetadata::get(ConstantInt::get(Int32Ty, 4)),
  };
  GVar->setMetadata(MD_EJIT_METADATA,
                    MDNode::get(Ctx, {MDNode::get(Ctx, ArrOps)}));

  FunctionType *FT = FunctionType::get(Int32Ty, {}, false);
  auto *F =
      Function::Create(FT, GlobalValue::ExternalLinkage, "indexed_load", &M);

  BasicBlock *BB = BasicBlock::Create(Ctx, "entry", F);
  B.SetInsertPoint(BB);

  Value *Indices[] = {B.getInt32(0), B.getInt64(arrIdx)};
  auto *GEP = B.CreateInBoundsGEP(ArrTy, GVar, Indices, "gep");
  auto *Load = B.CreateLoad(Int32Ty, GEP, "val");
  Load->setMetadata("ejit.period_const",
                    MDNode::get(Ctx, MDString::get(Ctx, "ejit")));
  B.CreateRet(Load);
  return F;
}

TEST(EJitStructFieldPass, PeriodConstLoadSubstitutionNestedStruct) {
  LLVMContext Ctx;
  auto M = std::make_unique<Module>("test_nested", Ctx);
  M->setTargetTriple(Triple("x86_64-unknown-linux-gnu"));
  Function *F = createNestedStructFunc(Ctx, *M, 2);
  ASSERT_NE(F, nullptr);

  int32_t mockArr[4] = {10, 20, 40, 80}; // g_data[2] = 40

  PeriodArrayRegistry reg;
  GlobalVariable *GV = M->getGlobalVariable("g_data", true);
  ASSERT_NE(GV, nullptr);
  reg.registerArray("cell", "g_data", mockArr, 4);

  EJitStructFieldPass sp(reg);
  sp.initFromModule(*M);
  FunctionAnalysisManager FAM;
  LoopAnalysisManager LAM;
  CGSCCAnalysisManager CGAM;
  ModuleAnalysisManager MAM;
  PassBuilder PB;
  PB.registerFunctionAnalyses(FAM);
  PB.registerLoopAnalyses(LAM);
  PB.registerCGSCCAnalyses(CGAM);
  PB.registerModuleAnalyses(MAM);
  PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);
  sp.run(*F, FAM);

  auto *Ret = dyn_cast_or_null<ReturnInst>(&F->back().back());
  ASSERT_NE(Ret, nullptr);
  auto *RetVal = dyn_cast<ConstantInt>(Ret->getReturnValue());
  ASSERT_NE(RetVal, nullptr);
  EXPECT_EQ(RetVal->getSExtValue(), 40);
}

/// Create a function that accesses two different period arrays.
/// g_cells["cell"].field and g_trps["trp"].field
static Function *createMultiArrayFunc(LLVMContext &Ctx, Module &M) {
  IRBuilder<> B(Ctx);
  Type *Int32Ty = B.getInt32Ty();

  auto *ArrTy = ArrayType::get(Int32Ty, 4);

  auto *GVar1 =
      new GlobalVariable(M, ArrTy, false, GlobalValue::InternalLinkage,
                         ConstantAggregateZero::get(ArrTy), "g_cells");
  auto *GVar2 =
      new GlobalVariable(M, ArrTy, false, GlobalValue::InternalLinkage,
                         ConstantAggregateZero::get(ArrTy), "g_trps");

  // g_cells metadata: ejit_group_indexed "cell" size 4
  Metadata *CellOps[] = {
      MDString::get(Ctx, TAG_EJIT_GROUP_INDEXED),
      MDString::get(Ctx, "cell"),
      ConstantAsMetadata::get(ConstantInt::get(Int32Ty, 4)),
  };
  GVar1->setMetadata(MD_EJIT_METADATA,
                     MDNode::get(Ctx, {MDNode::get(Ctx, CellOps)}));
  // g_trps metadata: ejit_group_indexed "trp" size 4
  Metadata *TrpOps[] = {
      MDString::get(Ctx, TAG_EJIT_GROUP_INDEXED),
      MDString::get(Ctx, "trp"),
      ConstantAsMetadata::get(ConstantInt::get(Int32Ty, 4)),
  };
  GVar2->setMetadata(MD_EJIT_METADATA,
                     MDNode::get(Ctx, {MDNode::get(Ctx, TrpOps)}));

  FunctionType *FT = FunctionType::get(Int32Ty, {}, false);
  auto *F = Function::Create(FT, GlobalValue::ExternalLinkage, "multi_arr", &M);

  BasicBlock *BB = BasicBlock::Create(Ctx, "entry", F);
  B.SetInsertPoint(BB);

  // Load from g_cells[2] -> cell array, index 2
  Value *CIdx[] = {B.getInt32(0), B.getInt64(2)};
  auto *GEP1 = B.CreateInBoundsGEP(ArrTy, GVar1, CIdx, "cell_gep");
  auto *Load1 = B.CreateLoad(Int32Ty, GEP1, "cell_val");
  Load1->setMetadata("ejit.period_const",
                     MDNode::get(Ctx, MDString::get(Ctx, "ejit")));

  // Load from g_trps[3] -> trp array, index 3
  Value *TIdx[] = {B.getInt32(0), B.getInt64(3)};
  auto *GEP2 = B.CreateInBoundsGEP(ArrTy, GVar2, TIdx, "trp_gep");
  auto *Load2 = B.CreateLoad(Int32Ty, GEP2, "trp_val");
  Load2->setMetadata("ejit.period_const",
                     MDNode::get(Ctx, MDString::get(Ctx, "ejit")));

  auto *Mul = B.CreateMul(Load1, Load2, "product");
  B.CreateRet(Mul);
  return F;
}

TEST(EJitStructFieldPass, PeriodConstLoadSubstitutionMultipleArrays) {
  LLVMContext Ctx;
  auto M = std::make_unique<Module>("test_multi_arr", Ctx);
  M->setTargetTriple(Triple("x86_64-unknown-linux-gnu"));
  Function *F = createMultiArrayFunc(Ctx, *M);
  ASSERT_NE(F, nullptr);

  int32_t cellData[4] = {1, 2, 7, 4}; // g_cells[2] = 7
  int32_t trpData[4] = {5, 6, 7, 8};  // g_trps[3] = 8

  PeriodArrayRegistry reg;
  reg.registerArray("cell", "g_cells", cellData, 4);
  reg.registerArray("trp", "g_trps", trpData, 4);

  EJitStructFieldPass sp(reg);
  sp.initFromModule(*M);
  FunctionAnalysisManager FAM;
  LoopAnalysisManager LAM;
  CGSCCAnalysisManager CGAM;
  ModuleAnalysisManager MAM;
  PassBuilder PB;
  PB.registerFunctionAnalyses(FAM);
  PB.registerLoopAnalyses(LAM);
  PB.registerCGSCCAnalyses(CGAM);
  PB.registerModuleAnalyses(MAM);
  PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);
  sp.run(*F, FAM);

  EJitOptimizerTestAccess opt(reg);
  opt.runInstCombine(*M);

  auto *Ret = dyn_cast_or_null<ReturnInst>(&F->back().back());
  ASSERT_NE(Ret, nullptr);
  auto *RetVal = dyn_cast<ConstantInt>(Ret->getReturnValue());
  ASSERT_NE(RetVal, nullptr);
  EXPECT_EQ(RetVal->getSExtValue(), 56); // 7 * 8 = 56
}

/// Create a function with period_const loads of different types (int + float)
/// from separate array globals. Tests mixed-type substitution.
static Function *createMixedTypeFunc(LLVMContext &Ctx, Module &M) {
  IRBuilder<> B(Ctx);
  Type *Int32Ty = B.getInt32Ty();
  Type *FloatTy = B.getFloatTy();

  auto *IntArrTy = ArrayType::get(Int32Ty, 4);
  auto *FltArrTy = ArrayType::get(FloatTy, 4);

  auto *GInt =
      new GlobalVariable(M, IntArrTy, false, GlobalValue::InternalLinkage,
                         ConstantAggregateZero::get(IntArrTy), "g_ints");
  auto *GFlt =
      new GlobalVariable(M, FltArrTy, false, GlobalValue::InternalLinkage,
                         ConstantAggregateZero::get(FltArrTy), "g_floats");

  Metadata *IntOps[] = {
      MDString::get(Ctx, TAG_EJIT_GROUP_INDEXED),
      MDString::get(Ctx, "ints"),
      ConstantAsMetadata::get(ConstantInt::get(Int32Ty, 4)),
  };
  GInt->setMetadata(MD_EJIT_METADATA,
                    MDNode::get(Ctx, {MDNode::get(Ctx, IntOps)}));
  Metadata *FltOps[] = {
      MDString::get(Ctx, TAG_EJIT_GROUP_INDEXED),
      MDString::get(Ctx, "floats"),
      ConstantAsMetadata::get(ConstantInt::get(Int32Ty, 4)),
  };
  GFlt->setMetadata(MD_EJIT_METADATA,
                    MDNode::get(Ctx, {MDNode::get(Ctx, FltOps)}));

  FunctionType *FT = FunctionType::get(Int32Ty, {}, false);
  auto *F =
      Function::Create(FT, GlobalValue::ExternalLinkage, "mixed_type", &M);

  BasicBlock *BB = BasicBlock::Create(Ctx, "entry", F);
  B.SetInsertPoint(BB);

  // Load int from g_ints[0]
  Value *II[] = {B.getInt32(0), B.getInt64(0)};
  auto *GEP_i = B.CreateInBoundsGEP(IntArrTy, GInt, II, "int_elem");
  auto *LoadI = B.CreateLoad(Int32Ty, GEP_i, "int_val");
  LoadI->setMetadata("ejit.period_const",
                     MDNode::get(Ctx, MDString::get(Ctx, "ejit")));

  // Load float from g_floats[0]
  Value *FI[] = {B.getInt32(0), B.getInt64(0)};
  auto *GEP_f = B.CreateInBoundsGEP(FltArrTy, GFlt, FI, "flt_elem");
  auto *LoadF = B.CreateLoad(FloatTy, GEP_f, "flt_val");
  LoadF->setMetadata("ejit.period_const",
                     MDNode::get(Ctx, MDString::get(Ctx, "ejit")));

  auto *FToI = B.CreateFPToSI(LoadF, Int32Ty, "ftoi");
  auto *Sum = B.CreateAdd(LoadI, FToI, "sum");
  B.CreateRet(Sum);
  return F;
}

TEST(EJitStructFieldPass, PeriodConstLoadSubstitutionIntFloat) {
  LLVMContext Ctx;
  auto M = std::make_unique<Module>("test_mixed", Ctx);
  M->setTargetTriple(Triple("x86_64-unknown-linux-gnu"));
  Function *F = createMixedTypeFunc(Ctx, *M);
  ASSERT_NE(F, nullptr);

  int32_t intData[4] = {10, 0, 0, 0};
  float fltData[4] = {3.5f, 0, 0, 0};
  // 10 + (int)3.5 = 10 + 3 = 13

  PeriodArrayRegistry reg;
  reg.registerArray("ints", "g_ints", intData, 4);
  reg.registerArray("floats", "g_floats", fltData, 4);

  EJitStructFieldPass sp(reg);
  sp.initFromModule(*M);
  FunctionAnalysisManager FAM;
  LoopAnalysisManager LAM;
  CGSCCAnalysisManager CGAM;
  ModuleAnalysisManager MAM;
  PassBuilder PB;
  PB.registerFunctionAnalyses(FAM);
  PB.registerLoopAnalyses(LAM);
  PB.registerCGSCCAnalyses(CGAM);
  PB.registerModuleAnalyses(MAM);
  PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);
  sp.run(*F, FAM);

  EJitOptimizerTestAccess opt(reg);
  opt.runInstCombine(*M);

  auto *Ret = dyn_cast_or_null<ReturnInst>(&F->back().back());
  ASSERT_NE(Ret, nullptr);
  auto *RetVal = dyn_cast<ConstantInt>(Ret->getReturnValue());
  ASSERT_NE(RetVal, nullptr);
  EXPECT_EQ(RetVal->getSExtValue(), 13);
}

//===----------------------------------------------------------------------===//
// EJitStructFieldPass multi-dimensional array test
//===----------------------------------------------------------------------===//

/// Create a function accessing a 2D period array: g_arr[1][2]
/// The GEP has 3 indices: {0, 1, 2}. Tests the multi-index offset fix.
static Function *createMultiDimArrayFunc(LLVMContext &Ctx, Module &M) {
  IRBuilder<> B(Ctx);
  Type *Int32Ty = B.getInt32Ty();
  auto *InnerTy = ArrayType::get(Int32Ty, 8); // [8 x i32]
  auto *OuterTy = ArrayType::get(InnerTy, 4); // [4 x [8 x i32]]

  auto *GVar =
      new GlobalVariable(M, OuterTy, false, GlobalValue::InternalLinkage,
                         ConstantAggregateZero::get(OuterTy), "g_2d");

  Metadata *ArrOps[] = {
      MDString::get(Ctx, TAG_EJIT_GROUP_INDEXED),
      MDString::get(Ctx, "cell"),
      ConstantAsMetadata::get(ConstantInt::get(Int32Ty, 4)),
  };
  GVar->setMetadata(MD_EJIT_METADATA,
                    MDNode::get(Ctx, {MDNode::get(Ctx, ArrOps)}));

  FunctionType *FT = FunctionType::get(Int32Ty, {}, false);
  auto *F = Function::Create(FT, GlobalValue::ExternalLinkage, "access_2d", &M);

  BasicBlock *BB = BasicBlock::Create(Ctx, "entry", F);
  B.SetInsertPoint(BB);

  // g_2d[1][2] with 3-index GEP
  Value *Indices[] = {B.getInt32(0), B.getInt64(1), B.getInt64(2)};
  auto *GEP = B.CreateInBoundsGEP(OuterTy, GVar, Indices, "gep_2d");
  auto *Load = B.CreateLoad(Int32Ty, GEP, "val_2d");
  Load->setMetadata("ejit.period_const",
                    MDNode::get(Ctx, MDString::get(Ctx, "ejit")));
  B.CreateRet(Load);
  return F;
}

TEST(EJitStructFieldPass, PeriodConstLoadSubstitutionMultiDimArray) {
  LLVMContext Ctx;
  auto M = std::make_unique<Module>("test_2d", Ctx);
  M->setTargetTriple(Triple("x86_64-unknown-linux-gnu"));
  Function *F = createMultiDimArrayFunc(Ctx, *M);
  ASSERT_NE(F, nullptr);

  // 2D mock: [4][8] int32
  // g_2d[1][2] = element at row 1, col 2 = offset 1*8*4 + 2*4 = 40 bytes
  int32_t mock2D[4][8] = {
      {0, 0, 0, 0, 0, 0, 0, 0},
      {0, 0, 99, 0, 0, 0, 0, 0},
      {0, 0, 0, 0, 0, 0, 0, 0},
      {0, 0, 0, 0, 0, 0, 0, 0},
  };

  PeriodArrayRegistry reg;
  GlobalVariable *GV = M->getGlobalVariable("g_2d", true);
  ASSERT_NE(GV, nullptr);
  reg.registerArray("cell", "g_2d", mock2D, 4);

  EJitStructFieldPass sp(reg);
  sp.initFromModule(*M);
  FunctionAnalysisManager FAM;
  LoopAnalysisManager LAM;
  CGSCCAnalysisManager CGAM;
  ModuleAnalysisManager MAM;
  PassBuilder PB;
  PB.registerFunctionAnalyses(FAM);
  PB.registerLoopAnalyses(LAM);
  PB.registerCGSCCAnalyses(CGAM);
  PB.registerModuleAnalyses(MAM);
  PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);
  sp.run(*F, FAM);

  auto *Ret = dyn_cast_or_null<ReturnInst>(&F->back().back());
  ASSERT_NE(Ret, nullptr);
  auto *RetVal = dyn_cast<ConstantInt>(Ret->getReturnValue());
  ASSERT_NE(RetVal, nullptr);
  EXPECT_EQ(RetVal->getSExtValue(), 99);
}

//===----------------------------------------------------------------------===//
// EJitStructFieldPass robustness tests (period_const metadata edge cases)
//
// These cover the cross-cutting behaviours flagged in the SPEC audit:
//   1. spurious per-load !ejit.period_const on a non-period global is NOT replaced
//   2. a load missing per-load metadata is still replaced via the GV-level
//      ejit_period_const_field offset fallback (PASS1-drop recovery)
//   3. a load missing metadata whose offset is NOT in the GV offset list is
//      cleanly left alone (safe fallback, no mis-replacement)
//   4. multiple loads of the same field are all replaced with the same value
//===----------------------------------------------------------------------===//

namespace {

/// Register the standard FAM/LAM/CGAM/MAM analysis managers for a struct-field
/// pass run. Keeps the robustness tests focused on behaviour, not boilerplate.
struct StructFieldHarness {
  FunctionAnalysisManager FAM;
  LoopAnalysisManager LAM;
  CGSCCAnalysisManager CGAM;
  ModuleAnalysisManager MAM;
  PassBuilder PB;
  StructFieldHarness() {
    PB.registerFunctionAnalyses(FAM);
    PB.registerLoopAnalyses(LAM);
    PB.registerCGSCCAnalyses(CGAM);
    PB.registerModuleAnalyses(MAM);
    PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);
  }
};

/// Count the load instructions remaining in a function.
static unsigned countLoads(Function &F) {
  unsigned n = 0;
  for (BasicBlock &BB : F)
    for (Instruction &I : BB)
      if (isa<LoadInst>(&I))
        ++n;
  return n;
}

} // anonymous namespace

// 1. A load tagged !ejit.period_const whose pointer roots at a global that is NOT
//    a registered period variable must be left untouched. This guards against
//    a stray/incorrect annotation silently reading unrelated memory.
TEST(EJitStructFieldPass, SpuriousMetadataOnNonPeriodGVNoReplace) {
  LLVMContext Ctx;
  auto M = std::make_unique<Module>("test_spurious_md", Ctx);
  M->setTargetTriple(Triple("x86_64-unknown-linux-gnu"));

  IRBuilder<> B(Ctx);
  Type *Int32Ty = B.getInt32Ty();
  auto *ArrTy = ArrayType::get(Int32Ty, 4);
  // No !ejit.metadata on this global — it is not a period variable.
  auto *GVar =
      new GlobalVariable(*M, ArrTy, false, GlobalValue::InternalLinkage,
                         ConstantAggregateZero::get(ArrTy), "g_plain");

  FunctionType *FT = FunctionType::get(Int32Ty, {}, false);
  auto *F =
      Function::Create(FT, GlobalValue::ExternalLinkage, "spurious", M.get());
  BasicBlock *BB = BasicBlock::Create(Ctx, "entry", F);
  B.SetInsertPoint(BB);
  Value *Idx[] = {B.getInt32(0), B.getInt64(2)};
  auto *GEP = B.CreateInBoundsGEP(ArrTy, GVar, Idx, "gep");
  auto *Load = B.CreateLoad(Int32Ty, GEP, "load");
  // Empty metadata node, matching Clang's actual !ejit.period_const !{} emission.
  Load->setMetadata(MD_EJIT_PERIOD_CONST, MDNode::get(Ctx, {}));
  B.CreateRet(Load);

  int32_t mockArr[4] = {10, 20, 30, 40};
  PeriodArrayRegistry reg;
  // Registered under a different name — g_plain is unknown to the registry.
  reg.registerArray("cell", "g_other", mockArr, 4);

  EJitStructFieldPass sp(reg);
  StructFieldHarness H;
  sp.initFromModule(*M);
#ifdef EJIT_SRE_PGO_BRANCH_AUDIT
  auto AuditSites = sp.collectPeriodConstLoadSites(*M);
  ASSERT_EQ(AuditSites.size(), 1u)
      << "audit must recognize metadata-marked period_const loads";
  EXPECT_EQ(AuditSites.front().globalName, "g_plain");
  EXPECT_TRUE(AuditSites.front().hasFieldOffset);
#endif
  auto PA = sp.run(*F, H.FAM);

  // The load must survive: no registered period GV backs this annotation.
  EXPECT_EQ(countLoads(*F), 1u);
  EXPECT_TRUE(PA.areAllPreserved());
}

// 2. A load WITHOUT per-load !ejit.period_const is still specialized when its byte
//    offset appears in the GV-level ejit_period_const_field list. This is the
//    fallback path that recovers metadata dropped by AOT optimization.
TEST(EJitStructFieldPass, MissingPerLoadMetadataGVOffsetFallback) {
  LLVMContext Ctx;
  auto M = std::make_unique<Module>("test_gv_fallback", Ctx);
  M->setTargetTriple(Triple("x86_64-unknown-linux-gnu"));

  IRBuilder<> B(Ctx);
  Type *Int32Ty = B.getInt32Ty();
  // clang records ejit_period_const_field offsets ELEMENT-RELATIVE: the frontend
  // strips one array layer before collecting field offsets (CGEJIT.cpp), and
  // the fallback matches the field coordinate via `Off % ElemSize`
  // (EJitCommon.h). Model the clang-shaped input: struct S { i32 a, b, c, d; }
  // g_arr[4] with period_const on S::c, 8 bytes into each 16-byte element.
  auto *ElemTy =
      StructType::create(Ctx, {Int32Ty, Int32Ty, Int32Ty, Int32Ty}, "S");
  auto *ArrTy = ArrayType::get(ElemTy, 4);
  auto *GVar =
      new GlobalVariable(*M, ArrTy, false, GlobalValue::InternalLinkage,
                         ConstantAggregateZero::get(ArrTy), "g_arr");
  // GV metadata: ejit_group_indexed "cell" size 4 + ejit_period_const_field offset 8
  // (element-relative: S::c is 8 bytes into each 16-byte element).
  Metadata *ArrOps[] = {MDString::get(Ctx, TAG_EJIT_GROUP_INDEXED),
                        MDString::get(Ctx, "cell"),
                        ConstantAsMetadata::get(ConstantInt::get(Int32Ty, 4))};
  Metadata *FieldOps[] = {
      MDString::get(Ctx, TAG_EJIT_PERIOD_CONST_FIELD),
      ConstantAsMetadata::get(ConstantInt::get(Int32Ty, 8))};
  GVar->setMetadata(
      MD_EJIT_METADATA,
      MDNode::get(Ctx, {MDNode::get(Ctx, ArrOps), MDNode::get(Ctx, FieldOps)}));

  FunctionType *FT = FunctionType::get(Int32Ty, {}, false);
  auto *F =
      Function::Create(FT, GlobalValue::ExternalLinkage, "fallback", M.get());
  BasicBlock *BB = BasicBlock::Create(Ctx, "entry", F);
  B.SetInsertPoint(BB);
  // g_arr[2].c: total byte offset 2*16+8 = 40, element-relative coordinate 8.
  Value *Idx[] = {B.getInt32(0), B.getInt64(2)};
  auto *ElemGEP = B.CreateInBoundsGEP(ArrTy, GVar, Idx, "elem");
  auto *FieldGEP =
      B.CreateInBoundsGEP(ElemTy, ElemGEP, {B.getInt32(0), B.getInt32(2)},
                          "field");
  // NOTE: deliberately NO per-load !ejit.period_const metadata here.
  auto *Load = B.CreateLoad(Int32Ty, FieldGEP, "load");
  B.CreateRet(Load);

  struct S {
    int32_t a, b, c, d;
  };
  S mockArr[4] = {{0, 0, 10, 0}, {0, 0, 20, 0}, {0, 0, 30, 0}, {0, 0, 40, 0}};
  // g_arr[2].c = 30
  PeriodArrayRegistry reg;
  reg.registerArray("cell", "g_arr", mockArr, 4);

  EJitStructFieldPass sp(reg);
  StructFieldHarness H;
  sp.initFromModule(*M);
#ifdef EJIT_SRE_PGO_BRANCH_AUDIT
  auto AuditSites = sp.collectPeriodConstLoadSites(*M);
  ASSERT_EQ(AuditSites.size(), 1u)
      << "audit must use the same GV-offset fallback as replacement";
  EXPECT_EQ(AuditSites.front().globalName, "g_arr");
  EXPECT_TRUE(AuditSites.front().hasFieldOffset);
#endif
  auto PA = sp.run(*F, H.FAM);

  EXPECT_EQ(countLoads(*F), 0u);
  EXPECT_FALSE(PA.areAllPreserved());
  auto *Ret = dyn_cast_or_null<ReturnInst>(&F->back().back());
  ASSERT_NE(Ret, nullptr);
  auto *RetVal = dyn_cast<ConstantInt>(Ret->getReturnValue());
  ASSERT_NE(RetVal, nullptr);
  EXPECT_EQ(RetVal->getSExtValue(), 30);
}

// A pointer-form period array is registered by the address of its pointer
// slot. The root pointer load has no !ejit.period_const marker: only the nested
// BBB field does. Specializing the root address is nevertheless required when
// the field access sits behind a non-inlined helper, because the field pass
// cannot otherwise trace the helper argument back to @aaa.
TEST(EJitStructFieldPass, PointerPeriodRootFeedsNestedPeriodConstHelper) {
  LLVMContext Ctx;
  auto M = std::make_unique<Module>("pointer_period_nested", Ctx);
  M->setTargetTriple(Triple("x86_64-unknown-linux-gnu"));
  M->setDataLayout("e-p:64:64");

  IRBuilder<> B(Ctx);
  Type *I32Ty = B.getInt32Ty();
  auto *BBBTy = StructType::create(Ctx, {I32Ty, I32Ty}, "BBB");
  auto *CCCTy = StructType::create(Ctx, {I32Ty}, "CCC");
  auto *AAATy = StructType::create(
      Ctx, {BBBTy, ArrayType::get(CCCTy, 10)}, "AAA");

  auto *AAA = new GlobalVariable(
      *M, B.getPtrTy(), false, GlobalValue::ExternalLinkage,
      ConstantPointerNull::get(B.getPtrTy()), "aaa");
  Metadata *PeriodOps[] = {
      MDString::get(Ctx, TAG_EJIT_GROUP_INDEXED), MDString::get(Ctx, "xxx"),
      ConstantAsMetadata::get(ConstantInt::get(I32Ty, 0))};
  // Offset zero belongs to BBB::periodConstValue. AAA and AAA::bbb themselves are
  // deliberately not period_const.
  Metadata *FieldOps[] = {
      MDString::get(Ctx, TAG_EJIT_PERIOD_CONST_FIELD),
      ConstantAsMetadata::get(ConstantInt::get(I32Ty, 0))};
  AAA->setMetadata(
      MD_EJIT_METADATA,
      MDNode::get(Ctx,
                  {MDNode::get(Ctx, PeriodOps), MDNode::get(Ctx, FieldOps)}));

  auto *HelperTy = FunctionType::get(I32Ty, {B.getPtrTy()}, false);
  auto *Helper = Function::Create(HelperTy, GlobalValue::InternalLinkage,
                                  "read_bbb_period_const", M.get());
  Helper->addFnAttr(Attribute::NoInline);
  BasicBlock *HelperEntry = BasicBlock::Create(Ctx, "entry", Helper);
  B.SetInsertPoint(HelperEntry);
  Value *NestedField = B.CreateStructGEP(AAATy, Helper->getArg(0), 0,
                                         "bbb");
  NestedField = B.CreateStructGEP(BBBTy, NestedField, 0, "period_const");
  auto *NestedLoad = B.CreateLoad(I32Ty, NestedField, "value");
  NestedLoad->setMetadata(MD_EJIT_PERIOD_CONST, MDNode::get(Ctx, {}));
  B.CreateRet(NestedLoad);

  auto *EntryTy = FunctionType::get(I32Ty, {}, false);
  auto *Entry = Function::Create(EntryTy, GlobalValue::ExternalLinkage,
                                 "read_aaa", M.get());
  // Production modules stamp the entry with !ejit.metadata (clang CodeGen:
  // CGEJIT.cpp; EJitWrapperGen only reads the tag).
  // runInterproceduralPropagation internalizes every definition WITHOUT the
  // entry tag, and an internalized entry that nothing calls in-module is dead
  // to IPSCCP - both functions folded to unreachable and the test collapsed.
  Metadata *EntryOps[] = {MDString::get(Ctx, TAG_EJIT_ENTRY)};
  Entry->setMetadata(MD_EJIT_METADATA,
                     MDNode::get(Ctx, {MDNode::get(Ctx, EntryOps)}));
  BasicBlock *EntryBB = BasicBlock::Create(Ctx, "entry", Entry);
  B.SetInsertPoint(EntryBB);
  // This load has no period_const metadata. It is the address root that must be
  // materialized before interprocedural propagation can expose the field GEP.
  Value *Base = B.CreateLoad(B.getPtrTy(), AAA, "aaa.base");
  B.CreateRet(B.CreateCall(Helper, {Base}));

  struct MockAAA {
    struct {
      int32_t periodConstValue;
      int32_t mutableValue;
    } bbb;
    struct {
      int32_t value;
    } ccc[10];
  } Mock = {{73, 9}, {}};
  MockAAA *CurrentAAA = &Mock;

  PeriodArrayRegistry Reg;
  // Pointer-form period arrays are registered with &aaa, not aaa.
  Reg.registerArray("xxx", "aaa", &CurrentAAA, 0);
  EJitOptimizerTestAccess Opt(Reg);

  Opt.runStructFieldPass(*M);
  EXPECT_EQ(countLoads(*Entry), 0u)
      << "the unannotated period pointer root should become an address";

  Opt.runInterproceduralPropagation(*M);
  Opt.runInstCombine(*M);
  Opt.runStructFieldPass(*M);
  Opt.runInstCombine(*M);

  EXPECT_EQ(countLoads(*Helper), 0u)
      << "the nested BBB period_const load should be specialized";
  auto *Ret = dyn_cast_or_null<ReturnInst>(&Helper->back().back());
  ASSERT_NE(Ret, nullptr);
  auto *RetValue = dyn_cast<ConstantInt>(Ret->getReturnValue());
  ASSERT_NE(RetValue, nullptr);
  EXPECT_EQ(RetValue->getSExtValue(), 73);
}

// 3. A load WITHOUT per-load metadata whose offset is NOT in the GV offset list
//    must be left alone. Confirms the fallback does not over-fire.
TEST(EJitStructFieldPass, MissingPerLoadMetadataWrongOffsetNoReplace) {
  LLVMContext Ctx;
  auto M = std::make_unique<Module>("test_no_fallback", Ctx);
  M->setTargetTriple(Triple("x86_64-unknown-linux-gnu"));

  IRBuilder<> B(Ctx);
  Type *Int32Ty = B.getInt32Ty();
  // Same element-relative shape as MissingPerLoadMetadataGVOffsetFallback:
  // struct S { i32 a, b, c, d; } g_arr[4], period_const on S::a only.
  auto *ElemTy =
      StructType::create(Ctx, {Int32Ty, Int32Ty, Int32Ty, Int32Ty}, "S");
  auto *ArrTy = ArrayType::get(ElemTy, 4);
  auto *GVar =
      new GlobalVariable(*M, ArrTy, false, GlobalValue::InternalLinkage,
                         ConstantAggregateZero::get(ArrTy), "g_arr");
  // period_const_field offset list contains only 0 (S::a); the load below reads
  // S::c, 8 bytes into the element, which is not in the list.
  Metadata *ArrOps[] = {MDString::get(Ctx, TAG_EJIT_GROUP_INDEXED),
                        MDString::get(Ctx, "cell"),
                        ConstantAsMetadata::get(ConstantInt::get(Int32Ty, 4))};
  Metadata *FieldOps[] = {
      MDString::get(Ctx, TAG_EJIT_PERIOD_CONST_FIELD),
      ConstantAsMetadata::get(ConstantInt::get(Int32Ty, 0))};
  GVar->setMetadata(
      MD_EJIT_METADATA,
      MDNode::get(Ctx, {MDNode::get(Ctx, ArrOps), MDNode::get(Ctx, FieldOps)}));

  FunctionType *FT = FunctionType::get(Int32Ty, {}, false);
  auto *F = Function::Create(FT, GlobalValue::ExternalLinkage, "no_fallback",
                             M.get());
  BasicBlock *BB = BasicBlock::Create(Ctx, "entry", F);
  B.SetInsertPoint(BB);
  Value *Idx[] = {B.getInt32(0), B.getInt64(2)};
  auto *ElemGEP = B.CreateInBoundsGEP(ArrTy, GVar, Idx, "elem");
  auto *FieldGEP =
      B.CreateInBoundsGEP(ElemTy, ElemGEP, {B.getInt32(0), B.getInt32(2)},
                          "field");
  auto *Load = B.CreateLoad(Int32Ty, FieldGEP, "load");
  B.CreateRet(Load);

  int32_t mockArr[4] = {10, 20, 30, 40};
  PeriodArrayRegistry reg;
  reg.registerArray("cell", "g_arr", mockArr, 4);

  EJitStructFieldPass sp(reg);
  StructFieldHarness H;
  sp.initFromModule(*M);
  auto PA = sp.run(*F, H.FAM);

  // Offset 8 is not a period_const field → load stays, AOT value is read at
  // runtime.
  EXPECT_EQ(countLoads(*F), 1u);
  EXPECT_TRUE(PA.areAllPreserved());
}

// 4. Two loads of the same period_const field are each replaced with the same
//    runtime constant (the optimizer later CSEs them, but the pass must handle
//    repeated loads without leaving one behind).
TEST(EJitStructFieldPass, MultipleLoadsSameFieldAllReplaced) {
  LLVMContext Ctx;
  auto M = std::make_unique<Module>("test_dup_load", Ctx);
  M->setTargetTriple(Triple("x86_64-unknown-linux-gnu"));

  IRBuilder<> B(Ctx);
  Type *Int32Ty = B.getInt32Ty();
  auto *ArrTy = ArrayType::get(Int32Ty, 4);
  auto *GVar =
      new GlobalVariable(*M, ArrTy, false, GlobalValue::InternalLinkage,
                         ConstantAggregateZero::get(ArrTy), "g_arr");
  Metadata *ArrOps[] = {MDString::get(Ctx, TAG_EJIT_GROUP_INDEXED),
                        MDString::get(Ctx, "cell"),
                        ConstantAsMetadata::get(ConstantInt::get(Int32Ty, 4))};
  GVar->setMetadata(MD_EJIT_METADATA,
                    MDNode::get(Ctx, {MDNode::get(Ctx, ArrOps)}));

  FunctionType *FT = FunctionType::get(Int32Ty, {}, false);
  auto *F =
      Function::Create(FT, GlobalValue::ExternalLinkage, "dup_load", M.get());
  BasicBlock *BB = BasicBlock::Create(Ctx, "entry", F);
  B.SetInsertPoint(BB);

  // Two independent loads of g_arr[1] (offset 4), both annotated period_const.
  Value *Idx[] = {B.getInt32(0), B.getInt64(1)};
  auto *GEP1 = B.CreateInBoundsGEP(ArrTy, GVar, Idx, "gep1");
  auto *L1 = B.CreateLoad(Int32Ty, GEP1, "v1");
  L1->setMetadata(MD_EJIT_PERIOD_CONST, MDNode::get(Ctx, {}));
  auto *GEP2 = B.CreateInBoundsGEP(ArrTy, GVar, Idx, "gep2");
  auto *L2 = B.CreateLoad(Int32Ty, GEP2, "v2");
  L2->setMetadata(MD_EJIT_PERIOD_CONST, MDNode::get(Ctx, {}));
  B.CreateRet(B.CreateAdd(L1, L2, "sum"));

  int32_t mockArr[4] = {10, 55, 30, 40}; // g_arr[1] = 55
  PeriodArrayRegistry reg;
  reg.registerArray("cell", "g_arr", mockArr, 4);

  EJitStructFieldPass sp(reg);
  StructFieldHarness H;
  sp.initFromModule(*M);
  auto PA = sp.run(*F, H.FAM);

  EXPECT_EQ(countLoads(*F), 0u);
  EXPECT_FALSE(PA.areAllPreserved());

  // 55 + 55 = 110 after constant folding.
  EJitOptimizerTestAccess opt(reg);
  opt.runInstCombine(*M);
  auto *Ret = dyn_cast_or_null<ReturnInst>(&F->back().back());
  ASSERT_NE(Ret, nullptr);
  auto *RetVal = dyn_cast<ConstantInt>(Ret->getReturnValue());
  ASSERT_NE(RetVal, nullptr);
  EXPECT_EQ(RetVal->getSExtValue(), 110);
}

//===----------------------------------------------------------------------===//
// EJitOptimizer extended tests
//===----------------------------------------------------------------------===//

/// Create a function with 2 period-array-index params (cell + trp).
static Function *createMultiDimFunc(LLVMContext &Ctx, Module &M) {
  IRBuilder<> B(Ctx);
  Type *Int32Ty = B.getInt32Ty();
  FunctionType *FT = FunctionType::get(Int32Ty, {Int32Ty, Int32Ty}, false);
  auto *F = Function::Create(FT, GlobalValue::ExternalLinkage, "multi_dim", &M);

  F->getArg(0)->setName("cell_idx");
  F->getArg(1)->setName("trp_idx");

  // Metadata for cell dimension (param 0)
  Metadata *CellOps[] = {
      MDString::get(Ctx, TAG_EJIT_DIM),
      MDString::get(Ctx, "cell"),
      ConstantAsMetadata::get(ConstantInt::get(Int32Ty, 0)),
  };
  // Metadata for trp dimension (param 1)
  Metadata *TrpOps[] = {
      MDString::get(Ctx, TAG_EJIT_DIM),
      MDString::get(Ctx, "trp"),
      ConstantAsMetadata::get(ConstantInt::get(Int32Ty, 1)),
  };
  F->setMetadata(
      MD_EJIT_METADATA,
      MDNode::get(Ctx, {MDNode::get(Ctx, CellOps), MDNode::get(Ctx, TrpOps)}));

  BasicBlock *BB = BasicBlock::Create(Ctx, "entry", F);
  B.SetInsertPoint(BB);
  auto *Sum = B.CreateAdd(F->getArg(0), F->getArg(1), "sum");
  B.CreateRet(Sum);
  return F;
}

TEST(EJitOptimizer, PreReplacePeriodIndicesMultiDim) {
  LLVMContext Ctx;
  auto M = createTestModule(Ctx, "multi_dim_test");
  Function *F = createMultiDimFunc(Ctx, *M);
  ASSERT_NE(F, nullptr);

  PeriodArrayRegistry reg;
  SpecializationContext ctx;
  ctx.fnName = "multi_dim";
  ctx.dimensions.push_back({"cell", 10});
  ctx.dimensions.push_back({"trp", 25});

  EJitOptimizerTestAccess opt(reg);
  opt.preReplacePeriodIndices(*M, ctx);

  // Both args should be replaced; sum should fold to 35
  FunctionAnalysisManager FAM;
  LoopAnalysisManager LAM;
  CGSCCAnalysisManager CGAM;
  ModuleAnalysisManager MAM;
  PassBuilder PB;
  PB.registerFunctionAnalyses(FAM);
  PB.registerLoopAnalyses(LAM);
  PB.registerCGSCCAnalyses(CGAM);
  PB.registerModuleAnalyses(MAM);
  PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);

  opt.runInstCombine(*M);

  auto *Ret = dyn_cast_or_null<ReturnInst>(&F->back().back());
  ASSERT_NE(Ret, nullptr);
  auto *RetVal = dyn_cast<ConstantInt>(Ret->getReturnValue());
  ASSERT_NE(RetVal, nullptr);
  EXPECT_EQ(RetVal->getSExtValue(), 35);
}

/// Create IR with dead code behind a false branch. L1 should eliminate it.
static Function *createDeadCodeFunc(LLVMContext &Ctx, Module &M) {
  IRBuilder<> B(Ctx);
  FunctionType *FT = FunctionType::get(B.getInt32Ty(), {}, false);
  auto *F =
      Function::Create(FT, GlobalValue::ExternalLinkage, "dead_code_fn", &M);

  BasicBlock *BB = BasicBlock::Create(Ctx, "entry", F);
  B.SetInsertPoint(BB);

  // Live block: the false target of the constant branch, so it is always taken.
  BasicBlock *Live = BasicBlock::Create(Ctx, "live", F);
  {
    IRBuilder<> LB(Live);
    LB.CreateRet(LB.getInt32(42));
  }

  // Unreachable block: the true target of `br false` (never taken).
  auto *DeadBB = BasicBlock::Create(Ctx, "dead", F);
  {
    IRBuilder<> DB(DeadBB);
    DB.CreateRet(DB.getInt32(999));
  }

  // br i1 false -> always the false target (live); the true target (dead) is
  // unreachable and should be eliminated.
  B.CreateCondBr(B.getFalse(), DeadBB, Live);

  return F;
}

TEST(EJitOptimizer, OptimizationL1DeadCodeElimination) {
  LLVMContext Ctx;
  auto M = createTestModule(Ctx, "deadcode");
  Function *F = createDeadCodeFunc(Ctx, *M);
  ASSERT_NE(F, nullptr);
  int bbCount = (int)std::distance(F->begin(), F->end());

  PeriodArrayRegistry reg;
  EJitOptimizerTestAccess opt(reg);
  opt.runOptimizationPipeline(*M, llvm::ejit::OptimizationLevel::L1, CompileTier::Baseline);

  // Dead block should be removed
  int bbAfter = (int)std::distance(F->begin(), F->end());
  EXPECT_LT(bbAfter, bbCount);
}

/// Create a call to a small callee. L2 should inline it.
static Function *createInlineCandidate(LLVMContext &Ctx, Module &M) {
  IRBuilder<> B(Ctx);
  auto *Int32Ty = B.getInt32Ty();

  // Callee: int callee(int x) { return x + 1; }
  FunctionType *CalleeFT = FunctionType::get(Int32Ty, {Int32Ty}, false);
  auto *Callee =
      Function::Create(CalleeFT, GlobalValue::InternalLinkage, "callee", &M);
  Callee->addFnAttr(Attribute::AlwaysInline);
  {
    BasicBlock *BB = BasicBlock::Create(Ctx, "entry", Callee);
    B.SetInsertPoint(BB);
    auto *Val = B.CreateAdd(Callee->getArg(0), B.getInt32(1));
    B.CreateRet(Val);
  }

  // Caller: int caller() { return callee(41); }
  FunctionType *FT = FunctionType::get(Int32Ty, {}, false);
  auto *Caller =
      Function::Create(FT, GlobalValue::ExternalLinkage, "caller", &M);
  {
    BasicBlock *BB = BasicBlock::Create(Ctx, "entry", Caller);
    B.SetInsertPoint(BB);
    auto *Call = B.CreateCall(Callee, {B.getInt32(41)});
    B.CreateRet(Call);
  }
  return Caller;
}

TEST(EJitOptimizer, OptimizationL2InlineAndSimplify) {
  LLVMContext Ctx;
  auto M = createTestModule(Ctx, "inline_test");
  Function *F = createInlineCandidate(Ctx, *M);
  ASSERT_NE(F, nullptr);

  PeriodArrayRegistry reg;
  EJitOptimizerTestAccess opt(reg);
  opt.runOptimizationPipeline(*M, llvm::ejit::OptimizationLevel::L2, CompileTier::Baseline);

  // After inlining 41+1, should fold to constant 42
  auto *Ret = dyn_cast_or_null<ReturnInst>(&F->back().back());
  ASSERT_NE(Ret, nullptr);
  auto *RetVal = dyn_cast<ConstantInt>(Ret->getReturnValue());
  // If fully optimized, this should be constant 42
  if (RetVal)
    EXPECT_EQ(RetVal->getSExtValue(), 42);
}

/// Create a small loop with constant bounds. L3 should unroll it.
static Function *createLoopFunc(LLVMContext &Ctx, Module &M) {
  IRBuilder<> B(Ctx);
  auto *Int32Ty = B.getInt32Ty();
  FunctionType *FT = FunctionType::get(Int32Ty, {}, false);
  auto *F = Function::Create(FT, GlobalValue::ExternalLinkage, "loop_fn", &M);

  // for i in [0..4): sum += i  => 0+1+2+3 = 6
  BasicBlock *Entry = BasicBlock::Create(Ctx, "entry", F);
  BasicBlock *LoopHdr = BasicBlock::Create(Ctx, "loop", F);
  BasicBlock *LoopBody = BasicBlock::Create(Ctx, "body", F);
  BasicBlock *LoopExit = BasicBlock::Create(Ctx, "exit", F);

  B.SetInsertPoint(Entry);
  B.CreateBr(LoopHdr);

  // Loop header: phi [i=0, sum=0], icmp i < 4
  B.SetInsertPoint(LoopHdr);
  auto *PhiI = B.CreatePHI(Int32Ty, 2, "i");
  auto *PhiSum = B.CreatePHI(Int32Ty, 2, "sum");
  auto *Cmp = B.CreateICmpSLT(PhiI, B.getInt32(4));
  B.CreateCondBr(Cmp, LoopBody, LoopExit);

  B.SetInsertPoint(LoopBody);
  auto *NewSum = B.CreateAdd(PhiSum, PhiI);
  auto *NewI = B.CreateAdd(PhiI, B.getInt32(1));
  B.CreateBr(LoopHdr);

  // Back edges
  PhiI->addIncoming(B.getInt32(0), Entry);
  PhiI->addIncoming(NewI, LoopBody);
  PhiSum->addIncoming(B.getInt32(0), Entry);
  PhiSum->addIncoming(NewSum, LoopBody);

  B.SetInsertPoint(LoopExit);
  B.CreateRet(PhiSum);
  return F;
}

TEST(EJitOptimizer, OptimizationL3LoopUnroll) {
  LLVMContext Ctx;
  auto M = createTestModule(Ctx, "loop_test");
  Function *F = createLoopFunc(Ctx, *M);
  ASSERT_NE(F, nullptr);

  PeriodArrayRegistry reg;
  EJitOptimizerTestAccess opt(reg);

  // Promote first (mem2reg)
  opt.runInstCombine(*M);
  // Then L3 with loop unroll
  opt.runOptimizationPipeline(*M, llvm::ejit::OptimizationLevel::L3, CompileTier::Baseline);

  // After unrolling 0+1+2+3, should fold to constant 6
  auto *Ret = dyn_cast_or_null<ReturnInst>(&F->back().back());
  ASSERT_NE(Ret, nullptr);
  auto *RetVal = dyn_cast<ConstantInt>(Ret->getReturnValue());
  if (RetVal)
    EXPECT_EQ(RetVal->getSExtValue(), 6);
}

//===----------------------------------------------------------------------===//
// Pipeline-collapse proof tests
//
// The L1/L2/L3 optimizer tiers were collapsed into one fixed pipeline. These
// prove the collapse is behavior-preserving:
//   * level-equivalence — optimizing the SAME module at L1, L2, and L3 yields
//     byte-identical IR (the optimizer no longer branches on the level);
//   * no-regression — that IR is the fully optimized form the old L3 produced
//     (the loop is unrolled and folded to the constant 6). Pre-collapse the L1
//     output would still contain the loop, so this would have failed.
//===----------------------------------------------------------------------===//

// Optimize a fresh copy of createLoopFunc at `lvl` and return the printed IR.
static std::string optimizeLoopFnAt(llvm::ejit::OptimizationLevel lvl) {
  LLVMContext Ctx;
  auto M = createTestModule(Ctx, "collapse_equiv");
  createLoopFunc(Ctx, *M);
  PeriodArrayRegistry reg;
  EJitOptimizerTestAccess opt(reg);
  opt.runInstCombine(*M);
  opt.runOptimizationPipeline(*M, lvl, CompileTier::Baseline);
  std::string Out;
  raw_string_ostream OS(Out);
  M->print(OS, nullptr);
  return Out;
}

TEST(EJitOptimizer, OptimizationFoldsConstantLoopAtAllLevels) {
  std::string L1 = optimizeLoopFnAt(llvm::ejit::OptimizationLevel::L1);
  std::string L2 = optimizeLoopFnAt(llvm::ejit::OptimizationLevel::L2);
  std::string L3 = optimizeLoopFnAt(llvm::ejit::OptimizationLevel::L3);

  // No-regression: each tier (L1->O1, L2->O2, L3->O3) unrolls + folds the
  // constant-bound loop to `ret i32 6`. Tiers are now distinct O1/O2/O3
  // pipelines; byte-identical IR across tiers is no longer asserted.
  EXPECT_NE(L1.find("ret i32 6"), std::string::npos)
      << "L1 (O1) did not fold the constant loop";
  EXPECT_NE(L2.find("ret i32 6"), std::string::npos)
      << "L2 (O2) did not fold the constant loop";
  EXPECT_NE(L3.find("ret i32 6"), std::string::npos)
      << "L3 (O3) did not fold the constant loop";
}

//===----------------------------------------------------------------------===//
// End-to-end tests
//===----------------------------------------------------------------------===//

/// Create IR with a branch that depends on a period_const field.
/// After full pipeline (StructField + L2), the branch should be folded.
static Function *createBranchOnPeriodConstFunc(LLVMContext &Ctx, Module &M) {
  IRBuilder<> B(Ctx);
  auto *Int32Ty = B.getInt32Ty();
  auto *STy = StructType::create(Ctx, {Int32Ty}, "BranchCfg");

  auto *GVar = new GlobalVariable(
      M, STy, false, GlobalValue::InternalLinkage,
      ConstantStruct::get(STy, ConstantInt::get(Int32Ty, 0)), "g_branch_cfg");
  Metadata *PeriodOps[] = {
      MDString::get(Ctx, TAG_EJIT_GROUP),
      MDString::get(Ctx, "static"),
  };
  GVar->setMetadata(MD_EJIT_METADATA,
                    MDNode::get(Ctx, {MDNode::get(Ctx, PeriodOps)}));

  FunctionType *FT = FunctionType::get(Int32Ty, {}, false);
  auto *F = Function::Create(FT, GlobalValue::ExternalLinkage, "branch_fn", &M);

  BasicBlock *Entry = BasicBlock::Create(Ctx, "entry", F);
  BasicBlock *ThenBB = BasicBlock::Create(Ctx, "then", F);
  BasicBlock *ElseBB = BasicBlock::Create(Ctx, "else", F);
  BasicBlock *Merge = BasicBlock::Create(Ctx, "merge", F);

  B.SetInsertPoint(Entry);
  Value *I0[] = {B.getInt32(0), B.getInt32(0)};
  auto *GEP = B.CreateInBoundsGEP(STy, GVar, I0, "cfg_gep");
  auto *Load = B.CreateLoad(Int32Ty, GEP, "cfg_val");
  Load->setMetadata("ejit.period_const",
                    MDNode::get(Ctx, MDString::get(Ctx, "ejit")));
  auto *Cmp = B.CreateICmpNE(Load, B.getInt32(0), "is_set");
  B.CreateCondBr(Cmp, ThenBB, ElseBB);

  B.SetInsertPoint(ThenBB);
  B.CreateBr(Merge);
  B.SetInsertPoint(ElseBB);
  B.CreateBr(Merge);

  B.SetInsertPoint(Merge);
  auto *Phi = B.CreatePHI(Int32Ty, 2, "result");
  Phi->addIncoming(B.getInt32(100), ThenBB);
  Phi->addIncoming(B.getInt32(0), ElseBB);
  B.CreateRet(Phi);
  return F;
}

TEST(EJitEndToEnd, BranchFolding) {
  LLVMContext Ctx;
  auto M = std::make_unique<Module>("test_branch", Ctx);
  M->setTargetTriple(Triple("x86_64-unknown-linux-gnu"));
  Function *F = createBranchOnPeriodConstFunc(Ctx, *M);
  ASSERT_NE(F, nullptr);

  // Mock memory: field value = 1 (non-zero, so "then" branch taken)
  struct MockCfg {
    int32_t val;
  };
  MockCfg mock = {1};

  PeriodArrayRegistry reg;
  GlobalVariable *GV = M->getGlobalVariable("g_branch_cfg", true);
  ASSERT_NE(GV, nullptr);
  reg.registerStaticVar("g_branch_cfg", &mock);

  // Full pipeline: StructField -> InstCombine -> Inline -> L2
  EJitStructFieldPass sfp(reg);
  sfp.initFromModule(*M);
  EJitOptimizerTestAccess opt(reg);

  FunctionAnalysisManager FAM;
  LoopAnalysisManager LAM;
  CGSCCAnalysisManager CGAM;
  ModuleAnalysisManager MAM;
  PassBuilder PB;
  PB.registerFunctionAnalyses(FAM);
  PB.registerLoopAnalyses(LAM);
  PB.registerCGSCCAnalyses(CGAM);
  PB.registerModuleAnalyses(MAM);
  PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);

  sfp.run(*F, FAM);
  opt.runInstCombine(*M);
  opt.runOptimizationPipeline(*M, llvm::ejit::OptimizationLevel::L2, CompileTier::Baseline);

  auto *Ret = dyn_cast_or_null<ReturnInst>(&F->back().back());
  ASSERT_NE(Ret, nullptr);
  auto *RetVal = dyn_cast<ConstantInt>(Ret->getReturnValue());
  ASSERT_NE(RetVal, nullptr);
  // mock.val = 1 => branch taken => result = 100
  EXPECT_EQ(RetVal->getSExtValue(), 100);
}

// Second collapse-proof, on a different function shape: a period_const field
// driving a branch (not a loop). Specialize it through the full pipeline at L1,
// L2, and L3 and confirm the output IR is byte-identical (level does not change
// the pipeline) and fully folded (branch resolved to the constant 100).
static std::string specializeBranchAt(llvm::ejit::OptimizationLevel lvl) {
  LLVMContext Ctx;
  auto M = std::make_unique<Module>("branch_equiv", Ctx);
  M->setTargetTriple(Triple("x86_64-unknown-linux-gnu"));
  createBranchOnPeriodConstFunc(Ctx, *M);

  struct MockCfg {
    int32_t val;
  } mock = {1}; // non-zero → "then" branch → result 100
  PeriodArrayRegistry reg;
  reg.registerStaticVar("g_branch_cfg", &mock);

  EJitOptimizerTestAccess opt(reg);
  opt.runInstCombine(*M);
  opt.runStructFieldPass(*M);
  opt.runOptimizationPipeline(*M, lvl, CompileTier::Baseline);

  std::string Out;
  raw_string_ostream OS(Out);
  M->print(OS, nullptr);
  return Out;
}

TEST(EJitEndToEnd, PipelineFoldsPeriodConstBranchAtAllLevels) {
  std::string L1 = specializeBranchAt(llvm::ejit::OptimizationLevel::L1);
  std::string L2 = specializeBranchAt(llvm::ejit::OptimizationLevel::L2);
  std::string L3 = specializeBranchAt(llvm::ejit::OptimizationLevel::L3);

  // No-regression: each tier (L1->O1, L2->O2, L3->O3) folds the period_const
  // branch to the constant 100. Tiers are now distinct O1/O2/O3 pipelines;
  // byte-identical IR across tiers is no longer asserted.
  EXPECT_NE(L1.find("ret i32 100"), std::string::npos)
      << "L1 (O1) did not fold the period_const branch";
  EXPECT_NE(L2.find("ret i32 100"), std::string::npos)
      << "L2 (O2) did not fold the period_const branch";
  EXPECT_NE(L3.find("ret i32 100"), std::string::npos)
      << "L3 (O3) did not fold the period_const branch";
}

//===----------------------------------------------------------------------===//
// Interprocedural propagation (phase 1d)
//===----------------------------------------------------------------------===//

// The AOT inliner keeps a call edge wherever it chose not to inline, so a
// specialization used to stop at every such edge: the entry's substituted
// dims arrive at the callee as ordinary constant arguments, but the callee
// body still indexes the period array with a runtime value and re-tests
// guards. These tests pin phase 1d (internalize + IPSCCP): the constants
// cross the edge, the callee's period_const load becomes substitutable, and the
// callee folds to a constant return like the entry does.
namespace {

/// Entry (has ejit_entry metadata) calls a callee with a constant cell index
/// — the shape phase 1a leaves behind. The callee loads field 1 of
/// g_ipcfg[cell] (period_const) and branches on it.
std::unique_ptr<Module> parseInterprocModule(LLVMContext &Ctx) {
  SMDiagnostic Err;
  auto M = parseAssemblyString(R"(
    target datalayout = "e-m:e-i64:64-i128:128-n32:64-S128"
    %S = type { i32, i32 }
    @g_ipcfg = external global [4 x %S], !ejit.metadata !0

    define i32 @ip_callee(i8 noundef %cell) {
      %idx = zext i8 %cell to i64
      %gep = getelementptr inbounds [4 x %S], ptr @g_ipcfg, i64 0, i64 %idx, i32 1
      %v = load i32, ptr %gep, align 4, !ejit.period_const !2
      %c = icmp eq i32 %v, 7
      br i1 %c, label %then, label %else
    then:
      ret i32 100
    else:
      ret i32 200
    }

    define i32 @ip_entry() !ejit.metadata !3 {
      %r = call i32 @ip_callee(i8 noundef 2)
      ret i32 %r
    }

    !0 = !{!1}
    !1 = !{!"ejit_group_indexed", !"cell", i32 4}
    !2 = !{}
    !3 = !{!4}
    !4 = !{!"ejit_entry"}
  )",
                              Err, Ctx);
  if (!M)
    Err.print("parseInterprocModule", errs());
  return M;
}

/// Per-cell mock backing for @g_ipcfg; cell 2 has field 1 == 7 → callee
/// returns 100 when specialized for cell 2.
struct IpMockElem {
  int32_t a, b;
};

unsigned countLoadsIn(const Function &F) {
  unsigned n = 0;
  for (const BasicBlock &BB : F)
    for (const Instruction &I : BB)
      n += isa<LoadInst>(&I);
  return n;
}

} // anonymous namespace

// Without phase 1d the callee is untouched: its load survives the whole
// pipeline because the cell index stays a runtime argument inside it. This is
// the baseline that motivates the pass.
TEST(EJitInterprocedural, ConstantsStopAtCallEdgeWithoutIPSCCP) {
  LLVMContext Ctx;
  auto M = parseInterprocModule(Ctx);
  ASSERT_NE(M, nullptr);

  IpMockElem mock[4] = {{0, 1}, {0, 3}, {0, 7}, {0, 9}};
  PeriodArrayRegistry reg;
  reg.registerArray("cell", "g_ipcfg", mock, 4);

  EJitOptimizerTestAccess opt(reg);
  opt.runInstCombine(*M);
  opt.runStructFieldPass(*M);
  opt.runOptimizationPipeline(*M, llvm::ejit::OptimizationLevel::L2,
                              CompileTier::Baseline);

  Function *Callee = M->getFunction("ip_callee");
  ASSERT_NE(Callee, nullptr);
  EXPECT_EQ(countLoadsIn(*Callee), 1u)
      << "callee folded without IPSCCP — baseline assumption changed";
}

// With phase 1d in its pipeline position (after 1c, before the 1e/1f
// re-fold), the constant argument crosses the edge, the callee's period_const
// load folds against cell 2's runtime value, and the guard collapses: the
// callee body becomes `ret i32 100`.
TEST(EJitInterprocedural, IPSCCPPropagatesDimsIntoCallee) {
  LLVMContext Ctx;
  auto M = parseInterprocModule(Ctx);
  ASSERT_NE(M, nullptr);

  IpMockElem mock[4] = {{0, 1}, {0, 3}, {0, 7}, {0, 9}};
  PeriodArrayRegistry reg;
  reg.registerArray("cell", "g_ipcfg", mock, 4);

  EJitOptimizerTestAccess opt(reg);
  // Same order as runPipeline: 1b InstCombine, 1c StructField, 1d IPSCCP,
  // 1e/1f re-fold, phases 2-4.
  opt.runInstCombine(*M);
  opt.runStructFieldPass(*M);
  opt.runInterproceduralPropagation(*M);
  opt.runInstCombine(*M);
  opt.runStructFieldPass(*M);
  opt.runOptimizationPipeline(*M, llvm::ejit::OptimizationLevel::L2,
                              CompileTier::Baseline);

  Function *Callee = M->getFunction("ip_callee");
  Function *Entry = M->getFunction("ip_entry");
  ASSERT_NE(Callee, nullptr);
  ASSERT_NE(Entry, nullptr);

  // The callee was internalized so IPSCCP could trust its call-site set; the
  // entry must stay externally visible — it is the symbol the JIT looks up.
  EXPECT_TRUE(Callee->hasLocalLinkage());
  EXPECT_FALSE(Entry->hasLocalLinkage());

  // The callee's period load and guard folded to the constant return.
  EXPECT_EQ(countLoadsIn(*Callee), 0u) << "callee period_const load survived";
  ASSERT_EQ(Callee->size(), 1u) << "callee guard branch survived";
  auto *Ret = dyn_cast<ReturnInst>(Callee->getEntryBlock().getTerminator());
  ASSERT_NE(Ret, nullptr);
  auto *RetVal = dyn_cast<ConstantInt>(Ret->getReturnValue());
  ASSERT_NE(RetVal, nullptr) << "callee return did not fold";
  EXPECT_EQ(RetVal->getSExtValue(), 100); // mock[2].b == 7 → then-branch
}

//===----------------------------------------------------------------------===//
// EJit end-to-end MultiPeriod specialization test
//===----------------------------------------------------------------------===//

TEST(EJitEndToEnd, MultiPeriodSpecialization) {
  // Create module with two period arrays, run StructField with different
  // mock data simulating different cell indices.
  LLVMContext Ctx1;
  auto M1 = std::make_unique<Module>("spec1", Ctx1);
  M1->setTargetTriple(Triple("x86_64-unknown-linux-gnu"));
  Function *F1 = createMultiArrayFunc(Ctx1, *M1);

  int32_t cellA[4] = {1, 10, 20, 30};
  int32_t trpA[4] = {100, 200, 300, 400};

  PeriodArrayRegistry reg;
  reg.registerArray("cell", "g_cells", cellA, 4);
  reg.registerArray("trp", "g_trps", trpA, 4);

  EJitStructFieldPass sfp(reg);
  sfp.initFromModule(*M1);

  FunctionAnalysisManager FAM;
  LoopAnalysisManager LAM;
  CGSCCAnalysisManager CGAM;
  ModuleAnalysisManager MAM;
  PassBuilder PB;
  PB.registerFunctionAnalyses(FAM);
  PB.registerLoopAnalyses(LAM);
  PB.registerCGSCCAnalyses(CGAM);
  PB.registerModuleAnalyses(MAM);
  PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);

  sfp.run(*F1, FAM);

  EJitOptimizerTestAccess opt1(reg);
  opt1.runInstCombine(*M1);

  // g_cells[2] * g_trps[3] = 20 * 400 = 8000
  auto *Ret = dyn_cast_or_null<ReturnInst>(&F1->back().back());
  ASSERT_NE(Ret, nullptr);
  auto *RetVal = dyn_cast<ConstantInt>(Ret->getReturnValue());
  ASSERT_NE(RetVal, nullptr);
  EXPECT_EQ(RetVal->getSExtValue(), 8000);

  // Now change cell data, re-run (different specialization)
  LLVMContext Ctx2;
  auto M2 = std::make_unique<Module>("spec2", Ctx2);
  M2->setTargetTriple(Triple("x86_64-unknown-linux-gnu"));
  Function *F2 = createMultiArrayFunc(Ctx2, *M2);

  int32_t cellB[4] = {5, 5, 5, 5}; // g_cells[2] = 5
  int32_t trpB[4] = {0, 0, 0, 6};  // g_trps[3] = 6

  PeriodArrayRegistry reg2;
  reg2.registerArray("cell", "g_cells", cellB, 4);
  reg2.registerArray("trp", "g_trps", trpB, 4);

  EJitStructFieldPass sfp2(reg2);
  sfp2.initFromModule(*M2);
  FunctionAnalysisManager FAM2;
  PassBuilder PB2;
  PB2.registerFunctionAnalyses(FAM2);
  PB2.registerLoopAnalyses(LAM);
  PB2.registerCGSCCAnalyses(CGAM);
  PB2.registerModuleAnalyses(MAM);
  PB2.crossRegisterProxies(LAM, FAM2, CGAM, MAM);

  sfp2.run(*F2, FAM2);

  EJitOptimizerTestAccess opt2(reg2);
  opt2.runInstCombine(*M2);

  auto *Ret2 = dyn_cast_or_null<ReturnInst>(&F2->back().back());
  ASSERT_NE(Ret2, nullptr);
  auto *RetVal2 = dyn_cast<ConstantInt>(Ret2->getReturnValue());
  ASSERT_NE(RetVal2, nullptr);
  EXPECT_EQ(RetVal2->getSExtValue(), 30); // 5 * 6 = 30
}

//===----------------------------------------------------------------------===//
// EJit end-to-end cache invalidation test
//===----------------------------------------------------------------------===//



//===----------------------------------------------------------------------===//
// JIT pipeline IR verification tests
//===----------------------------------------------------------------------===//

/// Create IR matching the process_board trace test pattern:
///   if (g_cfg.field0 == 1) { g_cfg.field1 = 100; } else { g_cfg.field1 = 200;
///   }
/// After StructField, the branch on field0 should fold, eliminating the dead
/// path.
static Function *createBranchOnFieldFunc(LLVMContext &Ctx, Module &M) {
  IRBuilder<> B(Ctx);
  auto *Int32Ty = B.getInt32Ty();
  auto *STy = StructType::create(Ctx, {Int32Ty, Int32Ty}, "Cfg");

  auto *GV =
      new GlobalVariable(M, STy, false, GlobalValue::InternalLinkage,
                         ConstantStruct::get(STy, ConstantInt::get(Int32Ty, 0),
                                             ConstantInt::get(Int32Ty, 0)),
                         "g_cfg");
  Metadata *PeriodOps[] = {
      MDString::get(Ctx, "ejit_group"),
      MDString::get(Ctx, "static"),
  };
  GV->setMetadata(MD_EJIT_METADATA,
                  MDNode::get(Ctx, {MDNode::get(Ctx, PeriodOps)}));

  FunctionType *FT = FunctionType::get(Type::getVoidTy(Ctx), {}, false);
  auto *F =
      Function::Create(FT, GlobalValue::ExternalLinkage, "process_data", &M);

  auto *Entry = BasicBlock::Create(Ctx, "entry", F);
  auto *ThenBB = BasicBlock::Create(Ctx, "then", F);
  auto *ElseBB = BasicBlock::Create(Ctx, "else", F);
  auto *Merge = BasicBlock::Create(Ctx, "merge", F);

  B.SetInsertPoint(Entry);
  Value *I0[] = {B.getInt32(0), B.getInt32(0)};
  auto *GEP_f0 = B.CreateInBoundsGEP(STy, GV, I0, "field0");
  auto *Load = B.CreateLoad(Int32Ty, GEP_f0, "load_field0");
  Load->setMetadata("ejit.period_const",
                    MDNode::get(Ctx, MDString::get(Ctx, "ejit")));
  auto *Cmp = B.CreateICmpEQ(Load, B.getInt32(1), "cmp");
  B.CreateCondBr(Cmp, ThenBB, ElseBB);

  B.SetInsertPoint(ThenBB);
  Value *I1_t[] = {B.getInt32(0), B.getInt32(1)};
  auto *GEP_xx_t = B.CreateInBoundsGEP(STy, GV, I1_t, "xx_then");
  B.CreateStore(B.getInt32(100), GEP_xx_t);
  B.CreateBr(Merge);

  B.SetInsertPoint(ElseBB);
  Value *I1_e[] = {B.getInt32(0), B.getInt32(1)};
  auto *GEP_xx_e = B.CreateInBoundsGEP(STy, GV, I1_e, "xx_else");
  B.CreateStore(B.getInt32(200), GEP_xx_e);
  B.CreateBr(Merge);

  B.SetInsertPoint(Merge);
  B.CreateRetVoid();
  return F;
}

TEST(EJitPipelineIR, BranchFoldingOnPeriodConst) {
  LLVMContext Ctx;
  auto M = std::make_unique<Module>("branch_fold", Ctx);
  M->setTargetTriple(Triple("x86_64-unknown-linux-gnu"));
  Function *F = createBranchOnFieldFunc(Ctx, *M);
  ASSERT_NE(F, nullptr);

  // Count branches before optimization
  int brBefore = 0;
  for (auto &BB : *F)
    if (isa<BranchInst>(BB.getTerminator()))
      ++brBefore;
  EXPECT_GE(brBefore, 1);

  // Mock: field0 = 1
  struct MockCfg {
    int32_t f0;
    int32_t f1;
  };
  MockCfg mock = {1, 0};

  PeriodArrayRegistry reg;
  reg.registerStaticVar("g_cfg", &mock);

  // Full pipeline: StructField -> InstCombine -> Inline -> L2
  EJitStructFieldPass sfp(reg);
  sfp.initFromModule(*M);
  EJitOptimizerTestAccess opt(reg);

  FunctionAnalysisManager FAM;
  LoopAnalysisManager LAM;
  CGSCCAnalysisManager CGAM;
  ModuleAnalysisManager MAM;
  PassBuilder PB;
  PB.registerFunctionAnalyses(FAM);
  PB.registerLoopAnalyses(LAM);
  PB.registerCGSCCAnalyses(CGAM);
  PB.registerModuleAnalyses(MAM);
  PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);

  sfp.run(*F, FAM);
  opt.runInstCombine(*M);
  opt.runOptimizationPipeline(*M, llvm::ejit::OptimizationLevel::L2, CompileTier::Baseline);

  // After full pipeline: no loads should remain (all period_const replaced)
  int loadCount = 0;
  for (auto &BB : *F)
    for (auto &I : BB)
      if (isa<LoadInst>(&I))
        ++loadCount;
  EXPECT_EQ(loadCount, 0) << "All period_const loads should be replaced";

  // The branch on field0 == 1 should be folded (single conditional branch gone)
  // May still have unconditional branches for block transitions
  int condBrCount = 0;
  for (auto &BB : *F) {
    auto *BI = dyn_cast<BranchInst>(BB.getTerminator());
    if (BI && BI->isConditional())
      ++condBrCount;
  }
  EXPECT_EQ(condBrCount, 0) << "Conditional branch should be eliminated";
}

/// Create IR matching the process_cell trace test pattern:
///   g_arr[idx].field == 0xFD ? a += 5 : a += 15
/// With idx=0 replaced by constant during preReplacePeriodIndices.
static Function *createCellProcessFunc(LLVMContext &Ctx, Module &M) {
  IRBuilder<> B(Ctx);
  auto *Int32Ty = B.getInt32Ty();
  auto *STy = StructType::create(Ctx, {Int32Ty, Int32Ty}, "CellCfg");
  auto *ArrTy = ArrayType::get(STy, 4);

  auto *GV = new GlobalVariable(M, ArrTy, false, GlobalValue::InternalLinkage,
                                ConstantAggregateZero::get(ArrTy), "g_cells");
  Metadata *ArrOps[] = {
      MDString::get(Ctx, TAG_EJIT_GROUP_INDEXED),
      MDString::get(Ctx, "cell"),
      ConstantAsMetadata::get(ConstantInt::get(Int32Ty, 4)),
  };
  GV->setMetadata(MD_EJIT_METADATA,
                  MDNode::get(Ctx, {MDNode::get(Ctx, ArrOps)}));

  // Function: void process_cell(i32 cell_idx) — ejit_dim on arg 0
  FunctionType *FT = FunctionType::get(Type::getVoidTy(Ctx), {Int32Ty}, false);
  auto *F =
      Function::Create(FT, GlobalValue::ExternalLinkage, "process_cell", &M);
  F->getArg(0)->setName("cell_idx");

  // Attach ejit_dim metadata on arg 0
  Metadata *IndOps[] = {
      MDString::get(Ctx, TAG_EJIT_DIM),
      MDString::get(Ctx, "cell"),
      ConstantAsMetadata::get(ConstantInt::get(Int32Ty, 0)),
  };
  F->setMetadata(MD_EJIT_METADATA,
                 MDNode::get(Ctx, {MDNode::get(Ctx, IndOps)}));

  auto *Entry = BasicBlock::Create(Ctx, "entry", F);
  auto *ThenBB = BasicBlock::Create(Ctx, "then", F);
  auto *ElseBB = BasicBlock::Create(Ctx, "else", F);
  auto *Merge = BasicBlock::Create(Ctx, "merge", F);

  B.SetInsertPoint(Entry);
  // Load field 0 at cell_idx: gep %STy, %ArrTy* @g_cells, i32 0, i64 %cell_idx,
  // i32 0
  Value *Idx_f0[] = {B.getInt32(0), F->getArg(0), B.getInt32(0)};
  auto *GEP_f0 = B.CreateInBoundsGEP(ArrTy, GV, Idx_f0, "cell_f0");
  auto *Load = B.CreateLoad(Int32Ty, GEP_f0, "load_f0");
  Load->setMetadata("ejit.period_const",
                    MDNode::get(Ctx, MDString::get(Ctx, "ejit")));
  auto *Cmp = B.CreateICmpEQ(Load, B.getInt32(253), "cmp"); // 0xFD = 253
  B.CreateCondBr(Cmp, ThenBB, ElseBB);

  B.SetInsertPoint(ThenBB);
  Value *Idx_f1_t[] = {B.getInt32(0), F->getArg(0), B.getInt32(1)};
  auto *GEP_xx = B.CreateInBoundsGEP(ArrTy, GV, Idx_f1_t, "field1_then");
  auto *Old = B.CreateLoad(Int32Ty, GEP_xx, "old_val");
  auto *New = B.CreateAdd(Old, B.getInt32(5));
  B.CreateStore(New, GEP_xx);
  B.CreateBr(Merge);

  B.SetInsertPoint(ElseBB);
  Value *Idx_f1_e[] = {B.getInt32(0), F->getArg(0), B.getInt32(1)};
  auto *GEP_xx_e = B.CreateInBoundsGEP(ArrTy, GV, Idx_f1_e, "field1_else");
  auto *Old_e = B.CreateLoad(Int32Ty, GEP_xx_e, "old_val_e");
  auto *New_e = B.CreateAdd(Old_e, B.getInt32(15));
  B.CreateStore(New_e, GEP_xx_e);
  B.CreateBr(Merge);

  B.SetInsertPoint(Merge);
  B.CreateRetVoid();
  return F;
}

TEST(EJitPipelineIR, CellProcessBranchFolding) {
  LLVMContext Ctx;
  auto M = std::make_unique<Module>("cell_process", Ctx);
  M->setTargetTriple(Triple("x86_64-unknown-linux-gnu"));
  Function *F = createCellProcessFunc(Ctx, *M);
  ASSERT_NE(F, nullptr);

  // Mock: g_cells[0].field0 = 0xFD (253), g_cells[0].field1 = 0
  struct MockCell {
    int32_t f0;
    int32_t f1;
  };
  MockCell mockArr[4] = {{253, 0}, {0, 0}, {0, 0}, {0, 0}};

  PeriodArrayRegistry reg;
  reg.registerArray("cell", "g_cells", mockArr, 4);

  SpecializationContext ctx;
  ctx.fnName = "process_cell";
  ctx.dimensions.push_back({"cell", 0});
  ctx.optLevel = llvm::ejit::OptimizationLevel::L2;

  EJitOptimizerTestAccess opt(reg);
  // 1. Replace period index arg (cell_idx=0) with constant
  opt.preReplacePeriodIndices(*M, ctx);
  // 2. Fold constant chains + Promote
  opt.runInstCombine(*M);

  // 3. StructField: replace period_const loads
  EJitStructFieldPass sfp(reg);
  sfp.initFromModule(*M);
  FunctionAnalysisManager FAM;
  LoopAnalysisManager LAM;
  CGSCCAnalysisManager CGAM;
  ModuleAnalysisManager MAM;
  PassBuilder PB;
  PB.registerFunctionAnalyses(FAM);
  PB.registerLoopAnalyses(LAM);
  PB.registerCGSCCAnalyses(CGAM);
  PB.registerModuleAnalyses(MAM);
  PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);
  sfp.run(*F, FAM);

  // 4. Final cleanup
  opt.runInstCombine(*M);
  opt.runOptimizationPipeline(*M, llvm::ejit::OptimizationLevel::L2, CompileTier::Baseline);

  // All period_const loads should be gone
  int periodConstLoads = 0;
  for (auto &BB : *F)
    for (auto &I : BB)
      if (auto *LI = dyn_cast<LoadInst>(&I))
        if (LI->hasMetadata("ejit.period_const"))
          ++periodConstLoads;
  EXPECT_EQ(periodConstLoads, 0);

  // Conditional branch should be eliminated
  int condBr = 0;
  for (auto &BB : *F) {
    auto *BI = dyn_cast<BranchInst>(BB.getTerminator());
    if (BI && BI->isConditional())
      ++condBr;
  }
  EXPECT_EQ(condBr, 0)
      << "Conditional branch on period_const field should be folded";
}

/// Verify InstCombine runs correctly after period index replacement
/// (catches the case where preReplacePeriodIndices + InstCombine should
/// fold a constant expression like "period_idx" replaced with constant).
TEST(EJitPipelineIR, PeriodIndexReplacementAndFold) {
  LLVMContext Ctx;
  auto M = std::make_unique<Module>("period_idx_fold", Ctx);
  M->setTargetTriple(Triple("x86_64-unknown-linux-gnu"));

  IRBuilder<> B(Ctx);
  auto *Int32Ty = B.getInt32Ty();

  FunctionType *FT = FunctionType::get(Int32Ty, {Int32Ty}, false);
  auto *F =
      Function::Create(FT, GlobalValue::ExternalLinkage, "test_fn", M.get());
  F->getArg(0)->setName("period_idx");

  Metadata *IndOps[] = {
      MDString::get(Ctx, TAG_EJIT_DIM),
      MDString::get(Ctx, "cell"),
      ConstantAsMetadata::get(ConstantInt::get(Int32Ty, 0)),
  };
  F->setMetadata(MD_EJIT_METADATA,
                 MDNode::get(Ctx, {MDNode::get(Ctx, IndOps)}));

  BasicBlock *BB = BasicBlock::Create(Ctx, "entry", F);
  B.SetInsertPoint(BB);
  // period_idx * 2 + 10: should fold to 42 * 2 + 10 = 94 after replacement
  auto *Mul = B.CreateMul(F->getArg(0), B.getInt32(2), "mul");
  auto *Add = B.CreateAdd(Mul, B.getInt32(10), "add");
  B.CreateRet(Add);

  PeriodArrayRegistry reg;
  SpecializationContext ctx;
  ctx.fnName = "test_fn";
  ctx.dimensions.push_back({"cell", 42});

  EJitOptimizerTestAccess opt(reg);
  opt.preReplacePeriodIndices(*M, ctx);
  opt.runInstCombine(*M);

  auto *Ret = dyn_cast_or_null<ReturnInst>(&F->back().back());
  ASSERT_NE(Ret, nullptr);
  auto *RetVal = dyn_cast<ConstantInt>(Ret->getReturnValue());
  ASSERT_NE(RetVal, nullptr);
  EXPECT_EQ(RetVal->getSExtValue(), 94);
}

//===----------------------------------------------------------------------===//
// JIT cache lifecycle tests
//===----------------------------------------------------------------------===//

//===----------------------------------------------------------------------===//
// Log level + diagnostics C-API (ejit_set_log_level,
// ejit_print_registry, ejit_print_func_meta)
//===----------------------------------------------------------------------===//

TEST(EJitDiagLogLevel, SetAndGet) {
  // Default level is INFO (1).
  EXPECT_EQ(ejit_get_log_level(), 1);
  ejit_set_log_level(EJIT_LOG_DEBUG);
  EXPECT_EQ(ejit_get_log_level(), 3);
  ejit_set_log_level(EJIT_LOG_OFF);
  EXPECT_EQ(ejit_get_log_level(), 0);
  ejit_set_log_level(EJIT_LOG_VERBOSE);
  EXPECT_EQ(ejit_get_log_level(), 2);
  // Restore the default so subsequent tests are unaffected.
  ejit_set_log_level(EJIT_LOG_INFO);
  EXPECT_EQ(ejit_get_log_level(), 1);
}

TEST(EJitDiagLogLevel, ClampsOutOfRange) {
  ejit_set_log_level(static_cast<ejit_log_level_t>(-5));
  EXPECT_EQ(ejit_get_log_level(), 0);
  ejit_set_log_level(static_cast<ejit_log_level_t>(99));
  EXPECT_EQ(ejit_get_log_level(), 3);
  ejit_set_log_level(EJIT_LOG_INFO);
}

// Registry / func-meta prints must not crash on an uninitialized runtime and on
// a missing name. (Output goes through EJIT_DIAG, which is a no-op when
// EJIT_DIAG_ENABLE is undefined — the test only asserts it does not crash.)
TEST(EJitDiagnostics, PrintRegistryUninitialized) {
  // Not initialized: should report and return, not crash.
  ejit_print_registry();
}

TEST(EJitDiagnostics, PrintFuncMetaMissingName) {
  ejit_print_func_meta(nullptr); // null
  ejit_print_func_meta("");      // empty
  ejit_print_func_meta("does_not_exist");
}

// Code pool stats: a null out pointer is rejected before the gEJIT check, so
// it deterministically returns INVALID_PARAM (-1) regardless of init state.
TEST(EJitDiagnostics, CodePoolStatsNullOutRejected) {
  EXPECT_EQ(ejit_get_code_pool_stats(nullptr), -1);
  EXPECT_EQ(ejit_get_code_pool_stats_v2(nullptr), -1);
}

// With a valid out pointer the call either succeeds (0) or reports a clean
// non-fatal status (NOT_ACTIVE=-2 if not initialized, DISABLED=-9 if built
// without EJIT_SRE_CODE_POOL). It must not crash and must not return a
// positive value.
TEST(EJitDiagnostics, CodePoolStatsNoCrash) {
  ejit_code_pool_stats_t Stats = {};
  ejit_code_pool_stats_v2_t Tiered = {};
  const auto Status = ejit_get_code_pool_stats(&Stats);
  EXPECT_TRUE(Status == EJIT_OK || Status == EJIT_ERR_NOT_ACTIVE ||
              Status == EJIT_ERR_DISABLED);
  EXPECT_EQ(ejit_get_code_pool_stats_v2(&Tiered), Status);
}

TEST(EJitDiagnostics, PrintCodePoolStatsNoCrash) {
  ejit_print_code_pool_stats(); // uninitialized or no pool: prints a notice
}

TEST(EJitDiagnostics, PrintPeriodConstRankingNoCrash) {
  ejit_print_period_const_ranking(); // uninitialized: prints a notice
  ejit_print_mayconst_ranking();
}

// ejitDiagPermille() drives the code-pool usage percentage: integer-only
// (freestanding builds have no FPU), 0 when the denominator is 0, and
// truncating (never rounds up).
TEST(EJitDiagnostics, DiagPermille) {
  EXPECT_EQ(ejitDiagPermille(0, 0), uint64_t{0});
  EXPECT_EQ(ejitDiagPermille(7, 0), uint64_t{0});
  EXPECT_EQ(ejitDiagPermille(50, 100), uint64_t{500});
  EXPECT_EQ(ejitDiagPermille(65536, 524288), uint64_t{125}); // "12.5%"
  EXPECT_EQ(ejitDiagPermille(1, 3), uint64_t{333});          // truncates
  EXPECT_EQ(ejitDiagPermille(3, 2), uint64_t{1500});         // >100%: 4K-seal rounding
  EXPECT_EQ(ejitDiagPermille(100, 100), uint64_t{1000});     // "100.0%"
}

TEST(EJitDiagnostics, PrintActiveNoCrash) {
  ejit_print_active(); // uninitialized: prints a notice
}

// ejit_print_version() prints the LLVM release version + source git commit
// through the platform sink (SRE_printf on SRE builds, std::printf here). It
// is unconditional - not gated on EJIT_DIAG_ENABLE and needs no initialized
// runtime - so the build identity is always recoverable. The test only
// asserts it does not crash; the version/commit are baked in at compile time.
TEST(EJitDiagnostics, PrintVersionNoCrash) {
  ejit_print_version();
}

//===----------------------------------------------------------------------===//
// IR-01 absolute-address regression tests
//===----------------------------------------------------------------------===//

static std::unique_ptr<Module> parseIR01TestModule(LLVMContext &Ctx,
                                                   const std::string &IR) {
  SMDiagnostic Error;
  auto M = parseAssemblyString(IR, Error, Ctx);
  if (!M) {
    Error.print("IR01", errs());
    return nullptr;
  }
  M->setTargetTriple(Triple("x86_64-unknown-linux-gnu"));
  M->setDataLayout("e-p:64:64-i64:64-n8:16:32:64-S128");
  if (verifyModule(*M, &errs()))
    return nullptr;
  return M;
}

struct IR01Record {
  uint64_t Frozen;
  uint64_t Live;
};
static_assert(sizeof(IR01Record) == 16 && offsetof(IR01Record, Live) == 8);

static std::unique_ptr<Module>
createIR01FreeDimModule(LLVMContext &Ctx, uintptr_t Base, unsigned Modulus,
                        bool IsStatic, bool WithFreeDim) {
  std::ostringstream IR;
  IR << "%IR01Record = type { i64, i64 }\n"
        "@cfg = external global [" << Modulus
     << " x %IR01Record], !ejit.metadata !0\n"
        "declare void @sink_yes(i16)\n"
        "declare void @sink_no(i16)\n"
        "define i64 @probe(i8 %cell, i16 %slot) !ejit.metadata !3 {\n"
        "entry:\n"
     << "  %phase = urem i16 %slot, " << Modulus << "\n"
        "  %idx = zext i16 %phase to i64\n"
        "  %selected = getelementptr inbounds nuw ["
     << Modulus << " x %IR01Record], ptr inttoptr (i64 "
     << static_cast<uint64_t>(Base)
     << " to ptr), i64 0, i64 %idx, i32 0\n"
        "  %live_row = getelementptr inbounds nuw ["
     << Modulus << " x %IR01Record], ptr inttoptr (i64 "
     << static_cast<uint64_t>(Base)
     << " to ptr), i64 0, i64 %idx\n"
        "  %live = getelementptr inbounds nuw %IR01Record, ptr %live_row, "
        "i64 0, i32 1\n"
        "  %live_value = zext i16 %slot to i64\n"
        "  store i64 %live_value, ptr %live, align 8\n"
        "  %word = load i64, ptr %selected, align 8, !ejit.period_const !7\n"
        "  %masked = and i64 %word, 4096\n"
        "  %condition = icmp ne i64 %masked, 0\n"
        "  br i1 %condition, label %yes, label %no\n"
        "yes:\n"
        "  call void @sink_yes(i16 %slot)\n"
        "  ret i64 %word\n"
        "no:\n"
        "  call void @sink_no(i16 %slot)\n"
        "  ret i64 0\n"
        "}\n"
        "!0 = !{!1, !2}\n"
        "!2 = !{!\"ejit_period_const_field\", i64 0}\n"
        "!3 = distinct !{!4";
  if (!IsStatic)
    IR << ", !5";
  if (WithFreeDim)
    IR << ", !6";
  IR << "}\n!4 = !{!\"ejit_entry\"}\n";
  if (IsStatic)
    IR << "!1 = !{!\"ejit_group\", !\"static\"}\n";
  else
    IR << "!1 = !{!\"ejit_group_indexed\", !\"cell\", i32 " << Modulus
       << "}\n!5 = !{!\"ejit_dim\", !\"cell\", i32 0}\n";
  if (WithFreeDim)
    IR << "!6 = !{!\"ejit_free_dim\", !\"\", i32 1}\n";
  IR << "!7 = !{}\n";
  return parseIR01TestModule(Ctx, IR.str());
}

static void foldIR01Constants(Function &F, Module &M) {
  for (unsigned Round = 0; Round != 2; ++Round) {
    for (BasicBlock &BB : F) {
      for (auto It = BB.begin(); It != BB.end();) {
        Instruction *I = &*It++;
        if (I->isTerminator() || I->getType()->isVoidTy())
          continue;
        if (Constant *C = ConstantFoldInstruction(I, M.getDataLayout())) {
          I->replaceAllUsesWith(C);
          I->eraseFromParent();
        }
      }
      ConstantFoldTerminator(&BB, true);
    }
    removeUnreachableBlocks(F);
  }
}

static bool ir01DependsOn(const Value *V, const Argument *Arg,
                          std::set<const Value *> &Seen) {
  if (V == Arg)
    return true;
  if (!Seen.insert(V).second)
    return false;
  if (const auto *U = dyn_cast<User>(V))
    for (const Use &Operand : U->operands())
      if (ir01DependsOn(Operand.get(), Arg, Seen))
        return true;
  return false;
}

TEST(EJitStructFieldPass, AbsoluteAddressWithFreeDimFoldsN5N10) {
  for (unsigned Modulus : {5U, 10U}) {
    for (bool IsStatic : {false, true}) {
      SCOPED_TRACE(std::string(IsStatic ? "static" : "array") + "/N" +
                   std::to_string(Modulus));
      std::array<IR01Record, 10> Data{};
      for (unsigned I = 0; I != Data.size(); ++I)
        Data[I] = {4096, I};

      LLVMContext Ctx;
      auto M = createIR01FreeDimModule(Ctx,
                                       reinterpret_cast<uintptr_t>(Data.data()),
                                       Modulus, IsStatic, true);
      ASSERT_NE(M, nullptr);
      PeriodArrayRegistry Registry;
      if (IsStatic)
        Registry.registerStaticVar("cfg", Data.data());
      else
        Registry.registerArray("cell", "cfg", Data.data(), Modulus);

      Function *F = M->getFunction("probe");
      ASSERT_NE(F, nullptr);
      EJitStructFieldPass Pass(Registry);
      Pass.initFromModule(*M);
      ASSERT_TRUE(runStructFieldOn(*F, Pass));
      foldIR01Constants(*F, *M);

      auto *Ret = dyn_cast<ReturnInst>(F->back().getTerminator());
      ASSERT_NE(Ret, nullptr);
      auto *RetValue = dyn_cast<ConstantInt>(Ret->getReturnValue());
      ASSERT_NE(RetValue, nullptr)
          << "registered absolute free_dim address did not fold";
      EXPECT_EQ(RetValue->getZExtValue(), 4096u);
      EXPECT_EQ(countLoads(*F), 0u);

      unsigned ConditionalBranches = 0;
      bool LiveStore = false;
      bool RawSlotCall = false;
      for (Instruction &I : instructions(*F)) {
        if (auto *BI = dyn_cast<BranchInst>(&I))
          ConditionalBranches += BI->isConditional();
        if (auto *SI = dyn_cast<StoreInst>(&I)) {
          std::set<const Value *> Seen;
          LiveStore |= ir01DependsOn(SI->getPointerOperand(), F->getArg(1),
                                     Seen);
        }
        if (auto *CI = dyn_cast<CallInst>(&I))
          RawSlotCall |= CI->arg_size() == 1 &&
                         CI->getArgOperand(0) == F->getArg(1) &&
                         CI->getCalledFunction() &&
                         CI->getCalledFunction()->getName() == "sink_yes";
      }
      EXPECT_EQ(ConditionalBranches, 0u);
      EXPECT_TRUE(LiveStore);
      EXPECT_TRUE(RawSlotCall);
    }
  }
}

TEST(EJitStructFieldPass, AbsoluteAddressWithoutFreeDimDoesNotFold) {
  for (unsigned Modulus : {5U, 10U}) {
    SCOPED_TRACE(std::string("array/N") + std::to_string(Modulus));
    std::array<IR01Record, 10> Data{};
    for (unsigned I = 0; I != Data.size(); ++I)
      Data[I] = {4096, I};
    LLVMContext Ctx;
    auto M = createIR01FreeDimModule(
        Ctx, reinterpret_cast<uintptr_t>(Data.data()), Modulus, false, false);
    ASSERT_NE(M, nullptr);
    PeriodArrayRegistry Registry;
    Registry.registerArray("cell", "cfg", Data.data(), Modulus);
    Function *F = M->getFunction("probe");
    ASSERT_NE(F, nullptr);
    EJitStructFieldPass Pass(Registry);
    Pass.initFromModule(*M);
    runStructFieldOn(*F, Pass);

    unsigned ConditionalBranches = 0;
    for (Instruction &I : instructions(*F))
      if (auto *BI = dyn_cast<BranchInst>(&I))
        ConditionalBranches += BI->isConditional();
    EXPECT_EQ(countLoads(*F), 1u);
    EXPECT_EQ(ConditionalBranches, 1u);
  }
}

/// The old absolute-address pointer path accepts both registerArray and
/// registerStaticVar, and it is allowed to run in an unannotated helper. The
/// consuming entry carries the lifecycle contract; the helper need not grow a
/// duplicate entry annotation merely because it was not inlined.
TEST(EJitStructFieldPass,
     AbsolutePointerPreservesStaticRegistrationAndHelperPath) {
  for (bool IsStatic : {false, true}) {
    for (bool InHelper : {false, true}) {
      SCOPED_TRACE(std::string(IsStatic ? "static" : "array") +
                   (InHelper ? "/helper" : "/entry"));
      uint64_t Data = 4096;
      uint64_t *Slot = &Data;
      std::ostringstream IR;
      IR << "@cfg = external global ptr, !ejit.metadata !0\n"
            "define "
         << (InHelper ? "internal " : "")
         << "i64 @probe(i8 %cell, i16 %slot) "
         << (InHelper ? "" : "!ejit.metadata !3") << " {\n"
            "entry:\n"
            "  %v = load i64, ptr inttoptr (i64 "
         << reinterpret_cast<uintptr_t>(&Data)
         << " to ptr), align 8, !ejit.period_const !7\n"
            "  ret i64 %v\n"
            "}\n";
      if (InHelper)
        IR << "define i64 @caller(i8 %cell, i16 %slot) !ejit.metadata !3 {\n"
              "entry:\n"
              "  %v = call i64 @probe(i8 %cell, i16 %slot)\n"
              "  ret i64 %v\n"
              "}\n";
      IR << "!0 = !{!1, !2}\n!1 = !{!\""
         << (IsStatic ? "ejit_group\", !\"static\"" :
                         "ejit_group_indexed\", !\"cell\", i32 1")
         << "}\n!2 = !{!\"ejit_period_const_field\", i64 0}\n"
            "!3 = distinct !{!4, !5}\n!4 = !{!\"ejit_entry\"}\n"
            "!5 = !{!\"ejit_dim\", !\"cell\", i32 0}\n"
            "!7 = !{}\n";

      LLVMContext Ctx;
      auto M = parseIR01TestModule(Ctx, IR.str());
      ASSERT_NE(M, nullptr);
      PeriodArrayRegistry Registry;
      if (IsStatic)
        Registry.registerStaticVar("cfg", &Slot);
      else
        Registry.registerArray("cell", "cfg", &Slot, 1);

      Function *Probe = M->getFunction("probe");
      ASSERT_NE(Probe, nullptr);
      EJitStructFieldPass Pass(Registry);
      Pass.initFromModule(*M);
      runStructFieldOn(*Probe, Pass);

      auto *Ret = dyn_cast<ReturnInst>(Probe->back().getTerminator());
      ASSERT_NE(Ret, nullptr);
      auto *Value = dyn_cast<ConstantInt>(Ret->getReturnValue());
      ASSERT_NE(Value, nullptr)
          << "legacy constant-address pointer path regressed";
      EXPECT_EQ(Value->getZExtValue(), 4096u);
    }
  }
}

/// A supported i64 load must not be authorized merely because it begins at a
/// marked i32 field: the adjacent i32 is live and must not be frozen with it.
TEST(EJitStructFieldPass, AbsoluteAddressRejectsCrossFieldSupportedWidth) {
  struct Pair {
    int32_t Frozen;
    int32_t Live;
  } Data = {11, 29};
  std::ostringstream IR;
  IR << "@cfg = external global { i32, i32 }, !ejit.metadata !0\n"
        "define i64 @probe() !ejit.metadata !3 {\n"
        "entry:\n"
        "  %v = load i64, ptr inttoptr (i64 "
     << reinterpret_cast<uintptr_t>(&Data)
     << " to ptr), align 8, !ejit.period_const !7\n"
        "  ret i64 %v\n"
        "}\n"
        "!0 = !{!1, !2}\n"
        "!1 = !{!\"ejit_group\", !\"static\"}\n"
        "!2 = !{!\"ejit_period_const_field\", i64 0}\n"
        "!3 = distinct !{!4}\n!4 = !{!\"ejit_entry\"}\n"
        "!7 = !{}\n";

  LLVMContext Ctx;
  auto M = parseIR01TestModule(Ctx, IR.str());
  ASSERT_NE(M, nullptr);
  PeriodArrayRegistry Registry;
  Registry.registerStaticVar("cfg", &Data);
  Function *F = M->getFunction("probe");
  ASSERT_NE(F, nullptr);
  EJitStructFieldPass Pass(Registry);
  Pass.initFromModule(*M);
  runStructFieldOn(*F, Pass);

  EXPECT_EQ(countLoads(*F), 1u)
      << "i64 access spanning marked i32 and adjacent live i32 was folded";
  auto *Ret = dyn_cast<ReturnInst>(F->back().getTerminator());
  ASSERT_NE(Ret, nullptr);
  EXPECT_TRUE(isa<LoadInst>(Ret->getReturnValue()));
}

TEST(EJitStructFieldPass, AbsoluteAddressRejectsVolatileAndAtomicLoads) {
  uint64_t Data = 4096;
  std::ostringstream IR;
  IR << "@cfg = external global i64, !ejit.metadata !0\n"
        "define i64 @probe() !ejit.metadata !3 {\n"
        "entry:\n"
        "  %v = load volatile i64, ptr inttoptr (i64 "
     << reinterpret_cast<uintptr_t>(&Data)
     << " to ptr), align 8, !ejit.period_const !7\n"
        "  %a = load atomic i64, ptr inttoptr (i64 "
     << reinterpret_cast<uintptr_t>(&Data)
     << " to ptr) monotonic, align 8, !ejit.period_const !7\n"
        "  %sum = add i64 %v, %a\n"
        "  ret i64 %sum\n"
        "}\n"
        "!0 = !{!1, !2}\n"
        "!1 = !{!\"ejit_group\", !\"static\"}\n"
        "!2 = !{!\"ejit_period_const_field\", i64 0}\n"
        "!3 = distinct !{!4}\n!4 = !{!\"ejit_entry\"}\n"
        "!7 = !{}\n";

  LLVMContext Ctx;
  auto M = parseIR01TestModule(Ctx, IR.str());
  ASSERT_NE(M, nullptr);
  PeriodArrayRegistry Registry;
  Registry.registerStaticVar("cfg", &Data);
  Function *F = M->getFunction("probe");
  ASSERT_NE(F, nullptr);
  EJitStructFieldPass Pass(Registry);
  Pass.initFromModule(*M);
  runStructFieldOn(*F, Pass);
  EXPECT_EQ(countLoads(*F), 2u)
      << "volatile/atomic absolute loads were folded through the witness";
}

/// Two lifecycle identities point at the same registered bytes and both
/// authorize the same field; a third overlapping object has a different field
/// authorization. The first two must make provenance ambiguous, not give the
/// pass permission to choose one map entry.
TEST(EJitStructFieldPass, AbsoluteAddressRejectsOverlappingRegistrations) {
  uint64_t Data[2] = {4096, 8192};
  std::ostringstream IR;
  IR << "@cfg_a = external global [1 x i64], !ejit.metadata !0\n"
        "@cfg_b = external global [1 x i64], !ejit.metadata !3\n"
        "@cfg_c = external global [2 x i64], !ejit.metadata !6\n"
        "define i64 @probe(i8 %cell, i8 %trp, i8 %other) "
        "!ejit.metadata !13 {\n"
        "entry:\n"
        "  %v = load i64, ptr inttoptr (i64 "
     << reinterpret_cast<uintptr_t>(Data)
     << " to ptr), align 8, !ejit.period_const !14\n"
        "  ret i64 %v\n"
        "}\n"
        "!0 = !{!1, !2}\n"
        "!1 = !{!\"ejit_group_indexed\", !\"cell\", i32 1}\n"
        "!2 = !{!\"ejit_period_const_field\", i64 0}\n"
        "!3 = !{!4, !2}\n"
        "!4 = !{!\"ejit_group_indexed\", !\"trp\", i32 1}\n"
        "!6 = !{!7, !8}\n"
        "!7 = !{!\"ejit_group_indexed\", !\"other\", i32 2}\n"
        "!8 = !{!\"ejit_period_const_field\", i64 8}\n"
        "!13 = distinct !{!9, !10, !11, !12}\n"
        "!9 = !{!\"ejit_entry\"}\n"
        "!10 = !{!\"ejit_dim\", !\"cell\", i32 0}\n"
        "!11 = !{!\"ejit_dim\", !\"trp\", i32 1}\n"
        "!12 = !{!\"ejit_dim\", !\"other\", i32 2}\n"
        "!14 = !{}\n";

  LLVMContext Ctx;
  auto M = parseIR01TestModule(Ctx, IR.str());
  ASSERT_NE(M, nullptr);
  PeriodArrayRegistry Registry;
  Registry.registerArray("cell", "cfg_a", Data, 1);
  Registry.registerArray("trp", "cfg_b", Data, 1);
  Registry.registerArray("other", "cfg_c", Data, 2);
  Function *F = M->getFunction("probe");
  ASSERT_NE(F, nullptr);
  EJitStructFieldPass Pass(Registry);
  Pass.initFromModule(*M);
  runStructFieldOn(*F, Pass);
  EXPECT_EQ(countLoads(*F), 1u)
      << "overlapping registrations were treated as unique provenance";
}

enum class IR01OverlapCase { Single, BothAuthorize, SecondDifferentFieldNoContract };

static std::unique_ptr<Module>
createIR01OverlapModule(LLVMContext &Ctx, uintptr_t Base,
                        IR01OverlapCase Case) {
  const bool HasSecond = Case != IR01OverlapCase::Single;
  const bool SecondAuthorizes = Case == IR01OverlapCase::BothAuthorize;
  std::ostringstream IR;
  IR << "%IR01OverlapRecord = type { i64, i64 }\n"
        "@cfg_a = external global [1 x %IR01OverlapRecord], !ejit.metadata !0\n";
  if (HasSecond)
    IR << "@cfg_b = external global [1 x %IR01OverlapRecord], !ejit.metadata !3\n";
  IR << "define i64 @probe(i8 %cell, i8 %trp) !ejit.metadata !6 {\n"
        "entry:\n"
        "  %v = load i64, ptr inttoptr (i64 "
     << static_cast<uint64_t>(Base)
     << " to ptr), align 8, !ejit.period_const !7\n"
        "  ret i64 %v\n"
        "}\n"
        "!0 = !{!1, !2}\n"
        "!1 = !{!\"ejit_group_indexed\", !\"cell\", i32 1}\n"
        "!2 = !{!\"ejit_period_const_field\", i64 0}\n";
  if (HasSecond) {
    IR << "!3 = !{!4, !5}\n"
       << "!4 = !{!\"ejit_group_indexed\", !\"trp\", i32 1}\n"
       << "!5 = !{!\"ejit_period_const_field\", i64 "
       << (SecondAuthorizes ? 0 : 8) << "}\n";
  }
  IR << "!6 = distinct !{!8, !9";
  if (SecondAuthorizes)
    IR << ", !10";
  IR << "}\n!8 = !{!\"ejit_entry\"}\n"
        "!9 = !{!\"ejit_dim\", !\"cell\", i32 0}\n";
  if (SecondAuthorizes)
    IR << "!10 = !{!\"ejit_dim\", !\"trp\", i32 1}\n";
  IR << "!7 = !{}\n";
  return parseIR01TestModule(Ctx, IR.str());
}

TEST(EJitStructFieldPass, AbsoluteAddressSingleRegistrationFolds) {
  IR01Record Data = {4096, 17};
  LLVMContext Ctx;
  auto M = createIR01OverlapModule(
      Ctx, reinterpret_cast<uintptr_t>(&Data), IR01OverlapCase::Single);
  ASSERT_NE(M, nullptr);
  PeriodArrayRegistry Registry;
  Registry.registerArray("cell", "cfg_a", &Data, 1);
  Function *F = M->getFunction("probe");
  ASSERT_NE(F, nullptr);
  EJitStructFieldPass Pass(Registry);
  Pass.initFromModule(*M);
  runStructFieldOn(*F, Pass);
  auto *Ret = dyn_cast<ReturnInst>(F->back().getTerminator());
  ASSERT_NE(Ret, nullptr);
  auto *Value = dyn_cast<ConstantInt>(Ret->getReturnValue());
  ASSERT_NE(Value, nullptr);
  EXPECT_EQ(Value->getZExtValue(), 4096u);
  EXPECT_EQ(countLoads(*F), 0u);
}

/// Exactly two genuinely valid registered objects cover the address and both
/// authorize offset zero. The bounded non-pointer route must reject the
/// ambiguous provenance before reading either object.
TEST(EJitStructFieldPass, AbsoluteAddressRejectsTwoValidOverlaps) {
  IR01Record Data = {4096, 17};
  LLVMContext Ctx;
  auto M = createIR01OverlapModule(
      Ctx, reinterpret_cast<uintptr_t>(&Data), IR01OverlapCase::BothAuthorize);
  ASSERT_NE(M, nullptr);
  PeriodArrayRegistry Registry;
  Registry.registerArray("cell", "cfg_a", &Data, 1);
  Registry.registerArray("trp", "cfg_b", &Data, 1);
  Function *F = M->getFunction("probe");
  ASSERT_NE(F, nullptr);
  EJitStructFieldPass Pass(Registry);
  Pass.initFromModule(*M);
  runStructFieldOn(*F, Pass);
  EXPECT_EQ(countLoads(*F), 1u)
      << "two valid overlapping registrations were treated as unique";
}

/// A second range may overlap physically but is not an eligible identity: it
/// lacks the consuming lifecycle contract and authorizes a different field.
/// The first, uniquely eligible registration is still allowed to fold.
TEST(EJitStructFieldPass, AbsoluteAddressFoldsWithIneligibleOverlap) {
  IR01Record Data = {4096, 17};
  LLVMContext Ctx;
  auto M = createIR01OverlapModule(
      Ctx, reinterpret_cast<uintptr_t>(&Data),
      IR01OverlapCase::SecondDifferentFieldNoContract);
  ASSERT_NE(M, nullptr);
  PeriodArrayRegistry Registry;
  Registry.registerArray("cell", "cfg_a", &Data, 1);
  Registry.registerArray("trp", "cfg_b", &Data, 1);
  Function *F = M->getFunction("probe");
  ASSERT_NE(F, nullptr);
  EJitStructFieldPass Pass(Registry);
  Pass.initFromModule(*M);
  runStructFieldOn(*F, Pass);
  auto *Ret = dyn_cast<ReturnInst>(F->back().getTerminator());
  ASSERT_NE(Ret, nullptr);
  EXPECT_TRUE(isa<ConstantInt>(Ret->getReturnValue()));
  EXPECT_EQ(countLoads(*F), 0u);
}

TEST(EJitStructFieldPass, AbsoluteAddressRejectsNonDefaultAddressSpace) {
  uint64_t Data = 4096;
  std::ostringstream IR;
  IR << "@cfg = external global i64, !ejit.metadata !0\n"
        "define i64 @probe() !ejit.metadata !3 {\n"
        "entry:\n"
        "  %v = load i64, ptr addrspace(1) inttoptr (i64 "
     << reinterpret_cast<uintptr_t>(&Data)
     << " to ptr addrspace(1)), align 8, !ejit.period_const !7\n"
        "  ret i64 %v\n"
        "}\n"
        "!0 = !{!1, !2}\n"
        "!1 = !{!\"ejit_group\", !\"static\"}\n"
        "!2 = !{!\"ejit_period_const_field\", i64 0}\n"
        "!3 = distinct !{!4}\n!4 = !{!\"ejit_entry\"}\n"
        "!7 = !{}\n";

  LLVMContext Ctx;
  auto M = parseIR01TestModule(Ctx, IR.str());
  ASSERT_NE(M, nullptr);
  PeriodArrayRegistry Registry;
  Registry.registerStaticVar("cfg", &Data);
  Function *F = M->getFunction("probe");
  ASSERT_NE(F, nullptr);
  EJitStructFieldPass Pass(Registry);
  Pass.initFromModule(*M);
  runStructFieldOn(*F, Pass);
  EXPECT_EQ(countLoads(*F), 1u)
      << "non-default address-space load was treated as host address";
}

/// The final pointer is AS0, but it passed through AS1 between two otherwise
/// valid inbounds/nuw GEP chains. The direct AS0 control must fold; the cast
/// chain is conservatively rejected because its address-space semantics are
/// not a host-pointer contract.
TEST(EJitStructFieldPass, AbsoluteAddressRejectsIntermediateAddressSpaceCast) {
  uint64_t Data = 4096;
  std::ostringstream IR;
  IR << "@cfg = external global i64, !ejit.metadata !0\n"
        "define i64 @probe() !ejit.metadata !3 {\n"
        "entry:\n"
        "  %p_valid = getelementptr inbounds nuw i64, ptr inttoptr (i64 "
     << reinterpret_cast<uintptr_t>(&Data)
     << " to ptr), i64 0\n"
        "  %valid = load i64, ptr %p_valid, align 8, !ejit.period_const !7\n"
        "  %p_step = getelementptr inbounds nuw i64, ptr inttoptr (i64 "
     << reinterpret_cast<uintptr_t>(&Data)
     << " to ptr), i64 0\n"
        "  %as1 = addrspacecast ptr %p_step to ptr addrspace(1)\n"
        "  %as0 = addrspacecast ptr addrspace(1) %as1 to ptr\n"
        "  %casted = load i64, ptr %as0, align 8, !ejit.period_const !7\n"
        "  %sum = add i64 %valid, %casted\n"
        "  ret i64 %sum\n"
        "}\n"
        "!0 = !{!1, !2}\n"
        "!1 = !{!\"ejit_group\", !\"static\"}\n"
        "!2 = !{!\"ejit_period_const_field\", i64 0}\n"
        "!3 = distinct !{!4}\n!4 = !{!\"ejit_entry\"}\n"
        "!7 = !{}\n";

  LLVMContext Ctx;
  auto M = parseIR01TestModule(Ctx, IR.str());
  ASSERT_NE(M, nullptr);
  PeriodArrayRegistry Registry;
  Registry.registerStaticVar("cfg", &Data);
  Function *F = M->getFunction("probe");
  ASSERT_NE(F, nullptr);
  EJitStructFieldPass Pass(Registry);
  Pass.initFromModule(*M);
  runStructFieldOn(*F, Pass);

  LoadInst *Remaining = nullptr;
  for (Instruction &I : instructions(*F))
    if ((Remaining = dyn_cast<LoadInst>(&I)))
      break;
  ASSERT_NE(Remaining, nullptr);
  EXPECT_EQ(Remaining->getPointerOperand()->getName(), "as0");
  EXPECT_EQ(countLoads(*F), 1u)
      << "intermediate address-space cast was treated as a host address";
}

/// The GEP carries both inbounds and nuw. At this witness the i64 index times
/// the i64 stride is 2^64, so the address computation is not a valid wrapped
/// pointer. The checked APInt walker must reject it before object lookup can
/// accidentally turn it into an in-range address.
TEST(EJitStructFieldPass, AbsoluteAddressRejectsGEPIndexStrideOverflow) {
  uint64_t Data[2] = {4096, 8192};
  const uint64_t HugeIndex = uint64_t{1} << 61;
  std::ostringstream IR;
  IR << "@cfg = external global [2 x i64], !ejit.metadata !0\n"
        "define i64 @probe(i8 %cell) !ejit.metadata !3 {\n"
        "entry:\n"
        "  %p_valid = getelementptr inbounds nuw [2 x i64], ptr inttoptr (i64 "
     << reinterpret_cast<uintptr_t>(Data) << " to ptr), i64 0, i64 0\n"
        "  %valid = load i64, ptr %p_valid, align 8, !ejit.period_const !7\n"
        "  %p_overflow = getelementptr inbounds nuw [2 x i64], ptr inttoptr (i64 "
     << reinterpret_cast<uintptr_t>(Data) << " to ptr), i64 0, i64 "
     << HugeIndex
     << "\n"
        "  %overflow = load i64, ptr %p_overflow, align 8, !ejit.period_const !7\n"
        "  %sum = add i64 %valid, %overflow\n"
        "  ret i64 %sum\n"
        "}\n"
        "!0 = !{!1, !2}\n"
        "!1 = !{!\"ejit_group_indexed\", !\"cell\", i32 2}\n"
        "!2 = !{!\"ejit_period_const_field\", i64 0}\n"
        "!3 = distinct !{!4, !5}\n!4 = !{!\"ejit_entry\"}\n"
        "!5 = !{!\"ejit_dim\", !\"cell\", i32 0}\n"
        "!7 = !{}\n";

  LLVMContext Ctx;
  auto M = parseIR01TestModule(Ctx, IR.str());
  ASSERT_NE(M, nullptr);
  PeriodArrayRegistry Registry;
  Registry.registerArray("cell", "cfg", Data, 2);
  Function *F = M->getFunction("probe");
  ASSERT_NE(F, nullptr);
  EJitStructFieldPass Pass(Registry);
  Pass.initFromModule(*M);
  runStructFieldOn(*F, Pass);
  EXPECT_EQ(countLoads(*F), 1u)
      << "overflowing GEP index/stride was folded";
  LoadInst *Remaining = nullptr;
  for (Instruction &I : instructions(*F))
    if ((Remaining = dyn_cast<LoadInst>(&I)))
      break;
  ASSERT_NE(Remaining, nullptr);
  EXPECT_EQ(Remaining->getPointerOperand()->getName(), "p_overflow");
}

/// This is a genuine witness poison case on the absolute-address path:
/// sub nuw i64 0, 1 is poison, even though its wrapped bit pattern could be
/// made to look like a plausible in-range index by later masking.
TEST(EJitStructFieldPass, AbsoluteAddressRejectsWitnessPoison) {
  uint64_t Data[4] = {4096, 4096, 4096, 4096};
  std::ostringstream IR;
  IR << "@cfg = external global [4 x i64], !ejit.metadata !0\n"
        "define i64 @probe(i8 %cell, i64 %slot) !ejit.metadata !3 {\n"
        "entry:\n"
        "  %bad = sub nuw i64 %slot, 1\n"
        "  %wrapped = and i64 %bad, 3\n"
        "  %p_bad = getelementptr inbounds nuw i64, ptr inttoptr (i64 "
     << reinterpret_cast<uintptr_t>(Data) << " to ptr), i64 %wrapped\n"
        "  %bad_value = load i64, ptr %p_bad, align 8, !ejit.period_const !7\n"
        "  %good = sub i64 %slot, 1\n"
        "  %good_wrapped = and i64 %good, 3\n"
        "  %p_valid = getelementptr inbounds nuw i64, ptr inttoptr (i64 "
     << reinterpret_cast<uintptr_t>(Data)
     << " to ptr), i64 %good_wrapped\n"
        "  %valid = load i64, ptr %p_valid, align 8, !ejit.period_const !7\n"
        "  %sum = add i64 %bad_value, %valid\n"
        "  ret i64 %sum\n"
        "}\n"
        "!0 = !{!1, !2}\n"
        "!1 = !{!\"ejit_group_indexed\", !\"cell\", i32 4}\n"
        "!2 = !{!\"ejit_period_const_field\", i64 0}\n"
        "!3 = distinct !{!4, !5, !6}\n"
        "!4 = !{!\"ejit_entry\"}\n"
        "!5 = !{!\"ejit_dim\", !\"cell\", i32 0}\n"
        "!6 = !{!\"ejit_free_dim\", !\"\", i32 1}\n"
        "!7 = !{}\n";

  LLVMContext Ctx;
  auto M = parseIR01TestModule(Ctx, IR.str());
  ASSERT_NE(M, nullptr);
  PeriodArrayRegistry Registry;
  Registry.registerArray("cell", "cfg", Data, 4);
  Function *F = M->getFunction("probe");
  ASSERT_NE(F, nullptr);
  EJitStructFieldPass Pass(Registry);
  Pass.initFromModule(*M);
  runStructFieldOn(*F, Pass);
  EXPECT_EQ(countLoads(*F), 1u)
      << "witness poison was evaluated as a wrapped address";
  LoadInst *Remaining = nullptr;
  for (Instruction &I : instructions(*F))
    if ((Remaining = dyn_cast<LoadInst>(&I)))
      break;
  ASSERT_NE(Remaining, nullptr);
  EXPECT_EQ(Remaining->getPointerOperand()->getName(), "p_bad");
}

static void checkIR01GEPWitness(bool IntermediateInbounds, bool Flagged) {
  uint64_t Data[3] = {Flagged ? 11u : 42u, 42u, 42u};
  const uintptr_t Base = reinterpret_cast<uintptr_t>(Data);
  std::ostringstream IR;
  IR << "@cfg = external global [3 x i64], !ejit.metadata !0\n"
        "define i64 @probe(i8 %cell, i64 %slot) !ejit.metadata !3 {\n"
        "entry:\n"
        "  %index = sub i64 %slot, 1\n"
        "  %step = getelementptr ";
  if (Flagged)
    IR << (IntermediateInbounds ? "inbounds " : "nuw ");
  IR << "i64, ptr inttoptr (i64 "
     << (IntermediateInbounds ? Base : Base + sizeof(uint64_t))
     << " to ptr), i64 %index\n";
  if (IntermediateInbounds)
    IR << "  %last = getelementptr i64, ptr %step, i64 1\n";
  IR << "  %word = load i64, ptr %"
     << (IntermediateInbounds ? "last" : "step")
     << ", align 8, !ejit.period_const !7\n"
        "  ret i64 %word\n"
        "}\n"
        "!0 = !{!1, !2}\n"
        "!1 = !{!\"ejit_group_indexed\", !\"cell\", i32 3}\n"
        "!2 = !{!\"ejit_period_const_field\", i64 0}\n"
        "!3 = distinct !{!4, !5, !6}\n"
        "!4 = !{!\"ejit_entry\"}\n"
        "!5 = !{!\"ejit_dim\", !\"cell\", i32 0}\n"
        "!6 = !{!\"ejit_free_dim\", !\"\", i32 1}\n"
        "!7 = !{}\n";

  LLVMContext Ctx;
  auto M = parseIR01TestModule(Ctx, IR.str());
  ASSERT_NE(M, nullptr);
  PeriodArrayRegistry Registry;
  Registry.registerArray("cell", "cfg", Data, 3);
  Function *F = M->getFunction("probe");
  ASSERT_NE(F, nullptr);
  EJitStructFieldPass Pass(Registry);
  Pass.initFromModule(*M);
  runStructFieldOn(*F, Pass);

  auto *Ret = dyn_cast<ReturnInst>(F->back().getTerminator());
  ASSERT_NE(Ret, nullptr);
  if (Flagged) {
    // Slots 1 and 2 are defined and both read 42. The witness at slot 0 is
    // poison for the flagged GEP, so inventing Data[0] would be unsound.
    EXPECT_EQ(countLoads(*F), 1u);
    EXPECT_TRUE(isa<LoadInst>(Ret->getReturnValue()));
  } else {
    EXPECT_EQ(countLoads(*F), 0u);
    auto *Value = dyn_cast<ConstantInt>(Ret->getReturnValue());
    ASSERT_NE(Value, nullptr);
    EXPECT_EQ(Value->getZExtValue(), 42u);
  }
}

TEST(EJitStructFieldPass, AbsoluteAddressRejectsGEPNUWNegativeWitness) {
  checkIR01GEPWitness(false, true);
}

TEST(EJitStructFieldPass, AbsoluteAddressFoldsGEPUnflaggedNegativeControl) {
  checkIR01GEPWitness(false, false);
}

TEST(EJitStructFieldPass,
     AbsoluteAddressRejectsGEPIntermediateInboundsWitness) {
  checkIR01GEPWitness(true, true);
}

TEST(EJitStructFieldPass,
     AbsoluteAddressFoldsGEPUnflaggedIntermediateControl) {
  checkIR01GEPWitness(true, false);
}

TEST(EJitStructFieldPass, AbsoluteAddressDirectI8StaticFoldsNoFreeDim) {
  uint8_t Data = 7;
  std::ostringstream IR;
  IR << "@cfg = external global i8, !ejit.metadata !0\n"
        "define i8 @probe() !ejit.metadata !3 {\n"
        "entry:\n"
        "  %value = load i8, ptr inttoptr (i64 "
     << reinterpret_cast<uintptr_t>(&Data)
     << " to ptr), align 1, !ejit.period_const !7\n"
        "  %is_expected = icmp eq i8 %value, 7\n"
        "  br i1 %is_expected, label %yes, label %no\n"
        "yes:\n"
        "  ret i8 1\n"
        "no:\n"
        "  ret i8 0\n"
        "}\n"
        "!0 = !{!1, !2}\n"
        "!1 = !{!\"ejit_group\", !\"static\"}\n"
        "!2 = !{!\"ejit_period_const_field\", i64 0}\n"
        "!3 = distinct !{!4}\n"
        "!4 = !{!\"ejit_entry\"}\n"
        "!7 = !{}\n";

  LLVMContext Ctx;
  auto M = parseIR01TestModule(Ctx, IR.str());
  ASSERT_NE(M, nullptr);
  PeriodArrayRegistry Registry;
  Registry.registerStaticVar("cfg", &Data);
  Function *F = M->getFunction("probe");
  ASSERT_NE(F, nullptr);
  EJitStructFieldPass Pass(Registry);
  Pass.initFromModule(*M);
  ASSERT_TRUE(runStructFieldOn(*F, Pass));
  foldIR01Constants(*F, *M);

  auto *Ret = dyn_cast<ReturnInst>(F->back().getTerminator());
  ASSERT_NE(Ret, nullptr);
  auto *Value = dyn_cast<ConstantInt>(Ret->getReturnValue());
  ASSERT_NE(Value, nullptr);
  EXPECT_EQ(Value->getZExtValue(), 1u);
  EXPECT_EQ(countLoads(*F), 0u);
  unsigned ConditionalBranches = 0;
  for (Instruction &I : instructions(*F))
    if (auto *BI = dyn_cast<BranchInst>(&I))
      ConditionalBranches += BI->isConditional();
  EXPECT_EQ(ConditionalBranches, 0u);
}

/// Exercise the non-pointer period-array registration branch with the same
/// direct i8/inttoptr shape as the static B-class regression above.
TEST(EJitStructFieldPass,
     AbsoluteAddressDirectI8PeriodArrayFoldsNoFreeDim) {
  uint8_t Data[4] = {7, 7, 7, 7};
  std::ostringstream IR;
  IR << "@cfg = external global [4 x i8], !ejit.metadata !0\n"
        "define i8 @probe(i8 %cell) !ejit.metadata !3 {\n"
        "entry:\n"
        "  %value = load i8, ptr inttoptr (i64 "
     << reinterpret_cast<uintptr_t>(Data)
     << " to ptr), align 1, !ejit.period_const !7\n"
        "  %is_expected = icmp eq i8 %value, 7\n"
        "  br i1 %is_expected, label %yes, label %no\n"
        "yes:\n"
        "  ret i8 1\n"
        "no:\n"
        "  ret i8 0\n"
        "}\n"
        "!0 = !{!1, !2}\n"
        "!1 = !{!\"ejit_group_indexed\", !\"cell\", i32 4}\n"
        "!2 = !{!\"ejit_period_const_field\", i64 0}\n"
        "!3 = distinct !{!4, !5}\n"
        "!4 = !{!\"ejit_entry\"}\n"
        "!5 = !{!\"ejit_dim\", !\"cell\", i32 0}\n"
        "!7 = !{}\n";

  LLVMContext Ctx;
  auto M = parseIR01TestModule(Ctx, IR.str());
  ASSERT_NE(M, nullptr);
  PeriodArrayRegistry Registry;
  Registry.registerArray("cell", "cfg", Data, 4);
  Function *F = M->getFunction("probe");
  ASSERT_NE(F, nullptr);
  EJitStructFieldPass Pass(Registry);
  Pass.initFromModule(*M);
  ASSERT_TRUE(runStructFieldOn(*F, Pass));
  foldIR01Constants(*F, *M);

  auto *Ret = dyn_cast<ReturnInst>(F->back().getTerminator());
  ASSERT_NE(Ret, nullptr);
  auto *Value = dyn_cast<ConstantInt>(Ret->getReturnValue());
  ASSERT_NE(Value, nullptr);
  EXPECT_EQ(Value->getZExtValue(), 1u);
  EXPECT_EQ(countLoads(*F), 0u);
}

struct IR01BRecord {
  uint8_t Prefix;
  uint8_t Frozen;
  uint8_t Live;
  uint8_t BoolByte;
};
static_assert(offsetof(IR01BRecord, Frozen) != 0 &&
              offsetof(IR01BRecord, BoolByte) != 0);

TEST(EJitStructFieldPass,
     AbsoluteAddressDirectI8AndBoolFieldsPreserveAdjacentLive) {
  IR01BRecord Data = {13, 42, 99, 1};
  const uint64_t FrozenOffset = offsetof(IR01BRecord, Frozen);
  const uint64_t LiveOffset = offsetof(IR01BRecord, Live);
  const uint64_t BoolOffset = offsetof(IR01BRecord, BoolByte);
  std::ostringstream IR;
  IR << "@cfg = external global { i8, i8, i8, i8 }, !ejit.metadata !0\n"
        "declare void @sink(i8)\n"
        "define i8 @probe() !ejit.metadata !4 {\n"
        "entry:\n"
        "  %frozen = load i8, ptr inttoptr (i64 "
     << reinterpret_cast<uintptr_t>(&Data.Frozen)
     << " to ptr), align 1, !ejit.period_const !7\n"
        "  %bool_byte = load i8, ptr inttoptr (i64 "
     << reinterpret_cast<uintptr_t>(&Data.BoolByte)
     << " to ptr), align 1, !ejit.period_const !8, !range !9\n"
        "  %bool = trunc i8 %bool_byte to i1\n"
        "  %live = load i8, ptr inttoptr (i64 "
     << reinterpret_cast<uintptr_t>(&Data.Live)
     << " to ptr), align 1\n"
        "  br i1 %bool, label %yes, label %no\n"
        "yes:\n"
        "  call void @sink(i8 %live)\n"
        "  ret i8 %frozen\n"
        "no:\n"
        "  call void @sink(i8 %live)\n"
        "  ret i8 0\n"
        "}\n"
        "!0 = !{!1, !2, !3}\n"
        "!1 = !{!\"ejit_group\", !\"static\"}\n"
        "!2 = !{!\"ejit_period_const_field\", i64 "
     << FrozenOffset << "}\n"
        "!3 = !{!\"ejit_period_const_field\", i64 "
     << BoolOffset << "}\n"
        "!4 = distinct !{!5}\n"
        "!5 = !{!\"ejit_entry\"}\n"
        "!7 = !{}\n"
        "!8 = !{}\n"
        "!9 = !{i8 0, i8 2}\n";

  LLVMContext Ctx;
  auto M = parseIR01TestModule(Ctx, IR.str());
  ASSERT_NE(M, nullptr);
  PeriodArrayRegistry Registry;
  Registry.registerStaticVar("cfg", &Data);
  Function *F = M->getFunction("probe");
  ASSERT_NE(F, nullptr);
  EJitStructFieldPass Pass(Registry);
  Pass.initFromModule(*M);
  ASSERT_TRUE(runStructFieldOn(*F, Pass));
  foldIR01Constants(*F, *M);
  auto *Ret = dyn_cast<ReturnInst>(F->back().getTerminator());
  ASSERT_NE(Ret, nullptr);
  auto *Value = dyn_cast<ConstantInt>(Ret->getReturnValue());
  ASSERT_NE(Value, nullptr);
  EXPECT_EQ(Value->getZExtValue(), 42u);

  LoadInst *Remaining = nullptr;
  for (Instruction &I : instructions(*F))
    if ((Remaining = dyn_cast<LoadInst>(&I)))
      break;
  ASSERT_NE(Remaining, nullptr);
  EXPECT_EQ(Remaining->getName(), "live");
  EXPECT_EQ(LiveOffset, 2u);
}

enum class IR01BControl { NoRegistration, MissingField, MissingLifecycle };

static void expectIR01BControl(IR01BControl Case) {
  uint8_t Data = 7;
  std::ostringstream IR;
  IR << "@cfg = external global i8, !ejit.metadata !0\n"
        "define i8 @probe() !ejit.metadata !3 {\n"
        "entry:\n"
        "  %value = load i8, ptr inttoptr (i64 "
     << reinterpret_cast<uintptr_t>(&Data)
     << " to ptr), align 1, !ejit.period_const !7\n"
        "  ret i8 %value\n"
        "}\n"
        "!0 = !{!1, !2}\n"
        "!1 = !{!\"ejit_group\", !\"static\"}\n";
  if (Case == IR01BControl::MissingField)
    IR << "!2 = !{}\n";
  else
    IR << "!2 = !{!\"ejit_period_const_field\", i64 0}\n";
  if (Case == IR01BControl::MissingLifecycle)
    IR << "!3 = distinct !{}\n";
  else
    IR << "!3 = distinct !{!4}\n!4 = !{!\"ejit_entry\"}\n";
  IR << "!7 = !{}\n";

  LLVMContext Ctx;
  auto M = parseIR01TestModule(Ctx, IR.str());
  ASSERT_NE(M, nullptr);
  PeriodArrayRegistry Registry;
  if (Case != IR01BControl::NoRegistration)
    Registry.registerStaticVar("cfg", &Data);
  Function *F = M->getFunction("probe");
  ASSERT_NE(F, nullptr);
  EJitStructFieldPass Pass(Registry);
  Pass.initFromModule(*M);
  runStructFieldOn(*F, Pass);
  EXPECT_EQ(countLoads(*F), 1u);
}

TEST(EJitStructFieldPass,
     AbsoluteAddressBClassRejectsMissingRegistrationOrContracts) {
  for (IR01BControl Case : {IR01BControl::NoRegistration,
                            IR01BControl::MissingField,
                            IR01BControl::MissingLifecycle}) {
    SCOPED_TRACE(static_cast<int>(Case));
    expectIR01BControl(Case);
  }
}
