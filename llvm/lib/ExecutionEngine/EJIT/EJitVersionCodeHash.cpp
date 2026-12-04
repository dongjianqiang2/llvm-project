// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "llvm/ExecutionEngine/EJIT/EJitVersionCodeHash.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ExecutionEngine/EJIT/EJitAtomic.h"
#include "llvm/ExecutionEngine/JITLink/aarch64.h"
#include "llvm/ExecutionEngine/JITLink/x86_64.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/SHA256.h"
#include <mutex>

using namespace llvm;
using namespace llvm::jitlink;
using namespace llvm::ejit;

namespace {
using Status = VersionHashStatus;
constexpr unsigned MaxNodes = 65536, MaxEdges = 8192, MaxName = 512;
constexpr uint64_t MaxEntry = 1 << 20, MaxExec = 16 << 20;

bool executable(const Section &S) {
  return (S.getMemProt() & orc::MemProt::Exec) != orc::MemProt::None;
}

void word(SHA256 &H, uint64_t N) {
  uint8_t Bytes[8];
  support::endian::write64le(Bytes, N);
  H.update(Bytes);
}

void field(SHA256 &H, StringRef S) {
  word(H, S.size());
  H.update(S);
}

// Mask only the bits written by the corresponding JITLink fixup.
// Unhandled fixups have no normalized digest.
struct Fixup {
  unsigned Width = 0;
  uint32_t ImmMask = 0;
};
Fixup fixup(Triple::ArchType Arch, Edge::Kind K) {
  if (Arch == Triple::x86_64) {
    switch (K) {
    case x86_64::Pointer64:
    case x86_64::Delta64:
      return {8, 0};
    case x86_64::Pointer32:
    case x86_64::Pointer32Signed:
    case x86_64::BranchPCRel32:
    case x86_64::BranchPCRel32ToPtrJumpStub:
    case x86_64::BranchPCRel32ToPtrJumpStubBypassable:
    case x86_64::PCRel32:
    case x86_64::Delta32:
      return {4, 0};
    default:
      return {};
    }
  }
  switch (K) {
  case aarch64::Pointer64:
  case aarch64::Delta64:
    return {8, 0};
  case aarch64::Pointer32:
  case aarch64::Delta32:
    return {4, 0};
  case aarch64::Branch26PCRel:
    return {4, 0x03ffffff};
  case aarch64::TestAndBranch14PCRel:
    return {4, 0x0007ffe0};
  case aarch64::CondBranch19PCRel:
    return {4, 0x00ffffe0};
  case aarch64::Page21:
    return {4, 0x60ffffe0};
  case aarch64::PageOffset12:
    return {4, 0x003ffc00};
  default:
    return {};
  }
}

// This is diagnostic evidence, never a version-sharing/equivalence proof.
// Read only finalized LinkGraph content, never memory at a symbol's address.
class Normalizer {
  Triple::ArchType Arch;
  const Symbol &Root;
  VersionCodeHash &Result;
  unsigned EdgesLeft = MaxEdges, BlocksLeft = 256;
  uint64_t BytesLeft = MaxEntry;
  static constexpr unsigned MaxDepth = 32;
  SmallPtrSet<const Block *, 32> Active;
  DenseMap<const Block *, std::array<uint8_t, 32>> Digests;

  // Whitelist the immutable pointer cells and instruction templates emitted
  // by JITLink's createAnonymousPointer/PointerJumpStub helpers. Section names
  // alone never authorize arbitrary code or writable initial contents.
  Status shape(const Block &B, StringRef Content, ArrayRef<const Edge *> Edges,
               StringRef &Kind) {
    const auto &Sec = B.getSection();
    const auto Prot = Sec.getMemProt();
    if ((Prot & orc::MemProt::Write) != orc::MemProt::None ||
        (Prot & orc::MemProt::Read) == orc::MemProt::None)
      return Status::UnsupportedTarget;
    if (Sec.getName() == "$__GOT") {
      Edge::Kind Pointer = Arch == Triple::x86_64
                               ? Edge::Kind(x86_64::Pointer64)
                               : Edge::Kind(aarch64::Pointer64);
      if (Content.size() != 8 || Edges.size() != 1 ||
          Edges[0]->getOffset() != 0 || Edges[0]->getKind() != Pointer)
        return Status::UnsupportedTarget;
      Kind = "got-cell";
      return Status::Ok;
    }
    if (!executable(Sec)) {
      Kind = "readonly-block";
      return Status::Ok;
    }
    if (Sec.getName() != "$__STUBS")
      return Status::UnsupportedTarget;
    if (Arch == Triple::x86_64) {
      if (Content.size() != 6 || uint8_t(Content[0]) != 0xff ||
          uint8_t(Content[1]) != 0x25 || Edges.size() != 1 ||
          Edges[0]->getKind() != x86_64::BranchPCRel32 ||
          Edges[0]->getOffset() != 2 || Edges[0]->getAddend() != 0)
        return Status::UnsupportedTarget;
    } else {
      if (Content.size() != 12 || Edges.size() != 2 ||
          Edges[0]->getKind() != aarch64::Page21 ||
          Edges[0]->getOffset() != 0 || Edges[0]->getAddend() != 0 ||
          Edges[1]->getKind() != aarch64::PageOffset12 ||
          Edges[1]->getOffset() != 4 || Edges[1]->getAddend() != 0 ||
          &Edges[0]->getTarget() != &Edges[1]->getTarget() ||
          (support::endian::read32le(Content.data()) & ~0x60ffffe0u) !=
              0x90000010u ||
          (support::endian::read32le(Content.data() + 4) & ~0x003ffc00u) !=
              0xf9400210u ||
          support::endian::read32le(Content.data() + 8) != 0xd61f0200u)
        return Status::UnsupportedTarget;
    }
    Kind = "pointer-jump-stub";
    return Status::Ok;
  }

  static bool targetInRange(uint64_t Base, uint64_t Size, uint64_t Offset,
                            int64_t Addend) {
    if (!Size || Offset >= Size || Size - 1 > UINT64_MAX - Base)
      return false;
    if (Addend >= 0)
      return uint64_t(Addend) < Size - Offset;
    // Do not negate INT64_MIN in signed arithmetic.
    const uint64_t Magnitude = uint64_t(-(Addend + 1)) + 1;
    return Magnitude <= Offset;
  }

  Status targetEvidence(SHA256 &H, const Symbol &S, int64_t Addend,
                        unsigned Depth) {
    if (S.isDefined() && (S.getOffset() > S.getBlock().getSize() ||
                          S.getSize() > S.getBlock().getSize() - S.getOffset()))
      return Status::UnsupportedTarget;
    if (S.isDefined() && &S.getBlock() == &Root.getBlock() &&
        S.getOffset() >= Root.getOffset() &&
        S.getOffset() - Root.getOffset() < Root.getSize()) {
      if (S.getSize() > Root.getSize() - (S.getOffset() - Root.getOffset()) ||
          Root.getOffset() >
              UINT64_MAX - Root.getBlock().getAddress().getValue() ||
          !targetInRange(Root.getAddress().getValue(), Root.getSize(),
                         S.getOffset() - Root.getOffset(), Addend))
        return Status::UnsupportedTarget;
      if (Depth)
        return Status::UnsupportedTarget; // Dependency cycle back to entry.
      field(H, "internal-entry-offset");
      word(H, S.getOffset() - Root.getOffset());
      return Status::Ok;
    }
    if (Depth && S.isDefined() && Active.count(&S.getBlock()))
      return Status::UnsupportedTarget;
    // Preserve binding identity, including rebinding the same name. Do not
    // inspect arbitrary defined named objects as if they were immutable.
    if (S.hasName()) {
      if ((*S.getName()).size() > MaxName)
        return Status::Budget;
      field(H, S.isDefined()    ? "defined"
               : S.isAbsolute() ? "absolute"
                                : "external");
      field(H, *S.getName());
      word(H, S.getAddress().getValue());
      return Status::Ok;
    }
    if (!S.isDefined())
      return Status::UnsupportedTarget;
    const Block &B = S.getBlock();
    if (B.isZeroFill() || !B.getSize() || S.getOffset() >= B.getSize() ||
        S.getSize() > B.getSize() - S.getOffset() ||
        !targetInRange(B.getAddress().getValue(), B.getSize(), S.getOffset(),
                       Addend))
      return Status::UnsupportedTarget;
    if ((executable(B.getSection()) || B.getSection().getName() == "$__GOT") &&
        (S.getOffset() != 0 || S.getSize() != B.getSize()))
      return Status::UnsupportedTarget;
    if (Active.count(&B))
      return Status::UnsupportedTarget;
    if (Depth == MaxDepth)
      return Status::Budget;
    auto I = Digests.find(&B);
    if (I == Digests.end()) {
      if (!BlocksLeft)
        return Status::Budget;
      --BlocksLeft;
      Active.insert(&B);
      SHA256 Dependency;
      field(Dependency, "EJIT-readonly-dependency-v1");
      auto S = slice(Dependency, B, 0, B.getSize(), Depth + 1);
      Active.erase(&B);
      if (S != Status::Ok)
        return S;
      I = Digests.try_emplace(&B, Dependency.final()).first;
    }
    // Whole-block evidence also covers zero-sized literal labels, without
    // guessing their end from a neighboring symbol. Include the exact slice.
    field(H, "anonymous-block");
    word(H, S.getOffset());
    word(H, S.getSize());
    word(H, S.isCallable());
    H.update(I->second);
    return Status::Ok;
  }

  Status slice(SHA256 &H, const Block &B, uint64_t Start, uint64_t Size,
               unsigned Depth) {
    if (B.edges_size() > EdgesLeft || Size > BytesLeft)
      return Status::Budget;
    EdgesLeft -= B.edges_size();
    BytesLeft -= Size;
    const uint64_t End = Start + Size;
    SmallVector<const Edge *, 16> Edges;
    for (const Edge &E : B.edges()) {
      if (!E.isRelocation())
        continue;
      if (E.getOffset() >= End) {
        if (Depth)
          return Status::InvalidFixup;
        continue;
      }
      Fixup F = fixup(Arch, E.getKind());
      if (E.getOffset() < Start && F.Width && F.Width <= Start - E.getOffset())
        continue;
      Edges.push_back(&E);
    }
    llvm::sort(Edges, [](auto *A, auto *B) {
      return A->getOffset() < B->getOffset();
    });
    // Validate before any dependency content access or template recognition.
    uint64_t Cursor = 0;
    if (!Depth)
      Result.EntryRelocations = Edges.size();
    for (const Edge *E : Edges) {
      if (!Depth) {
        Result.EdgeKind = E->getKind();
        Result.EdgeOffset = int64_t(E->getOffset()) - int64_t(Start);
      }
      auto F = fixup(Arch, E->getKind());
      if (!F.Width)
        return Status::UnsupportedEdge;
      if (E->getOffset() < Start + Cursor || F.Width > End - E->getOffset())
        return Status::InvalidFixup;
      Cursor = E->getOffset() - Start + F.Width;
    }
    StringRef Content(B.getContent().data() + Start, Size);
    if (Depth) {
      StringRef Kind;
      auto S = shape(B, Content, Edges, Kind);
      if (S != Status::Ok)
        return S;
      field(H, Kind);
      word(H, static_cast<unsigned>(B.getSection().getMemProt()));
    }
    field(H, Triple::getArchTypeName(Arch));
    word(H, Size);
    word(H, Edges.size());
    Cursor = 0;
    for (const Edge *E : Edges) {
      const uint64_t Rel = E->getOffset() - Start;
      if (!Depth) {
        // On a dependency failure report the owning entry relocation, keeping
        // the public EdgeOffset contract (entry-relative) unchanged.
        Result.EdgeKind = E->getKind();
        Result.EdgeOffset = Rel;
      }
      field(H, Content.slice(Cursor, Rel));
      word(H, Rel);
      word(H, E->getKind());
      word(H, E->getAddend());
      auto S = targetEvidence(H, E->getTarget(), E->getAddend(), Depth);
      if (S != Status::Ok)
        return S;
      auto F = fixup(Arch, E->getKind());
      if (F.ImmMask) {
        // A64 instruction fetch is little endian on both LE and BE targets.
        uint32_t Insn = support::endian::read32le(Content.data() + Rel);
        word(H, Insn & ~F.ImmMask);
      }
      Cursor = Rel + F.Width;
    }
    field(H, Content.drop_front(Cursor));
    return Status::Ok;
  }

public:
  Normalizer(Triple::ArchType Arch, const Symbol &Root, VersionCodeHash &Result)
      : Arch(Arch), Root(Root), Result(Result) {}

  Status run() {
    if (Arch != Triple::aarch64 && Arch != Triple::aarch64_be &&
        Arch != Triple::x86_64)
      return Status::UnsupportedArch;
    SHA256 H;
    field(H, "EJIT-entry-fixups-v2");
    Active.insert(&Root.getBlock());
    auto S = slice(H, Root.getBlock(), Root.getOffset(), Root.getSize(), 0);
    if (S == Status::Ok) {
      Result.Normalized = H.final();
      Result.EdgeKind = 0;
      Result.EdgeOffset = 0;
    }
    return S;
  }
};

VersionCodeHash unavailable(Status S) {
  VersionCodeHash R;
  R.RawStatus = R.ExecStatus = R.NormalizedStatus = S;
  return R;
}

// Matches the SRE dump-store lock. Unlike a static store the plugin lives on
// the heap, so its atomic lock word must be initialized explicitly.
class TicketMutex {
  EJitAtomicU32 Held{0u};

public:
  void lock() {
    uint32_t Expected = 0;
    while (!Held.compareExchange(Expected, 1u))
      Expected = 0;
  }
  void unlock() { Held.storeRelease(0u); }
};

class HashPlugin final : public orc::LinkGraphLinkingLayer::Plugin {
  using MR = orc::MaterializationResponsibility;
  std::function<std::optional<VersionCodeHashRequest>(StringRef)> Resolve;
  std::function<void(uint64_t, VersionCodeHash)> Sink;
  TicketMutex Mutex;
  DenseMap<MR *, uint64_t> Pending;

public:
  HashPlugin(decltype(Resolve) Resolve, decltype(Sink) Sink)
      : Resolve(std::move(Resolve)), Sink(std::move(Sink)) {}

  void modifyPassConfig(MR &Resp, LinkGraph &,
                        PassConfiguration &Cfg) override {
    auto Req = Resolve(Resp.getTargetJITDylib().getName());
    if (!Req)
      return;
    bool Inserted = false;
    {
      std::lock_guard<TicketMutex> Lock(Mutex);
      if (Pending.size() < 16384 && Req->Root.size() <= MaxName)
        Inserted = Pending.try_emplace(&Resp, Req->Sequence).second;
    }
    if (!Inserted) {
      Sink(Req->Sequence, unavailable(Status::Budget));
      return;
    }
    Cfg.PostFixupPasses.push_back(
        [Ticket = std::move(*Req), Deliver = Sink](LinkGraph &G) {
          Deliver(Ticket.Sequence, computeVersionCodeHash(G, Ticket.Root));
          return Error::success();
        });
  }

  Error notifyEmitted(MR &Resp) override {
    std::lock_guard<TicketMutex> Lock(Mutex);
    Pending.erase(&Resp);
    return Error::success();
  }

  Error notifyFailed(MR &Resp) override {
    uint64_t Seq;
    {
      std::lock_guard<TicketMutex> Lock(Mutex);
      auto I = Pending.find(&Resp);
      if (I == Pending.end())
        return Error::success();
      Seq = I->second;
      Pending.erase(I);
    }
    auto R = unavailable(Status::LinkFailed);
    R.Stage = VersionCodeHashStage::LinkFailed;
    Sink(Seq, R);
    return Error::success();
  }

  Error notifyRemovingResources(orc::JITDylib &, orc::ResourceKey) override {
    return Error::success();
  }
  void notifyTransferringResources(orc::JITDylib &, orc::ResourceKey,
                                   orc::ResourceKey) override {}
};
} // namespace

VersionCodeHash llvm::ejit::computeVersionCodeHash(LinkGraph &G,
                                                   StringRef Name) {
  VersionCodeHash R;
  auto Limited = [] {
    auto R = unavailable(Status::Budget);
    R.Stage = VersionCodeHashStage::LinkedImage;
    return R;
  };
  R.Stage = VersionCodeHashStage::LinkedImage;
  if (Name.size() > MaxName)
    return Limited();
  SmallVector<const Block *, 16> Exec;
  const Symbol *Root = nullptr;
  bool Ambiguous = false;
  unsigned Nodes = 0;
  for (auto &Sec : G.sections()) {
    if (++Nodes > MaxNodes)
      return Limited();
    auto N = Sec.getName();
    const bool Stub = N == "$__STUBS" || N == ".plt" || N == "__TEXT,__stubs";
    const bool GOT = N == "$__GOT" || N == ".got" || N == ".got.plt" ||
                     N == "__DATA_CONST,__got" || N == "__DATA,__got";
    for (const Block *B : Sec.blocks()) {
      if (++Nodes > MaxNodes)
        return Limited();
      uint64_t Len = B->getSize();
      if (Stub) {
        ++R.StubBlocks;
        if (Len > UINT64_MAX - R.StubBytes)
          return Limited();
        R.StubBytes += Len;
      }
      if (GOT) {
        ++R.GOTBlocks;
        if (Len > UINT64_MAX - R.GOTBytes)
          return Limited();
        R.GOTBytes += Len;
      }
      if (executable(Sec) && Len) {
        if (Len > UINT64_MAX - R.ExecBytes)
          return Limited();
        R.ExecBytes += Len;
        Exec.push_back(B);
      }
    }
    for (const Symbol *S : Sec.symbols()) {
      if (++Nodes > MaxNodes)
        return Limited();
      if (S->hasName() && *S->getName() == Name) {
        Ambiguous |= Root != nullptr;
        Root = S;
      }
    }
  }
  R.ExecStatus = R.ExecBytes > MaxExec ? Status::Budget
                 : Exec.empty()        ? Status::InvalidEntry
                                       : Status::Ok;
  if (R.ExecStatus == Status::Ok) {
    llvm::sort(Exec, [](auto *A, auto *B) {
      return A->getAddress() < B->getAddress();
    });
    SHA256 H;
    uint64_t PrevEnd = 0;
    for (auto *B : Exec) {
      uint64_t VA = B->getAddress().getValue();
      if (B->isZeroFill() || VA < PrevEnd || B->getSize() > UINT64_MAX - VA) {
        R.ExecStatus = Status::InvalidEntry;
        break;
      }
      PrevEnd = VA + B->getSize();
      H.update(StringRef(B->getContent().data(), B->getSize()));
    }
    if (R.ExecStatus == Status::Ok)
      R.ExecRaw = H.final();
  }
  if (Ambiguous)
    R.RawStatus = Status::AmbiguousRoot;
  else if (!Root)
    R.RawStatus = Status::MissingRoot;
  else if (!Root->isCallable() || !executable(Root->getBlock().getSection()) ||
           Root->getBlock().isZeroFill() || !Root->getSize() ||
           Root->getOffset() > Root->getBlock().getSize() ||
           Root->getSize() > Root->getBlock().getSize() - Root->getOffset())
    R.RawStatus = Status::InvalidEntry;
  else {
    R.EntryAddress = Root->getAddress().getValue();
    R.EntryBytes = Root->getSize();
    R.RawStatus = R.EntryBytes > MaxEntry ? Status::Budget : Status::Ok;
  }
  R.NormalizedStatus = R.RawStatus;
  if (R.RawStatus == Status::Ok) {
    auto Bytes =
        Root->getBlock().getContent().slice(Root->getOffset(), Root->getSize());
    R.Raw = SHA256::hash(
        {reinterpret_cast<const uint8_t *>(Bytes.data()), Bytes.size()});
    R.NormalizedStatus =
        Normalizer(G.getTargetTriple().getArch(), *Root, R).run();
  }
  return R;
}

std::shared_ptr<orc::LinkGraphLinkingLayer::Plugin>
llvm::ejit::createVersionCodeHashPlugin(
    std::function<std::optional<VersionCodeHashRequest>(StringRef)> Resolve,
    std::function<void(uint64_t, VersionCodeHash)> Sink) {
  return std::make_shared<HashPlugin>(std::move(Resolve), std::move(Sink));
}

const char *llvm::ejit::versionHashStatusName(VersionHashStatus S) {
  switch (S) {
  case Status::NotCaptured:
    return "not-captured";
  case Status::Ok:
    return "ok";
  case Status::MissingRoot:
    return "missing-root";
  case Status::AmbiguousRoot:
    return "ambiguous-root";
  case Status::InvalidEntry:
    return "invalid-range";
  case Status::Budget:
    return "budget";
  case Status::UnsupportedArch:
    return "unsupported-arch";
  case Status::UnsupportedEdge:
    return "unsupported-edge";
  case Status::UnsupportedTarget:
    return "unsupported-target";
  case Status::InvalidFixup:
    return "invalid-fixup";
  case Status::LinkFailed:
    return "link-failed";
  }
  return "unknown";
}
