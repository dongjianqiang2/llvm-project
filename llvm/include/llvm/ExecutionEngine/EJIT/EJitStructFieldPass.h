//===-- EJitStructFieldPass.h - JIT Constant Substitution Pass ------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_EXECUTIONENGINE_EJIT_EJITSTRUCTFIELDPASS_H
#define LLVM_EXECUTIONENGINE_EJIT_EJITSTRUCTFIELDPASS_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ExecutionEngine/EJIT/EJitBoundPtr.h"
#include "llvm/ExecutionEngine/EJIT/EJitCommon.h"
#include "llvm/ExecutionEngine/EJIT/EJitRuntimeState.h"
#include "llvm/IR/PassManager.h"
#include <limits>
#include <optional>
#ifdef EJIT_SRE_PGO_BRANCH_AUDIT
#include "llvm/ExecutionEngine/EJIT/EJitBranchProfile.h"
#include <vector>
#endif

namespace llvm {
class PHINode;
namespace ejit {

struct EJitAsanCapture;

struct GVPeriodInfo {
  std::string periodName;
  bool isArray;
  size_t arraySize;
};

using GVPeriodMap = DenseMap<const GlobalVariable *, GVPeriodInfo>;
using PeriodConstOffsetMap =
    DenseMap<const GlobalVariable *, SmallVector<uint64_t, 4>>;

/// Value boundaries the pass may assume while computing the address of a
/// period_const load. Used for both ejit_bound_ptr roots (where the value is the
/// offset of the borrowed object) and ejit_free_dim parameters (where it is the
/// witness the address is evaluated at). Local free-dim operation results also
/// appear here; their initializer inputs are deliberately absent.
using AssumedArgMap = DenseMap<const Value *, uint64_t>;

struct EJitFreeDimAssumptions {
  AssumedArgMap values;
  // Per-candidate PHI edges, not new free-dim permissions. Populated only by
  // the bounded all-incoming-values comparison; live SSA is never rewritten.
  DenseMap<const PHINode *, const Value *> phiInputs;
  // Set only while collecting validated local marker calls. The pass never
  // creates markers, so marker-free modules need no dependency graph walks.
  bool hasLocalMarkers = false;
};

struct EJitLocalWitnessPeriod {
  StringRef periodName;
  uint8_t instance;
};

/// PASS6: JIT-time specialization pass. Scans the module for load instructions
/// with !ejit.period_const metadata, reads the actual runtime values from process
/// memory via the PeriodArrayRegistry or a borrowed bound-pointer view, and
/// replaces the loads with LLVM constants.
class EJitStructFieldPass : public PassInfoMixin<EJitStructFieldPass> {
public:
  EJitStructFieldPass(PeriodArrayRegistry &reg,
                      ArrayRef<EJitBoundPointerView> boundPointers,
                      StringRef boundRootFunction = {},
                      ArrayRef<EJitLocalWitnessPeriod> localPeriods = {})
      : registry_(reg),
        boundPointers_(boundPointers.begin(), boundPointers.end()),
        boundRootFunction_(boundRootFunction.str()) {
    for (const auto &Period : localPeriods)
      localWitnessPeriods_.try_emplace(Period.periodName, Period.instance);
  }

  /// Compatibility constructor for direct pass users. The data pointer is
  /// borrowed for the duration of the pass and is never copied or freed.
  EJitStructFieldPass(PeriodArrayRegistry &reg, const uint8_t *rawPtr = nullptr,
                      uint32_t rawSize = 0, uint32_t boundArgIndex = 0,
                      StringRef boundRootFunction = {},
                      std::optional<uint8_t> boundPeriodInstance = std::nullopt)
      : registry_(reg), boundRootFunction_(boundRootFunction.str()) {
    if (rawPtr && rawSize)
      boundPointers_.push_back({rawPtr, rawSize, boundArgIndex,
                                boundPeriodInstance
                                    ? *boundPeriodInstance
                                    : std::numeric_limits<uint32_t>::max()});
  }

  /// Pre-build GV metadata maps from the Module (call once before run()).
  void initFromModule(Module &M);

#ifdef EJIT_SRE_PGO_BRANCH_AUDIT
  /// Identify loads using the same metadata and field-offset fallback as the
  /// replacement pass. The returned sites are read-only audit data.
  std::vector<EJitPeriodConstLoadSite>
  collectPeriodConstLoadSites(const Module &M) const;

  /// Add one monotonic i64 counter immediately before every period_const load.
  /// The later specialization may remove the load, but the counter remains at
  /// the original control-flow site in the temporary Tier-1 code.
  std::vector<EJitPeriodConstLoadSite> instrumentPeriodConstLoadSites(Module &M);

  /// Remove the temporary counter increments and backing global after profile
  /// matching, before final code optimization/publication.
  static void removePeriodConstLoadInstrumentation(Module &M);

  static constexpr const char *PeriodConstCounterName = "__ejit_period_const_hits";
  static constexpr const char *PeriodConstAuditSiteMD =
      "ejit.period_const.audit.site";
#endif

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
#ifdef EJIT_SRE_PGO_BRANCH_AUDIT
  template <typename ModuleT, typename OnLoad>
  std::vector<EJitPeriodConstLoadSite> inventory(ModuleT &M, OnLoad Found) const;
#endif

#ifdef EJIT_ASAN
  EJitAsanCapture *asanCapture_ = nullptr;
  bool asanNoFoldLoads_ = false;
#endif
  PeriodArrayRegistry &registry_;
  SmallVector<EJitBoundPointerView, kEJitMaxBoundPointers> boundPointers_;
  std::string boundRootFunction_;
  StringMap<uint8_t> localWitnessPeriods_;

  struct BoundPointerState {
    EJitBoundPointerView view;
    AssumedArgMap boundArguments;
    SmallVector<std::pair<uint64_t, uint64_t>, 4> periodConstFields;
    /// Period name from the ejit_bound_ptr annotation (empty when the bound
    /// metadata carries none); used by the worker verifier's report rows.
    std::string periodName;
  };
  SmallVector<BoundPointerState, kEJitMaxBoundPointers> boundStates_;
  void initBoundArgumentPropagation(Module &M);

  /// ejit_free_dim parameters, mapped to the witness their addresses are
  /// evaluated at (always 0). Consulted ONLY when computing the byte offset of
  /// a period_const load: the argument itself is never replaced, so the stores and
  /// the address arithmetic the source performs keep the live parameter. See
  /// initFreeDimAssumptions().
  EJitFreeDimAssumptions freeDimAssumptions_;
  void initFreeDimAssumptions(Module &M);

  // Cached metadata maps — built once per module, reused across functions.
  GVPeriodMap gvPeriodMap_;
  PeriodConstOffsetMap periodConstFieldMap_;
  bool mapsBuilt_ = false;
};

} // namespace ejit
} // namespace llvm

#endif
