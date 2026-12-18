//===-- EJitOrcEngine.cpp - OrcJIT Engine Wrapper -------------------------===//

#include "llvm/ExecutionEngine/EJIT/EJitOrcEngine.h"
#include "EJitCodePoolCounters.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/Bitcode/BitcodeReader.h"
#include "llvm/Config/Targets.h"
#ifdef EJIT_ASAN
#include "EJitAsanState.h"
#endif
#include "llvm/ExecutionEngine/EJIT/EJitAtomic.h"
#include "llvm/ExecutionEngine/EJIT/EJitDiag.h"
#include "llvm/ExecutionEngine/EJIT/EJitLibcallStubs.h"
#include "llvm/ExecutionEngine/EJIT/EJitLinkDiagPlugin.h"
#include "llvm/ExecutionEngine/EJIT/EJitLinkOptimizationPlugin.h"
#include "llvm/ExecutionEngine/EJIT/EJitOptimizer.h"
#include "llvm/ExecutionEngine/EJIT/EJitReuseDiagnostics.h"
#include "llvm/ExecutionEngine/EJIT/EJitRuntimeState.h"
#include "llvm/ExecutionEngine/EJIT/EJitStructFieldPass.h"
#include "llvm/ExecutionEngine/EJIT/EJitVersionHashes.h"
#include "llvm/ExecutionEngine/Orc/Core.h"
#include "llvm/ExecutionEngine/Orc/LLJIT.h"
#include "llvm/ExecutionEngine/Orc/ObjectLinkingLayer.h"
#include "llvm/ExecutionEngine/Orc/Shared/ExecutorSymbolDef.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/LegacyPassManager.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"
#include "llvm/IR/PassManager.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/CodeGen.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Target/TargetMachine.h"
#include "llvm/TargetParser/Triple.h"
#include "llvm/Transforms/EmbeddedJIT/EJitFreeDim.h"
#include "llvm/Transforms/Utils/Cloning.h"
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <string>

#ifdef EJIT_FREESTANDING
#include "llvm/ExecutionEngine/EJIT/EJitBareMetal.h"
#else
#include <mutex>
#endif

#ifdef EJIT_SRE_CODE_POOL
#include "llvm/ExecutionEngine/EJIT/EJitCodePoolMemoryManager.h"
#include "llvm/ExecutionEngine/EJIT/EJitSrePlatform.h"
#endif
#include "llvm/ExecutionEngine/EJIT/EJitSharedTaskPoolState.h"

using namespace llvm;
using namespace llvm::ejit;

EJitReuseDiagnosticStore &llvm::ejit::reuseDiagnosticStore() {
  static EJitReuseDiagnosticStore Store;
  return Store;
}

void llvm::ejit::printReuseDiagnostic(const EJitReuseDiagnostic &R, bool ShowDetails) {
  if (R.frozen.available || StringRef(R.reason) == "PREFIX_IR_DIFF") {
    EJIT_DIAG_RAW("[REUSE_DIAG] seq=%llu frozen_available=%u frozen_compared=%u frozen_different=%u "
                  "shown=%u incomplete=%u (recorded substitutions, not verifier)",
                  (unsigned long long)R.sequence, R.frozen.available ? 1u : 0u,
                  R.frozen.compared, R.frozen.different,
                  ShowDetails && R.level >= 2 ? R.frozen.shown : 0,
                  R.frozen.incomplete ? 1u : 0u);
    if (ShowDetails && R.level >= 2)
      for (unsigned I = 0; I < R.frozen.shown; ++I) {
        const auto &D = R.frozen.differences[I];
        EJIT_DIAG_RAW("[REUSE_DIAG] seq=%llu MAYCONST_VALUE_DIFF site=%llu "
                      "origin=%s peer_frozen=%s request_frozen=%s",
                      (unsigned long long)R.sequence,
                      (unsigned long long)D.site, D.origin, D.peer, D.request);
      }
  }
  EJIT_DIAG_RAW("[REUSE_DIAG] seq=%llu entry=%s func=%u stage=%s reason=%s "
                "action=%s generation=%u attempt=%llu group=%llu group_gen=%llu "
                "peer_group=%llu peer_code=%llu repeats=%llu truncated=%u detail=%s",
                (unsigned long long)R.sequence, R.entry, R.identity.funcIndex,
                R.stage, R.reason, R.action, R.identity.generation,
                (unsigned long long)R.identity.attemptToken,
                (unsigned long long)R.identity.groupId,
                (unsigned long long)R.identity.groupGeneration,
                (unsigned long long)R.peerGroup, (unsigned long long)R.peerCode,
                (unsigned long long)R.repeats, unsigned(R.truncated), R.detail);
  for (unsigned I = 0; I < R.identity.numDims && I < kEJitMaxRequestDims; ++I)
    EJIT_DIAG_RAW("[REUSE_DIAG] seq=%llu dim=%u instance=%u version=%u",
                  (unsigned long long)R.sequence, R.identity.dims[I].dimType,
                  R.identity.dims[I].instanceId, R.identity.versions[I]);
  if (ShowDetails && R.level >= 2 && (R.left[0] || R.right[0])) {
    EJIT_DIAG_RAW("[REUSE_DIAG] seq=%llu first_diff_line=%u byte=%llu "
                  "left(peer)=%s", (unsigned long long)R.sequence, R.diffLine,
                  (unsigned long long)R.diffOffset, R.left);
    EJIT_DIAG_RAW("[REUSE_DIAG] seq=%llu right(request)=%s",
                  (unsigned long long)R.sequence, R.right);
  }
}

void llvm::ejit::recordReuseDiagnostic(EJitReuseDiagnostic R) {
  // Retain details now, but avoid automatically streaming IR to the console.
  // The explicit print API shows the retained pair without needing a rerun.
  if (reuseDiagnosticStore().record(R)) printReuseDiagnostic(R, false);
}

Error llvm::ejit::detail::normalizeJitModuleTarget(
    Module &M, const Triple &Target, const DataLayout &Layout) {
  const Triple Source = M.getTargetTriple();
  auto Incompatible = [&]() {
    return make_error<StringError>(
        "EJIT target mismatch: module triple=" + Source.str() +
            " layout=" + M.getDataLayoutStr() + "; jit triple=" +
            Target.str() + " layout=" + Layout.getStringRepresentation(),
        inconvertibleErrorCode());
  };
  if (!M.getDataLayout().isDefault() && M.getDataLayout() != Layout)
    return Incompatible();
  if (!Source.empty() && Source.str() != Target.str()) {
    // Existing SRE AOT bitcode is produced with a Linux GNU triple, but the
    // executor uses bare-metal ELF. Do not generalize this to arbitrary OS,
    // architecture, endianness, ILP32 or calling-convention conversions.
    const bool SreProducer = Source.getArch() == Triple::aarch64_be &&
        Target.getArch() == Triple::aarch64_be &&
        Source.getSubArch() == Target.getSubArch() &&
        Source.isOSLinux() && Source.getEnvironment() == Triple::GNU &&
        Source.getEnvironmentName() == "gnu" &&
        Target.getOS() == Triple::UnknownOS &&
        Target.getEnvironment() == Triple::UnknownEnvironment &&
        Source.isOSBinFormatELF() && Target.isOSBinFormatELF() &&
        !M.getDataLayout().isDefault() && Layout.isBigEndian() &&
        Layout.getPointerSizeInBits() == 64;
    if (!SreProducer) return Incompatible();
    for (const GlobalVariable &GV : M.globals())
      if (GV.isThreadLocal()) return Incompatible();
    for (const Function &F : M)
      if (F.getCallingConv() != CallingConv::C) return Incompatible();
  }
  // Do this BEFORE optimization and final identity capture in ALL routes.
  // The emitter's exact target check remains unchanged.
  M.setTargetTriple(Target);
  M.setDataLayout(Layout);
  return Error::success();
}

#define DEBUG_TYPE "ejit-orc-engine"

namespace {

// Target registration belongs to the compile runtime, not to the producer
// facade. In shared-async builds EJitOrcEngine::Create runs only on the elected
// worker owner, so peer cores can attach without initializing the LLVM backend
// or running its init-array entries.
void initializeEJitTargets() {
#ifdef EJIT_TRIM_LLVM_BACKEND
#ifdef EJIT_DEFAULT_TRIPLE
  Triple TT(EJIT_DEFAULT_TRIPLE);
#if LLVM_HAS_AARCH64_TARGET
  if (TT.isAArch64()) {
    LLVMInitializeAArch64TargetInfo();
    LLVMInitializeAArch64Target();
    LLVMInitializeAArch64TargetMC();
    LLVMInitializeAArch64AsmPrinter();
    LLVMInitializeAArch64AsmParser();
    return;
  }
#endif
#if LLVM_HAS_X86_TARGET
  if (TT.isX86()) {
    LLVMInitializeX86TargetInfo();
    LLVMInitializeX86Target();
    LLVMInitializeX86TargetMC();
    LLVMInitializeX86AsmPrinter();
    return;
  }
#endif
#endif
#ifndef EJIT_FREESTANDING
  if (!InitializeNativeTarget()) {
    InitializeNativeTargetAsmPrinter();
    return;
  }
#endif
#endif

  InitializeAllTargetInfos();
  InitializeAllTargets();
  InitializeAllTargetMCs();
  InitializeAllAsmPrinters();
  InitializeAllAsmParsers();
}

} // namespace

#ifdef EJIT_DIAG_ENABLE
static const GlobalVariable *rootGlobal(Value *V) {
  while (V) {
    V = V->stripPointerCasts();
    if (auto *GV = dyn_cast<GlobalVariable>(V))
      return GV;
    auto *GEP = dyn_cast<GEPOperator>(V);
    if (!GEP)
      return nullptr;
    V = GEP->getPointerOperand();
  }
  return nullptr;
}

static void collectReferencedExternalDecls(
    Module &M, SmallPtrSetImpl<const Function *> &Funcs,
    SmallPtrSetImpl<const GlobalVariable *> &Globals) {
  for (Function &F : M.functions()) {
    if (F.isDeclaration())
      continue;
    for (BasicBlock &BB : F) {
      for (Instruction &I : BB) {
        for (Use &U : I.operands()) {
          Value *Op = U.get();
          if (auto *Callee = dyn_cast<Function>(Op->stripPointerCasts()))
            if (Callee->isDeclaration() && !Callee->isIntrinsic())
              Funcs.insert(Callee);
          if (auto *GV = rootGlobal(Op))
            if (GV->isDeclaration() && !GV->getName().empty())
              Globals.insert(GV);
        }
      }
    }
  }
}

#endif

static void isolateSpecializationEntry(Module &M, StringRef EntryName) {
  for (Function &F : M.functions()) {
    if (F.getName() == EntryName || F.isDeclaration() ||
        !hasMDStringEntry(F.getMetadata(MD_EJIT_METADATA), TAG_EJIT_ENTRY))
      continue;

    // A shared TU bitcode payload can contain several ejit_entry definitions.
    // Keeping them would let A's specialization context rewrite B's body and
    // bind A -> B directly inside the specialization module. Make every other
    // entry an external call instead; its registered AOT wrapper performs B's
    // own specialization lookup.
    Attribute WrapperSymbol = F.getFnAttribute(ATTR_EJIT_WRAPPER_SYMBOL);
    std::string WrapperName = WrapperSymbol.isValid()
                                  ? WrapperSymbol.getValueAsString().str()
                                  : std::string();
    F.deleteBody();
    F.setVisibility(GlobalValue::DefaultVisibility);
    F.setLinkage(GlobalValue::ExternalLinkage);
    F.setDSOLocal(false);
    if (!WrapperName.empty())
      F.setName(WrapperName);
  }
}

struct EJitOrcEngine::Impl {
  bool ownsVersionHashCapture = false;
#ifdef EJIT_SRE_CODE_POOL
  /// Final Baseline/Tier-2 code stays near AOT .text; temporary instrumented
  /// Tier-1 code uses the previous dynamic SRE allocation path. Both outlive
  /// LLJIT and its routing memory manager.
  std::unique_ptr<EJitCodePoolManager> nearCodePool;
  std::unique_ptr<EJitCodePoolManager> farCodePool;
#endif
  std::unique_ptr<orc::LLJIT> J;
  /// Owner-side prepared-code emitter (representative sharing). Declared AFTER
  /// J so it is destroyed BEFORE the LLJIT it links into: a successful emitter
  /// JD is owned by the LLJIT, so the emitter must not outlive it.
  std::unique_ptr<EJitPreparedCodeEmitter> preparedEmitter;
  EJitAtomicU64 candidatePipelines{0};
  EJitAtomicU64 finalPipelines{0};
  EJitAtomicU64 ordinaryPipelines{0};
  EJitAtomicU64 independentPreparedLoads{0};
  bool bindRepresentativeData = false;
  PeriodArrayRegistry *periodReg = nullptr;
  EJitRuntimeState *runtimeState = nullptr;
  const SpecializationContext *activeCtx = nullptr;
  /// Per-specialization JITDylib pointers so each specialization is
  /// independently compiled and symbols from different specializations
  /// never conflict.
  std::map<uint64_t, orc::JITDylib *> specDylibs;
  /// User-registered symbols (functions + globals) for bare-metal.
  /// Populated via ejit_register_symbol() / addUserSymbol().
  std::map<std::string, void *> userSymbols;
  // Target-aware optimization needs this machine even when dumps are disabled.
  std::unique_ptr<TargetMachine> optimizerTM;
#ifdef EJIT_DUMP_SUPPORT
  /// If non-empty, dump JIT-optimized IR to this directory.
  std::string dumpJITDir;
#if !defined(EJIT_TRIM_LLVM_BACKEND) || defined(EJIT_DUMP_ASM)
  std::unique_ptr<TargetMachine> dumpModuleTM;
#endif
#endif
  std::unique_ptr<EJitOptimizer> optimizer;
  std::unique_ptr<EJitOptimizer> traditionalOptimizer;
  bool preservesDimensions = false;
  EJitOptimizer *lastOptimizer = nullptr;
  EJitOptimizer &optimizerFor(const SpecializationContext &Ctx) {
    lastOptimizer = optimizer.get();
    if (Ctx.traditionalVersion && preservesDimensions) {
      if (!traditionalOptimizer)
        traditionalOptimizer = std::make_unique<EJitOptimizer>(
            *periodReg, /*PreserveDimensions=*/false, optimizerTM.get());
      lastOptimizer = traditionalOptimizer.get();
    }
    return *lastOptimizer;
  }
};

namespace llvm {
namespace ejit {

#ifdef EJIT_DUMP_SUPPORT
// Mutex type for the dump store. On SRE/freestanding std::mutex is
// unavailable and BareMetalMutex is a no-op, so use a real CAS spinlock (built
// on the __atomic wrappers in EJitAtomic.h). The dump store is per-core (each
// core has its own process image, so there is no cross-core race on it), but a
// same-core overlap between the worker capture and a producer print must still
// be guarded. Hosted builds keep std::mutex. The spinlock has a trivial
// default constructor, so a static instance is zero-initialized (unlocked)
// with no dynamic initializer — important for freestanding.
#ifdef EJIT_FREESTANDING
namespace {
class DumpSpinLock {
public:
  void lock() {
    uint32_t expected = 0;
    while (!flag_.compareExchange(expected, 1u))
      expected = 0;
  }
  void unlock() { flag_.storeRelease(0u); }

private:
  EJitAtomicU32 flag_;
};
} // namespace
using DumpMutexType = DumpSpinLock;
#else
using DumpMutexType = std::mutex;
#endif

// These objects are deliberately function-local statics. The SRE deployment
// may skip LLVM/EJIT init-array execution on producer-only cores; first use
// still constructs the local diagnostic state correctly, while a peer that
// never dumps pays no startup cost and has no dynamic initializer dependency.
static DumpMutexType &dumpMutex() {
  static DumpMutexType M;
  return M;
}

static std::string &dumpFuncFilter() {
  static std::string Filter;
  return Filter;
}

static DumpFormat &dumpCaptureFormat() {
  static DumpFormat Format = DumpFormat::Both;
  return Format;
}

EJitSharedTaskPoolState *gDumpSharedState = nullptr;

void setDumpFuncFilter(const std::string &name) {
  setDumpFuncFilter(name, DumpFormat::Both);
}

void setDumpFuncFilter(const std::string &name, DumpFormat format) {
  std::string &Filter = dumpFuncFilter();
  {
    std::lock_guard<DumpMutexType> lock(dumpMutex());
    Filter = name;
    dumpCaptureFormat() = format;
    EJIT_DIAG_DEBUG("set_dump_filter value=%s &filter=%p",
                    Filter.empty() ? "(off)" : Filter.c_str(), (void *)&Filter);
  }
  if (gDumpSharedState) {
    EJitSharedDumpState &D = gDumpSharedState->dump;
    uint32_t expected = 0;
    while (!D.lock.compareExchange(expected, 1))
      expected = 0;
    uint32_t len = 0;
    if (!name.empty()) {
      while (len + 1 < kEJitSharedDumpNameBytes && len < name.size()) {
        D.filterName[len] = name[len];
        ++len;
      }
    }
    D.filterName[len] = 0;
    D.filterLen = len;
    D.hasDump.storeRelease(0);
    D.status.storeRelease(0);
    D.resultNameLen = 0;
    D.irSize = 0;
    D.asmSize = 0;
    D.keyHi = 0;
    D.keyLo = 0;
    D.workerCore = kEJitInvalidCoreId;
    D.resultName[0] = 0;
    // Keep the legacy enabled value 1 for both formats. Bits 1/2 select
    // IR-only/ASM-only without changing the shared-state layout.
    const uint32_t FormatBits = format == DumpFormat::IR ? 2u
                               : format == DumpFormat::Assembly ? 4u : 0u;
    D.filterEnabled.storeRelease(len ? 1u | FormatBits : 0u);
    D.lock.storeRelease(0);
    EJIT_DIAG_DEBUG("set_dump_filter shared enabled=%u len=%u &shared=%p",
                    len ? 1u : 0u, len, (void *)gDumpSharedState);
  }
}

void setDumpSharedState(EJitSharedTaskPoolState *state) {
  gDumpSharedState = state;
  EJIT_DIAG_DEBUG("set_dump_shared_state state=%p", (void *)state);
  // If a filter was set before the shared state was bound — e.g. ejit_dump_func
  // called during the init_array phase, before ejit_init —
  // propagate it into the now-bound shared state. Otherwise the owner worker
  // (possibly a different core) sees an empty shared filter and never captures,
  // even though the producer thinks dump is armed.
  std::string filter;
  DumpFormat format;
  {
    std::lock_guard<DumpMutexType> lock(dumpMutex());
    filter = dumpFuncFilter();
    format = dumpCaptureFormat();
  }
  if (gDumpSharedState && !filter.empty())
    setDumpFuncFilter(filter, format);
}

static void sharedDumpLock(EJitSharedDumpState &D) {
  uint32_t expected = 0;
  while (!D.lock.compareExchange(expected, 1))
    expected = 0;
}

static void sharedDumpUnlock(EJitSharedDumpState &D) { D.lock.storeRelease(0); }

static bool getSharedDumpFilter(std::string &out, DumpFormat &format) {
  if (!gDumpSharedState)
    return false;
  EJitSharedDumpState &D = gDumpSharedState->dump;
  sharedDumpLock(D);
  const uint32_t Flags = D.filterEnabled.loadAcquire();
  bool enabled = (Flags & 1u) != 0;
  if (enabled) {
    uint32_t len = D.filterLen;
    if (len >= kEJitSharedDumpNameBytes)
      len = kEJitSharedDumpNameBytes - 1;
    out.assign(D.filterName, D.filterName + len);
    format = Flags & 2u ? DumpFormat::IR
             : Flags & 4u ? DumpFormat::Assembly : DumpFormat::Both;
  }
  sharedDumpUnlock(D);
  return enabled;
}

static bool getActiveDumpFilter(std::string &out, DumpFormat &format) {
  // An attached shared filter is authoritative, including a peer disabling it.
  if (gDumpSharedState)
    return getSharedDumpFilter(out, format);
  std::lock_guard<DumpMutexType> lock(dumpMutex());
  std::string &Filter = dumpFuncFilter();
  if (Filter.empty())
    return false;
  out = Filter;
  format = dumpCaptureFormat();
  return true;
}

/// Saved IR+ASM for a captured specialization (latest per function name).
struct DumpEntry {
  uint64_t cacheKey = 0;
  CompileTier tier = CompileTier::Baseline;
  std::string FunctionIR;
  std::string FunctionASM;
  std::string ModuleIR;
  std::string ModuleASM;
};

// Process-wide store of captured IR+ASM, filled by the IR transform layer
// (worker thread) when the filter matches, read by ejit_print_dumped() (user
// thread). Guarded by dumpMutex(). This is ordinary process-local state, not
// part of the shared taskpool state; cross-core visibility depends on the
// worker running in the same process image (addresses are logged to diagnose
// this).
static std::map<std::string, DumpEntry> &dumpStore() {
  static std::map<std::string, DumpEntry> Store;
  return Store;
}

static void dumpBytesSafe(const char *label, const char *data, size_t n) {
  EJIT_DIAG_RAW("=== %s begin size=%u ===", label, (unsigned)n);
  size_t i = 0;
  unsigned lineNo = 0;
  while (i < n) {
    size_t lineEnd = i;
    while (lineEnd < n && data[lineEnd] != '\n')
      ++lineEnd;
    size_t pos = i;
    if (pos == lineEnd) {
      EJIT_DIAG_RAW("%s:%u: ", label, lineNo);
    } else {
      // A long source line is emitted in bounded chunks; every chunk but
      // the last gets a trailing "..." so a wrapped line is tellable from
      // consecutive short ones.
      while (pos < lineEnd) {
        size_t chunk = lineEnd - pos;
        if (chunk > 180)
          chunk = 180;
        EJIT_DIAG_RAW("%s:%u: %.*s%s", label, lineNo, (int)chunk, data + pos,
                      pos + chunk < lineEnd ? "..." : "");
        pos += chunk;
      }
    }
    ejitDiagPrintThrottle();
    ++lineNo;
    i = lineEnd + 1;
  }
  (void)lineNo;
  EJIT_DIAG_RAW("=== %s end lines=%u ===", label, lineNo);
}

/// Emit a multi-line blob (IR or ASM) through EJIT_DIAG. SRE-safe: no lambda,
/// no Twine, no raw_fd_ostream. Splits on '\n' and chunks each line to a small
/// fixed width so a single EJIT_DIAG/SRE_printf call stays bounded.
static void dumpLinesSafe(const char *label, const std::string &s) {
  dumpBytesSafe(label, s.data(), s.size());
}

static uint32_t copyDumpBytes(char *dst, uint32_t cap, const char *src,
                              size_t size, bool &truncated) {
  if (cap == 0)
    return 0;
  uint32_t n = 0;
  while (n + 1 < cap && n < size) {
    dst[n] = src[n];
    ++n;
  }
  dst[n] = 0;
  truncated = size >= cap;
  return n;
}

static void captureSharedDumpMetadata(const std::string &fnName,
                                      uint64_t cacheKey, size_t irSize,
                                      size_t asmSize) {
  if (!gDumpSharedState)
    return;
  EJitSharedDumpState &D = gDumpSharedState->dump;
  uint32_t core = EJitCoreId::current();
  sharedDumpLock(D);
  bool nameTrunc = false;
  D.hasDump.storeRelease(0);
  D.resultNameLen = copyDumpBytes(D.resultName, kEJitSharedDumpNameBytes,
                                  fnName.data(), fnName.size(), nameTrunc);
  D.irSize = irSize > 0xffffffffu ? 0xffffffffu : (uint32_t)irSize;
  D.asmSize = asmSize > 0xffffffffu ? 0xffffffffu : (uint32_t)asmSize;
  D.keyHi = (uint32_t)(cacheKey >> 32);
  D.keyLo = (uint32_t)(cacheKey & 0xffffffffu);
  D.workerCore = core;
  D.status.storeRelease(nameTrunc ? 4u : 0u);
  D.hasDump.storeRelease(1);
  sharedDumpUnlock(D);
  EJIT_DIAG_DEBUG(
      "capture shared metadata func=%s core=%u ir=%u asm=%u &shared=%p",
      fnName.c_str(), core, (unsigned)irSize, (unsigned)asmSize,
      (void *)gDumpSharedState);
}

static bool printSharedDumpHint(const char *name, DumpFormat format) {
  if (!gDumpSharedState)
    return false;
  EJitSharedDumpState &D = gDumpSharedState->dump;
  sharedDumpLock(D);
  if (D.hasDump.loadAcquire() == 0) {
    sharedDumpUnlock(D);
    return false;
  }
  bool hasName = name && name[0];
  bool match = true;
  if (hasName) {
    uint32_t i = 0;
    while (i < D.resultNameLen && name[i] && name[i] == D.resultName[i])
      ++i;
    match = i == D.resultNameLen && name[i] == 0;
  }
  if (!match) {
    sharedDumpUnlock(D);
    return false;
  }
  uint32_t workerCore = D.workerCore;
  uint32_t irSize = D.irSize;
  uint32_t asmSize = D.asmSize;
  uint32_t keyHi = D.keyHi;
  uint32_t keyLo = D.keyLo;
  char stored[kEJitSharedDumpNameBytes];
  uint32_t n = D.resultNameLen;
  if (n >= kEJitSharedDumpNameBytes)
    n = kEJitSharedDumpNameBytes - 1;
  for (uint32_t i = 0; i < n; ++i)
    stored[i] = D.resultName[i];
  stored[n] = 0;
  sharedDumpUnlock(D);
  (void)irSize;
  (void)asmSize;
  (void)keyHi;
  (void)keyLo;
  (void)stored;
  if (format != DumpFormat::Both) {
    EJIT_DIAG_RAW("print_dumped: dump for \"%s\" is worker-local "
                  "worker_core=%u; run %s() on the worker core. "
                  "ir_size=%u asm_size=%u",
                  stored, workerCore,
                  format == DumpFormat::IR ? "dump_all_ir" : "dump_all_asm",
                  irSize, asmSize);
    return true;
  }
  if (workerCore == kEJitInvalidCoreId)
    EJIT_DIAG_RAW("print_dumped: dump for \"%s\" is worker-local; run "
                  "ejit_print_dumped(\"%s\") on the worker core. ir_size=%u "
                  "asm_size=%u key_hi=0x%08x key_lo=0x%08x",
                  stored, stored, irSize, asmSize, keyHi, keyLo);
  else
    EJIT_DIAG_RAW("print_dumped: dump for \"%s\" is stored on worker core %u; "
                  "run ejit_print_dumped(\"%s\") on that core. ir_size=%u "
                  "asm_size=%u key_hi=0x%08x key_lo=0x%08x",
                  stored, workerCore, stored, irSize, asmSize, keyHi, keyLo);
  return true;
}

/// Called from the IR transform layer when the filter matches: save the
/// post-optimization IR and emitted ASM for later selective printing.
static void captureDump(const std::string &fnName, uint64_t cacheKey,
                        CompileTier tier,
                        std::string FunctionIR, std::string FunctionASM,
                        std::string ModuleIR, std::string ModuleASM) {
  auto &Store = dumpStore();
  EJIT_DIAG_DEBUG("capture enter func=%s func_ir=%u func_asm=%u module_ir=%u "
                  "module_asm=%u &store=%p",
                  fnName.c_str(), (unsigned)FunctionIR.size(),
                  (unsigned)FunctionASM.size(), (unsigned)ModuleIR.size(),
                  (unsigned)ModuleASM.size(), (void *)&Store);
  std::lock_guard<DumpMutexType> lock(dumpMutex());
  EJIT_DIAG_DEBUG("capture store_size before=%u", (unsigned)Store.size());
  Store[fnName] =
      DumpEntry{cacheKey, tier, std::move(FunctionIR), std::move(FunctionASM),
                std::move(ModuleIR), std::move(ModuleASM)};
  EJIT_DIAG_DEBUG("capture store_size after=%u", (unsigned)Store.size());
  // Publish only small metadata. Full text remains in the worker-local map.
  const DumpEntry &E = Store[fnName];
  captureSharedDumpMetadata(fnName, cacheKey, E.FunctionIR.size(),
                            E.FunctionASM.size());
}

/// Render only the requested entry definition. A specialization module may
/// contain the entry's entire transitive call closure; printing the Module here
/// makes ejit_print_dumped("foo") indistinguishable from a dump-all operation.
bool detail::renderDumpFunctionIR(const Module &M, StringRef fnName,
                                  std::string &out) {
  const Function *F = M.getFunction(fnName);
  if (!F || F->isDeclaration())
    return false;

  raw_string_ostream OS(out);
  F->print(OS);
  OS << '\n';
  OS.flush();
  return true;
}

void detail::renderDumpModuleIR(const Module &M, std::string &out) {
  raw_string_ostream OS(out);
  M.print(OS, nullptr);
  OS.flush();
}

bool detail::shouldCaptureDump(CompileTier tier, StringRef filter,
                               StringRef fnName) {
  return tier != CompileTier::Instrumented && !filter.empty() &&
         (filter == "*" || filter == fnName);
}

#if !defined(EJIT_TRIM_LLVM_BACKEND) || defined(EJIT_DUMP_ASM)
/// Clone a diagnostic codegen module with only the requested function body.
/// Other function definitions become declarations, preserving the target
/// function's calls while avoiding a second codegen of its whole closure.
/// Global definitions stay intact so addressing and constant-pool decisions
/// match the real JIT module as closely as possible.
static std::unique_ptr<Module> cloneDumpFunctionModule(const Module &M,
                                                       StringRef fnName) {
  ValueToValueMapTy VMap;
  return CloneModule(M, VMap, [fnName](const GlobalValue *GV) {
    const auto *F = dyn_cast<Function>(GV);
    return !F || F->getName() == fnName;
  });
}

static bool renderDumpAssembly(TargetMachine &TM, std::unique_ptr<Module> M,
                               std::string &out) {
  SmallVector<char, 0> AsmBuf;
  raw_svector_ostream AOS(AsmBuf);
  legacy::PassManager PM;
  if (TM.addPassesToEmitFile(PM, AOS, /*DwoOut=*/nullptr,
                             CodeGenFileType::AssemblyFile))
    return false;
  PM.run(*M);
  out.assign(AsmBuf.begin(), AsmBuf.end());
  return true;
}
#endif

/// Print one stored entry: header (name, key hi/lo, IR/ASM sizes) followed by
/// the IR and ASM bodies. SRE-safe: no Twine, no lambda, no temporary label.
static void printOneDumpSafe(const char *requestedName,
                             const std::string &storedName,
                             const DumpEntry &e, DumpFormat format) {
  uint32_t keyHi = (uint32_t)(e.cacheKey >> 32);
  uint32_t keyLo = (uint32_t)(e.cacheKey & 0xffffffffu);
  (void)keyHi;
  (void)keyLo;
  const char *Tier = e.tier == CompileTier::PGOUse ? "tier2"
                     : e.tier == CompileTier::Instrumented ? "tier1"
                                                          : "baseline";
  EJIT_DIAG_RAW("print_dumped hit requested=%s stored=%s tier=%s "
                "key_hi=0x%08x key_lo=0x%08x ir_size=%u asm_size=%u",
                requestedName ? requestedName : "(list)", storedName.c_str(),
                Tier, keyHi, keyLo, (unsigned)e.FunctionIR.size(),
                (unsigned)e.FunctionASM.size());
  if (format != DumpFormat::Assembly && !e.FunctionIR.empty())
    dumpLinesSafe("dump IR", e.FunctionIR);
  if (format != DumpFormat::IR && !e.FunctionASM.empty())
    dumpLinesSafe("dump ASM", e.FunctionASM);
  if (format == DumpFormat::IR && e.FunctionIR.empty())
    EJIT_DIAG_RAW("dump IR unavailable stored=%s: not captured", storedName.c_str());
  if (format == DumpFormat::Assembly && e.FunctionASM.empty())
    EJIT_DIAG_RAW("dump ASM unavailable stored=%s: not captured or backend unavailable",
                  storedName.c_str());
}

static void printOneModuleDumpSafe(const char *requestedName,
                                   const std::string &storedName,
                                   const DumpEntry &e) {
  uint32_t keyHi = (uint32_t)(e.cacheKey >> 32);
  uint32_t keyLo = (uint32_t)(e.cacheKey & 0xffffffffu);
  (void)keyHi;
  (void)keyLo;
  const char *Tier = e.tier == CompileTier::PGOUse ? "tier2"
                     : e.tier == CompileTier::Instrumented ? "tier1"
                                                          : "baseline";
  EJIT_DIAG_RAW("print_dumped_module hit requested=%s stored=%s tier=%s "
                "key_hi=0x%08x key_lo=0x%08x ir_size=%u asm_size=%u",
                requestedName ? requestedName : "(list)", storedName.c_str(),
                Tier, keyHi, keyLo, (unsigned)e.ModuleIR.size(),
                (unsigned)e.ModuleASM.size());
  if (!e.ModuleIR.empty())
    dumpLinesSafe("dump module IR", e.ModuleIR);
  if (!e.ModuleASM.empty())
    dumpLinesSafe("dump module ASM", e.ModuleASM);
}

/// Print saved IR+ASM through EJIT_DIAG, one line per IR/ASM line. A null/empty
/// name prints all payloads available on this core.
bool printDumped(const char *name) {
  return printDumped(name, DumpFormat::Both);
}

bool printDumped(const char *name, DumpFormat format) {
  auto &Filter = dumpFuncFilter();
  auto &Store = dumpStore();
  (void)Filter;
  EJIT_DIAG_DEBUG("print_dumped enter name=%s &filter=%p &store=%p",
                  (name && name[0]) ? name : "(all)", (void *)&Filter,
                  (void *)&Store);
  bool hasName = name && name[0];
  // The complete payloads are worker-local. A specific name prints one entry;
  // an empty name prints every entry captured by this core.
  {
    std::lock_guard<DumpMutexType> lock(dumpMutex());
    if (hasName) {
      auto it = Store.find(name);
      if (it != Store.end()) {
        printOneDumpSafe(name, it->first, it->second, format);
        return true;
      }
    } else if (!Store.empty()) {
      EJIT_DIAG_RAW("print_dumped saved entries=%u", (unsigned)Store.size());
      for (auto &kv : Store) {
        printOneDumpSafe(nullptr, kv.first, kv.second, format);
        ejitDiagPrintThrottle();
      }
      return true;
    }
  }
  // A non-worker core cannot read the worker-private payload. Shared state
  // carries only enough metadata to direct the caller to the owning core.
  if (printSharedDumpHint(name, format))
    return true;
  if (hasName)
    EJIT_DIAG_DEBUG("print_dumped miss name=%s store_size=%u", name,
                    (unsigned)Store.size());
  else
    EJIT_DIAG_RAW("print_dumped: nothing saved");
  return false;
}

bool printDumpedModule(const char *name) {
  auto &Store = dumpStore();
  bool hasName = name && name[0];
  std::lock_guard<DumpMutexType> lock(dumpMutex());
  if (hasName) {
    auto it = Store.find(name);
    if (it != Store.end()) {
      printOneModuleDumpSafe(name, it->first, it->second);
      return true;
    }
    EJIT_DIAG_DEBUG("print_dumped_module miss name=%s store_size=%u", name,
                    (unsigned)Store.size());
    return false;
  }
  if (Store.empty()) {
    EJIT_DIAG_RAW("print_dumped_module: nothing saved");
    return false;
  }
  EJIT_DIAG_RAW("print_dumped_module saved entries=%u", (unsigned)Store.size());
  for (auto &kv : Store) {
    printOneModuleDumpSafe(nullptr, kv.first, kv.second);
    ejitDiagPrintThrottle();
  }
  return true;
}

#else
void setDumpFuncFilter(const std::string &) {}
void setDumpFuncFilter(const std::string &, DumpFormat) {}
void setDumpSharedState(EJitSharedTaskPoolState *) {}
bool printDumped(const char *) { return false; }
bool printDumped(const char *, DumpFormat) { return false; }
bool printDumpedModule(const char *) { return false; }
#endif // EJIT_DUMP_SUPPORT

} // namespace ejit
} // namespace llvm

EJitOrcEngine::EJitOrcEngine() : P(std::make_unique<Impl>()) {}
EJitOrcEngine::~EJitOrcEngine() {
  if (P->ownsVersionHashCapture)
    releaseAutomaticVersionHashes();
}

Expected<std::unique_ptr<EJitOrcEngine>>
EJitOrcEngine::Create(const Config &config, PeriodArrayRegistry &periodReg,
                      EJitRuntimeState &runtimeState) {
  // This is intentionally inside Create rather than EJit::EJit: shared-async
  // peers never create an engine, while the fixed worker owner initializes the
  // LLVM backend before ordinary, Tier-1, or Tier-2 compilation can begin.
  initializeEJitTargets();
  EJIT_DIAG_VERBOSE("create: opt=%d dump=%s", static_cast<int>(config.optLevel),
                    config.dumpJITDir.empty() ? "(off)"
                                              : config.dumpJITDir.c_str());
  auto engine = std::unique_ptr<EJitOrcEngine>(new EJitOrcEngine());
  if (config.enableVersionHashes) {
    if (!acquireAutomaticVersionHashes())
      return make_error<StringError>("version hash storage allocation failed",
                                     inconvertibleErrorCode());
    engine->P->ownsVersionHashCapture = true;
  }
  engine->P->periodReg = &periodReg;
  engine->P->runtimeState = &runtimeState;
  engine->P->bindRepresentativeData = config.enableRepresentativeSharing;
#ifdef EJIT_DUMP_SUPPORT
  engine->P->dumpJITDir = config.dumpJITDir;
#endif

  // Bare-metal / cross-compiled: use compile-time target triple.
  // Native host: auto-detect via detectHost().
#if defined(EJIT_DEFAULT_TRIPLE) || defined(EJIT_FREESTANDING)
#ifdef EJIT_DEFAULT_TRIPLE
  Expected<orc::JITTargetMachineBuilder> JTMBOrErr(
      orc::JITTargetMachineBuilder(Triple(EJIT_DEFAULT_TRIPLE)));
#else
#error EJIT_FREESTANDING requires EJIT_DEFAULT_TRIPLE to be set
#endif
#else
  auto JTMBOrErr = orc::JITTargetMachineBuilder::detectHost();
#endif
  if (!JTMBOrErr) {
    EJIT_DIAG("create FAIL: target machine builder error");
    return JTMBOrErr.takeError();
  }

  if (JTMBOrErr->getTargetTriple().isAArch64())
    JTMBOrErr->addFeatures({"+neon", "-sve", "-sve2"});

  // Use Small code model so data accesses use ADRP+LDR (2 insns/global, ±4GB
  // PC-relative) instead of movz/movk absolute (5 insns/global). The JIT slab
  // is ~1.5-2.2GB from .text (within ADRP's ±4GB range), confirmed by
  // compileFailed=0 with dso_local=true. Function calls are always BL on
  // AArch64 (unaffected by code model); JITLink auto-stubs out-of-range BL.
  // With Large, the 3 extra movz/movk instructions per global access eaten
  // the specialization savings (fewer BBs / folded branches). Small makes
  // the per-global cost match AOT (ADRP+LDR), so specialization gains show.
  // Native COFF can bind globals anywhere in the 64-bit process. Small's
  // absolute ADDR32 references are not supported by RuntimeDyldCOFFX86_64
  // and cannot address registered host objects outside the low 4 GiB.
  // Keep the board's AArch64 Small model; use full addresses on Win64.
  const Triple &JITTriple = JTMBOrErr->getTargetTriple();
  JTMBOrErr->setCodeModel(JITTriple.isOSBinFormatCOFF() &&
                                 JITTriple.getArch() == Triple::x86_64
                             ? CodeModel::Large : CodeModel::Small);

  auto createTM = [&]() -> std::unique_ptr<TargetMachine> {
    auto TM = JTMBOrErr->createTargetMachine();
    if (TM)
      return std::move(*TM);
    consumeError(TM.takeError());
    return nullptr;
  };
  engine->P->optimizerTM = createTM();
#if defined(EJIT_DUMP_SUPPORT) && \
    (!defined(EJIT_TRIM_LLVM_BACKEND) || defined(EJIT_DUMP_ASM))
  // AArch64 caches subtargets and resets per-function FP options on the TM.
  // Module emission must not change that state on the function-dump machine.
  engine->P->dumpModuleTM = createTM();
#endif

  orc::LLJITBuilder Builder;
  Builder.setJITTargetMachineBuilder(*JTMBOrErr);
  Builder.setNumCompileThreads(0);
// Bare-metal: skip host process symbol search (avoids dlopen/dlsym),
// and skip ORC runtime injection / EH frames / atexit / global ctors.
#ifdef EJIT_FREESTANDING
  Builder.setLinkProcessSymbolsByDefault(false);
  Builder.setPlatformSetUp(orc::setUpInactivePlatform);
#endif

#ifdef EJIT_SRE_CODE_POOL
  // Route JIT machine-code memory through EmbeddedJIT's own 2MiB pools instead
  // of the default JITLink mmap/mprotect path. The pool manager is owned by the
  // engine (so it outlives the LLJIT); the object linking layer owns a memory
  // manager that references it. Pages are kept RW here and sealed to RX later,
  // at lookup time, by the pool manager's enable_ex sealing.
  engine->P->nearCodePool =
      makeSreCodePoolManager(EJitCodePoolPlacement::NearFixed);
  engine->P->farCodePool =
      makeSreCodePoolManager(EJitCodePoolPlacement::FarDynamic);
  {
    EJitCodePoolManager *NearPool = engine->P->nearCodePool.get();
    EJitCodePoolManager *FarPool = engine->P->farCodePool.get();
    Builder.setObjectLinkingLayerCreator(
        [NearPool, FarPool](orc::ExecutionSession &ES)
            -> Expected<std::unique_ptr<orc::ObjectLayer>> {
          // Page size only affects per-segment layout padding; we never apply
          // per-segment protections (sealing is done per 2MiB pool), so a
          // conservative 4KiB is sufficient and portable.
          constexpr size_t JitPageSize = 4096;
          return std::make_unique<orc::ObjectLinkingLayer>(
              ES, std::make_unique<EJitCodePoolMemoryManager>(
                      *NearPool, *FarPool, JitPageSize));
        });
  }
#endif

  auto J = Builder.create();
  if (!J) {
    EJIT_DIAG("create FAIL: LLJIT builder error");
    return J.takeError();
  }

  engine->P->J = std::move(*J);

  // Retarget standard AArch64 pointer-jump stubs to their final destination
  // when the resolved B/BL displacement fits the architectural range. This
  // plugin must run before the diagnostic plugin so PostFixup reporting sees
  // the actual direct/stubbed result.
  if (auto *OLL = dyn_cast<orc::ObjectLinkingLayer>(
          &engine->P->J->getObjLinkingLayer()))
    OLL->addPlugin(std::make_shared<EJitLinkOptimizationPlugin>());

  // Attach the JITLink branch-relocation diagnostic plugin. It appends a
  // PostFixup pass that audits every AArch64 branch relocation and reports
  // which ones remain bridged through a $__STUBS PointerJumpStub + $__GOT
  // (because the resolved target is out of +-128MB or the chain is not safe to
  // relax) instead of a direct BL. INFO emits one summary per graph; VERBOSE
  // additionally emits each relocation. Output uses SRE_printf on bare-metal.
  if (auto *OLL = dyn_cast<orc::ObjectLinkingLayer>(
          &engine->P->J->getObjLinkingLayer()))
    OLL->addPlugin(std::make_shared<EJitLinkDiagPlugin>());

  if (auto *OLL = dyn_cast<orc::ObjectLinkingLayer>(
          &engine->P->J->getObjLinkingLayer()))
    addVersionHashPlugin(*OLL);

  // Override the default error reporter (logErrorsToStdErr → errs() →
  // raw_fd_ostream) with a bare-metal-safe version using EJIT_DIAG.  On
  // SRE / bare-metal the default reporter crashes because raw_fd_ostream
  // internally calls POSIX I/O (open / write / isatty) whose GOT/PLT
  // entries may be unmapped.  EJIT_DIAG uses SRE_printf / std::printf
  // which are always available on the target.
  engine->P->J->getExecutionSession().setErrorReporter([](Error Err) {
    EJIT_DIAG("JIT error: %s", toString(std::move(Err)).c_str());
  });

  // Create persistent optimizer — analysis managers are registered once here
  // and reused across compilations (cleared between runs).
  // Physical representative sharing requires raw dimension arguments to stay
  // live. Only period_const load results may specialize; freezing the cell itself
  // would make otherwise equivalent members different executable programs.
  engine->P->preservesDimensions =
      config.enableRepresentativeSharing || config.preserveDimensions;
  engine->P->optimizer = std::make_unique<EJitOptimizer>(
      periodReg, engine->P->preservesDimensions, engine->P->optimizerTM.get());

  engine->P->lastOptimizer = engine->P->optimizer.get();

  // Register all known global variable addresses from the PeriodArrayRegistry
  // so that external global references in any loaded bitcode module resolve
  // to the AOT process's memory. Deduplicate: the constructor may run twice
  // (PASS1 + PASS2 both add to global_ctors), causing duplicate entries.
  {
    auto &JD = engine->P->J->getMainJITDylib();
    orc::SymbolMap symMap;
    for (auto &kv : periodReg.getStaticVars())
      symMap[engine->P->J->mangleAndIntern(kv.varName)] =
          orc::ExecutorSymbolDef(orc::ExecutorAddr::fromPtr(kv.varAddr),
                                 JITSymbolFlags::Exported);
    if (!symMap.empty()) {
      size_t n = symMap.size();
      (void)n;
      if (auto Err = JD.define(orc::absoluteSymbols(std::move(symMap))))
        EJIT_DIAG("create: define %zu static var(s) FAILED: %s", n,
                  toString(std::move(Err)).c_str());
    }
  }
  EJIT_DIAG_VERBOSE("create: static vars registered=%zu",
                    periodReg.getStaticVars().size());

  // Set up IR transform layer: runs the specialization pipeline during
  // JIT compilation (parameter substitution → InstCombine → StructFieldPass
  // → core optimization pipeline).
  engine->P->J->getIRTransformLayer().setTransform(
      [engine = engine.get()](orc::ThreadSafeModule TSM,
                              orc::MaterializationResponsibility &R)
          -> Expected<orc::ThreadSafeModule> {
        TSM.withModuleDo([engine, &R](Module &M) {
          LLVM_DEBUG(dbgs() << "ejit-orc-engine: JIT transform on "
                            << M.getName() << "\n");
          const SpecializationContext *ctx = engine->P->activeCtx;
          if (!ctx) {
            discardPendingVersionIR(R.getTargetJITDylib().getName());
            return;
          }

#ifdef EJIT_DUMP_SUPPORT
          // Dump pre-optimization IR (before the JIT pipeline runs).
          if (!engine->P->dumpJITDir.empty()) {
            std::string prePath = engine->P->dumpJITDir + "/" + ctx->fnName +
                                  "_" + std::to_string(ctx->cacheKey) +
                                  "_pre.ll";
            std::error_code EC;
            llvm::raw_fd_ostream preOS(prePath, EC);
            if (!EC)
              M.print(preOS, nullptr);
          }
#endif

          engine->P->ordinaryPipelines.fetchAdd(1);
          auto &Optimizer = engine->P->optimizerFor(*ctx);
          Optimizer.runPipeline(M, *ctx);
          captureVersionIR(M, *ctx, R.getTargetJITDylib().getName());

#ifdef EJIT_DUMP_SUPPORT
          // Dump post-optimization IR.
          if (!engine->P->dumpJITDir.empty()) {
            std::string path = engine->P->dumpJITDir + "/" + ctx->fnName + "_" +
                               std::to_string(ctx->cacheKey) + "_opt.ll";
            std::error_code EC;
            llvm::raw_fd_ostream OS(path, EC);
            if (!EC)
              M.print(OS, nullptr);
          }

          // Name-filtered IR+ASM capture for later selective printing. Filter
          // set via ejit_dump_func(); captured entries printed on demand via
          // ejit_print_dumped(). Bare-metal-safe (strings only, no
          // raw_fd_ostream). Captures the post-optimization IR and the emitted
          // assembly (from the same TargetMachine the JIT compiles with).
          // Capture is exact-name only. The local dump store keeps one dynamic
          // IR/ASM payload per captured function name (overwritten on
          // re-compile); the shared dump table keeps cross-core visible dynamic
          // payloads for recent captures.
          {
            std::string DumpFilter;
            DumpFormat Format = DumpFormat::Both;
            bool hasFilter = getActiveDumpFilter(DumpFilter, Format);
            // Tier-1 is temporary profiling code. Capturing it doubles the
            // already expensive diagnostic ASM codegen and lengthens the
            // lifecycle race window before publish. The public dump APIs show
            // executable final code: Baseline when PGO is off, Tier-2 when on.
            bool match = hasFilter && detail::shouldCaptureDump(
                                          ctx->tier, DumpFilter, ctx->fnName);
            EJIT_DIAG_DEBUG("dump check filter=%s fn=%s key_hi=0x%08x "
                            "key_lo=0x%08x match=%d &filter=%p",
                            hasFilter ? DumpFilter.c_str() : "(off)",
                            ctx->fnName.c_str(),
                            (uint32_t)(ctx->cacheKey >> 32),
                            (uint32_t)(ctx->cacheKey & 0xffffffffu),
                            match ? 1 : 0, (void *)&dumpFuncFilter());
            if (match) {
              // IR capture always runs first so it succeeds even if the ASM
              // diagnostic path is disabled or fails. Capture only the entry
              // definition: M also contains its full direct-call closure.
              std::string FunctionIR;
              std::string ModuleIR;
              if (Format != DumpFormat::Assembly) {
                if (!detail::renderDumpFunctionIR(M, ctx->fnName, FunctionIR))
                  EJIT_DIAG("dump capture: function not found fn=%s",
                            ctx->fnName.c_str());
                detail::renderDumpModuleIR(M, ModuleIR);
              }

              std::string FunctionAsm;
              std::string ModuleAsm;
          // Textual ASM emit goes through addPassesToEmitFile ->
          // addAsmPrinter -> createMCStreamer(AssemblyFile). Under
          // EJIT_TRIM_LLVM_BACKEND that path is compile-time removed and
          // createMCStreamer returns "textual assembly output unavailable";
          // addAsmPrinter reports it via MCContext::reportError ->
          // llvm::errs() (raw_fd_ostream fd 2), whose constructor is
          // unmapped on bare-metal/SRE and crashes. So under trim we skip
          // ASM (IR is still captured — M.print to a string stream is
          // SRE-safe). To get ASM on target, build with EJIT_DUMP_ASM=ON
          // (re-enables the textual asm backend under trim). The ASM emit's
          // InstPrinter needs snprintf/vsnprintf: link a libc that provides
          // them, OR ejit_test/stubs/ejit_sre_format_stubs.cpp if the SRE
          // libc lacks them (not both — strong-symbol conflict). The success
          // path of the emit does not call errs(), so once the path is
          // compiled in it is SRE-safe.
#if !defined(EJIT_TRIM_LLVM_BACKEND) || defined(EJIT_DUMP_ASM)
              if (Format != DumpFormat::IR && engine->P->optimizerTM &&
                  engine->P->dumpModuleTM) {
                EJIT_DIAG_DEBUG("dump asm begin fn=%s", ctx->fnName.c_str());
                bool FunctionOK = renderDumpAssembly(
                    *engine->P->optimizerTM,
                    cloneDumpFunctionModule(M, ctx->fnName), FunctionAsm);
                bool ModuleOK = renderDumpAssembly(*engine->P->dumpModuleTM,
                                                   CloneModule(M), ModuleAsm);
                if (!FunctionOK || !ModuleOK) {
                  EJIT_DIAG_DEBUG("dump asm addPassesToEmitFile failed fn=%s",
                                  ctx->fnName.c_str());
                }
                EJIT_DIAG_DEBUG("dump asm sizes function=%u module=%u fn=%s",
                                (unsigned)FunctionAsm.size(),
                                (unsigned)ModuleAsm.size(),
                                ctx->fnName.c_str());
              }
#else
              EJIT_DIAG_DEBUG("dump asm skipped (EJIT_TRIM_LLVM_BACKEND, "
                              "EJIT_DUMP_ASM off) fn=%s; IR captured",
                              ctx->fnName.c_str());
#endif
              captureDump(ctx->fnName, ctx->cacheKey, ctx->tier,
                          std::move(FunctionIR), std::move(FunctionAsm),
                          std::move(ModuleIR), std::move(ModuleAsm));
            }
          }
#endif // EJIT_DUMP_SUPPORT

          // Analysis results contain pointers into M. Clear them before this
          // transform returns and ORC is allowed to destroy the module; doing
          // this at the start of the next transform is already too late.
          Optimizer.clearAnalyses();
        });
        // PGO: claim transform-generated __profc_*/__profd_* (Instrumented).
        // Gen creates them inside runPipeline (after addIRModule), so the
        // MR's claim - computed at addIRModule from the original module -
        // does NOT include them. defineMaterializing adds them so ORC
        // lookup resolves (compileCold's Tier-1 counter capture, §5.2).
        {
          orc::SymbolFlagsMap symFlags;
          const auto *Active = engine->P->activeCtx;
          if (Active && Active->counterLayout && Active->counterLayout->lanes)
            symFlags[engine->P->J->mangleAndIntern(PgoCounterLayout::Symbol)] =
                JITSymbolFlags::Exported;
          for (const std::string &name :
               engine->P->lastOptimizer->getLastCounterNames()) {
            symFlags[engine->P->J->mangleAndIntern("__profc_" + name)] =
                JITSymbolFlags::Exported;
            symFlags[engine->P->J->mangleAndIntern("__profd_" + name)] =
                JITSymbolFlags::Exported;
          }
#if defined(EJIT_SRE_PGO_BRANCH_AUDIT) && defined(EJIT_DIAG_ENABLE)
          if (!engine->P->lastOptimizer->getLastPeriodConstLoadSites().empty())
            symFlags[engine->P->J->mangleAndIntern(
                EJitStructFieldPass::PeriodConstCounterName)] =
                    JITSymbolFlags::Exported;
#endif
          if (!symFlags.empty())
            if (auto Err = R.defineMaterializing(std::move(symFlags)))
              EJIT_DIAG("transform: defineMaterializing PGO counters "
                        "failed: %s",
                        toString(std::move(Err)).c_str());
        }
        return std::move(TSM);
      });

  EJIT_DIAG("create OK: LLJIT ready");
  return engine;
}

namespace {

/// The module normalizations the ORC route applies BEFORE addIRModule. Shared
/// with the owner-side prepared-code route so the IR whose identity is compared
/// is produced by exactly the same steps that ORC would have linked.
void normalizeModuleForJIT(Module &M, const std::string &origFnName,
                           const SpecializationContext *Ctx) {
  // Do this before addIRModule so ORC's materialization-unit symbol claims
  // match the definitions that codegen will actually emit.
  isolateSpecializationEntry(M, origFnName);

  Triple TT(M.getTargetTriple());
  if (TT.isAArch64() && TT.isOSBinFormatELF()) {
    // External-symbol access from JIT specializations. The JIT slab is
    // SRE_MemAlloc'd ~2-3GB from the main binary's .text/.data - beyond the
    // AArch64 BL reach (±128MB) but within ADRP reach (±4GB). Treat the two
    // kinds differently rather than clearing dso_local on both:
    //   * Functions: clear dso_local so calls route through JITLink PLT stubs
    //     (PointerJumpStub = ADRP x16; LDR x16,[x16]; BR x16), which bridge the
    //     ±128MB BL gap via a GOT entry. A direct BL to a 2-3GB-distant target
    //     would overflow.
    //   * Globals: keep dso_local so data access is ADRP+LDR (direct, ±4GB
    //     reaches the slab). Clearing them forced a per-global GOT load (62 GOT
    //     loads / ~1700c on DlschCcScheduler vs 0 in AOT) for no reach benefit,
    //     since ADRP already reaches. So globals are NOT cleared.
    for (Function &F : M.functions()) {
      if (F.isDeclaration() && !F.isIntrinsic())
        F.setDSOLocal(false);
    }
  }

  // ejit_entry functions may have internal linkage (static in source). ORC's IR
  // layer excludes local-linkage symbols from the JITDylib symbol table
  // (Layer.cpp: hasLocalLinkage() skip), so a static entry is invisible to
  // lookup ("symbol not found", no materialization). The function being
  // compiled (origFnName) is the JIT lookup target - force it to external
  // linkage so ORC registers and can materialize it. Spec JITDylibs are
  // isolated, so this cannot collide with other specializations.
  if (Function *EntryF = M.getFunction(origFnName))
    if (!EntryF->isDeclaration() && EntryF->hasLocalLinkage())
      EntryF->setLinkage(GlobalValue::ExternalLinkage);

#ifdef EJIT_SRE_PGO_VALUE_PROFILE
  // Value-profile target capture (EJIT_VALUE_PROFILE.md §5.1): the Tier-1
  // compile resolves EVERY module function's runtime address to build the
  // verified address -> IR-PGO-name-MD5 table. Most callees are internal
  // linkage (C `static`), which ORC excludes from the JITDylib symbol table,
  // so lookup would fail for exactly the targets the indirect-call promotion
  // needs. Two-part fix: (1) export every defined function here, BEFORE
  // addIRModule, so ORC claims the symbol; (2) the optimizer's capture
  // re-exports them again AFTER the transform (phase 1 internalized them for
  // IPSCCP) so the EMITTED symbol is global again - a claimed-but-local
  // symbol would link as a null absolute (same claim discipline as the
  // __profc_* counters, §5.2).
  if (Ctx && Ctx->tier == CompileTier::Instrumented) {
    for (Function &F : M.functions())
      if (!F.isDeclaration() && !F.isIntrinsic() && F.hasLocalLinkage())
        F.setLinkage(GlobalValue::ExternalLinkage);
  }
#endif
}

/// Recover AOT state only from an explicit registered data identity, before
/// any optimizer can fold a JIT-private initializer or create a private copy.
Error bindRegisteredData(Module &M, PeriodArrayRegistry &Reg,
                         const std::map<std::string, void *> &UserSymbols) {
  for (GlobalVariable &GV : M.globals()) {
    if (GV.isDeclaration() || GV.getName().empty())
      continue;
    const std::string Name = GV.getName().str();
    void *Address = nullptr;
    if (const auto *Info = Reg.getArrayInfo(Name))
      Address = Info->baseAddr;
    else
      Address = Reg.getStaticVarAddr(Name);
    if (!Address) {
      auto It = UserSymbols.find(Name);
      if (It != UserSymbols.end())
        Address = It->second;
    }
    if (!Address)
      continue;
    auto Bound = EJitExternalizeBoundData(
        M, {Name, reinterpret_cast<uintptr_t>(Address), false});
    if (!Bound)
      return Bound.takeError();
  }
  return Error::success();
}

/// Resolve referenced declarations through the same registry/user/libcall
/// environment used for ordinary linking. Missing bindings cannot be shared.
bool collectEffectiveBindings(
    Module &M, PeriodArrayRegistry &Reg,
    const std::map<std::string, void *> &UserSymbols,
    std::vector<EJitCodeBinding> &Out, std::string &Missing) {
  auto Libcall = [](StringRef Name) -> void * {
    for (const LibcallSymbol &LCS : getLibcallSymbols())
      if (Name == LCS.name)
        return LCS.addr;
    return nullptr;
  };
  for (GlobalVariable &GV : M.globals()) {
    if (!GV.isDeclaration() || GV.getName().empty() || GV.use_empty())
      continue;
    const std::string Name = GV.getName().str();
    void *Addr = nullptr;
    if (const auto *Info = Reg.getArrayInfo(Name))
      Addr = Info->baseAddr;
    else
      Addr = Reg.getStaticVarAddr(Name);
    if (!Addr) {
      auto It = UserSymbols.find(Name);
      if (It != UserSymbols.end())
        Addr = It->second;
    }
    if (!Addr)
      Addr = Libcall(Name);
    if (!Addr) {
      Missing = "data:" + Name;
      return false;
    }
    Out.push_back({Name, reinterpret_cast<uint64_t>(Addr), /*callable=*/false});
  }
  for (Function &F : M.functions()) {
    if (!F.isDeclaration() || F.isIntrinsic() || F.getName().empty() ||
        F.use_empty())
      continue;
    const std::string Name = F.getName().str();
    void *Addr = nullptr;
    auto It = UserSymbols.find(Name);
    if (It != UserSymbols.end())
      Addr = It->second;
    if (!Addr)
      Addr = Libcall(Name);
    if (!Addr) {
      Missing = "function:" + Name;
      return false;
    }
    Out.push_back({Name, reinterpret_cast<uint64_t>(Addr), /*callable=*/true});
  }
  // The backend can lower intrinsics (not external IR declarations) to
  // memcpy/memset and other libcalls. The bare shared JD has no process search
  // fallback: include the same concrete libcall environment as the ordinary
  // route in both the compared identity and the physical link bindings.
  for (const LibcallSymbol &LCS : getLibcallSymbols()) {
    const bool Callable = StringRef(LCS.name) != "__stack_chk_guard";
    auto It = llvm::find_if(Out, [&](const EJitCodeBinding &B) {
      return B.name == LCS.name;
    });
    EJitCodeBinding Binding{LCS.name, reinterpret_cast<uint64_t>(LCS.addr), Callable};
    if (It == Out.end()) Out.push_back(std::move(Binding));
    else *It = std::move(Binding); // ordinary load route gives libcalls precedence
  }
  return true;
}

} // namespace

Expected<EJitCandidateResult> EJitOrcEngine::classifyCandidate(
    StringRef Bitcode, SpecializationContext Ctx,
    EJitCandidateDirectory &Directory, const EJitCodeIdentityScope &Scope) {
  auto Owner = std::make_unique<LLVMContext>();
  auto Buffer = MemoryBuffer::getMemBuffer(Bitcode, "candidate.bc");
  auto Parsed = parseBitcodeFile(Buffer->getMemBufferRef(), *Owner);
  if (!Parsed) return Parsed.takeError();
  Module &M = **Parsed;
  if (auto Err = detail::normalizeJitModuleTarget(
          M, P->J->getTargetTriple(), P->J->getDataLayout()))
    return std::move(Err);
  Ctx.tier = CompileTier::Instrumented;
  Ctx.samplingSessionId = 0; // no runtime collector or private T1 is allocated
  normalizeModuleForJIT(M, Ctx.fnName, &Ctx);
  if (auto Err = bindRegisteredData(M, *P->periodReg, P->userSymbols))
    return std::move(Err);
  std::vector<EJitCodeBinding> Bindings;
  std::string Missing;
  if (!collectEffectiveBindings(M, *P->periodReg, P->userSymbols, Bindings, Missing))
    return make_error<StringError>("candidate binding unavailable: " + Missing,
                                   inconvertibleErrorCode());
  EJitCodeIdentityScope BindingScope = Scope;
  if (Ctx.traditionalVersion)
    BindingScope.compilerPolicy += "/traditional";
  BindingScope.bindingGeneration = EJitBindingGeneration(Bindings);
  const unsigned DiagLevel = reuseDiagnosticStore().levelFor(Scope.entry);
  EJitCandidateCapture Capture(Directory, BindingScope, Bindings,
      EJitIdentityDiagnosticOptions{DiagLevel != 0, DiagLevel >= 2 ? 256u : 0u});
  Ctx.candidateCapture = &Capture;
  auto &Optimizer = P->optimizerFor(Ctx);
  Optimizer.clearAnalyses();
  P->candidatePipelines.fetchAdd(1);
  Optimizer.runPipeline(M, Ctx);
  Optimizer.clearAnalyses();
  return Capture.takeResult();
}

Expected<std::unique_ptr<EJitPreparedCode>>
EJitOrcEngine::prepareFinalCode(StringRef bitcodeData, uint64_t cacheKey,
                                const std::string &origFnName,
                                const EJitCodeIdentityScope &Scope,
                                orc::ThreadSafeModule *IndependentModule) {
  if (IndependentModule)
    *IndependentModule = {};
  const SpecializationContext *Ctx = P->activeCtx;
  if (!Ctx)
    return make_error<StringError>("no active specialization context",
                                   inconvertibleErrorCode());
  if (!P->J)
    return make_error<StringError>("no LLJIT for prepared code",
                                   inconvertibleErrorCode());
  auto CtxOwner = std::make_unique<LLVMContext>();
  auto Buf = MemoryBuffer::getMemBuffer(
      bitcodeData, ("prep_" + std::to_string(cacheKey) + ".bc"));
  auto ModuleOrErr = parseBitcodeFile(Buf->getMemBufferRef(), *CtxOwner);
  if (!ModuleOrErr)
    return ModuleOrErr.takeError();
  Module &M = **ModuleOrErr;

  // The identity and the linked object must describe the same target. ORC only
  // fills the DataLayout (LLJIT::applyDataLayout) and never the triple, while
  // EJitPreparedCode::create requires both, so pin both explicitly to the
  // engine's target BEFORE the pipeline runs.
  if (auto Err = detail::normalizeJitModuleTarget(
          M, P->J->getTargetTriple(), P->J->getDataLayout()))
    return std::move(Err);

  normalizeModuleForJIT(M, origFnName, Ctx);
  if (auto Err = bindRegisteredData(M, *P->periodReg, P->userSymbols))
    return std::move(Err);

  // The REAL pipeline, identical to the ORC transform layer's, with this
  // engine's active context (profile bundle, tier, dimensions, bound pointers).
  auto &Optimizer = P->optimizerFor(*Ctx);
  Optimizer.clearAnalyses();
  P->finalPipelines.fetchAdd(1);
  Optimizer.runPipeline(M, *Ctx);
  Optimizer.clearAnalyses();
  if (verifyModule(M))
    return make_error<StringError>("prepared module failed verification",
                                   inconvertibleErrorCode());

  std::vector<EJitCodeBinding> Bindings;
  std::string Missing;
  if (!collectEffectiveBindings(M, *P->periodReg, P->userSymbols, Bindings,
                                Missing))
    return make_error<StringError>("unresolved effective binding: " + Missing,
                                   inconvertibleErrorCode());

  EJitCodeIdentityScope BindingScope = Scope;
  if (Ctx->traditionalVersion)
    BindingScope.compilerPolicy += "/traditional";
  BindingScope.bindingGeneration = EJitBindingGeneration(Bindings);
  return EJitPreparedCode::create(
      orc::ThreadSafeModule(std::move(*ModuleOrErr), std::move(CtxOwner)),
      BindingScope, Bindings, {}, IndependentModule);
}

EJitOrcEngine::PipelineStats EJitOrcEngine::pipelineStats() const {
  return {P->candidatePipelines.loadAcquire(), P->finalPipelines.loadAcquire(),
          P->ordinaryPipelines.loadAcquire(),
          P->independentPreparedLoads.loadAcquire()};
}

EJitPreparedCodeEmitter *EJitOrcEngine::preparedEmitter() {
  if (!P->J)
    return nullptr;
  if (!P->preparedEmitter) {
    // A process-wide owner epoch keeps the physical JITDylib names unique even
    // when several engines exist in one process (the emitter rejects a name
    // collision instead of merging two owners' code).
    static EJitAtomicU32 NextOwnerEpoch{0};
    uint32_t Epoch = NextOwnerEpoch.fetchAdd(1) + 1;
    P->preparedEmitter =
        std::make_unique<EJitPreparedCodeEmitter>(*P->J, Epoch);
  }
  return P->preparedEmitter.get();
}

EJitPreparedCodeEmitter::Stats EJitOrcEngine::preparedEmitterStats() const {
  if (!P->preparedEmitter)
    return {};
  return P->preparedEmitter->stats();
}

Error EJitOrcEngine::loadBitcodeModule(StringRef bitcodeData, uint64_t cacheKey,
                                       const std::string &origFnName) {
  EJIT_DIAG_VERBOSE("loadBitcode key=0x%016lx func=%s size=%zu", cacheKey,
                    origFnName.c_str(), bitcodeData.size());
  auto Ctx = std::make_unique<LLVMContext>();
  auto Buf = MemoryBuffer::getMemBuffer(
      bitcodeData, ("spec_" + std::to_string(cacheKey) + ".bc"));
  auto ModuleOrErr = parseBitcodeFile(Buf->getMemBufferRef(), *Ctx);
  if (!ModuleOrErr) {
    EJIT_DIAG("loadBitcode FAIL key=0x%016lx: parse bitcode error", cacheKey);
    return ModuleOrErr.takeError();
  }

  if (auto Err = detail::normalizeJitModuleTarget(
          **ModuleOrErr, P->J->getTargetTriple(), P->J->getDataLayout()))
    return Err;

  // Do this before addIRModule so ORC's materialization-unit symbol claims
  // match the definitions that codegen will actually emit. Shared with the
  // owner-side prepared-code route (normalizeModuleForJIT) so the two can never
  // diverge.
  normalizeModuleForJIT(**ModuleOrErr, origFnName, P->activeCtx);
  if (P->bindRepresentativeData &&
      (!P->activeCtx || !P->activeCtx->traditionalVersion))
    if (auto Err =
            bindRegisteredData(**ModuleOrErr, *P->periodReg, P->userSymbols))
      return Err;

  return loadNormalizedModule(
      orc::ThreadSafeModule(std::move(*ModuleOrErr), std::move(Ctx)), cacheKey,
      origFnName, false);
}

Error EJitOrcEngine::loadOptimizedModule(orc::ThreadSafeModule Module,
                                         uint64_t cacheKey,
                                         const std::string &origFnName) {
  if (!Module || !P->J || !P->activeCtx ||
      P->activeCtx->tier != CompileTier::PGOUse)
    return make_error<StringError>(
        "independent prepared emission requires Tier-2",
        inconvertibleErrorCode());
  if (Module.withModuleDo([&](llvm::Module &M) {
        auto *Entry = M.getFunction(origFnName);
        if (!Entry || Entry->isDeclarationForLinker() ||
            M.getTargetTriple() != P->J->getTargetTriple() ||
            M.getDataLayout() != P->J->getDataLayout() || verifyModule(M))
          return true;
        // The optimizer may internalize the root before eligibility fails.
        // Match prepared-code emission's lookup export without rerunning
        // passes.
        if (Entry->hasLocalLinkage())
          Entry->setLinkage(GlobalValue::ExternalLinkage);
        return false;
      }))
    return make_error<StringError>("invalid independent prepared module/target",
                                   inconvertibleErrorCode());
  P->independentPreparedLoads.fetchAdd(1);
  return loadNormalizedModule(std::move(Module), cacheKey, origFnName, true);
}

Error EJitOrcEngine::loadNormalizedModule(orc::ThreadSafeModule Module,
                                          uint64_t cacheKey,
                                          const std::string &origFnName,
                                          bool Optimized) {
  llvm::Module &M = *Module.getModuleUnlocked();

  // Collect global variable addresses from the registry for symbols
  // that appear as external declarations in the bitcode module.
  orc::SymbolMap globalSymbols;
  for (GlobalVariable &GV : M.globals()) {
    if (!GV.isDeclaration() || GV.getName().empty())
      continue;
    void *addr = nullptr;
    if (const auto *info = P->periodReg->getArrayInfo(GV.getName().str()))
      addr = info->baseAddr;
    else
      addr = P->periodReg->getStaticVarAddr(GV.getName().str());
    if (!addr)
      continue;
    globalSymbols[P->J->mangleAndIntern(GV.getName())] = orc::ExecutorSymbolDef(
        orc::ExecutorAddr::fromPtr(addr), JITSymbolFlags::Exported);
  }

  // Each specialization gets its own JITDylib so that symbols from
  // different specializations (same TU bitcode loaded multiple times)
  // never conflict. Remove any stale JD from a previous compilation
  // of the same cacheKey (e.g., after ejit_clear_cache).
  // PGO: a Tier-2 recompile for the same cacheKey removes the Tier-1
  // JITDylib BEFORE the new compile.  This is safe under code-pool v1
  // (NO_RECLAIM) where slab memory is never freed, so existing Tier-1
  // fnPtrs in the cache remain valid.  A future retain-until-publish
  // path (deferring removeJITDylib until after cachePublish succeeds)
  // would be needed for reclaimable memory managers (§5 JD lifecycle).
  auto it = P->specDylibs.find(cacheKey);
  if (it != P->specDylibs.end()) {
    discardPendingVersionIR(it->second->getName());
    if (auto Err = P->J->getExecutionSession().removeJITDylib(*it->second))
      return Err;
    P->specDylibs.erase(it);
  }

  const char *TierTag =
      P->activeCtx && P->activeCtx->tier == CompileTier::Instrumented
          ? "t1"
          : P->activeCtx && P->activeCtx->tier == CompileTier::PGOUse ? "t2"
                                                                      : "base";
  auto JDOrErr = P->J->createJITDylib("spec_" + std::string(TierTag) + "_" +
                                      std::to_string(cacheKey) + "_attempt_" +
                                      std::to_string(nextVersionCodeAttempt()));
  if (!JDOrErr) {
    EJIT_DIAG("loadBitcode FAIL key=0x%016lx: create JITDylib error", cacheKey);
    return JDOrErr.takeError();
  }

  // Resolve undefined function symbols from user-registered table.
  // Required for bare-metal where dynamic lookup (dlsym) is unavailable.
  for (Function &F : M.functions()) {
    if (!F.isDeclaration() || F.getName().empty() ||
        isEJitLocalFreeDimFunction(F))
      continue;
    std::string name = F.getName().str();
    if (globalSymbols.count(P->J->mangleAndIntern(name)))
      continue;
    auto it = P->userSymbols.find(name);
    if (it == P->userSymbols.end())
      continue;
    globalSymbols[P->J->mangleAndIntern(name)] = orc::ExecutorSymbolDef(
        orc::ExecutorAddr::fromPtr(it->second), JITSymbolFlags::Exported);
  }
  for (GlobalVariable &GV : M.globals()) {
    if (!GV.isDeclaration() || GV.getName().empty())
      continue;
    std::string name = GV.getName().str();
    if (globalSymbols.count(P->J->mangleAndIntern(name)))
      continue;
    auto it = P->userSymbols.find(name);
    if (it == P->userSymbols.end())
      continue;
    globalSymbols[P->J->mangleAndIntern(name)] = orc::ExecutorSymbolDef(
        orc::ExecutorAddr::fromPtr(it->second), JITSymbolFlags::Exported);
  }
#ifdef EJIT_DIAG_ENABLE
  if (gEJitDiagLevel >= EJIT_LOG_LVL_DEBUG) {
    SmallPtrSet<const Function *, 16> Funcs;
    SmallPtrSet<const GlobalVariable *, 16> Globals;
    collectReferencedExternalDecls(M, Funcs, Globals);
    SmallVector<std::string, 16> Names;
    size_t NF = 0, NG = 0;
    auto tally = [&](const GlobalValue &GV, StringRef Prefix, size_t &Count) {
      if (globalSymbols.count(P->J->mangleAndIntern(GV.getName())))
        return;
      ++Count;
      if (Names.size() < 32)
        Names.push_back((Prefix + GV.getName()).str());
    };
    for (const Function &F : M.functions())
      if (Funcs.contains(&F) && !F.getName().empty() &&
          !isEJitLocalFreeDimFunction(F))
        tally(F, "f:", NF);
    for (const GlobalVariable &GV : M.globals())
      if (Globals.contains(&GV))
        tally(GV, "g:", NG);
    if (NF || NG)
      EJIT_DIAG("loadBitcode: %zu unresolved external(s) not registered "
                "(%zu funcs, %zu globals)", NF + NG, NF, NG);
    EJIT_DIAG_DEBUG("loadBitcode: %zu unresolved name(s) listed (of %zu total):",
                    Names.size(), NF + NG);
    for (const std::string &N : Names)
      EJIT_DIAG_DEBUG("  %s", N.c_str());
  }
#endif

  // Provide codegen-synthesized runtime symbols (memset/memcpy/memmove/memcmp
  // and the stack-protector guard/fail) that the AOT symbol collector cannot
  // register because they are never present as IR declarations — the JIT
  // back-end lowers the llvm.mem* intrinsics and -fstack-protector attributes
  // into references to them. On freestanding targets process-symbol lookup is
  // disabled, so without these every JIT compilation fails at link time.
  // They go into the spec JITDylib (which is isolated: it does not link back
  // to the main JITDylib) so each specialization resolves them locally.
  for (const LibcallSymbol &LCS : getLibcallSymbols())
    globalSymbols[P->J->mangleAndIntern(LCS.name)] = orc::ExecutorSymbolDef(
        orc::ExecutorAddr::fromPtr(LCS.addr), JITSymbolFlags::Exported);
#ifdef EJIT_ASAN
  // Same class as the libcalls above: the entry stub is emitted by the
  // optimization pipeline after this load-time scan, so none of its
  // references appear as IR declarations here. Freestanding targets have no
  // process-symbol fallback, so the engine carries them itself: the two
  // hooks, and (freestanding) the per-core scheduling cell the stub reads
  // with one constant load.
  for (auto [HookName, HookAddr] :
       {std::pair{"__ejit_asan_gate",
                  reinterpret_cast<void *>(&__ejit_asan_gate)},
        std::pair{"__ejit_asan_mismatch",
                  reinterpret_cast<void *>(&__ejit_asan_mismatch)},
#ifdef EJIT_FREESTANDING
        std::pair{"__ejit_asan_cell",
                  reinterpret_cast<void *>(&__ejit_asan_cell)}
#endif
       })
    globalSymbols[P->J->mangleAndIntern(HookName)] = orc::ExecutorSymbolDef(
        orc::ExecutorAddr::fromPtr(HookAddr), JITSymbolFlags::Exported);
#endif

#ifdef EJIT_SRE_PGO_VALUE_PROFILE
  // Gen introduces these declarations after loadBitcodeModule's symbol scan.
  // Bind the registered collector hooks before materialization, even though
  // the uninstrumented input has no references to them yet.
  for (const char *Name : {"__llvm_profile_instrument_target",
                           "__llvm_profile_instrument_memop",
                           "ejit_vp_record_scalar", "ejit_vp_record_scalar_session"}) {
    auto It = P->userSymbols.find(Name);
    if (It != P->userSymbols.end())
      globalSymbols[P->J->mangleAndIntern(Name)] = orc::ExecutorSymbolDef(
          orc::ExecutorAddr::fromPtr(It->second), JITSymbolFlags::Exported);
  }
#endif

  // Define all collected symbols in the spec JITDylib before loading the
  // IR module so the JIT linker can resolve external references.
  if (!globalSymbols.empty()) {
    if (auto Err =
            JDOrErr->define(orc::absoluteSymbols(std::move(globalSymbols))))
      return joinErrors(std::move(Err),
                        P->J->getExecutionSession().removeJITDylib(*JDOrErr));
  }

  uint64_t HashSequence = 0;
  if (Optimized && P->activeCtx)
    HashSequence = captureVersionIR(M, *P->activeCtx, JDOrErr->getName());
  Error AddError =
      Optimized ? P->J->getIRCompileLayer().add(*JDOrErr, std::move(Module))
                : P->J->addIRModule(*JDOrErr, std::move(Module));
  if (AddError) {
    if (HashSequence) {
      discardPendingVersionIR(JDOrErr->getName());
      completeVersionHash(HashSequence, {}, VersionHashStage::Failed);
    }
    EJIT_DIAG("loadBitcode FAIL key=0x%016lx: add IR module error", cacheKey);
    return joinErrors(std::move(AddError),
                      P->J->getExecutionSession().removeJITDylib(*JDOrErr));
  }

  P->specDylibs[cacheKey] = &*JDOrErr;
  EJIT_DIAG_VERBOSE("loadBitcode OK key=0x%016lx func=%s", cacheKey,
                    origFnName.c_str());
  return Error::success();
}

Expected<void *> EJitOrcEngine::lookup(uint64_t cacheKey,
                                       const std::string &name) {
  auto it = P->specDylibs.find(cacheKey);
  if (it == P->specDylibs.end()) {
    EJIT_DIAG("lookup FAIL key=0x%016lx name=%s: no spec JITDylib", cacheKey,
              name.c_str());
    return make_error<StringError>("No specialization JITDylib found for: " +
                                       std::to_string(cacheKey),
                                   inconvertibleErrorCode());
  }

  auto addr = P->J->lookup(*it->second, name);
  if (!addr) {
    failPendingVersionIR(it->second->getName());
    EJIT_DIAG("lookup FAIL key=0x%016lx name=%s: symbol not found", cacheKey,
              name.c_str());
    return addr.takeError();
  }
  void *Ptr = reinterpret_cast<void *>(addr->getValue());

  EJIT_DIAG_VERBOSE("lookup OK key=0x%016lx name=%s ptr=%p", cacheKey,
                    name.c_str(), Ptr);
  return Ptr;
}

void EJitOrcEngine::setActiveContext(const SpecializationContext *ctx) {
  P->activeCtx = ctx;
}

const SpecializationContext *EJitOrcEngine::getActiveContext() const {
  return P->activeCtx;
}

ArrayRef<std::string> EJitOrcEngine::getLastCounterNames() const {
  if (P->lastOptimizer)
    return P->lastOptimizer->getLastCounterNames();
  return {};
}

ArrayRef<EJitVpFunctionInfo> EJitOrcEngine::getLastVpFunctions() const {
  if (P->lastOptimizer)
    return P->lastOptimizer->getLastVpFunctions();
  return {};
}

#if defined(EJIT_SRE_PGO_BRANCH_AUDIT) && defined(EJIT_DIAG_ENABLE)
ArrayRef<EJitPeriodConstLoadSite> EJitOrcEngine::getLastPeriodConstLoadSites() const {
  if (P->lastOptimizer)
    return P->lastOptimizer->getLastPeriodConstLoadSites();
  return {};
}
#endif

bool EJitOrcEngine::printPeriodConstRanking() const {
  const bool Selected = P->optimizer && P->optimizer->printPeriodConstRanking();
  const bool Traditional = P->traditionalOptimizer &&
                          P->traditionalOptimizer->printPeriodConstRanking();
  return Selected || Traditional;
}

void EJitOrcEngine::addUserSymbol(const std::string &name, void *addr) {
  P->userSymbols[name] = addr;
}

#ifdef EJIT_SRE_CODE_POOL
EJitTieredCodePoolStats EJitOrcEngine::getTieredCodePoolStats() const {
  EJitTieredCodePoolStats Out;
  if (P->nearCodePool)
    Out.near = P->nearCodePool->getStats();
  if (P->farCodePool)
    Out.far = P->farCodePool->getStats();
  sumPoolCounters(Out.total, Out.near, Out.far);
  Out.total.rwEnableInvocations =
      Out.near.rwEnableInvocations + Out.far.rwEnableInvocations;
  return Out;
}

bool EJitOrcEngine::findCodeRange(const void *FnPtr,
                                  EJitCompiledCodeInfo &Out) const {
  if (!P->nearCodePool && !P->farCodePool) {
    EJIT_DIAG("findCodeRange FAIL: no code pool (fnPtr=%p)", FnPtr);
    return false;
  }
  if (P->nearCodePool && P->nearCodePool->findRange(FnPtr, Out))
    return true;
  return P->farCodePool && P->farCodePool->findRange(FnPtr, Out);
}

bool EJitOrcEngine::isCodeReady(const void *FnPtr) const {
  EJitCompiledCodeInfo Info{};
  return findCodeRange(FnPtr, Info);
}

Error EJitOrcEngine::flushPendingCode() {
  if (!P->nearCodePool)
    return Error::success();
  return P->nearCodePool->flushPendingRanges();
}
#endif
