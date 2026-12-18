//===-- EJitPreparedCodeTest.cpp - Exact identity and real ORC emission
//-----===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "llvm/ExecutionEngine/EJIT/EJitPreparedCode.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/AsmParser/Parser.h"
#include "llvm/Bitcode/BitcodeReader.h"
#include "llvm/ExecutionEngine/EJIT/EJitOptimizer.h"
#include "llvm/ExecutionEngine/EJIT/EJitOrcEngine.h"
#include "llvm/ExecutionEngine/EJIT/EJitSharedTaskPoolState.h"
#include "llvm/ExecutionEngine/EJIT/EJitVersionHashes.h"
#include "llvm/ExecutionEngine/Orc/LLJIT.h"
#include "llvm/ExecutionEngine/Orc/ObjectLinkingLayer.h"
#include "llvm/ExecutionEngine/Orc/ObjectTransformLayer.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/MDBuilder.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/ProfileSummary.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/SHA256.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/Threading.h"
#include "llvm/Transforms/EmbeddedJIT/EJitPasses.h"
#include "gtest/gtest.h"
#include <algorithm>

using namespace llvm;
using namespace llvm::ejit;

namespace {
TEST(EJitModuleTarget, SreProducerNormalizesBeforeIdentity) {
  LLVMContext C;
  Module M("board", C);
  const Triple Target("aarch64_be-none-elf");
  const DataLayout Layout("E-m:e-i64:64-i128:128-n32:64-S128");
  M.setTargetTriple(Triple("aarch64_be-target-linux-gnu"));
  M.setDataLayout(Layout);
  EXPECT_FALSE(bool(llvm::ejit::detail::normalizeJitModuleTarget(M, Target, Layout)));
  EXPECT_EQ(M.getTargetTriple(), Target);
  EXPECT_EQ(M.getDataLayout(), Layout);
  EXPECT_FALSE(bool(llvm::ejit::detail::normalizeJitModuleTarget(M, Target, Layout)));
}

TEST(EJitModuleTarget, RejectsOtherTargetsWithoutMutation) {
  LLVMContext C;
  const Triple Target("aarch64_be-none-elf");
  const DataLayout Layout("E-m:e-i64:64-i128:128-n32:64-S128");
  for (const char *Name : {"aarch64-target-linux-gnu", "x86_64-linux-gnu",
                           "aarch64_be-unknown-linux-gnuilp32",
                           "aarch64_be-unknown-linux-gnu_ilp32",
                           "aarch64_be-pc-windows-msvc", "aarch64_be-windows-msvc"}) {
    SCOPED_TRACE(Name);
    Module M("bad", C);
    M.setTargetTriple(Triple(Name));
    M.setDataLayout(Layout);
    auto Err = llvm::ejit::detail::normalizeJitModuleTarget(M, Target, Layout);
    ASSERT_TRUE(bool(Err));
    EXPECT_NE(toString(std::move(Err)).find("module triple="), std::string::npos);
    EXPECT_EQ(M.getTargetTriple(), Triple(Name));
  }
}

TEST(EJitModuleTarget, RejectsLayoutAndSpecialAbi) {
  LLVMContext C;
  Module M("bad", C);
  const Triple Source("aarch64_be-target-linux-gnu"), Target("aarch64_be-none-elf");
  const DataLayout Layout("E-m:e-i64:64-i128:128-n32:64-S128");
  M.setTargetTriple(Source);
  M.setDataLayout("e-m:e-i64:64-i128:128-n32:64-S128");
  auto Err = llvm::ejit::detail::normalizeJitModuleTarget(M, Target, Layout);
  ASSERT_TRUE(bool(Err));
  consumeError(std::move(Err));
  EXPECT_EQ(M.getTargetTriple(), Source);
  M.setDataLayout(Layout);
  auto *F = Function::Create(FunctionType::get(Type::getVoidTy(C), false),
                            GlobalValue::ExternalLinkage, "f", M);
  F->setCallingConv(CallingConv::Fast);
  Err = llvm::ejit::detail::normalizeJitModuleTarget(M, Target, Layout);
  ASSERT_TRUE(bool(Err));
  consumeError(std::move(Err));
  F->setCallingConv(CallingConv::C);
  auto *G = new GlobalVariable(M, Type::getInt32Ty(C), false,
                              GlobalValue::ExternalLinkage, nullptr, "tls");
  G->setThreadLocal(true);
  Err = llvm::ejit::detail::normalizeJitModuleTarget(M, Target, Layout);
  ASSERT_TRUE(bool(Err));
  consumeError(std::move(Err));
  EXPECT_EQ(M.getTargetTriple(), Source);
}

EJitCodeIdentityScope scope(StringRef Entry = "f") {
  EJitCodeIdentityScope S;
  S.source = SHA256::hash(arrayRefFromStringRef("original-bitcode-revision"));
  S.entry = Entry.str();
  S.compilerPolicy = "test/preserved/final-t2/default-host-target";
  S.bindingGeneration = 1;
  return S;
}

orc::ThreadSafeModule parse(StringRef IR) {
  auto C = std::make_unique<LLVMContext>();
  SMDiagnostic Diag;
  auto M = parseAssemblyString(IR, Diag, *C);
  EXPECT_TRUE(M != nullptr) << Diag.getMessage().str();
  if (!M)
    return {};
  M->setTargetTriple(Triple("x86_64-unknown-linux-gnu"));
  M->setDataLayout("e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:"
                   "128-n8:16:32:64-S128");
  return orc::ThreadSafeModule(std::move(M), std::move(C));
}

std::unique_ptr<EJitPreparedCode>
prepare(StringRef IR, EJitCodeIdentityScope Scope = scope(),
        ArrayRef<EJitCodeBinding> Bindings = {}) {
  auto P = EJitPreparedCode::create(parse(IR), std::move(Scope), Bindings);
  EXPECT_TRUE(static_cast<bool>(P));
  if (!P) {
    ADD_FAILURE() << toString(P.takeError());
    return nullptr;
  }
  return std::move(*P);
}

const char *Simple = "define i32 @f(i32 %x) { %y = add i32 %x, 7 ret i32 %y }";

static std::unique_ptr<Module> makeCandidateCellPgoModule(LLVMContext &Ctx) {
  auto M = std::make_unique<Module>("candidate_cell_pgo", Ctx);
  M->setTargetTriple(Triple("x86_64-unknown-linux-gnu"));
  M->setDataLayout("e-p:64:64-i64:64-n8:16:32:64-S128");

  auto *I32 = Type::getInt32Ty(Ctx);
  auto *CellTy = StructType::create(Ctx, "struct.CandidateCell");
  CellTy->setBody({I32, I32});
  auto *CellsTy = ArrayType::get(CellTy, 10);
  auto *Cells =
      new GlobalVariable(*M, CellsTy, false, GlobalValue::InternalLinkage,
                         ConstantAggregateZero::get(CellsTy),
                         "g_candidate_cells");
  Metadata *PeriodOps[] = {MDString::get(Ctx, TAG_EJIT_GROUP_INDEXED),
                           MDString::get(Ctx, "cell"),
                           ConstantAsMetadata::get(ConstantInt::get(I32, 10))};
  Metadata *FieldOps[] = {MDString::get(Ctx, TAG_EJIT_PERIOD_CONST_FIELD),
                          ConstantAsMetadata::get(ConstantInt::get(I32, 0))};
  Cells->setMetadata(MD_EJIT_METADATA,
                     MDNode::get(Ctx, {MDNode::get(Ctx, PeriodOps),
                                       MDNode::get(Ctx, FieldOps)}));

  auto *SinkTy = FunctionType::get(Type::getVoidTy(Ctx), {I32, I32}, false);
  FunctionCallee Even = M->getOrInsertFunction("candidate_sink_even", SinkTy);
  FunctionCallee Odd = M->getOrInsertFunction("candidate_sink_odd", SinkTy);
  auto *F =
      Function::Create(FunctionType::get(I32, {I32, I32, I32}, false),
                       Function::ExternalLinkage, "candidate_cell_pgo", M.get());
  Argument *Cell = F->getArg(0);
  Argument *Slot = F->getArg(1);
  Argument *Live = F->getArg(2);
  Cell->setName("cell");
  Slot->setName("slot");
  Live->setName("live");

  BasicBlock *Entry = BasicBlock::Create(Ctx, "entry", F);
  BasicBlock *EvenBB = BasicBlock::Create(Ctx, "even", F);
  BasicBlock *OddBB = BasicBlock::Create(Ctx, "odd", F);
  BasicBlock *Exit = BasicBlock::Create(Ctx, "exit", F);
  IRBuilder<> B(Entry);
  Value *Elem =
      B.CreateInBoundsGEP(CellsTy, Cells, {B.getInt32(0), Cell}, "element");
  Value *FrozenPtr = B.CreateStructGEP(CellTy, Elem, 0, "frozen.ptr");
  Value *DynamicPtr = B.CreateStructGEP(CellTy, Elem, 1, "dynamic.ptr");
  auto *Frozen = B.CreateLoad(I32, FrozenPtr, "frozen");
  Frozen->setMetadata(MD_EJIT_PERIOD_CONST, MDNode::get(Ctx, {}));
  Value *Dynamic = B.CreateLoad(I32, DynamicPtr, "dynamic");
  B.CreateStore(Live, DynamicPtr);
  Value *IsOdd =
      B.CreateICmpNE(B.CreateAnd(Dynamic, B.getInt32(1)), B.getInt32(0));
  B.CreateCondBr(IsOdd, OddBB, EvenBB);
  B.SetInsertPoint(EvenBB);
  B.CreateCall(Even, {Slot, Live});
  B.CreateBr(Exit);
  B.SetInsertPoint(OddBB);
  B.CreateCall(Odd, {Slot, Live});
  B.CreateBr(Exit);
  B.SetInsertPoint(Exit);
  B.CreateRet(B.CreateAdd(Frozen, Dynamic));

  Metadata *DimOps[] = {MDString::get(Ctx, TAG_EJIT_DIM),
                        MDString::get(Ctx, "cell"),
                        ConstantAsMetadata::get(ConstantInt::get(I32, 0))};
  F->setMetadata(
      MD_EJIT_METADATA,
      MDNode::getDistinct(
          Ctx, {MDNode::get(Ctx, {MDString::get(Ctx, TAG_EJIT_ENTRY)}),
                MDNode::get(Ctx, DimOps)}));
  return M;
}

uint64_t collideCandidateHash(ArrayRef<uint8_t>) { return 1; }
std::array<uint8_t, 32> CandidateDiagnosticBaseDigest{};
bool CandidateDiagnosticHaveBase = false;
bool CandidateDiagnosticSawOtherBucket = false;
uint64_t splitCandidateDigestBucket(ArrayRef<uint8_t> Digest) {
  if (!CandidateDiagnosticHaveBase) {
    std::copy(Digest.begin(), Digest.end(),
              CandidateDiagnosticBaseDigest.begin());
    CandidateDiagnosticHaveBase = true;
    return 1;
  }
  if (Digest.size() == CandidateDiagnosticBaseDigest.size() &&
      std::equal(Digest.begin(), Digest.end(),
                 CandidateDiagnosticBaseDigest.begin()))
    return 1;
  CandidateDiagnosticSawOtherBucket = true;
  return 2;
}

EJitCandidateResult captureCandidate(EJitCandidateDirectory &Directory,
                                     StringRef IR,
                                     ArrayRef<EJitCodeBinding> Bindings,
                                     EJitIdentityDiagnosticOptions Diag = {},
                                     EJitCodeIdentityScope Scope = scope()) {
  auto TSM = parse(IR);
  EJitCandidateCapture Capture(Directory, std::move(Scope), Bindings, Diag);
  TSM.withModuleDo([&](Module &M) {
    Function *Entry = M.getFunction("f");
    ASSERT_NE(Entry, nullptr);
    LLVMContext &C = M.getContext();
    MDNode *Tag = MDNode::get(C, {MDString::get(C, TAG_EJIT_ENTRY)});
    Entry->setMetadata(MD_EJIT_METADATA, MDNode::get(C, {Tag}));
    PeriodArrayRegistry Registry;
    EJitOptimizer Optimizer(Registry, /*PreserveDimensions=*/true);
    SpecializationContext Ctx;
    Ctx.fnName = "f";
    Ctx.tier = CompileTier::Instrumented;
    Ctx.candidateCapture = &Capture;
    Optimizer.runPipeline(M, Ctx);
    EXPECT_FALSE(Optimizer.getLastCounterNames().empty());
  });
  EXPECT_TRUE(Capture.prefixCaptured());
  EXPECT_TRUE(Capture.completed());
  auto R = Capture.takeResult();
  EXPECT_TRUE(static_cast<bool>(R));
  return R ? *R : EJitCandidateResult{};
}

TEST(EJitCandidateDirectory, RealOptimizerPrefixGroupsExactly) {
  const char *SameA = "define i32 @f(i32 %x) { %r = add i32 %x, 7 ret i32 %r }";
  const char *SameB =
      "source_filename=\"cell2.c\" define i32 @f(i32 %cell) { entry: "
      "%named = add i32 %cell, 7 ret i32 %named }";
  const char *Different =
      "define i32 @f(i32 %x) { %r = add i32 %x, 9 ret i32 %r }";
  EJitCandidateDirectory Directory({}, collideCandidateHash);
  auto A = captureCandidate(Directory, SameA, {});
  auto B = captureCandidate(Directory, SameB, {});
  auto C = captureCandidate(Directory, Different, {});
  EXPECT_EQ(A.groupId, B.groupId);
  EXPECT_TRUE(B.existing);
  EXPECT_NE(A.groupId, C.groupId);
  EXPECT_FALSE(C.existing);
}

TEST(EJitCandidateDirectory,
     ExplanationFindsDeterministicPeerAcrossBucketsAndBoundsIR) {
  const char *First =
      "define i32 @f(i32 %x) { %r = add i32 %x, 7 ret i32 %r }";
  const char *Different =
      "define i32 @f(i32 %x) { %r = add i32 %x, 9007 ret i32 %r }";
  CandidateDiagnosticHaveBase = false;
  CandidateDiagnosticSawOtherBucket = false;
  EJitCandidateDirectory Directory({}, splitCandidateDigestBucket);
  auto A = captureCandidate(Directory, First, {});
  EJitIdentityDiagnosticOptions Detailed;
  Detailed.explain = true;
  Detailed.excerptBytes = 32;
  auto B = captureCandidate(Directory, Different, {}, Detailed);
  ASSERT_FALSE(B.existing);
  EXPECT_NE(A.groupId, B.groupId);
  EXPECT_EQ(B.relatedGroupId, A.groupId);
  ASSERT_TRUE(B.diagnostic);
  EXPECT_TRUE(CandidateDiagnosticSawOtherBucket);
  EXPECT_EQ(B.diagnostic->reasonToken(), "PREFIX_IR_DIFF");
  EXPECT_EQ(B.diagnostic->kind, EJitIdentityDiagnostic::Kind::PrefixIRMismatch);
  EXPECT_EQ(B.diagnostic->field, "prefix_ir");
  EXPECT_GT(B.diagnostic->firstDiffLine, 0u);
  EXPECT_FALSE(B.diagnostic->lhsExcerpt.empty());
  EXPECT_FALSE(B.diagnostic->rhsExcerpt.empty());
  EXPECT_LE(B.diagnostic->lhsExcerpt.size(),
            Detailed.excerptBytes);
  EXPECT_LE(B.diagnostic->rhsExcerpt.size(),
            Detailed.excerptBytes);
  EXPECT_TRUE(B.diagnostic->excerptsTruncated);

  // Candidate equality remains exact and unchanged after enabling explanation.
  EJitIdentityDiagnosticOptions Small;
  Small.explain = true;
  Small.excerptBytes = 32;
  auto BAgain = captureCandidate(Directory, Different, {}, Small);
  EXPECT_TRUE(BAgain.existing);
  EXPECT_EQ(BAgain.groupId, B.groupId);
  EXPECT_EQ(BAgain.relatedGroupId, 0u);
  EXPECT_FALSE(BAgain.diagnostic);

  EJitCandidateDirectory PolicyDirectory;
  auto PolicyBase = captureCandidate(PolicyDirectory, First, {});
  EJitIdentityDiagnosticOptions PolicyExplain;
  PolicyExplain.explain = true;
  auto DifferentPolicy = scope();
  DifferentPolicy.compilerPolicy += ":diagnostic-policy-test";
  auto PolicyVariant = captureCandidate(PolicyDirectory, First, {}, PolicyExplain,
                                        DifferentPolicy);
  ASSERT_TRUE(PolicyVariant.diagnostic);
  EXPECT_EQ(PolicyVariant.relatedGroupId, PolicyBase.groupId);
  EXPECT_EQ(PolicyVariant.diagnostic->reasonToken(), "POLICY_DIFF");
  EXPECT_EQ(PolicyVariant.diagnostic->field, "scope.compilerPolicy");

  std::string LargeIR1 = "@pad = private constant [1024 x i8] c\"" +
                         std::string(1024, 'a') +
                         "\"\ndefine i32 @f() { ret i32 1 }";
  std::string LargeIR2 = LargeIR1;
  LargeIR2[LargeIR2.find_last_of('a')] = 'b';
  EJitCandidateDirectory LargeDirectory;
  PgoFunctionSchema Schema{"f", 1, 2, 1, 0, 0, 0};
  auto Large1 = parse(LargeIR1);
  auto Large2 = parse(LargeIR2);
  EJitCandidateResult LargeBase;
  Large1.withModuleDo([&](Module &M) {
    LargeBase = cantFail(LargeDirectory.classify(M, scope(), {}, {Schema}));
  });
  EJitIdentityDiagnosticOptions HardCap;
  HardCap.explain = true;
  HardCap.excerptBytes = 4096;
  EJitCandidateResult LargeDifference;
  Large2.withModuleDo([&](Module &M) {
    LargeDifference = cantFail(
        LargeDirectory.classify(M, scope(), {}, {Schema}, HardCap));
  });
  ASSERT_TRUE(LargeDifference.diagnostic);
  EXPECT_EQ(LargeDifference.diagnostic->reasonToken(), "PREFIX_IR_DIFF");
  EXPECT_EQ(LargeDifference.diagnostic->lhsExcerpt.size(),
            EJitIdentityDiagnostic::MaxExcerptBytes);
  EXPECT_EQ(LargeDifference.diagnostic->rhsExcerpt.size(),
            EJitIdentityDiagnostic::MaxExcerptBytes);
  EXPECT_TRUE(LargeDifference.diagnostic->excerptsTruncated);
}

TEST(EJitCandidateDirectory, BindingsSchemaCollisionAndBudgetsAreExact) {
  auto TSM = parse("declare i32 @ext() define i32 @f() { %r=call i32 @ext() "
                   "ret i32 %r }");
  PgoFunctionSchema S{"f", 1, 2, 1, 0, 0, 0};
  EJitCandidateLimits Limits;
  Limits.maxGroups = 3;
  EJitCandidateDirectory D(Limits, collideCandidateHash);
  EJitCandidateResult A, B;
  EJitIdentityDiagnosticOptions Explain;
  Explain.explain = true;
  TSM.withModuleDo([&](Module &M) {
    A = cantFail(D.classify(M, scope(), {{"ext", 4096, true}}, {S}));
    B = cantFail(D.classify(M, scope(), {{"ext", 8192, true}}, {S}, Explain));
    ASSERT_TRUE(B.diagnostic);
    EXPECT_EQ(B.relatedGroupId, A.groupId);
    EXPECT_EQ(B.diagnostic->reasonToken(), "BINDING_ADDRESS_DIFF");
    EXPECT_EQ(B.diagnostic->field, "binding.address");
    EXPECT_EQ(B.diagnostic->lhsValue, "ext=0x1000");
    EXPECT_EQ(B.diagnostic->rhsValue, "ext=0x2000");
    auto S2 = S;
    ++S2.funcHash;
    auto C = cantFail(
        D.classify(M, scope(), {{"ext", 4096, true}}, {S2}, Explain));
    EXPECT_NE(A.groupId, C.groupId);
    ASSERT_TRUE(C.diagnostic);
    EXPECT_EQ(C.relatedGroupId, A.groupId);
    EXPECT_EQ(C.diagnostic->reasonToken(), "SCHEMA_FUNC_HASH_DIFF");
    EXPECT_EQ(C.diagnostic->field, "schema.funcHash");
    EXPECT_EQ(C.diagnostic->lhsValue, "f=1");
    EXPECT_EQ(C.diagnostic->rhsValue, "f=2");
    auto Other = parse("declare i32 @ext() define i32 @f() { "
                       "%r=call i32 @ext() %x=add i32 %r, 1 ret i32 %x }");
    Other.withModuleDo([&](Module &OtherM) {
      auto Full = D.classify(OtherM, scope(), {{"ext", 4096, true}}, {S2});
      ASSERT_FALSE(static_cast<bool>(Full));
      EXPECT_EQ(errorToErrorCode(Full.takeError()),
                std::make_error_code(std::errc::no_buffer_space));
    });
  });
  EXPECT_NE(A.groupId, B.groupId);
  EXPECT_EQ(D.groupCount(), 3u);

  TSM.withModuleDo([&](Module &M) {
    EJitCandidateDirectory Validate;
    auto MissingBinding = Validate.classify(M, scope(), {}, {S});
    ASSERT_FALSE(static_cast<bool>(MissingBinding));
    EXPECT_EQ(errorToErrorCode(MissingBinding.takeError()),
              std::make_error_code(std::errc::invalid_argument));
    auto WrongKind =
        Validate.classify(M, scope(), {{"ext", 4096, false}}, {S});
    ASSERT_FALSE(static_cast<bool>(WrongKind));
    EXPECT_EQ(errorToErrorCode(WrongKind.takeError()),
              std::make_error_code(std::errc::invalid_argument));
    auto MissingEntry = Validate.classify(
        M, scope("missing"), {{"ext", 4096, true}}, {S});
    ASSERT_FALSE(static_cast<bool>(MissingEntry));
    EXPECT_EQ(errorToErrorCode(MissingEntry.takeError()),
              std::make_error_code(std::errc::invalid_argument));
    EXPECT_EQ(Validate.groupCount(), 0u);
  });

  EJitCandidateLimits Tiny;
  Tiny.maxIdentityBytes = 1;
  EJitCandidateDirectory ByteBounded(Tiny);
  TSM.withModuleDo([&](Module &M) {
    auto Full = ByteBounded.classify(M, scope(), {{"ext", 4096, true}}, {S});
    ASSERT_FALSE(static_cast<bool>(Full));
    EXPECT_EQ(errorToErrorCode(Full.takeError()),
              std::make_error_code(std::errc::no_buffer_space));
  });
  EXPECT_EQ(ByteBounded.groupCount(), 0u);
  EXPECT_EQ(ByteBounded.identityBytes(), 0u);
}

static void checkFullCandidateDirectory(bool ExhaustGroups) {
  auto TSM = parse("define i32 @f() { ret i32 7 }");
  PgoFunctionSchema Schema{"f", 1, 2, 1, 0, 0, 0};
  TSM.withModuleDo([&](Module &M) {
    EJitCandidateDirectory Probe;
    cantFail(Probe.classify(M, scope(), {}, {Schema}));
    const uint64_t Bytes = Probe.identityBytes();
    ASSERT_GT(Bytes, 0u);
    EJitCandidateLimits Limits;
    Limits.maxGroups = ExhaustGroups ? 1 : 2;
    Limits.maxIdentityBytes = ExhaustGroups ? 2 * Bytes : Bytes;
    EJitCandidateDirectory D(Limits);
    auto First = cantFail(D.classify(M, scope(), {}, {Schema}));
    EXPECT_FALSE(First.existing);
    EXPECT_EQ(D.groupCount(), 1u);
    EXPECT_EQ(D.identityBytes(), Bytes);

    auto Other = Schema;
    ++Other.funcHash;
    auto Full = D.classify(M, scope(), {}, {Other});
    ASSERT_FALSE(static_cast<bool>(Full));
    const std::string Reason =
        ExhaustGroups ? "group count" : "total identity bytes";
    EXPECT_EQ(
        toString(Full.takeError()),
        "prepared-code: candidate directory budget exceeded: " + Reason +
            ", groups=1, maxGroups=" + std::to_string(Limits.maxGroups) +
            ", identityBytes=" + std::to_string(Bytes) +
            ", maxIdentityBytes=" + std::to_string(Limits.maxIdentityBytes) +
            ", requestedBytes=" + std::to_string(Bytes));
    EXPECT_EQ(D.groupCount(), 1u);
    EXPECT_EQ(D.identityBytes(), Bytes);

    auto Hit = cantFail(D.classify(M, scope(), {}, {Schema}));
    EXPECT_TRUE(Hit.existing);
    EXPECT_EQ(Hit.groupId, First.groupId);
    EXPECT_EQ(D.groupCount(), 1u);
    EXPECT_EQ(D.identityBytes(), Bytes);
  });
}

TEST(EJitCandidateDirectory, ExactGroupLimitKeepsExistingMatch) {
  checkFullCandidateDirectory(/*ExhaustGroups=*/true);
}

TEST(EJitCandidateDirectory, ExactIdentityByteLimitKeepsExistingMatch) {
  checkFullCandidateDirectory(/*ExhaustGroups=*/false);
}

TEST(EJitCandidateDirectory, DefaultByteBudgetGrowsBeyond16MiBAndStopsAt24MiB) {
  constexpr uint64_t MiB = 1024 * 1024;
  EXPECT_EQ(EJitCandidateLimits{}.maxIdentityBytes, 24 * MiB);
  EXPECT_EQ(EJitCandidateLimits{}.maxGroups, 4096u);
  auto TSM = parse("define i32 @f() { ret i32 7 }");
  EJitCandidateDirectory Directory;
  TSM.withModuleDo([&](Module &M) {
    auto *Data = ConstantDataArray::getString(
        M.getContext(), std::string(512 * 1024, 'x'), false);
    auto *G = new GlobalVariable(M, Data->getType(), true,
                                GlobalValue::PrivateLinkage, Data, "table");
    G->setUnnamedAddr(GlobalValue::UnnamedAddr::Global);
    uint64_t FirstGroup = 0;
    bool Full = false;
    for (unsigned I = 0; I != 64; ++I) {
      PgoFunctionSchema Schema{"f", I + 1, 2, 1, 0, 0, 0};
      auto Result = Directory.classify(M, scope(), {}, {Schema});
      if (!Result) {
        const std::string Detail = toString(Result.takeError());
        EXPECT_NE(Detail.find("total identity bytes"), std::string::npos);
        EXPECT_NE(Detail.find("maxIdentityBytes=25165824"), std::string::npos);
        Full = true;
        break;
      }
      EXPECT_FALSE(Result->existing);
      if (!I)
        FirstGroup = Result->groupId;
    }
    ASSERT_TRUE(Full);
    EXPECT_GT(Directory.identityBytes(), 16 * MiB);
    EXPECT_LE(Directory.identityBytes(), 24 * MiB);
    EXPECT_LT(Directory.groupCount(), EJitCandidateLimits{}.maxGroups);
    const uint64_t Bytes = Directory.identityBytes();
    PgoFunctionSchema FirstSchema{"f", 1, 2, 1, 0, 0, 0};
    auto Hit = cantFail(Directory.classify(M, scope(), {}, {FirstSchema}));
    EXPECT_TRUE(Hit.existing);
    EXPECT_EQ(Hit.groupId, FirstGroup);
    EXPECT_EQ(Directory.identityBytes(), Bytes);
  });
}

TEST(EJitCandidateDirectory,
     HundredEntriesKeepExactHitsAfterConfiguredGroupLimit) {
  constexpr unsigned Entries = 100, Versions = 10;
  EJitCandidateLimits Limits;
  Limits.maxGroups = 128;
  EJitCandidateDirectory Directory(Limits);
  auto TSM = parse("define i32 @f() { ret i32 7 }");
  unsigned Opened = 0, Hits = 0, Rejected = 0;
  TSM.withModuleDo([&](Module &M) {
    auto &F = *M.getFunction("f");
    auto *Ret = cast<ReturnInst>(F.getEntryBlock().getTerminator());
    // Each entry first gets one group. The second version needs another
    // group; all later versions match the first, even after admission fills.
    for (unsigned V = 0; V < Versions; ++V)
      for (unsigned E = 0; E < Entries; ++E) {
        std::string Entry = "f_" + std::to_string(E);
        F.setName(Entry);
        Ret->setOperand(0, ConstantInt::get(F.getReturnType(), V == 1 ? 8 : 7));
        PgoFunctionSchema Schema{Entry, 1, 2, 1, 0, 0, 0};
        auto Result = Directory.classify(M, scope(Entry), {}, {Schema});
        if (!Result) {
          EXPECT_EQ(V, 1u);
          EXPECT_EQ(errorToErrorCode(Result.takeError()),
                    std::make_error_code(std::errc::no_buffer_space));
          ++Rejected;
        } else if (Result->existing) {
          EXPECT_GE(V, 2u);
          ++Hits;
        } else {
          ++Opened;
        }
      }
  });
  EXPECT_EQ(Opened, 128u);
  EXPECT_EQ(Directory.groupCount(), 128u);
  EXPECT_EQ(Hits, 800u);
  EXPECT_EQ(Rejected, 72u);
  RecordProperty("opened_groups", Opened);
  RecordProperty("exact_hits", Hits);
  RecordProperty("budget_rejections", Rejected);
}

TEST(EJitCandidateDirectory, RealPreservedCellPrefixRetainsDynamicSemantics) {
  struct CellData {
    int32_t frozen;
    int32_t dynamic;
  } Data[10];
  for (unsigned I = 0; I != 10; ++I)
    Data[I] = {100, static_cast<int32_t>(I)};
  Data[1].frozen = 200;
  Data[2].frozen = 200;
  Data[3].frozen = 300;
  std::vector<EJitCodeBinding> Bindings = {{"candidate_sink_even", 4096, true},
                                           {"candidate_sink_odd", 8192, true}};
  EJitCandidateDirectory D({}, collideCandidateHash);
  auto Run = [&](unsigned Cell) {
    LLVMContext C;
    auto M = makeCandidateCellPgoModule(C);
    PeriodArrayRegistry R;
    R.registerArray("cell", "g_candidate_cells", Data, 10);
    EJitOptimizer O(R, true);
    EJitCandidateCapture Capture(D, scope("candidate_cell_pgo"), Bindings);
    SpecializationContext X;
    X.fnName = "candidate_cell_pgo";
    X.dimensions.push_back({"cell", static_cast<uint8_t>(Cell)});
    X.tier = CompileTier::Instrumented;
    X.candidateCapture = &Capture;
    O.runPipeline(*M, X);
    bool HasLoad = false, HasStore = false, HasSinkCall = false;
    for (Function &F : *M)
      for (BasicBlock &BB : F)
        for (Instruction &I : BB) {
          HasLoad |= isa<LoadInst>(I);
          HasStore |= isa<StoreInst>(I);
          if (auto *CB = dyn_cast<CallBase>(&I))
            if (Function *Callee = CB->getCalledFunction())
              HasSinkCall |= Callee->getName().starts_with("candidate_sink_");
        }
    EXPECT_TRUE(HasLoad);
    EXPECT_TRUE(HasStore);
    EXPECT_TRUE(HasSinkCall);
    return cantFail(Capture.takeResult());
  };
  auto A = Run(1);
  auto B = Run(2);
  auto C = Run(3);
  EXPECT_EQ(A.groupId, B.groupId);
  EXPECT_NE(A.groupId, C.groupId);
}

TEST(EJitCandidateDirectory, MultipleActualFrozenValuesAndUnchangedIdentity) {
  struct Row { uint32_t a, b; } Rows[2] = {{3, 5}, {17, 9}};
  const char *IR = R"(
    %Row = type { i32, i32 }
    @rows = external global [2 x %Row], !ejit.metadata !0
    define i32 @f(i64 %cell, i32 %x) !ejit.metadata !4 {
      %p = getelementptr [2 x %Row], ptr @rows, i64 0, i64 %cell, i32 0
      %q = getelementptr [2 x %Row], ptr @rows, i64 0, i64 %cell, i32 1
      %a = load i32, ptr %p, !ejit.period_const !7
      %b = load i32, ptr %q, !ejit.period_const !7
      %v = mul i32 %a, %x
      %r = add i32 %v, %b
      ret i32 %r
    }
    !0 = !{!1, !2, !3}
    !1 = !{!"ejit_group_indexed", !"cell", i64 2}
    !2 = !{!"ejit_period_const_field", i64 0}
    !3 = !{!"ejit_period_const_field", i64 4}
    !4 = !{!5, !6}
    !5 = !{!"ejit_entry"}
    !6 = !{!"ejit_dim", !"cell", i32 0}
    !7 = !{}
  )";
  PeriodArrayRegistry Registry;
  Registry.registerArray("cell", "rows", Rows, 2);
  EJitOptimizer O(Registry, true);
  EJitCandidateDirectory Directory;
  auto Run = [&](unsigned Cell) {
    EJitCandidateCapture Capture(Directory, scope(),
        {{"rows", reinterpret_cast<uintptr_t>(Rows), false}}, {true, 256});
    auto TSM = parse(IR);
    TSM.withModuleDo([&](Module &M) {
      SpecializationContext X;
      X.fnName = "f";
      X.tier = CompileTier::Instrumented;
      X.dimensions.push_back({"cell", static_cast<uint8_t>(Cell)});
      X.candidateCapture = &Capture;
      O.clearAnalyses();
      O.runPipeline(M, X);
      ASSERT_EQ(Capture.frozen.count, 2u);
      EXPECT_EQ(Capture.frozen.omitted, 0u);
      for (Function &F : M)
        for (BasicBlock &BB : F)
          for (Instruction &I : BB)
            EXPECT_EQ(I.getMetadata(FrozenSiteMD), nullptr);
      O.clearAnalyses();
    });
    return cantFail(Capture.takeResult());
  };
  auto A = Run(0);
  auto B = Run(1);
  ASSERT_TRUE(B.diagnostic);
  const auto &D = B.diagnostic->frozen;
  ASSERT_TRUE(D.available);
  EXPECT_FALSE(D.incomplete);
  EXPECT_EQ(D.compared, 2u);
  ASSERT_EQ(D.shown, 2u);
  EXPECT_STREQ(D.differences[0].peer, "i32 3");
  EXPECT_STREQ(D.differences[0].request, "i32 17");
  EXPECT_STREQ(D.differences[1].peer, "i32 5");
  EXPECT_STREQ(D.differences[1].request, "i32 9");
  Rows[1] = Rows[0];
  auto Same = Run(1);
  EXPECT_TRUE(Same.existing);
  EXPECT_EQ(Same.groupId, A.groupId);
}

TEST(EJitFinalCodeIdentity, NormalizesDisplayNamesAndModulePaths) {
  auto A = prepare(Simple);
  auto B = prepare(R"(
    source_filename = "/another/path/cell5.c"
    define i32 @f(i32 %real_cell) {
    entry:
      %long_display_name = add i32 %real_cell, 7
      ret i32 %long_display_name
    })");
  ASSERT_TRUE(A && B);
  EXPECT_TRUE(A->identity().equals(B->identity()));
}

static void setSliceSummary(Module &M, unsigned Cell,
                            ProfileSummary::Kind Kind = ProfileSummary::PSK_Instr,
                            bool Partial = false) {
  // Each cell sampled 64 calls, with a different trip count in a loop that
  // disappeared during final optimization.
  uint64_t Total = 64 * (100 + Cell * 1344);
  ProfileSummary PS(Kind, {{990000, Total - 64, 1}, {999999, 64, 2}},
                    Total, Total - 64, 64, Total - 64, 2, 1, Partial);
  M.setProfileSummary(PS.getMD(M.getContext()), Kind);
}

TEST(EJitFinalCodeIdentity, KeepsProfileAndModuleDifferencesOutsideSummary) {
  auto Make = [](unsigned Cell, unsigned Weight, unsigned EntryCount,
                 unsigned Flag, ProfileSummary::Kind Kind, bool Partial) {
    auto TSM = parse(R"(
      define i32 @f(i1 %cond) {
        br i1 %cond, label %yes, label %no
      yes:
        ret i32 7
      no:
        ret i32 0
      })");
    TSM.withModuleDo([&](Module &M) {
      setSliceSummary(M, Cell, Kind, Partial);
      M.addModuleFlag(Module::Error, "example-policy", Flag);
      Function *F = M.getFunction("f");
      F->setEntryCount(EntryCount);
      MDBuilder MDB(M.getContext());
      F->getEntryBlock().getTerminator()->setMetadata(
          LLVMContext::MD_prof, MDB.createBranchWeights(Weight, 1));
    });
    return cantFail(EJitPreparedCode::create(std::move(TSM), scope(), {}));
  };
  auto Kind = ProfileSummary::PSK_Instr;
  auto A = Make(0, 8, 64, 1, Kind, false);
  auto Same = [&](const std::unique_ptr<EJitPreparedCode> &B) {
    return A->identity().equals(B->identity());
  };
  EXPECT_TRUE(Same(Make(1, 8, 64, 1, Kind, false)));
  EXPECT_FALSE(Same(Make(1, 9, 64, 1, Kind, false)));
  EXPECT_FALSE(Same(Make(1, 8, 65, 1, Kind, false)));
  EXPECT_FALSE(Same(Make(1, 8, 64, 2, Kind, false)));
  for (auto K : {ProfileSummary::PSK_Instr, ProfileSummary::PSK_CSInstr,
                 ProfileSummary::PSK_Sample}) {
    bool Partial = K == Kind;
    auto B = Make(0, 8, 64, 1, K, Partial);
    auto C = Make(1, 8, 64, 1, K, Partial);
    EXPECT_FALSE(Same(B));
    EXPECT_FALSE(B->identity().equals(C->identity()));
  }
}

TEST(EJitFinalCodeIdentity, FinalPreservedRootsKeepCaptureAndExactIdentity) {
  alignas(64) uint32_t First[48] = {}, Second[48] = {};
  void *Slot = First;
  const char *IR = R"(
    @cfg = external global ptr, !ejit.metadata !0
    define i32 @f(i8 %cell, i16 %slot) !ejit.metadata !2 {
      %root = load ptr, ptr @cfg
      %c = zext i8 %cell to i64
      %row = mul i64 %c, 8
      %s = and i16 %slot, 7
      %wide = zext i16 %s to i64
      %idx = add i64 %row, %wide
      %p = getelementptr i32, ptr %root, i64 %idx
      %v = load i32, ptr %p, !ejit.period_const !7
      ret i32 %v
    }
    !0 = !{!1}
    !1 = !{!"ejit_group_indexed", !"cell", i32 0}
    !2 = !{!3, !4}
    !3 = !{!"ejit_entry"}
    !4 = !{!"ejit_dim", !"cell", i32 0}
    !7 = !{}
  )";
  auto Run = [&](uint8_t Cell, void *Pointee) {
    Slot = Pointee;
    PeriodArrayRegistry Registry;
    Registry.registerArray("cell", "cfg", &Slot, 0);
    EXPECT_TRUE(Registry.registerPointerPeriodBounds("cfg", Slot, sizeof(First)));
    EJitOptimizer O(Registry, true);
    EJitCandidateDirectory Directory;
    EJitCandidateCapture Capture(Directory, scope(), {}, {true, 256});
    auto TSM = parse(IR);
    TSM.withModuleDo([&](Module &M) {
      SpecializationContext X;
      X.fnName = "f";
      X.tier = CompileTier::PGOUse;
      X.dimensions.push_back({"cell", Cell});
      X.candidateCapture = &Capture;
      O.runPipeline(M, X);
      EXPECT_EQ(Capture.frozen.count, 1u);
      EXPECT_EQ(Capture.frozen.omitted, 0u);
      unsigned Fields = 0;
      for (BasicBlock &BB : *M.getFunction("f"))
        for (Instruction &I : BB)
          if (auto *LI = dyn_cast<LoadInst>(&I)) {
            EXPECT_TRUE(LI->getType()->isIntegerTy(32));
            ++Fields;
          }
      EXPECT_EQ(Fields, 1u);
      EXPECT_FALSE(M.getFunction("f")->getArg(0)->use_empty());
      EXPECT_FALSE(verifyModule(M, &errs()));
      O.clearAnalyses();
    });
    return cantFail(EJitPreparedCode::create(std::move(TSM), scope(), {}));
  };
  auto A = Run(0, First);
  auto Same = Run(5, First);
  auto Different = Run(5, Second);
  ASSERT_TRUE(A && Same && Different);
  EXPECT_TRUE(A->identity().equals(Same->identity()));
  EXPECT_FALSE(A->identity().equals(Different->identity()));
}

TEST(EJitFinalCodeIdentity, FrozenProvenanceDoesNotChangeIdentity) {
  auto A = prepare(Simple);
  auto B = prepare(R"(
    define i32 @f(i32 %x) {
      %r = add i32 %x, 7, !ejit.reuse.frozen.site !0
      ret i32 %r
    }
    !0 = !{i64 999, !"diagnostic-only"}
  )");
  EXPECT_TRUE(A->identity().equals(B->identity()));
}

static void checkFieldWitnessSixCellsSixTrps(bool HelperReturn) {
  struct Row { uint32_t Value[6]; };
  alignas(64) Row Rows[13]{};
  void *Left = Rows;
  void *Right = Rows + 6; // Deliberately adjacent registered objects.
  const char *IR = R"(
    @cfg = external global ptr, !ejit.metadata !0
    @other = external global ptr, !ejit.metadata !0
    define i32 @f(i8 %cell, i8 %trp, i1 %choose) !ejit.metadata !2 {
      %a = load ptr, ptr @cfg
      %b = load ptr, ptr @other
      %root = select i1 %choose, ptr %a, ptr %b
      %c = zext i8 %cell to i64
      %t = zext i8 %trp to i64
      %p = getelementptr [6 x i32], ptr %root, i64 %c, i64 %t
      %v = load i32, ptr %p, !ejit.period_const !7
      ret i32 %v
    }
    !0 = !{!1, !8}
    !1 = !{!"ejit_group_indexed", !"cell", i32 0}
    !2 = !{!3, !4, !5}
    !3 = !{!"ejit_entry"}
    !4 = !{!"ejit_dim", !"cell", i32 0}
    !5 = !{!"ejit_dim", !"trp", i32 1}
    !7 = !{}
    !8 = !{!"ejit_pointer_layout", i64 24, !9}
    !9 = !{i64 0, i64 24}
  )";
  for (bool DifferentMembers : {false, true}) {
    for (unsigned C = 0; C != 6; ++C)
      for (unsigned T = 0; T != 6; ++T)
        Rows[C].Value[T] = Rows[C + 6].Value[T] =
            37 + (DifferentMembers ? C * 6 + T : 0);
    std::vector<std::unique_ptr<EJitPreparedCode>> Groups;
    for (uint8_t Cell = 0; Cell != 6; ++Cell)
      for (uint8_t Trp = 0; Trp != 6; ++Trp) {
        SCOPED_TRACE(::testing::Message() << DifferentMembers << ','
                     << unsigned(Cell) << ',' << unsigned(Trp));
        PeriodArrayRegistry Registry;
        Registry.registerArray("cell", "cfg", &Left, 0);
        Registry.registerArray("cell", "other", &Right, 0);
        ASSERT_TRUE(Registry.registerPointerPeriodBounds("cfg", Left, 6 * sizeof(Row)));
        ASSERT_TRUE(Registry.registerPointerPeriodBounds("other", Right, 6 * sizeof(Row)));
        EJitOptimizer O(Registry, true);
        EJitCandidateDirectory Directory;
        EJitCandidateCapture Capture(Directory, scope(), {}, {true, 256});
        auto TSM = parse(IR);
        TSM.withModuleDo([&](Module &M) {
          if (HelperReturn) {
            auto &C = M.getContext();
            auto *Entry = M.getFunction("f");
            GetElementPtrInst *Old = nullptr;
            for (BasicBlock &BB : *Entry)
              for (Instruction &I : BB)
                if (I.getName() == "p") Old = cast<GetElementPtrInst>(&I);
            ASSERT_NE(Old, nullptr);
            auto *Helper = Function::Create(
                FunctionType::get(PointerType::getUnqual(C),
                    {Type::getInt8Ty(C), Type::getInt8Ty(C)}, false),
                GlobalValue::InternalLinkage, "get_cfg", M);
            Helper->addFnAttr(Attribute::NoInline);
            IRBuilder<> H(BasicBlock::Create(C, "entry", Helper));
            auto *Root = H.CreateLoad(PointerType::getUnqual(C),
                                      M.getGlobalVariable("cfg"));
            auto *CI = H.CreateZExt(Helper->getArg(0), H.getInt64Ty());
            auto *TI = H.CreateZExt(Helper->getArg(1), H.getInt64Ty());
            H.CreateRet(H.CreateGEP(Old->getSourceElementType(), Root, {CI, TI}));
            IRBuilder<> B(Old);
            Old->replaceAllUsesWith(B.CreateCall(
                Helper, {Entry->getArg(0), Entry->getArg(1)}));
            Old->eraseFromParent();
          }
          SpecializationContext X;
          X.fnName = "f";
          X.tier = CompileTier::PGOUse;
          X.dimensions.push_back({"cell", Cell});
          X.dimensions.push_back({"trp", Trp});
          X.candidateCapture = &Capture;
          O.runPipeline(M, X);
          EXPECT_GE(Capture.frozen.count, 1u);
          EXPECT_EQ(Capture.frozen.omitted, 0u);
          for (BasicBlock &BB : *M.getFunction("f"))
            for (Instruction &I : BB)
              EXPECT_FALSE(isa<LoadInst>(I));
          auto *V = dyn_cast<ConstantInt>(cast<ReturnInst>(
              M.getFunction("f")->back().getTerminator())->getReturnValue());
          ASSERT_NE(V, nullptr);
          EXPECT_EQ(V->getZExtValue(), Rows[Cell].Value[Trp]);
          EXPECT_FALSE(verifyModule(M, &errs()));
          O.clearAnalyses();
        });
        auto Code = cantFail(EJitPreparedCode::create(std::move(TSM), scope(), {}));
        ASSERT_TRUE(Code);
        bool Found = false;
        for (const auto &Group : Groups)
          Found |= Group->identity().equals(Code->identity());
        if (!Found) Groups.push_back(std::move(Code));
      }
    EXPECT_EQ(Groups.size(), DifferentMembers ? 36u : 1u);
  }
}

TEST(EJitFinalCodeIdentity, SelectFieldWitnessSixCellsSixTrps) {
  checkFieldWitnessSixCellsSixTrps(false);
}

TEST(EJitFinalCodeIdentity, HelperReturnWitnessSixCellsSixTrps) {
  checkFieldWitnessSixCellsSixTrps(true);
}

TEST(EJitFinalCodeIdentity, RetainsConstantsHelperBodiesAndSemanticMetadata) {
  const char *Pairs[][2] = {
      {Simple, "define i32 @f(i32 %x) { %y = add i32 %x, 9 ret i32 %y }"},
      {"define float @f() { ret float 0.0 }",
       "define float @f() { ret float -0.0 }"},
      {"define i32 @f() { %r = call i32 @h() ret i32 %r } define internal i32 "
       "@h() { ret i32 1 }",
       "define i32 @f() { %r = call i32 @h() ret i32 %r } define internal i32 "
       "@h() { ret i32 2 }"},
      {"define i32 @f(ptr %p) { %r = load i32, ptr %p, !range !0 ret i32 %r } "
       "!0 = !{i32 0, i32 10}",
       "define i32 @f(ptr %p) { %r = load i32, ptr %p, !range !0 ret i32 %r } "
       "!0 = !{i32 0, i32 20}"},
      {"define i32 @f(i32 %x) nounwind { ret i32 %x }",
       "define i32 @f(i32 %x) { ret i32 %x }"},
      {"define i32 @f(i32 %x) !prof !0 { ret i32 %x } !0 = "
       "!{!\"function_entry_count\", i64 64}",
       "define i32 @f(i32 %x) !prof !0 { ret i32 %x } !0 = "
       "!{!\"function_entry_count\", i64 65}"},
      {"@v = private unnamed_addr constant i32 7 define i32 @f() { %r = load "
       "i32, ptr @v ret i32 %r }",
       "@v = private unnamed_addr constant i32 9 define i32 @f() { %r = load "
       "i32, ptr @v ret i32 %r }"}};
  for (const auto &Pair : Pairs) {
    auto A = prepare(Pair[0]);
    auto B = prepare(Pair[1]);
    ASSERT_TRUE(A && B);
    EXPECT_FALSE(A->identity().equals(B->identity()));
  }
}

static void checkConstantCodeIdentities(StringRef First, StringRef Different) {
  std::string Same =
      "source_filename = \"another-cell.c\"\n" + First.str();
  auto A = prepare(First);
  auto B = prepare(Same);
  auto C = prepare(Different);
  ASSERT_TRUE(A && B && C);
  EXPECT_TRUE(A->identity().equals(B->identity()));
  EXPECT_FALSE(A->identity().equals(C->identity()));

  EJitCandidateDirectory Directory({}, collideCandidateHash);
  auto FirstCandidate = captureCandidate(Directory, First, {});
  auto SameCandidate = captureCandidate(Directory, Same, {});
  auto DifferentCandidate = captureCandidate(Directory, Different, {});
  EXPECT_FALSE(FirstCandidate.existing);
  EXPECT_TRUE(SameCandidate.existing);
  EXPECT_EQ(FirstCandidate.groupId, SameCandidate.groupId);
  EXPECT_FALSE(DifferentCandidate.existing);
  EXPECT_NE(FirstCandidate.groupId, DifferentCandidate.groupId);
  EXPECT_EQ(Directory.groupCount(), 2u);
}

TEST(EJitFinalCodeIdentity, PointerConstantsRemainExactInFinalAndCandidateCode) {
  const char *Pairs[][2] = {
      {"define ptr @f() { ret ptr null }",
       "define ptr @f() { ret ptr inttoptr (i64 4096 to ptr) }"},
      {"define ptr @f() { ret ptr inttoptr (i64 4096 to ptr) }",
       "define ptr @f() { ret ptr inttoptr (i64 8192 to ptr) }"},
      {"define ptr @f() { ret ptr inttoptr (i64 4096 to ptr) }",
       "define ptr @f() { ret ptr inttoptr (i64 4294971392 to ptr) }"}};
  for (const auto &Pair : Pairs) {
    SCOPED_TRACE(Pair[1]);
    checkConstantCodeIdentities(Pair[0], Pair[1]);
  }
}

TEST(EJitFinalCodeIdentity, WideIntegerHighBitsRemainInFinalAndCandidateCode) {
  const unsigned Cases[][2] = {
      {65, 64}, {127, 64}, {127, 126}, {128, 64}, {128, 127}};
  for (const auto &Case : Cases) {
    const unsigned Width = Case[0], Bit = Case[1];
    SCOPED_TRACE(Width);
    SCOPED_TRACE(Bit);
    APInt Low(Width, 7);
    APInt High = Low;
    High.setBit(Bit);
    ASSERT_EQ(Low.trunc(64), High.trunc(64));
    ASSERT_NE(Low, High);
    std::string Ty = "i" + std::to_string(Width);
    std::string Prefix = "define " + Ty + " @f() { ret " + Ty + " ";
    checkConstantCodeIdentities(
        Prefix + llvm::toString(Low, 10, false) + " }",
        Prefix + llvm::toString(High, 10, false) + " }");
  }
}

TEST(EJitFinalCodeIdentity, BindingOrderIsNormalizedButAddressesAreNot) {
  const char *IR = R"(@v = external global i32
    declare i32 @callee(i32)
    define i32 @f() {
      %v = load i32, ptr @v
      %r = call i32 @callee(i32 %v)
      ret i32 %r
    })";
  std::vector<EJitCodeBinding> Bindings = {{"v", 4096, false},
                                           {"callee", 8192, true}};
  auto A = prepare(IR, scope(), Bindings);
  std::swap(Bindings[0], Bindings[1]);
  auto B = prepare(IR, scope(), Bindings);
  Bindings[1].address += 64;
  auto C = prepare(IR, scope(), Bindings);
  ASSERT_TRUE(A && B && C);
  EXPECT_TRUE(A->identity().equals(B->identity()));
  EXPECT_FALSE(A->identity().equals(C->identity()));
}

TEST(EJitBindingGeneration, IsStableForExactBindingsAndChangesOnMeaningfulEdit) {
  std::vector<EJitCodeBinding> A = {{"data", 0x1000, false},
                                    {"callee", 0x2000, true}};
  std::vector<EJitCodeBinding> Reordered = {A[1], A[0]};
  EXPECT_EQ(EJitBindingGeneration(A), EJitBindingGeneration(Reordered));

  auto AddressChanged = A;
  AddressChanged[0].address = 0x1004;
  EXPECT_NE(EJitBindingGeneration(A), EJitBindingGeneration(AddressChanged));

  auto KindChanged = A;
  KindChanged[1].callable = false;
  EXPECT_NE(EJitBindingGeneration(A), EJitBindingGeneration(KindChanged));

  auto BindingAdded = A;
  BindingAdded.push_back({"other", 0x3000, true});
  EXPECT_NE(EJitBindingGeneration(A), EJitBindingGeneration(BindingAdded));
}

TEST(EJitFinalCodeIdentity, SourcePolicyGenerationAndTargetRemainInIdentity) {
  auto Original = prepare(Simple);
  ASSERT_TRUE(Original);
  for (unsigned I = 0; I < 3; ++I) {
    auto S = scope();
    if (I == 0)
      S.source[0] ^= 1;
    if (I == 1)
      S.compilerPolicy += "/other-relocation-model";
    if (I == 2)
      ++S.bindingGeneration;
    auto Other = prepare(Simple, S);
    ASSERT_TRUE(Other);
    EXPECT_FALSE(Original->identity().equals(Other->identity()));
  }
  auto TSM = parse(Simple);
  TSM.withModuleDo([](Module &M) {
    M.setTargetTriple(Triple("aarch64_be-none-elf"));
    M.setDataLayout("E-m:e-i64:64-i128:128-n32:64-S128");
  });
  auto Big = EJitPreparedCode::create(std::move(TSM), scope(), {});
  ASSERT_TRUE(static_cast<bool>(Big));
  EXPECT_FALSE(Original->identity().equals((*Big)->identity()));
}

TEST(EJitFinalCodeIdentity, RejectsIndependentOrAddressObservableState) {
  const char *IRs[] = {
      "@counter = internal global i64 0 define i32 @f() { ret i32 1 }",
      "@x = internal constant i32 7 define ptr @f() { ret ptr @x }",
      "@x = internal thread_local global i32 0 define i32 @f() { ret i32 1 }",
      "@table = private unnamed_addr constant [1 x ptr] [ptr @h] define "
      "internal void @h() { ret void } define ptr @f() { ret ptr @table }",
      "@a = alias i32 (), ptr @f define i32 @f() { ret i32 1 }",
      "module asm \"nop\" define i32 @f() { ret i32 1 }",
      "define void @f() { call void asm sideeffect \"\", \"\"() ret void }",
      "@pc = private unnamed_addr constant ptr blockaddress(@f, %b) define "
      "void @f() { br label %b b: ret void }"};
  for (const char *IR : IRs) {
    auto P = EJitPreparedCode::create(parse(IR), scope(), {});
    EXPECT_FALSE(static_cast<bool>(P)) << IR;
    if (!P)
      consumeError(P.takeError());
  }
}

TEST(EJitFinalCodeIdentity, AotExtractedExternalConstLookupIsShareable) {
  auto Aot = parse(R"(
    @lut = dso_local constant [8 x i32]
      [i32 29119416, i32 -9472851, i32 340682231, i32 1148365025,
       i32 90081305, i32 -4723841, i32 1776803407, i32 -731575397]
    define i32 @f(i64 %slot) !ejit.metadata !0 {
      %idx = and i64 %slot, 7
      %p = getelementptr inbounds [8 x i32], ptr @lut, i64 0, i64 %idx
      %v = load i32, ptr %p, align 4
      ret i32 %v
    }
    !0 = distinct !{!1}
    !1 = !{!"ejit_entry"}
  )");
  ASSERT_TRUE(Aot);
  std::string Bitcode;
  Aot.withModuleDo([&](Module &M) {
    ModuleAnalysisManager MAM;
    EJitRegisterBitcodePass().run(M, MAM);
    auto *Blob = M.getGlobalVariable("__ejit_bitcode", true);
    ASSERT_NE(Blob, nullptr);
    auto *Bytes = dyn_cast<ConstantDataArray>(Blob->getInitializer());
    ASSERT_NE(Bytes, nullptr);
    Bitcode = Bytes->getRawDataValues().str();
  });
  ASSERT_FALSE(Bitcode.empty());
  auto Context = std::make_unique<LLVMContext>();
  auto Extracted = parseBitcodeFile(MemoryBufferRef(Bitcode, "const-lookup"),
                                   *Context);
  ASSERT_TRUE(bool(Extracted)) << toString(Extracted.takeError());
  auto &M = **Extracted;
  auto *Table = M.getNamedGlobal("lut");
  ASSERT_NE(Table, nullptr);
  ASSERT_TRUE(Table->isConstant());
  ASSERT_TRUE(Table->hasExternalLinkage());
  ASSERT_FALSE(Table->isDeclaration());
  ASSERT_FALSE(Table->use_empty());

  // Both prefix grouping and final preparation accept this lookup.
  EJitCandidateDirectory Directory;
  const PgoFunctionSchema Schema{"f", 1, 2, 1, 0, 0, 0};
  auto First = Directory.classify(M, scope(), {}, {Schema});
  ASSERT_TRUE(bool(First)) << toString(First.takeError());
  auto Second = Directory.classify(M, scope(), {}, {Schema});
  ASSERT_TRUE(bool(Second)) << toString(Second.takeError());
  EXPECT_TRUE(Second->existing);

  PeriodArrayRegistry Registry;
  EJitOptimizer Optimizer(Registry, /*PreserveDimensions=*/true);
  SpecializationContext Spec;
  Spec.fnName = "f";
  Spec.optLevel = OptimizationLevel::L2;
  Spec.tier = CompileTier::PGOUse;
  Optimizer.runPipeline(M, Spec);
  Table = M.getNamedGlobal("lut");
  ASSERT_NE(Table, nullptr);
  ASSERT_FALSE(Table->use_empty());
  ASSERT_FALSE(Table->isDeclaration());
  auto Final = EJitPreparedCode::create(
      orc::ThreadSafeModule(std::move(*Extracted), std::move(Context)), scope(),
      {});
  ASSERT_TRUE(bool(Final)) << toString(Final.takeError());
}

TEST(EJitFinalCodeIdentity, LookupProofFollowsMixedAndLoopCarriedPointers) {
  EXPECT_TRUE(prepare(R"(
    @Foo.xxx = internal constant [2 x i32] [i32 1, i32 2]
    define i32 @f(ptr %other, i1 %c) {
    entry:
      %s = select i1 %c, ptr %other,
        ptr getelementptr ([2 x i32], ptr @Foo.xxx, i64 0, i64 1)
      br label %loop
    loop:
      %p = phi ptr [ %s, %entry ], [ %p, %loop ]
      %addr = bitcast ptr %p to ptr
      %r = load i32, ptr %addr
      br i1 %c, label %exit, label %loop
    exit:
      ret i32 %r
    })"));
}

TEST(EJitFinalCodeIdentity, PrivateStringPassedToPutsNeedsUnnamedAddr) {
  for (bool Unnamed : {true, false}) {
    std::string IR = "@msg = private ";
    if (Unnamed)
      IR += "unnamed_addr ";
    IR += R"(constant [3 x i8] c"ok\00"
      declare i32 @puts(ptr)
      define i32 @f() {
        %r = call i32 @puts(ptr @msg)
        ret i32 %r
      })";
    auto P =
        EJitPreparedCode::create(parse(IR), scope(), {{"puts", 4096, true}});
    if (Unnamed) {
      ASSERT_TRUE(bool(P)) << toString(P.takeError());
    } else {
      ASSERT_FALSE(bool(P));
      std::string Reason = toString(P.takeError());
      EXPECT_TRUE(StringRef(Reason).contains(
          "address-observable defined global: call: @msg"))
          << Reason;
    }
  }
}

TEST(EJitFinalCodeIdentity, LookupProofRejectsEveryNonReadExit) {
  for (StringRef Body :
       {"%r = icmp eq ptr %p, %out", "%r = ptrtoint ptr %p to i64",
        "%r = addrspacecast ptr %p to ptr addrspace(1)",
        "store ptr %p, ptr %out", "store i32 9, ptr %p",
        "store i32 9, ptr @Foo.xxx", "call void @sink(ptr %p)",
        "%r = load volatile i32, ptr %p",
        "%r = load atomic i32, ptr %p monotonic, align 4",
        "%r = atomicrmw add ptr %p, i32 1 monotonic",
        "store i64 ptrtoint (ptr @Foo.xxx to i64), ptr %out"}) {
    SCOPED_TRACE(Body.str());
    auto M = parse((Twine("@Foo.xxx = private constant i32 0\n"
                          "declare void @sink(ptr)\n"
                          "define void @f(i1 %c, ptr %out) {\n"
                          "%p = select i1 %c, ptr @Foo.xxx, ptr %out\n"
                          "%ok = load i32, ptr %p\n") +
                    Body + "\nret void }")
                       .str());
    auto P =
        EJitPreparedCode::create(std::move(M), scope(), {{"sink", 4096, true}});
    ASSERT_FALSE(bool(P));
    std::string Why = toString(P.takeError());
    EXPECT_TRUE(StringRef(Why).contains("address-observable")) << Why;
    EXPECT_TRUE(StringRef(Why).contains("@Foo.xxx linkage=private constant=1"))
        << Why;
  }
}

TEST(EJitFinalCodeIdentity, RepeatedPhiEdgesConsumeLookupBudget) {
  auto M = parse(R"(
    @lut = internal constant i32 9
    define i32 @f(i32 %i) {
    entry:
      switch i32 %i, label %join [
        i32 0, label %join  i32 1, label %join  i32 2, label %join
        i32 3, label %join  i32 4, label %join  i32 5, label %join
        i32 6, label %join  i32 7, label %join ]
    join:
      %p = phi ptr [@lut,%entry], [@lut,%entry], [@lut,%entry],
                   [@lut,%entry], [@lut,%entry], [@lut,%entry],
                   [@lut,%entry], [@lut,%entry], [@lut,%entry]
      %v = load i32, ptr %p
      ret i32 %v
    })");
  EJitPreparedCodeLimits Limits;
  Limits.maxIRNodes = 8;
  orc::ThreadSafeModule Independent;
  auto P =
      EJitPreparedCode::create(std::move(M), scope(), {}, Limits, &Independent);
  ASSERT_FALSE(bool(P));
  EXPECT_EQ(errorToErrorCode(P.takeError()),
            std::make_error_code(std::errc::no_buffer_space));
  EXPECT_FALSE(Independent);
}

TEST(EJitFinalCodeIdentity, PrivateStateDiagnosticBoundsOnlyTheName) {
  std::string Name(1024, 'x');
  auto P = EJitPreparedCode::create(
      parse("@" + Name + " = internal global i32 0\n" + Simple), scope(), {});
  ASSERT_FALSE(bool(P));
  std::string Why = toString(P.takeError());
  EXPECT_TRUE(StringRef(Why).contains(
      "@" + Name.substr(0, EJitIdentityDiagnostic::MaxValueBytes) +
      "... linkage=internal constant=0 unnamed_addr=0 tls=0 addrspace=0"));
  EXPECT_FALSE(StringRef(Why).contains(Name));
}

TEST(EJitFinalCodeIdentity, ExternalizeOnlyExactRegisteredData) {
  auto TSM = parse(R"(
    @x = internal global i32 1
    @ejit_static.x = private global i32 2
    @ejit_static.a_c.0x123456789abcdef0.x = internal global i32 3
    @tls = thread_local global i32 4
    @space = addrspace(1) global i32 5
    @plain = global i32 6
    @direct = dso_local global i32 7
    define void @f() { ret void }
  )");
  TSM.withModuleDo([](Module &M) {
    for (const char *Name :
         {"x", "ejit_static.x", "ejit_static.b_c.0x123456789abcdef0.x"})
      EXPECT_FALSE(cantFail(EJitExternalizeBoundData(M, {Name, 4096, false})));
    for (const EJitCodeBinding &B :
         std::vector<EJitCodeBinding>{{"tls", 4096, false},
                                      {"space", 4096, false},
                                      {"f", 4096, false},
                                      {"plain", 0, false},
                                      {"plain", 4096, true}}) {
      auto R = EJitExternalizeBoundData(M, B);
      ASSERT_FALSE(bool(R));
      consumeError(R.takeError());
    }
    for (const auto &G : M.globals())
      EXPECT_TRUE(G.hasInitializer());
    for (const char *Name :
         {"ejit_static.a_c.0x123456789abcdef0.x", "plain", "direct"}) {
      auto *G = M.getNamedGlobal(Name);
      const bool WasDSOLocal = G->isDSOLocal();
      EXPECT_TRUE(cantFail(EJitExternalizeBoundData(M, {Name, 4096, false})));
      EXPECT_TRUE(G->isDeclaration());
      EXPECT_EQ(G->isDSOLocal(), WasDSOLocal) << Name;
      EXPECT_FALSE(cantFail(EJitExternalizeBoundData(M, {Name, 4096, false})));
    }
    EXPECT_FALSE(verifyModule(M));
  });
}

TEST(EJitFinalCodeIdentity,
     RejectsMissingDuplicateNullBindingsAndSmallBudgets) {
  const char *IR = "@v = external global i32 define i32 @f() { %v = load i32, "
                   "ptr @v ret i32 %v }";
  const std::vector<EJitCodeBinding> Cases[] = {
      {},
      {{"v", 0, false}},
      {{"v", 4096, false}, {"v", 8192, false}},
      {{"v", 4096, true}}};
  for (const auto &Bindings : Cases) {
    auto P = EJitPreparedCode::create(parse(IR), scope(), Bindings);
    EXPECT_FALSE(static_cast<bool>(P));
    if (!P)
      consumeError(P.takeError());
  }
  for (unsigned I = 0; I < 3; ++I) {
    EJitPreparedCodeLimits L;
    if (I == 0)
      L.maxModuleBytes = 8;
    if (I == 1)
      L.maxIdentityBytes = 8;
    if (I == 2)
      L.maxIRNodes = 1;
    auto P = EJitPreparedCode::create(parse(Simple), scope(), {}, L);
    EXPECT_FALSE(static_cast<bool>(P));
    if (!P)
      consumeError(P.takeError());
  }
}

TEST(EJitFinalCodeIdentity, TinyIRCannotHideHugeEmittedData) {
  auto P =
      EJitPreparedCode::create(parse("@huge = private unnamed_addr constant "
                                     "[1073741824 x i8] zeroinitializer "
                                     "define ptr @f() { ret ptr @huge }"),
                               scope(), {});
  ASSERT_FALSE(static_cast<bool>(P));
  EXPECT_NE(toString(P.takeError()).find("defined data budget"),
            std::string::npos);
}

TEST(EJitFinalCodeIdentity, BindingCannotShadowAnEmittedDefinition) {
  auto P =
      EJitPreparedCode::create(parse(Simple), scope(), {{"f", 4096, true}});
  ASSERT_FALSE(static_cast<bool>(P));
  consumeError(P.takeError());
}

TEST(EJitFinalCodeIdentity, ResourceExhaustionIsNotIndependentCodeFallback) {
  auto Private = EJitPreparedCode::create(
      parse("@x = internal global i32 0 define i32 @f() { ret i32 1 }"),
      scope(), {});
  ASSERT_FALSE(static_cast<bool>(Private));
  EXPECT_EQ(errorToErrorCode(Private.takeError()),
            std::make_error_code(std::errc::operation_not_supported));
  EJitPreparedCodeLimits Limits;
  Limits.maxModuleBytes = 8;
  auto Budget = EJitPreparedCode::create(parse(Simple), scope(), {}, Limits);
  ASSERT_FALSE(static_cast<bool>(Budget));
  EXPECT_EQ(errorToErrorCode(Budget.takeError()),
            std::make_error_code(std::errc::no_buffer_space));
}

#ifndef EJIT_FREESTANDING
class PreparedCodeNative : public testing::Test {
protected:
  std::unique_ptr<orc::LLJIT> J;
  unsigned Objects = 0;
  unsigned UnexpectedTransforms = 0;
  std::vector<std::string> Errors;

  void SetUp() override {
    static once_flag Initialized;
    llvm::call_once(Initialized, [] {
      cantFail(InitializeNativeTarget() ? createStringError("native target")
                                        : Error::success());
      cantFail(InitializeNativeTargetAsmPrinter()
                   ? createStringError("native asm printer")
                   : Error::success());
    });
    J = cantFail(orc::LLJITBuilder().create());
    J->getExecutionSession().setErrorReporter(
        [&](Error E) { Errors.push_back(toString(std::move(E))); });
    J->getObjTransformLayer().setTransform(
        [&](std::unique_ptr<MemoryBuffer> Object)
            -> Expected<std::unique_ptr<MemoryBuffer>> {
          ++Objects;
          return std::move(Object);
        });
    J->getIRTransformLayer().setTransform(
        [&](orc::ThreadSafeModule M, orc::MaterializationResponsibility &)
            -> Expected<orc::ThreadSafeModule> {
          ++UnexpectedTransforms;
          return std::move(M);
        });
  }

  void TearDown() override { J.reset(); }

  orc::ThreadSafeModule module(StringRef IR) {
    auto M = parse(IR);
    M.withModuleDo([&](Module &M) {
      M.setDataLayout(J->getDataLayout());
      M.setTargetTriple(J->getTargetTriple());
    });
    return M;
  }
  std::unique_ptr<EJitPreparedCode>
  prepared(StringRef IR, ArrayRef<EJitCodeBinding> B = {},
           EJitCodeIdentityScope S = scope()) {
    return cantFail(EJitPreparedCode::create(module(IR), S, B));
  }
};

TEST_F(PreparedCodeNative, ExactHitSkipsClaimsTransformsAndCodegen) {
  EJitPreparedCodeEmitter E(*J, 1);
  auto A = cantFail(E.link(prepared(Simple)));
  auto B = cantFail(E.link(prepared(Simple)));
  EXPECT_EQ(A.codeId, B.codeId);
  EXPECT_EQ(A.fn, B.fn);
  EXPECT_FALSE(A.reused);
  EXPECT_TRUE(B.reused);
  EXPECT_EQ(Objects, 1u);
  EXPECT_EQ(UnexpectedTransforms, 0u);
  EXPECT_EQ(reinterpret_cast<int (*)(int)>(B.fn)(35), 42);
}

TEST_F(PreparedCodeNative, SixCandidateGroupsCanShareFinalZeroAfterPGO) {
  EJitCandidateDirectory Directory;
  EJitPreparedCodeEmitter E(*J, 1);
  PgoFunctionSchema Schema{"f", 1, 2, 1, 0, 0, 0};
  void *First = nullptr;
  for (unsigned Cell = 0; Cell < 6; ++Cell) {
    auto TSM = module("define i32 @f() { ret i32 0 }");
    TSM.withModuleDo([&](Module &M) {
      setSliceSummary(M, Cell);
      auto R = cantFail(Directory.classify(M, scope(), {}, {Schema}));
      EXPECT_FALSE(R.existing);
    });
    // The prepared object owns the original until link(). A cloned module
    // can still share uniqued metadata nodes with that original.
    const Module *Original = TSM.getModuleUnlocked();
    auto P = cantFail(EJitPreparedCode::create(std::move(TSM), scope(), {}));
    std::unique_ptr<ProfileSummary> PS(
        ProfileSummary::getFromMD(Original->getProfileSummary(false)));
    ASSERT_TRUE(PS);
    EXPECT_EQ(PS->getTotalCount(), 64u * (100 + Cell * 1344));
    auto L = cantFail(E.link(std::move(P)));
    if (!Cell)
      First = L.fn;
    EXPECT_EQ(L.reused, Cell != 0);
    EXPECT_EQ(L.fn, First);
    EXPECT_EQ(reinterpret_cast<int (*)()>(L.fn)(), 0);
  }
  EXPECT_EQ(Directory.groupCount(), 6u);
  EXPECT_EQ(Objects, 1u);
  auto Other = module("define i32 @f() { ret i32 7 }");
  Other.withModuleDo([](Module &M) { setSliceSummary(M, 5); });
  auto P = cantFail(EJitPreparedCode::create(std::move(Other), scope(), {}));
  auto L = cantFail(E.link(std::move(P)));
  EXPECT_FALSE(L.reused);
  EXPECT_EQ(reinterpret_cast<int (*)()>(L.fn)(), 7);
  EXPECT_EQ(Objects, 2u);
}

TEST_F(PreparedCodeNative, DuplicateOwnerEpochRejectsBeforeCaptureOrEmission) {
  resetVersionHashes();
  ASSERT_TRUE(configureVersionHashes(true));
  auto Restore = make_scope_exit([] {
    configureVersionHashes(false);
    resetVersionHashes();
  });
  SpecializationContext Ctx;
  Ctx.fnName = "f";
  Ctx.tier = CompileTier::PGOUse;
  auto First = std::make_unique<EJitPreparedCodeEmitter>(*J, 23);
  const auto A = cantFail(First->link(prepared(Simple), &Ctx));
  const auto Rows = versionHashStats().count;
  ASSERT_EQ(Rows, 1u);
  auto TryDuplicate = [&] {
    EJitPreparedCodeEmitter Duplicate(*J, 23);
    auto Rejected = Duplicate.link(prepared(Simple), &Ctx);
    ASSERT_FALSE(static_cast<bool>(Rejected));
    EXPECT_NE(toString(Rejected.takeError()).find("owner epoch"),
              std::string::npos);
    EXPECT_EQ(Duplicate.stats().codeObjects, 0u);
    EXPECT_EQ(versionHashStats().count, Rows);
    EXPECT_EQ(Objects, 1u);
    EXPECT_EQ(reinterpret_cast<int (*)(int)>(A.fn)(35), 42);
  };
  TryDuplicate();
  First.reset(); // LLJIT still owns the first function and its reservation.
  TryDuplicate();
}

TEST_F(PreparedCodeNative, PreparedHashesDistinguishEmissionReuseAndReset) {
  auto *Layer = dyn_cast<orc::ObjectLinkingLayer>(&J->getObjLinkingLayer());
  if (!Layer || !J->getTargetTriple().isOSBinFormatELF())
    GTEST_SKIP() << "Requires sized ELF entry symbols and JITLink";
  addVersionHashPlugin(*Layer);
  resetVersionHashes();
  ASSERT_TRUE(configureVersionHashes(true));
  auto Restore = make_scope_exit([] {
    configureVersionHashes(false);
    resetVersionHashes();
  });
  EJitPreparedCodeEmitter E(*J, 1);
  SpecializationContext Ctx;
  Ctx.fnName = "f";
  Ctx.tier = CompileTier::PGOUse;
  Ctx.cacheKey = 1;
  Ctx.dimensions = {{"cell", 1}};
  const auto A = cantFail(E.link(prepared(Simple), &Ctx));
  ASSERT_FALSE(A.reused);
  VersionHashRecord Source, Alias;
  ASSERT_TRUE(getVersionHash(0, Source));
  ASSERT_EQ(Source.stage, VersionHashStage::Linked);
  ASSERT_TRUE(Source.machine.valid);
  ASSERT_GT(Source.machine.entryBytes, 0u);
  ASSERT_EQ(Source.machine.entryAddress, reinterpret_cast<uintptr_t>(A.fn));
  // Fresh, live native RX allocation, still owned by this test's LLJIT.
  EXPECT_EQ(Source.machine.entryRaw,
            SHA256::hash({static_cast<const uint8_t *>(A.fn),
                          static_cast<size_t>(Source.machine.entryBytes)}));
  Ctx.cacheKey = 2;
  Ctx.dimensions.front().cellIdx = 2;
  EXPECT_TRUE(cantFail(E.link(prepared(Simple), &Ctx)).reused);
  ASSERT_TRUE(getVersionHash(1, Alias));
  ASSERT_EQ(Alias.stage, VersionHashStage::Reused);
  EXPECT_EQ(Alias.reusedFrom, Source.sequence);
  EXPECT_EQ(Alias.key, 2u);
  EXPECT_EQ(Alias.dims[0], 2u);
  EXPECT_EQ(Alias.machine.entryRaw, Source.machine.entryRaw);
  EXPECT_EQ(Alias.machine.codeRaw, Source.machine.codeRaw);
  EXPECT_EQ(Alias.irRaw, Source.irRaw);
  VersionHashRecord Unclaimed;
  EXPECT_FALSE(findVersionHash(Alias.dylib, Unclaimed));
  resetVersionHashes();
  auto Member = prepared(Simple);
  E.recordVersionReuse(*Member, Ctx, A.codeId, A.fn);
  ASSERT_TRUE(getVersionHash(0, Alias));
  EXPECT_EQ(Alias.stage, VersionHashStage::Unavailable);
  EXPECT_FALSE(Alias.machine.valid);
  EXPECT_EQ(Objects, 1u);
  EXPECT_EQ(UnexpectedTransforms, 0u);
}

TEST_F(PreparedCodeNative, DisabledPreparedHashesDoNotInventSourceAfterArming) {
  resetVersionHashes();
  ASSERT_TRUE(configureVersionHashes(false));
  auto Restore = make_scope_exit([] {
    configureVersionHashes(false);
    resetVersionHashes();
  });
  EJitPreparedCodeEmitter E(*J, 1);
  SpecializationContext Ctx;
  Ctx.fnName = "f";
  Ctx.tier = CompileTier::PGOUse;
  auto A = cantFail(E.link(prepared(Simple), &Ctx));
  EXPECT_TRUE(cantFail(E.link(prepared(Simple), &Ctx)).reused);
  EXPECT_EQ(versionHashStats().count, 0u);
  ASSERT_TRUE(configureVersionHashes(true));
  auto Member = prepared(Simple);
  E.recordVersionReuse(*Member, Ctx, A.codeId, A.fn);
  VersionHashRecord Alias;
  ASSERT_TRUE(getVersionHash(0, Alias));
  EXPECT_EQ(Alias.stage, VersionHashStage::Unavailable);
  EXPECT_EQ(Alias.reusedFrom, 0u);
  EXPECT_FALSE(Alias.machine.valid);
  EXPECT_EQ(Objects, 1u);
  EXPECT_EQ(UnexpectedTransforms, 0u);
}

TEST_F(PreparedCodeNative, AotBoundConstLookupPreservesObjectIdentity) {
  const uint32_t AotTable[] = {7, 11, 19, 23};
  const uint32_t OtherTable[] = {7, 11, 19, 23};
  constexpr StringLiteral IR = R"(
    @lut = constant [4 x i32] zeroinitializer
    define i32 @f(i64 %slot, ptr %out) {
      %idx = and i64 %slot, 3
      %p = getelementptr inbounds [4 x i32], ptr @lut, i64 0, i64 %idx
      store ptr %p, ptr %out
      %v = load i32, ptr %p, align 4
      ret i32 %v
    }
  )";
  auto Unbound = module(IR);
  Unbound.withModuleDo([&](Module &M) {
    auto *Table = M.getNamedGlobal("lut");
    Table->setInitializer(
        ConstantDataArray::get(M.getContext(), ArrayRef<uint32_t>(AotTable)));
    Table->setLinkage(GlobalValue::InternalLinkage);
  });
  auto Rejected = EJitPreparedCode::create(std::move(Unbound), scope(), {});
  ASSERT_FALSE(bool(Rejected));
  const std::string Reason = toString(Rejected.takeError());
  EXPECT_TRUE(StringRef(Reason).contains("address-observable defined global"));

  auto Emit = [&](const uint32_t *Table) {
    EJitCodeBinding B{"lut", reinterpret_cast<uintptr_t>(Table), false};
    auto M = module(IR);
    M.withModuleDo([&](Module &IRModule) {
      EXPECT_TRUE(cantFail(EJitExternalizeBoundData(IRModule, B)));
    });
    return cantFail(EJitPreparedCode::create(std::move(M), scope(), {B}));
  };
  EJitPreparedCodeEmitter E(*J, 1);
  auto First = cantFail(E.link(Emit(AotTable)));
  auto Same = cantFail(E.link(Emit(AotTable)));
  auto Other = cantFail(E.link(Emit(OtherTable)));
  EXPECT_TRUE(Same.reused);
  EXPECT_EQ(Same.codeId, First.codeId);
  EXPECT_EQ(Same.fn, First.fn);
  EXPECT_FALSE(Other.reused);
  EXPECT_NE(Other.codeId, First.codeId);
  EXPECT_EQ(Objects, 2u);
  using Fn = uint32_t (*)(uint64_t, const uint32_t **);
  for (uint64_t Slot = 0; Slot < 8; ++Slot) {
    const uint32_t *Seen = nullptr;
    EXPECT_EQ(reinterpret_cast<Fn>(Same.fn)(Slot, &Seen), AotTable[Slot & 3]);
    EXPECT_EQ(Seen, &AotTable[Slot & 3]);
    EXPECT_EQ(reinterpret_cast<Fn>(Other.fn)(Slot, &Seen), OtherTable[Slot & 3]);
    EXPECT_EQ(Seen, &OtherTable[Slot & 3]);
  }
}

TEST_F(PreparedCodeNative, BoundWritableDefinitionUpdatesRegisteredState) {
  int32_t State = 41;
  auto M = module(R"(
    @state = global i32 0
    define ptr @f() {
      %v = load i32, ptr @state
      %n = add i32 %v, 1
      store i32 %n, ptr @state
      ret ptr @state
    })");
  EJitCodeBinding B{"state", reinterpret_cast<uintptr_t>(&State), false};
  M.withModuleDo([&](Module &IRModule) {
    EXPECT_TRUE(cantFail(EJitExternalizeBoundData(IRModule, B)));
  });
  EJitPreparedCodeEmitter E(*J, 1);
  auto Code = cantFail(
      E.link(cantFail(EJitPreparedCode::create(std::move(M), scope(), {B}))));
  EXPECT_EQ(reinterpret_cast<int32_t *(*)()>(Code.fn)(), &State);
  EXPECT_EQ(State, 42);
}

TEST_F(PreparedCodeNative, SreBigEndianNormalizationLinksAndReuses) {
  if (!J->getTargetTriple().isAArch64())
    GTEST_SKIP() << "Requires the native AArch64 backend (BE object is not executed)";
  auto BoardOrErr = orc::LLJITBuilder()
      .setJITTargetMachineBuilder(
          orc::JITTargetMachineBuilder(Triple("aarch64_be-none-elf")))
      // Cross-endian objects must never register their unwind frames with the
      // little-endian host unwinder. No execution or EH plugin in this test.
      .setObjectLinkingLayerCreator(
          [](orc::ExecutionSession &ES)
              -> Expected<std::unique_ptr<orc::ObjectLayer>> {
            return std::make_unique<orc::ObjectLinkingLayer>(ES);
          })
      .setPlatformSetUp(orc::setUpInactivePlatform)
      .create();
  ASSERT_TRUE(bool(BoardOrErr)) << toString(BoardOrErr.takeError());
  auto Board = std::move(*BoardOrErr);
  unsigned BoardObjects = 0;
  Board->getObjTransformLayer().setTransform(
      [&](std::unique_ptr<MemoryBuffer> Obj)
          -> Expected<std::unique_ptr<MemoryBuffer>> {
        ++BoardObjects;
        return std::move(Obj);
      });
  auto Make = [&](bool Normalize) {
    auto M = parse(Simple);
    M.withModuleDo([&](Module &M) {
      M.setTargetTriple(Triple("aarch64_be-target-linux-gnu"));
      M.setDataLayout(Board->getDataLayout());
      if (Normalize)
        cantFail(llvm::ejit::detail::normalizeJitModuleTarget(
            M, Board->getTargetTriple(), Board->getDataLayout()));
    });
    return cantFail(EJitPreparedCode::create(std::move(M), scope(), {}));
  };
  EJitPreparedCodeEmitter E(*Board, 1);
  auto Old = E.link(Make(false));
  ASSERT_FALSE(bool(Old));
  EXPECT_NE(toString(Old.takeError()).find("does not match emitter target"),
            std::string::npos);
  EXPECT_EQ(BoardObjects, 0u);
  auto A = E.link(Make(true));
  ASSERT_TRUE(bool(A)) << toString(A.takeError());
  auto B = E.link(Make(true));
  ASSERT_TRUE(bool(B)) << toString(B.takeError());
  EXPECT_EQ(A->fn, B->fn);
  EXPECT_TRUE(B->reused);
  EXPECT_EQ(BoardObjects, 1u);
  // Cross-endian host linking only: do NOT execute the BE function here.
}

TEST_F(PreparedCodeNative, ForcedHashCollisionStillComparesFullIdentity) {
  EJitPreparedCodeEmitter E(*J, 1, {},
                            [](ArrayRef<uint8_t>) { return uint64_t(0); });
  auto First = prepared(Simple);
  auto Different = prepared(
      "define i32 @f(i32 %x) { %r = add i32 %x, 9 ret i32 %r }");
  auto A = cantFail(E.link(std::move(First)));
  auto Explain = E.explainLinkedIdentity(A.codeId, Different->identity(), 10000);
  ASSERT_TRUE(Explain);
  EXPECT_EQ(Explain->reasonToken(), "FINAL_IR_DIFF");
  EXPECT_GT(Explain->firstDiffLine, 0u);
  EXPECT_LE(Explain->lhsExcerpt.size(), EJitIdentityDiagnostic::MaxExcerptBytes);
  EXPECT_LE(Explain->rhsExcerpt.size(), EJitIdentityDiagnostic::MaxExcerptBytes);

  auto DifferentSourceScope = scope();
  DifferentSourceScope.source[0] ^= 0xff;
  auto SourceVariant = prepared(Simple, {}, DifferentSourceScope);
  auto SourceExplain = E.explainLinkedIdentity(A.codeId, SourceVariant->identity());
  ASSERT_TRUE(SourceExplain);
  EXPECT_EQ(SourceExplain->reasonToken(), "SOURCE_DIFF");
  EXPECT_EQ(SourceExplain->field, "scope.source");
  EXPECT_EQ(SourceExplain->lhsValue.size(), 64u);
  EXPECT_EQ(SourceExplain->rhsValue.size(), 64u);
  auto B = cantFail(E.link(std::move(Different)));
  EXPECT_NE(A.codeId, B.codeId);
  EXPECT_NE(A.fn, B.fn);
  EXPECT_EQ(Objects, 2u);
  EXPECT_EQ(reinterpret_cast<int (*)(int)>(A.fn)(1), 8);
  EXPECT_EQ(reinterpret_cast<int (*)(int)>(B.fn)(1), 10);
  auto Equal = E.explainLinkedIdentity(A.codeId, prepared(Simple)->identity());
  ASSERT_TRUE(Equal);
  EXPECT_EQ(Equal->reasonToken(), "IDENTITY_EQUAL");
  EXPECT_FALSE(E.explainLinkedIdentity(999999, prepared(Simple)->identity()));
}

TEST_F(PreparedCodeNative, DifferentBindingsGenerateIndependentCode) {
  int A = 7, B = 9;
  const char *IR = "@v = external global i32 define i32 @f() { %v = load i32, "
                   "ptr @v ret i32 %v }";
  EJitPreparedCodeEmitter E(*J, 1);
  auto First = cantFail(
      E.link(prepared(IR, {{"v", reinterpret_cast<uintptr_t>(&A), false}})));
  auto Second = cantFail(
      E.link(prepared(IR, {{"v", reinterpret_cast<uintptr_t>(&B), false}})));
  EXPECT_NE(First.codeId, Second.codeId);
  EXPECT_EQ(reinterpret_cast<int (*)()>(First.fn)(), 7);
  EXPECT_EQ(reinterpret_cast<int (*)()>(Second.fn)(), 9);
}

TEST_F(PreparedCodeNative, CapacityFailureKeepsExistingCodeAndAcceptsHits) {
  EJitPreparedCodeLimits L;
  L.maxCodeObjects = 1;
  EJitPreparedCodeEmitter E(*J, 1, L);
  auto A = cantFail(E.link(prepared(Simple)));
  auto Other = prepared("define i32 @f(i32 %x) { ret i32 9 }");
  const auto Requested = Other->identity().storageBytes();
  const auto Used = E.stats().identityBytes;
  auto Rejected = E.link(std::move(Other));
  ASSERT_FALSE(static_cast<bool>(Rejected));
  const std::string Detail = toString(Rejected.takeError());
  EXPECT_NE(Detail.find("limit=codeObjects"), std::string::npos);
  EXPECT_NE(Detail.find("codeObjects=1 maxCodeObjects=1"), std::string::npos);
  EXPECT_NE(Detail.find("requestedBytes=" + std::to_string(Requested)),
            std::string::npos);
  EXPECT_EQ(E.stats().identityBytes, Used);
  auto B = cantFail(E.link(prepared(Simple)));
  EXPECT_EQ(A.codeId, B.codeId);
  EXPECT_EQ(E.stats().capacityRejected, 1u);
  EXPECT_EQ(Objects, 1u);
  EXPECT_EQ(reinterpret_cast<int (*)(int)>(A.fn)(2), 9);
}

TEST_F(PreparedCodeNative, FinalIdentityGrowsPast48MiBAndStillReuses) {
  constexpr uint64_t MiB = 1024 * 1024;
  EXPECT_EQ(EJitPreparedCodeLimits{}.maxIdentityBytes, 48 * MiB);
  EXPECT_EQ(EJitPreparedCodeLimits{}.maxCodeObjects, 4096u);
  EJitPreparedCodeEmitter E(*J, 1);
  // Pad the scope, not the code, to account exactly 1 MiB per distinct
  // identity without generating or linking 48 MiB of target instructions.
  const auto Base = prepared(Simple)->identity().storageBytes();
  ASSERT_LT(Base, MiB);
  auto Make = [&](unsigned I) {
    auto S = scope();
    S.source[0] = I;
    S.compilerPolicy.append(MiB - Base, 'x');
    return prepared(Simple, {}, std::move(S));
  };
  const auto First = cantFail(E.link(Make(0)));
  for (unsigned I = 1; I < 49; ++I) {
    auto New = E.link(Make(I));
    ASSERT_TRUE(static_cast<bool>(New)) << toString(New.takeError());
    EXPECT_FALSE(New->reused);
  }
  ASSERT_EQ(E.stats().identityBytes, 49 * MiB);
  const auto Hit = cantFail(E.link(Make(0)));
  EXPECT_TRUE(Hit.reused);
  EXPECT_EQ(Hit.codeId, First.codeId);
  EXPECT_EQ(Hit.fn, First.fn);
  EXPECT_EQ(Objects, 49u);
  EXPECT_EQ(E.stats().capacityRejected, 0u);
  EXPECT_EQ(E.stats().identityBytes, 49 * MiB);
}

static EJitCompileRequest identityWindow(unsigned Cell, unsigned Trp = 2) {
  EJitCompileRequest R{};
  R.generation = 1;
  R.numDims = 2;
  R.dims[0] = {0, Cell};
  R.dims[1] = {1, Trp};
  R.versions[0] = R.versions[1] = 1;
  return R;
}

TEST_F(PreparedCodeNative, LastWindowRetiresIdentityNotCodeOrObjectBudget) {
  auto State = std::make_unique<EJitSharedTaskPoolState>();
  State->generation.storeRelease(1);
  for (unsigned I = 0; I < 3; ++I)
    State->version[0][I].storeRelease(1);
  State->version[1][2].storeRelease(1);
  EJitPreparedCodeLimits Limits;
  Limits.maxCodeObjects = 2;
  EJitPreparedCodeEmitter E(*J, 1, Limits);
  auto Rep = identityWindow(0), Member = identityWindow(1);
  auto Late = identityWindow(2);
  auto Original = cantFail(E.link(prepared(Simple), nullptr, &Rep));
  const auto Bytes = E.stats().identityBytes;
  ASSERT_GT(Bytes, 0u);
  // The group fast path never calls link(). A duplicate attempt is not a
  // separate owner; changing the representative alone cannot remove this hit.
  cantFail(E.retainWindow(Original.codeId, Member));
  Member.attemptToken = 44;
  cantFail(E.retainWindow(Original.codeId, Member));
  State->version[0][0].storeRelease(3);
  E.retireStaleWindows(*State);
  EXPECT_EQ(E.stats().identityBytes, Bytes);
  auto Hit = cantFail(E.link(prepared(Simple), nullptr, &Late));
  EXPECT_EQ(Hit.codeId, Original.codeId);
  EXPECT_TRUE(Hit.reused);
  State->version[0][1].storeRelease(2);
  E.retireStaleWindows(*State);
  EXPECT_TRUE(E.linkedIdentityEquals(Original.codeId, prepared(Simple)->identity()));
  State->version[1][2].storeRelease(3);
  E.retireStaleWindows(*State);
  E.retireStaleWindows(*State);
  EXPECT_EQ(E.stats().identityBytes, 0u);
  EXPECT_EQ(E.stats().codeObjects, 1u);
  EXPECT_FALSE(E.linkedIdentityEquals(Original.codeId, prepared(Simple)->identity()));
  EXPECT_FALSE(E.explainLinkedIdentity(Original.codeId, prepared(Simple)->identity()));
  auto Stale = E.retainWindow(Original.codeId, Late);
  ASSERT_TRUE(static_cast<bool>(Stale));
  consumeError(std::move(Stale));
  EXPECT_EQ(reinterpret_cast<int (*)(int)>(Original.fn)(35), 42);

  Late.versions[1] = 3;
  auto Next = cantFail(E.link(prepared(Simple), nullptr, &Late));
  EXPECT_FALSE(Next.reused);
  EXPECT_NE(Next.codeId, Original.codeId);
  EXPECT_EQ(E.stats().identityBytes, Bytes);
  State->generation.storeRelease(2);
  E.retireStaleWindows(*State);
  EXPECT_EQ(E.stats().identityBytes, 0u);
  Late.generation = 2;
  auto Full = E.link(prepared(Simple), nullptr, &Late);
  ASSERT_FALSE(static_cast<bool>(Full));
  EXPECT_NE(toString(Full.takeError()).find("limit=codeObjects"), std::string::npos);
  EXPECT_EQ(Objects, 2u);
  EXPECT_EQ(reinterpret_cast<int (*)(int)>(Next.fn)(35), 42);
}

TEST_F(PreparedCodeNative, ZeroDimWindowSurvivesOnlyItsOwnerGeneration) {
  auto State = std::make_unique<EJitSharedTaskPoolState>();
  State->generation.storeRelease(1);
  EJitPreparedCodeEmitter E(*J, 1);
  EJitCompileRequest Scalar{};
  Scalar.generation = 1;
  auto First = cantFail(E.link(prepared(Simple), nullptr, &Scalar));
  State->version[0][0].storeRelease(3);
  E.retireStaleWindows(*State);
  EXPECT_EQ(cantFail(E.link(prepared(Simple), nullptr, &Scalar)).codeId, First.codeId);
  State->generation.storeRelease(2);
  E.retireStaleWindows(*State);
  EXPECT_EQ(E.stats().identityBytes, 0u);
}

TEST_F(PreparedCodeNative, FailedWindowRegistrationCannotEmitOrAuthorizeReuse) {
  auto Rep = identityWindow(0), Member = identityWindow(1);
  EJitPreparedCodeEmitter E(*J, 1);
  E.failNextWindowAllocationForTest();
  auto Failed = E.link(prepared(Simple), nullptr, &Rep);
  ASSERT_FALSE(static_cast<bool>(Failed));
  EXPECT_NE(toString(Failed.takeError()).find("identity tracking allocation failed"),
            std::string::npos);
  EXPECT_EQ(Objects, 0u);
  EXPECT_EQ(E.stats().identityBytes, 0u);
  auto First = cantFail(E.link(prepared(Simple), nullptr, &Rep));
  E.failNextWindowAllocationForTest();
  auto Again = E.link(prepared(Simple), nullptr, &Member);
  ASSERT_FALSE(static_cast<bool>(Again));
  consumeError(Again.takeError());
  E.failNextWindowAllocationForTest();
  auto Err = E.retainWindow(First.codeId, Member);
  ASSERT_TRUE(static_cast<bool>(Err));
  consumeError(std::move(Err));
  EXPECT_EQ(E.stats().reused, 0u);
  EXPECT_EQ(Objects, 1u);
  EXPECT_EQ(cantFail(E.link(prepared(Simple), nullptr, &Member)).codeId, First.codeId);
  EXPECT_EQ(E.stats().reused, 1u);
}

TEST_F(PreparedCodeNative, TargetMismatchDoesNotCreateCode) {
  auto Other = module(Simple);
  Other.withModuleDo([](Module &M) {
    M.setTargetTriple(Triple("aarch64_be-none-elf"));
    M.setDataLayout("E-m:e-i64:64-i128:128-n32:64-S128");
  });
  auto P = cantFail(EJitPreparedCode::create(std::move(Other), scope(), {}));
  EJitPreparedCodeEmitter E(*J, 1);
  auto Rejected = E.link(std::move(P));
  ASSERT_FALSE(static_cast<bool>(Rejected));
  consumeError(Rejected.takeError());
  EXPECT_EQ(Objects, 0u);
}

TEST_F(PreparedCodeNative, LinkFailureDoesNotPoisonIdentityOrConsumeBudget) {
  // This dynamic memcpy becomes a backend libcall. Its binding is deliberately
  // omitted; a bare specialization JD must not find it through the process.
  const char *IR = R"(
    declare void @llvm.memcpy.p0.p0.i64(ptr, ptr, i64, i1 immarg)
    define void @f(ptr %d, ptr %s, i64 %n) {
      call void @llvm.memcpy.p0.p0.i64(ptr %d, ptr %s, i64 %n, i1 false)
      ret void
    })";
  EJitPreparedCodeLimits Limits;
  Limits.maxCodeObjects = 1;
  EJitPreparedCodeEmitter E(*J, 1, Limits);
  if (auto *Layer = dyn_cast<orc::ObjectLinkingLayer>(&J->getObjLinkingLayer()))
    addVersionHashPlugin(*Layer);
  resetVersionHashes();
  ASSERT_TRUE(configureVersionHashes(true));
  auto Restore = make_scope_exit([] {
    configureVersionHashes(false);
    resetVersionHashes();
  });
  SpecializationContext Ctx;
  Ctx.fnName = "f";
  Ctx.tier = CompileTier::PGOUse;
  auto Failed = E.link(prepared(IR), &Ctx);
  ASSERT_FALSE(static_cast<bool>(Failed));
  consumeError(Failed.takeError());
  EXPECT_EQ(versionHashStats().failed, 1u);
  VersionHashRecord Row, Other;
  ASSERT_TRUE(getVersionHash(0, Row));
  EXPECT_EQ(Row.stage, VersionHashStage::Failed);
  EXPECT_FALSE(findVersionHash(Row.dylib, Other));
  EXPECT_EQ(J->getExecutionSession().getJITDylibByName("spec_t2_owner_1"),
            nullptr);
  EXPECT_EQ(E.stats().codeObjects, 0u);
  EXPECT_EQ(E.stats().identityBytes, 0u);
  auto Good = cantFail(E.link(prepared(Simple)));
  EXPECT_FALSE(Good.reused);
  EXPECT_EQ(reinterpret_cast<int (*)(int)>(Good.fn)(1), 8);
}

TEST_F(PreparedCodeNative, FailedObjectCanRetryTheSameIdentity) {
  J->getObjTransformLayer().setTransform(
      [&](std::unique_ptr<MemoryBuffer> Object)
          -> Expected<std::unique_ptr<MemoryBuffer>> {
        if (++Objects == 1)
          return createStringError("injected post-CodeGen failure");
        return std::move(Object);
      });
  EJitPreparedCodeLimits Limits;
  Limits.maxCodeObjects = 1;
  EJitPreparedCodeEmitter E(*J, 1, Limits);
  auto Failed = E.link(prepared(Simple));
  ASSERT_FALSE(static_cast<bool>(Failed));
  consumeError(Failed.takeError());
  auto Retried = cantFail(E.link(prepared(Simple)));
  EXPECT_FALSE(Retried.reused);
  EXPECT_EQ(reinterpret_cast<int (*)(int)>(Retried.fn)(1), 8);
  for (unsigned I = 0; I < 300; ++I) {
    auto Reused = cantFail(E.link(prepared(Simple)));
    EXPECT_TRUE(Reused.reused);
    EXPECT_EQ(Reused.codeId, Retried.codeId);
  }
  EXPECT_EQ(Objects, 2u);
  EXPECT_EQ(E.stats().codeObjects, 1u);
  EXPECT_EQ(E.stats().failed, 1u);
}

TEST_F(PreparedCodeNative, RepresentativeProfileSixCellsTwentyEntries) {
  if (!J->getTargetTriple().isOSBinFormatELF())
    GTEST_SKIP() << "Native raw InstrProf fixture requires ELF";
  struct Row {
    uint32_t gain;
    uint32_t live[2];
  } Rows[6] = {};
  for (auto &R : Rows)
    R.gain = 7;
  PeriodArrayRegistry Registry;
  Registry.registerArray("cell", "cfg", Rows, 6);
  EJitOptimizer Optimizer(Registry, true);
  EJitPreparedCodeEmitter E(*J, 1);
  std::vector<EJitCodeBinding> Bindings = {
      {"cfg", reinterpret_cast<uintptr_t>(Rows), false}};
  SpecializationContext Spec;
  Spec.dimensions = {{"cell", 0}, {"trp", 1}};
  std::vector<std::string> CounterNames;
  unsigned T1Transforms = 0;
  J->getIRTransformLayer().setTransform(
      [&](orc::ThreadSafeModule M, orc::MaterializationResponsibility &MR)
          -> Expected<orc::ThreadSafeModule> {
        ++T1Transforms;
        orc::SymbolFlagsMap Flags;
        M.withModuleDo([&](Module &M) {
          Optimizer.clearAnalyses();
          Optimizer.runPipeline(M, Spec);
          CounterNames.assign(Optimizer.getLastCounterNames().begin(),
                              Optimizer.getLastCounterNames().end());
          for (const auto &Name : CounterNames) {
            Flags[J->mangleAndIntern("__profc_" + Name)] =
                JITSymbolFlags::Exported;
            Flags[J->mangleAndIntern("__profd_" + Name)] =
                JITSymbolFlags::Exported;
          }
#if defined(EJIT_SRE_PGO_BRANCH_AUDIT) && defined(EJIT_DIAG_ENABLE)
          if (!Optimizer.getLastPeriodConstLoadSites().empty())
            Flags[J->mangleAndIntern("__ejit_period_const_hits")] =
                JITSymbolFlags::Exported;
#endif
          EXPECT_FALSE(verifyModule(M));
          Optimizer.clearAnalyses();
        });
        if (!Flags.empty())
          if (auto Err = MR.defineMaterializing(std::move(Flags)))
            return std::move(Err);
        return std::move(M);
      });
  using Fn = uint32_t (*)(uint64_t, uint64_t, uint32_t);
  std::vector<void *> All;
  std::string LastIR;
  for (unsigned Entry = 0; Entry < 20; ++Entry) {
    std::string Name = "entry" + std::to_string(Entry);
    std::string IR = R"(
      %Cfg = type { i32, [2 x i32] }
      @cfg = external global [6 x %Cfg], !ejit.metadata !0
      define i32 @)" +
                     Name + R"((i64 %cell, i64 %trp, i32 %x) !ejit.metadata !3 {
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
      }
      !0 = !{!1, !2}
      !1 = !{!"ejit_group_indexed", !"cell", i64 6}
      !2 = !{!"ejit_period_const_field", i64 0}
      !3 = !{!4, !5, !6}
      !4 = !{!"ejit_entry"}
      !5 = !{!"ejit_dim", !"cell", i32 0}
      !6 = !{!"ejit_dim", !"trp", i32 1}
      !7 = !{}
    )";
    Spec.fnName = Name;
    Spec.cacheKey = uint64_t(Entry + 1) << 32;
    Spec.tier = CompileTier::Instrumented;
    Spec.dimensions[0].cellIdx = 0;
    Spec.profileData.clear();
    auto &T1JD = cantFail(J->createJITDylib("representative_" + Name));
    orc::SymbolMap Syms;
    Syms[J->mangleAndIntern("cfg")] = orc::ExecutorSymbolDef(
        orc::ExecutorAddr::fromPtr(Rows), JITSymbolFlags::Exported);
    cantFail(T1JD.define(orc::absoluteSymbols(std::move(Syms))));
    cantFail(J->addIRModule(T1JD, module(IR)));
    Fn T1 = cantFail(J->lookup(T1JD, Name)).toPtr<Fn>();
    for (unsigned I = 0; I < 64; ++I) {
      uint32_t Before = Rows[0].live[1];
      EXPECT_EQ(T1(0, 1, 3), Before + 21);
    }
    SmallVector<PgoCounterRef, 4> Counters;
    for (const auto &N : CounterNames)
      Counters.push_back(
          {N.c_str(), cantFail(J->lookup(T1JD, "__profc_" + N)).getValue(),
           cantFail(J->lookup(T1JD, "__profd_" + N)).getValue()});
    Spec.profileData = synthesizeProfileBuffer(Counters);
    ASSERT_FALSE(Spec.profileData.empty());
    Spec.tier = CompileTier::PGOUse;
    void *Shared = nullptr;
    for (unsigned Cell = 0; Cell < 6; ++Cell) {
      Spec.cacheKey = (uint64_t(Entry + 1) << 32) | Cell;
      Spec.dimensions[0].cellIdx = Cell;
      auto M = module(IR);
      M.withModuleDo([&](Module &M) {
        Optimizer.clearAnalyses();
        Optimizer.runPipeline(M, Spec);
        auto Count = M.getFunction(Name)->getEntryCount();
        ASSERT_TRUE(Count.has_value());
        EXPECT_EQ(Count->getCount(), 64u);
        EXPECT_FALSE(verifyModule(M));
        Optimizer.clearAnalyses();
      });
      auto S = scope(Name);
      S.source = SHA256::hash(arrayRefFromStringRef(IR));
      auto P = cantFail(EJitPreparedCode::create(std::move(M), S, Bindings));
      auto Code = cantFail(E.link(std::move(P)));
      EXPECT_EQ(Code.reused, Cell != 0);
      if (Cell == 0)
        Shared = Code.fn;
      EXPECT_EQ(Code.fn, Shared);
      for (unsigned TRP = 0; TRP < 2; ++TRP) {
        uint32_t Before = Rows[Cell].live[TRP];
        EXPECT_EQ(reinterpret_cast<Fn>(Code.fn)(Cell, TRP, 5),
                  Before + 35 + Cell);
        EXPECT_EQ(Rows[Cell].live[TRP], Before + 35);
      }
      All.push_back(Code.fn);
    }
    LastIR = IR;
  }
  EXPECT_EQ(T1Transforms, 20u);
  EXPECT_EQ(E.stats().codeObjects, 20u);
  EXPECT_EQ(E.stats().reused, 100u);
  EXPECT_EQ(Objects, 40u); // 20 real T1 objects + 20 real shared T2 objects.
  EXPECT_EQ(All.size(), 120u);
  RecordProperty("logical_ir_compilations", 120);
  RecordProperty("representative_t1_objects", T1Transforms);
  RecordProperty("all_codegen_objects", Objects);
  RecordProperty("physical_t2_objects", E.stats().codeObjects);
  RecordProperty("reused_t2_versions", E.stats().reused);
  // A changed configuration splits final code; reverting it finds the old
  // physical object again. This is not a logical invalidation/borrow test.
  Rows[5].gain = 9;
  Spec.dimensions[0].cellIdx = 5;
  auto Changed = module(LastIR);
  Changed.withModuleDo([&](Module &M) {
    Optimizer.clearAnalyses();
    Optimizer.runPipeline(M, Spec);
    Optimizer.clearAnalyses();
  });
  auto S = scope(Spec.fnName);
  S.source = SHA256::hash(arrayRefFromStringRef(LastIR));
  auto ChangedCode = cantFail(E.link(
      cantFail(EJitPreparedCode::create(std::move(Changed), S, Bindings))));
  EXPECT_FALSE(ChangedCode.reused);
  EXPECT_NE(ChangedCode.fn, All.back());
  uint32_t Before = Rows[5].live[0];
  EXPECT_EQ(reinterpret_cast<Fn>(ChangedCode.fn)(5, 0, 5), Before + 45 + 5);
  Rows[5].gain = 7;
  auto Restored = module(LastIR);
  Restored.withModuleDo([&](Module &M) {
    Optimizer.clearAnalyses();
    Optimizer.runPipeline(M, Spec);
    Optimizer.clearAnalyses();
  });
  auto RestoredCode = cantFail(E.link(
      cantFail(EJitPreparedCode::create(std::move(Restored), S, Bindings))));
  EXPECT_TRUE(RestoredCode.reused);
  EXPECT_EQ(RestoredCode.fn, All.back());
  EXPECT_EQ(E.stats().codeObjects, 21u);
}
#endif
} // namespace
