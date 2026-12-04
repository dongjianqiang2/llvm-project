//===-- EJitVersionCodeHash.h - Post-fixup entry diagnostics ----*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_EXECUTIONENGINE_EJIT_EJITVERSIONCODEHASH_H
#define LLVM_EXECUTIONENGINE_EJIT_EJITVERSIONCODEHASH_H

#include "llvm/ExecutionEngine/Orc/LinkGraphLinkingLayer.h"
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace llvm::ejit {
enum class VersionHashStatus : uint8_t {
  NotCaptured,
  Ok,
  MissingRoot,
  AmbiguousRoot,
  InvalidEntry,
  Budget,
  UnsupportedArch,
  UnsupportedEdge,
  UnsupportedTarget,
  InvalidFixup,
  LinkFailed
};

const char *versionHashStatusName(VersionHashStatus S);

enum class VersionCodeHashStage : uint8_t {
  LinkedImage,
  LinkFailed,
  NotCaptured
};

struct VersionCodeHash {
  VersionCodeHashStage Stage = VersionCodeHashStage::NotCaptured;
  VersionHashStatus RawStatus = VersionHashStatus::NotCaptured;
  VersionHashStatus ExecStatus = VersionHashStatus::NotCaptured;
  VersionHashStatus NormalizedStatus = VersionHashStatus::NotCaptured;
  std::array<uint8_t, 32> Raw{}, ExecRaw{}, Normalized{};
  uint64_t EntryAddress = 0, EntryBytes = 0, ExecBytes = 0, StubBytes = 0,
           GOTBytes = 0;
  uint32_t StubBlocks = 0, GOTBlocks = 0, EntryRelocations = 0;
  // First failing edge, when applicable. Offset is relative to the entry.
  uint32_t EdgeKind = 0;
  int64_t EdgeOffset = 0;
};

// Raw: literal SHA-256 of the named, sized executable symbol's post-fixup
// bytes, not other code/rodata or bytes read from an executor address.
// ExecRaw: concatenate nonempty executable block bytes in increasing linked
// address order (includes helpers, stubs and in-block padding; no gaps).
// Normalized: relocation-aware entry diagnostic, never an equivalence proof.
VersionCodeHash computeVersionCodeHash(jitlink::LinkGraph &G, StringRef Root);

struct VersionCodeHashRequest {
  uint64_t Sequence;
  std::string Root;
};

// Lookup returns the exact object symbol spelling, or nullopt for unrelated
// materializations. Install after other plugins that rewrite finalized code.
// Callbacks may run concurrently. The captured sequence identifies the row;
// the result is fixed-size and owns no strings or graph handles.
std::shared_ptr<orc::LinkGraphLinkingLayer::Plugin> createVersionCodeHashPlugin(
    std::function<std::optional<VersionCodeHashRequest>(StringRef JD)> Resolve,
    std::function<void(uint64_t Sequence, VersionCodeHash)> Sink);
} // namespace llvm::ejit

#endif
