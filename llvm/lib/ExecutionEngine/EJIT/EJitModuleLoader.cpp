//===-- EJitModuleLoader.cpp - Bitcode Lookup -----------------------------===//

#include "llvm/ExecutionEngine/EJIT/EJitModuleLoader.h"
#include "llvm/Bitcode/BitcodeReader.h"
#include "llvm/ExecutionEngine/EJIT/EJitCommon.h"
#include "llvm/ExecutionEngine/EJIT/EJitDiag.h"
#include "llvm/ExecutionEngine/EJIT/EJitFuncRegistry.h"
#include "llvm/ExecutionEngine/EJIT/EJitLifecycleRegistry.h"
#include "llvm/ExecutionEngine/EJIT/EJitRegistryEntry.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/MemoryBuffer.h"
#include <algorithm>

using namespace llvm;
using namespace llvm::ejit;

bool EJitModuleLoader::registerVersionPolicy(const std::string &funcName,
                                            uint32_t policy) {
  if (funcName.empty() || policy > EJIT_VERSION_POLICY_SELECTED)
    return false;
  uint32_t idx = EJitFuncRegistry::instance().resolveAssign(funcName);
  if (idx == kEJitInvalidFuncIndex)
    return false;
  auto Inserted = versionPolicies_.emplace(
      idx, VersionPolicyEntry{funcName, policy});
  return Inserted.second ||
         (Inserted.first->second.funcName == funcName &&
          Inserted.first->second.policy == policy);
}

uint32_t EJitModuleLoader::getVersionPolicy(uint32_t funcIdx) const {
  auto It = versionPolicies_.find(funcIdx);
  return It == versionPolicies_.end() ? uint32_t(EJIT_VERSION_POLICY_INHERIT)
                                     : It->second.policy;
}

uint64_t EJitModuleLoader::versionPolicyFingerprint() const {
  if (versionPolicies_.empty())
    return 0;
  std::vector<const VersionPolicyEntry *> Ordered;
  Ordered.reserve(versionPolicies_.size());
  for (const auto &KV : versionPolicies_)
    Ordered.push_back(&KV.second);
  std::sort(Ordered.begin(), Ordered.end(), [](const auto *A, const auto *B) {
    return A->funcName < B->funcName;
  });
  uint64_t Hash = 14695981039346656037ULL;
  auto Add = [&](uint8_t Byte) {
    Hash ^= Byte;
    Hash *= 1099511628211ULL;
  };
  for (const auto *Entry : Ordered) {
    for (unsigned char Byte : Entry->funcName)
      Add(Byte);
    Add(0);
    Add(static_cast<uint8_t>(Entry->policy));
  }
  return Hash ? Hash : 1;
}

std::vector<std::pair<std::string, uint32_t>>
EJitModuleLoader::versionPoliciesByName() const {
  std::vector<std::pair<std::string, uint32_t>> Out;
  Out.reserve(versionPolicies_.size());
  for (const auto &KV : versionPolicies_)
    Out.emplace_back(KV.second.funcName, KV.second.policy);
  std::sort(Out.begin(), Out.end(),
            [](const auto &A, const auto &B) { return A.first < B.first; });
  return Out;
}

bool EJitModuleLoader::registerBitcode(const std::string &funcName,
                                       const uint8_t *data, size_t size) {
  // Reject malformed payloads up front; the caller propagates the failure to
  // ejit_init (never builds a half-registered taskpool).
  if (!data || size == 0) {
    EJIT_DIAG("bitcode register reject name=%s data=%p size=%zu",
              funcName.c_str(), static_cast<const void *>(data), size);
    return false;
  }
  // Dense, order-independent funcIndex assigned ONCE by name in the process-
  // global registry. The wrapper backfills the SAME value into its per-function
  // global, so the index it requests always selects this bitcode. Distinct
  // names get distinct dense indices (a monotonic counter), so two functions
  // can never alias one slot; capacity exhaustion is a clean rejection.
  uint32_t idx = EJitFuncRegistry::instance().resolveAssign(funcName);
  if (idx == kEJitInvalidFuncIndex) {
    EJIT_DIAG("bitcode register reject name=%s: func index exhausted",
              funcName.c_str());
    return false; // funcIndex capacity exhausted.
  }
  auto It = entriesByFuncIdx_.find(idx);
  if (It != entriesByFuncIdx_.end()) {
    // An occupied slot is always the same name re-registering (the counter
    // registry never hands two names the same index).
    if (It->second.funcName != funcName) {
      EJIT_DIAG("bitcode register reject name=%s idx=%u: name collision",
                funcName.c_str(), idx);
      return false; // defensive: unreachable with the counter registry.
    }
    // Same name, same payload (data ptr + size): idempotent success. A
    // different payload is rejected (the original bitcode, funcIndex and any
    // live cache are kept) rather than silently swapped.
    if (It->second.data == data && It->second.size == size) {
      EJIT_DIAG_DEBUG("bitcode register idempotent name=%s idx=%u",
                      funcName.c_str(), idx);
      return true;
    }
    EJIT_DIAG("bitcode register reject name=%s idx=%u: payload changed",
              funcName.c_str(), idx);
    return false;
  }
  Entry E;
  E.funcName = funcName;
  E.data = data;
  E.size = size;
  entriesByFuncIdx_.emplace(idx, std::move(E));
  EJIT_DIAG_VERBOSE("bitcode registered name=%s idx=%u data=%p size=%zu",
                    funcName.c_str(), idx, static_cast<const void *>(data),
                    size);
  return true;
}

Expected<StringRef>
EJitModuleLoader::getBitcodeByFuncIdx(uint32_t funcIdx) const {
  auto It = entriesByFuncIdx_.find(funcIdx);
  if (It == entriesByFuncIdx_.end())
    return make_error<StringError>("No bitcode registered for funcIdx: " +
                                       std::to_string(funcIdx),
                                   inconvertibleErrorCode());
  const Entry &E = It->second;
  return StringRef(reinterpret_cast<const char *>(E.data), E.size);
}

const std::string &
EJitModuleLoader::getFuncNameByFuncIdx(uint32_t funcIdx) const {
  auto It = entriesByFuncIdx_.find(funcIdx);
  if (It != entriesByFuncIdx_.end())
    return It->second.funcName;
  static const std::string empty;
  return empty;
}

const EJitModuleLoader::FuncMeta &
EJitModuleLoader::getOrCacheFuncMeta(uint32_t funcIdx) {
  auto it = funcMetaCache_.find(funcIdx);
  if (it != funcMetaCache_.end())
    return it->second;

  EJIT_DIAG_DEBUG("getOrCacheFuncMeta: building meta for funcIdx=%u", funcIdx);
  FuncMeta &meta = funcMetaCache_[funcIdx];
  auto Eit = entriesByFuncIdx_.find(funcIdx);
  if (Eit == entriesByFuncIdx_.end()) {
    EJIT_DIAG("getOrCacheFuncMeta FAIL funcIdx=%u: not registered", funcIdx);
    return meta;
  }
  const std::string FuncName = Eit->second.funcName;

  auto bitcode = getBitcodeByFuncIdx(funcIdx);
  if (!bitcode) {
    EJIT_DIAG("getOrCacheFuncMeta FAIL funcIdx=%u func=%s: bitcode lookup error",
              funcIdx, FuncName.c_str());
    consumeError(bitcode.takeError());
    return meta;
  }

  auto Ctx = std::make_unique<LLVMContext>();
  auto Buf = MemoryBuffer::getMemBuffer(
      *bitcode, "meta_" + std::to_string(funcIdx) + ".bc",
      /*RequiresNullTerminator=*/false);
  auto MOrErr = parseBitcodeFile(Buf->getMemBufferRef(), *Ctx);
  if (!MOrErr) {
    EJIT_DIAG("getOrCacheFuncMeta FAIL funcIdx=%u func=%s: parse bitcode error",
              funcIdx, FuncName.c_str());
    consumeError(MOrErr.takeError());
    return meta;
  }

  for (Function &F : (*MOrErr)->functions()) {
    if (F.isDeclaration() || F.getName() != FuncName)
      continue;

    MDNode *MD = F.getMetadata(MD_EJIT_METADATA);
    if (!MD)
      break;

    for (const MDOperand &Op : MD->operands()) {
      auto *Sub = dyn_cast<MDNode>(Op.get());
      if (!Sub || Sub->getNumOperands() < 3)
        continue;
      auto *Tag = dyn_cast<MDString>(Sub->getOperand(0));
      if (!Tag)
        continue;
      if (Tag->getString() == TAG_EJIT_BOUND_PTR) {
        auto *ArgIndexMD =
            mdconst::dyn_extract<ConstantInt>(Sub->getOperand(2));
        if (!ArgIndexMD)
          continue;
        uint64_t ArgIndex = ArgIndexMD->getZExtValue();
        if (ArgIndex < F.arg_size() &&
            F.getArg(static_cast<unsigned>(ArgIndex))->getType()->isPointerTy())
          meta.boundPointerArgIndices.push_back(
              static_cast<uint32_t>(ArgIndex));
        continue;
      }
      if (Tag->getString() != TAG_EJIT_DIM)
        continue;
      auto *PN = dyn_cast<MDString>(Sub->getOperand(1));
      if (PN && meta.dimCount < 4) {
        // Read the explicit dimType slot the wrapper used, BY NAME, from the
        // process-global lifecycle registry — the loader never re-derives or
        // re-sorts it. Unregistered lifecycle → kEJitInvalidDimType (the
        // compile driver then rejects the request).
        meta.periodNames[meta.dimCount] = PN->getString().str();
        meta.dimTypes[meta.dimCount] =
            EJitLifecycleRegistry::instance().lookup(PN->getString());
        ++meta.dimCount;
      }
    }
    break;
  }
  return meta;
}
