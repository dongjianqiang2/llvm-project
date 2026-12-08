//===-- EJitOrcEngine.cpp - OrcJIT Engine Wrapper -------------------------===//

#include "llvm/ExecutionEngine/EJIT/EJitOrcEngine.h"
#include "EJitCodePoolCounters.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/Bitcode/BitcodeReader.h"
#include "llvm/Config/Targets.h"
#include "llvm/ExecutionEngine/EJIT/EJitAtomic.h"
#include "llvm/ExecutionEngine/EJIT/EJitDiag.h"
#include "llvm/ExecutionEngine/EJIT/EJitLibcallStubs.h"
#include "llvm/ExecutionEngine/EJIT/EJitLinkDiagPlugin.h"
#include "llvm/ExecutionEngine/EJIT/EJitLinkOptimizationPlugin.h"
#include "llvm/ExecutionEngine/EJIT/EJitOptimizer.h"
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
  JTMBOrErr->setCodeModel(CodeModel::Small);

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
  engine->P->optimizer = std::make_unique<EJitOptimizer>(
      periodReg, config.preserveDimensions, engine->P->optimizerTM.get());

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

          engine->P->optimizer->runPipeline(M, *ctx);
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
        });
        // PGO: claim transform-generated __profc_*/__profd_* (Instrumented).
        // Gen creates them inside runPipeline (after addIRModule), so the
        // MR's claim - computed at addIRModule from the original module -
        // does NOT include them. defineMaterializing adds them so ORC
        // lookup resolves (compileCold's Tier-1 counter capture, §5.2).
        {
          orc::SymbolFlagsMap symFlags;
          for (const std::string &name :
               engine->P->optimizer->getLastCounterNames()) {
            symFlags[engine->P->J->mangleAndIntern("__profc_" + name)] =
                JITSymbolFlags::Exported;
            symFlags[engine->P->J->mangleAndIntern("__profd_" + name)] =
                JITSymbolFlags::Exported;
          }
#if defined(EJIT_SRE_PGO_BRANCH_AUDIT) && defined(EJIT_DIAG_ENABLE)
          if (!engine->P->optimizer->getLastPeriodConstLoadSites().empty())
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

Error EJitOrcEngine::loadBitcodeModule(StringRef bitcodeData, uint64_t cacheKey,
                                       const std::string &origFnName) {
  EJIT_DIAG_VERBOSE("loadBitcode key=0x%016lx func=%s size=%zu", cacheKey,
                    origFnName.c_str(), bitcodeData.size());
  auto Ctx = std::make_unique<LLVMContext>();
  auto Buf = MemoryBuffer::getMemBuffer(
      bitcodeData, ("spec_" + std::to_string(cacheKey) + ".bc"),
      /*RequiresNullTerminator=*/false);
  auto ModuleOrErr = parseBitcodeFile(Buf->getMemBufferRef(), *Ctx);
  if (!ModuleOrErr) {
    EJIT_DIAG("loadBitcode FAIL key=0x%016lx: parse bitcode error", cacheKey);
    return ModuleOrErr.takeError();
  }

  // Do this before addIRModule so ORC's materialization-unit symbol claims
  // match the definitions that codegen will actually emit.
  isolateSpecializationEntry(**ModuleOrErr, origFnName);

  Triple TT((*ModuleOrErr)->getTargetTriple());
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
    for (Function &F : (*ModuleOrErr)->functions()) {
      if (F.isDeclaration() && !F.isIntrinsic())
        F.setDSOLocal(false);
    }
  }

  // ejit_entry functions may have internal linkage (e.g. declared `static` in
  // source). ORC's IR layer excludes local-linkage symbols from the JITDylib
  // symbol table (Layer.cpp: hasLocalLinkage() skip), so a static entry is
  // invisible to lookup ("symbol not found", no materialization). The function
  // being compiled (origFnName) is the JIT lookup target — force it to
  // external linkage so ORC registers and can materialize it. Spec JITDylibs
  // are isolated, so this cannot collide with other specializations.
  if (Function *EntryF = (*ModuleOrErr)->getFunction(origFnName))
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
  if (P->activeCtx && P->activeCtx->tier == CompileTier::Instrumented) {
    for (Function &F : (**ModuleOrErr).functions())
      if (!F.isDeclaration() && !F.isIntrinsic() && F.hasLocalLinkage())
        F.setLinkage(GlobalValue::ExternalLinkage);
  }
#endif

  // Collect global variable addresses from the registry for symbols
  // that appear as external declarations in the bitcode module.
  orc::SymbolMap globalSymbols;
  for (GlobalVariable &GV : (*ModuleOrErr)->globals()) {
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
      EJIT_DIAG("loadBitcode key=0x%016lx: remove stale JD FAILED: %s",
                cacheKey, toString(std::move(Err)).c_str());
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
  for (Function &F : (*ModuleOrErr)->functions()) {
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
  for (GlobalVariable &GV : (*ModuleOrErr)->globals()) {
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
    collectReferencedExternalDecls(**ModuleOrErr, Funcs, Globals);
    SmallVector<std::string, 16> Names;
    size_t NF = 0, NG = 0;
    auto tally = [&](const GlobalValue &GV, StringRef Prefix, size_t &Count) {
      if (globalSymbols.count(P->J->mangleAndIntern(GV.getName())))
        return;
      ++Count;
      if (Names.size() < 32)
        Names.push_back((Prefix + GV.getName()).str());
    };
    for (const Function &F : (*ModuleOrErr)->functions())
      if (Funcs.contains(&F) && !F.getName().empty() &&
          !isEJitLocalFreeDimFunction(F))
        tally(F, "f:", NF);
    for (const GlobalVariable &GV : (*ModuleOrErr)->globals())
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

  // Define all collected symbols in the spec JITDylib before loading the
  // IR module so the JIT linker can resolve external references.
  if (!globalSymbols.empty()) {
    size_t nGlobals = globalSymbols.size();
    (void)nGlobals;
    if (auto Err =
            JDOrErr->define(orc::absoluteSymbols(std::move(globalSymbols))))
      EJIT_DIAG("loadBitcode key=0x%016lx: define %zu global(s) FAILED: %s",
                cacheKey, nGlobals, toString(std::move(Err)).c_str());
  }

  if (auto Err = P->J->addIRModule(
          *JDOrErr,
          orc::ThreadSafeModule(std::move(*ModuleOrErr), std::move(Ctx)))) {
    EJIT_DIAG("loadBitcode FAIL key=0x%016lx: add IR module error", cacheKey);
    return Err;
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
  if (P->optimizer)
    return P->optimizer->getLastCounterNames();
  return {};
}

ArrayRef<EJitVpFunctionInfo> EJitOrcEngine::getLastVpFunctions() const {
  if (P->optimizer)
    return P->optimizer->getLastVpFunctions();
  return {};
}

#if defined(EJIT_SRE_PGO_BRANCH_AUDIT) && defined(EJIT_DIAG_ENABLE)
ArrayRef<EJitPeriodConstLoadSite> EJitOrcEngine::getLastPeriodConstLoadSites() const {
  if (P->optimizer)
    return P->optimizer->getLastPeriodConstLoadSites();
  return {};
}
#endif

bool EJitOrcEngine::printPeriodConstRanking() const {
  return P->optimizer && P->optimizer->printPeriodConstRanking();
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
