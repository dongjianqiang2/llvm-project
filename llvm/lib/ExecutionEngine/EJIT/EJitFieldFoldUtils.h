// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#ifndef LLVM_LIB_EXECUTIONENGINE_EJIT_EJITFIELDFOLDUTILS_H
#define LLVM_LIB_EXECUTIONENGINE_EJIT_EJITFIELDFOLDUTILS_H

#include "llvm/ExecutionEngine/EJIT/EJitFieldFoldSupport.h"
#include "llvm/ADT/APInt.h"

#ifdef EJIT_ASAN
namespace llvm::ejit {
struct EJitAsanCapture;
}
#endif

namespace llvm::ejit::fieldfold {
bool isStaticPeriodRoot(const GlobalVariable &GV, const GVPeriodInfo &Info);

struct PreservedPointerWitness {
  const AssumedArgMap &dimensions;
  const SmallVectorImpl<std::pair<std::string, uint8_t>> &instances;
  const Value *root = nullptr;
  uintptr_t address = 0;
  const DenseMap<const Value *, const Value *> *pointerInputs = nullptr;
  const char **rejection = nullptr;
  const Function *entry = nullptr;
  const GlobalVariable *legacyPointerRoot = nullptr;
};

bool matchesFlattenedPreservedArrayRow(
    const Value *Ptr, StringRef Period, uint64_t Offset, uint64_t Stride,
    uint64_t Extent, uint64_t Bytes, const DataLayout &DL,
    const EJitFreeDimAssumptions &Assumed, const PreservedPointerWitness &Witness);

inline constexpr unsigned kMaxPhiWitnesses = 16;
inline constexpr unsigned kMaxPhiWitnessNodes = 64;

/// The global and (for pointer roots) pointee base a period_const fold read,
/// reported back to the caller so it can attribute the folded value to its
/// shared-memory source.
struct FoldSource {
  const GlobalVariable *global = nullptr;
  uintptr_t pointee = 0;
};

Function *getDirectCallee(CallBase &CB);

const Value *getSelectedWitnessInput(const Value *V,
                                    const EJitFreeDimAssumptions &Assumed);

std::optional<APInt>
evalWithAssumed(const Value *V, const EJitFreeDimAssumptions &Assumed,
                unsigned Depth);

MDNode *getBoundArgumentMetadata(const Function &F, unsigned ArgIndex);

bool isPeriodConstLoad(const LoadInst *LI,
                           const PeriodConstOffsetMap &periodConstFieldMap,
                           const DataLayout &DL,
                           const EJitFreeDimAssumptions &Assumed);

bool
isBoundPeriodConstLoad(LoadInst *LI, const AssumedArgMap &BoundArguments,
                    ArrayRef<std::pair<uint64_t, uint64_t>> PeriodConstFields,
                    const DataLayout &DL,
                    const EJitFreeDimAssumptions &Assumed);

bool hasAbsoluteAddressContract(const Function &F,
                                       StringRef PeriodName);

std::optional<APInt>
getAbsoluteTarget(const Value *Ptr, const DataLayout &DL,
                  const EJitFreeDimAssumptions &Assumed,
                  bool *UsedAssumption = nullptr,
                  const PreservedPointerWitness *Witness = nullptr);

bool absoluteRangeContains(uintptr_t Base, uint64_t ObjectSize,
                                  uintptr_t Target, uint64_t AccessSize,
                                  uint64_t &Relative);

bool
absoluteGEPChainFitsObject(const Value *Ptr, const DataLayout &DL,
                           const EJitFreeDimAssumptions &Assumed,
                           uintptr_t ObjectBase, uint64_t ObjectSize,
                           const PreservedPointerWitness *Witness = nullptr);

const uint8_t *findPeriodAbsoluteAddress(
    LoadInst *LI, const Function &F, const GVPeriodMap &gvMap,
    const PeriodConstOffsetMap &periodConstFieldMap, PeriodArrayRegistry &reg,
    const DataLayout &DL, const EJitFreeDimAssumptions &Assumed,
    const PreservedPointerWitness *Witness = nullptr,
    FoldSource *Source = nullptr);

Constant *tryReplacePeriodAbsoluteAddress(
    LoadInst *LI, const Function &F, const GVPeriodMap &gvMap,
    const PeriodConstOffsetMap &periodConstFieldMap, PeriodArrayRegistry &reg,
    const DataLayout &DL, const EJitFreeDimAssumptions &Assumed,
    const PreservedPointerWitness *Witness = nullptr,
    FoldSource *Source = nullptr);

Constant *readPreservedConstant(const uint8_t *Data, uint64_t Size,
                                       uint64_t Offset, Type *Ty,
                                       const DataLayout &DL);

bool collectPhiWitnesses(
    const Value *V, SmallPtrSetImpl<const Value *> &Active,
    SmallPtrSetImpl<const Value *> &Visited,
    SmallVectorImpl<const PHINode *> &Phis, unsigned &Witnesses,
    unsigned Depth = 0, bool AllowPointerPhis = false,
    SmallVectorImpl<const SelectInst *> *Selects = nullptr);

Constant *
tryReplacePeriodPointerBase(LoadInst *LI, const GVPeriodMap &gvMap,
                            PeriodArrayRegistry &reg, const DataLayout &DL);

Constant *tryReplaceBoundPointer(LoadInst *LI, const uint8_t *Data,
                                        uint32_t Size,
                                        const AssumedArgMap &BoundArguments,
                                        const DataLayout &DL,
                                        const EJitFreeDimAssumptions &Assumed);

Constant *
tryReplaceDirectGV(LoadInst *LI, const GlobalVariable *GV,
                   const GVPeriodMap &gvMap, PeriodArrayRegistry &reg,
                   const DataLayout &DL);

Constant *
tryReplaceDirectGEP(LoadInst *LI, const Value *PtrOp, const GVPeriodMap &gvMap,
                    const PeriodConstOffsetMap &Fields, PeriodArrayRegistry &reg,
                    const DataLayout &DL, const EJitFreeDimAssumptions &Assumed,
                    const StringMap<uint8_t> *LocalPeriods);

Constant *
tryReplaceIndirect(LoadInst *LI, const Value *PtrOp,
                   const GVPeriodMap &gvMap, PeriodArrayRegistry &reg,
                   const DataLayout &DL);

Constant *tryReplacePhiWitness(
    LoadInst *LI, const GVPeriodMap &Globals, const PeriodConstOffsetMap &Fields,
    PeriodArrayRegistry &Registry, const DataLayout &DL,
    const EJitFreeDimAssumptions &Assumed,
    const StringMap<uint8_t> *LocalPeriods, FoldSource *Source = nullptr,
    EJitFreeDimAssumptions *EffAssumed = nullptr);

void logReplaceFailure(LoadInst *LI, const GVPeriodMap &gvMap,
                              PeriodArrayRegistry &reg, const DataLayout &DL,
                              const EJitFreeDimAssumptions &Assumed);

#ifdef EJIT_ASAN
void captureAsan(EJitAsanCapture &Capture, LoadInst &LI, Constant *Frozen,
                 FoldSource Source, bool Absolute,
                 const GVPeriodMap &Periods, PeriodArrayRegistry &Reg,
                 const DataLayout &DL, const EJitFreeDimAssumptions &Assumed);
void captureBoundAsan(EJitAsanCapture &Capture, LoadInst &LI,
                      Constant *Frozen, const uint8_t *Data, uint32_t DataSize,
                      StringRef PeriodName, const AssumedArgMap &BoundArguments,
                      const DataLayout &DL,
                      const EJitFreeDimAssumptions &Assumed);
#endif
} // namespace llvm::ejit::fieldfold

#endif
