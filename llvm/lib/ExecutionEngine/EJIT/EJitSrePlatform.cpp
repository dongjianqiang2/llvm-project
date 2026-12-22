//===-- EJitSrePlatform.cpp - SRE platform adapter for the code pool ------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
//  Wires EJitCodePoolManager to the real SRE platform primitives. Compiled
//  only when EJIT_SRE_CODE_POOL is enabled. The platform symbols (enable_ex,
//  split_2m_to_4k, SRE_MemDbgAlloc) are ONLY declared here — never defined and
//  never given weak fallbacks. The real platform / business link environment
//  must supply their strong definitions; if a symbol is missing it must surface
//  as a link-time error rather than be silently satisfied by a no-op. Host unit
//  tests do not reference makeSreCodePoolManager (they inject mock callbacks
//  into EJitCodePoolManager directly), so this translation unit's external
//  references are never pulled into a host test link.
//
//===----------------------------------------------------------------------===//

#ifdef EJIT_SRE_CODE_POOL

#include "llvm/ExecutionEngine/EJIT/EJitSrePlatform.h"
#include "llvm/ExecutionEngine/EJIT/EJitDiag.h"
#include "llvm/ExecutionEngine/EJIT/EJitSharedTaskPoolState.h" // seal/split granule contract

#include <cstdint>

// The CMake option validates this, but a manual -D can bypass it: without
// EJIT_FIXED_CODE_POOL the FOR_T1 wiring below silently compiles out.
#if defined(EJIT_FIXED_CODE_POOL_FOR_T1) && !defined(EJIT_FIXED_CODE_POOL)
#error "EJIT_FIXED_CODE_POOL_FOR_T1 requires EJIT_FIXED_CODE_POOL"
#endif

#ifndef EJIT_SRE_CODE_POOL_SIZE
#define EJIT_SRE_CODE_POOL_SIZE                                                \
  (static_cast<unsigned long long>(2) * 1024 * 1024)
#endif

#ifndef EJIT_SRE_CODE_POOL_PTNO
#define EJIT_SRE_CODE_POOL_PTNO 8
#endif

namespace {
constexpr unsigned long long kSrePoolSize = EJIT_SRE_CODE_POOL_SIZE;
constexpr unsigned char kSrePtNo =
    static_cast<unsigned char>(EJIT_SRE_CODE_POOL_PTNO);
constexpr unsigned kSreMid = 0;
#ifdef EJIT_SRE_CODE_POOL_MID
static_assert(EJIT_SRE_CODE_POOL_MID == kSreMid,
              "EJIT_SRE_CODE_POOL_MID is retired; only module ID 0 is supported");
#endif
constexpr size_t k2MiB = static_cast<size_t>(2) * 1024 * 1024;
constexpr size_t k4KiB = static_cast<size_t>(4) * 1024;
} // namespace

// Hard-lock the platform split/seal granularities against the shared-pool
// contract copies: splitting by one size and sealing by another would leave
// RWX windows or fail seals — memory safety, not just a perf issue.
static_assert(k2MiB == llvm::ejit::kEJitSharedSplitGranule,
              "SRE pool split granule (2 MiB) must equal "
              "kEJitSharedSplitGranule (EJitSharedTaskPoolState.h).");
static_assert(k4KiB == llvm::ejit::kEJitSharedSealPage,
              "SRE pool seal page (4 KiB) must equal "
              "kEJitSharedSealPage (EJitSharedTaskPoolState.h).");

//===----------------------------------------------------------------------===//
// Platform primitives (declaration only — defined by the platform/business)
//
// enable_ex / split_2m_to_4k are renamed via asm labels so the generic
// identifiers (ejit_sre_enable_ex / ejit_sre_split_2m_to_4k) are used in C++
// while the linker sees the real platform symbol names. These are intentionally
// NOT given weak fallbacks: in static-pack / partial-link / platform-SDK
// scenarios a weak local definition could shadow or collide with the real
// symbol or bind incorrectly. EmbeddedJIT only declares and calls them; the
// platform must provide the strong definitions.
//===----------------------------------------------------------------------===//
extern "C" unsigned
ejit_sre_enable_ex(unsigned startLevel,
                   unsigned long long va) __asm__("enable_ex");

// Split a 2MiB-aligned [va, va + size) window into 4KiB mappings. Must be
// called before any per-page enable_ex on that window. Returns 0 on success.
extern "C" unsigned
ejit_sre_split_2m_to_4k(unsigned long long va,
                        unsigned long long size) __asm__("split_2m_to_4k");

// Make a 4KiB page writable (RX -> RW) so JIT code can be written into a fixed
// region placed in the executable code segment. Symmetric to enable_ex (which
// makes a page executable, RW -> RX). Returns 0 on success. Only declared when
// the fixed code pool is placed in the code segment
// (EJIT_FIXED_CODE_POOL); the platform MUST supply the strong
// definition - there is intentionally no weak no-op fallback, so a missing
// enable_rw surfaces as a hard link error rather than silent non-writability.
// Platform signature: unsigned enable_rw(unsigned level, unsigned long long va)
// (level mirrors enable_ex's startLevel; the EnableRw lambda below passes 1).
//
// W^X contract: enable_rw MUST clear execute permission (set UXN/PXN on
// AArch64) as well as set write permission (AP bit), so the page transitions
// RX -> RW (writable, NOT executable) during the write window. Flipping only
// the AP/write bit would leave the page RWX, violating W^X. enable_ex is the
// symmetric inverse (RW -> RX: clear write, set executable + I-cache sync).
#if defined(EJIT_FIXED_CODE_POOL)
extern "C" unsigned
ejit_sre_enable_rw(unsigned level, unsigned long long va) __asm__("enable_rw");
#endif

extern "C" void *SRE_MemDbgAlloc(unsigned int mid, unsigned char ptNo,
                                 unsigned long size, const char *func,
                                 unsigned int line);

// Fixed code-pool region bounds, defined by the linker script (a .text.ejit
// output section bracketed by these two symbols). When EJIT_FIXED_CODE_POOL is
// on, makeSreCodePoolManager() prefers this fixed region over dynamic
// SRE_MemDbgAlloc so JIT code lands at a stable, predictable address (enabling
// direct bl/adrp reach to AOT code). Declared weak on the host (absent -> null
// -> dynamic fallback, so host tests link without a linker script) and strong
// under EJIT_FREESTANDING, exactly like __start_ejit_bitcode in EJit.cpp: a
// bare-metal link MUST define them via the linker script, and a missing
// definition is a hard link error rather than a silent no-op.
#if defined(EJIT_FIXED_CODE_POOL)
extern "C" {
#ifndef EJIT_FREESTANDING
extern const unsigned char __ejit_code_start[] __attribute__((weak));
extern const unsigned char __ejit_code_end[] __attribute__((weak));
#else
extern const unsigned char __ejit_code_start[];
extern const unsigned char __ejit_code_end[];
#endif
}
#endif

namespace {
/// Make newly-written JIT code in [Va, Va + Size) observable to instruction
/// fetch. On AArch64 the I-cache does not snoop D-cache writes, so code
/// written into a RW page is not executable until the D-cache is cleaned and
/// the I-cache invalidated for that range, then the core context-syncs.
/// enable_ex makes the page executable but does NOT perform this cache sync,
/// so the seal path does it explicitly before making the page executable.
///
/// Per-core: every core that executes JIT code seals in its own translation
/// context, so each executing core syncs its own I-cache before first
/// execution.
///
/// Inline asm rather than __builtin___clear_cache / llvm::sys::Memory::
/// InvalidateInstructionCache: both resolve to the external __clear_cache
/// symbol, which the freestanding SRE link does not provide.
void syncCodeCaches(uintptr_t Va, size_t Size) {
  if (Size == 0)
    return;
#ifdef __aarch64__
  uint64_t Ctr;
  __asm__ __volatile__("mrs %0, ctr_el0" : "=r"(Ctr));
  size_t DLine = static_cast<size_t>(4) << ((Ctr >> 16) & 0xF);
  size_t ILine = static_cast<size_t>(4) << (Ctr & 0xF);

  uintptr_t End = Va + Size;
  uintptr_t P = Va & ~static_cast<uintptr_t>(DLine - 1);
  for (; P < End; P += DLine)
    __asm__ __volatile__("dc cvau, %0" ::"r"(P) : "memory");
  __asm__ __volatile__("dsb ish" ::: "memory");

  P = Va & ~static_cast<uintptr_t>(ILine - 1);
  for (; P < End; P += ILine)
    __asm__ __volatile__("ic ivau, %0" ::"r"(P) : "memory");
  __asm__ __volatile__("dsb ish" ::: "memory");
  __asm__ __volatile__("isb" ::: "memory");
#else
  // Non-AArch64 (host) fallback: compiler-rt/libgcc is available here, so the
  // builtin's __clear_cache resolves. The SRE target is always AArch64.
  __builtin___clear_cache(reinterpret_cast<char *>(Va),
                          reinterpret_cast<char *>(Va + Size));
#endif
}

/// Seal one code range on the calling core: make the just-written JIT code
/// observable to instruction fetch (syncCodeCaches), then make the page
/// executable (enable_ex). Returns enable_ex's rc (0 = success).
unsigned sealAndSyncCache(uintptr_t Va, size_t Size) {
  syncCodeCaches(Va, Size);
  return ejit_sre_enable_ex(1, static_cast<unsigned long long>(Va));
}
} // namespace

std::unique_ptr<llvm::ejit::EJitCodePoolManager>
llvm::ejit::makeSreCodePoolManager(EJitCodePoolPlacement Placement) {
  EJitCodePoolManager::Options Opts;
  Opts.kind = Placement == EJitCodePoolPlacement::NearFixed
                  ? EJitCodePoolKind::Near
                  : EJitCodePoolKind::Far;
  Opts.poolSize = static_cast<size_t>(kSrePoolSize);
  Opts.poolAlign = k2MiB; // large-page / split granularity
  Opts.minCodeAlign = 64;
#ifdef EJIT_CODE_POOL_BATCHED_PUBLISH
  if (Placement == EJitCodePoolPlacement::NearFixed) {
    Opts.minCodeAlign = 16;
    Opts.batchedPageSeal = true;
  }
#endif
  EJIT_DIAG_VERBOSE(
      "makeSreCodePoolManager: kind=%s poolSize=%llu poolAlign=%zu batched=%u",
      Placement == EJitCodePoolPlacement::NearFixed ? "near" : "far",
      kSrePoolSize, k2MiB, static_cast<unsigned>(Opts.batchedPageSeal));
  Opts.sealPageSize = k4KiB;

#ifdef EJIT_FIXED_CODE_POOL
  // The linker script reserves [.text.ejit] = [__ejit_code_start, __ejit_code_end)
  // with only page (4KiB) alignment. Align the start UP to the 2MiB large-page
  // granularity here: split_2m_to_4k / enable_ex require 2MiB-aligned bases, so
  // the runtime (not the linker script) owns the 2MiB alignment. The bytes
  // [__ejit_code_start, AlignedBase) are wasted alignment slack (at most ~2MiB),
  // so size the region with that headroom in mind (16M -> ~14M usable). Engage
  // fixed mode only if the aligned region can hold at least one pool; otherwise
  // fall back to SRE_MemDbgAlloc (a too-small fixed region would exhaust on
  // every compile). A fixed region gives a stable JIT address range and, when
  // placed within +-128MiB of .text, lets codegen use direct bl/adrp.
  uintptr_t FBase = reinterpret_cast<uintptr_t>(__ejit_code_start);
  uintptr_t FEnd = reinterpret_cast<uintptr_t>(__ejit_code_end);
  uintptr_t AlignedBase = (FBase + (static_cast<uintptr_t>(k2MiB) - 1)) &
                          ~(static_cast<uintptr_t>(k2MiB) - 1);
#ifdef EJIT_FIXED_CODE_POOL_FOR_T1
  // Split the region so Tier-1 (far) can also run without SRE_MemDbgAlloc:
  // near takes the front slice, far the back slice. Both managers derive the
  // same disjoint slices from the same symbols — no shared state.
  EJitFixedRegionSplit RegionSplit = splitEjitFixedRegion(
      AlignedBase, FEnd, static_cast<size_t>(kSrePoolSize), k2MiB);
  const bool FarHasFixedSlice =
      RegionSplit.Result == EJitFixedSplitResult::Engaged;
#endif
  if (Placement == EJitCodePoolPlacement::NearFixed) {
#ifdef EJIT_FIXED_CODE_POOL_FOR_T1
    if (FarHasFixedSlice) {
      // The tail is pinned to Tier-1: near must take only the front slice
      // (the whole region would overlap far pools).
      Opts.fixedBase = RegionSplit.NearBase;
      Opts.fixedSize = RegionSplit.NearSize;
      EJIT_DIAG(
          "makeSreCodePoolManager: FIXED near slice [0x%llx,0x%llx) "
          "usable=%llu (~%llu pools of %lluB)",
          static_cast<unsigned long long>(RegionSplit.NearBase),
          static_cast<unsigned long long>(RegionSplit.NearBase +
                                          RegionSplit.NearSize),
          static_cast<unsigned long long>(RegionSplit.NearSize),
          static_cast<unsigned long long>(RegionSplit.NearSize / kSrePoolSize),
          static_cast<unsigned long long>(kSrePoolSize));
    } else
#endif
    if (FEnd > AlignedBase && (FEnd - AlignedBase) >= kSrePoolSize) {
      Opts.fixedBase = AlignedBase;
      Opts.fixedSize = FEnd - AlignedBase;
      EJIT_DIAG(
          "makeSreCodePoolManager: FIXED region sym=[0x%llx,0x%llx) "
          "alignedBase=0x%llx usable=%llu (~%llu pools of %lluB)",
          static_cast<unsigned long long>(FBase),
          static_cast<unsigned long long>(FEnd),
          static_cast<unsigned long long>(AlignedBase),
          static_cast<unsigned long long>(FEnd - AlignedBase),
          static_cast<unsigned long long>((FEnd - AlignedBase) / kSrePoolSize),
          static_cast<unsigned long long>(kSrePoolSize));
    } else {
      EJIT_DIAG(
          "makeSreCodePoolManager: fixed region absent or too small after "
          "2MiB alignment (sym=[0x%llx,0x%llx) alignedBase=0x%llx "
          "usable=%llu < poolSize=%llu), falling back to SRE_MemDbgAlloc "
          "ptNo=%u",
          static_cast<unsigned long long>(FBase),
          static_cast<unsigned long long>(FEnd),
          static_cast<unsigned long long>(AlignedBase),
          static_cast<unsigned long long>(
              FEnd > AlignedBase ? FEnd - AlignedBase : 0),
          static_cast<unsigned long long>(kSrePoolSize),
          static_cast<unsigned>(kSrePtNo));
    }
  }
#ifdef EJIT_FIXED_CODE_POOL_FOR_T1
  else if (FarHasFixedSlice) {
    // Tier-1 keeps far-pool semantics: non-batched seal (immediate enable_ex
    // at finalize, immediate publish) and kind=Far stats. Pools carve from
    // the region tail toward the front, mirroring the near front carve, so
    // the two tiers grow toward each other and stop at the shared boundary.
    // Exhaustion is the existing clean Error — the affected function stays
    // AOT.
    Opts.fixedBase = RegionSplit.FarBase;
    Opts.fixedSize = RegionSplit.FarSize;
    Opts.fixedTailCarve = true;
    EJIT_DIAG(
        "makeSreCodePoolManager: FIXED far (Tier-1) slice [0x%llx,0x%llx) "
        "usable=%llu (~%llu pools of %lluB); Tier-1 no longer uses "
        "SRE_MemDbgAlloc",
        static_cast<unsigned long long>(RegionSplit.FarBase),
        static_cast<unsigned long long>(RegionSplit.FarBase + RegionSplit.FarSize),
        static_cast<unsigned long long>(RegionSplit.FarSize),
        static_cast<unsigned long long>(RegionSplit.FarSize / kSrePoolSize),
        static_cast<unsigned long long>(kSrePoolSize));
  } else {
    EJIT_DIAG(
        "makeSreCodePoolManager: far fixed slice absent or too small "
        "(region sym=[0x%llx,0x%llx) alignedBase=0x%llx usable=%llu); Tier-1 "
        "far pool stays SRE_MemDbgAlloc ptNo=%u",
        static_cast<unsigned long long>(FBase),
        static_cast<unsigned long long>(FEnd),
        static_cast<unsigned long long>(AlignedBase),
        static_cast<unsigned long long>(
            FEnd > AlignedBase ? FEnd - AlignedBase : 0),
        static_cast<unsigned>(kSrePtNo));
  }
#endif
#endif

#ifdef EJIT_FIXED_CODE_POOL
  // Code-segment placement: the fixed region is RX by default, so each slab
  // must be enable_rw'd (RX -> RW) before writing. needsEnableRw makes
  // EJitCodePoolMemoryManager::allocate call enableRwRange before memset. Only
  // meaningful when the fixed region is actually engaged (fixedSize > 0).
  if (Opts.fixedSize > 0) {
    Opts.needsEnableRw = true;
    EJIT_DIAG(
        "makeSreCodePoolManager: code-segment placement -> needsEnableRw=1");
  }
#endif

  auto RawAlloc = [](size_t Bytes) -> void * {
    return SRE_MemDbgAlloc(kSreMid, kSrePtNo, static_cast<unsigned long>(Bytes),
                           __func__, __LINE__);
  };

  auto Seal = [](void *Va) -> unsigned {
#ifdef EJIT_SRE_ENABLE_EX
    return sealAndSyncCache(reinterpret_cast<uintptr_t>(Va), k4KiB);
#else
    // Code-pool routing without permission flips (bring-up / measurement).
    (void)Va;
    return 0;
#endif
  };

  auto Split = [](void *Base, size_t Size) -> unsigned {
    return ejit_sre_split_2m_to_4k(reinterpret_cast<unsigned long long>(Base),
                                   static_cast<unsigned long long>(Size));
  };

  auto EnableRw = [](void *Va) -> unsigned {
#ifdef EJIT_FIXED_CODE_POOL
    // Make one 4KiB page writable (RX -> RW) so JITLink can write code into the
    // code-segment fixed region. enable_rw must set write permission (AP bit)
    // AND clear execute permission (UXN/PXN) + TLB flush, so the page is
    // RW-but-not-X (true W^X) during the write window - flipping only the AP
    // bit would leave it RWX. No I-cache sync is needed here: we are about to
    // WRITE, not execute (enable_ex / sealAndSyncCache syncs caches later, at
    // RW -> RX). Per-core: only the compiling core calls this; peer cores only
    // enable_ex to execute.
    return ejit_sre_enable_rw(
        /*level=*/1u,
        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(Va)));
#else
    (void)Va;
    return 0;
#endif
  };

  return std::make_unique<EJitCodePoolManager>(Opts, RawAlloc, Seal, Split,
                                               EnableRw);
}

bool llvm::ejit::ejitSreSplitPoolForCurrentCore(uintptr_t PoolBase,
                                                uint64_t PoolSize) {
#ifdef EJIT_SRE_ENABLE_EX
  if (PoolBase == 0 || PoolSize == 0) {
    EJIT_DIAG("splitPoolForCurrentCore reject: poolBase=0x%llx size=%llu",
              static_cast<unsigned long long>(PoolBase),
              static_cast<unsigned long long>(PoolSize));
    return false;
  }
  // Per-core: this splits the 2MiB large page into 4K mappings in the calling
  // core's stage-1 translation only. enable_ex per page follows.
  unsigned Rc =
      ejit_sre_split_2m_to_4k(static_cast<unsigned long long>(PoolBase),
                              static_cast<unsigned long long>(PoolSize));
  if (Rc != 0) {
    EJIT_DIAG("splitPoolForCurrentCore FAIL: split_2m_to_4k poolBase=0x%llx "
              "size=%llu rc=%u",
              static_cast<unsigned long long>(PoolBase),
              static_cast<unsigned long long>(PoolSize), Rc);
    return false;
  }
  return true;
#else
  EJIT_DIAG("splitPoolForCurrentCore unsupported config: poolBase=0x%llx",
            static_cast<unsigned long long>(PoolBase));
  (void)PoolBase;
  (void)PoolSize;
  return false;
#endif
}

bool llvm::ejit::ejitSreSealPageForCurrentCore(uintptr_t PageVA) {
#ifdef EJIT_SRE_ENABLE_EX
  if (PageVA == 0) {
    EJIT_DIAG("sealPageForCurrentCore reject: null PageVA");
    return false;
  }
  // Per-core: flips the 4KiB page containing PageVA to RX in the calling core's
  // translation context AND syncs its I-cache for that page. enable_ex does NOT
  // do the cache sync, so it is done here (see sealAndSyncCache). Every core
  // that executes shared JIT code seals its own translation context here before
  // first execution.
  unsigned Rc = sealAndSyncCache(PageVA, k4KiB);
  if (Rc != 0) {
    EJIT_DIAG("sealPageForCurrentCore FAIL: enable_ex pageVA=0x%llx rc=%u",
              static_cast<unsigned long long>(PageVA), Rc);
    return false;
  }
  return true;
#else
  EJIT_DIAG("sealPageForCurrentCore unsupported config: pageVA=0x%llx",
            static_cast<unsigned long long>(PageVA));
  (void)PageVA;
  return false;
#endif
}

bool llvm::ejit::ejitSreEnableRwPageForCurrentCore(uintptr_t PageVA) {
#ifdef EJIT_FIXED_CODE_POOL
  if (PageVA == 0) {
    EJIT_DIAG("enableRwPageForCurrentCore reject: null PageVA");
    return false;
  }
  // Per-core: flip the 4KiB page containing PageVA to RW (writable, NOT
  // executable) in the CALLING core's stage-1 translation. This is used for a
  // JIT function's runtime-writable data pages (e.g. Tier-1 __profc_ counters):
  // the fixed .text.ejit code segment is RX on every core at load, and only the
  // owner previously made these pages writable, so a non-owner core must
  // enable_rw them here before executing code that writes them. No I-cache sync
  // is needed (this enables a data write, not code execution). The caller only
  // passes pages that are page-disjoint from executable code, so this never
  // makes a code page writable (no RWX). enable_rw must also clear execute
  // permission (UXN/PXN) so the page is RW-but-not-X (W^X) — see the enable_rw
  // contract note above.
  unsigned Rc = ejit_sre_enable_rw(
      /*level=*/1u, static_cast<unsigned long long>(PageVA));
  if (Rc != 0) {
    EJIT_DIAG("enableRwPageForCurrentCore FAIL: enable_rw pageVA=0x%llx rc=%u",
              static_cast<unsigned long long>(PageVA), Rc);
    return false;
  }
  return true;
#else
  EJIT_DIAG("enableRwPageForCurrentCore unsupported config: pageVA=0x%llx",
            static_cast<unsigned long long>(PageVA));
  (void)PageVA;
  return false;
#endif
}

#endif // EJIT_SRE_CODE_POOL
