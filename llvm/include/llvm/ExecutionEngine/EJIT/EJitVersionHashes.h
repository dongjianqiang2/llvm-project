//===----------------------------------------------------------------------===//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//===----------------------------------------------------------------------===//

#ifndef LLVM_EXECUTIONENGINE_EJIT_EJITVERSIONHASHES_H
#define LLVM_EXECUTIONENGINE_EJIT_EJITVERSIONHASHES_H

#include "llvm/ADT/StringRef.h"
#include <array>
#include <cstdint>
#include <memory>

namespace llvm {
class Module;
namespace orc {
class ObjectLinkingLayer;
}
namespace ejit {
struct SpecializationContext;
using VersionDigest = std::array<uint8_t, 32>;
constexpr uint32_t VersionHashCapacity = 16384;

struct VersionMachineHashes {
  VersionDigest entryRaw{}, codeRaw{}, normalized{};
  uint64_t entryAddress = 0, entryBytes = 0, codeBytes = 0;
  uint32_t stubBlocks = 0, gotBlocks = 0, relocations = 0, unsupported = 0;
  uint64_t stubBytes = 0, gotBytes = 0;
  uint32_t rawStatus = 0, execStatus = 0, normStatus = 0, edgeKind = 0;
  int64_t edgeOffset = 0;
  bool valid = false, entryPresent = false, normalizedValid = false;
};

enum class VersionHashStage : uint8_t {
  IR,
  Linked,
  Failed,
  Reused,
  Unavailable
};
struct VersionHashRecord {
  uint64_t sequence = 0, key = 0, irBytes = 0, reusedFrom = 0;
  uint32_t tier = 0, optLevel = 0;
  uint32_t ownerGeneration = 0, versions[4]{};
  uint64_t foldSnapshotEpoch = 0, successSequence = 0;
  char source[65]{};
  uint8_t dimCount = 0, dims[4]{};
  char name[192]{}, dylib[96]{}, periods[4][32]{};
  bool truncated = false, irValid = false, linkClaimed = false;
  VersionHashStage stage = VersionHashStage::IR;
  VersionDigest irRaw{}, irNormalized{}, irEntryNormalized{};
  VersionMachineHashes machine;
};

struct VersionHashStats {
  uint32_t count = 0, capacity = VersionHashCapacity;
  uint64_t full = 0, stale = 0, failed = 0;
  uint64_t generation = 1, firstSequence = 0;
  bool enabled = false;
};

bool configureVersionHashes(bool Enable);
bool acquireAutomaticVersionHashes();
void releaseAutomaticVersionHashes();
uint64_t nextVersionCodeAttempt();
void resetVersionHashes();
VersionHashStats versionHashStats();
bool getVersionHash(uint32_t Index, VersionHashRecord &Out,
                    uint64_t ExpectedGeneration = 0);
uint64_t captureVersionIR(const Module &M, const SpecializationContext &Ctx,
                          StringRef Dylib);
bool findVersionHash(StringRef Dylib, VersionHashRecord &Out);
void discardPendingVersionIR(StringRef Dylib);
void failPendingVersionIR(StringRef Dylib);
void completeVersionHash(uint64_t Sequence, const VersionMachineHashes &Code,
                         VersionHashStage Stage = VersionHashStage::Linked);
void completeVersionHashReuse(uint64_t Sequence, uint64_t SourceSequence,
                              const void *PhysicalFunction);
void printVersionHashes(const char *Name, uint32_t Start, uint32_t Limit);
void printVersionHashSummary(const char *Name);
void addVersionHashPlugin(orc::ObjectLinkingLayer &Layer);

} // namespace ejit
} // namespace llvm
#endif
