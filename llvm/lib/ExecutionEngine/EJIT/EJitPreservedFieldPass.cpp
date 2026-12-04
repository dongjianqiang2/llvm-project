// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "llvm/ExecutionEngine/EJIT/EJitPreservedFieldPass.h"
#include "EJitFieldFoldUtils.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ExecutionEngine/EJIT/EJitDiag.h"
#include "llvm/ExecutionEngine/EJIT/EJitOrcEngine.h"
#include "llvm/ExecutionEngine/EJIT/EJitPreservedScalar.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GetElementPtrTypeIterator.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"
#include "llvm/Support/Debug.h"
#include <cassert>
#include <cstdint>
#include <cstring>
#include <utility>

using namespace llvm;
using namespace llvm::ejit;
using namespace llvm::ejit::fieldfold;

#define DEBUG_TYPE "ejit-struct-field"

void EJitPreservedFieldPass::initFromModule(Module &M) {
  EJitFieldFoldSupport::initFromModule(M);
  initPreservedDimensions(M);
}

void EJitPreservedFieldPass::setPreservedDimensions(
    const SpecializationContext &Ctx) {
  mapsBuilt_ = false;
  boundRootFunction_ = Ctx.fnName;
  preservedDimensions_.clear();
  preservedContextValid_ = Ctx.dimensions.size() <= EJIT_ICACHE_MAX_DIMS;
  if (!preservedContextValid_)
    return;
  for (const auto &Dim : Ctx.dimensions)
    preservedDimensions_.emplace_back(Dim.periodName, Dim.cellIdx);
}

std::optional<uint8_t>
EJitPreservedFieldPass::preservedInstance(StringRef Period) const {
  std::optional<uint8_t> Result;
  for (const auto &Dim : preservedDimensions_) {
    if (Dim.first != Period)
      continue;
    if (Result)
      return std::nullopt;
    Result = Dim.second;
  }
  return Result;
}

std::optional<uint8_t> EJitPreservedFieldPass::preservedGlobalInstance(
    const GlobalVariable &GV, const GVPeriodInfo &Info) const {
  if (Info.periodName == kEJitStaticPeriod)
    return isStaticPeriodRoot(GV, Info) ? std::optional<uint8_t>(0) : std::nullopt;
  return preservedInstance(Info.periodName);
}

void EJitPreservedFieldPass::recordPreservedRejection() {
  StringRef Reason = preservedLoadReject_ ? preservedLoadReject_
                                         : "unknown-or-unbounded-address";
  // Reserve the twelfth bucket for explicitly reported overflow.
  if (!preservedRejects_.count(Reason) && preservedRejects_.size() >= 11)
    Reason = "other-reasons";
  ++preservedRejects_[Reason];
}

void EJitPreservedFieldPass::initPreservedDimensions(Module &M) {
  preservedRejects_.clear();
  preservedInitReject_ = nullptr;
  preservedLoadReject_ = nullptr;
  preservedPointerInputs_.clear();
  preservedReachability_.clear();
  preservedArgs_.values.clear();
  preservedLoadArgs_.values.clear();
  preservedLoadArgs_.phiInputs.clear();
  preservedLoadArgs_.hasLocalMarkers = false;
  preservedFunctions_.clear();
  if (!preservedContextValid_) {
    preservedInitReject_ = "context-invalid";
    return;
  }

  Function *Root = M.getFunction(boundRootFunction_);
  if (!Root || Root->isDeclaration() || !Root->use_empty()) {
    preservedInitReject_ = "entry-missing-or-not-closed";
    return;
  }
  MDNode *MD = Root->getMetadata(MD_EJIT_METADATA);
  if (!hasMDStringEntry(MD, TAG_EJIT_ENTRY)) {
    preservedInitReject_ = "missing-entry-contract";
    return;
  }
  for (const auto &Dim : preservedDimensions_)
    if (Dim.first.empty() || !preservedInstance(Dim.first)) {
      preservedInitReject_ = "context-invalid";
      return;
    }

  // Seed only the selected entry. A same-named period in another function is
  // not proof of the actual argument arriving along an edge into that function.
  SmallVector<StringRef, 4> SeenPeriods;
  for (const MDOperand &Op : MD->operands()) {
    auto *Sub = dyn_cast<MDNode>(Op.get());
    if (!Sub || Sub->getNumOperands() < 3)
      continue;
    auto *Tag = dyn_cast<MDString>(Sub->getOperand(0));
    if (!Tag || Tag->getString() != TAG_EJIT_DIM)
      continue;
    auto *Period = dyn_cast<MDString>(Sub->getOperand(1));
    auto *Idx = mdconst::dyn_extract<ConstantInt>(Sub->getOperand(2));
    if (!Period || !Idx || Idx->getValue().getActiveBits() > 32 ||
        Idx->getZExtValue() >= Root->arg_size()) {
      preservedArgs_.values.clear();
      preservedInitReject_ = "invalid-dimension-contract";
      return;
    }
    auto Instance = preservedInstance(Period->getString());
    if (!Instance)
      continue;
    Argument *Arg = Root->getArg(static_cast<unsigned>(Idx->getZExtValue()));
    if (!Arg->getType()->isIntegerTy() || preservedArgs_.values.count(Arg) ||
        is_contained(SeenPeriods, Period->getString()) ||
        freeDimAssumptions_.values.count(Arg) ||
        APInt(8, *Instance).getActiveBits() >
            Arg->getType()->getIntegerBitWidth()) {
      preservedArgs_.values.clear();
      preservedInitReject_ = "invalid-dimension-contract";
      return;
    }
    SeenPeriods.push_back(Period->getString());
    preservedArgs_.values[Arg] = *Instance;
  }

  // Discover only direct helpers reachable from the selected entry. Inspect
  // their uses, not unrelated function bodies, to retain the all-caller proof.
  DenseMap<const Function *, SmallVector<CallBase *, 4>> Callers;
  DenseMap<const Function *, SmallVector<Function *, 4>> Callees;
  DenseMap<const Function *, unsigned> Pending;
  SmallVector<Function *, 32> Reachable(1, Root);
  Pending[Root] = 0;
  constexpr unsigned MaxHelperEdges = 16384;
  for (size_t I = 0; I != Reachable.size(); ++I) {
    Function *F = Reachable[I];
    for (BasicBlock &BB : *F)
      for (Instruction &Inst : BB) {
        auto *CB = dyn_cast<CallBase>(&Inst);
        Function *Callee = CB ? getDirectCallee(*CB) : nullptr;
        if (!Callee)
          continue;
        if (!Pending.count(Callee)) {
          Pending[Callee] = ~0u;
          if (Callee->isDeclaration() || !Callee->hasLocalLinkage() ||
              Callee->hasAddressTaken() || Callee->isVarArg() ||
              hasMDStringEntry(Callee->getMetadata(MD_EJIT_METADATA),
                               TAG_EJIT_ENTRY))
            continue;
          auto &Incoming = Callers[Callee];
          bool Valid = true;
          for (User *U : Callee->users()) {
            auto *Caller = dyn_cast<CallBase>(U);
            if (!Caller || getDirectCallee(*Caller) != Callee ||
                Incoming.size() == MaxHelperEdges) {
              Valid = false;
              break;
            }
            Incoming.push_back(Caller);
          }
          // An excluded helper never reaches zero, even if all its calls are
          // encountered. Its descendants cannot become closed through it.
          Pending[Callee] = Valid ? Incoming.size() : ~0u;
          if (Valid)
            Reachable.push_back(Callee);
        }
        if (Pending[Callee] != ~0u)
          Callees[F].push_back(Callee);
      }
  }

  // Admit in caller-before-callee order only after every incoming call has
  // been visited. Foreign callers and recursive cycles never become ready.
  SmallVector<const Function *, 32> Ordered(1, Root);
  for (size_t I = 0; I != Ordered.size(); ++I) {
    const Function *F = Ordered[I];
    preservedFunctions_.insert(F);
    for (Function *Callee : Callees[F])
      if (--Pending[Callee] == 0)
        Ordered.push_back(Callee);
  }

  // A closed helper may borrow the same pointer expression from every caller.
  // These are evaluator aliases only; the actual call arguments stay live.
  for (const Function *F : Ordered) {
    if (F == Root)
      continue;
    // Exhaustion affects only subsequent aliases in this helper.
    unsigned EdgeEvaluationsLeft = MaxHelperEdges;
    for (const Argument &Arg : F->args()) {
      if (!Arg.getType()->isPointerTy() || Callers[F].empty() ||
          Arg.hasByValAttr() || Arg.hasInAllocaAttr() ||
          Arg.hasAttribute(Attribute::Preallocated))
        continue;
      const Value *Common = nullptr;
      bool Valid = true;
      for (CallBase *CB : Callers[F]) {
        if (!EdgeEvaluationsLeft) {
          Valid = false;
          break;
        }
        --EdgeEvaluationsLeft;
        if (Arg.getArgNo() >= CB->arg_size() ||
            CB->paramHasAttr(Arg.getArgNo(), Attribute::ByVal) ||
            CB->paramHasAttr(Arg.getArgNo(), Attribute::InAlloca) ||
            CB->paramHasAttr(Arg.getArgNo(), Attribute::Preallocated)) {
          Valid = false;
          break;
        }
        const Value *Actual = CB->getArgOperand(Arg.getArgNo());
        if (Actual == &Arg || Actual->getType() != Arg.getType() ||
            (Common && Common != Actual)) {
          Valid = false;
          break;
        }
        Common = Actual;
      }
      if (Valid && Common)
        preservedPointerInputs_[&Arg] = Common;
    }
  }

  // Admit a formal only if every incoming edge proves the same integer value.
  // Caller-before-callee order needs no whole-region fixed-point rescans.
  // PR223 free_dim witnesses may authorize a LOAD evaluation, never this proof.
  for (const Function *F : Ordered) {
    if (F == Root)
      continue;
    // Keep complete proofs already established, including the root facts.
    // A partially checked formal is never published.
    unsigned EdgeEvaluationsLeft = MaxHelperEdges;
    for (const Argument &Arg : F->args()) {
      if (!Arg.getType()->isIntegerTy() || preservedArgs_.values.count(&Arg))
        continue;
      std::optional<APInt> Expected;
      bool Valid = !Callers[F].empty();
      for (CallBase *CB : Callers[F]) {
        if (!EdgeEvaluationsLeft) {
          Valid = false;
          break;
        }
        --EdgeEvaluationsLeft;
        if (Arg.getArgNo() >= CB->arg_size() ||
            CB->getArgOperand(Arg.getArgNo())->getType() != Arg.getType()) {
          Valid = false;
          break;
        }
        auto Actual = evalWithAssumed(CB->getArgOperand(Arg.getArgNo()),
                                      preservedArgs_, 0);
        if (!Actual || Actual->getActiveBits() > 64 ||
            (Expected && *Expected != *Actual)) {
          Valid = false;
          break;
        }
        Expected = std::move(Actual);
      }
      if (Valid && Expected)
        preservedArgs_.values[&Arg] = Expected->getZExtValue();
    }
  }

  preservedLoadArgs_ = preservedArgs_;
  // Authorized local markers can contribute to a load address, never to the
  // real call-edge argument proofs above.
  for (const auto &Witness : freeDimAssumptions_.values) {
    const auto *Arg = dyn_cast<Argument>(Witness.first);
    const auto *Inst = dyn_cast<Instruction>(Witness.first);
    const Function *Parent = Arg    ? Arg->getParent()
                             : Inst ? Inst->getFunction()
                                    : nullptr;
    if (!preservedFunctions_.count(Parent))
      continue;
    preservedLoadArgs_.values.try_emplace(Witness.first, Witness.second);
    preservedLoadArgs_.hasLocalMarkers |= Inst != nullptr;
  }
}

// Checked displacement calculation for the preserved policy. Negative steps
// are deliberately unsupported: an out-of-bounds intermediate inbounds GEP
// must not be laundered by a later negative GEP. No source IR is changed.
static std::optional<std::pair<const Value *, uint64_t>>
getPreservedOffset(const Value *Ptr, const DataLayout &DL,
                   const EJitFreeDimAssumptions &Assumed,
                   const DenseMap<const Value *, const Value *> &Pointers) {
  if (DL.getPointerSizeInBits(0) != 64 || DL.getIndexSizeInBits(0) != 64 ||
      DL.isNonIntegralAddressSpace(0))
    return std::nullopt;
  APInt Total(64, 0);
  for (unsigned Depth = 0; Ptr && Depth != 16; ++Depth) {
    if (!Ptr->getType()->isPointerTy() ||
        Ptr->getType()->getPointerAddressSpace() != 0)
      return std::nullopt;
    auto Input = Pointers.find(Ptr);
    if (Input != Pointers.end()) {
      Ptr = Input->second;
      continue;
    }
    if (isa<GlobalVariable>(Ptr) || isa<Argument>(Ptr))
      return std::make_pair(Ptr, Total.getZExtValue());
    if (const auto *Cast = dyn_cast<BitCastOperator>(Ptr)) {
      Ptr = Cast->getOperand(0);
      continue;
    }
    const auto *GEP = dyn_cast<GEPOperator>(Ptr);
    if (!GEP || GEP->getNumIndices() > 16)
      return std::nullopt;
    for (auto TI = gep_type_begin(GEP), TE = gep_type_end(GEP); TI != TE;
         ++TI) {
      auto Index = evalWithAssumed(TI.getOperand(), Assumed, 0);
      if (!Index || TI.isVector() || Index->isNegative() ||
          !Index->isSignedIntN(64))
        return std::nullopt;
      APInt Part(64, 0);
      if (TI.isStruct()) {
        if (Index->getActiveBits() > 32 ||
            Index->getZExtValue() >= TI.getStructType()->getNumElements())
          return std::nullopt;
        uint64_t Offset = DL.getStructLayout(TI.getStructType())
                              ->getElementOffset(
                                  static_cast<unsigned>(Index->getZExtValue()));
        if (Offset > INT64_MAX)
          return std::nullopt;
        Part = APInt(64, Offset);
      } else {
        if (!TI.getIndexedType()->isSized())
          return std::nullopt;
        TypeSize Stride = TI.getSequentialElementStride(DL);
        if (Stride.isScalable() || Stride.getFixedValue() > INT64_MAX)
          return std::nullopt;
        bool Overflow = false;
        Part = Index->sextOrTrunc(64).smul_ov(APInt(64, Stride.getFixedValue()),
                                              Overflow);
        if (Overflow)
          return std::nullopt;
      }
      bool Overflow = false;
      Total = Total.sadd_ov(Part, Overflow);
      if (Overflow)
        return std::nullopt;
    }
    Ptr = GEP->getPointerOperand();
  }
  return std::nullopt;
}

Constant *
EJitPreservedFieldPass::tryReplacePreservedPointerLoad(LoadInst *LI,
    const DataLayout &DL, const EJitFreeDimAssumptions &Assumed,
    unsigned Depth) {
  auto Reject = [&](const char *Reason) -> Constant * {
    preservedLoadReject_ = Reason;
    return nullptr;
  };
  if (DL.getPointerSizeInBits(0) != sizeof(uintptr_t) * 8 ||
      DL.getIndexSizeInBits(0) != sizeof(uintptr_t) * 8 ||
      DL.isNonIntegralAddressSpace(0))
    return Reject("unsupported-pointer-layout");
  Function *Root = LI->getModule()->getFunction(boundRootFunction_);
  if (!Root)
    return Reject("missing-entry-contract");

  GVPeriodMap Eligible;
  const char *EligibilityReason = "no-eligible-pointer-root";
  for (const auto &[GV, Info] : gvPeriodMap_) {
    if (GV->getAddressSpace() != 0 ||
        (GV->getValueType()->isPointerTy() &&
         GV->getValueType()->getPointerAddressSpace() != 0) ||
        !preservedGlobalInstance(*GV, Info) ||
        !hasAbsoluteAddressContract(*Root, Info.periodName))
      continue;
    unsigned Tags = 0;
    bool ValidShape = true;
    for (const MDOperand &Op : GV->getMetadata(MD_EJIT_METADATA)->operands())
      if (auto *Sub = dyn_cast<MDNode>(Op.get()))
        if (Sub->getNumOperands() >= 1)
          if (auto *Tag = dyn_cast<MDString>(Sub->getOperand(0)))
            if (Tag->getString() == TAG_EJIT_GROUP_INDEXED) {
              ++Tags;
              auto *Size =
                  Sub->getNumOperands() == 3
                      ? mdconst::dyn_extract<ConstantInt>(Sub->getOperand(2))
                      : nullptr;
              ValidShape &= Size && Size->getValue().getActiveBits() <= 64 &&
                            Size->getZExtValue() == Info.arraySize;
            } else if (Tag->getString() == TAG_EJIT_GROUP) {
              ++Tags;
              ValidShape &= Sub->getNumOperands() == 2;
            }
    if (Tags != 1 || !ValidShape) {
      EligibilityReason = "registration-shape-mismatch";
      continue;
    }
    if (Info.isArray) {
      const auto *Registered = registry_.getArrayInfo(GV->getName().str());
      if (!Registered || Registered->periodName != Info.periodName ||
          Registered->arraySize != Info.arraySize) {
        EligibilityReason = "witness-root-not-registered";
        continue;
      }
    } else if (*preservedGlobalInstance(*GV, Info) != 0 ||
               !registry_.getStaticVarAddr(GV->getName().str())) {
      EligibilityReason = "witness-root-not-registered";
      continue;
    }
    Eligible.insert({GV, Info});
  }
  if (Eligible.empty())
    return Reject(EligibilityReason);

  PreservedPointerWitness Witness{preservedArgs_.values, preservedDimensions_};
  Witness.entry = Root;
  Witness.pointerInputs = &preservedPointerInputs_;
  Witness.rejection = &preservedLoadReject_;
  const Value *Base = LI->getPointerOperand();
  for (unsigned Step = 0; Step != 16; ++Step) {
    auto Input = preservedPointerInputs_.find(Base);
    if (Input != preservedPointerInputs_.end()) {
      Base = Input->second;
      continue;
    }
    if (const auto *GEP = dyn_cast<GEPOperator>(Base))
      Base = GEP->getPointerOperand();
    else if (const auto *Cast = dyn_cast<BitCastOperator>(Base))
      Base = Cast->getOperand(0);
    else
      break;
  }
  const Operator *IntegerRoot = dyn_cast<Operator>(Base);
  const PtrToIntOperator *PointerInt = nullptr;
  if (IntegerRoot && IntegerRoot->getOpcode() == Instruction::IntToPtr &&
      IntegerRoot->getOperand(0)->getType()->isIntegerTy(sizeof(uintptr_t) * 8)) {
    const auto *Add = dyn_cast<Operator>(IntegerRoot->getOperand(0));
    if (Add && (Add->getOpcode() == Instruction::Add ||
                Add->getOpcode() == Instruction::Sub)) {
      PointerInt = dyn_cast<PtrToIntOperator>(Add->getOperand(0));
      if (!PointerInt && Add->getOpcode() == Instruction::Add)
        PointerInt = dyn_cast<PtrToIntOperator>(Add->getOperand(1));
      if (PointerInt &&
          PointerInt->getPointerOperand()->getType()->getPointerAddressSpace() == 0)
        Base = PointerInt->getPointerOperand();
      else
        PointerInt = nullptr;
    }
  }
  if (const auto *Pointer = dyn_cast<LoadInst>(Base)) {
    const uint16_t One = 1;
    const bool HostLittle = *reinterpret_cast<const uint8_t *>(&One) != 0;
    if (DL.isLittleEndian() != HostLittle)
      return Reject("witness-endian-mismatch");
    const auto *GV = dyn_cast<GlobalVariable>(Pointer->getPointerOperand());
    if (!Pointer->isSimple() || !Pointer->getType()->isPointerTy() ||
        Pointer->getType()->getPointerAddressSpace() != 0)
      return Reject("unsupported-pointer-load");
    if (!GV || !GV->getValueType()->isPointerTy()) {
      if (PointerInt || Depth == 16 ||
          !Pointer->hasMetadata(MD_EJIT_PERIOD_CONST))
        return Reject("unauthorized-pointer-hop");
      EJitFreeDimAssumptions Actual = preservedArgs_;
      Actual.phiInputs = Assumed.phiInputs;
      Constant *P = tryReplacePreservedLoadImpl(
          const_cast<LoadInst *>(Pointer), DL, Actual, Depth + 1);
      auto *CE = dyn_cast_or_null<ConstantExpr>(P);
      auto *Address = CE && CE->getOpcode() == Instruction::IntToPtr
                          ? dyn_cast<ConstantInt>(CE->getOperand(0)) : nullptr;
      if (!Address)
        return preservedLoadReject_ ? nullptr : Reject("unresolved-pointer-hop");
      if (Address->isZero())
        return Reject("witness-null-pointee");
      Witness.root = Pointer;
      Witness.address = Address->getZExtValue();
      // Match the ordinary indirect contract: marked pointer hops may be
      // followed at real dimension values, never at a free-dim witness.
      auto Target = getAbsoluteTarget(LI->getPointerOperand(), DL, Actual,
                                      nullptr, &Witness);
      const uint64_t Bytes = DL.getTypeStoreSize(LI->getType()).getFixedValue();
      auto Bounds = registry_.resolvePointerPointeeBounds(
          reinterpret_cast<const void *>(Witness.address));
      uint64_t Relative = 0;
      if (!Target || !Target->getZExtValue() ||
          Target->getZExtValue() % LI->getAlign().value() ||
          Target->getZExtValue() % DL.getABITypeAlign(LI->getType()).value() ||
          !Bounds ||
          !absoluteRangeContains(reinterpret_cast<uintptr_t>(Bounds->base),
                                 Bounds->size, Target->getZExtValue(), Bytes,
                                 Relative) ||
          !absoluteGEPChainFitsObject(LI->getPointerOperand(), DL, Actual,
              reinterpret_cast<uintptr_t>(Bounds->base), Bounds->size, &Witness))
        return Reject("child-range-or-gep-rejected");
      return readPreservedConstant(
          reinterpret_cast<const uint8_t *>(Target->getZExtValue()), Bytes, 0,
          LI->getType(), DL);
    }
    if (!Eligible.count(GV))
      return Reject("pointer-root-ineligible");
    const auto &Info = Eligible.find(GV)->second;
    void *Slot = Info.isArray
                     ? registry_.getArrayInfo(GV->getName().str())->baseAddr
                     : registry_.getStaticVarAddr(GV->getName().str());
    if (!Slot)
      return Reject("witness-root-not-registered");
    if (!registry_.isWithinExplicitPointerBounds(
            Slot, reinterpret_cast<uintptr_t>(Slot), sizeof(void *), false))
      return Reject("explicit-pointer-slot-bounds");
    void *Pointee = nullptr;
    std::memcpy(&Pointee, Slot, sizeof(Pointee));
    if (!Pointee)
      return Reject("witness-null-pointee");
    Witness.root = Pointer;
    Witness.address = reinterpret_cast<uintptr_t>(Pointee);
    if (PointerInt) {
      const auto *Add = cast<Operator>(IntegerRoot->getOperand(0));
      const Value *Offset = Add->getOperand(Add->getOperand(0) == PointerInt ? 1 : 0);
      auto Delta = evalWithAssumed(Offset, Assumed, 0);
      if (!Delta || Delta->isNegative())
        return Reject("invalid-integer-pointer-offset");
      bool Overflow = false;
      APInt BaseValue(sizeof(uintptr_t) * 8, Witness.address);
      APInt Target = Add->getOpcode() == Instruction::Add
                         ? BaseValue.uadd_ov(*Delta, Overflow)
                         : BaseValue.usub_ov(*Delta, Overflow);
      EJitFreeDimAssumptions AddressFacts = Assumed;
      AddressFacts.values[PointerInt] = Witness.address;
      auto Checked = evalWithAssumed(Add, AddressFacts, 0);
      if (Overflow || !Checked || *Checked != Target)
        return Reject("invalid-integer-pointer-offset");
      Witness.root = IntegerRoot;
      Witness.address = Target.getZExtValue();
    }
    GVPeriodMap Own;
    Own.insert({GV, Info});
    // Validate our own root without reading: another registration may still
    // veto this address. The full-map check below performs the only read.
    if (!findPeriodAbsoluteAddress(LI, *Root, Own, periodConstFieldMap_,
                                   registry_, DL, Assumed, &Witness))
      return nullptr;
  }
  // Replace only the authorized load result. Pointer-valued results are
  // evaluated with real dimension facts, not representative free-dim values.
  Constant *Result = tryReplacePeriodAbsoluteAddress(LI, *Root, Eligible,
                                         periodConstFieldMap_, registry_, DL,
                                         Assumed, &Witness);
  if (!Result && !preservedLoadReject_)
    return Reject("witness-candidate-rejected");
  return Result;
}

static const char *preservedTypeRejection(Type *Ty, const DataLayout &DL) {
  if (Ty->isIntegerTy())
    return Ty->getIntegerBitWidth() <= 128 ? nullptr : "unsupported-integer-width";
  if (Ty->isFloatTy() || Ty->isDoubleTy())
    return nullptr;
  if (Ty->isPointerTy())
    return Ty->getPointerAddressSpace() == 0 &&
                   DL.getPointerSize(0) == sizeof(uintptr_t) &&
                   !DL.isNonIntegralAddressSpace(0)
               ? nullptr
               : "unsupported-pointer-layout";
  return Ty->isVectorTy() ? "unsupported-vector-type"
                         : "unsupported-scalar-type";
}

Constant *EJitPreservedFieldPass::tryReplacePreservedLoadImpl(
    LoadInst *LI, const DataLayout &DL,
    const EJitFreeDimAssumptions &Assumed, unsigned Depth) {
  auto Reject = [&](const char *Reason) -> Constant * {
    preservedLoadReject_ = Reason;
    return nullptr;
  };
  if (Depth > 16 || !preservedFunctions_.count(LI->getFunction()) || LI->isVolatile() ||
      LI->isAtomic())
    return nullptr;
  bool Authorized =
      isPeriodConstLoad(LI, periodConstFieldMap_, DL, Assumed);
  for (const BoundPointerState &State : boundStates_)
    Authorized |=
        isBoundPeriodConstLoad(LI, State.boundArguments,
                               State.periodConstFields, DL, Assumed);
  if (!Authorized)
    return nullptr;
  Type *Ty = LI->getType();
  if (const char *Reason = preservedTypeRejection(Ty, DL))
    return Reject(Reason);
  EJitFreeDimAssumptions PointerFacts;
  const EJitFreeDimAssumptions *AddressFacts = &Assumed;
  if (Ty->isPointerTy()) {
    const uint16_t One = 1;
    if (DL.isLittleEndian() != (*reinterpret_cast<const uint8_t *>(&One) != 0))
      return Reject("witness-endian-mismatch");
    // Pointer values may escape to arbitrary live uses. A free-dim witness
    // for a scalar field is not permission to freeze which object is selected.
    PointerFacts = preservedArgs_;
    PointerFacts.phiInputs = Assumed.phiInputs;
    AddressFacts = &PointerFacts;
  }
  auto Address =
      getPreservedOffset(LI->getPointerOperand(), DL, *AddressFacts,
                         preservedPointerInputs_);
  if (!Address) {
    if (Constant *C = tryReplacePreservedPointerLoad(LI, DL, *AddressFacts, Depth))
      return C;
    return preservedLoadReject_ ? nullptr
                                : Reject("unknown-or-unbounded-address");
  }
  const uint64_t Offset = Address->second;
  const uint64_t Bytes = DL.getTypeStoreSize(Ty).getFixedValue();

  if (const auto *GV = dyn_cast<GlobalVariable>(Address->first)) {
    auto It = gvPeriodMap_.find(GV);
    if (It == gvPeriodMap_.end())
      return Reject("gv-not-period-registered");
    if (!isPeriodConstLoad(LI, periodConstFieldMap_, DL, Assumed))
      return Reject("gv-authorization-fallback-miss");
    const GVPeriodInfo &Info = It->second;
    auto Instance = preservedGlobalInstance(*GV, Info);
    if (!Instance)
      return Reject("missing-lifecycle-dependency");
    unsigned PeriodTags = 0;
    bool ValidShape = true;
    for (const MDOperand &Op : GV->getMetadata(MD_EJIT_METADATA)->operands())
      if (auto *Sub = dyn_cast<MDNode>(Op.get()))
        if (Sub->getNumOperands() >= 1)
          if (auto *Tag = dyn_cast<MDString>(Sub->getOperand(0)))
            if (Tag->getString() == TAG_EJIT_GROUP_INDEXED) {
              ++PeriodTags;
              auto *Size = Sub->getNumOperands() == 3
                               ? mdconst::dyn_extract<ConstantInt>(Sub->getOperand(2))
                               : nullptr;
              ValidShape &= Size && Size->getValue().getActiveBits() <= 64 &&
                            Size->getZExtValue() == Info.arraySize;
            } else if (Tag->getString() == TAG_EJIT_GROUP) {
              ++PeriodTags;
              ValidShape &= Sub->getNumOperands() == 2;
            }
    if (PeriodTags != 1 || !ValidShape || !GV->getValueType()->isSized())
      return Reject("ambiguous-or-unbounded-registration");
    if (GV->getValueType()->isPointerTy()) {
      // Registration describes this pointer SLOT, not the pointee extent.
      // Pointee field-offset metadata alone does not authorize its root value.
      if (!LI->hasMetadata(MD_EJIT_PERIOD_CONST))
        return Reject("pointer-root-value-not-authorized");
      if (!Ty->isPointerTy() || Offset ||
          GV->getValueType()->getPointerAddressSpace() != 0)
        return Reject("unsupported-pointer-slot-access");
      const void *Slot = nullptr;
      if (Info.isArray) {
        const auto *Registered = registry_.getArrayInfo(GV->getName().str());
        if (!Registered || Registered->periodName != Info.periodName ||
            Registered->arraySize != Info.arraySize)
          return Reject("registration-shape-mismatch");
        Slot = Registered->baseAddr;
      } else {
        if (*Instance != 0)
          return Reject("untracked-static-instance");
        Slot = registry_.getStaticVarAddr(GV->getName().str());
      }
      if (!Slot)
        return Reject("witness-root-not-registered");
      if (!registry_.isWithinExplicitPointerBounds(
              Slot, reinterpret_cast<uintptr_t>(Slot), Bytes, false))
        return Reject("explicit-pointer-slot-bounds");
      return readPreservedConstant(static_cast<const uint8_t *>(Slot), Bytes,
                                   0, Ty, DL);
    }
    TypeSize Extent = DL.getTypeAllocSize(GV->getValueType());
    if (Extent.isScalable() || Extent.getFixedValue() > INT64_MAX)
      return Reject("unsupported-object-extent");
    const uint8_t *Base = nullptr;
    if (Info.isArray) {
      auto *AT = dyn_cast<ArrayType>(GV->getValueType());
      const auto *Registered = registry_.getArrayInfo(GV->getName().str());
      if (!AT || !Registered || Registered->periodName != Info.periodName ||
          AT->getNumElements() != Info.arraySize ||
          Registered->arraySize != Info.arraySize)
        return Reject("registration-shape-mismatch");
      TypeSize Stride = DL.getTypeAllocSize(AT->getElementType());
      if (Stride.isScalable() ||
          !detail::fitsPreservedElement(Offset, Bytes, Stride.getFixedValue(),
                                        Info.arraySize, *Instance))
        return Reject("untracked-element-or-out-of-bounds");
      Base = static_cast<const uint8_t *>(Registered->baseAddr);
    } else {
      if (*Instance != 0)
        return Reject("untracked-static-instance");
      Base = static_cast<const uint8_t *>(
          registry_.getStaticVarAddr(GV->getName().str()));
    }
    if (!Base)
      return Reject("witness-root-not-registered");
    if (Ty->isPointerTy() &&
        (Offset > UINTPTR_MAX - reinterpret_cast<uintptr_t>(Base) ||
         !registry_.isWithinExplicitPointerBounds(
             Base, reinterpret_cast<uintptr_t>(Base) + Offset, Bytes)))
      return Reject("explicit-alias-bounds");
    Constant *Result =
        readPreservedConstant(Base, Extent.getFixedValue(), Offset, Ty, DL);
    return Result ? Result : Reject("object-read-out-of-bounds");
  }

  // Keep existing bounded borrowed views. This phase adds no delayed/group
  // borrows and retains no object beyond the existing compile callback.
  const auto *Arg = dyn_cast<Argument>(Address->first);
  Function *Root = LI->getModule()->getFunction(boundRootFunction_);
  if (!Arg || !Root)
    return nullptr;
  for (const BoundPointerState &State : boundStates_) {
    auto It = State.boundArguments.find(Arg);
    if (It == State.boundArguments.end())
      continue;
    unsigned Descriptors = 0;
    for (const auto &View : boundPointers_)
      Descriptors += View.argIndex == State.view.argIndex;
    unsigned Contracts = 0;
    for (const MDOperand &Op : Root->getMetadata(MD_EJIT_METADATA)->operands())
      if (auto *Sub = dyn_cast<MDNode>(Op.get()))
        if (Sub->getNumOperands() >= 3) {
          auto *Tag = dyn_cast<MDString>(Sub->getOperand(0));
          auto *Idx = mdconst::dyn_extract<ConstantInt>(Sub->getOperand(2));
          if (Tag && Tag->getString() == TAG_EJIT_BOUND_PTR && Idx &&
              Idx->getValue().getActiveBits() <= 32)
            Contracts += Idx->getZExtValue() == State.view.argIndex;
        }
    if (Descriptors != 1 || Contracts != 1)
      return Reject("ambiguous-bound-contract");
    MDNode *BoundMD = getBoundArgumentMetadata(*Root, State.view.argIndex);
    if (!BoundMD)
      return Reject("missing-bound-contract");
    auto *Period = dyn_cast<MDString>(BoundMD->getOperand(1));
    auto *Size = mdconst::dyn_extract<ConstantInt>(BoundMD->getOperand(3));
    auto Instance =
        Period ? preservedInstance(Period->getString()) : std::nullopt;
    if (!Instance || State.view.periodInstance != *Instance)
      return Reject("missing-bound-lifecycle-dependency");
    if (!Size || Size->getValue().getActiveBits() > 32 ||
        !Size->getZExtValue() || Size->getZExtValue() > State.view.size ||
        It->second > UINT64_MAX - Offset ||
        !isBoundPeriodConstLoad(LI, State.boundArguments,
                                State.periodConstFields, DL,
                                Assumed))
      return nullptr;
    return readPreservedConstant(State.view.rawPtr, Size->getZExtValue(),
                                 It->second + Offset, Ty, DL);
  }
  return nullptr;
}

Constant *EJitPreservedFieldPass::tryReplacePreservedLoad(LoadInst *LI,
                                                    const DataLayout &DL) {
  preservedLoadReject_ = nullptr;
  auto Reject = [&](const char *Reason) -> Constant * {
    preservedLoadReject_ = Reason;
    return nullptr;
  };
  Type *Ty = LI->getType();
  bool Authorized = isPeriodConstLoad(LI, periodConstFieldMap_, DL,
                                      preservedLoadArgs_);
  for (const BoundPointerState &State : boundStates_)
    Authorized |= isBoundPeriodConstLoad(LI, State.boundArguments,
        State.periodConstFields, DL, preservedLoadArgs_);
  if (!Authorized)
    return nullptr;
  if (!preservedFunctions_.count(LI->getFunction()))
    return Reject(preservedInitReject_ ? preservedInitReject_
                                       : "outside-preserved-closure");
  if (!LI->isSimple())
    return Reject("non-simple-load");
  if (const char *Reason = preservedTypeRejection(Ty, DL))
    return Reject(Reason);
  if (Constant *C = tryReplacePreservedLoadImpl(LI, DL, preservedLoadArgs_))
    return C;
  SmallPtrSet<const Value *, 16> Active, Visited;
  SmallVector<const PHINode *, 4> Phis;
  unsigned Count = 1;
  if (!collectPhiWitnesses(LI->getPointerOperand(), Active, Visited, Phis,
                           Count) || Phis.empty())
    return nullptr;

  // Only real dimension facts can make an edge unreachable. A free-dim
  // witness must not discard another live incoming value.
  auto Insert = preservedReachability_.try_emplace(LI->getFunction());
  PreservedReachability &Reach = Insert.first->second;
  if (Insert.second) {
    SmallPtrSet<const BasicBlock *, 32> VisitedBlocks;
    SmallVector<const BasicBlock *, 32> Work{&LI->getFunction()->getEntryBlock()};
    unsigned Budget = 4096;
    while (!Work.empty()) {
      const BasicBlock *BB = Work.pop_back_val();
      if (!VisitedBlocks.insert(BB).second)
        continue;
      if (!Budget--)
        return Reject("reachability-budget-exhausted");
      const auto *Br = dyn_cast<BranchInst>(BB->getTerminator());
      if (Br && Br->isConditional())
        if (auto Condition = evalWithAssumed(Br->getCondition(), preservedArgs_, 0)) {
          const BasicBlock *Next = Br->getSuccessor(Condition->isZero() ? 1 : 0);
          Reach.edges.insert({BB, Next});
          Work.push_back(Next);
          continue;
        }
      for (const BasicBlock *Next : successors(BB)) {
        if (!Budget--)
          return Reject("reachability-budget-exhausted");
        Reach.edges.insert({BB, Next});
        Work.push_back(Next);
      }
    }
    Reach.complete = true;
  }
  if (!Reach.complete)
    return Reject("reachability-budget-exhausted");
  DenseMap<const BasicBlock *, unsigned> Groups;
  SmallVector<SmallVector<const BasicBlock *, 4>, 4> Inputs;
  Count = 1;
  for (const PHINode *Phi : Phis) {
    if (Groups.count(Phi->getParent()))
      continue;
    Groups[Phi->getParent()] = Inputs.size();
    Inputs.emplace_back();
    for (unsigned I = 0; I != Phi->getNumIncomingValues(); ++I)
      if (Reach.edges.contains({Phi->getIncomingBlock(I), Phi->getParent()}) &&
          !llvm::is_contained(Inputs.back(), Phi->getIncomingBlock(I)))
        Inputs.back().push_back(Phi->getIncomingBlock(I));
    if (Inputs.back().empty() || Inputs.back().size() > kMaxPhiWitnesses / Count)
      return Reject("phi-witness-budget-or-unreachable");
    Count *= Inputs.back().size();
  }
  Constant *Common = nullptr;
  for (unsigned N = 0; N != Count; ++N) {
    EJitFreeDimAssumptions Selected = preservedLoadArgs_;
    unsigned Choice = N;
    SmallVector<const BasicBlock *, 4> Predecessors;
    for (const auto &Edges : Inputs) {
      Predecessors.push_back(Edges[Choice % Edges.size()]);
      Choice /= Edges.size();
    }
    for (const PHINode *Phi : Phis)
      Selected.phiInputs[Phi] = Phi->getIncomingValueForBlock(
          Predecessors[Groups.lookup(Phi->getParent())]);
    Constant *C = tryReplacePreservedLoadImpl(LI, DL, Selected);
    if (!C)
      return nullptr;
    if (Common && Common != C)
      return Reject("phi-values-differ");
    Common = C;
  }
  return Common;
}

PreservedAnalyses
EJitPreservedFieldPass::run(Function &F, FunctionAnalysisManager &AM) {
  Module *M = F.getParent();
  if (!M) {
    EJIT_DIAG_VERBOSE("struct-field run SKIP func=%s: no parent module",
                      F.getName().str().c_str());
    return PreservedAnalyses::all();
  }

  assert(mapsBuilt_ && "EJitPreservedFieldPass::initFromModule() must be "
                       "called before run()");

  const DataLayout &DL = M->getDataLayout();
  preservedRejects_.clear();

  // 1. Use cached module-level metadata maps (built once per module by
  //    initFromModule(), reused across all function runs).

  // Only authorized load results may change; live roots remain inputs.
  struct Replacement { LoadInst *LI; Constant *ConstVal; };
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

      bool IsMayConst =
          isPeriodConstLoad(LI, periodConstFieldMap_, DL, preservedLoadArgs_);
      for (const BoundPointerState &State : boundStates_)
        IsMayConst |= isBoundPeriodConstLoad(LI, State.boundArguments,
                                             State.periodConstFields, DL,
                                             preservedLoadArgs_);
#ifdef EJIT_DIAG_ENABLE
      periodConstLoads += IsMayConst;
#endif
      if (Constant *C = tryReplacePreservedLoad(LI, DL))
        replacements.push_back({LI, C});
      else if (IsMayConst)
        recordPreservedRejection();
      // Failure must not enter a legacy pattern that freezes a pointer base
      // or reads an unbounded pointee. Only a proven load result may change.
    }
  }

  // 4. Apply field replacements.
  bool changed = false;
  for (auto &R : replacements) {
    // Caller-first execution can erase a pointer borrowed by a later helper.
    // These evaluator aliases are outside the IR use list updated by RAUW.
    if (R.LI->getType()->isPointerTy())
      for (auto &Input : preservedPointerInputs_)
        if (Input.second == R.LI)
          Input.second = R.ConstVal;
    recordFrozenReplacement(R.LI, R.ConstVal, true, DL);
    R.LI->replaceAllUsesWith(R.ConstVal);
    recordValueReplacement(R.LI, R.ConstVal, true, DL, &preservedLoadArgs_);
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
                      replacements.size());
    EJIT_DIAG_VERBOSE("  loads total=%zu period_const=%zu replaced=%zu",
                      totalLoads, periodConstLoads,
                      replacements.size());
    if (gEJitDiagLevel >= EJIT_LOG_LVL_VERBOSE) {
      SmallVector<StringRef, 16> Reasons;
      for (const auto &Item : preservedRejects_)
        Reasons.push_back(Item.getKey());
      llvm::sort(Reasons);
      std::string Counts;
      for (StringRef Reason : Reasons)
        Counts += " " + Reason.str() + "=" +
                  std::to_string(preservedRejects_.lookup(Reason));
      EJIT_DIAG_VERBOSE("preserved-fold-summary func=%s marked=%zu folded=%zu "
                        "init=%s%s",
                        F.getName().str().c_str(), periodConstLoads,
                        replacements.size(),
                        preservedInitReject_ ? preservedInitReject_ : "ok",
                        Counts.c_str());
    }
  }
#endif
  LLVM_DEBUG(if (changed) dbgs() << "ejit-struct-field: replaced "
                                 << replacements.size()
                                 << " load(s) in " << F.getName() << "\n");
  return changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}
