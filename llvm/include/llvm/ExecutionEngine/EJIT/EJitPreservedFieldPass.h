// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#ifndef LLVM_EXECUTIONENGINE_EJIT_EJITPRESERVEDFIELDPASS_H
#define LLVM_EXECUTIONENGINE_EJIT_EJITPRESERVEDFIELDPASS_H

#include "llvm/ExecutionEngine/EJIT/EJitFieldFoldSupport.h"

namespace llvm::ejit {
// Identity values are evaluator facts, never substitutions for live arguments.
class EJitPreservedFieldPass : public EJitFieldFoldSupport,
                               public PassInfoMixin<EJitPreservedFieldPass> {
public:
  using EJitFieldFoldSupport::EJitFieldFoldSupport;
  void setPreservedDimensions(const SpecializationContext &Ctx);
  void initFromModule(Module &M);
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
  // Terminal phase: no field-witness evaluation may run after roots lose their
  // provenance. Remaining dynamic field accesses keep their runtime semantics.
  bool materializeStablePointerRoots(Module &M);

  // Final rejection counts for the most recent function run, not probe attempts.
  const StringMap<uint64_t> &preservedRejections() const {
    return preservedRejects_;
  }
  StringRef preservedInitializationRejection() const {
    return preservedInitReject_ ? preservedInitReject_ : "";
  }

private:
  bool preservedContextValid_ = false;
  SmallVector<std::pair<std::string, uint8_t>, 4> preservedDimensions_;
  EJitFreeDimAssumptions preservedArgs_;
  EJitFreeDimAssumptions preservedLoadArgs_;
  DenseMap<const Value *, const Value *> preservedPointerInputs_;
  struct PreservedReachability {
    bool complete = false;
    DenseSet<std::pair<const BasicBlock *, const BasicBlock *>> edges;
  };
  DenseMap<const Function *, PreservedReachability> preservedReachability_;
  SmallPtrSet<const Function *, 16> preservedFunctions_;
  StringMap<uint64_t> preservedRejects_;
  const char *preservedInitReject_ = nullptr;
  const char *preservedLoadReject_ = nullptr;
  void recordPreservedRejection();
  std::optional<uint8_t> preservedInstance(StringRef Period) const;
  std::optional<uint8_t> preservedGlobalInstance(
      const GlobalVariable &GV, const GVPeriodInfo &Info) const;
  void initPreservedDimensions(Module &M);
  bool isRegisteredPointerRootLoad(const LoadInst *LI) const;
  bool canMaterializePointerRoot(LoadInst *LI, const DataLayout &DL) const;
  bool isAuthorizedPreservedLoad(LoadInst *LI, const DataLayout &DL,
                                 const EJitFreeDimAssumptions &Assumed) const;
  Constant *tryReplacePreservedLoad(LoadInst *LI, const DataLayout &DL);
  Constant *tryReplacePreservedLoadImpl(
      LoadInst *LI, const DataLayout &DL,
      const EJitFreeDimAssumptions &Assumed, unsigned Depth = 0);
  Constant *tryReplacePreservedPointerLoad(
      LoadInst *LI, const DataLayout &DL,
      const EJitFreeDimAssumptions &Assumed, unsigned Depth);

};
} // namespace llvm::ejit

#endif
