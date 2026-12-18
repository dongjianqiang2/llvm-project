// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "llvm/ExecutionEngine/EJIT/EJitFieldFoldSupport.h"
#ifdef EJIT_ASAN
#include "EJitAsan.h"
#include "llvm/ExecutionEngine/EJIT/EJitStructFieldPass.h"
#endif
#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/CFG.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/ExecutionEngine/EJIT/EJitDiag.h"
#include "llvm/ExecutionEngine/EJIT/EJitFoldSnapshot.h"
#include "llvm/ExecutionEngine/EJIT/EJitOrcEngine.h"
#include "llvm/ExecutionEngine/EJIT/EJitPreservedScalar.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"
#include "llvm/IR/PatternMatch.h"
#include "llvm/Support/Casting.h"
#include "llvm/Support/Debug.h"
#include "llvm/Transforms/EmbeddedJIT/EJitFreeDim.h"
#include "llvm/Transforms/Utils/Local.h"
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <limits>

using namespace llvm;
using namespace llvm::ejit;
using namespace llvm::PatternMatch;

#define DEBUG_TYPE "ejit-struct-field"

#include "EJitFieldFoldUtils.h"

using namespace llvm::ejit::fieldfold;

namespace llvm::ejit::fieldfold {

bool isStaticPeriodRoot(const GlobalVariable &GV, const GVPeriodInfo &Info) {
  // The frontend encodes pointer roots as indexed with unknown extent (zero),
  // including static roots. This authorizes element zero, not a static array.
  return Info.periodName == kEJitStaticPeriod &&
         (!Info.isArray ||
          (GV.getValueType()->isPointerTy() && Info.arraySize == 0));
}

//===----------------------------------------------------------------------===//
// IR analysis helpers
//===----------------------------------------------------------------------===//

/// Walk pointer casts and GEP chains up to the root GlobalVariable.
static const GlobalVariable *findRootGV(const Value *V) {
  V = V->stripPointerCasts();
  if (auto *GV = dyn_cast<GlobalVariable>(V))
    return GV;
  if (auto *GEP = dyn_cast<GEPOperator>(V))
    return findRootGV(GEP->getPointerOperand());
  return nullptr;
}

static const Argument *findRootArgument(const Value *V) {
  V = V->stripPointerCasts();
  if (auto *Arg = dyn_cast<Argument>(V))
    return Arg;
  if (auto *GEP = dyn_cast<GEPOperator>(V))
    return findRootArgument(GEP->getPointerOperand());
  return nullptr;
}

static bool functionBindsArgument(const Function &F, unsigned ArgIndex) {
  MDNode *MD = F.getMetadata(MD_EJIT_METADATA);
  if (!MD)
    return false;
  for (const MDOperand &Op : MD->operands()) {
    auto *Sub = dyn_cast<MDNode>(Op.get());
    if (!Sub || Sub->getNumOperands() < 3)
      continue;
    auto *Tag = dyn_cast<MDString>(Sub->getOperand(0));
    auto *Idx = mdconst::dyn_extract<ConstantInt>(Sub->getOperand(2));
    if (Tag && Tag->getString() == TAG_EJIT_BOUND_PTR && Idx &&
        Idx->getZExtValue() == ArgIndex)
      return true;
  }
  return false;
}

MDNode *getBoundArgumentMetadata(const Function &F, unsigned ArgIndex) {
  MDNode *MD = F.getMetadata(MD_EJIT_METADATA);
  if (!MD)
    return nullptr;
  for (const MDOperand &Op : MD->operands()) {
    auto *Sub = dyn_cast<MDNode>(Op.get());
    if (!Sub || Sub->getNumOperands() < 4)
      continue;
    auto *Tag = dyn_cast<MDString>(Sub->getOperand(0));
    auto *Idx = mdconst::dyn_extract<ConstantInt>(Sub->getOperand(2));
    if (Tag && Tag->getString() == TAG_EJIT_BOUND_PTR && Idx &&
        Idx->getZExtValue() == ArgIndex)
      return Sub;
  }
  return nullptr;
}

static bool hasMatchingBoundArgumentContract(
    const Function &F, unsigned ArgIndex, StringRef PeriodName,
    uint64_t BaseOffset, uint64_t RootSize,
    ArrayRef<std::pair<uint64_t, uint64_t>> RootFields) {
  MDNode *MD = getBoundArgumentMetadata(F, ArgIndex);
  if (!MD)
    return false;

  auto *Period = dyn_cast<MDString>(MD->getOperand(1));
  auto *Size = mdconst::dyn_extract<ConstantInt>(MD->getOperand(3));
  if (!Period || Period->getString() != PeriodName || !Size)
    return false;
  const uint64_t BoundSize = Size->getZExtValue();
  if (!BoundSize || BaseOffset > RootSize || BoundSize > RootSize - BaseOffset)
    return false;

  SmallVector<std::pair<uint64_t, uint64_t>, 4> DeclaredFields;
  for (unsigned I = 4; I < MD->getNumOperands(); ++I) {
    // Only MDNode operands are field descriptors; fixed scalars may follow
    // Size (the pointee alignment does). Skipping non-nodes keeps this loop
    // position-independent, so adding another scalar cannot silently
    // invalidate every bound pointer. A malformed NODE is still rejected.
    auto *Field = dyn_cast<MDNode>(MD->getOperand(I));
    if (!Field)
      continue;
    if (Field->getNumOperands() != 2)
      return false;
    auto *Offset = mdconst::dyn_extract<ConstantInt>(Field->getOperand(0));
    auto *FieldSize = mdconst::dyn_extract<ConstantInt>(Field->getOperand(1));
    if (!Offset || !FieldSize || !FieldSize->getZExtValue() ||
        Offset->getZExtValue() > BoundSize ||
        FieldSize->getZExtValue() > BoundSize - Offset->getZExtValue())
      return false;
    DeclaredFields.emplace_back(Offset->getZExtValue(),
                                FieldSize->getZExtValue());
  }

  SmallVector<std::pair<uint64_t, uint64_t>, 4> ExpectedFields;
  for (const auto &[Offset, FieldSize] : RootFields) {
    if (Offset < BaseOffset)
      continue;
    const uint64_t Relative = Offset - BaseOffset;
    if (Relative > BoundSize || FieldSize > BoundSize - Relative)
      continue;
    ExpectedFields.emplace_back(Relative, FieldSize);
  }
  llvm::sort(DeclaredFields);
  llvm::sort(ExpectedFields);
  return DeclaredFields == ExpectedFields;
}

static std::optional<uint64_t>
accumulateArgumentOffset(const DataLayout &DL, const Value *PtrOp,
                         const Argument *Root,
                         const EJitFreeDimAssumptions &Assumed);

static bool usesLocalFreeDim(const Value *V,
                             const EJitFreeDimAssumptions &Assumed) {
  return usesEJitLocalFreeDim(V, Assumed.hasLocalMarkers);
}

/// Depth cap for evalWithAssumed. An index expression that needs more than this
/// is not one this pass should be reasoning about.
static constexpr unsigned kMaxAssumedEvalDepth = 16;

const Value *getSelectedWitnessInput(const Value *V,
                                    const EJitFreeDimAssumptions &Assumed) {
  if (const auto *PN = dyn_cast<PHINode>(V)) {
    auto It = Assumed.phiInputs.find(PN);
    return It == Assumed.phiInputs.end() ? nullptr : It->second;
  }
  if (const auto *SI = dyn_cast<SelectInst>(V)) {
    auto It = Assumed.selectInputs.find(SI);
    return It == Assumed.selectInputs.end() ? nullptr : It->second;
  }
  return nullptr;
}

/// Constant-fold an integer expression, taking the value of any argument in
/// \p Assumed from that map. Returns std::nullopt when the expression reaches
/// anything else — a load, a call, an unmapped argument, an unhandled opcode —
/// or when folding would produce poison.
///
/// This is what lets an ejit_free_dim parameter unblock an address: after
/// IPSCCP folds the period index, `unitIdx * 5 + slotNo % 5` is
/// `add(15, urem(%slotNo, 5))`, which no constant test accepts but which folds
/// to 15 once %slotNo is assumed 0.
///
/// Deliberately an evaluation and not a rewrite of the expression: the caller
/// wants a byte offset to read process memory at, and the IR must be left
/// exactly as it was so the stores through the same address stay correct.
std::optional<APInt>
evalWithAssumed(const Value *V, const EJitFreeDimAssumptions &Assumed,
                unsigned Depth) {
  if (Depth > kMaxAssumedEvalDepth || !V->getType()->isIntegerTy())
    return std::nullopt;

  if (const auto *CI = dyn_cast<ConstantInt>(V))
    return CI->getValue();

  // Stop at the declaration's value boundary. Never evaluate the initializer
  // or transfer witness authorization to its input SSA value.
  if (isEJitLocalFreeDim(V)) {
    auto It = Assumed.values.find(V);
    if (It != Assumed.values.end())
      return APInt(V->getType()->getIntegerBitWidth(), It->second);
  }

  if (const auto *PN = dyn_cast<PHINode>(V)) {
    auto It = Assumed.phiInputs.find(PN);
    if (It == Assumed.phiInputs.end())
      return std::nullopt;
    return evalWithAssumed(It->second, Assumed, Depth + 1);
  }

  if (const auto *Arg = dyn_cast<Argument>(V)) {
    auto It = Assumed.values.find(Arg);
    if (It == Assumed.values.end())
      return std::nullopt;
    return APInt(V->getType()->getIntegerBitWidth(), It->second);
  }

  if (auto It = Assumed.values.find(V); It != Assumed.values.end())
    return APInt(V->getType()->getIntegerBitWidth(), It->second);

  // An icmp feeding a select is the only comparison worth folding here; its
  // result is i1, so it cannot share the binary-operator path below.
  if (const auto *Cmp = dyn_cast<ICmpInst>(V)) {
    auto L = evalWithAssumed(Cmp->getOperand(0), Assumed, Depth + 1);
    if (!L)
      return std::nullopt;
    auto R = evalWithAssumed(Cmp->getOperand(1), Assumed, Depth + 1);
    if (!R)
      return std::nullopt;
    // `icmp samesign` promises both operands have the same sign; the
    // comparison is poison when they do not. Like the arithmetic flags below,
    // this is a fact about the values the program passes, and the witness may
    // not be one of them -- `icmp samesign slt i32 %slot, -1` is poison at
    // witness 0, and the select it feeds would otherwise yield an index that
    // passes every bounds check.
    if (Cmp->hasSameSign() && L->isNegative() != R->isNegative())
      return std::nullopt;
    return APInt(1, ICmpInst::compare(*L, *R, Cmp->getPredicate()) ? 1 : 0);
  }

  const auto *Op = dyn_cast<Operator>(V);
  if (!Op)
    return std::nullopt;

  const unsigned Opcode = Op->getOpcode();
  const unsigned Width = V->getType()->getIntegerBitWidth();

  switch (Opcode) {
  case Instruction::ZExt:
  case Instruction::SExt:
  case Instruction::Trunc: {
    auto X = evalWithAssumed(Op->getOperand(0), Assumed, Depth + 1);
    if (!X)
      return std::nullopt;
    if (Opcode == Instruction::ZExt) {
      // `zext nneg` promises the operand is non-negative as a signed value.
      if (const auto *PNI = dyn_cast<PossiblyNonNegInst>(Op))
        if (PNI->hasNonNeg() && X->isNegative())
          return std::nullopt;
      return X->zext(Width);
    }
    if (Opcode == Instruction::SExt)
      return X->sext(Width);
    // `trunc nuw/nsw` promise the discarded bits carry no information.
    APInt Res = X->trunc(Width);
    if (const auto *TI = dyn_cast<TruncInst>(Op)) {
      if (TI->hasNoUnsignedWrap() && Res.zext(X->getBitWidth()) != *X)
        return std::nullopt;
      if (TI->hasNoSignedWrap() && Res.sext(X->getBitWidth()) != *X)
        return std::nullopt;
    }
    return Res;
  }
  case Instruction::Select: {
    if (const Value *Input = getSelectedWitnessInput(V, Assumed))
      return evalWithAssumed(Input, Assumed, Depth + 1);
    auto C = evalWithAssumed(Op->getOperand(0), Assumed, Depth + 1);
    if (!C)
      return std::nullopt;
    // Local authorization must not cross a merge containing an unmarked
    // dynamic arm, even if zero would choose the marked arm. Keep the legacy
    // parameter-only behavior unchanged.
    if (usesLocalFreeDim(V, Assumed) &&
        (!evalWithAssumed(Op->getOperand(1), Assumed, Depth + 1) ||
         !evalWithAssumed(Op->getOperand(2), Assumed, Depth + 1)))
      return std::nullopt;
    // Only the taken arm determines the value at this witness.
    return evalWithAssumed(Op->getOperand(C->isZero() ? 2 : 1), Assumed,
                           Depth + 1);
  }
  default:
    break;
  }

  if (Op->getNumOperands() != 2)
    return std::nullopt;
  auto L = evalWithAssumed(Op->getOperand(0), Assumed, Depth + 1);
  if (!L)
    return std::nullopt;
  auto R = evalWithAssumed(Op->getOperand(1), Assumed, Depth + 1);
  if (!R)
    return std::nullopt;

  // Poison-generating flags must be honoured, not just the always-poison cases
  // below. InstCombine attaches nuw/nsw/exact/disjoint/nneg using facts that
  // hold for the values the program actually passes; the witness is a value it
  // may never pass, so a flag whose precondition the witness breaks means this
  // expression is poison at the witness and the address derived from it is
  // fiction. `sub nuw i32 %slot, 1` at witness 0 would otherwise yield
  // 0xFFFFFFFF, which a later mask can launder into a plausible in-bounds
  // index.
  const auto *OBO = dyn_cast<OverflowingBinaryOperator>(Op);
  const bool NUW = OBO && OBO->hasNoUnsignedWrap();
  const bool NSW = OBO && OBO->hasNoSignedWrap();
  const auto *PEO = dyn_cast<PossiblyExactOperator>(Op);
  const bool Exact = PEO && PEO->isExact();

  switch (Opcode) {
  case Instruction::Add: {
    bool OvU = false, OvS = false;
    APInt Res = L->uadd_ov(*R, OvU);
    (void)L->sadd_ov(*R, OvS);
    if ((NUW && OvU) || (NSW && OvS))
      return std::nullopt;
    return Res;
  }
  case Instruction::Sub: {
    bool OvU = false, OvS = false;
    APInt Res = L->usub_ov(*R, OvU);
    (void)L->ssub_ov(*R, OvS);
    if ((NUW && OvU) || (NSW && OvS))
      return std::nullopt;
    return Res;
  }
  case Instruction::Mul: {
    bool OvU = false, OvS = false;
    APInt Res = L->umul_ov(*R, OvU);
    (void)L->smul_ov(*R, OvS);
    if ((NUW && OvU) || (NSW && OvS))
      return std::nullopt;
    return Res;
  }
  case Instruction::And:
    return *L & *R;
  case Instruction::Or:
    // `or disjoint` promises the operands share no set bit.
    if (const auto *PDI = dyn_cast<PossiblyDisjointInst>(Op))
      if (PDI->isDisjoint() && (*L & *R) != 0)
        return std::nullopt;
    return *L | *R;
  case Instruction::Xor:
    return *L ^ *R;
  // A shift at or past the bit width is poison, and a division or remainder
  // whose result is not representable likewise. Bail rather than bake in a
  // value the program would never have produced.
  case Instruction::Shl: {
    if (R->uge(Width))
      return std::nullopt;
    APInt Res = L->shl(*R);
    // nuw: no set bit shifted out. nsw: also the sign bit is preserved.
    if (NUW && Res.lshr(*R) != *L)
      return std::nullopt;
    if (NSW && Res.ashr(*R) != *L)
      return std::nullopt;
    return Res;
  }
  case Instruction::LShr: {
    if (R->uge(Width))
      return std::nullopt;
    APInt Res = L->lshr(*R);
    if (Exact && Res.shl(*R) != *L)
      return std::nullopt;
    return Res;
  }
  case Instruction::AShr: {
    if (R->uge(Width))
      return std::nullopt;
    APInt Res = L->ashr(*R);
    if (Exact && Res.shl(*R) != *L)
      return std::nullopt;
    return Res;
  }
  case Instruction::UDiv:
    if (R->isZero())
      return std::nullopt;
    if (Exact && !L->urem(*R).isZero())
      return std::nullopt;
    return std::optional<APInt>(L->udiv(*R));
  case Instruction::URem:
    return R->isZero() ? std::nullopt : std::optional<APInt>(L->urem(*R));
  case Instruction::SDiv:
    if (R->isZero() || (L->isMinSignedValue() && R->isAllOnes()))
      return std::nullopt;
    if (Exact && !L->srem(*R).isZero())
      return std::nullopt;
    return std::optional<APInt>(L->sdiv(*R));
  case Instruction::SRem:
    return R->isZero() || (L->isMinSignedValue() && R->isAllOnes())
               ? std::nullopt
               : std::optional<APInt>(L->srem(*R));
  default:
    return std::nullopt;
  }
}

static std::optional<APInt>
computeAbsoluteGEPOffset(const GEPOperator *GEP, const DataLayout &DL,
                         const EJitFreeDimAssumptions &Assumed,
                         const APInt *BaseAddress,
                         SmallVectorImpl<APInt> *IntermediateAddresses,
                         bool *HasNonZeroIndex, bool *UsedAssumption);

/// Compute the cumulative byte offset of a GEP. Every index must be a
/// ConstantInt, or fold to one under \p Assumed.
static std::optional<uint64_t>
computeGEPOffset(const GEPOperator *GEP, const DataLayout &DL,
                 const EJitFreeDimAssumptions &Assumed,
                 bool *UsedAssumption = nullptr) {
  if (usesLocalFreeDim(GEP, Assumed)) {
    auto Offset = computeAbsoluteGEPOffset(GEP, DL, Assumed, nullptr, nullptr,
                                           nullptr, UsedAssumption);
    return Offset ? std::optional<uint64_t>(Offset->getZExtValue())
                  : std::nullopt;
  }
  SmallVector<Value *, 4> IdxList;
  for (auto I = GEP->idx_begin(), E = GEP->idx_end(); I != E; ++I) {
    if (isa<ConstantInt>(*I)) {
      IdxList.push_back(*I);
      continue;
    }
    if (Assumed.values.empty() && Assumed.phiInputs.empty() &&
        Assumed.selectInputs.empty())
      return std::nullopt;
    auto Folded = evalWithAssumed(*I, Assumed, 0);
    if (!Folded)
      return std::nullopt;
    if (UsedAssumption)
      *UsedAssumption = true;
    // Materialized only to be handed to getIndexedOffsetInType below. Constants
    // are uniqued in the context, not inserted anywhere: the GEP still holds
    // its original, non-constant index operand.
    IdxList.push_back(ConstantInt::get(GEP->getContext(), *Folded));
  }
  return DL.getIndexedOffsetInType(GEP->getSourceElementType(), IdxList);
}

/// Walk a GEP chain from the load's pointer operand down to the root
/// global variable, accumulating the total byte offset. All GEP indices
/// must be constants (already folded by InstCombine after param substitution)
/// or fold to constants under \p Assumed.
static std::optional<uint64_t>
accumulateFullOffset(const DataLayout &DL, const Value *PtrOp,
                     const EJitFreeDimAssumptions &Assumed,
                     bool *UsedAssumption = nullptr) {
  APInt total(DL.getPointerSizeInBits(0), 0);

  while (PtrOp) {
    PtrOp = PtrOp->stripPointerCasts();
    if (isa<GlobalVariable>(PtrOp))
      break;

    auto *GEP = dyn_cast<GEPOperator>(PtrOp);
    if (!GEP)
      return std::nullopt;

    auto off = computeGEPOffset(GEP, DL, Assumed, UsedAssumption);
    if (!off)
      return std::nullopt;
    if (usesLocalFreeDim(PtrOp, Assumed)) {
      bool Overflow = false;
      total = total.sadd_ov(APInt(total.getBitWidth(), *off), Overflow);
      if (Overflow)
        return std::nullopt;
    } else {
      total += APInt(total.getBitWidth(), *off);
    }

    PtrOp = GEP->getPointerOperand();
  }

  return total.getZExtValue();
}

static std::optional<uint64_t>
accumulateArgumentOffset(const DataLayout &DL, const Value *PtrOp,
                         const Argument *Root,
                         const EJitFreeDimAssumptions &Assumed) {
  APInt Total(DL.getPointerSizeInBits(0), 0);
  while (PtrOp) {
    PtrOp = PtrOp->stripPointerCasts();
    if (PtrOp == Root)
      return Total.getZExtValue();
    auto *GEP = dyn_cast<GEPOperator>(PtrOp);
    if (!GEP)
      return std::nullopt;
    auto Off = computeGEPOffset(GEP, DL, Assumed);
    if (!Off)
      return std::nullopt;
    Total += APInt(Total.getBitWidth(), *Off);
    PtrOp = GEP->getPointerOperand();
  }
  return std::nullopt;
}

static std::optional<uint64_t>
getBoundPointerOffset(const Value *V, const AssumedArgMap &BoundArguments,
                      const DataLayout &DL,
                      const EJitFreeDimAssumptions &Assumed) {
  const Argument *Root = findRootArgument(V);
  if (!Root)
    return std::nullopt;
  auto It = BoundArguments.find(Root);
  if (It == BoundArguments.end())
    return std::nullopt;
  auto Relative = accumulateArgumentOffset(DL, V, Root, Assumed);
  if (!Relative ||
      It->second > std::numeric_limits<uint64_t>::max() - *Relative)
    return std::nullopt;
  return It->second + *Relative;
}

Function *getDirectCallee(CallBase &CB) {
  return dyn_cast<Function>(CB.getCalledOperand()->stripPointerCasts());
}

/// A bound pointer may cross a call edge only when the callee is itself an
/// EJIT entry with the same dimension in its cache identity. Without this
/// contract, a private helper could be specialized in the caller's module
/// even though it has no independently addressable cell version.
static std::optional<unsigned>
getMatchingBoundEntryDimensionArg(const Function &F,
                                  StringRef BoundPeriodName) {
  if (!hasMDStringEntry(F.getMetadata(MD_EJIT_METADATA), TAG_EJIT_ENTRY))
    return std::nullopt;

  MDNode *MD = F.getMetadata(MD_EJIT_METADATA);
  std::optional<unsigned> MatchingArg;
  for (const MDOperand &Op : MD->operands()) {
    auto *Sub = dyn_cast<MDNode>(Op.get());
    if (!Sub || Sub->getNumOperands() < 3)
      continue;
    auto *Tag = dyn_cast<MDString>(Sub->getOperand(0));
    auto *Period = dyn_cast<MDString>(Sub->getOperand(1));
    auto *Idx = mdconst::dyn_extract<ConstantInt>(Sub->getOperand(2));
    if (!Tag || Tag->getString() != TAG_EJIT_DIM || !Period ||
        Period->getString() != BoundPeriodName)
      continue;
    uint64_t ArgIndex = Idx ? Idx->getZExtValue() : 0;
    if (!Idx || ArgIndex >= F.arg_size() ||
        !F.getArg(static_cast<unsigned>(ArgIndex))->getType()->isIntegerTy())
      return std::nullopt;
    if (MatchingArg)
      return std::nullopt;
    MatchingArg = static_cast<unsigned>(ArgIndex);
  }
  return MatchingArg;
}

/// Strip integer casts from a dimension value. preReplacePeriodIndices leaves
/// the Argument object in place, but replaces all of its uses with a constant;
/// before that pass, direct calls commonly carry the caller's formal through a
/// zext/trunc. Both forms are accepted below.
static const Value *stripDimensionCasts(const Value *V) {
  while (V) {
    const Value *Stripped = V->stripPointerCasts();
    if (Stripped != V) {
      V = Stripped;
      continue;
    }

    auto *Op = dyn_cast<Operator>(V);
    if (!Op || Op->getNumOperands() != 1 || !Op->getType()->isIntegerTy() ||
        !Op->getOperand(0)->getType()->isIntegerTy())
      break;
    switch (Op->getOpcode()) {
    case Instruction::Trunc:
    case Instruction::ZExt:
    case Instruction::SExt:
    case Instruction::BitCast:
      V = Op->getOperand(0);
      continue;
    default:
      break;
    }
    break;
  }
  return V;
}

static bool isSpecializedDimensionConstant(const Value *V, uint8_t Expected) {
  V = stripDimensionCasts(V);
  auto *CI = dyn_cast_or_null<ConstantInt>(V);
  if (!CI || CI->getValue().getActiveBits() > 8)
    return false;
  return CI->getZExtValue() == Expected;
}

static bool
callUsesSameBoundDimension(const CallBase &CB, StringRef BoundPeriodName,
                           unsigned CalleeDimensionArg,
                           std::optional<uint8_t> ExpectedInstance) {
  const Function *Caller = CB.getFunction();
  auto CallerDimension =
      getMatchingBoundEntryDimensionArg(*Caller, BoundPeriodName);
  if (!CallerDimension || CalleeDimensionArg >= CB.arg_size())
    return false;

  const Value *Actual = CB.getArgOperand(CalleeDimensionArg);
  const Argument *CallerArg = Caller->getArg(*CallerDimension);
  if (stripDimensionCasts(Actual) == CallerArg)
    return true;
  return ExpectedInstance &&
         isSpecializedDimensionConstant(Actual, *ExpectedInstance);
}

/// Collect the ejit_free_dim parameters of every function in the module and map
/// each to the witness its addresses are evaluated at.
///
/// The witness is 0, unconditionally. It is not a tuning knob: the attribute
/// asserts the period_const data does not vary with the parameter, so every legal
/// value reads the same field values. The caller also guarantees that the fixed
/// witness 0 names a valid address. Reading through element 0 is what "drop
/// the `+ slotNo % 5` term" means once the address is actually computed.
///
/// Matching is per function rather than entry-only because an argument index is
/// meaningful only against the function it was recorded on, and CodeGen records
/// each parameter on its own function. A callee that was not annotated is
/// simply absent from the map; the assumption does not propagate across a call
/// that survived inlining.

bool
isBoundPeriodConstLoad(LoadInst *LI, const AssumedArgMap &BoundArguments,
                    ArrayRef<std::pair<uint64_t, uint64_t>> PeriodConstFields,
                    const DataLayout &DL,
                    const EJitFreeDimAssumptions &Assumed) {
  if (LI->isVolatile() || LI->isAtomic())
    return false;
  auto Offset = getBoundPointerOffset(LI->getPointerOperand(), BoundArguments,
                                      DL, Assumed);
  if (!Offset)
    return false;
  if (LI->hasMetadata(MD_EJIT_PERIOD_CONST) &&
      !usesLocalFreeDim(LI->getPointerOperand(), Assumed))
    return true;

  TypeSize AccessSize = DL.getTypeStoreSize(LI->getType());
  if (AccessSize.isScalable())
    return false;
  for (const auto &[Begin, Size] : PeriodConstFields)
    if (*Offset >= Begin && *Offset - Begin <= Size &&
        AccessSize.getFixedValue() <= Size - (*Offset - Begin))
      return true;
  return false;
}

static bool offsetFitsInObject(const GlobalVariable *GV, uint64_t ByteOffset,
                                Type *LoadTy, const DataLayout &DL);

/// Metadata-free recognition of an annotated-field access: the pointer
/// resolves to a constant element-relative field offset matching the GV's
/// ejit_period_const_field metadata, and the access fits inside the field.
/// Shared by the fold predicate (isPeriodConstLoad) and the final-module
/// drift walk; the volatile/atomic and marker checks stay with the callers.
static bool recognizesAnnotatedField(const Value *Ptr, Type *LoadTy,
                                     const PeriodConstOffsetMap &FieldMap,
                                     const DataLayout &DL,
                                     const EJitFreeDimAssumptions &Assumed,
                                     const GlobalVariable *&RootGV,
                                     uint64_t &FieldOffset) {
  RootGV = nullptr;
  // v1.7 fallback for loads whose marker an earlier pass dropped. The recorded
  // offsets are element-relative, so match on the field coordinate rather than
  // the total offset from the global, and require the access to fit inside the
  // field it starts at.
  auto Off = ejitPeriodConstFieldOffset(Ptr, DL, RootGV);
  if (!Off && usesLocalFreeDim(Ptr, Assumed)) {
    RootGV = findRootGV(Ptr);
    auto Witness = accumulateFullOffset(DL, Ptr, Assumed);
    if (RootGV && Witness &&
        offsetFitsInObject(RootGV, *Witness, LoadTy, DL)) {
      Type *Element = RootGV->getValueType();
      if (auto *Array = dyn_cast<ArrayType>(Element))
        Element = Array->getElementType();
      TypeSize Stride = DL.getTypeAllocSize(Element);
      if (!Stride.isScalable() && Stride.getFixedValue())
        Off = *Witness % Stride.getFixedValue();
    }
  }
  if (!Off || !RootGV)
    return false;
  auto It = FieldMap.find(RootGV);
  if (It == FieldMap.end() || !is_contained(It->second, *Off))
    return false;
  TypeSize AccessSize = DL.getTypeStoreSize(LoadTy);
  if (AccessSize.isScalable() ||
      !ejitAccessFitsPeriodConstField(RootGV, *Off,
                                      AccessSize.getFixedValue(), DL))
    return false;
  FieldOffset = *Off;
  return true;
}

/// Check whether a load is (or can be treated as) a period_const access.
bool isPeriodConstLoad(const LoadInst *LI,
                           const PeriodConstOffsetMap &periodConstFieldMap,
                           const DataLayout &DL,
                           const EJitFreeDimAssumptions &Assumed) {
  // Never substituted. Checked ahead of the metadata, not just ahead of the
  // fallback, so that a pass which copies !ejit.period_const onto a volatile or
  // atomic load cannot defeat the frontend's exclusion.
  if (LI->isVolatile() || LI->isAtomic())
    return false;

  if (LI->hasMetadata(MD_EJIT_PERIOD_CONST))
    return true;

  const GlobalVariable *RootGV;
  uint64_t FieldOffset;
  return recognizesAnnotatedField(LI->getPointerOperand(), LI->getType(),
                                  periodConstFieldMap, DL, Assumed, RootGV,
                                  FieldOffset);
}

//===----------------------------------------------------------------------===//
// Runtime value helpers
//===----------------------------------------------------------------------===//

/// Resolve the runtime base address of a global variable (array or static).
static void *resolveBase(const GlobalVariable *GV, const GVPeriodInfo &info,
                         PeriodArrayRegistry &reg) {
  if (info.isArray) {
    const auto *arrs = reg.getArrays(info.periodName);
    if (!arrs || arrs->empty())
      return nullptr;
    if (arrs->size() == 1)
      return arrs->front().baseAddr;
    const auto *paInfo = reg.getArrayInfo(GV->getName().str());
    return paInfo ? paInfo->baseAddr : nullptr;
  }
  return reg.getStaticVarAddr(GV->getName().str());
}

/// Create an LLVM Constant from raw memory bytes.
static Constant *createConstantFromMemory(const void *addr, Type *Ty,
                                          const DataLayout &DL) {
  LLVMContext &Ctx = Ty->getContext();
  unsigned byteSize = DL.getTypeStoreSize(Ty);

  if (Ty->isIntegerTy()) {
    // Only integers that fit in a single 64-bit word are materialized here.
    // Wider integers (e.g. __int128, or _BitInt(N) with N > 64) are left
    // un-substituted.
    if (byteSize > 8)
      return nullptr;
    uint64_t raw = 0;
    const auto *Bytes = static_cast<const uint8_t *>(addr);
    // Decode in target byte order; the host's may differ.
    for (unsigned I = 0; I < byteSize; ++I) {
      unsigned Shift = DL.isLittleEndian() ? I : byteSize - 1 - I;
      raw |= static_cast<uint64_t>(Bytes[I]) << (Shift * 8);
    }
    return ConstantInt::get(Ty, APInt(byteSize * 8, raw));
  }
  if (Ty->isFloatTy()) {
    float v;
    std::memcpy(&v, addr, sizeof(v));
    return ConstantFP::get(Ty, v);
  }
  if (Ty->isDoubleTy()) {
    double v;
    std::memcpy(&v, addr, sizeof(v));
    return ConstantFP::get(Ty, v);
  }
  if (Ty->isPointerTy()) {
    const unsigned PointerSize =
        DL.getPointerSize(Ty->getPointerAddressSpace());
    if (PointerSize == 0 || PointerSize > sizeof(uint64_t))
      return nullptr;

    uint64_t raw = 0;
    const auto *Bytes = static_cast<const uint8_t *>(addr);
    if (DL.isLittleEndian()) {
      std::memcpy(&raw, Bytes, PointerSize);
    } else {
      for (unsigned I = 0; I < PointerSize; ++I)
        raw = (raw << 8) | Bytes[I];
    }
    return ConstantExpr::getIntToPtr(
        ConstantInt::get(IntegerType::get(Ctx, PointerSize * 8), raw), Ty);
  }
  return nullptr;
}

/// Replace a load of a pointer-valued period global with the registered
/// pointee address. Pointer-form ejit_group globals are
/// registered by the address of their pointer slot, so resolveBase() returns
/// the slot and createConstantFromMemory() performs the required dereference.
///
/// This load is intentionally not required to carry !ejit.period_const: the
/// pointer is the address root of the period object, while the annotation
/// belongs to fields inside that object. Materializing the root lets IPSCCP
/// propagate it through a non-inlined helper, after which the normal
/// period_const-field replacement can resolve the field load.
Constant *
tryReplacePeriodPointerBase(LoadInst *LI, const GVPeriodMap &gvMap,
                            PeriodArrayRegistry &reg, const DataLayout &DL) {
  if (LI->isVolatile() || LI->isAtomic() || !LI->getType()->isPointerTy())
    return nullptr;

  auto *GV = dyn_cast<GlobalVariable>(
      LI->getPointerOperand()->stripPointerCasts());
  if (!GV || !GV->getValueType()->isPointerTy())
    return nullptr;

  auto It = gvMap.find(GV);
  if (It == gvMap.end())
    return nullptr;

  void *PointerSlot = resolveBase(GV, It->second, reg);
  if (!PointerSlot)
    return nullptr;
  return createConstantFromMemory(PointerSlot, LI->getType(), DL);
}

/// Check the address addition rule used by a GEP with the nusw flag. The
/// current address is truncated to the pointer index type and interpreted as
/// unsigned, while the offset is interpreted as signed. This is deliberately
/// not APInt::sadd_ov: the address operand is unsigned even when the offset is
/// negative.
static bool absoluteAddressAddSignedOffsetNoWrap(const APInt &Address,
                                                 const APInt &Offset) {
  assert(Address.getBitWidth() == Offset.getBitWidth());
  if (Offset.isNegative()) {
    APInt Magnitude = -Offset;
    return !Address.ult(Magnitude);
  }
  APInt Max = APInt::getMaxValue(Address.getBitWidth());
  return Address.ule(Max - Offset);
}

/// Compute one GEP's byte offset without calling DataLayout's int64 helper
/// until after the index arithmetic has been checked. The latter uses signed
/// int64 multiplication internally, so a hostile constant/index can otherwise
/// overflow before the caller gets a chance to reject it.
///
/// When \p BaseAddress is supplied, also check every pointer-index arithmetic
/// obligation carried by the GEP and optionally return the address after each
/// individual index. This matters because a valid final address does not make
/// an earlier flagged step valid.
static std::optional<APInt> computeAbsoluteGEPOffset(
    const GEPOperator *GEP, const DataLayout &DL,
    const EJitFreeDimAssumptions &Assumed, const APInt *BaseAddress = nullptr,
    SmallVectorImpl<APInt> *IntermediateAddresses = nullptr,
    bool *HasNonZeroIndex = nullptr, bool *UsedAssumption = nullptr) {
  constexpr unsigned HostPointerBits = sizeof(uintptr_t) * 8;
  if (!GEP->getType()->isPointerTy() ||
      DL.getIndexTypeSizeInBits(GEP->getType()) != HostPointerBits)
    return std::nullopt;

  if (IntermediateAddresses)
    IntermediateAddresses->clear();
  if (HasNonZeroIndex)
    *HasNonZeroIndex = false;

  const bool HasNUSW = GEP->hasNoUnsignedSignedWrap();
  const bool HasNUW = GEP->hasNoUnsignedWrap();

  SmallVector<APInt, 4> Indices;
  for (auto I = GEP->idx_begin(), E = GEP->idx_end(); I != E; ++I) {
    if (const auto *CI = dyn_cast<ConstantInt>(*I)) {
      Indices.push_back(CI->getValue());
      continue;
    }
    if (Assumed.values.empty() && Assumed.phiInputs.empty() &&
        Assumed.selectInputs.empty())
      return std::nullopt;
    auto Folded = evalWithAssumed(*I, Assumed, 0);
    if (!Folded || Folded->getBitWidth() > 64)
      return std::nullopt;
    if (UsedAssumption)
      *UsedAssumption = true;
    Indices.push_back(*Folded);
  }

  APInt Result(HostPointerBits, 0);
  APInt OffsetWithoutBase(HostPointerBits, 0);
  APInt Current = BaseAddress ? BaseAddress->zextOrTrunc(HostPointerBits)
                              : APInt(HostPointerBits, 0);
  auto IndexIt = Indices.begin();
  for (auto GTI = gep_type_begin(GEP), GTE = gep_type_end(GEP);
       GTI != GTE; ++GTI, ++IndexIt) {
    if (IndexIt == Indices.end())
      return std::nullopt;
    const APInt &RawIndex = *IndexIt;
    if (HasNonZeroIndex && !RawIndex.isZero())
      *HasNonZeroIndex = true;

    APInt Contribution(HostPointerBits, 0);
    if (StructType *STy = GTI.getStructTypeOrNull()) {
      if (RawIndex.getActiveBits() > 32)
        return std::nullopt;
      const uint64_t FieldNo = RawIndex.getZExtValue();
      if (FieldNo >= STy->getNumElements())
        return std::nullopt;
      const uint64_t FieldOffset =
          DL.getStructLayout(STy)->getElementOffset(FieldNo);
      if (FieldOffset > static_cast<uint64_t>(INT64_MAX))
        return std::nullopt;
      Contribution = APInt(HostPointerBits, FieldOffset);
    } else {
      if (GTI.isVector() && !DL.typeSizeEqualsStoreSize(GTI.getIndexedType()))
        return std::nullopt;
      TypeSize StrideSize = GTI.getSequentialElementStride(DL);
      if (StrideSize.isScalable())
        return std::nullopt;
      const uint64_t Stride = StrideSize.getFixedValue();
      if (RawIndex.getBitWidth() > HostPointerBits) {
        APInt Truncated = RawIndex.trunc(HostPointerBits);
        if (HasNUW && Truncated.zext(RawIndex.getBitWidth()) != RawIndex)
          return std::nullopt;
        if (HasNUSW && Truncated.sext(RawIndex.getBitWidth()) != RawIndex)
          return std::nullopt;
      }

      APInt Index = RawIndex.sextOrTrunc(HostPointerBits);
      APInt StrideValue(HostPointerBits, Stride);
      bool UnsignedMulOverflow = false;
      bool SignedMulOverflow = false;
      Contribution = Index * StrideValue;
      (void)Index.umul_ov(StrideValue, UnsignedMulOverflow);
      (void)Index.smul_ov(StrideValue, SignedMulOverflow);
      if ((HasNUW && UnsignedMulOverflow) ||
          (HasNUSW && SignedMulOverflow))
        return std::nullopt;
    }

    bool UnsignedOffsetOverflow = false;
    bool SignedOffsetOverflow = false;
    (void)OffsetWithoutBase.uadd_ov(Contribution, UnsignedOffsetOverflow);
    (void)OffsetWithoutBase.sadd_ov(Contribution, SignedOffsetOverflow);
    if ((HasNUW && UnsignedOffsetOverflow) ||
        (HasNUSW && SignedOffsetOverflow))
      return std::nullopt;

    if (BaseAddress) {
      bool UnsignedAddressOverflow = false;
      (void)Current.uadd_ov(Contribution, UnsignedAddressOverflow);
      if (HasNUW && UnsignedAddressOverflow)
        return std::nullopt;
      if (HasNUSW &&
          !absoluteAddressAddSignedOffsetNoWrap(Current, Contribution))
        return std::nullopt;
      Current = Current + Contribution;
      if (IntermediateAddresses)
        IntermediateAddresses->push_back(Current);
    }

    bool ResultOverflow = false;
    Result = Result.sadd_ov(Contribution, ResultOverflow);
    if (ResultOverflow)
      return std::nullopt;
    OffsetWithoutBase = OffsetWithoutBase + Contribution;
  }
  return Result;
}

/// Walk GEPs down to a constant inttoptr root and evaluate their offset under
/// the supplied witness map. This deliberately leaves the IR untouched: the
/// live GEP is still used by stores and by callers after only the authorized
/// load result is replaced.
static bool hasIntermediateAddressSpaceCast(const Value *Ptr) {
  SmallPtrSet<const Value *, 8> Seen;
  const Value *V = Ptr;
  while (V && Seen.insert(V).second) {
    if (isa<AddrSpaceCastOperator>(V))
      return true;
    if (const auto *GEP = dyn_cast<GEPOperator>(V)) {
      V = GEP->getPointerOperand();
      continue;
    }
    if (const auto *BC = dyn_cast<BitCastOperator>(V)) {
      V = BC->getOperand(0);
      continue;
    }
    break;
  }
  return false;
}

struct AbsoluteGEPChain {
  APInt RootAddress;
  SmallVector<const GEPOperator *, 4> LeafToRoot;

  explicit AbsoluteGEPChain(unsigned PointerBits)
      : RootAddress(PointerBits, 0) {}
};

static std::optional<AbsoluteGEPChain>
collectAbsoluteGEPChain(const Value *Ptr, const DataLayout &DL,
                        const EJitFreeDimAssumptions &Assumed,
                        const PreservedPointerWitness *Witness = nullptr) {
  constexpr unsigned HostPointerBits = sizeof(uintptr_t) * 8;
  if (!Ptr || !Ptr->getType()->isPointerTy() ||
      Ptr->getType()->getPointerAddressSpace() != 0 ||
      DL.getIndexTypeSizeInBits(Ptr->getType()) != HostPointerBits ||
      hasIntermediateAddressSpaceCast(Ptr))
    return std::nullopt;

  AbsoluteGEPChain Chain(HostPointerBits);
  const Value *V = Ptr;
  unsigned Steps = 0;
  while (V) {
    if ((Witness || !Assumed.phiInputs.empty() || !Assumed.selectInputs.empty()) &&
        ++Steps > 32)
      return std::nullopt;
    if ((!Assumed.phiInputs.empty() || !Assumed.selectInputs.empty()) &&
        hasIntermediateAddressSpaceCast(V))
      return std::nullopt;
    if (Witness && Witness->pointerInputs) {
      auto It = Witness->pointerInputs->find(V);
      if (It != Witness->pointerInputs->end()) {
        V = It->second;
        continue;
      }
    }
    if (Witness) {
      while (const auto *Cast = dyn_cast<BitCastOperator>(V))
        V = Cast->getOperand(0);
    } else {
      V = V->stripPointerCasts();
    }
    if (isa<PHINode, SelectInst>(V)) {
      const Value *Selected = getSelectedWitnessInput(V, Assumed);
      if (!Selected)
        return std::nullopt;
      V = Selected;
      continue;
    }
    auto *GEP = dyn_cast<GEPOperator>(V);
    if (!GEP)
      break;
    if (Witness && Chain.LeafToRoot.size() == 16)
      return std::nullopt;
    Chain.LeafToRoot.push_back(GEP);
    V = GEP->getPointerOperand();
  }

  V = V ? V->stripPointerCasts() : nullptr;
  if (Witness && Witness->root && V == Witness->root) {
    Chain.RootAddress = APInt(HostPointerBits, Witness->address);
    return Chain;
  }
  auto *IntToPtr = dyn_cast_or_null<ConstantExpr>(V);
  if (!IntToPtr || IntToPtr->getOpcode() != Instruction::IntToPtr ||
      !IntToPtr->getType()->isPointerTy() ||
      IntToPtr->getType()->getPointerAddressSpace() != 0)
    return std::nullopt;
  auto *AddressInt = dyn_cast<ConstantInt>(IntToPtr->getOperand(0));
  if (!AddressInt || AddressInt->getValue().getActiveBits() > HostPointerBits)
    return std::nullopt;
  Chain.RootAddress = AddressInt->getValue().zextOrTrunc(HostPointerBits);
  return Chain;
}

std::optional<APInt>
getAbsoluteTarget(const Value *Ptr, const DataLayout &DL,
                  const EJitFreeDimAssumptions &Assumed,
                  bool *UsedAssumption,
                  const PreservedPointerWitness *Witness) {
  constexpr unsigned HostPointerBits = sizeof(uintptr_t) * 8;
  auto Chain = collectAbsoluteGEPChain(Ptr, DL, Assumed, Witness);
  if (!Chain)
    return std::nullopt;

  APInt Offset(HostPointerBits, 0);
  APInt Current = Chain->RootAddress;
  for (auto It = Chain->LeafToRoot.rbegin(); It != Chain->LeafToRoot.rend();
       ++It) {
    const GEPOperator *GEP = *It;
    bool GEPUsedAssumption = false;
    auto GEPOffset = computeAbsoluteGEPOffset(
        GEP, DL, Assumed, &Current, nullptr, nullptr, &GEPUsedAssumption);
    if (!GEPOffset)
      return std::nullopt;
    bool Overflow = false;
    Offset = Offset.sadd_ov(*GEPOffset, Overflow);
    if (Overflow)
      return std::nullopt;
    if (UsedAssumption)
      *UsedAssumption |= GEPUsedAssumption;
    Current = Current + *GEPOffset;
  }

  APInt Target = Chain->RootAddress;
  if (Offset.isNegative()) {
    APInt Magnitude = -Offset;
    if (Target.ult(Magnitude))
      return std::nullopt;
    Target -= Magnitude;
  } else {
    bool Overflow = false;
    Target = Target.uadd_ov(Offset, Overflow);
    if (Overflow)
      return std::nullopt;
  }
  return Target;
}

bool hasAbsoluteAddressContract(const Function &F,
                                       StringRef PeriodName) {
  if (!hasMDStringEntry(F.getMetadata(MD_EJIT_METADATA), TAG_EJIT_ENTRY))
    return false;
  // The built-in static period has no dimension argument; all other periods
  // need the consuming entry's matching period identity and argument.
  return PeriodName == kEJitStaticPeriod ||
         getMatchingBoundEntryDimensionArg(F, PeriodName).has_value();
}

struct RegisteredAbsoluteObject {
  const uint8_t *base = nullptr;
  uint64_t size = 0;
  bool isArray = false;
};

static std::optional<RegisteredAbsoluteObject>
getRegisteredNonPointerObject(const GlobalVariable *GV,
                              const GVPeriodInfo &Info,
                              PeriodArrayRegistry &Reg,
                              const DataLayout &DL) {
  Type *ValueTy = GV->getValueType();
  if (!ValueTy || ValueTy->isPointerTy() || !ValueTy->isSized())
    return std::nullopt;
  TypeSize ObjectSize = DL.getTypeAllocSize(ValueTy);
  if (ObjectSize.isScalable() || !ObjectSize.getFixedValue())
    return std::nullopt;

  if (Info.isArray) {
    auto *ArrayTy = dyn_cast<ArrayType>(ValueTy);
    if (!ArrayTy || !Info.arraySize ||
        ArrayTy->getNumElements() != Info.arraySize)
      return std::nullopt;
    const PeriodArrayInfo *Registered =
        Reg.getArrayInfo(GV->getName().str());
    if (!Registered || Registered->periodName != Info.periodName ||
        Registered->arraySize != Info.arraySize || !Registered->baseAddr)
      return std::nullopt;
    return RegisteredAbsoluteObject{
        static_cast<const uint8_t *>(Registered->baseAddr),
        ObjectSize.getFixedValue(), true};
  }

  void *Address = Reg.getStaticVarAddr(GV->getName().str());
  if (!Address)
    return std::nullopt;
  return RegisteredAbsoluteObject{static_cast<const uint8_t *>(Address),
                                  ObjectSize.getFixedValue(), false};
}

bool absoluteRangeContains(uintptr_t Base, uint64_t ObjectSize,
                                  uintptr_t Target, uint64_t AccessSize,
                                  uint64_t &Relative) {
  if (ObjectSize > std::numeric_limits<uintptr_t>::max() - Base ||
      Target < Base)
    return false;
  const uintptr_t End = Base + static_cast<uintptr_t>(ObjectSize);
  if (Target > End)
    return false;
  Relative = static_cast<uint64_t>(Target - Base);
  return AccessSize <= ObjectSize - Relative;
}

static bool absoluteAddressInObject(const APInt &Address, uintptr_t ObjectBase,
                                    uint64_t ObjectSize) {
  if (ObjectSize > std::numeric_limits<uintptr_t>::max() - ObjectBase)
    return false;
  const uintptr_t End = ObjectBase + static_cast<uintptr_t>(ObjectSize);
  const uintptr_t Value = static_cast<uintptr_t>(Address.getZExtValue());
  return Value >= ObjectBase && Value <= End;
}

/// Validate the root-to-leaf obligations of inbounds GEPs against the one
/// registered object being considered. A physically valid final address is
/// insufficient: every flagged intermediate address must stay within the
/// same allocation, and an inbounds GEP's base must already be in that
/// allocation (or one-past it).
bool
absoluteGEPChainFitsObject(const Value *Ptr, const DataLayout &DL,
                           const EJitFreeDimAssumptions &Assumed,
                           uintptr_t ObjectBase, uint64_t ObjectSize,
                           const PreservedPointerWitness *Witness) {
  auto Chain = collectAbsoluteGEPChain(Ptr, DL, Assumed, Witness);
  if (!Chain)
    return false;

  APInt Current = Chain->RootAddress;
  for (auto It = Chain->LeafToRoot.rbegin(); It != Chain->LeafToRoot.rend();
       ++It) {
    const GEPOperator *GEP = *It;
    SmallVector<APInt, 4> IntermediateAddresses;
    bool HasNonZeroIndex = false;
    auto Offset = computeAbsoluteGEPOffset(
        GEP, DL, Assumed, &Current, &IntermediateAddresses,
        &HasNonZeroIndex);
    if (!Offset)
      return false;

    if (GEP->isInBounds() && HasNonZeroIndex) {
      if (!absoluteAddressInObject(Current, ObjectBase, ObjectSize))
        return false;
      for (const APInt &Address : IntermediateAddresses)
        if (!absoluteAddressInObject(Address, ObjectBase, ObjectSize))
          return false;
    }
    Current = Current + *Offset;
  }
  return true;
}

static bool absoluteFieldAuthorized(
    const GlobalVariable *GV, const GVPeriodInfo &Info,
    const PeriodConstOffsetMap &PeriodConstFieldMap, uint64_t Relative,
    uint64_t AccessSize, const DataLayout &DL) {
  auto FieldIt = PeriodConstFieldMap.find(GV);
  if (FieldIt == PeriodConstFieldMap.end())
    return false;
  uint64_t FieldOffset = Relative;
  if (Info.isArray) {
    auto *ArrayTy = dyn_cast<ArrayType>(GV->getValueType());
    if (!ArrayTy)
      return false;
    TypeSize ElementSize = DL.getTypeAllocSize(ArrayTy->getElementType());
    if (ElementSize.isScalable() || !ElementSize.getFixedValue())
      return false;
    FieldOffset %= ElementSize.getFixedValue();
  }
  return llvm::is_contained(FieldIt->second, FieldOffset) &&
         ejitAccessFitsPeriodConstField(GV, FieldOffset, AccessSize, DL);
}

struct PointerFieldLayout {
  uint64_t Stride;
  SmallVector<std::pair<uint64_t, uint64_t>, 8> Fields;

  bool authorizes(uint64_t Offset, uint64_t AccessSize) const {
    for (const auto &[Begin, Size] : Fields)
      if (Offset >= Begin && Offset - Begin <= Size &&
          AccessSize <= Size - (Offset - Begin))
        return true;
    return false;
  }
};

// Distinguish absent legacy metadata from malformed present metadata: a bad
// layout must not be rescued by the older offset-only representation.
static std::optional<PointerFieldLayout>
getPointerFieldLayout(const GlobalVariable &GV, bool &Present) {
  Present = false;
  MDNode *MD = GV.getMetadata(MD_EJIT_METADATA);
  if (!MD)
    return std::nullopt;
  const MDNode *Layout = nullptr;
  for (const MDOperand &Op : MD->operands()) {
    auto *Node = dyn_cast<MDNode>(Op.get());
    if (!Node || !Node->getNumOperands())
      continue;
    auto *Tag = dyn_cast<MDString>(Node->getOperand(0));
    if (Tag && Tag->getString() == "ejit_pointer_layout") {
      Present = true;
      if (Layout)
        return std::nullopt;
      Layout = Node;
    }
  }
  if (!Layout || Layout->getNumOperands() < 2)
    return std::nullopt;
  auto *StrideMD = mdconst::dyn_extract<ConstantInt>(Layout->getOperand(1));
  if (!StrideMD || StrideMD->getBitWidth() > 64)
    return std::nullopt;
  uint64_t Stride = StrideMD->getZExtValue();
  if (!Stride)
    return std::nullopt;
  PointerFieldLayout Result{Stride, {}};
  for (unsigned I = 2; I < Layout->getNumOperands(); ++I) {
    auto *Field = dyn_cast<MDNode>(Layout->getOperand(I));
    if (!Field || Field->getNumOperands() != 2)
      return std::nullopt;
    auto *BeginMD = mdconst::dyn_extract<ConstantInt>(Field->getOperand(0));
    auto *SizeMD = mdconst::dyn_extract<ConstantInt>(Field->getOperand(1));
    if (!BeginMD || !SizeMD || BeginMD->getBitWidth() > 64 ||
        SizeMD->getBitWidth() > 64)
      return std::nullopt;
    uint64_t Begin = BeginMD->getZExtValue(), Size = SizeMD->getZExtValue();
    if (!Size || Begin > Stride || Size > Stride - Begin)
      return std::nullopt;
    Result.Fields.emplace_back(Begin, Size);
  }
  return Result;
}

/// Authorize a complete access within one compiler-described pointee element.
static bool boundedPointerFieldAuthorized(const GlobalVariable &GV,
                                          uint64_t AllocationSize,
                                          uint64_t Relative,
                                          uint64_t AccessSize) {
  bool Present = false;
  auto Layout = getPointerFieldLayout(GV, Present);
  return Layout && AllocationSize % Layout->Stride == 0 &&
         Layout->authorizes(Relative % Layout->Stride, AccessSize);
}

// Prove a flattened row without equating its physical element number with the
// lifecycle instance: (cell * N + slot % N) selects a row of N elements. Only
// the selected entry's real period argument can establish the row coefficient.
// Other values are evaluated under existing load witnesses, never substituted
// into the live IR. Every arithmetic result is checked against that evaluation.
struct PreservedAffineIndex {
  uint64_t Scale = 0, Offset = 0;
  uint64_t RowSpan = 0;
  uint64_t MaxOffset = 0;
};

static uint64_t preservedRemainderSpan(const Value *V, unsigned Depth = 0) {
  if (Depth > 16)
    return 0;
  const auto *Op = dyn_cast<Operator>(V);
  if (!Op)
    return 0;
  if (Op->getOpcode() == Instruction::ZExt ||
      Op->getOpcode() == Instruction::SExt)
    return preservedRemainderSpan(Op->getOperand(0), Depth + 1);
  if (Op->getOpcode() != Instruction::URem &&
      Op->getOpcode() != Instruction::And)
    return 0;
  const auto *C = dyn_cast<ConstantInt>(Op->getOperand(1));
  if (!C || C->getValue().getActiveBits() > 64)
    return 0;
  uint64_t N = C->getZExtValue();
  if (Op->getOpcode() == Instruction::And) {
    if (N == UINT64_MAX || !isPowerOf2_64(N + 1))
      return 0;
    ++N;
  }
  return N > 1 ? N : 0;
}

static std::optional<PreservedAffineIndex>
preservedAffineIndex(const Value *V, const Argument *Dimension,
                     const EJitFreeDimAssumptions &Assumed,
                     const EJitFreeDimAssumptions &Invariant, uint64_t Instance,
                     unsigned Depth = 0) {
  if (Depth > 16 || !V->getType()->isIntegerTy() ||
      V->getType()->getIntegerBitWidth() > 64)
    return std::nullopt;
  if (V == Dimension)
    return PreservedAffineIndex{1, 0};
  const auto *Op = dyn_cast<Operator>(V);
  const unsigned Opcode = Op ? Op->getOpcode() : 0;
  const bool Arithmetic =
      Opcode == Instruction::ZExt || Opcode == Instruction::SExt ||
      Opcode == Instruction::Add || Opcode == Instruction::Mul ||
      Opcode == Instruction::Shl;
  if (!Arithmetic) {
    const uint64_t Span = preservedRemainderSpan(V);
    // A free-dim witness is a representative value, not a singleton range.
    // Only an independently bounded remainder may use it here.
    if (auto Fixed = evalWithAssumed(V, Span ? Assumed : Invariant, 0)) {
      if (!Fixed->isNegative() && Fixed->getActiveBits() <= 64) {
        const uint64_t Value = Fixed->getZExtValue();
        return PreservedAffineIndex{0, Value, Span, Span ? Span - 1 : Value};
      }
    }
    return std::nullopt;
  }
  auto A = preservedAffineIndex(Op->getOperand(0), Dimension, Assumed,
                                Invariant, Instance, Depth + 1);
  if (!A)
    return std::nullopt;
  auto CheckedAdd = [](uint64_t A, uint64_t B, uint64_t &Out) {
    if (B > UINT64_MAX - A)
      return false;
    Out = A + B;
    return true;
  };
  auto CheckedMul = [](uint64_t A, uint64_t B, uint64_t &Out) {
    if (A && B > UINT64_MAX / A)
      return false;
    Out = A * B;
    return true;
  };
  PreservedAffineIndex R;
  if (Op->getOpcode() == Instruction::ZExt ||
      Op->getOpcode() == Instruction::SExt) {
    R = *A;
  } else {
    if (Op->getNumOperands() != 2)
      return std::nullopt;
    auto B = preservedAffineIndex(Op->getOperand(1), Dimension, Assumed,
                                  Invariant, Instance, Depth + 1);
    if (!B)
      return std::nullopt;
    if (Op->getOpcode() == Instruction::Add) {
      if ((A->RowSpan && B->RowSpan) ||
          !CheckedAdd(A->Scale, B->Scale, R.Scale) ||
          !CheckedAdd(A->Offset, B->Offset, R.Offset) ||
          !CheckedAdd(A->MaxOffset, B->MaxOffset, R.MaxOffset))
        return std::nullopt;
      R.RowSpan = A->RowSpan ? A->RowSpan : B->RowSpan;
    } else if (Op->getOpcode() == Instruction::Mul) {
      if (A->Scale && B->Scale)
        return std::nullopt;
      if (B->Scale || B->RowSpan)
        std::swap(A, B);
      if (B->Scale || B->RowSpan)
        return std::nullopt;
      if (!CheckedMul(A->Scale, B->Offset, R.Scale) ||
          !CheckedMul(A->Offset, B->Offset, R.Offset) ||
          !CheckedMul(A->RowSpan, B->Offset, R.RowSpan) ||
          !CheckedMul(A->MaxOffset, B->Offset, R.MaxOffset))
        return std::nullopt;
    } else if (Op->getOpcode() == Instruction::Shl && !B->Scale &&
               !B->RowSpan && B->Offset < V->getType()->getIntegerBitWidth()) {
      const uint64_t Factor = UINT64_C(1) << B->Offset;
      if (!CheckedMul(A->Scale, Factor, R.Scale) ||
          !CheckedMul(A->Offset, Factor, R.Offset) ||
          !CheckedMul(A->RowSpan, Factor, R.RowSpan) ||
          !CheckedMul(A->MaxOffset, Factor, R.MaxOffset))
        return std::nullopt;
    } else {
      return std::nullopt;
    }
  }
  uint64_t Expected, Maximum;
  auto Actual = evalWithAssumed(V, Assumed, 0);
  if (!Actual || Actual->isNegative() ||
      !CheckedMul(R.Scale, Instance, Expected) ||
      !CheckedAdd(Expected, R.MaxOffset, Maximum) ||
      !CheckedAdd(Expected, R.Offset, Expected) ||
      Actual->getZExtValue() != Expected)
    return std::nullopt;
  const unsigned Bits = V->getType()->getIntegerBitWidth();
  if (Bits < 64 && Maximum >= (UINT64_C(1) << Bits))
    return std::nullopt;
  if (Opcode == Instruction::SExt) {
    const unsigned SourceBits =
        Op->getOperand(0)->getType()->getIntegerBitWidth();
    if (Maximum >= (UINT64_C(1) << (SourceBits - 1)))
      return std::nullopt;
  }
  return R;
}

static bool matchesFlattenedRow(
    ArrayRef<const GEPOperator *> LeafToRoot, const Argument *Dim,
    uint64_t Instance, uint64_t Relative, uint64_t Stride, uint64_t AccessSize,
    const DataLayout &DL, const EJitFreeDimAssumptions &Assumed,
    const EJitFreeDimAssumptions &Invariant, std::optional<uint64_t> ArrayBytes) {
  if (!Stride || AccessSize > Stride - Relative % Stride)
    return false;
  APInt Scale(64, 0), Offset(64, 0), RowSpan(64, 0), MaxOffset(64, 0);
  for (const GEPOperator *GEP : LeafToRoot) {
    SmallMapVector<Value *, APInt, 4> Variables;
    APInt Constant(64, 0);
    if (!GEP->collectOffset(DL, 64, Variables, Constant) ||
        Constant.isNegative())
      return false;
    bool Overflow = false;
    Offset = Offset.uadd_ov(Constant, Overflow);
    if (Overflow)
      return false;
    MaxOffset = MaxOffset.uadd_ov(Constant, Overflow);
    if (Overflow)
      return false;
    for (const auto &[Index, Coefficient] : Variables) {
      if (Coefficient.isNegative())
        return false;
      auto Affine =
          preservedAffineIndex(Index, Dim, Assumed, Invariant, Instance);
      if (!Affine)
        return false;
      APInt MaxIndex =
          APInt(64, Affine->Scale).umul_ov(APInt(64, Instance), Overflow);
      if (Overflow)
        return false;
      MaxIndex = MaxIndex.uadd_ov(APInt(64, Affine->MaxOffset), Overflow);
      const unsigned IndexBits =
          std::min(Index->getType()->getIntegerBitWidth(),
                   DL.getIndexSizeInBits(GEP->getPointerAddressSpace()));
      // GEP implicitly sign-extends narrow indices. A positive witness cannot
      // authorize the negative half of a remainder's runtime range.
      if (Overflow || !IndexBits || IndexBits > 64 ||
          MaxIndex.ugt(APInt::getSignedMaxValue(IndexBits).zextOrTrunc(64)))
        return false;
      if (Affine->RowSpan) {
        if (!RowSpan.isZero())
          return false;
        RowSpan = Coefficient.umul_ov(APInt(64, Affine->RowSpan), Overflow);
        if (Overflow)
          return false;
      }
      APInt S = Coefficient.umul_ov(APInt(64, Affine->Scale), Overflow);
      if (Overflow)
        return false;
      Scale = Scale.uadd_ov(S, Overflow);
      if (Overflow)
        return false;
      APInt O = Coefficient.umul_ov(APInt(64, Affine->Offset), Overflow);
      if (Overflow)
        return false;
      Offset = Offset.uadd_ov(O, Overflow);
      if (Overflow)
        return false;
      APInt Max = Coefficient.umul_ov(APInt(64, Affine->MaxOffset), Overflow);
      if (Overflow)
        return false;
      MaxOffset = MaxOffset.uadd_ov(Max, Overflow);
      if (Overflow)
        return false;
    }
  }
  // A matching bounded inner index is required: cell*2 alone must not invent
  // a two-element row and bypass the existing cross-member lifecycle check.
  if (RowSpan.isZero() || RowSpan.urem(Stride) != 0)
    return false;
  // A direct array has a known extent. The entire row must fit, not just
  // its slot-zero witness (e.g. row 4 of 7 elements in an array of 30).
  const uint64_t Span = RowSpan.getZExtValue();
  if (ArrayBytes && Instance >= *ArrayBytes / Span)
    return false;
  if (!Dim) {
    // Ordinary specialization already substituted the dimension. Require the
    // zero witness and the maximum column to name this row's two endpoints.
    if (!ArrayBytes || !Scale.isZero() || Offset.getZExtValue() != Relative)
      return false;
    const uint64_t Start = Instance * Span;
    return Relative >= Start && Relative - Start < Stride &&
           MaxOffset.getZExtValue() == Start + (Span - Stride) + Relative % Stride;
  }
  if (RowSpan != Scale || MaxOffset.uge(Scale) ||
      AccessSize > Span - MaxOffset.getZExtValue())
    return false;
  bool Overflow = false;
  APInt Expected = Scale.umul_ov(APInt(64, Instance), Overflow);
  if (Overflow)
    return false;
  Expected = Expected.uadd_ov(Offset, Overflow);
  return !Overflow && Expected.getZExtValue() == Relative;
}

static bool
matchesFlattenedPreservedRow(const AbsoluteGEPChain &Chain, StringRef Period,
                             uintptr_t Base, uintptr_t Target, uint64_t Stride,
                             uint64_t AccessSize, const DataLayout &DL,
                             const EJitFreeDimAssumptions &Assumed,
                             const PreservedPointerWitness *Witness,
                             std::optional<uint64_t> ArrayBytes = std::nullopt) {
  if (!Witness || !Witness->entry || !Base || Target < Base ||
      Chain.RootAddress.getZExtValue() != Base)
    return false;
  auto ArgIndex = getMatchingBoundEntryDimensionArg(*Witness->entry, Period);
  if (!ArgIndex)
    return false;
  const Argument *Dim = Witness->entry->getArg(*ArgIndex);
  auto Fact = Witness->dimensions.find(Dim);
  if (Fact == Witness->dimensions.end())
    return false;
  EJitFreeDimAssumptions Invariant;
  Invariant.values = Witness->dimensions;
  Invariant.phiInputs = Assumed.phiInputs;
  Invariant.selectInputs = Assumed.selectInputs;
  Invariant.values.erase(Dim);
  return matchesFlattenedRow(Chain.LeafToRoot, Dim, Fact->second, Target - Base,
                             Stride, AccessSize, DL, Assumed, Invariant,
                             ArrayBytes);
}

bool matchesFlattenedPreservedArrayRow(
    const Value *Ptr, StringRef Period, uint64_t Offset, uint64_t Stride,
    uint64_t Extent, uint64_t Bytes, const DataLayout &DL,
    const EJitFreeDimAssumptions &Assumed, const PreservedPointerWitness &Witness) {
  const uintptr_t Base = Witness.address;
  if (!Base || Extent > UINTPTR_MAX - Base || Offset >= Extent)
    return false;
  auto Chain = collectAbsoluteGEPChain(Ptr, DL, Assumed, &Witness);
  return Chain && matchesFlattenedPreservedRow(
                      *Chain, Period, Base, Base + Offset, Stride, Bytes, DL,
                      Assumed, &Witness, Extent) &&
         absoluteGEPChainFitsObject(Ptr, DL, Assumed, Base, Extent, &Witness);
}

// Retain a fixed outer-element selector, not just a nonzero result obtained
// by setting an arbitrary dynamic outer index to its free-dim witness.
static bool
hasConstantWitnessElement(const AbsoluteGEPChain &Chain, uintptr_t Base,
                          uint64_t Stride, uint64_t Element,
                          const DataLayout &DL,
                          const EJitFreeDimAssumptions &Assumed,
                          const PreservedPointerWitness *Witness = nullptr) {
  APInt Current = Chain.RootAddress;
  EJitFreeDimAssumptions NoAssumed;
  NoAssumed.phiInputs = Assumed.phiInputs;
  NoAssumed.selectInputs = Assumed.selectInputs;
  if (Witness)
    NoAssumed.values = Witness->dimensions;
  for (auto It = Chain.LeafToRoot.rbegin(); It != Chain.LeafToRoot.rend();
       ++It) {
    const GEPOperator *GEP = *It;
    const uint64_t Address = Current.getZExtValue();
    auto Offset = computeAbsoluteGEPOffset(GEP, DL, Assumed, &Current);
    if (!Offset)
      return false;
    if (Address >= Base && Address - Base < Stride) {
      TypeSize SourceSize = DL.getTypeAllocSize(GEP->getSourceElementType());
      if (!SourceSize.isScalable() && SourceSize.getFixedValue() == Stride)
        if (auto Index = evalWithAssumed(GEP->getOperand(1), NoAssumed, 0))
          if (!Index->isNegative() && Index->getActiveBits() <= 64 &&
              Index->getZExtValue() == Element)
            return true;
      // A separate constant byte/field GEP can also select the outer element.
      auto Fixed = computeAbsoluteGEPOffset(GEP, DL, NoAssumed, &Current);
      if (Fixed) {
        const uint64_t Next = (Current + *Fixed).getZExtValue();
        if (Next >= Base && (Next - Base) / Stride == Element)
          return true;
      }
    }
    Current += *Offset;
  }
  return false;
}

// The deployment guarantees a live, compile-readable prefix through the
// selected witness element and the existing period/free-dim invariants.
// This trusted minimum extent is never registered or used by strict checking.
static const char *checkLightweightPointerWitness(
    const GlobalVariable &GV, StringRef Period, LoadInst *LI, uintptr_t Base,
    uintptr_t Target, uint64_t AccessSize, const PeriodConstOffsetMap &Fields,
    const DataLayout &DL, const EJitFreeDimAssumptions &Assumed,
    const PreservedPointerWitness *Witness = nullptr) {
  if (!Base)
    return "null-pointer-base";
  if (Target < Base)
    return "witness-before-pointer-base";
  const uint64_t Relative = Target - Base;
  auto Chain = collectAbsoluteGEPChain(LI->getPointerOperand(), DL, Assumed,
                                       Witness);
  if (!Chain || (Chain->LeafToRoot.empty() && !Witness))
    return "invalid-gep-witness";
  bool Present = false;
  auto Layout = getPointerFieldLayout(GV, Present);
  uint64_t Stride = 0;
  if (Present) {
    if (!Layout)
      return "layout-or-field-unauthorized";
    Stride = Layout->Stride;
    if (!Layout->authorizes(Relative % Stride, AccessSize))
      return "layout-or-field-unauthorized";
  } else {
    // Legacy offsets alone do not describe a field's width. Preserve typed
    // witnesses; opaque byte chains without layout stay live.
    if (Chain->LeafToRoot.empty())
      return "legacy-witness-missing-type";
    if (Chain->RootAddress.getZExtValue() != Base)
      return "legacy-witness-missing-type";
    Type *RootTy = Chain->LeafToRoot.back()->getSourceElementType();
    if (!RootTy->isAggregateType() || !RootTy->isSized())
      return "legacy-witness-missing-type";
    TypeSize RootSize = DL.getTypeAllocSize(RootTy);
    if (RootSize.isScalable() || !RootSize.getFixedValue())
      return "layout-or-field-unauthorized";
    Stride = RootSize.getFixedValue();
    const uint64_t FieldOffset = Relative % Stride;
    auto It = Fields.find(&GV);
    auto FieldSize = ejitPeriodConstFieldSizeInType(RootTy, FieldOffset, DL);
    if (It == Fields.end() || !llvm::is_contained(It->second, FieldOffset) ||
        !FieldSize || AccessSize > *FieldSize)
      return "layout-or-field-unauthorized";
  }
  // Modulo checks field identity, not allocation identity. A later element
  // must still be reached from a root in this registration's first element;
  // otherwise every earlier unrelated allocation could appear eligible.
  const uintptr_t Root = Chain->RootAddress.getZExtValue();
  if (Relative >= Stride && (Root < Base || Root - Base >= Stride))
    return "nonzero-witness-unanchored-root";
  if (Relative >= Stride &&
      !hasConstantWitnessElement(*Chain, Base, Stride, Relative / Stride, DL,
                                 Assumed, Witness) &&
      !matchesFlattenedPreservedRow(*Chain, Period, Base, Target, Stride,
                                    AccessSize, DL, Assumed, Witness))
    return "nonzero-witness-dynamic-element";
  const uint64_t ElementOffset = Relative - Relative % Stride;
  if (ElementOffset > std::numeric_limits<uint64_t>::max() - Stride)
    return "witness-extent-overflow";
  const uint64_t Extent = ElementOffset + Stride;
  uint64_t CheckedRelative = 0;
  if (!absoluteRangeContains(Base, Extent, Target, AccessSize, CheckedRelative))
    return "witness-extent-overflow";
  if (!absoluteGEPChainFitsObject(LI->getPointerOperand(), DL, Assumed, Base,
                                  Extent, Witness))
    return "invalid-gep-witness";
  return nullptr;
}

/// Resolve a period_const load after IPSCCP/InstCombine has propagated a period
/// pointer into a callee and folded its GEP into an absolute address. For a
/// non-pointer registered object, accept only a unique, bounded and authorized
/// field whose complete root-to-leaf GEP witness is valid. Pointer-form objects
/// with explicit allocation bounds and compiler field ranges use the same
/// witness checks. Unbounded pointers additionally accept anchored free-dim
/// witnesses under the deployment's readable-pointee and lifecycle contract.
/// Allocator-discovered bounds add strict folds only after legacy matching.
const uint8_t *findPeriodAbsoluteAddress(
    LoadInst *LI, const Function &F, const GVPeriodMap &gvMap,
    const PeriodConstOffsetMap &periodConstFieldMap, PeriodArrayRegistry &reg,
    const DataLayout &DL, const EJitFreeDimAssumptions &Assumed,
    const PreservedPointerWitness *Witness, FoldSource *Source) {
  unsigned RejectionPriority = 0;
  auto Note = [&](const char *Reason, unsigned Priority = 1) {
    if (Witness && Witness->rejection &&
        (Priority > RejectionPriority ||
         (Priority == RejectionPriority && *Witness->rejection &&
          StringRef(Reason) < *Witness->rejection))) {
      *Witness->rejection = Reason;
      RejectionPriority = Priority;
    }
  };
  if (LI->isVolatile() || LI->isAtomic())
    return nullptr;
  TypeSize AccessTypeSize = DL.getTypeStoreSize(LI->getType());
  if (AccessTypeSize.isScalable() || !AccessTypeSize.getFixedValue())
    return nullptr;
  const uint64_t AccessSize = AccessTypeSize.getFixedValue();
  bool UsedAssumption = false;
  auto TargetValue = getAbsoluteTarget(LI->getPointerOperand(), DL, Assumed,
                                       &UsedAssumption, Witness);
  if (!TargetValue) {
    Note("unknown-address-expression");
    return nullptr;
  }
  const uintptr_t Target = static_cast<uintptr_t>(TargetValue->getZExtValue());
  if ((usesLocalFreeDim(LI->getPointerOperand(), Assumed) ||
       !Assumed.phiInputs.empty() || !Assumed.selectInputs.empty()) &&
      (Target % LI->getAlign().value() ||
       Target % DL.getABITypeAlign(LI->getType()).value())) {
    Note("witness-alignment-mismatch");
    return nullptr;
  }

  unsigned Matches = 0;
  const uint8_t *Candidate = nullptr;
  FoldSource CandidateSource, DiscoveredSource, LightweightSource;
  // Kept apart so a discovered match never overrides or makes ambiguous a
  // match that exists without an allocation lookup.
  unsigned DiscoveredMatches = 0;
  const uint8_t *DiscoveredCandidate = nullptr;
  SmallVector<uintptr_t, 4> LightweightBases;
  SmallVector<uintptr_t, 4> StrictBases;
  for (const auto &[GV, Info] : gvMap) {
    if (GV->getValueType()->isPointerTy()) {
      // Preserve the pre-existing constant-address path for pointer-valued
      // periods. It deliberately does not require the helper itself to carry
      // the consuming entry's lifecycle metadata: the pointer materialization
      // and the old absolute-address fold are also used through non-inlined
      // helpers. The lightweight witness path shares that lifecycle contract;
      // it does not invent a new entry metadata requirement for such helpers.
      const bool LegacyRoot = Witness && Witness->legacyPointerRoot == GV;
      if (DL.getPointerSize(0) != sizeof(void *))
        continue;
      void *PointerSlot = resolveBase(GV, Info, reg);
      if (!PointerSlot)
        continue;
      if (Witness && !reg.isWithinExplicitPointerBounds(
                         PointerSlot, reinterpret_cast<uintptr_t>(PointerSlot),
                         sizeof(void *), false)) {
        Note("explicit-pointer-slot-bounds", 2);
        continue;
      }
      void *Pointee = nullptr;
      std::memcpy(&Pointee, PointerSlot, sizeof(Pointee));
      const uintptr_t PointeeBase = reinterpret_cast<uintptr_t>(Pointee);
      unsigned CandidatePriority = 1;
      if (Witness) {
        bool Present = false;
        auto Layout = getPointerFieldLayout(*GV, Present);
        const auto &Instances = Witness->instances;
        auto Instance = llvm::find_if(Instances, [&](const auto &I) {
          return I.first == Info.periodName;
        });
        const bool Static = isStaticPeriodRoot(*GV, Info);
        if (Layout && (Static || Instance != Instances.end()) && PointeeBase &&
            Target >= PointeeBase &&
            (Target - PointeeBase) / Layout->Stride ==
                (Static ? 0 : Instance->second))
          CandidatePriority = 3;
      }
      const std::string Name = GV->getName().str();
      const auto *OwnBounds = reg.getPointerPeriodBounds(Name);
      // A named registration at this exact start identifies a distinct
      // object, even if it is adjacent to another object's one-past address.
      // Keep all containing/overlapping alias limits; an unregistered
      // one-past pointer still cannot borrow allocator or neighbor bounds.
      const bool OwnStart = OwnBounds && OwnBounds->base == Pointee;
      if (Witness && !reg.isWithinExplicitPointerBounds(
                         Pointee, Target, AccessSize, !OwnStart)) {
        Note("explicit-alias-bounds", CandidatePriority);
        continue;
      }
      const bool Explicit = OwnBounds;
      // Preserve existing constant-address matches before consulting discovery.
      // Explicit bounds always select strict checking, including on failure.
      if ((!Witness || LegacyRoot) && !Explicit && !UsedAssumption && PointeeBase &&
          Target >= PointeeBase) {
        const uint64_t FieldOffset = Target - PointeeBase;
        auto FieldIt = periodConstFieldMap.find(GV);
        if (FieldIt != periodConstFieldMap.end() &&
            llvm::is_contained(FieldIt->second, FieldOffset) &&
            AccessSize <= std::numeric_limits<uintptr_t>::max() - Target) {
          Candidate = reinterpret_cast<const uint8_t *>(Target);
          CandidateSource = {GV, PointeeBase};
          ++Matches;
          continue;
        }
      }

      // Discovery can also prove a nonzero constant element that the legacy
      // element-relative offset matcher missed. It grants no new lifecycle,
      // field-width or witness permissions: every strict check still applies.
      auto Bounds = reg.resolvePointerPeriodBounds(Name, Pointee);
      if (Explicit || Bounds) {
        StrictBases.push_back(PointeeBase);
        if (Bounds)
          StrictBases.push_back(reinterpret_cast<uintptr_t>(Bounds->base));
      }
      // A registered pointer slot selects no member. For the owning root's
      // legacy path, keep ordinary constant/lightweight witness semantics
      // instead of inventing an entry dimension for the object's period.
      if (Witness && !LegacyRoot) {
        bool Present = false;
        auto Layout = getPointerFieldLayout(*GV, Present);
        auto Instance = llvm::find_if(Witness->instances, [&](const auto &I) {
          return I.first == Info.periodName;
        });
        const bool Static = isStaticPeriodRoot(*GV, Info);
        if (!Layout) {
          Note("missing-or-invalid-pointer-layout");
          continue;
        }
        if ((!Static && Instance == Witness->instances.end()) || !PointeeBase ||
            Target < PointeeBase) {
          Note("untracked-pointer-element");
          continue;
        }
        if ((Target - PointeeBase) / Layout->Stride !=
            (Static ? 0 : Instance->second)) {
          auto Chain =
              collectAbsoluteGEPChain(LI->getPointerOperand(), DL, Assumed,
                                      Witness);
          if (Static || !Chain ||
              !matchesFlattenedPreservedRow(*Chain, Info.periodName,
                                            PointeeBase, Target, Layout->Stride,
                                            AccessSize, DL, Assumed, Witness)) {
            Note("untracked-pointer-element");
            continue;
          }
        }
      }
      uint64_t Relative = 0;
      const char *Rejection = nullptr;
      if (!Bounds && !Explicit && (UsedAssumption || Witness)) {
        Rejection = checkLightweightPointerWitness(
            *GV, Info.periodName, LI, PointeeBase, Target, AccessSize,
            periodConstFieldMap, DL, Assumed, Witness);
        if (!Rejection) {
          LightweightBases.push_back(PointeeBase);
          LightweightSource = {GV, PointeeBase};
          continue;
        }
      } else if (!Bounds)
        Rejection = "unknown-bounds";
      else if (Pointee != Bounds->base)
        Rejection = "stale-pointer-base";
      else if (!hasAbsoluteAddressContract(F, Info.periodName))
        Rejection = "missing-entry-contract";
      else if (!absoluteRangeContains(PointeeBase, Bounds->size, Target,
                                      AccessSize, Relative))
        Rejection = "access-out-of-bounds";
      else if (!absoluteGEPChainFitsObject(LI->getPointerOperand(), DL, Assumed,
                                           PointeeBase, Bounds->size, Witness))
        Rejection = "invalid-gep-witness";
      else if (!boundedPointerFieldAuthorized(*GV, Bounds->size, Relative,
                                              AccessSize))
        Rejection = "layout-or-field-unauthorized";
      if (Rejection) {
        // This is a candidate rejection, not the result for the entire load:
        // another registered object may still be its unique authorized match.
        Note(Rejection, CandidatePriority);
        if (!Witness)
          EJIT_DIAG_VERBOSE("pointer-period candidate rejected fn=%s gv=%s "
                          "period=%s reason=%s",
                          F.getName().str().c_str(), Name.c_str(),
                          Info.periodName.c_str(), Rejection);
        continue;
      }
      if (Explicit) {
        Candidate = reinterpret_cast<const uint8_t *>(Target);
        CandidateSource = {GV, PointeeBase};
        ++Matches;
      } else {
        DiscoveredCandidate = reinterpret_cast<const uint8_t *>(Target);
        DiscoveredSource = {GV, PointeeBase};
        ++DiscoveredMatches;
      }
      continue;
    }

    // New absolute-address witness folding is only enabled when the
    // consuming function carries the complete entry/period contract. This is
    // intentionally separate from the legacy pointer branch above.
    if (!hasAbsoluteAddressContract(F, Info.periodName))
      continue;

    auto Object = getRegisteredNonPointerObject(GV, Info, reg, DL);
    if (!Object)
      continue;
    uint64_t Relative = 0;
    const uintptr_t ObjectBase = reinterpret_cast<uintptr_t>(Object->base);
    if (!absoluteRangeContains(ObjectBase, Object->size, Target, AccessSize,
                               Relative) ||
        !absoluteGEPChainFitsObject(LI->getPointerOperand(), DL, Assumed,
                                    ObjectBase, Object->size, Witness) ||
        !absoluteFieldAuthorized(GV, Info, periodConstFieldMap, Relative,
                                 AccessSize, DL))
      continue;
    if (Witness && Info.isArray) {
      auto Instance = llvm::find_if(Witness->instances, [&](const auto &I) {
        return I.first == Info.periodName;
      });
      auto *AT = cast<ArrayType>(GV->getValueType());
      if (Instance == Witness->instances.end() ||
          !llvm::ejit::detail::fitsPreservedElement(
              Relative, AccessSize,
              DL.getTypeAllocSize(AT->getElementType()).getFixedValue(),
              Info.arraySize, Instance->second))
        continue;
    }
    Candidate = reinterpret_cast<const uint8_t *>(Target);
    CandidateSource = {GV, 0};
    ++Matches;
  }

  // The contract is a unique eligible registration, not unique physical
  // storage. Physically overlapping bytes are safe to use only when every
  // other registration is ineligible for this consuming entry's lifecycle and
  // authorized field; that alias/lifetime precondition is what prevents an
  // arbitrary map entry from winning. Cross-lifecycle or otherwise eligible
  // overlap remains ambiguous.
  if (!Matches && DiscoveredMatches == 1) {
    if (Source)
      *Source = DiscoveredSource;
    return DiscoveredCandidate;
  }
  // Existing strict/legacy winners keep their precedence. A second global
  // name must not rescue strict rejection of the same pointer allocation.
  if (!Matches && !DiscoveredMatches && !LightweightBases.empty()) {
    for (uintptr_t Base : LightweightBases)
      if (llvm::is_contained(StrictBases, Base)) {
        Note("strict-pointer-alias", 4);
        if (!Witness)
          EJIT_DIAG_VERBOSE("period absolute load rejected fn=%s "
                          "reason=strict-pointer-alias",
                          F.getName().str().c_str());
        return nullptr;
      }
    if (LightweightBases.size() == 1) {
      if (!Witness)
        EJIT_DIAG_VERBOSE("period absolute load folded fn=%s "
                        "reason=lightweight-anchored-element-witness",
                        F.getName().str().c_str());
      if (Source)
        *Source = LightweightSource;
      return reinterpret_cast<const uint8_t *>(Target);
    }
    Note("ambiguous-lightweight-registration", 4);
    if (!Witness)
      EJIT_DIAG_VERBOSE("period absolute load rejected fn=%s "
                      "reason=ambiguous-lightweight-registration matches=%zu",
                      F.getName().str().c_str(), LightweightBases.size());
  }
  if (Matches > 1 || (!Matches && DiscoveredMatches > 1)) {
    Note("ambiguous-registration", 4);
    if (!Witness)
      EJIT_DIAG_VERBOSE("period absolute load rejected fn=%s "
                      "reason=ambiguous-registration matches=%u discovered=%u",
                      F.getName().str().c_str(), Matches, DiscoveredMatches);
  }
  if (Matches != 1)
    return nullptr;
  if (Source)
    *Source = CandidateSource;
  return Candidate;
}

Constant *tryReplacePeriodAbsoluteAddress(
    LoadInst *LI, const Function &F, const GVPeriodMap &gvMap,
    const PeriodConstOffsetMap &periodConstFieldMap, PeriodArrayRegistry &reg,
    const DataLayout &DL, const EJitFreeDimAssumptions &Assumed,
    const PreservedPointerWitness *Witness, FoldSource *Source) {
  const uint8_t *Address = findPeriodAbsoluteAddress(
      LI, F, gvMap, periodConstFieldMap, reg, DL, Assumed, Witness, Source);
  if (!Address)
    return nullptr;
  return Witness
             ? readPreservedConstant(
                   Address, DL.getTypeStoreSize(LI->getType()).getFixedValue(),
                   0, LI->getType(), DL)
             : createConstantFromMemory(Address, LI->getType(), DL);
}

Constant *tryReplaceBoundPointer(LoadInst *LI, const uint8_t *Data,
                                        uint32_t Size,
                                        const AssumedArgMap &BoundArguments,
                                        const DataLayout &DL,
                                        const EJitFreeDimAssumptions &Assumed) {
  if (!Data || !Size)
    return nullptr;
  auto Offset = getBoundPointerOffset(LI->getPointerOperand(), BoundArguments,
                                      DL, Assumed);
  TypeSize AccessSize = DL.getTypeStoreSize(LI->getType());
  if (!Offset || AccessSize.isScalable() || *Offset > Size ||
      AccessSize.getFixedValue() > Size - *Offset)
    return nullptr;
  if (usesLocalFreeDim(LI->getPointerOperand(), Assumed)) {
    uintptr_t Address = reinterpret_cast<uintptr_t>(Data + *Offset);
    if (Address % LI->getAlign().value() ||
        Address % DL.getABITypeAlign(LI->getType()).value())
      return nullptr;
  }
  return createConstantFromMemory(Data + *Offset, LI->getType(), DL);
}

//===----------------------------------------------------------------------===//
// Load replacement helpers — one per access pattern
//===----------------------------------------------------------------------===//

/// Is a byte offset derived from a free-dim witness inside \p GV's object?
///
/// The declared type of the AOT global is the extent the source could legally
/// index; a witness-derived offset outside it is not an address the program
/// would ever have formed. Unsized types cannot be checked, so they are
/// refused: this guard only ever runs when an assumption was used, where
/// refusing costs an optimization and accepting risks reading unrelated memory
/// (or faulting during specialization).
static bool offsetFitsInObject(const GlobalVariable *GV, uint64_t ByteOffset,
                               Type *AccessTy, const DataLayout &DL) {
  Type *ValueTy = GV->getValueType();
  if (!ValueTy || !ValueTy->isSized())
    return false;
  TypeSize ObjSize = DL.getTypeAllocSize(ValueTy);
  TypeSize AccessSize = DL.getTypeStoreSize(AccessTy);
  if (ObjSize.isScalable() || AccessSize.isScalable())
    return false;
  const uint64_t Obj = ObjSize.getFixedValue();
  const uint64_t Access = AccessSize.getFixedValue();
  // Written so a wrapped-negative ByteOffset fails rather than overflows.
  return Access <= Obj && ByteOffset <= Obj - Access;
}

/// Pattern 1: load directly from a GlobalVariable (scalar static variable).
Constant *
tryReplaceDirectGV(LoadInst *LI, const GlobalVariable *GV,
                   const GVPeriodMap &gvMap, PeriodArrayRegistry &reg,
                   const DataLayout &DL) {
  auto it = gvMap.find(GV);
  if (it == gvMap.end())
    return nullptr;

  void *base = resolveBase(GV, it->second, reg);
  if (!base)
    return nullptr;

  return createConstantFromMemory(base, LI->getType(), DL);
}

// Local witnesses use the checked pointer-index evaluator, not the legacy
// int64 offset helper: intermediate inbounds steps and pointer arithmetic must
// be valid too, even when the final address happens to be inside the object.
static Constant *tryReplaceLocalWitnessGEP(
    LoadInst *LI, const Value *Ptr, const GlobalVariable *GV,
    const GVPeriodInfo &Info, const PeriodConstOffsetMap &Fields,
    PeriodArrayRegistry &Registry, const DataLayout &DL,
    const EJitFreeDimAssumptions &Assumed, std::optional<uint8_t> KnownCell) {
  auto Fail = [&](const char *Reason) -> Constant * {
    EJIT_DIAG_DEBUG("local-free-dim missed fn=%s reason=%s",
                    LI->getFunction()->getName().str().c_str(), Reason);
    return nullptr;
  };
  if (!hasAbsoluteAddressContract(*LI->getFunction(), Info.periodName))
    return Fail("lifecycle-untracked");
  auto Object = getRegisteredNonPointerObject(GV, Info, Registry, DL);
  if (!Object)
    return Fail("witness-extent-or-registration-unavailable");
  SmallVector<const GEPOperator *, 8> Chain;
  const Value *Root = Ptr;
  while (Root != GV) {
    Root = Root->stripPointerCasts();
    if (Root == GV)
      break;
    auto *GEP = dyn_cast<GEPOperator>(Root);
    if (!GEP || Chain.size() == 16)
      return Fail("unsupported-address-chain");
    Chain.push_back(GEP);
    Root = GEP->getPointerOperand();
  }
  const uintptr_t Base = reinterpret_cast<uintptr_t>(Object->base);
  uintptr_t SelectedBase = Base;
  uint64_t SelectedSize = Object->size;
  if (Info.isArray) {
    auto *Array = dyn_cast<ArrayType>(GV->getValueType());
    const GEPOperator *RootGEP = Chain.empty() ? nullptr : Chain.back();
    std::optional<APInt> Cell;
    if (KnownCell) {
      Cell = APInt(64, *KnownCell);
    } else {
      if (!Array || !RootGEP || RootGEP->getSourceElementType() != Array ||
          RootGEP->getNumIndices() < 2 ||
          !match(RootGEP->getOperand(1), m_Zero()) ||
          usesLocalFreeDim(RootGEP->getOperand(2), Assumed))
        return Fail("untracked-cell-identity");
      Cell = evalWithAssumed(RootGEP->getOperand(2), Assumed, 0);
    }
    TypeSize Stride = DL.getTypeAllocSize(Array->getElementType());
    if (!Cell || Cell->isNegative() || Cell->getActiveBits() > 64 ||
        Cell->getZExtValue() >= Array->getNumElements() || Stride.isScalable())
      return nullptr;
    SelectedSize = Stride.getFixedValue();
    if (Object->size > std::numeric_limits<uintptr_t>::max() - Base)
      return nullptr;
    SelectedBase += Cell->getZExtValue() * SelectedSize;
  }
  APInt Current(sizeof(uintptr_t) * 8, Base);
  for (const GEPOperator *GEP : llvm::reverse(Chain)) {
    SmallVector<APInt, 4> Intermediate;
    bool NonZero = false;
    auto Offset = computeAbsoluteGEPOffset(GEP, DL, Assumed, &Current,
                                           &Intermediate, &NonZero);
    if (!Offset)
      return nullptr;
    if (GEP->isInBounds() && NonZero) {
      if (!absoluteAddressInObject(Current, Base, Object->size))
        return nullptr;
      for (const APInt &Address : Intermediate)
        if (!absoluteAddressInObject(Address, Base, Object->size))
          return nullptr;
    }
    Current += *Offset;
  }
  TypeSize Size = DL.getTypeStoreSize(LI->getType());
  if (Size.isScalable())
    return nullptr;
  uintptr_t Target = Current.getZExtValue();
  uint64_t Relative = 0;
  if (Target % LI->getAlign().value() ||
      Target % DL.getABITypeAlign(LI->getType()).value() ||
      !absoluteRangeContains(Base, Object->size, Target, Size.getFixedValue(),
                             Relative) ||
      !absoluteFieldAuthorized(GV, Info, Fields, Relative, Size.getFixedValue(),
                               DL))
    return Fail("invalid-witness-field-range-or-alignment");
  uint64_t WithinElement = 0;
  if (!absoluteRangeContains(SelectedBase, SelectedSize, Target,
                             Size.getFixedValue(), WithinElement) &&
      !(Info.isArray && KnownCell &&
        matchesFlattenedRow(Chain, nullptr, *KnownCell, Relative, SelectedSize,
                            Size.getFixedValue(), DL, Assumed,
                            EJitFreeDimAssumptions(), Object->size)))
    return Fail("untracked-cell-identity");
  return createConstantFromMemory(reinterpret_cast<const void *>(Target),
                                  LI->getType(), DL);
}

/// Pattern 2: load via a GEP chain rooted at a GlobalVariable.
/// e.g. @g_cellCfg → GEP 0, idx → GEP 0, fieldIdx → load
Constant *
tryReplaceDirectGEP(LoadInst *LI, const Value *PtrOp, const GVPeriodMap &gvMap,
                    const PeriodConstOffsetMap &Fields, PeriodArrayRegistry &reg,
                    const DataLayout &DL, const EJitFreeDimAssumptions &Assumed,
                    const StringMap<uint8_t> *LocalPeriods) {
  const GlobalVariable *GV = findRootGV(PtrOp);
  if (!GV)
    return nullptr;

  auto it = gvMap.find(GV);
  if (it == gvMap.end())
    return nullptr;

  if (usesLocalFreeDim(PtrOp, Assumed)) {
    std::optional<uint8_t> Cell;
    if (LocalPeriods &&
        hasAbsoluteAddressContract(*LI->getFunction(), it->second.periodName)) {
      auto P = LocalPeriods->find(it->second.periodName);
      if (P != LocalPeriods->end())
        Cell = P->second;
    }
    return tryReplaceLocalWitnessGEP(LI, PtrOp, GV, it->second, Fields, reg,
                                     DL, Assumed, Cell);
  }

  bool UsedAssumption = false;
  auto byteOffset = accumulateFullOffset(DL, PtrOp, Assumed, &UsedAssumption);
  if (!byteOffset)
    return nullptr;

  // An offset the source computed is in bounds by construction. One computed
  // at the witness is not: ejit_free_dim asserts that the marked fields hold
  // the same value for every value the parameter takes, which says nothing
  // about whether the witness is itself a value the parameter takes. For
  // `arr[slot - 1]` with slot in 1..5 every valid element may agree while the
  // witness names arr[-1] -- a negative offset, which arrives here as a huge
  // unsigned and would read whatever precedes the object. Require the whole
  // access to lie inside the object before trusting the address.
  if (UsedAssumption && !offsetFitsInObject(GV, *byteOffset, LI->getType(), DL))
    return nullptr;

  void *base = resolveBase(GV, it->second, reg);
  if (!base)
    return nullptr;

  auto *fieldAddr = static_cast<const uint8_t *>(base) + *byteOffset;
  return createConstantFromMemory(fieldAddr, LI->getType(), DL);
}

/// Upper bound on the GEPs and pointer loads resolveIndirectAddress walks
/// through for one access.
static constexpr unsigned kMaxIndirectWalkDepth = 16;

struct IndirectAddress {
  const uint8_t *addr;
  unsigned reads; // pointer loads followed to reach addr
};

/// Resolve the runtime address \p Ptr denotes by walking from the access back
/// to a period GlobalVariable, then reading every pointer on the way down.
///
/// The first pointer read out of the period global needs no marker: for a
/// pointer-form period that slot is the period object itself. Every read past
/// it must be a period_const load, since only a period_const pointer is promised not
/// to change within the period. A null pointer ends the walk.
static std::optional<IndirectAddress>
resolveIndirectAddress(const Value *Ptr, const GVPeriodMap &gvMap,
                       PeriodArrayRegistry &reg, const DataLayout &DL,
                       unsigned Depth = 0) {
  if (Depth >= kMaxIndirectWalkDepth)
    return std::nullopt;
  Ptr = Ptr->stripPointerCasts();

  if (auto *GV = dyn_cast<GlobalVariable>(Ptr)) {
    auto It = gvMap.find(GV);
    // Pointer materialization exposes the strict absolute-address path on
    // the next pass. Do not bypass its bounds/field checks here.
    if (It == gvMap.end() || reg.getPointerPeriodBounds(GV->getName().str()))
      return std::nullopt;
    void *Base = resolveBase(GV, It->second, reg);
    if (!Base)
      return std::nullopt;
    return IndirectAddress{static_cast<const uint8_t *>(Base), 0};
  }

  if (auto *GEP = dyn_cast<GEPOperator>(Ptr)) {
    auto Base = resolveIndirectAddress(GEP->getPointerOperand(), gvMap, reg,
                                       DL, Depth + 1);
    if (!Base)
      return std::nullopt;
    // See tryReplaceIndirect for why no free-dim assumption is used.
    auto Off = computeGEPOffset(GEP, DL, EJitFreeDimAssumptions());
    if (!Off)
      return std::nullopt;
    Base->addr += *Off;
    return Base;
  }

  auto *Load = dyn_cast<LoadInst>(Ptr);
  if (!Load || Load->isVolatile() || Load->isAtomic() ||
      DL.getPointerSize(Load->getType()->getPointerAddressSpace()) !=
          sizeof(void *))
    return std::nullopt;
  auto Slot = resolveIndirectAddress(Load->getPointerOperand(), gvMap, reg, DL,
                                     Depth + 1);
  if (!Slot || (Slot->reads && !Load->hasMetadata(MD_EJIT_PERIOD_CONST)))
    return std::nullopt;
  void *Pointee = nullptr;
  std::memcpy(&Pointee, Slot->addr, sizeof(Pointee));
  if (!Pointee)
    return std::nullopt;
  return IndirectAddress{static_cast<const uint8_t *>(Pointee),
                         Slot->reads + 1};
}

/// Pattern 3: load through one or more pointers — a pointer read from a GV,
/// optionally followed by period_const pointer fields, then a GEP into the
/// pointed-to data.
/// e.g. %p = load ptr, ptr @g_pCfg → %q = load ptr, (GEP %p), !ejit.period_const
///      → load (GEP %q), !ejit.period_const
Constant *
tryReplaceIndirect(LoadInst *LI, const Value *PtrOp,
                   const GVPeriodMap &gvMap, PeriodArrayRegistry &reg,
                   const DataLayout &DL) {
  // Deliberately takes no AssumedArgMap. The base here is a pointer read out
  // of a global at compile time, so the pointee's extent is unknown and a
  // witness-derived offset cannot be bounds checked the way
  // tryReplaceDirectGEP bounds one. Declining the assumption is the
  // conservative half of that trade: a constant index still resolves exactly
  // as before, and no address the program may never form is dereferenced.
  auto Field = resolveIndirectAddress(PtrOp, gvMap, reg, DL);
  if (!Field || !Field->reads)
    return nullptr;
  return createConstantFromMemory(Field->addr, LI->getType(), DL);
}

//===----------------------------------------------------------------------===//
// Bounded PHI witness comparison
//===----------------------------------------------------------------------===//

bool collectPhiWitnesses(
    const Value *V, SmallPtrSetImpl<const Value *> &Active,
    SmallPtrSetImpl<const Value *> &Visited,
    SmallVectorImpl<const PHINode *> &Phis, unsigned &Witnesses,
    unsigned Depth, bool AllowPointerPhis,
    SmallVectorImpl<const SelectInst *> *Selects) {
  if (Depth > kMaxAssumedEvalDepth)
    return false;
  // A local free-dim call is a value boundary. In particular, do not inspect
  // its initializer and accidentally authorize an unmarked sibling input.
  // InstCombine may sink branch-local pointer loads below a PHI of their
  // registered slots. Follow only simple pointer loads to retain that witness;
  // scalar loads and local free-dim calls remain value boundaries.
  if (const auto *LI = dyn_cast<LoadInst>(V)) {
    if (AllowPointerPhis && LI->isSimple() && LI->getType()->isPointerTy())
      return collectPhiWitnesses(LI->getPointerOperand(), Active, Visited, Phis,
                                 Witnesses, Depth + 1, AllowPointerPhis, Selects);
    return true;
  }
  if (isa<Constant, Argument, CallBase>(V))
    return true;
  if (Visited.contains(V))
    return true;
  if (Visited.size() + Active.size() >= kMaxPhiWitnessNodes ||
      !Active.insert(V).second)
    return false;
  const auto *I = dyn_cast<Instruction>(V);
  if (!I)
    return false;
  if (const auto *PN = dyn_cast<PHINode>(I)) {
    unsigned Count = PN->getNumIncomingValues();
    if ((!PN->getType()->isIntegerTy() &&
         !(AllowPointerPhis && PN->getType()->isPointerTy())) || !Count ||
        Count > kMaxPhiWitnesses / Witnesses)
      return false;
    // A backedge operand belongs to the previous iteration, not the current
    // predecessor choice. This evaluator only models acyclic PHI witnesses.
    for (const BasicBlock *Incoming : PN->blocks())
      if (isPotentiallyReachable(PN->getParent(), Incoming))
        return false;
    Witnesses *= Count;
    Phis.push_back(PN);
  }
  if (const auto *SI = dyn_cast<SelectInst>(I); SI && Selects) {
    if (!SI->getCondition()->getType()->isIntegerTy(1) ||
        (!SI->getType()->isIntegerTy() &&
         !(AllowPointerPhis && SI->getType()->isPointerTy())))
      return false;
    bool NewCondition = llvm::none_of(*Selects, [&](const SelectInst *Other) {
      return Other->getCondition() == SI->getCondition();
    });
    if (NewCondition) {
      if (Witnesses > kMaxPhiWitnesses / 2)
        return false;
      Witnesses *= 2;
    }
    Selects->push_back(SI);
    // The condition is a choice, not another address expression. Enumerate
    // its two arms without borrowing free-dim facts to discard a live arm.
    for (const Value *Arm : {SI->getTrueValue(), SI->getFalseValue()})
      if (!collectPhiWitnesses(Arm, Active, Visited, Phis, Witnesses,
                               Depth + 1, AllowPointerPhis, Selects))
        return false;
    Active.erase(V);
    Visited.insert(V);
    return true;
  }
  for (const Use &Op : I->operands())
    if (!collectPhiWitnesses(Op.get(), Active, Visited, Phis, Witnesses,
                             Depth + 1, AllowPointerPhis, Selects))
      return false;
  Active.erase(V);
  Visited.insert(V);
  return true;
}

Constant *tryReplacePhiWitness(
    LoadInst *LI, const GVPeriodMap &Globals, const PeriodConstOffsetMap &Fields,
    PeriodArrayRegistry &Registry, const DataLayout &DL,
    const EJitFreeDimAssumptions &Assumed,
    const StringMap<uint8_t> *LocalPeriods, FoldSource *Source,
    EJitFreeDimAssumptions *EffAssumed) {
  if (!LI->isSimple() || !LI->getType()->isIntegerTy() ||
      LI->getType()->getIntegerBitWidth() > 64)
    return nullptr;
  SmallPtrSet<const Value *, 16> Active, Visited;
  SmallVector<const PHINode *, 4> Phis;
  SmallVector<const SelectInst *, 4> Selects;
  unsigned Witnesses = 1;
  if (!collectPhiWitnesses(LI->getPointerOperand(), Active, Visited, Phis,
                           Witnesses, 0, true, &Selects) ||
      (Phis.empty() && Selects.empty()))
    return nullptr;

  SmallVector<const Value *, 4> Conditions;
  for (const SelectInst *SI : Selects)
    if (!llvm::is_contained(Conditions, SI->getCondition()))
      Conditions.push_back(SI->getCondition());

  const GlobalVariable *GV = findRootGV(LI->getPointerOperand());
  auto Global = Globals.find(GV);
  std::optional<uint8_t> Cell;
  if (GV && Global != Globals.end() && LocalPeriods) {
    auto P = LocalPeriods->find(Global->second.periodName);
    if (P != LocalPeriods->end())
      Cell = P->second;
  }
  EJitFreeDimAssumptions Selected = Assumed;
  Constant *Common = nullptr;
  // Enumerate a bounded superset of feasible edges. This may reject an
  // infeasible combination, but never infer equality from only one path.
  for (unsigned N = 0; N < Witnesses; ++N) {
    unsigned Choice = N;
    for (const PHINode *PN : Phis) {
      unsigned Count = PN->getNumIncomingValues();
      Selected.phiInputs[PN] = PN->getIncomingValue(Choice % Count);
      Choice /= Count;
    }
    // InstCombine can turn a pointer PHI into a select. Keep pointer and
    // offset selects with the same condition correlated, and check both
    // arms even if free_dim supplied a scalar witness for the condition.
    for (const Value *Condition : Conditions) {
      bool TrueArm = Choice % 2;
      Choice /= 2;
      for (const SelectInst *SI : Selects)
        if (SI->getCondition() == Condition)
          Selected.selectInputs[SI] =
              TrueArm ? SI->getTrueValue() : SI->getFalseValue();
    }
    FoldSource WitnessSource;
    Constant *C = tryReplacePeriodAbsoluteAddress(
        LI, *LI->getFunction(), Globals, Fields, Registry, DL, Selected,
        /*Witness=*/nullptr, Source ? &WitnessSource : nullptr);
    if (C && Source)
      *Source = WitnessSource;
    if (!C && GV && Global != Globals.end()) {
      C = tryReplaceLocalWitnessGEP(LI, LI->getPointerOperand(), GV,
                                    Global->second, Fields, Registry, DL,
                                    Selected, Cell);
      if (C && Source)
        *Source = {GV, 0};
    }
    if (!C || (Common && Common != C)) {
      EJIT_DIAG_DEBUG("phi-witness missed fn=%s reason=%s",
                      LI->getFunction()->getName().str().c_str(),
                      C ? "different-incoming-values" : "unresolved-incoming");
      return nullptr;
    }
    Common = C;
  }
  // Every feasible edge agreed on Common, so the last witness's PHI binding
  // is a valid evaluation context for the verifier's residue enumeration.
  if (EffAssumed)
    *EffAssumed = Selected;
  EJIT_DIAG_DEBUG("phi-witness folded fn=%s witnesses=%u",
                  LI->getFunction()->getName().str().c_str(), Witnesses);
  return Common;
}

//===----------------------------------------------------------------------===//
// Public interface
//===----------------------------------------------------------------------===//

#ifdef EJIT_DIAG_ENABLE
/// Classify why a period_const load was NOT replaced by any pattern, for
/// diagnostics. One EJIT_DIAG line per failed load. Reasons:
///   no-root-gv        — pointer not rooted at a GlobalVariable
///   (opaque/indirect) gv-not-in-map     — root GV has no ejit.metadata (not a
///   period var) base-unresolved   — GV is a period var but not registered at
///   runtime non-const-offset  — GEP index not folded to a constant
///   witness-out-of-bounds — folded only via an ejit_free_dim witness, and that
///                     address lies outside the object (see
///                     tryReplaceDirectGEP)
///   unsupported-type  — createConstantFromMemory cannot build the load type

#ifdef EJIT_ASAN
namespace {
// Widest remainder domain a watch may enumerate; the per-residue sticky
// record arrays in EJitAsanWatch are sized to this.
constexpr unsigned MaxAsanResidues = EJitAsanWatch::MaxResidues;

// A single free dim may appear repeatedly, but only behind the same urem.
// Do not extrapolate the zero witness into a runtime-dependent raw index.
struct VerifyDomain {
  const Value *slot = nullptr;
  unsigned modulus = 1;
  uint8_t arg = 0xFF; // driving free-dim parameter index; 0xFF = constant
  SmallPtrSet<const Value *, 32> visited;

  bool collect(const Value *V, const EJitFreeDimAssumptions &Assumed,
               unsigned Depth = 0, bool AllowArgs = false) {
    if (isa<Constant>(V))
      return true;
    if (Depth > kMaxAssumedEvalDepth || visited.size() >= 64)
      return false;
    if (!visited.insert(V).second)
      return true;
    // A PHI bound in Assumed.phiInputs stands for its bound incoming value
    // under the witness the fold proved — the same binding evalWithAssumed
    // resolves when evaluating trial addresses. Recurse on the binding so a
    // phi-witness fold keeps its residue domain; an unbound PHI stays
    // non-enumerable, like a Load or Call below.
    if (const auto *PN = dyn_cast<PHINode>(V)) {
      auto It = Assumed.phiInputs.find(PN);
      return It != Assumed.phiInputs.end() &&
             collect(It->second, Assumed, Depth + 1, AllowArgs);
    }
    auto *Op = dyn_cast<Operator>(V);
    if (!Op) {
      // Bound-pointer capture only: a bare Argument outside Assumed.values is
      // a bound-argument leaf whose runtime value is fixed for this
      // specialization — nothing to enumerate, so the domain stays valid.
      return AllowArgs && isa<Argument>(V);
    }
    if (Assumed.values.contains(V) || isa<LoadInst, CallBase>(V))
      return false;
    if (Op->getOpcode() == Instruction::URem &&
        Assumed.values.contains(Op->getOperand(0))) {
      auto *Mod = dyn_cast<ConstantInt>(Op->getOperand(1));
      if (!Mod || Mod->getValue().getLimitedValue() < 2 ||
          Mod->getValue().getLimitedValue() > MaxAsanResidues)
        return false;
      unsigned M = Mod->getZExtValue();
      if (slot && (slot != Op->getOperand(0) || modulus != M))
        return false;
      slot = Op->getOperand(0);
      modulus = M;
      // Report which function parameter drives the index: the free-dim value
      // is either the argument itself or a local marker wrapping it.
      auto *A = dyn_cast<Argument>(slot);
      if (!A)
        if (auto *Call = dyn_cast<CallInst>(slot))
          if (Call->arg_size() == 1)
            A = dyn_cast<Argument>(Call->getArgOperand(0));
      arg = A ? static_cast<uint8_t>(A->getArgNo()) : 0xFF;
      return true;
    }
    for (const Use &U : Op->operands())
      // Propagate AllowArgs: a bound-pointer capture walks GEP chains down
      // to the bound ARGUMENT leaf, which is only accepted as a fixed leaf
      // under AllowArgs — dropping it here rejected every nonzero-offset
      // bound fold's domain as unsupported.
      if (!collect(U.get(), Assumed, Depth + 1, AllowArgs))
        return false;
    return true;
  }
};

std::optional<uint64_t> verifyBits(Constant *C) {
  if (auto *Int = dyn_cast<ConstantInt>(C))
    return Int->getBitWidth() <= 64 ? std::optional(Int->getZExtValue())
                                    : std::nullopt;
  if (isa<ConstantPointerNull>(C))
    return 0;
  if (auto *Expr = dyn_cast<ConstantExpr>(C))
    if (Expr->getOpcode() == Instruction::IntToPtr)
      return verifyBits(Expr->getOperand(0));
  return std::nullopt;
}
} // namespace

void captureAsan(EJitAsanCapture &Capture, LoadInst &LI,
                 Constant *Frozen, FoldSource Source, bool Absolute,
                 const GVPeriodMap &Periods, PeriodArrayRegistry &Reg,
                 const DataLayout &DL,
                 const EJitFreeDimAssumptions &Assumed) {
  auto It = Periods.find(Source.global);

  auto Uncovered = [&](const char *Reason) {
    ++Capture.uncovered;
    EJIT_DIAG_VERBOSE("[EJIT-ASAN] uncovered fn=%s reason=%s",
                      LI.getFunction()->getName().str().c_str(), Reason);
  };
  if (It == Periods.end())
    return Uncovered("no-shared-period-source");
  if (Capture.watches.size() >= EJitAsanCapture::MaxWatches) {
    ++Capture.dropped;
    return;
  }
  auto Expected = verifyBits(Frozen);
  auto *Ty = LI.getType();
  unsigned Width = Ty->isIntegerTy() ? Ty->getIntegerBitWidth() :
                   Ty->isPointerTy() ? DL.getPointerTypeSizeInBits(Ty) : 0;
  if (!Expected || LI.isAtomic() || LI.isVolatile() ||
      (Width != 1 && Width != 8 && Width != 16 && Width != 32 && Width != 64))
    return Uncovered("unsupported-load-type");
  const unsigned Size = (Width + 7) / 8;
  const auto *GV = Source.global;
  if (GV->isThreadLocal() || LI.getPointerAddressSpace() != 0)
    return Uncovered("non-shared-address-space");
  const auto &Info = It->second;
  uintptr_t Base = 0;
  uint64_t Extent = 0;
  EJitAsanWatch Watch;
  Watch.function = LI.getFunction()->getName().take_front(128).str();
  Watch.object = GV->getName().take_front(128).str();
  Watch.period = It->second.periodName;
  Watch.width = Width;
  Watch.littleEndian = DL.isLittleEndian();
  Watch.expected = *Expected;

  if (GV->getValueType()->isPointerTy()) {
    uintptr_t Slot = reinterpret_cast<uintptr_t>(resolveBase(GV, Info, Reg));
    if (!Slot || Slot % alignof(uintptr_t))
      return Uncovered("invalid-pointer-slot");
    if (!Absolute && LI.getPointerOperand()->stripPointerCasts() == GV &&
        Size == sizeof(uintptr_t)) {
      Watch.rootValue = true;
      // The compared member is the pointer slot itself.
      Watch.objectBase = Slot;
      Watch.addresses.push_back(Slot);
      Capture.watches.push_back(std::move(Watch));
      return;
    }
    // A shared pointer slot alone gives neither object bounds nor lifetime.
    // Read the pointee only if the existing registration pins an extent.
    const auto *Bounds = Reg.getPointerPeriodBounds(GV->getName().str());
    if (!Absolute || !Source.pointee || !Bounds ||
        reinterpret_cast<uintptr_t>(Bounds->base) != Source.pointee)
      return Uncovered("unknown-or-stale-pointee-extent");
    Watch.rootSlot = Slot;
    Watch.expectedRoot = Source.pointee;
    Base = Source.pointee;
    Extent = Bounds->size;
  } else {
    auto Object = getRegisteredNonPointerObject(GV, Info, Reg, DL);
    if (!Object || resolveBase(GV, Info, Reg) != Object->base)
      return Uncovered("unconfirmed-object-extent");
    Base = reinterpret_cast<uintptr_t>(Object->base);
    Extent = Object->size;
  }

  VerifyDomain Domain;
  const auto *Ptr = LI.getPointerOperand();
  if (!Domain.collect(Ptr, Assumed))
    return Uncovered("unsupported-index-domain");
  Watch.freeArg = Domain.arg;
  // The report row's offset is relative to this base: the registered
  // object/array base for value folds, the pointee base for fields behind a
  // shared pointer (changed-root rows re-pin to the slot at print time).
  Watch.objectBase = Base;
  auto Trial = Assumed;
  for (unsigned R = 0; R < Domain.modulus; ++R) {
    if (Domain.slot)
      Trial.values[Domain.slot] = R;
    uintptr_t Address;
    if (Absolute) {
      auto Target = getAbsoluteTarget(Ptr, DL, Trial);
      if (!Target)
        return Uncovered("invalid-residue-address");
      Address = static_cast<uintptr_t>(Target->getZExtValue());
    } else {
      auto Offset = accumulateFullOffset(DL, Ptr, Trial);
      if (!Offset || *Offset > std::numeric_limits<uintptr_t>::max() - Base)
        return Uncovered("invalid-residue-offset");
      Address = Base + *Offset;
    }
    uint64_t Relative;
    if (Address % Size ||
        !absoluteRangeContains(Base, Extent, Address, Size, Relative))
      return Uncovered("residue-out-of-bounds-or-unaligned");
    Watch.addresses.push_back(Address);
  }
  Capture.watches.push_back(std::move(Watch));
}

// Bound-pointer capture (slice-2 extension): a fold of a borrowed
// bound-pointer pointee. Product discipline: a bound pointee is heap memory
// whose lifetime spans the active specialization version (a stack address
// would be reused after return and produce false mismatches). The report row
// pins the member with object=bound@<rawPtr> offset=<bytes> and kind=bound;
// a runtime-borrowed buffer has no source symbol to name.
void captureBoundAsan(EJitAsanCapture &Capture, LoadInst &LI,
                      Constant *Frozen, const uint8_t *Data,
                      uint32_t DataSize, StringRef PeriodName,
                      const AssumedArgMap &BoundArguments,
                      const DataLayout &DL,
                      const EJitFreeDimAssumptions &Assumed) {
  auto Uncovered = [&](const char *Reason) {
    ++Capture.uncovered;
    EJIT_DIAG_VERBOSE("[EJIT-ASAN] uncovered fn=%s reason=%s",
                      LI.getFunction()->getName().str().c_str(), Reason);
  };
  if (Capture.watches.size() >= EJitAsanCapture::MaxWatches) {
    ++Capture.dropped;
    return;
  }
  auto Expected = verifyBits(Frozen);
  auto *Ty = LI.getType();
  unsigned Width = Ty->isIntegerTy() ? Ty->getIntegerBitWidth() :
                   Ty->isPointerTy() ? DL.getPointerTypeSizeInBits(Ty) : 0;
  if (!Expected || LI.isAtomic() || LI.isVolatile() ||
      (Width != 1 && Width != 8 && Width != 16 && Width != 32 && Width != 64))
    return Uncovered("unsupported-load-type");
  const unsigned Size = (Width + 7) / 8;
  EJitAsanWatch Watch;
  Watch.function = LI.getFunction()->getName().take_front(128).str();
  Watch.object = "bound";
  Watch.period = PeriodName.empty() ? StringRef("bound") : PeriodName;
  Watch.objectBase = reinterpret_cast<uintptr_t>(Data);
  Watch.bound = true;
  Watch.width = Width;
  Watch.littleEndian = DL.isLittleEndian();
  Watch.expected = *Expected;

  VerifyDomain Domain;
  const auto *Ptr = LI.getPointerOperand();
  if (!Domain.collect(Ptr, Assumed, /*Depth=*/0, /*AllowArgs=*/true))
    return Uncovered("unsupported-index-domain");
  Watch.freeArg = Domain.arg;
  auto Trial = Assumed;
  const uintptr_t Base = reinterpret_cast<uintptr_t>(Data);
  for (unsigned R = 0; R < Domain.modulus; ++R) {
    if (Domain.slot)
      Trial.values[Domain.slot] = R;
    auto Offset = getBoundPointerOffset(Ptr, BoundArguments, DL, Trial);
    if (!Offset || *Offset > DataSize)
      return Uncovered("invalid-residue-offset");
    const uintptr_t Address = Base + *Offset;
    uint64_t Relative;
    if (Address % Size ||
        !absoluteRangeContains(Base, DataSize, Address, Size, Relative))
      return Uncovered("residue-out-of-bounds-or-unaligned");
    Watch.addresses.push_back(Address);
    // Entry-stub record for constant-offset bound folds (modulus == 1):
    // the specialized entry can re-load this field through the CURRENT
    // bound argument — the only place the actual family member is
    // observable. Recorded regardless of the runtime mode; the pipeline-end
    // emitter decides whether to emit the stub. Residue-driven folds
    // (modulus > 1) stay worker-probe-only: the stub would have to
    // recompute the free-dim index per call.
    if (Domain.modulus == 1 && R == 0) {
      if (const auto *RootArg = findRootArgument(Ptr)) {
        EJitAsanEntryFold &EF = Capture.entryFolds.emplace_back();
        EF.function = Watch.function;
        EF.period = Watch.period;
        EF.argNo = static_cast<uint32_t>(RootArg->getArgNo());
        EF.byteOffset = static_cast<uint64_t>(*Offset);
        EF.expected = *Expected;
        EF.width = static_cast<uint8_t>(Width);
        EF.align = static_cast<uint8_t>(LI.getAlign().value());
        EF.siteId = kEJitAsanNoSite;
      }
    }
  }
  Capture.watches.push_back(std::move(Watch));
}

// Bit width of the plain scalar at ByteOffset inside an element type, or 0
// when the annotation does not name a scalar (mid-member offset, non-scalar
// member, vector, over-wide integer).
static unsigned annotatedFieldWidth(Type *Ty, uint64_t ByteOffset,
                                    const DataLayout &DL) {
  while (auto *Array = dyn_cast<ArrayType>(Ty)) {
    TypeSize Stride = DL.getTypeAllocSize(Array->getElementType());
    if (Stride.isScalable() ||
        ByteOffset >= Stride.getFixedValue() * Array->getNumElements())
      return 0;
    ByteOffset %= Stride.getFixedValue();
    Ty = Array->getElementType();
  }
  if (auto *Struct = dyn_cast<StructType>(Ty)) {
    if (Struct->isOpaque())
      return 0;
    const StructLayout *Layout = DL.getStructLayout(Struct);
    if (ByteOffset >= Layout->getSizeInBytes())
      return 0;
    unsigned Idx = Layout->getElementContainingOffset(ByteOffset);
    Type *Member = Struct->getElementType(Idx);
    // Descend with the within-member offset: an annotated field inside an
    // array or nested-struct member still names a scalar; a mid-scalar
    // offset (bitfield, packed) does not.
    if (isa<ArrayType>(Member) || isa<StructType>(Member))
      return annotatedFieldWidth(
          Member, ByteOffset - Layout->getElementOffset(Idx), DL);
    if (Layout->getElementOffset(Idx) != ByteOffset)
      return 0;
    return annotatedFieldWidth(Member, 0, DL);
  }
  if (auto *Int = dyn_cast<IntegerType>(Ty))
    return Int->getBitWidth();
  if (Ty->isPointerTy())
    return DL.getPointerTypeSizeInBits(Ty);
  if (Ty->isFloatTy())
    return 32;
  if (Ty->isDoubleTy())
    return 64;
  return 0;
}

#endif

void logReplaceFailure(LoadInst *LI, const GVPeriodMap &gvMap,
                              PeriodArrayRegistry &reg, const DataLayout &DL,
                              const EJitFreeDimAssumptions &Assumed) {
  Value *Ptr = LI->getPointerOperand();
  const GlobalVariable *GV = findRootGV(Ptr);
  if (!GV) {
    EJIT_DIAG_VERBOSE("  period_const load NOT replaced: no-root-gv");
    return;
  }
  auto it = gvMap.find(GV);
  if (it == gvMap.end()) {
    EJIT_DIAG_VERBOSE("  period_const load NOT replaced: gv-not-in-map gv=%s",
                      GV->getName().str().c_str());
    return;
  }
  if (!resolveBase(GV, it->second, reg)) {
    EJIT_DIAG_VERBOSE("  period_const load NOT replaced: base-unresolved gv=%s",
                      GV->getName().str().c_str());
    return;
  }
  bool UsedAssumption = false;
  auto Off = accumulateFullOffset(DL, Ptr, Assumed, &UsedAssumption);
  if (!Off) {
    EJIT_DIAG_VERBOSE("  period_const load NOT replaced: non-const-offset gv=%s",
                      GV->getName().str().c_str());
    return;
  }
  // Must mirror tryReplaceDirectGEP's guard, and must be tested BEFORE falling
  // through: accumulateFullOffset succeeds for a witness-derived address (it
  // returns the wrapped offset), so without this the rejection would be
  // reported as unsupported-type and send a reader looking at the load's type
  // instead of at the ejit_free_dim annotation that caused it.
  if (UsedAssumption && !offsetFitsInObject(GV, *Off, LI->getType(), DL)) {
    EJIT_DIAG_VERBOSE("  period_const load NOT replaced: witness-out-of-bounds "
                      "gv=%s off=%llu",
                      GV->getName().str().c_str(),
                      static_cast<unsigned long long>(*Off));
    return;
  }
  EJIT_DIAG_VERBOSE("  period_const load NOT replaced: unsupported-type gv=%s",
                    GV->getName().str().c_str());
}
#endif

// Dimension identities are evaluator facts, never substitutions in live IR.

Constant *readPreservedConstant(const uint8_t *Data, uint64_t Size,
                                       uint64_t Offset, Type *Ty,
                                       const DataLayout &DL) {
  if (!(Ty->isIntegerTy() && Ty->getIntegerBitWidth() <= 128) &&
      !Ty->isFloatTy() && !Ty->isDoubleTy() &&
      !(Ty->isPointerTy() && Ty->getPointerAddressSpace() == 0 &&
        DL.getPointerSize(0) == sizeof(uintptr_t) &&
        !DL.isNonIntegralAddressSpace(0)))
    return nullptr;
  const unsigned Bytes = DL.getTypeStoreSize(Ty).getFixedValue();
  if (Bytes > 8) {
    if (!Data || Offset > Size || Bytes > Size - Offset)
      return nullptr;
    const uintptr_t Base = reinterpret_cast<uintptr_t>(Data);
    if (Offset > UINTPTR_MAX - Base ||
        Bytes - 1 > UINTPTR_MAX - (Base + Offset))
      return nullptr;
    APInt Bits(Bytes * 8, 0);
    for (unsigned I = 0; I != Bytes; ++I) {
      const unsigned Shift = (DL.isLittleEndian() ? I : Bytes - 1 - I) * 8;
      Bits |= APInt(Bytes * 8, Data[Offset + I]).shl(Shift);
    }
    return ConstantInt::get(Ty, Bits.zextOrTrunc(Ty->getIntegerBitWidth()));
  }
  uint64_t Bits;
  if (!llvm::ejit::detail::readPreservedScalar(Data, Size, Offset, Bytes,
                                               DL.isLittleEndian(), Bits))
    return nullptr;
  if (Ty->isIntegerTy())
    return ConstantInt::get(Ty, APInt(Ty->getIntegerBitWidth(), Bits));
  if (Ty->isPointerTy())
    return ConstantExpr::getIntToPtr(
        ConstantInt::get(IntegerType::get(Ty->getContext(), Bytes * 8), Bits),
        Ty);
  const fltSemantics &Semantics =
      Ty->isFloatTy() ? APFloat::IEEEsingle() : APFloat::IEEEdouble();
  return ConstantFP::get(Ty->getContext(),
                         APFloat(Semantics, APInt(Bytes * 8, Bits)));
}

} // namespace llvm::ejit::fieldfold

#ifdef EJIT_ASAN
void llvm::ejit::EJitStructFieldPass::captureDriftSites(
    const Module &M, EJitAsanCapture &Capture) const {
  assert(mapsBuilt_ && "initFromModule() must precede the drift walk");
  const DataLayout &DL = M.getDataLayout();
  auto Uncovered = [&](const char *Reason, const Instruction &I) {
    ++Capture.driftUncovered;
    EJIT_DIAG_VERBOSE("[EJIT-ASAN] drift uncovered fn=%s reason=%s",
                      I.getFunction()->getName().str().c_str(), Reason);
  };

  // Surviving annotated loads: the ones the fold patterns left in the final
  // module. The walk runs BEFORE stub emission because the stub's own check
  // loads match the metadata-free bound-field fallback.
  for (const Function &F : M) {
    if (F.isDeclaration())
      continue;
    for (const BasicBlock &BB : F) {
      for (const Instruction &I : BB) {
        auto *LI = dyn_cast<LoadInst>(&I);
        if (!LI)
          continue;
        const Value *Ptr = LI->getPointerOperand();
        const bool Marked = LI->hasMetadata(MD_EJIT_PERIOD_CONST);
        const GlobalVariable *FieldGV = nullptr;
        uint64_t FieldOff = 0;
        const bool Recognized =
            recognizesAnnotatedField(Ptr, LI->getType(),
                                     periodConstFieldMap_, DL,
                                     freeDimAssumptions_, FieldGV, FieldOff);
        const Argument *RootArg = findRootArgument(Ptr);
        const BoundPointerState *State = nullptr;
        if (RootArg)
          for (const auto &S : boundStates_)
            if (S.view.argIndex == RootArg->getArgNo()) {
              State = &S;
              break;
            }
        // Atomic reads of annotated fields reach the final module unmarked
        // (atomics bypass the load decoration): recognize them through the
        // bound metadata's field ranges, as the substitution fallback does.
        bool BoundAnnotated = false;
        if (!Marked && !Recognized && !LI->isVolatile() && State) {
          auto Off = getBoundPointerOffset(Ptr, State->boundArguments, DL,
                                           freeDimAssumptions_);
          TypeSize AccessSize = DL.getTypeStoreSize(LI->getType());
          if (Off && !AccessSize.isScalable())
            for (const auto &[Begin, Size] : State->periodConstFields)
              if (*Off >= Begin && *Off - Begin <= Size &&
                  AccessSize.getFixedValue() <= Size - (*Off - Begin)) {
                BoundAnnotated = true;
                break;
              }
        }
        if (!Marked && !Recognized && !BoundAnnotated)
          continue;
        if (LI->isVolatile()) {
          Uncovered("volatile-annotated", I);
          continue;
        }
        if (State) {
          // Bound-anchored survivor: a drift site with the compile-time
          // value as its baseline.
          auto *Ty = LI->getType();
          unsigned Width =
              Ty->isIntegerTy()
                  ? Ty->getIntegerBitWidth()
                  : Ty->isPointerTy() ? DL.getPointerTypeSizeInBits(Ty) : 0;
          if (Width != 1 && Width != 8 && Width != 16 && Width != 32 &&
              Width != 64) {
            Uncovered("unsupported-load-type", I);
            continue;
          }
          VerifyDomain Domain;
          if (!Domain.collect(Ptr, freeDimAssumptions_, /*Depth=*/0,
                              /*AllowArgs=*/true)) {
            Uncovered("unsupported-index-domain", I);
            continue;
          }
          if (Domain.modulus > 1) {
            // A free-dim index in the address: the stub would have to
            // recompute it per call; the full-scope watch covers the field.
            Uncovered("residue-driven-unfolded-bound", I);
            continue;
          }
          auto Offset = getBoundPointerOffset(Ptr, State->boundArguments, DL,
                                              freeDimAssumptions_);
          TypeSize AccessSize = DL.getTypeStoreSize(Ty);
          if (!Offset || AccessSize.isScalable() ||
              *Offset + AccessSize.getFixedValue() > State->view.size) {
            Uncovered("invalid-bound-offset", I);
            continue;
          }
          auto *Observed =
              createConstantFromMemory(State->view.rawPtr + *Offset, Ty, DL);
          if (!Observed) {
            Uncovered("baseline-undecodable", I);
            continue;
          }
          auto Bits = verifyBits(Observed);
          if (!Bits) {
            Uncovered("baseline-undecodable", I);
            continue;
          }
          EJitAsanEntryFold &EF = Capture.entryFolds.emplace_back();
          EF.function = F.getName().take_front(128).str();
          EF.period =
              State->periodName.empty() ? std::string("bound") : State->periodName;
          EF.argNo = static_cast<uint32_t>(RootArg->getArgNo());
          EF.byteOffset = *Offset;
          EF.expected = *Bits;
          EF.width = static_cast<uint8_t>(Width);
          EF.align = static_cast<uint8_t>(LI->getAlign().value());
          EF.folded = false;
          EF.atomic = LI->isAtomic();
          EF.siteId = kEJitAsanNoSite;
          continue;
        }
        // Global-anchored survivors: only bound arguments are observable at
        // an entry; their fields belong to the full-scope watch below.
        // Replacement-failure taxonomy, plus offset-not-in-field-metadata.
        if (LI->isAtomic()) {
          Uncovered("atomic", I);
          continue;
        }
        const GlobalVariable *GV = findRootGV(Ptr);
        if (!GV) {
          Uncovered("no-root-gv", I);
          continue;
        }
        auto It = gvPeriodMap_.find(GV);
        if (It == gvPeriodMap_.end()) {
          Uncovered("gv-not-in-map", I);
          continue;
        }
        if (!resolveBase(GV, It->second, registry_)) {
          Uncovered("base-unresolved", I);
          continue;
        }
        bool UsedAssumption = false;
        auto Off = accumulateFullOffset(DL, Ptr, freeDimAssumptions_,
                                        &UsedAssumption);
        if (!Off) {
          Uncovered("non-const-offset", I);
          continue;
        }
        if (UsedAssumption && !offsetFitsInObject(GV, *Off, LI->getType(), DL)) {
          Uncovered("witness-out-of-bounds", I);
          continue;
        }
        if (!Recognized) {
          Uncovered("offset-not-in-field-metadata", I);
          continue;
        }
        Uncovered("unsupported-type", I);
      }
    }
  }

  // Full-scope enumeration: every annotated field of every registered
  // object, GV metadata driven — independent of any load, fold, or version.
  for (const auto &Kv : periodConstFieldMap_) {
    const GlobalVariable *GV = Kv.first;
    auto It = gvPeriodMap_.find(GV);
    if (It == gvPeriodMap_.end())
      continue;
    Type *Element = GV->getValueType();
    uint64_t Instances = 1;
    if (auto *Array = dyn_cast<ArrayType>(Element)) {
      Instances = Array->getNumElements();
      Element = Array->getElementType();
    }
    if (It->second.isArray && It->second.arraySize != Instances) {
      EJIT_DIAG_VERBOSE("[EJIT-ASAN] drift field enumeration skipped "
                        "gv=%s instance-count-mismatch registered=%llu "
                        "ir=%llu",
                        GV->getName().str().c_str(),
                        (unsigned long long)It->second.arraySize,
                        (unsigned long long)Instances);
      continue;
    }
    void *Base = resolveBase(GV, It->second, registry_);
    if (!Base) {
      EJIT_DIAG_VERBOSE("[EJIT-ASAN] drift field enumeration skipped "
                        "gv=%s reason=base-unresolved",
                        GV->getName().str().c_str());
      continue;
    }
    TypeSize StrideSz = DL.getTypeAllocSize(Element);
    if (StrideSz.isScalable() || !StrideSz.getFixedValue())
      continue;
    const uint64_t Stride = StrideSz.getFixedValue();
    for (uint64_t FieldOff : Kv.second) {
      unsigned Width = annotatedFieldWidth(Element, FieldOff, DL);
      if (Width != 1 && Width != 8 && Width != 16 && Width != 32 &&
          Width != 64) {
        EJIT_DIAG_VERBOSE("[EJIT-ASAN] drift field skipped gv=%s offset=%llu "
                          "reason=unsupported-field-width",
                          GV->getName().str().c_str(),
                          (unsigned long long)FieldOff);
        continue;
      }
      EJitAsanAnnotatedField AF;
      AF.object = GV->getName().str();
      AF.period = It->second.periodName;
      AF.offset = FieldOff;
      AF.instanceCount = static_cast<uint32_t>(Instances);
      AF.width = static_cast<uint8_t>(Width);
      AF.littleEndian = DL.isLittleEndian();
      AF.base = reinterpret_cast<uintptr_t>(Base);
      AF.stride = Stride;
      Capture.annotatedFields.push_back(std::move(AF));
    }
  }
}
#endif

void EJitFieldFoldSupport::tagFrozenSites(Module &M) {
  // Number input loads BEFORE specialization. Never match by the order in
  // which replacements happen. Clones retain the ID and become ambiguous.
  uint64_t Site = 0;
  for (Function &F : M)
    for (BasicBlock &BB : F)
      for (Instruction &I : BB)
        if (auto *LI = dyn_cast<LoadInst>(&I)) {
          LI->setMetadata(FrozenSiteMD, nullptr);
          if (++Site > 4096) continue;
          const Value *Root = getUnderlyingObject(LI->getPointerOperand());
          std::string Origin = F.getName().str();
          if (Root->hasName()) Origin += ":" + Root->getName().str();
          else Origin += ":unknown-base";
          const GlobalVariable *GV = nullptr;
          if (auto Offset = ejitPeriodConstFieldOffset(
                  LI->getPointerOperand(), M.getDataLayout(), GV))
            Origin += "+field_offset=" + std::to_string(*Offset);
          // Bounded metadata. Truncation remains explicit in the snapshot.
          if (Origin.size() > 64) Origin.resize(64);
          LI->setMetadata(FrozenSiteMD, MDNode::get(M.getContext(), {
              ConstantAsMetadata::get(ConstantInt::get(
                  Type::getInt64Ty(M.getContext()), Site)),
              MDString::get(M.getContext(), Origin)}));
        }
}


void EJitFieldFoldSupport::recordValueReplacement(
    LoadInst *LI, Constant *Value, bool ProvenValue, const DataLayout &DL,
    const EJitFreeDimAssumptions *Facts) const {
  if (!valueCapture)
    return;
  const auto &Assumed = Facts ? *Facts : freeDimAssumptions_;
  bool IsValue = ProvenValue ||
      isPeriodConstLoad(LI, periodConstFieldMap_, DL, Assumed);
  for (const BoundPointerState &State : boundStates_)
    IsValue |= isBoundPeriodConstLoad(LI, State.boundArguments,
                                     State.periodConstFields, DL, Assumed);
  if (!IsValue)
    return;
  EJitFoldValue V;
  V.function = LI->getFunction()->getName().str();
  V.object = foldSnapshotObject(LI->getPointerOperand());
  if (MDNode *MD = LI->getMetadata(FoldSnapshotSiteMD))
    if (MD->getNumOperands() == 3)
      if (auto *ID = mdconst::dyn_extract<ConstantInt>(MD->getOperand(0)))
        if (auto *Fn = dyn_cast<MDString>(MD->getOperand(1)))
          if (auto *Object = dyn_cast<MDString>(MD->getOperand(2))) {
            V.site = ID->getZExtValue();
            V.function = Fn->getString().str();
            V.object = Object->getString().str();
          }
  raw_string_ostream TypeOS(V.type);
  Value->getType()->print(TypeOS);
  raw_string_ostream ValueOS(V.value);
  if ((isa<ConstantInt>(Value) &&
       Value->getType()->getIntegerBitWidth() <= 128) ||
      isa<ConstantFP>(Value) || isa<ConstantPointerNull>(Value))
    Value->printAsOperand(ValueOS, false);
  else if (auto *CE = dyn_cast<ConstantExpr>(Value);
           CE && CE->getOpcode() == Instruction::IntToPtr &&
           isa<ConstantInt>(CE->getOperand(0)))
    CE->getOperand(0)->printAsOperand(ValueOS, true);
  else {
    ++valueCapture->omitted;
    valueCapture->complete = false;
    return;
  }

  // Diagnostic-only address arithmetic: never dereference business memory.
  const llvm::Value *Root = LI->getPointerOperand();
  uint64_t Offset = 0;
  bool Known = true;
  unsigned Depth = 0;
  while (Root && ++Depth <= 64) {
    Root = Root->stripPointerCasts();
    auto *GEP = dyn_cast<GEPOperator>(Root);
    if (!GEP)
      break;
    auto Part = computeGEPOffset(GEP, DL, Assumed);
    if (!Part || *Part > UINT64_MAX - Offset) {
      Known = false;
      break;
    }
    Offset += *Part;
    Root = GEP->getPointerOperand();
  }
  Known &= Depth <= 64;
  if (const auto *Arg = dyn_cast_or_null<Argument>(Root)) {
    bool Bound = false;
    for (const BoundPointerState &State : boundStates_)
      if (auto It = State.boundArguments.find(Arg);
          It != State.boundArguments.end()) {
        V.object = "bound_ptr:arg" + std::to_string(State.view.argIndex);
        Known &= It->second <= UINT64_MAX - Offset;
        if (Known)
          Offset += It->second;
        Bound = true;
        break;
      }
    Known &= Bound;
  } else if (isa_and_nonnull<GlobalVariable>(Root) ||
             isa_and_nonnull<LoadInst>(Root)) {
    V.object = foldSnapshotObject(Root);
  } else {
    // An absolute address has no recoverable object-relative zero point.
    Known = false;
  }
  V.offset = Offset;
  V.offsetKnown = Known;
  valueCapture->record(std::move(V));
}

void EJitFieldFoldSupport::initFromModule(Module &M) {
  // A pass instance may be reused after the previous module was destroyed.
  // Never preserve keys that point into old IR across a rebuild.
  mapsBuilt_ = false;
  gvPeriodMap_.clear();
  periodConstFieldMap_.clear();
  EJIT_DIAG_VERBOSE("struct-field initFromModule module=%s globals=%zu",
                    M.getName().str().c_str(), M.global_size());
  // Build GV period map.
  for (GlobalVariable &GV : M.globals()) {
    MDNode *MD = GV.getMetadata(MD_EJIT_METADATA);
    if (!MD)
      continue;

    for (const MDOperand &Op : MD->operands()) {
      auto *Sub = dyn_cast<MDNode>(Op.get());
      if (!Sub || Sub->getNumOperands() < 2)
        continue;

      auto *Tag = dyn_cast<MDString>(Sub->getOperand(0));
      if (!Tag)
        continue;

      if (Tag->getString() == TAG_EJIT_GROUP_INDEXED) {
        auto *PN = dyn_cast<MDString>(Sub->getOperand(1));
        size_t sz = 0;
        if (Sub->getNumOperands() >= 3)
          if (auto *CI =
                  mdconst::dyn_extract<ConstantInt>(Sub->getOperand(2))) {
            if (CI->getValue().getActiveBits() > 64)
              continue;
            sz = CI->getZExtValue();
          }
        if (PN)
          gvPeriodMap_[&GV] = {PN->getString().str(), true, sz};
      } else if (Tag->getString() == TAG_EJIT_GROUP) {
        auto *PN = dyn_cast<MDString>(Sub->getOperand(1));
        std::string pn = PN ? PN->getString().str() : "";
        gvPeriodMap_[&GV] = {pn, false, 0};
      }
    }

    // Build period_const field offset map (v1.7 fallback for when
    // optimization passes drop per-load !ejit.period_const metadata).
    SmallVector<uint64_t, 4> offsets;
    for (const MDOperand &Op : MD->operands()) {
      auto *Sub = dyn_cast<MDNode>(Op.get());
      if (!Sub || Sub->getNumOperands() < 2)
        continue;
      auto *Tag = dyn_cast<MDString>(Sub->getOperand(0));
      if (!Tag || Tag->getString() != TAG_EJIT_PERIOD_CONST_FIELD)
        continue;
      if (auto *CI = mdconst::dyn_extract<ConstantInt>(Sub->getOperand(1)))
        offsets.push_back(CI->getZExtValue());
    }
    if (!offsets.empty())
      periodConstFieldMap_[&GV] = std::move(offsets);
  }

  initBoundArgumentPropagation(M);
  initFreeDimAssumptions(M);
  mapsBuilt_ = true;
#ifdef EJIT_DIAG_ENABLE
  EJIT_DIAG_DEBUG("struct-field initFromModule module=%s globals=%zu "
                  "gvPeriod=%zu periodConstField=%zu",
                  M.getName().str().c_str(), M.global_size(), gvPeriodMap_.size(),
                  periodConstFieldMap_.size());
#endif
}

void EJitFieldFoldSupport::initFreeDimAssumptions(Module &M) {
  freeDimAssumptions_.values.clear();
  freeDimAssumptions_.hasLocalMarkers = false;
  for (Function &F : M) {
    for (BasicBlock &BB : F)
      for (Instruction &I : BB)
        if (isEJitLocalFreeDim(&I)) {
          freeDimAssumptions_.values[&I] = 0;
          freeDimAssumptions_.hasLocalMarkers = true;
        }
    MDNode *MD = F.getMetadata(MD_EJIT_METADATA);
    if (!MD)
      continue;
    for (const MDOperand &Op : MD->operands()) {
      auto *Sub = dyn_cast<MDNode>(Op.get());
      if (!Sub || Sub->getNumOperands() < 3)
        continue;
      auto *Tag = dyn_cast<MDString>(Sub->getOperand(0));
      if (!Tag || Tag->getString() != TAG_EJIT_FREE_DIM)
        continue;
      auto *IdxC = mdconst::dyn_extract<ConstantInt>(Sub->getOperand(2));
      if (!IdxC)
        continue;
      uint64_t ArgIdx = IdxC->getZExtValue();
      if (ArgIdx >= F.arg_size())
        continue;
      Argument *Arg = F.getArg(static_cast<unsigned>(ArgIdx));
      if (!Arg->getType()->isIntegerTy())
        continue;
      freeDimAssumptions_.values[Arg] = 0;
    }
  }
  EJIT_DIAG_VERBOSE("struct-field free dims: %u",
                    freeDimAssumptions_.values.size());
}

void EJitFieldFoldSupport::initBoundArgumentPropagation(Module &M) {
  boundStates_.clear();
  if (boundPointers_.empty())
    return;

  // Bound-pointer propagation decides which callee formals alias the borrowed
  // object, and that has to hold for EVERY call. A free-dim assumption is only
  // valid for the value being read at one address, so it must not be used to
  // prove an argument relationship: two calls whose offsets differ in the free
  // parameter would map one formal to one of them. Address computation for a
  // period_const LOAD does use the assumption — see run().
  const EJitFreeDimAssumptions NoAssumed;
  const DataLayout &DL = M.getDataLayout();
  SmallVector<CallBase *, 32> DirectCalls;
  DenseMap<const Function *, SmallVector<CallBase *, 4>> CallsByCallee;
  for (Function &Caller : M) {
    if (Caller.isDeclaration())
      continue;
    for (BasicBlock &BB : Caller)
      for (Instruction &I : BB) {
        auto *CB = dyn_cast<CallBase>(&I);
        if (!CB)
          continue;
        Function *Callee = getDirectCallee(*CB);
        if (!Callee || Callee->isDeclaration())
          continue;
        DirectCalls.push_back(CB);
        CallsByCallee[Callee].push_back(CB);
      }
  }

  for (const EJitBoundPointerView &View : boundPointers_) {
    if (!View.rawPtr || !View.size)
      continue;

    Function *Root = nullptr;
    if (!boundRootFunction_.empty()) {
      Root = M.getFunction(boundRootFunction_);
    } else {
      // Infer a root only when this argument index identifies one function.
      // With multiple bound pointers the same function is intentionally found
      // once per distinct metadata argument.
      for (Function &F : M) {
        if (!functionBindsArgument(F, View.argIndex))
          continue;
        if (Root) {
          Root = nullptr;
          break;
        }
        Root = &F;
      }
    }
    if (!Root || Root->isDeclaration() || View.argIndex >= Root->arg_size() ||
        !functionBindsArgument(*Root, View.argIndex))
      continue;

    Argument *RootArgument = Root->getArg(View.argIndex);
    if (!RootArgument->getType()->isPointerTy())
      continue;

    BoundPointerState State;
    State.view = View;
    State.boundArguments[RootArgument] = 0;
    StringRef BoundPeriodName;
    if (MDNode *BoundMD = getBoundArgumentMetadata(*Root, View.argIndex)) {
      if (auto *Period = dyn_cast<MDString>(BoundMD->getOperand(1)))
        BoundPeriodName = Period->getString();
      for (unsigned I = 4; I < BoundMD->getNumOperands(); ++I) {
        auto *Field = dyn_cast<MDNode>(BoundMD->getOperand(I));
        if (!Field || Field->getNumOperands() != 2)
          continue;
        auto *Offset = mdconst::dyn_extract<ConstantInt>(Field->getOperand(0));
        auto *Size = mdconst::dyn_extract<ConstantInt>(Field->getOperand(1));
        if (Offset && Size)
          State.periodConstFields.push_back(
              {Offset->getZExtValue(), Size->getZExtValue()});
      }
    }
    State.periodName = BoundPeriodName;

    if (!BoundPeriodName.empty()) {
      bool Changed;
      do {
        Changed = false;
        for (CallBase *CB : DirectCalls) {
          Function *Callee = getDirectCallee(*CB);
          auto CalleeDimension =
              getMatchingBoundEntryDimensionArg(*Callee, BoundPeriodName);
          if (!CalleeDimension)
            continue;
          if (!callUsesSameBoundDimension(
                  *CB, BoundPeriodName, *CalleeDimension,
                  View.periodInstance == std::numeric_limits<uint32_t>::max()
                      ? std::nullopt
                      : std::optional<uint8_t>(
                            static_cast<uint8_t>(View.periodInstance))))
            continue;
          unsigned Count =
              std::min<unsigned>(CB->arg_size(), Callee->arg_size());
          for (unsigned ArgIndex = 0; ArgIndex < Count; ++ArgIndex) {
            Argument *Formal = Callee->getArg(ArgIndex);
            if (!Formal->getType()->isPointerTy())
              continue;
            auto Offset =
                getBoundPointerOffset(CB->getArgOperand(ArgIndex),
                                      State.boundArguments, DL, NoAssumed);
            if (!Offset || *Offset >= View.size)
              continue;
            if (!hasMatchingBoundArgumentContract(
                    *Callee, ArgIndex, BoundPeriodName, *Offset, View.size,
                    State.periodConstFields))
              continue;
            Changed |= State.boundArguments.try_emplace(Formal, *Offset).second;
          }
        }
      } while (Changed);

      // Every mapped helper formal must be reached only through calls that
      // carry both the same bound object and the same period identity. This
      // fixed-point prune makes a single ambiguous edge conservatively remove
      // the whole downstream chain.
      do {
        Changed = false;
        SmallVector<const Argument *, 8> Invalid;
        for (const auto &[FormalValue, ExpectedOffset] : State.boundArguments) {
          const auto *Formal = cast<Argument>(FormalValue);
          if (Formal == RootArgument)
            continue;
          const Function *Callee = Formal->getParent();
          if (Callee->hasAddressTaken()) {
            Invalid.push_back(Formal);
            continue;
          }
          auto CalleeDimension =
              getMatchingBoundEntryDimensionArg(*Callee, BoundPeriodName);
          if (!CalleeDimension ||
              !hasMatchingBoundArgumentContract(
                  *Callee, Formal->getArgNo(), BoundPeriodName, ExpectedOffset,
                  View.size, State.periodConstFields)) {
            Invalid.push_back(Formal);
            continue;
          }
          bool SawCall = false;
          bool AllMatch = true;
          auto CallsIt = CallsByCallee.find(Callee);
          if (CallsIt != CallsByCallee.end()) {
            for (CallBase *CB : CallsIt->second) {
              SawCall = true;
              unsigned ArgIndex = Formal->getArgNo();
              if (ArgIndex >= CB->arg_size()) {
                AllMatch = false;
                continue;
              }
              if (!callUsesSameBoundDimension(
                      *CB, BoundPeriodName, *CalleeDimension,
                      View.periodInstance ==
                              std::numeric_limits<uint32_t>::max()
                          ? std::nullopt
                          : std::optional<uint8_t>(
                                static_cast<uint8_t>(View.periodInstance)))) {
                AllMatch = false;
                continue;
              }
              auto ActualOffset =
                  getBoundPointerOffset(CB->getArgOperand(ArgIndex),
                                        State.boundArguments, DL, NoAssumed);
              if (!ActualOffset || *ActualOffset != ExpectedOffset)
                AllMatch = false;
            }
          }
          if (!SawCall || !AllMatch)
            Invalid.push_back(Formal);
        }
        for (const Argument *Formal : Invalid)
          Changed |= State.boundArguments.erase(Formal);
      } while (Changed);
    }

    boundStates_.push_back(std::move(State));
  }
}

#ifdef EJIT_SRE_PGO_BRANCH_AUDIT
template <typename ModuleT, typename OnLoad>
std::vector<EJitPeriodConstLoadSite>
EJitFieldFoldSupport::inventory(ModuleT &M, OnLoad Found) const {
  assert(mapsBuilt_ && "initFromModule() must precede period_const audit");
  std::vector<EJitPeriodConstLoadSite> Sites;
  const DataLayout &DL = M.getDataLayout();
  for (auto &F : M) {
    if (F.isDeclaration())
      continue;
    for (auto &BB : F) {
      for (auto &I : BB) {
        auto *LI = dyn_cast<LoadInst>(&I);
        if (!LI ||
            !isPeriodConstLoad(LI, periodConstFieldMap_, DL, freeDimAssumptions_))
          continue;

        EJitPeriodConstLoadSite Site;
        Site.functionName = F.getName().str();
        if (MDNode *SiteMD = LI->getMetadata(PeriodConstAuditSiteMD))
          if (SiteMD->getNumOperands() == 1)
            if (auto *SiteID =
                    mdconst::dyn_extract<ConstantInt>(SiteMD->getOperand(0)))
              Site.siteId = SiteID->getZExtValue();
        const GlobalVariable *RootGV = nullptr;
        if (auto Offset =
                ejitPeriodConstFieldOffset(LI->getPointerOperand(), DL, RootGV)) {
          Site.fieldOffset = *Offset;
          Site.hasFieldOffset = true;
        }
        if (RootGV)
          Site.globalName = RootGV->getName().str();
        if (DebugLoc Loc = LI->getDebugLoc()) {
          Site.sourceFile = Loc->getFilename().str();
          Site.sourceLine = Loc.getLine();
          Site.sourceColumn = Loc.getCol();
        }
        Sites.push_back(std::move(Site));
        Found(LI);
      }
    }
  }
  return Sites;
}

std::vector<EJitPeriodConstLoadSite>
EJitFieldFoldSupport::collectPeriodConstLoadSites(const Module &M) const {
  return inventory(M, [](const LoadInst *) {});
}

std::vector<EJitPeriodConstLoadSite>
EJitFieldFoldSupport::instrumentPeriodConstLoadSites(Module &M) {
  SmallVector<LoadInst *, 16> Loads;
  auto Sites = inventory(M, [&](LoadInst *LI) { Loads.push_back(LI); });
  if (Sites.empty())
    return Sites;

  LLVMContext &Ctx = M.getContext();
  Type *I64 = Type::getInt64Ty(Ctx);
  ArrayType *CounterTy = ArrayType::get(I64, Sites.size());
  auto *Counters = new GlobalVariable(
      M, CounterTy, false, GlobalValue::ExternalLinkage,
      ConstantAggregateZero::get(CounterTy), PeriodConstCounterName);
  Counters->setAlignment(Align(8));

  for (auto [SiteIndex, LI] : llvm::enumerate(Loads)) {
    const uint64_t SiteID = SiteIndex + 1;
    LI->setMetadata(
        PeriodConstAuditSiteMD,
        MDNode::get(Ctx, ConstantAsMetadata::get(
                             ConstantInt::get(I64, SiteID))));
    Sites[SiteIndex].siteId = SiteID;

    IRBuilder<> Builder(LI);
    Value *Counter = Builder.CreateInBoundsGEP(
        CounterTy, Counters,
        {Builder.getInt32(0), Builder.getInt64(SiteIndex)});
    Builder.CreateAtomicRMW(AtomicRMWInst::Add, Counter,
                            Builder.getInt64(1), Align(8),
                            AtomicOrdering::Monotonic);
  }
  return Sites;
}

void EJitFieldFoldSupport::removePeriodConstLoadInstrumentation(Module &M) {
  GlobalVariable *Counters = M.getGlobalVariable(PeriodConstCounterName);
  if (!Counters)
    return;

  SmallVector<AtomicRMWInst *, 16> Increments;
  for (Function &F : M)
    for (BasicBlock &BB : F)
      for (Instruction &I : BB)
        if (auto *RMW = dyn_cast<AtomicRMWInst>(&I))
          if (getUnderlyingObject(RMW->getPointerOperand()) == Counters)
            Increments.push_back(RMW);

  for (AtomicRMWInst *RMW : Increments) {
    auto *Address = dyn_cast<Instruction>(RMW->getPointerOperand());
    RMW->eraseFromParent();
    if (Address)
      RecursivelyDeleteTriviallyDeadInstructions(Address);
  }
  // Nonzero site addresses may be uniqued ConstantExpr GEPs, not Instructions.
  // Removing the atomic users does not itself destroy those dead constants.
  Counters->removeDeadConstantUsers();
  assert(Counters->use_empty() && "period_const counter still has users");
  Counters->eraseFromParent();
}
#endif

void EJitFieldFoldSupport::recordFrozenReplacement(LoadInst *LI,
    Constant *Value, bool ProvenValue, const DataLayout &DL) const {
    if (frozenCapture) {
      // Legacy pointer-base substitutions are address plumbing, not mayconst
      // values. The preserved-dimension path replaces only proven load values.
      bool IsValue = ProvenValue ||
          isPeriodConstLoad(LI, periodConstFieldMap_, DL, freeDimAssumptions_);
      for (const BoundPointerState &State : boundStates_)
        IsValue |= isBoundPeriodConstLoad(LI, State.boundArguments,
                                      State.periodConstFields, DL,
                                      freeDimAssumptions_);
      if (IsValue) {
        uint64_t Site = 0;
        StringRef Origin;
        if (MDNode *MD = LI->getMetadata(FrozenSiteMD))
          if (MD->getNumOperands() == 2)
            if (auto *ID = mdconst::dyn_extract<ConstantInt>(MD->getOperand(0)))
              if (auto *Name = dyn_cast<MDString>(MD->getOperand(1))) {
                Site = ID->getZExtValue();
                Origin = Name->getString();
              }
        // Scalar constants only: never recursively print an unbounded aggregate.
        std::string ValueText;
        raw_string_ostream OS(ValueText);
        if ((isa<ConstantInt>(Value) &&
             Value->getType()->getIntegerBitWidth() <= 128) ||
            isa<ConstantFP>(Value) || isa<ConstantPointerNull>(Value))
          Value->printAsOperand(OS, true);
        else if (auto *CE = dyn_cast<ConstantExpr>(Value);
                 CE && CE->getOpcode() == Instruction::IntToPtr &&
                 isa<ConstantInt>(CE->getOperand(0)))
          Value->printAsOperand(OS, true);
        else
          Site = 0;
        frozenCapture->record(Site, Origin, ValueText);
      }
    }
}
