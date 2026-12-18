//===-- EJitOptimizer.cpp - JIT Optimization Pipeline ---------------------===//

#include "llvm/ExecutionEngine/EJIT/EJitOptimizer.h"
#include "llvm/ExecutionEngine/EJIT/EJitFoldSnapshot.h"

#ifdef EJIT_ASAN
#include "EJitAsan.h"
#include "llvm/IR/IRBuilder.h"
#endif
#if defined(EJIT_SRE_PGO_BRANCH_AUDIT) && defined(EJIT_DIAG_ENABLE)
#include "llvm/ExecutionEngine/EJIT/EJitBranchProfile.h"
#include "llvm/ADT/DenseSet.h"
#endif
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Analysis/CFG.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/ExecutionEngine/EJIT/EJitDiag.h"
#include "llvm/ExecutionEngine/EJIT/EJitSharedPlatform.h"
#include "llvm/ExecutionEngine/EJIT/EJitPreparedCode.h"
#include "llvm/ExecutionEngine/EJIT/EJitStructFieldPass.h"
#include "llvm/ExecutionEngine/EJIT/EJitPreservedFieldPass.h"
#ifdef EJIT_SRE_PGO_VALUE_PROFILE
#include "llvm/ExecutionEngine/EJIT/EJitValueProfile.h"
#endif
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/MDBuilder.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/Debug.h"
// The post-specialization cleanup is the real LLVM -O2 function-simplification
// pipeline (PassBuilder::buildFunctionSimplificationPipeline); only the light
// cleanupFPM_ and the LowerExpect prefix are hand-added below.
#include "llvm/ADT/ScopeExit.h"
#include "llvm/IR/GlobalValue.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/VirtualFileSystem.h"
#include "llvm/Transforms/EmbeddedJIT/EJitFreeDim.h"
#include "llvm/Transforms/IPO/FunctionAttrs.h"
#include "llvm/Transforms/IPO/Inliner.h"
#include "llvm/Transforms/IPO/SCCP.h"
#include "llvm/Transforms/InstCombine/InstCombine.h"
#include "llvm/Transforms/Instrumentation/InstrProfiling.h"
#include "llvm/Transforms/Instrumentation/PGOInstrumentation.h"
#include "llvm/Transforms/Scalar/ADCE.h"
#include "llvm/Transforms/Scalar/IndVarSimplify.h"
#include "llvm/Transforms/Scalar/LoopDeletion.h"
#include "llvm/Transforms/Scalar/LoopPassManager.h"
#include "llvm/Transforms/Scalar/LoopUnrollPass.h"
#include "llvm/Transforms/Scalar/LowerExpectIntrinsic.h"
#include "llvm/Transforms/Scalar/SCCP.h"
#include "llvm/Transforms/Scalar/SimplifyCFG.h"
#include "llvm/Transforms/Utils/Cloning.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include "llvm/Transforms/Utils/LoopSimplify.h"
#include "llvm/Transforms/Utils/Mem2Reg.h"
#include "llvm/Transforms/Utils/ModuleUtils.h"
#include "llvm/Transforms/Vectorize/LoopVectorize.h"
#include "llvm/Transforms/Vectorize/SLPVectorizer.h"
#include <limits>
#include <optional>

using namespace llvm;
using namespace llvm::ejit;

#define DEBUG_TYPE "ejit-optimizer"

namespace {
// Only rewrite increments of the instrumentation arrays, after schema capture.
// The T2 Use pipeline must see the original CFG, not the lane-selection CFG.
struct LaneIncrement {
  AtomicRMWInst *add;
  uint32_t offset;
};

static void shardTier1Counters(Module &M, PgoCounterLayout &Layout) {
  Layout = {};
  if (M.getNamedValue(PgoCounterLayout::Symbol))
    return;

  constexpr uint32_t MaxWords = 2048; // at most 16 KiB per instrumented module
  DenseMap<GlobalVariable *, uint32_t> Offsets;
  uint32_t Words = 1; // exclusive writer flag
  for (GlobalVariable &G : M.globals()) {
    bool IsCounter = G.getName().starts_with("__profc_");
#if defined(EJIT_SRE_PGO_BRANCH_AUDIT) && defined(EJIT_DIAG_ENABLE)
    IsCounter |= G.getName() == EJitStructFieldPass::PeriodConstCounterName;
#endif
    auto *Ty = dyn_cast<ArrayType>(G.getValueType());
    if (!IsCounter || !Ty || !Ty->getElementType()->isIntegerTy(64) ||
        !G.hasInitializer() || !G.getInitializer()->isNullValue() ||
        !Ty->getNumElements() || Ty->getNumElements() > MaxWords / 2 - Words)
      continue;
    Offsets[&G] = Words;
    Words += Ty->getNumElements();
  }
  if (Offsets.empty())
    return;

  GlobalVariable *Storage = nullptr;
  auto &C = M.getContext();
  auto *I64 = Type::getInt64Ty(C);
  for (Function &F : M) {
    if (F.isDeclaration() || F.hasFnAttribute(Attribute::Naked))
      continue;
    SmallVector<LaneIncrement, 16> Adds;
    SmallVector<ReturnInst *, 4> Returns;
    bool Unsafe = false;
    for (Instruction &I : instructions(F)) {
      if (auto *Ret = dyn_cast<ReturnInst>(&I))
        Returns.push_back(Ret);
      if (auto *Call = dyn_cast<CallBase>(&I))
        Unsafe |= Call->isMustTailCall() || Call->hasFnAttr(Attribute::ReturnsTwice);
      Unsafe |= I.isEHPad();
      auto *Add = dyn_cast<AtomicRMWInst>(&I);
      if (!Add || !Add->use_empty() || Add->isVolatile() ||
          Add->getOperation() != AtomicRMWInst::Add ||
          Add->getOrdering() != AtomicOrdering::Monotonic ||
          Add->getType() != I64)
        continue;
      int64_t Bytes = 0;
      auto *GV = dyn_cast<GlobalVariable>(GetPointerBaseWithConstantOffset(
          Add->getPointerOperand(), Bytes, M.getDataLayout()));
      if (!GV || !Offsets.count(GV) || Bytes < 0 || Bytes % 8 ||
          uint64_t(Bytes / 8) >= cast<ArrayType>(GV->getValueType())->getNumElements())
        continue;
      Adds.push_back({Add, Offsets.lookup(GV) + uint32_t(Bytes / 8)});
    }
    // A one-branch leaf often only executes one increment. Avoid paying
    // the claim/release cost there, but keep even small hot loops eligible.
    if (Unsafe || Returns.empty() || Adds.size() < 2)
      continue;
    if (Adds.size() < 4) {
      SmallVector<std::pair<const BasicBlock *, const BasicBlock *>, 2> Edges;
      FindFunctionBackedges(F, Edges);
      if (Edges.empty())
        continue;
    }

    if (!Storage) {
      Layout.strideWords = alignTo(Words, 8u);
      Layout.lanes = 8;
      while (Layout.lanes * Layout.strideWords > MaxWords)
        Layout.lanes /= 2;
      for (auto &G : M.globals())
        if (uint32_t Offset = Offsets.lookup(&G))
          Layout.offsets.emplace_back(G.getName().str(), Offset);
      auto *Ty = ArrayType::get(I64, Layout.strideWords * Layout.lanes);
      Storage = new GlobalVariable(M, Ty, false, GlobalValue::ExternalLinkage,
                                   ConstantAggregateZero::get(Ty),
                                   PgoCounterLayout::Symbol);
      Storage->setAlignment(Align(64));
    }

    IRBuilder<> B(&*F.getEntryBlock().getFirstInsertionPt());
#ifdef EJIT_SRE_SHARED_TASKPOOL_PLATFORM
    // Like the per-core L0, the SRE core hint lives at a fixed private VA.
    // There is no runtime callback at a counter site or at function entry.
    auto *Hint = ConstantExpr::getIntToPtr(
        B.getInt64(reinterpret_cast<uintptr_t>(&EJitCoreId::profileCore)),
        B.getPtrTy());
    auto *Core = B.CreateLoad(B.getInt32Ty(), Hint);
    Core->setAtomic(AtomicOrdering::Monotonic);
#else
    // The host simulator injects the core ID via thread-local storage.
    auto *Reader = ConstantExpr::getIntToPtr(
        B.getInt64(reinterpret_cast<uintptr_t>(&EJitCoreId::current)),
        B.getPtrTy());
    auto *Core = B.CreateCall(FunctionType::get(B.getInt32Ty(), false), Reader);
#endif
    Value *Lane = B.CreateAnd(Core, Layout.lanes - 1);
    Value *Row = B.CreateInBoundsGEP(
        I64, Storage, B.CreateMul(Lane, B.getInt32(Layout.strideWords)));
    // One non-blocking attempt per invocation, not one RMW per edge. Nested
    // calls, interrupts and aliasing core IDs take the original shared path.
    auto *Claim = B.CreateAtomicCmpXchg(Row, B.getInt64(0), B.getInt64(1),
                                       Align(8), AtomicOrdering::Acquire,
                                       AtomicOrdering::Monotonic);
    Claim->setWeak(true);
    Value *Owned = B.CreateExtractValue(Claim, 1, "ejit.lane.owned");
    auto *Weights = MDBuilder(C).createBranchWeights(1000, 1);
    for (auto [Add, Offset] : Adds) {
      Instruction *Fast, *Fallback;
      SplitBlockAndInsertIfThenElse(Owned, Add, &Fast, &Fallback, Weights);
      Add->moveBefore(*Fallback->getParent(), Fallback->getIterator());
      IRBuilder<> IB(Fast);
      Value *Ptr = IB.CreateInBoundsGEP(I64, Row, IB.getInt64(Offset));
      // Only one writer. Relaxed loads/stores still permit a concurrent
      // worker snapshot, but lower to ordinary LDR/STR on AArch64.
      auto *Old = IB.CreateLoad(I64, Ptr);
      Old->setAtomic(AtomicOrdering::Monotonic);
      IB.CreateStore(IB.CreateAdd(Old, Add->getValOperand()), Ptr)
          ->setAtomic(AtomicOrdering::Monotonic);
    }
    for (auto *Ret : Returns) {
      auto *Release = SplitBlockAndInsertIfThen(Owned, Ret, false, Weights);
      IRBuilder<> IB(Release);
      IB.CreateStore(IB.getInt64(0), Row)->setAtomic(AtomicOrdering::Release);
    }
  }
}
} // namespace

#if defined(EJIT_SRE_PGO_BRANCH_AUDIT) && defined(EJIT_DIAG_ENABLE)
static std::vector<EJitPeriodConstLoadSite>
collectPeriodConstSites(Module &M, PeriodArrayRegistry &Registry) {
  EJitStructFieldPass Pass(Registry);
  Pass.initFromModule(M);
  return Pass.collectPeriodConstLoadSites(M);
}

static uint64_t saturatingAuditAdd(uint64_t L, uint64_t R) {
  const uint64_t Max = std::numeric_limits<uint64_t>::max();
  return R > Max - L ? Max : L + R;
}

static bool periodConstSitesCorrespond(const EJitPeriodConstLoadSite &L,
                                    const EJitPeriodConstLoadSite &R) {
  if (L.hasFieldOffset && R.hasFieldOffset && !L.globalName.empty() &&
      L.globalName == R.globalName && L.fieldOffset == R.fieldOffset)
    return true;
  return L.sourceLine != 0 && R.sourceLine != 0 && !L.sourceFile.empty() &&
         L.sourceFile == R.sourceFile && L.sourceLine == R.sourceLine &&
         L.sourceColumn == R.sourceColumn;
}
#endif

namespace {
#ifdef EJIT_EXPERIMENTAL_PRESERVED_DIMS
constexpr bool DefaultPreservedDimensions = true;
#else
constexpr bool DefaultPreservedDimensions = false;
#endif
} // namespace

EJitOptimizer::EJitOptimizer(PeriodArrayRegistry &reg, TargetMachine *TM)
    : EJitOptimizer(reg, DefaultPreservedDimensions, TM) {}

EJitOptimizer::EJitOptimizer(PeriodArrayRegistry &reg, bool PreserveDimensions,
                             TargetMachine *TM)
    : registry_(reg), preserveDimensions_(PreserveDimensions) {
  // Register the full LLVM analysis set and its proxies before constructing
  // the per-tier pass managers.
  PassBuilder PB(TM);
  PB.registerFunctionAnalyses(FAM_);
  PB.registerLoopAnalyses(LAM_);
  PB.registerCGSCCAnalyses(CGAM_);
  PB.registerModuleAnalyses(MAM_);
  PB.crossRegisterProxies(LAM_, FAM_, CGAM_, MAM_);

  // Pre-build the cached FunctionPassManagers, reused across compilations.
  //
  // By the time these run, runPipeline has turned the period-index argument and
  // every period_const field into a compile-time constant. The post-specialization
  // cleanup is the real LLVM -O2 function-simplification pipeline (SROA,
  // InstCombine, SCCP, GVN, CorrelatedValuePropagation, BDCE, DSE, loop-rotate,
  // LICM, loop-unroll, ...), which exploits those constants
  // far more aggressively than the old hand-rolled 8-pass sequence. One cached
  // FPM per tier; runOptimizationPipeline picks by ctx.optLevel.
  //
  // LowerExpectIntrinsic must run FIRST: it is NOT in
  // buildFunctionSimplificationPipeline, and the AOT IR carries llvm.expect
  // guards (__builtin_expect / LIKELY) on top of period_const conditions. Once
  // StructFieldPass (phase 1c) turns those conditions into constants, lowering
  // expect(x,y) -> x lets the O2 pipeline fold the branch and DCE its dead
  // half.
  lowerExpectFPM_.addPass(LowerExpectIntrinsicPass());

  simplifyO1_ = PB.buildFunctionSimplificationPipeline(
      llvm::OptimizationLevel::O1, ThinOrFullLTOPhase::None);
  simplifyO2_ = PB.buildFunctionSimplificationPipeline(
      llvm::OptimizationLevel::O2, ThinOrFullLTOPhase::None);
  simplifyO3_ = PB.buildFunctionSimplificationPipeline(
      llvm::OptimizationLevel::O3, ThinOrFullLTOPhase::None);

  // The standard Ox function-simplification pipeline already runs
  // profile-aware loop transforms when !prof metadata is present. Keep only
  // the additional Tier-2 memory-operation specialization here.
  pgoUseFPM_.addPass(PGOMemOPSizeOpt());

  // cleanupFPM_ — Phase 4, run after the second StructFieldPass. Unrolling
  // turns a loop-variant array access g_arr[k].field into constant-index GEPs
  // (g_arr[0]/[1]/...), which only then become substitutable. Once
  // StructFieldPass replaces them, this fold/propagate/simplify pass collapses
  // the freshly-constant values and drops what became dead — the same treatment
  // Phase 2 gave the first wave of constants.
  cleanupFPM_.addPass(InstCombinePass());
  cleanupFPM_.addPass(SCCPPass());
  cleanupFPM_.addPass(SimplifyCFGPass());
  cleanupFPM_.addPass(ADCEPass());

  // Vectorize only after the second field substitution and cleanup, so the
  // cost model sees the final loop body. PassBuilder(TM) supplies the JIT
  // target's TTI instead of the generic target-independent cost model.
  vectorFPM_.addPass(LoopVectorizePass());
  vectorFPM_.addPass(SLPVectorizerPass());
  vectorFPM_.addPass(InstCombinePass());
}

void EJitOptimizer::clearAnalyses() {
  MAM_.clear();
  CGAM_.clear();
  FAM_.clear();
  LAM_.clear();
}

// Only cache the entry's resolved runtime views. The pass must rediscover
// arguments, calls, globals and local witnesses in each new IR snapshot.
static SmallVector<EJitBoundPointerView, kEJitMaxBoundPointers>
resolveBoundViews(const Module &M, const SpecializationContext &ctx,
                  bool PreserveDimensions) {
  auto Views = ctx.boundPointers;
  if (Views.empty())
    return Views;
  const Function *Root = M.getFunction(ctx.fnName);
  if (!Root)
    return Views;
  DenseMap<uint64_t, StringRef> Periods;
  if (MDNode *MD = Root->getMetadata(MD_EJIT_METADATA))
    for (const MDOperand &Op : MD->operands()) {
      auto *Sub = dyn_cast<MDNode>(Op.get());
      if (!Sub || Sub->getNumOperands() < 3)
        continue;
      auto *Tag = dyn_cast<MDString>(Sub->getOperand(0));
      auto *Period = dyn_cast<MDString>(Sub->getOperand(1));
      auto *Index = mdconst::dyn_extract<ConstantInt>(Sub->getOperand(2));
      if (Tag && Period && Index && Tag->getString() == TAG_EJIT_BOUND_PTR)
        Periods.try_emplace(Index->getZExtValue(), Period->getString());
    }
  for (auto &View : Views) {
    if (PreserveDimensions &&
        View.periodInstance != std::numeric_limits<uint32_t>::max())
      continue;
    StringRef Period = Periods.lookup(View.argIndex);
    for (const auto &Dim : ctx.dimensions)
      if (Dim.periodName == Period) {
        View.periodInstance = Dim.cellIdx;
        break;
      }
  }
  return Views;
}

// The selected entry is exported and explicitly looked up by ORC. Retention
// lists are not incoming execution contexts for that entry. Remove only those
// references, then prune bounded, trivially dead internal caller chains. Keep
// live calls, address escapes, recursion and retained helpers intact: the
// preserved pass must still reject a non-closed entry in those cases.
static void preparePreservedEntryReferences(Module &M, StringRef EntryName) {
  Function *Root = M.getFunction(EntryName);
  if (!Root || Root->isDeclaration() || !Root->hasExternalLinkage() ||
      !hasMDStringEntry(Root->getMetadata(MD_EJIT_METADATA), TAG_EJIT_ENTRY))
    return;

  removeFromUsedLists(
      M, [Root](Constant *C) { return C->stripPointerCasts() == Root; });
  Root->removeDeadConstantUsers();
  if (Root->use_empty())
    return;

  // Walk only the entry's incoming instruction users, not unrelated dead
  // functions or registered objects. Constant/alias escapes stay conservative.
  SmallVector<Function *, 16> Callers{Root};
  unsigned RemainingUses = 16384;
  for (unsigned I = 0; I < Callers.size() && Callers.size() != 128; ++I)
    for (User *U : Callers[I]->users()) {
      if (!RemainingUses--)
        return;
      auto *Inst = dyn_cast<Instruction>(U);
      if (!Inst || is_contained(Callers, Inst->getFunction()))
        continue;
      Callers.push_back(Inst->getFunction());
      if (Callers.size() == 128)
        break;
    }

  unsigned Removed = 0;
  for (unsigned Round = 0; Round != 8 && Removed != 128; ++Round) {
    bool Changed = false;
    for (Function *&F : reverse(Callers)) {
      if (!F || F == Root || !F->hasLocalLinkage() || F->hasComdat() ||
          hasMDStringEntry(F->getMetadata(MD_EJIT_METADATA), TAG_EJIT_ENTRY))
        continue;
      F->removeDeadConstantUsers();
      if (!F->use_empty())
        continue;
      F->eraseFromParent();
      F = nullptr;
      Changed = true;
      if (++Removed == 128)
        break;
    }
    Root->removeDeadConstantUsers();
    if (!Changed || Root->use_empty())
      break;
  }
  EJIT_DIAG_VERBOSE(
      "preserved entry references func=%s dead_functions=%u closed=%u",
      Root->getName().str().c_str(), Removed,
      static_cast<unsigned>(Root->use_empty()));
}

#ifdef EJIT_ASAN
/// Emit the EJIT-ASAN entry stub (see EJIT_ASAN_CHECK.md for the shape) at
/// the very end of runPipeline, after the last StructFieldPass run and the
/// audit snapshot, so no later pass can re-fold the check loads. Every
/// function with its own bound folds gets a stub; one gate call per entry,
/// and the gate's returned rank selects the bound argument this scan
/// checks — all of its published fields. Folded fields compare their baked
/// constant, drift fields report the observed value through the hook;
/// everything rejoins — report-only.
static void emitAsanEntryChecks(Module &M, const SpecializationContext &Ctx) {
  EJitAsanCapture *Cap = Ctx.asanCapture;
  if (!Cap || Cap->entryFolds.empty())
    return;
  Function *F = M.getFunction(Ctx.fnName);
  if (!F || F->isDeclaration())
    return;
  // A fold captured from another function's formals belongs to THAT
  // function's argument list; only the entry's own folds are emittable.
  unsigned Foreign = 0;
  for (const EJitAsanEntryFold &EF : Cap->entryFolds)
    if (EF.function != Ctx.fnName || EF.argNo >= F->arg_size())
      ++Foreign;
  if (Foreign == Cap->entryFolds.size())
    return; // Nothing emittable for this function.
  if (Foreign)
    EJIT_DIAG_VERBOSE("[EJIT-ASAN] entry stub skipped %u fold(s) owned by "
                      "other module functions fn=%s",
                      Foreign, Ctx.fnName.c_str());
  // Claim the slot only when at least one site can still publish: a
  // budget-exhausted compile claiming a slot would park a bound=0 dead slot
  // (or worse, rename a dead slot and bury the previous claimant's trace).
  const uint32_t SiteWatermark = gEJitAsanState.siteCounter.loadRelaxed();
  if (SiteWatermark >= EJIT_ASAN_MAX_SITES) {
    // Count the wholesale-dropped folds so the exact-exhaustion case (a
    // budget that filled up before this compile) still shows a nonzero
    // entry_sites_dropped and the FULL marker in the dump — the per-fold
    // rejection path inside ejitAsanPublishSite is unreachable here.
    gEJitAsanState.sitesDropped.fetchAddRelaxed(
        Cap->entryFolds.size() - Foreign);
    EJIT_DIAG("[EJIT-ASAN] capture DROPPED: site budget full (cap=%d) "
              "fn=%s folds=%zu",
              EJIT_ASAN_MAX_SITES, Ctx.fnName.c_str(), Cap->entryFolds.size());
    return;
  }
  const uint32_t Slot = ejitAsanClaimSlot(Ctx.fnName);
  if (Slot == kEJitAsanNoSlot) {
    // Whole-capture loss to a full SLOT table: counted separately from the
    // site budget so entry_sites_dropped stays about sites.
    gEJitAsanState.slotsDropped.fetchAddRelaxed(1);
    EJIT_DIAG("[EJIT-ASAN] capture DROPPED: slot table full (cap=%d) fn=%s",
              EJIT_ASAN_MAX_SLOTS, Ctx.fnName.c_str());
    return;
  }
  SmallVector<EJitAsanEntryFold *, 8> Published;
  unsigned BudgetSkipped = 0;
  for (EJitAsanEntryFold &EF : Cap->entryFolds) {
    if (EF.function != Ctx.fnName || EF.argNo >= F->arg_size())
      continue; // Counted and logged above.
    const uint8_t Kind = EF.folded ? kEJitAsanKindFolded : kEJitAsanKindDrift;
    const uint32_t Site =
        ejitAsanPublishSite(Slot, Ctx.fnName, EF.period, Kind,
                            static_cast<uint8_t>(Ctx.tier), EF.argNo,
                            EF.width, EF.align, EF.byteOffset, EF.expected);
    if (Site == kEJitAsanNoSite) {
      ++BudgetSkipped;
      continue;
    }
    EF.siteId = Site;
    Published.push_back(&EF);
  }
  if (Published.empty())
    // Everything own was budget-skipped: a gate-only stub would charge the
    // function for nothing.
    return;
  if (BudgetSkipped)
    // One line per compile, mirroring the version-budget discipline — this
    // capture's remaining folds stay worker-probe-only.
    EJIT_DIAG("[EJIT-ASAN] capture DROPPED: site budget full (cap=%d) "
              "fn=%s folds=%u",
              EJIT_ASAN_MAX_SITES, Ctx.fnName.c_str(), BudgetSkipped);
  SmallVector<uint32_t, 8> RankArgs;
  for (const EJitAsanEntryFold *EF : Published)
    if (!is_contained(RankArgs, EF->argNo))
      RankArgs.push_back(EF->argNo);
  sort(RankArgs);
  // Before emission, and only once at least one site is published: this
  // ordering is the gate's liveness invariant — a nonzero boundCount
  // implies activeSites >= 1 implies a real stub exists, so an armed slot
  // can never be a dead slot the claim path might rename. The version goes
  // live only after the compile, so the next arming on any core serves
  // every bound argument this stub scans.
  ejitAsanSetSlotBound(Slot, RankArgs.size());

  LLVMContext &C = M.getContext();
  auto *GateTy =
      FunctionType::get(Type::getInt32Ty(C), {Type::getInt32Ty(C)}, false);
  auto *HookTy = FunctionType::get(
      Type::getVoidTy(C),
      {Type::getInt32Ty(C), PointerType::get(C, 0), Type::getInt64Ty(C)},
      false);
  FunctionCallee Gate = M.getOrInsertFunction("__ejit_asan_gate", GateTy);
  FunctionCallee Hook = M.getOrInsertFunction("__ejit_asan_mismatch", HookTy);

  // Split the entry block after its PHIs (if any): the head keeps every
  // predecessor and PHIs untouched; the rest becomes the continuation.
  BasicBlock *Head = &F->getEntryBlock();
  BasicBlock::iterator It = Head->begin();
  while (isa<PHINode>(It))
    ++It;
  BasicBlock *Cont = Head->splitBasicBlock(It, "asan.cont");
  Head->getTerminator()->eraseFromParent();
  IRBuilder<> B(Head);
#ifdef EJIT_FREESTANDING
  // The per-core schedule is one plain global (the platform gives every
  // core its own instance), so the stub reaches it with one constant load:
  // a call of a NON-served function costs that load, a compare, and a
  // branch — no call, no write, no shared traffic. Only the served
  // function's calls go further: the countdown skip below, then the gate.
  auto *Cell = cast<GlobalVariable>(
      M.getOrInsertGlobal("__ejit_asan_cell", B.getInt8Ty()));
  auto *ActAddr =
      B.CreateGEP(B.getInt8Ty(), Cell,
                  B.getInt64(offsetof(EJitAsanCell, active)), "asan.cact");
  Value *Act =
      B.CreateAlignedLoad(B.getInt32Ty(), ActAddr, Align(4), "asan.active");
  Value *Go = B.CreateOr(
      B.CreateICmpEQ(Act, B.getInt32(0), "asan.idle"),
      B.CreateICmpEQ(Act, B.getInt32(Slot + 1), "asan.mine"), "asan.go");
  BasicBlock *Served = BasicBlock::Create(C, "asan.served", F, Cont);
#if EJIT_ASAN_WATCHDOG_CALLS != 0
  // Stall watchdog on the bounce path: count the bounced calls (this is
  // exactly the wedge symptom — the served function is not being called)
  // and let the gate force-rotate the schedule once a full window of them
  // accumulates without a single scan.
  BasicBlock *Wd = BasicBlock::Create(C, "asan.wd", F, Cont);
  BasicBlock *WdGate = BasicBlock::Create(C, "asan.wdgate", F, Cont);
  B.CreateCondBr(Go, Served, Wd);
  B.SetInsertPoint(Wd);
  auto *WdAddr =
      B.CreateGEP(B.getInt8Ty(), Cell,
                  B.getInt64(offsetof(EJitAsanCell, watchdog)), "asan.cwd");
  Value *W = B.CreateAlignedLoad(B.getInt32Ty(), WdAddr, Align(4), "asan.w");
  Value *W2 = B.CreateAdd(W, B.getInt32(1), "asan.w2");
  B.CreateAlignedStore(W2, WdAddr, Align(4));
  B.CreateCondBr(
      B.CreateICmpUGE(W2, B.getInt32(EJIT_ASAN_WATCHDOG_CALLS), "asan.trip"),
      WdGate, Cont);
  B.SetInsertPoint(WdGate);
  B.CreateCall(Gate, {B.getInt32(Slot)});
  B.CreateBr(Cont);
#else
  B.CreateCondBr(Go, Served, Cont);
#endif
  B.SetInsertPoint(Served);
  // Interval skip, inline on the private cell: a plain load and store, the
  // owning core is the only writer.
  auto *CdAddr =
      B.CreateGEP(B.getInt8Ty(), Cell,
                  B.getInt64(offsetof(EJitAsanCell, countdown)), "asan.ccd");
  Value *Cd =
      B.CreateAlignedLoad(B.getInt32Ty(), CdAddr, Align(4), "asan.cd");
  BasicBlock *Dec = BasicBlock::Create(C, "asan.dec", F, Cont);
  BasicBlock *GateBB = BasicBlock::Create(C, "asan.gate", F, Cont);
  B.CreateCondBr(B.CreateICmpNE(Cd, B.getInt32(0), "asan.skip"), Dec, GateBB);
  B.SetInsertPoint(Dec);
  B.CreateAlignedStore(B.CreateSub(Cd, B.getInt32(1), "asan.next"), CdAddr,
                       Align(4));
#if EJIT_ASAN_WATCHDOG_CALLS != 0
  // A countdown decrement is progress toward the next scan, not a stall:
  // clear the watchdog inline so a round-robin over many functions never
  // trips it (the cold-armed-function wedge still accumulates).
  B.CreateAlignedStore(
      B.getInt32(0),
      B.CreateGEP(B.getInt8Ty(), Cell,
                  B.getInt64(offsetof(EJitAsanCell, watchdog)), "asan.wclr"),
      Align(4));
#endif
  B.CreateBr(Cont);
  B.SetInsertPoint(GateBB);
#else
  BasicBlock *GateBB = BasicBlock::Create(C, "asan.gate", F, Cont);
  B.CreateBr(GateBB);
  B.SetInsertPoint(GateBB);
#endif
  CallInst *Sub = B.CreateCall(Gate, {B.getInt32(Slot)}, "asan.sub");
  SwitchInst *Rotate =
      B.CreateSwitch(Sub, Cont, static_cast<unsigned>(RankArgs.size()));

  for (unsigned Rank = 0; Rank < RankArgs.size(); ++Rank) {
    BasicBlock *Check =
        BasicBlock::Create(C, ("asan.check" + Twine(Rank)).str(), F, Cont);
    Rotate->addCase(B.getInt32(Rank), Check);
    B.SetInsertPoint(Check);
    for (EJitAsanEntryFold *EF : Published) {
      if (EF->argNo != RankArgs[Rank])
        continue;
      Type *LoadTy = EF->width == 1 ? Type::getInt1Ty(C)
                                    : Type::getIntNTy(C, EF->width);
      Argument *Arg = F->getArg(EF->argNo);
      Value *Addr =
          B.CreateInBoundsGEP(B.getInt8Ty(), Arg, B.getInt64(EF->byteOffset));
      if (!EF->folded) {
        // Drift observation: every scan of this argument reports the field
        // value through the hook — no comparison here; the hook protocol
        // judges it against the last-seen baseline. Acquire when the
        // original load was atomic.
        LoadInst *V = B.CreateAlignedLoad(LoadTy, Addr, MaybeAlign(EF->align));
        if (EF->atomic)
          V->setAtomic(AtomicOrdering::Acquire);
        B.CreateCall(Hook,
                     {B.getInt32(EF->siteId), Arg,
                      B.CreateZExt(V, B.getInt64Ty(), "asan.seen")});
        continue;
      }
      Value *V = B.CreateAlignedLoad(LoadTy, Addr, MaybeAlign(EF->align));
      Value *Ok =
          B.CreateICmpEQ(V, ConstantInt::get(LoadTy, EF->expected), "asan.ok");
      BasicBlock *Fail = BasicBlock::Create(C, "asan.fail", F, Cont);
      BasicBlock *GoOn = BasicBlock::Create(C, "asan.next", F, Cont);
      B.CreateCondBr(Ok, GoOn, Fail);
      B.SetInsertPoint(Fail);
      B.CreateCall(Hook, {B.getInt32(EF->siteId), Arg,
                          B.CreateZExt(V, B.getInt64Ty(), "asan.bad")});
      B.CreateBr(GoOn);
      B.SetInsertPoint(GoOn);
    }
    B.CreateBr(Cont);
  }
}

// Final-module drift walk: classify the annotated loads that survived the
// fold patterns and enumerate registered objects' annotated fields into
// the capture. Runs BEFORE emitAsanEntryChecks (the stub's own check
// loads match the metadata-free bound-field fallback).
static void captureAsanDrift(Module &M, const SpecializationContext &Ctx,
                             PeriodArrayRegistry &Registry) {
  if (!Ctx.asanCapture)
    return;
  // Same construction as the substitution pass: without the root function
  // the bound-argument propagation falls back to unique-binder inference,
  // which is ambiguous in multi-entry modules and loses every bound state.
  SmallVector<EJitLocalWitnessPeriod, 4> LocalPeriods;
  for (const auto &Dim : Ctx.dimensions)
    LocalPeriods.push_back({Dim.periodName, Dim.cellIdx});
  EJitStructFieldPass Pass(Registry, Ctx.boundPointers, Ctx.fnName,
                           LocalPeriods);
  Pass.setAsanNoFoldLoads(Ctx.asanMode);
  Pass.initFromModule(M);
  Pass.captureDriftSites(M, *Ctx.asanCapture);
}
#endif

void EJitOptimizer::runPipeline(Module &M, const SpecializationContext &ctx) {
  if (preserveDimensions_) {
    clearAnalyses();
    preparePreservedEntryReferences(M, ctx.fnName);
  }
  ctx.foldSnapshot = beginFoldSnapshot(M, ctx);
  auto FinishSnapshot = make_scope_exit([&] {
    if (ctx.foldSnapshot) {
      finishFoldSnapshot(M);
      ctx.foldSnapshot->firstSite.clear();
      ctx.foldSnapshot->firstSite.rehash(0);
      ctx.foldSnapshot->finishCapture();
    }
  });
  // All tier exits, including temporary PGO Gen and audit-only Baseline, must
  // return executable IR with real runtime inputs and no private marker.
  auto LowerFreeDims = make_scope_exit([&] {
    if (lowerEJitLocalFreeDims(M))
      EJIT_DIAG_VERBOSE("local-free-dim remaining boundaries lowered to real inputs");
    // ORC destroys the module/context after materialization. MemorySSA and
    // other cached analysis results must die while their IR is still alive,
    // including unmarked modules and rejected-boundary fallback paths.
    clearAnalyses();
  });
  if (ctx.candidateCapture) {
    EJitStructFieldPass::tagFrozenSites(M);
    ctx.candidateCapture->frozen.captured = true;
  }
  EJIT_DIAG_VERBOSE("pipeline begin func=%s key=0x%016lx opt=%d dims=%zu "
                    "tier=%d module=%s",
                    ctx.fnName.c_str(), ctx.cacheKey,
                    static_cast<int>(ctx.optLevel), ctx.dimensions.size(),
                    static_cast<int>(ctx.tier), M.getName().str().c_str());
  lastCounterNames_.clear();
  lastVpFunctions_.clear();
  scalarSiteCountsByFunc_.clear();

  // AOT bitcode can carry per-function target features that override the JIT
  // target machine. Keep every AArch64 function on the SRE's AdvSIMD baseline.
  if (M.getTargetTriple().isAArch64()) {
    for (Function &F : M) {
      if (F.isDeclaration())
        continue;
      SmallVector<StringRef, 8> Feats;
      Attribute A = F.getFnAttribute("target-features");
      if (A.isValid())
        A.getValueAsString().split(Feats, ',');
      llvm::erase_if(Feats, [](StringRef S) {
        return S == "+neon" || S == "-neon" ||
               S.starts_with("+sve") || S.starts_with("-sve");
      });
      Feats.append({"+neon", "-sve", "-sve2"});
      F.addFnAttr("target-features", join(Feats, ","));
    }
  }
#if defined(EJIT_SRE_PGO_BRANCH_AUDIT) && defined(EJIT_DIAG_ENABLE)
  lastPeriodConstLoadSites_.clear();
  std::vector<EJitPeriodConstLoadSite> AuditInputSites;
  uint64_t AuditSampledEntries = 0;
  if (ctx.tier == CompileTier::Instrumented ||
      ctx.tier == CompileTier::PGOUse) {
    EJitStructFieldPass AuditPass(registry_);
    AuditPass.initFromModule(M);
    auto Sites = AuditPass.instrumentPeriodConstLoadSites(M);
    if (ctx.tier == CompileTier::Instrumented)
      lastPeriodConstLoadSites_.append(Sites.begin(), Sites.end());
    else if (!ctx.periodConstLoadSites.empty())
      AuditInputSites = ctx.periodConstLoadSites;
    else
      AuditInputSites = std::move(Sites);
  } else if (!ctx.periodConstLoadSites.empty()) {
    AuditInputSites = ctx.periodConstLoadSites;
  } else {
    AuditInputSites = collectPeriodConstSites(M, registry_);
  }
#endif

  // Phase 1 is common to Gen/Use. In preserved mode, period values exist
  // only in the load evaluator; the real arguments remain in executable IR.
  const auto BoundViews = resolveBoundViews(M, ctx, preserveDimensions_);
  EJIT_DIAG("bound views fn=%s resolved=%llu/%llu", ctx.fnName.c_str(),
            static_cast<unsigned long long>(BoundViews.size()),
            static_cast<unsigned long long>(ctx.boundPointers.size()));
  applyBoundPointerFacts(M, ctx);
  preReplacePeriodIndices(M, ctx);
  runInstCombine(M);
  EJIT_DIAG_DEBUG("pipeline phase1b done: InstCombine");
  // Inlining is intentionally not run here: the AOT pre-optimization
  // (EJitRegisterBitcodePass: AlwaysInline + ModuleInliner(O2)) already expanded
  // callee bodies in the embedded bitcode, so their period_const GEP chains are
  // already traceable to the global.
  //   (c) Replace the period_const loads with their runtime constant values.
  runStructFieldPass(M, ctx, BoundViews);
  EJIT_DIAG_DEBUG("pipeline phase1c done: StructFieldPass");
  //   (d) Push the constants across call edges. Wherever the AOT inliner kept
  //       a call, the callee still re-derives cell addressing and re-tests
  //       guards from its arguments — which phases 1a-1c just made constant at
  //       every call site. IPSCCP propagates them into the callee bodies (and
  //       constant returns back out).
  runInterproceduralPropagation(M);
  EJIT_DIAG_DEBUG("pipeline phase1d done: IPSCCP");
  //   (e,f) The propagated arguments expose callee GEP chains exactly as 1a
  //       did for the entry: fold them, then substitute the callee period_const
  //       loads they root, so phases 2-4 exploit the constants in every
  //       function, not just the entry.
  runInstCombine(M);
  runStructFieldPass(M, ctx, BoundViews);
  EJIT_DIAG_DEBUG("pipeline phase1ef done: callee InstCombine+StructFieldPass");

  if (ctx.tier == CompileTier::Instrumented) {
    // The counter increment lowers to `atomicrmw add i64` (§5, InstrProfOpts
    // .Atomic). AOT bitcode compiled for generic AArch64 carries
    // "+outline-atomics" in its fn "target-features" attribute (the default
    // on Linux aarch64 toolchains), which overrides the JIT's global target
    // features and makes the backend outline the atomicrmw into an
    // __aarch64_ldadd8_relax libcall that does not exist on SRE / freestanding.
    // Replace either spelling with an explicit disable. Merely deleting
    // -outline-atomics can re-enable the target-machine default.
    for (Function &F : M) {
      if (F.isDeclaration())
        continue;
      Attribute A = F.getFnAttribute("target-features");
      if (!A.isValid())
        continue;
      SmallVector<StringRef, 8> Feats;
      StringRef(A.getValueAsString()).split(Feats, ',');
      auto It = llvm::remove_if(Feats, [](StringRef S) {
        return S == "+outline-atomics" || S == "-outline-atomics";
      });
      if (It != Feats.end()) {
        Feats.erase(It, Feats.end());
        Feats.push_back("-outline-atomics");
        F.addFnAttr("target-features", join(Feats, ","));
      }
    }

    // Tier-1 (PGO Gen): lightOpt then instrument. lightOpt is the shared
    // Gen/Use prefix (identical to Tier-2) so the CFG - and thus the PGO
    // hash - matches. No mainFPM_: Tier-1 is temporary, lightly optimized.
    runLightOptPipeline(M);
    if (ctx.candidateCapture)
      ctx.candidateCapture->capturePrefix(M);
    // Provenance has been copied out; do not carry diagnostics into PGO schema
    // or emitted code. Canonical identity also strips it defensively.
    for (Function &F : M)
      for (BasicBlock &BB : F)
        for (Instruction &I : BB)
          I.setMetadata(FrozenSiteMD, nullptr);
    ModulePassManager GenMPM;
    GenMPM.addPass(PGOInstrumentationGen(PGOInstrumentationType::FDO));
    // Keep atomic lowering as the fallback for unsharded or contended sites.
    InstrProfOptions InstrProfOpts;
    InstrProfOpts.Atomic = true;
    GenMPM.addPass(InstrProfilingLoweringPass(InstrProfOpts));
    GenMPM.run(M, MAM_);
#ifndef EJIT_SRE_PGO_VALUE_PROFILE
    // Keep LLVM's original __profd_ inventory for Gen/Use matching, but
    // do not call the no-op value collector on every indirect call/memop.
    for (StringRef Name : {"__llvm_profile_instrument_target",
                           "__llvm_profile_instrument_memop"})
      if (auto *Hook = M.getFunction(Name); Hook && Hook->isDeclaration())
        for (User *U : make_early_inc_range(Hook->users()))
          if (auto *Call = dyn_cast<CallInst>(U);
              Call && Call->getCalledFunction() == Hook && Call->use_empty())
            Call->eraseFromParent();
#endif
#ifdef EJIT_SRE_PGO_VALUE_PROFILE
    // Scalar/loop-bound value sites (EJIT_VALUE_PROFILE.md §7.1): discover +
    // instrument AFTER the Gen/Lowering passes (so the CFG carries the same
    // critical-edge splits the Tier-2 Use phase will reproduce - the site
    // numbering must agree) and BEFORE captureCounterGlobals (which merges the
    // per-function site counts into the capture the compile driver reads).
    bool EnableValueProfile = true;
#ifdef EJIT_SRE_PGO_BRANCH_AUDIT
    EnableValueProfile = !ctx.profileAuditOnly;
#endif
    if (EnableValueProfile) {
      for (Function &F : M.functions())
        if (!F.isDeclaration())
          runValueProfileOnFunction(
              F, FAM_, EJitValueProfileMode::Instrument,
              [this](StringRef name, uint32_t count) {
                recordScalarSiteCount(name, count);
              },
              ctx.samplingSessionId);
    }
#endif
    captureCounterGlobals(M);
    if (ctx.counterLayout && !ctx.candidateCapture)
      shardTier1Counters(M, *ctx.counterLayout);
    // Complete the candidate only after extracting the schema produced by
    // this exact prefix. This is still IR-only work; the caller can skip ORC
    // emission when the result joins an existing representative group.
    if (ctx.candidateCapture) {
      std::vector<PgoFunctionSchema> Schema;
      for (StringRef PgoName : lastCounterNames_) {
        std::string ProfcName = ("__profc_" + PgoName).str();
        std::string ProfdName = ("__profd_" + PgoName).str();
        auto *Profc = M.getGlobalVariable(ProfcName, true);
        auto *Profd = M.getGlobalVariable(ProfdName, true);
        auto *Counters = Profc ? dyn_cast<ArrayType>(Profc->getValueType())
                               : nullptr;
        auto *Data = Profd
                         ? dyn_cast_or_null<ConstantStruct>(
                               Profd->getInitializer())
                         : nullptr;
        if (!Counters || !Data || Data->getNumOperands() < 8) {
          Schema.clear();
          break;
        }
        auto *NameHash = dyn_cast<ConstantInt>(Data->getOperand(0));
        auto *FuncHash = dyn_cast<ConstantInt>(Data->getOperand(1));
        auto *ValueSites = dyn_cast<Constant>(Data->getOperand(7));
        auto *IcSites = ValueSites
                            ? dyn_cast_or_null<ConstantInt>(
                                  ValueSites->getAggregateElement(0u))
                            : nullptr;
        auto *MemSites = ValueSites
                             ? dyn_cast_or_null<ConstantInt>(
                                   ValueSites->getAggregateElement(1u))
                             : nullptr;
        if (!NameHash || !FuncHash || !IcSites || !MemSites) {
          Schema.clear();
          break;
        }
        PgoFunctionSchema S;
        S.pgoName = PgoName.str();
        S.funcHash = FuncHash->getZExtValue();
        S.pgoNameHash = NameHash->getZExtValue();
        S.numCounters = static_cast<uint32_t>(Counters->getNumElements());
        S.numIcSites = static_cast<uint32_t>(IcSites->getZExtValue());
        S.numMemSites = static_cast<uint32_t>(MemSites->getZExtValue());
        for (const EJitVpFunctionInfo &Info : lastVpFunctions_)
          if (Info.pgoHash == S.pgoNameHash) {
            S.numScalarSites = Info.numScalarSites;
            break;
          }
        Schema.push_back(std::move(S));
      }
      ctx.candidateCapture->complete(Schema);
    }
    EJIT_DIAG_VERBOSE(
        "pipeline done (Tier-1) func=%s key=0x%016lx counters=%zu",
        ctx.fnName.c_str(), ctx.cacheKey, lastCounterNames_.size());
    return; // codegen; counters land in RW data
  }

  if (ctx.tier == CompileTier::PGOUse) {
    // Tier-2 (PGO Use): same prefix as Tier-1 (lightOpt) for hash match,
    // then annotate !prof from the in-memory profile, then the full
    // optimization pipeline (consumes !prof via BFI/BPI/PSI -> codegen block
    // placement). If profile synthesis failed (empty), fall back to Baseline.
    std::unique_ptr<Module> AuditModule;
    Module *ProfileModule = &M;
#ifdef EJIT_SRE_PGO_BRANCH_AUDIT
    if (ctx.profileAuditOnly) {
      AuditModule = CloneModule(M);
      ProfileModule = AuditModule.get();
    }
#endif
    runLightOptPipeline(*ProfileModule);
    if (!ctx.profileData.empty()) {
      auto InMemFS = IntrusiveRefCntPtr<vfs::InMemoryFileSystem>(
          new vfs::InMemoryFileSystem());
      InMemFS->addFile("/ejit.prof", 0,
                       MemoryBuffer::getMemBufferCopy(ctx.profileData));
      ModulePassManager UseMPM;
      UseMPM.addPass(PGOInstrumentationUse(
          /*Filename=*/"/ejit.prof", /*Remap=*/"", /*IsCS=*/false,
          IntrusiveRefCntPtr<vfs::FileSystem>(InMemFS)));
      UseMPM.run(*ProfileModule, MAM_);
#if defined(EJIT_SRE_PGO_BRANCH_AUDIT) && defined(EJIT_DIAG_ENABLE)
      auto Summaries = analyzeBranchProfiles(*ProfileModule, ctx.fnName);
      uint64_t Instructions = 0;
      uint32_t Branches = 0;
      uint32_t Profiled = 0;
      uint32_t Biased = 0;
      uint32_t Balanced = 0;
      uint32_t ZeroEdges = 0;
      uint64_t RootEntries = 0;
      for (const auto &Summary : Summaries) {
        Instructions += Summary.instructionCount;
        Branches += Summary.branchSites;
        Profiled += Summary.profiledSites;
        Biased += Summary.biasedSites95;
        Balanced += Summary.balancedSites60;
        ZeroEdges += Summary.zeroCountEdges;
        if (Summary.isRoot) {
          RootEntries = Summary.entryCount;
          AuditSampledEntries = Summary.entryCount;
        }
        EJIT_DIAG_DEBUG(
            "branch-audit-fn entry=%s fn=%s root=%u entries=%llu insts=%llu "
            "branches=%u profiled=%u biased95=%u balanced60=%u zero_edges=%u",
            ctx.fnName.c_str(), Summary.functionName.c_str(), Summary.isRoot,
            static_cast<unsigned long long>(Summary.entryCount),
            static_cast<unsigned long long>(Summary.instructionCount),
            Summary.branchSites, Summary.profiledSites, Summary.biasedSites95,
            Summary.balancedSites60, Summary.zeroCountEdges);
      }
      EJIT_DIAG(
          "branch-audit entry=%s key=0x%016llx root_entries=%llu funcs=%u "
          "insts=%llu branches=%u profiled=%u biased95=%u balanced60=%u "
          "zero_edges=%u",
          ctx.fnName.c_str(), static_cast<unsigned long long>(ctx.cacheKey),
          static_cast<unsigned long long>(RootEntries),
          static_cast<unsigned>(Summaries.size()),
          static_cast<unsigned long long>(Instructions), Branches, Profiled,
          Biased, Balanced, ZeroEdges);
#endif
    }
#if defined(EJIT_SRE_PGO_BRANCH_AUDIT) && defined(EJIT_DIAG_ENABLE)
    EJitStructFieldPass::removePeriodConstLoadInstrumentation(M);
#endif
#ifdef EJIT_SRE_PGO_BRANCH_AUDIT
    if (ctx.profileAuditOnly) {
      // The clone consumed profile data solely for diagnostics. Keep the
      // publish module profile-free so audit-only mode is behaviorally the
      // same optimization pipeline as ejit_init() Baseline.
      clearAnalyses();
      runOptimizationPipeline(M, ctx, CompileTier::Baseline, BoundViews);
#if defined(EJIT_DIAG_ENABLE)
      auto FinalSites = collectPeriodConstSites(M, registry_);
      recordPeriodConstBenefit(ctx, AuditInputSites, FinalSites,
                            AuditSampledEntries);
#endif
      EJIT_DIAG_VERBOSE("pipeline done (audit-only Baseline) func=%s "
                        "key=0x%016lx",
                        ctx.fnName.c_str(), ctx.cacheKey);
      return;
    }
#endif
#ifdef EJIT_SRE_PGO_VALUE_PROFILE
    // Scalar/loop-bound sites (EJIT_VALUE_PROFILE.md §7.1): annotate with
    // !ejit.vp metadata AFTER the Use phase (same post-split CFG as Tier-1's
    // discovery, so site numbering matches) and BEFORE the inliner (so the
    // metadata rides inlined instructions into their callers).
    if (!ctx.scalarValueSites.empty()) {
      for (Function &F : M.functions())
        if (!F.isDeclaration())
          runValueProfileOnFunction(F, FAM_, EJitValueProfileMode::Annotate);
    }
#endif
    // PGO-guided inline (§12 阶段3): profile-aware inlining of callees, after
    // PGOUse set ProfileSummary so the InlineAdvisor uses the profile. Requires
    // non-pre-inlined bitcode (PASS1 PGO mode, stage 3b) to have callees to
    // inline; a no-op on already-pre-inlined bitcode.
#ifdef EJIT_SRE_PGO_VALUE_PROFILE
    // Value profiling (EJIT_VALUE_PROFILE.md §6): official indirect-call
    // promotion over the !prof value metadata PGOInstrumentationUse annotated.
    // Runs before the PGO inliner so promoted hot direct calls can be inlined
    // during this same Tier-2 build.
    // A no-op on modules whose profile carries no indirect-call value data.
    {
      ModulePassManager IcpMPM;
      IcpMPM.addPass(PGOIndirectCallPromotion());
      IcpMPM.run(M, MAM_);
    }
#endif
    // Run the module inliner after ICP so the guarded direct hot call can be
    // inlined during this Tier-2 compilation.
    {
      ModulePassManager InlineMPM;
      InlineMPM.addPass(ModuleInlinerWrapperPass());
      InlineMPM.run(M, MAM_);
    }
#ifdef EJIT_SRE_PGO_VALUE_PROFILE
    // Guarded scalar/loop-bound specialization over the merged side table:
    // versions the qualifying loops (guard + cloned fallback) so the following
    // optimization pipeline sees the constant bound in the hot loop.
    if (!ctx.scalarValueSites.empty()) {
      EJitScalarValueSpecPass SpecPass(ctx.scalarValueSites);
      FunctionPassManager SpecFPM;
      SpecFPM.addPass(std::move(SpecPass));
      for (Function &F : M.functions())
        if (!F.isDeclaration())
          SpecFPM.run(F, FAM_);
    }
#endif
    runOptimizationPipeline(M, ctx, ctx.tier, BoundViews);
#if defined(EJIT_SRE_PGO_BRANCH_AUDIT) && defined(EJIT_DIAG_ENABLE)
    auto FinalSites = collectPeriodConstSites(M, registry_);
    recordPeriodConstBenefit(ctx, AuditInputSites, FinalSites,
                          AuditSampledEntries);
#endif
#ifdef EJIT_ASAN
    captureAsanDrift(M, ctx, registry_);
    if (ctx.asanMode)
      emitAsanEntryChecks(M, ctx);
#endif
    EJIT_DIAG_VERBOSE("pipeline done (Tier-2) func=%s key=0x%016lx",
                      ctx.fnName.c_str(), ctx.cacheKey);
    return;
  }

  // Baseline (PGO off): the existing full specialization pipeline.
  runOptimizationPipeline(M, ctx, ctx.tier, BoundViews);
#if defined(EJIT_SRE_PGO_BRANCH_AUDIT) && defined(EJIT_DIAG_ENABLE)
  auto FinalSites = collectPeriodConstSites(M, registry_);
  recordPeriodConstBenefit(ctx, AuditInputSites, FinalSites,
                        AuditSampledEntries);
#endif
#ifdef EJIT_ASAN
  captureAsanDrift(M, ctx, registry_);
  if (ctx.asanMode)
    emitAsanEntryChecks(M, ctx);
#endif
  EJIT_DIAG_VERBOSE("pipeline done func=%s key=0x%016lx", ctx.fnName.c_str(),
                    ctx.cacheKey);
}

#if defined(EJIT_SRE_PGO_BRANCH_AUDIT) && defined(EJIT_DIAG_ENABLE)
void EJitOptimizer::recordPeriodConstBenefit(
    const SpecializationContext &ctx, ArrayRef<EJitPeriodConstLoadSite> InputSites,
    ArrayRef<EJitPeriodConstLoadSite> FinalSites, uint64_t SampledEntries) {
  const uint64_t InputPeriodConstLoads = InputSites.size();
  const uint64_t FinalPeriodConstLoads = FinalSites.size();
  uint64_t RuntimeHits = 0;
  uint64_t HitSites = 0;
  uint64_t RemovedRuntimeHits = 0;
  uint64_t RemovedHitSites = 0;
  DenseSet<uint64_t> SurvivingSiteIDs;
  SmallVector<bool, 16> UnknownFinalMatched(FinalSites.size(), false);
  for (const EJitPeriodConstLoadSite &Site : FinalSites)
    if (Site.siteId != 0)
      SurvivingSiteIDs.insert(Site.siteId);
  for (const EJitPeriodConstLoadSite &Site : InputSites) {
    RuntimeHits = saturatingAuditAdd(RuntimeHits, Site.runtimeHits);
    HitSites += Site.runtimeHits != 0;
    // A surviving clone keeps the original ID, so count a site as removed only
    // when every clone disappeared. If a transform rebuilt a load without
    // copying metadata, consume one matching field/source identity before
    // claiming removal. Completely unknown provenance is kept conservatively.
    bool Survives = Site.siteId == 0 || SurvivingSiteIDs.contains(Site.siteId);
    if (!Survives) {
      for (size_t I = 0; I < FinalSites.size(); ++I) {
        if (FinalSites[I].siteId != 0 || UnknownFinalMatched[I] ||
            !periodConstSitesCorrespond(Site, FinalSites[I]))
          continue;
        UnknownFinalMatched[I] = true;
        Survives = true;
        break;
      }
    }
    if (!Survives) {
      RemovedRuntimeHits =
          saturatingAuditAdd(RemovedRuntimeHits, Site.runtimeHits);
      RemovedHitSites += Site.runtimeHits != 0;
    }
  }

  EJitPeriodConstBenefitSample Sample;
  Sample.cacheKey = ctx.cacheKey;
  Sample.inputPeriodConstLoads = InputPeriodConstLoads;
  Sample.finalPeriodConstLoads = FinalPeriodConstLoads;
  Sample.runtimeHits = RuntimeHits;
  Sample.hitSites = HitSites;
  Sample.removedRuntimeHits = RemovedRuntimeHits;
  Sample.removedHitSites = RemovedHitSites;
  Sample.sampledEntries = SampledEntries;
  Sample.sampleCycles = ctx.periodConstSampleCycles;

  uint32_t Expected = 0;
  while (!periodConstBenefitLock_.compareExchange(Expected, 1))
    Expected = 0;
  auto &ByKey = periodConstBenefitSamples_[ctx.fnName];
  ByKey[ctx.cacheKey] = Sample;
  SmallVector<EJitPeriodConstBenefitSample, 16> Samples;
  Samples.reserve(ByKey.size());
  for (const auto &Entry : ByKey)
    Samples.push_back(Entry.second);
  periodConstBenefitLock_.storeRelease(0);

  EJitPeriodConstBenefitSummary Aggregate = summarizePeriodConstBenefits(Samples);
  const int64_t Removed = static_cast<int64_t>(InputPeriodConstLoads) -
                          static_cast<int64_t>(FinalPeriodConstLoads);
  EJIT_DIAG("period_const-audit entry=%s key=0x%016llx tier=%u versions=%llu "
            "period_const=%llu/na/%llu removed=%lld direct=na pipeline=na "
            "runtime_hits=%llu hit_sites=%llu removed_runtime_hits=%llu "
            "removed_hit_sites=%llu sampled_entries=%llu sample_cycles=%llu "
            "avg_removed=%lld "
            "weighted_permille=%lld min=%lld max=%lld",
            ctx.fnName.c_str(), static_cast<unsigned long long>(ctx.cacheKey),
            static_cast<unsigned>(ctx.tier),
            static_cast<unsigned long long>(Aggregate.versions),
            static_cast<unsigned long long>(InputPeriodConstLoads),
            static_cast<unsigned long long>(FinalPeriodConstLoads),
            static_cast<long long>(Removed),
            static_cast<unsigned long long>(RuntimeHits),
            static_cast<unsigned long long>(HitSites),
            static_cast<unsigned long long>(RemovedRuntimeHits),
            static_cast<unsigned long long>(RemovedHitSites),
            static_cast<unsigned long long>(SampledEntries),
            static_cast<unsigned long long>(ctx.periodConstSampleCycles),
            static_cast<long long>(Aggregate.averageRemoved),
            static_cast<long long>(Aggregate.weightedRemovedPermille),
            static_cast<long long>(Aggregate.minimumRemoved),
            static_cast<long long>(Aggregate.maximumRemoved));

  for (const EJitPeriodConstLoadSite &Site : InputSites) {
    if (Site.hasFieldOffset)
      EJIT_DIAG_DEBUG(
          "period_const-site entry=%s fn=%s gv=%s offset=%llu hits=%llu "
          "src=%s:%u:%u",
          ctx.fnName.c_str(), Site.functionName.c_str(),
          Site.globalName.empty() ? "<unknown>" : Site.globalName.c_str(),
          static_cast<unsigned long long>(Site.fieldOffset),
          static_cast<unsigned long long>(Site.runtimeHits),
          Site.sourceFile.empty() ? "<unknown>" : Site.sourceFile.c_str(),
          Site.sourceLine, Site.sourceColumn);
    else
      EJIT_DIAG_DEBUG(
          "period_const-site entry=%s fn=%s gv=%s offset=unknown hits=%llu "
          "src=%s:%u:%u",
          ctx.fnName.c_str(), Site.functionName.c_str(),
          Site.globalName.empty() ? "<unknown>" : Site.globalName.c_str(),
          static_cast<unsigned long long>(Site.runtimeHits),
          Site.sourceFile.empty() ? "<unknown>" : Site.sourceFile.c_str(),
          Site.sourceLine, Site.sourceColumn);
  }
}
#endif

bool EJitOptimizer::printPeriodConstRanking() const {
#if defined(EJIT_SRE_PGO_BRANCH_AUDIT) && defined(EJIT_DIAG_ENABLE)
  struct RankingRow {
    std::string entry;
    EJitPeriodConstBenefitSummary summary;
  };
  SmallVector<RankingRow, 32> Rows;

  uint32_t Expected = 0;
  while (!periodConstBenefitLock_.compareExchange(Expected, 1))
    Expected = 0;
  Rows.reserve(periodConstBenefitSamples_.size());
  for (const auto &Entry : periodConstBenefitSamples_) {
    SmallVector<EJitPeriodConstBenefitSample, 16> Samples;
    Samples.reserve(Entry.second.size());
    for (const auto &Version : Entry.second)
      Samples.push_back(Version.second);
    Rows.push_back({Entry.first().str(), summarizePeriodConstBenefits(Samples)});
  }
  periodConstBenefitLock_.storeRelease(0);

  if (Rows.empty()) {
    EJIT_DIAG_RAW("period_const-ranking: no completed samples");
    return false;
  }
  llvm::sort(Rows, [](const RankingRow &L, const RankingRow &R) {
    if (L.summary.benefitPerMillionCyclesMilli !=
        R.summary.benefitPerMillionCyclesMilli)
      return L.summary.benefitPerMillionCyclesMilli >
             R.summary.benefitPerMillionCyclesMilli;
    if (L.summary.removedHitsPerEntryPermille !=
        R.summary.removedHitsPerEntryPermille)
      return L.summary.removedHitsPerEntryPermille >
             R.summary.removedHitsPerEntryPermille;
    if (L.summary.averageActiveSitesPermille !=
        R.summary.averageActiveSitesPermille)
      return L.summary.averageActiveSitesPermille >
             R.summary.averageActiveSitesPermille;
    if (L.summary.runtimeHits != R.summary.runtimeHits)
      return L.summary.runtimeHits > R.summary.runtimeHits;
    if (L.summary.averageRemoved != R.summary.averageRemoved)
      return L.summary.averageRemoved > R.summary.averageRemoved;
    return L.entry < R.entry;
  });

  EJIT_DIAG_RAW("period_const-ranking entries=%u sort=benefit_per_mcycle_desc",
                static_cast<unsigned>(Rows.size()));
  for (size_t I = 0; I < Rows.size(); ++I) {
    const RankingRow &Row = Rows[I];
    const uint64_t AvgActiveSites =
        Row.summary.averageActiveSitesPermille;
    const uint64_t RemovedPerEntry =
        Row.summary.removedHitsPerEntryPermille;
    const uint64_t Benefit = Row.summary.benefitPerMillionCyclesMilli;
    EJIT_DIAG_RAW(
        "rank=%u entry=%s versions=%llu benefit_per_mcycle=%llu.%03llu "
        "removed_per_entry=%llu.%03llu removed_runtime_hits=%llu "
        "sampled_entries=%llu sample_cycles=%llu avg_active_sites=%llu.%03llu "
        "hit_sites=%llu runtime_hits=%llu avg_removed=%lld "
        "total_removed=%lld min=%lld max=%lld",
        static_cast<unsigned>(I + 1), Row.entry.c_str(),
        static_cast<unsigned long long>(Row.summary.versions),
        static_cast<unsigned long long>(Benefit / 1000),
        static_cast<unsigned long long>(Benefit % 1000),
        static_cast<unsigned long long>(RemovedPerEntry / 1000),
        static_cast<unsigned long long>(RemovedPerEntry % 1000),
        static_cast<unsigned long long>(Row.summary.removedRuntimeHits),
        static_cast<unsigned long long>(Row.summary.sampledEntries),
        static_cast<unsigned long long>(Row.summary.sampleCycles),
        static_cast<unsigned long long>(AvgActiveSites / 1000),
        static_cast<unsigned long long>(AvgActiveSites % 1000),
        static_cast<unsigned long long>(Row.summary.hitSites),
        static_cast<unsigned long long>(Row.summary.runtimeHits),
        static_cast<long long>(Row.summary.averageRemoved),
        static_cast<long long>(Row.summary.totalRemoved),
        static_cast<long long>(Row.summary.minimumRemoved),
        static_cast<long long>(Row.summary.maximumRemoved));
    ejitDiagPrintThrottle();
  }
  return true;
#else
  EJIT_DIAG_RAW("period_const-ranking: branch audit not enabled in this build");
  return false;
#endif
}

void EJitOptimizer::runLightOptPipeline(Module &M) {
  FunctionPassManager FPM;
  FPM.addPass(InstCombinePass());
  FPM.addPass(SimplifyCFGPass());
  for (Function &F : M.functions())
    if (!F.isDeclaration())
      FPM.run(F, FAM_);
}

void EJitOptimizer::captureCounterGlobals(Module &M) {
  lastCounterNames_.clear();
  for (GlobalVariable &GV : M.globals()) {
    StringRef Name = GV.getName();
    bool IsProfc = Name.starts_with("__profc_");
    bool IsProfd = Name.starts_with("__profd_");
    if (!IsProfc && !IsProfd)
      continue;
    // Default InternalLinkage is invisible to ORC J->lookup (P0-3): force
    // External so the compile driver can resolve counter addresses by name.
    if (GV.hasLocalLinkage())
      GV.setLinkage(GlobalValue::ExternalLinkage);
    if (IsProfc)
      // PGOFuncName = name with the "__profc_" prefix stripped.
      lastCounterNames_.emplace_back(Name.drop_front(strlen("__profc_")).str());
  }

#ifdef EJIT_SRE_PGO_VALUE_PROFILE
  // Value-profile capture (EJIT_VALUE_PROFILE.md §5.1): every function of the
  // module with its IR-PGO-name MD5 - the SAME hash the Tier-2 module symtab
  // (InstrProfSymtab::create) keys targets by, so IndirectCallPromotion can
  // resolve the merged profile values. Declarations are captured too: they
  // are potential external call targets the driver may resolve through the
  // registered user symbols.
  //
  // Also re-export every defined function: phase 1 internalized them (for
  // IPSCCP), but the ORC claims made at addIRModule came from the module as
  // loaded - where the Instrumented tier had already exported them
  // (EJitOrcEngine::loadBitcodeModule) - and a claimed symbol that the
  // emitted object defines only as a LOCAL would link as a null absolute.
  // Re-externalizing here (after the pipeline, nothing optimizes afterwards)
  // makes the emitted symbol GLOBAL again so the driver's ORC lookup of
  // internal targets resolves their real addresses.
  for (Function &F : M.functions()) {
    if (F.isIntrinsic() || !F.hasName() || F.getName().empty())
      continue;
    EJitVpFunctionInfo Info;
    Info.name = F.getName().str();
    Info.pgoHash = IndexedInstrProf::ComputeHash(getIRPGOFuncName(F));
    auto it = scalarSiteCountsByFunc_.find(Info.name);
    if (it != scalarSiteCountsByFunc_.end())
      Info.numScalarSites = it->second;
    lastVpFunctions_.push_back(std::move(Info));
    if (!F.isDeclaration() && F.hasLocalLinkage()) {
      // The IR verifier requires default visibility with external linkage;
      // phase 1 already set default visibility when internalizing.
      F.setVisibility(GlobalValue::DefaultVisibility);
      F.setLinkage(GlobalValue::ExternalLinkage);
    }
  }
#endif
}

/// The pointee alignment CodeGen recorded for bound-pointer parameter
/// \p ArgIndex, or nullopt when the entry predates the operand.
static MaybeAlign boundPointeeAlign(const Function &F, unsigned ArgIndex) {
  MDNode *MD = F.getMetadata(MD_EJIT_METADATA);
  if (!MD)
    return std::nullopt;
  for (const MDOperand &Op : MD->operands()) {
    auto *Sub = dyn_cast<MDNode>(Op.get());
    // {tag, period, i32 argIndex, i64 size, i64 align, <field nodes...>}
    if (!Sub || Sub->getNumOperands() < 5)
      continue;
    auto *Tag = dyn_cast<MDString>(Sub->getOperand(0));
    if (!Tag || Tag->getString() != TAG_EJIT_BOUND_PTR)
      continue;
    auto *Idx = mdconst::dyn_extract<ConstantInt>(Sub->getOperand(2));
    if (!Idx || Idx->getZExtValue() != ArgIndex)
      continue;
    auto *Al = mdconst::dyn_extract<ConstantInt>(Sub->getOperand(4));
    if (!Al)
      return std::nullopt;
    const uint64_t A = Al->getZExtValue();
    // Reject rather than trust: Attribute::getWithAlignment asserts above
    // Value::MaximumAlignment, so malformed or hand-written bitcode could
    // otherwise abort the JIT (or build an invalid attribute with NDEBUG).
    if (A == 0 || !isPowerOf2_64(A) || A > Value::MaximumAlignment)
      return std::nullopt;
    return MaybeAlign(Align(A));
  }
  return std::nullopt;
}

/// Give the entry's ejit_bound_ptr parameters the facts their contract already
/// guarantees, so the alias analysis and the simplification pipeline can use
/// them.
///
///   nonnull, dereferenceable(size) -- the parameter is a pointer to a
///       complete object and the worker read `size` bytes through it while
///       compiling. The pointer may not change while the dimension is active,
///       so this holds for every call reaching the specialization.
///   align(alignof(T)) -- from the pointee TYPE, recorded by CodeGen in the
///       ejit_bound_ptr metadata node. Never from the observed address, which
///       the contract does not fix.
///
/// noalias is not attached: nothing makes two bound pointers disjoint.
///
/// These facts sharpen what a contract violation costs. Passing a different
/// pointer while the dimension is active already produced stale values; it can
/// now also produce miscompiled code.
void EJitOptimizer::applyBoundPointerFacts(Module &M,
                                           const SpecializationContext &ctx) {
  if (ctx.boundPointers.empty())
    return;
  Function *Root = M.getFunction(ctx.fnName);
  if (!Root)
    return;

  LLVMContext &Ctx = M.getContext();
  [[maybe_unused]] unsigned Applied = 0;
  for (const EJitBoundPointerView &View : ctx.boundPointers) {
    // A view without a live pointer or size promises nothing.
    if (!View.rawPtr || View.size == 0)
      continue;
    if (View.argIndex >= Root->arg_size())
      continue;
    Argument *Arg = Root->getArg(View.argIndex);
    if (!Arg->getType()->isPointerTy())
      continue;
    // Merge, never overwrite: addAttr REPLACES an integer attribute, so a
    // parameter already carrying a stronger fact -- align_value(64) from the
    // source, or a wider dereferenceable -- would be weakened by the
    // ABI-derived one. Keep whichever is stronger.
    Arg->addAttr(Attribute::NonNull);
    if (View.size > Arg->getDereferenceableBytes())
      Arg->addAttr(Attribute::getWithDereferenceableBytes(Ctx, View.size));
    // Both halves matter: speculating a load needs
    // isDereferenceableAndAlignedPointer, and size alone leaves it false.
    if (MaybeAlign A = boundPointeeAlign(*Root, View.argIndex)) {
      MaybeAlign Cur = Arg->getParamAlign();
      if (!Cur || *A > *Cur)
        Arg->addAttr(Attribute::getWithAlignment(Ctx, *A));
    }
    ++Applied;
  }
  EJIT_DIAG_VERBOSE("bound-ptr facts func=%s applied=%u of %zu",
                    ctx.fnName.c_str(), Applied, ctx.boundPointers.size());
}

void EJitOptimizer::preReplacePeriodIndices(Module &M,
                                            const SpecializationContext &ctx) {
  if (preserveDimensions_)
    return;
  LLVM_DEBUG(dbgs() << "ejit-optimizer: preReplacePeriodIndices, "
                    << ctx.dimensions.size() << " dim(s)\n");
  for (Function &F : M.functions()) {
    MDNode *MD = F.getMetadata(MD_EJIT_METADATA);
    if (!MD)
      continue;

    for (const MDOperand &Op : MD->operands()) {
      auto *Sub = dyn_cast<MDNode>(Op.get());
      if (!Sub || Sub->getNumOperands() < 3)
        continue;

      auto *Tag = dyn_cast<MDString>(Sub->getOperand(0));
      // Only TAG_EJIT_DIM. TAG_EJIT_FREE_DIM has the same node shape
      // and must NEVER be added here: a free dim's parameter is not part of the
      // specialization identity, so one clone serves every value of it, and
      // replacing the argument with the witness would redirect the STORES that
      // share its address to a single element. PASS6 consumes the tag instead,
      // where the assumed value reaches a load's offset and nothing else.
      if (!Tag || Tag->getString() != TAG_EJIT_DIM)
        continue;

      auto *PN = dyn_cast<MDString>(Sub->getOperand(1));
      auto *IdxC = mdconst::dyn_extract<ConstantInt>(Sub->getOperand(2));
      if (!PN || !IdxC)
        continue;

      unsigned argIdx = static_cast<unsigned>(IdxC->getZExtValue());
      if (argIdx >= F.arg_size())
        continue;

      for (auto &dim : ctx.dimensions) {
        if (dim.periodName == PN->getString()) {
          Argument *arg = F.getArg(argIdx);
          arg->replaceAllUsesWith(
              ConstantInt::get(arg->getType(), dim.cellIdx));
          break;
        }
      }
    }
  }
}

void EJitOptimizer::runInstCombine(Module &M) {
  FunctionPassManager FPM;
  FPM.addPass(InstCombinePass());

  for (Function &F : M.functions())
    if (!F.isDeclaration())
      FPM.run(F, FAM_);
}

void EJitOptimizer::runInterproceduralPropagation(Module &M) {
  // IPSCCP only reasons about a function's arguments when it can enumerate
  // every call site: local linkage and no address-taken uses. The
  // specialization module is self-contained — the JIT looks up only the
  // ejit_entry symbols; every other definition is called module-internally and
  // external references resolve to AOT symbols — so all non-entry definitions
  // can be internalized. (Address-taken callees are internalized too; IPSCCP
  // itself skips their arguments, and their symbols are still resolved
  // module-internally.)
  for (Function &F : M.functions()) {
    if (F.isDeclaration() || F.hasLocalLinkage())
      continue;
    if (hasMDStringEntry(F.getMetadata(MD_EJIT_METADATA), TAG_EJIT_ENTRY))
      continue;
    // The IR verifier requires default visibility with local linkage.
    F.setVisibility(GlobalValue::DefaultVisibility);
    F.setLinkage(GlobalValue::InternalLinkage);
  }

  ModulePassManager MPM;
  MPM.addPass(IPSCCPPass());
  MPM.run(M, MAM_);
}

void EJitOptimizer::runStructFieldPass(
    Module &M, const SpecializationContext &ctx,
    ArrayRef<EJitBoundPointerView> BoundPointers) {
  SmallVector<EJitLocalWitnessPeriod, 4> LocalPeriods;
  for (const auto &Dim : ctx.dimensions)
    LocalPeriods.push_back({Dim.periodName, Dim.cellIdx});
  auto Run = [&](auto &Pass) {
    Pass.valueCapture = ctx.foldSnapshot.get();
    if (ctx.candidateCapture)
      Pass.frozenCapture = &ctx.candidateCapture->frozen;
    Pass.initFromModule(M);
    for (Function &F : M.functions())
      if (!F.isDeclaration()) {
        // This pass is invoked directly rather than through a pass manager.
        // Honor its invalidation result: in particular LastRunTrackingAnalysis
        // must not tell the next InstCombine that no IR changed since its run.
        PreservedAnalyses PA = Pass.run(F, FAM_);
        FAM_.invalidate(F, PA);
      }
  };
  if (preserveDimensions_) {
    EJitPreservedFieldPass Pass(registry_, BoundPointers, ctx.fnName, LocalPeriods);
    Pass.setPreservedDimensions(ctx);
    Run(Pass);
    clearAnalyses();
  } else {
    EJitStructFieldPass Pass(registry_, BoundPointers, ctx.fnName, LocalPeriods);
#ifdef EJIT_ASAN
    Pass.setAsanCapture(ctx.asanCapture);
    Pass.setAsanNoFoldLoads(ctx.asanMode);
#endif
    Run(Pass);
  }
}

FunctionPassManager &
EJitOptimizer::simplifyFPMForLevel(ejit::OptimizationLevel level) {
  switch (level) {
  case ejit::OptimizationLevel::L1:
    return simplifyO1_;
  case ejit::OptimizationLevel::L3:
    return simplifyO3_;
  case ejit::OptimizationLevel::L2:
  default:
    return simplifyO2_;
  }
}

void EJitOptimizer::runOptimizationPipeline(
    Module &M, const SpecializationContext &ctx, CompileTier tier,
    ArrayRef<EJitBoundPointerView> BoundViews) {
  const auto level = ctx.optLevel;
  EJIT_DIAG_DEBUG("pipeline stage5: optimization pipeline module=%s opt=%d",
                  M.getName().str().c_str(), static_cast<int>(level));

  // Phase 2: lower llvm.expect (not in buildFunctionSimplificationPipeline).
  // Phase 3: the real LLVM -Ox function-simplification pipeline, selected by
  // level (L1->O1, L2->O2, L3->O3). It folds the substituted constants, DCEs
  // the dead branches, and unrolls loops whose bounds became constant; this is
  // the bulk of the post-specialization optimization.
  FunctionPassManager &simplifyFPM = simplifyFPMForLevel(level);
  for (Function &F : M.functions())
    if (!F.isDeclaration()) {
      lowerExpectFPM_.run(F, FAM_);
      simplifyFPM.run(F, FAM_);
      if (tier == CompileTier::PGOUse)
        pgoUseFPM_.run(F, FAM_);
    }

  // Phase 4: unrolling exposed new constant-index array accesses
  // (g_arr[k].field -> g_arr[0].field, g_arr[1].field, ...). Substitute them,
  // then fold/propagate/simplify the freshly-constant values.
  runStructFieldPass(M, ctx, BoundViews);
  for (Function &F : M.functions())
    if (!F.isDeclaration()) {
      cleanupFPM_.run(F, FAM_);
      if (level != ejit::OptimizationLevel::L1 &&
          M.getTargetTriple().isAArch64())
        vectorFPM_.run(F, FAM_);
    }
  if (preserveDimensions_) {
    SmallVector<EJitLocalWitnessPeriod, 4> LocalPeriods;
    for (const auto &Dim : ctx.dimensions)
      LocalPeriods.push_back({Dim.periodName, Dim.cellIdx});
    EJitPreservedFieldPass FinalRoots(registry_, BoundViews, ctx.fnName,
                                      LocalPeriods);
    FinalRoots.setPreservedDimensions(ctx);
    FinalRoots.valueCapture = ctx.foldSnapshot.get();
    if (ctx.candidateCapture)
      FinalRoots.frozenCapture = &ctx.candidateCapture->frozen;
    FinalRoots.initFromModule(M);
    // No EJIT field folding after this point: an absolute root must not let a
    // rejected field borrow another registration's authorization.
    if (FinalRoots.materializeStablePointerRoots(M)) {
      clearAnalyses();
      for (Function &F : M)
        if (!F.isDeclaration())
          cleanupFPM_.run(F, FAM_);
    }
  }
  // Field folding can make a retained accessor's result unused. Let LLVM
  // prove its effects before deleting the call; noinline is not a reason to
  // execute a pure, unused call, and impure/non-returning calls must survive.
  if (llvm::any_of(M, [](const Function &F) {
        return !F.isDeclaration() && F.hasLocalLinkage() && !F.use_empty();
      })) {
    clearAnalyses();
    ModulePassManager Attributes;
    Attributes.addPass(createModuleToPostOrderCGSCCPassAdaptor(
        PostOrderFunctionAttrsPass()));
    Attributes.run(M, MAM_);
    for (Function &F : M)
      if (!F.isDeclaration())
        cleanupFPM_.run(F, FAM_);
  }
}
