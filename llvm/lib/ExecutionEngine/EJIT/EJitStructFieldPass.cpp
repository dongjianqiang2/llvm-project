//===-- EJitStructFieldPass.cpp - JIT Constant Substitution ---------------===//

#include "llvm/ExecutionEngine/EJIT/EJitStructFieldPass.h"
#include "EJitFieldFoldUtils.h"
#include "llvm/ExecutionEngine/EJIT/EJitDiag.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/Debug.h"
#include <cassert>

using namespace llvm;
using namespace llvm::ejit;
using namespace llvm::ejit::fieldfold;

#define DEBUG_TYPE "ejit-struct-field"

PreservedAnalyses
EJitStructFieldPass::run(Function &F, FunctionAnalysisManager &AM) {
  Module *M = F.getParent();
  if (!M) {
    EJIT_DIAG_VERBOSE("struct-field run SKIP func=%s: no parent module",
                      F.getName().str().c_str());
    return PreservedAnalyses::all();
  }

  assert(mapsBuilt_ && "EJitStructFieldPass::initFromModule() must be "
                       "called before run()");

  const DataLayout &DL = M->getDataLayout();

  // 1. Use cached module-level metadata maps (built once per module by
  //    initFromModule(), reused across all function runs).

  // 2. Give legacy and strict paths their existing first attempt.
  struct Replacement { LoadInst *LI; Constant *ConstVal; };
  SmallVector<Replacement, 8> Roots;
  SmallVector<LoadInst *, 16> PendingFields;
  SmallVector<Replacement, 16> replacements;
#ifdef EJIT_DIAG_ENABLE
  size_t totalLoads = 0, periodConstLoads = 0;
  // Only the ejit_entry function (or any function that actually has period_const
  // activity / replacements) is worth a per-function diagnostic block. Silent
  // for the common case of an auxiliary callee with no period_const loads, which
  // is the dominant source of struct-field log noise on a specialization
  // module that contains many non-entry callees.
  bool isEjitEntry =
      hasMDStringEntry(F.getMetadata(MD_EJIT_METADATA), TAG_EJIT_ENTRY);
#endif

  for (BasicBlock &BB : F) {
    for (Instruction &I : BB) {
      auto *LI = dyn_cast<LoadInst>(&I);
      if (!LI)
        continue;
#ifdef EJIT_DIAG_ENABLE
      ++totalLoads;
#endif

      // A pointer-form period global is itself the root needed to reach nested
      // may_const fields. It has no may_const marker of its own, but replacing
      // it here exposes a concrete address to IPSCCP and later StructFieldPass
      // rounds, including when the field access lives in a non-inlined helper.
      if (Constant *C = tryReplacePeriodPointerBase(
              LI, gvPeriodMap_, registry_, DL)) {
        Roots.push_back({LI, C});
        continue;
      }

      bool BoundPeriodConst = false;
      for (const BoundPointerState &State : boundStates_)
        BoundPeriodConst |=
            isBoundPeriodConstLoad(LI, State.boundArguments, State.periodConstFields,
                                DL, freeDimAssumptions_);
      if (!BoundPeriodConst &&
          !isPeriodConstLoad(LI, periodConstFieldMap_, DL, freeDimAssumptions_))
        continue;
#ifdef EJIT_DIAG_ENABLE
      ++periodConstLoads;
#endif

      Value *PtrOp = LI->getPointerOperand();

      // Try each access pattern in order.
      Constant *C = tryReplacePeriodAbsoluteAddress(
          LI, F, gvPeriodMap_, periodConstFieldMap_, registry_, DL,
          freeDimAssumptions_);

      // Pattern 0: an ejit_bound_ptr parameter. Only the marked load is read
      // from the shared object; the pointer argument and all dynamic fields
      // remain live inputs to the specialization.
      if (!C) {
        for (const BoundPointerState &State : boundStates_) {
          C = tryReplaceBoundPointer(LI, State.view.rawPtr, State.view.size,
                                     State.boundArguments, DL,
                                     freeDimAssumptions_);
          if (C)
            break;
        }
      }

      // Pattern 1: direct GlobalVariable load (scalar static variable).
      if (!C) {
        if (auto *GV = dyn_cast<GlobalVariable>(PtrOp->stripPointerCasts()))
          C = tryReplaceDirectGV(LI, GV, gvPeriodMap_, registry_, DL);
      }

      // Pattern 2: GEP-based access (array or struct field).
      if (!C)
        C = tryReplaceDirectGEP(LI, PtrOp, gvPeriodMap_, periodConstFieldMap_,
                                registry_, DL, freeDimAssumptions_,
                                F.getName() == boundRootFunction_
                                    ? &localWitnessPeriods_
                                    : nullptr);

      // Pattern 3: indirect pointer access (pointer-type period variable,
      // then any number of period_const pointer fields).
      if (!C)
        C = tryReplaceIndirect(LI, PtrOp, gvPeriodMap_, registry_, DL);

      if (C)
        replacements.push_back({LI, C});
      else
        PendingFields.push_back(LI);
    }
  }

  // 3. Retry unresolved fields after materializing roots, before InstCombine
  // can absorb a nonzero cell offset and lose the registration anchor. Do not
  // preempt legacy constant-index matches or change any live slot address.
  for (auto &R : Roots) {
    recordValueReplacement(R.LI, R.ConstVal, false, DL);
    R.LI->replaceAllUsesWith(R.ConstVal);
  }
  for (LoadInst *LI : PendingFields) {
    Constant *C = Roots.empty() ? nullptr
                                : tryReplacePeriodAbsoluteAddress(
                                      LI, F, gvPeriodMap_, periodConstFieldMap_,
                                      registry_, DL, freeDimAssumptions_);
    if (!C)
      C = tryReplacePhiWitness(
          LI, gvPeriodMap_, periodConstFieldMap_, registry_, DL,
          freeDimAssumptions_,
          F.getName() == boundRootFunction_ ? &localWitnessPeriods_ : nullptr);
    if (C)
      replacements.push_back({LI, C});
#ifdef EJIT_DIAG_ENABLE
    else
      logReplaceFailure(LI, gvPeriodMap_, registry_, DL, freeDimAssumptions_);
#endif
  }
  for (auto &R : Roots)
    R.LI->eraseFromParent();

  // 4. Apply field replacements.
  bool changed = !Roots.empty();
  for (auto &R : replacements) {
    recordValueReplacement(R.LI, R.ConstVal, false, DL);
    recordFrozenReplacement(R.LI, R.ConstVal, false, DL);
    R.LI->replaceAllUsesWith(R.ConstVal);
    R.LI->eraseFromParent();
    changed = true;
  }

#ifdef EJIT_DIAG_ENABLE
  // Gate the per-function block: emit for the ejit_entry function (always
  // interesting — it is the specialization target) or for any function where a
  // period_const load was seen or a replacement actually happened. Auxiliary
  // callees with no period_const activity stay silent, eliminating the bulk of
  // the struct-field log volume while preserving locatability for the
  // functions that matter. Raise the log level to VERBOSE to see this detail.
  if (isEjitEntry || periodConstLoads > 0 || changed) {
    EJIT_DIAG_VERBOSE("struct-field run func=%s entry=%d replaced=%zu",
                      F.getName().str().c_str(), isEjitEntry ? 1 : 0,
                      Roots.size() + replacements.size());
    EJIT_DIAG_VERBOSE("  loads total=%zu period_const=%zu replaced=%zu",
                      totalLoads, periodConstLoads,
                      Roots.size() + replacements.size());

  }
#endif
  LLVM_DEBUG(if (changed) dbgs() << "ejit-struct-field: replaced "
                                 << Roots.size() + replacements.size()
                                 << " load(s) in " << F.getName() << "\n");
  return changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}
