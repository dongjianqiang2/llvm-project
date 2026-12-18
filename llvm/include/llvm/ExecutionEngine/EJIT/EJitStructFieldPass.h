//===-- EJitStructFieldPass.h - JIT Constant Substitution Pass ------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_EXECUTIONENGINE_EJIT_EJITSTRUCTFIELDPASS_H
#define LLVM_EXECUTIONENGINE_EJIT_EJITSTRUCTFIELDPASS_H

#include "llvm/ExecutionEngine/EJIT/EJitFieldFoldSupport.h"

namespace llvm::ejit {

struct EJitAsanCapture;

/// PASS6: JIT-time specialization pass. Scans the module for load instructions
/// with !ejit.period_const metadata, reads the actual runtime values from process
/// memory via the PeriodArrayRegistry or a borrowed bound-pointer view, and
/// replaces the loads with LLVM constants.
class EJitStructFieldPass : public EJitFieldFoldSupport,
                            public PassInfoMixin<EJitStructFieldPass> {
public:
  using EJitFieldFoldSupport::EJitFieldFoldSupport;
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);

#ifdef EJIT_ASAN
  void setAsanCapture(EJitAsanCapture *Capture) {
    asanCapture_ = Capture;
  }

  /// ASAN mode keeps the version annotation-blind: period_const and
  /// bound-pointee folds are suppressed so the business computation reads
  /// the real memory (dimension substitution — caller-provided runtime
  /// facts — still folds). Surviving annotated loads flow into the drift
  /// walk with the compile-time observed value as baseline.
  void setAsanNoFoldLoads(bool NoFold) {
    asanNoFoldLoads_ = NoFold;
  }

  /// Final-module drift walk (pipeline end, BEFORE stub emission): classify
  /// every surviving annotated load — bound-anchored survivors become
  /// drift entry records, others count into driftUncovered with a reason —
  /// and enumerate every registered object's annotated fields into the
  /// capture for the full-scope probe watch.
  void captureDriftSites(const Module &M, EJitAsanCapture &Capture) const;
#endif

private:
#ifdef EJIT_ASAN
  EJitAsanCapture *asanCapture_ = nullptr;
  bool asanNoFoldLoads_ = false;
#endif
};
} // namespace llvm::ejit

#endif
