//===----------------------------------------------------------------------===//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//===----------------------------------------------------------------------===//

#ifndef LLVM_EXECUTIONENGINE_EJIT_EJITFOLDSNAPSHOT_H
#define LLVM_EXECUTIONENGINE_EJIT_EJITFOLDSNAPSHOT_H

#include "llvm/ADT/StringRef.h"
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace llvm {
class Module;
class Value;
namespace ejit {
struct SpecializationContext;

struct EJitFoldValue {
  uint64_t site = 0, offset = 0;
  std::string function, object, type, value;
  bool offsetKnown = false, ambiguous = false;
};

struct EJitFoldSnapshot {
  EJitFoldSnapshot() = default;
  EJitFoldSnapshot(const EJitFoldSnapshot &) = delete;
  EJitFoldSnapshot &operator=(const EJitFoldSnapshot &) = delete;
  ~EJitFoldSnapshot();
  void finishCapture();
  mutable uint64_t reservation = 0;
  uint64_t epoch = 0, hashGeneration = 0, bytes = 512, budget = 0;
  uint32_t ownerGeneration = 0;
  std::string source;
  bool littleEndian = true, complete = true;
  uint32_t omitted = 0;
  std::vector<EJitFoldValue> fields;
  std::unordered_map<uint64_t, size_t> firstSite;
  void record(EJitFoldValue Value);
};

struct EJitFoldSnapshotStats {
  uint64_t reservedBytes = 0;
  uint64_t epoch = 1, budget = 0, bytes = 0, snapshots = 0;
  uint64_t dropped = 0, stale = 0;
  bool enabled = false;
};

inline constexpr uint64_t DefaultFoldSnapshotBudget = 64ull * 1024 * 1024;
inline constexpr const char *FoldSnapshotSiteMD = "ejit.fold.snapshot.site";

bool configureFoldSnapshots(bool Enabled, uint64_t BudgetBytes = 0);
std::string foldSnapshotSource(StringRef Bitcode);
std::string foldSnapshotObject(const Value *V, unsigned Depth = 0);
void resetFoldSnapshots();
EJitFoldSnapshotStats foldSnapshotStats();
std::shared_ptr<EJitFoldSnapshot>
beginFoldSnapshot(Module &M, const SpecializationContext &Ctx);
void finishFoldSnapshot(Module &M);
void retainFoldSnapshot(uint64_t Sequence,
                        std::shared_ptr<const EJitFoldSnapshot> Snapshot);
std::shared_ptr<const EJitFoldSnapshot>
getFoldSnapshot(uint64_t Sequence, uint64_t ExpectedEpoch = 0);

// Diagnostic-only views. They never reread application memory or authorize
// reuse.
void printFoldSnapshotSummary(const char *Name);
void printFoldSnapshotDifferences(const char *Name, uint32_t Start,
                                  uint32_t Limit);
void printFoldSnapshotValues(const char *Name, uint32_t Start, uint32_t Limit);
} // namespace ejit
} // namespace llvm

#endif
