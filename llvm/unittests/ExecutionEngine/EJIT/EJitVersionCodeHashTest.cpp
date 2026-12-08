//===-- EJitVersionCodeHashTest.cpp - Linked-code hash tests --------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "llvm/ExecutionEngine/EJIT/EJitVersionCodeHash.h"
#include "llvm/ExecutionEngine/JITLink/aarch64.h"
#include "llvm/ExecutionEngine/JITLink/x86_64.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/SHA256.h"
#include "gtest/gtest.h"
#include <string>

using namespace llvm;
using namespace llvm::jitlink;
using namespace llvm::ejit;

namespace {
using S = VersionHashStatus;
struct Graph {
  LinkGraph G;
  Section &Text;
  Graph(const char *TT = "x86_64-linux-gnu")
      : G("hash-test", std::make_shared<orc::SymbolStringPool>(), Triple(TT),
          SubtargetFeatures(), getGenericEdgeKindName),
        Text(G.createSection(".text",
                             orc::MemProt::Read | orc::MemProt::Exec)) {}

  Block &bytes(Section &Sec, uint64_t VA, StringRef Data) {
    auto &B = G.createMutableContentBlock(Sec, Data.size(),
                                          orc::ExecutorAddr(VA), 1, 0);
    llvm::copy(Data, B.getAlreadyMutableContent().begin());
    return B;
  }
  void root(Block &B, unsigned Start = 0, unsigned Len = 0) {
    G.addDefinedSymbol(B, Start, "entry", Len ? Len : B.getSize(),
                       Linkage::Strong, Scope::Default, true, true);
  }
  Symbol &target(StringRef Name, uint64_t VA) {
    return G.addAbsoluteSymbol(Name, orc::ExecutorAddr(VA), 0, Linkage::Strong,
                               Scope::Default, true);
  }
  bool a64() const { return G.getTargetTriple().getArch() != Triple::x86_64; }
  Edge::Kind pointerKind() const {
    return a64() ? Edge::Kind(aarch64::Pointer64)
                 : Edge::Kind(x86_64::Pointer64);
  }
  Symbol &pointer(Section &Sec, uint64_t VA, Symbol &Target) {
    auto &B = bytes(Sec, VA, std::string(8, '\0'));
    B.addEdge(pointerKind(), 0, Target, 0);
    return G.addAnonymousSymbol(B, 0, 8, false, true);
  }
  Block &entryReference(Symbol &Target, uint64_t VA = 0x1000) {
    auto &B = bytes(Text, VA, std::string(8, '\0'));
    root(B);
    B.addEdge(pointerKind(), 0, Target, 0);
    return B;
  }
  bool finalize() {
    for (auto &Sec : G.sections())
      for (auto *B : Sec.blocks()) {
        if (B->isZeroFill())
          continue;
        B->getMutableContent(G);
        for (auto &E : B->edges()) {
          if (!E.isRelocation())
            continue;
          auto Err = a64() ? aarch64::applyFixup(G, *B, E, nullptr)
                           : x86_64::applyFixup(G, *B, E, nullptr);
          if (Err) {
            ADD_FAILURE() << toString(std::move(Err));
            return false;
          }
        }
      }
    return true;
  }
  VersionCodeHash hash() { return computeVersionCodeHash(G, "entry"); }
};

auto digest(StringRef Bytes) {
  return SHA256::hash(
      {reinterpret_cast<const uint8_t *>(Bytes.data()), Bytes.size()});
}

TEST(EJitVersionCodeHash, EntryAndExecUseOnlyDefinedScopes) {
  Graph F;
  auto &Stub = F.G.createSection("$__STUBS", orc::MemProt::Exec);
  auto &Got = F.G.createSection("$__GOT", orc::MemProt::Read);
  auto &Data = F.G.createSection(".rodata", orc::MemProt::Read);
  F.bytes(Stub, 0x9000, "stub");
  F.bytes(Got, 0x5000, "pointer!");
  auto &D = F.bytes(Data, 0x2000, "rodata");
  auto &B = F.bytes(F.Text, 0x1000, "xentryy");
  F.root(B, 1, 5);
  auto R = F.hash();
  EXPECT_EQ(R.RawStatus, S::Ok);
  EXPECT_EQ(R.ExecStatus, S::Ok);
  EXPECT_EQ(R.Raw, digest("entry"));
  EXPECT_EQ(R.EntryAddress, 0x1001u);
  EXPECT_EQ(R.ExecRaw, digest("xentryystub"));
  EXPECT_EQ(R.EntryBytes, 5u);
  EXPECT_EQ(R.ExecBytes, 11u);
  EXPECT_EQ(R.GOTBlocks, 1u);
  EXPECT_EQ(R.GOTBytes, 8u);
  EXPECT_EQ(R.StubBlocks, 1u);
  EXPECT_EQ(R.StubBytes, 4u);
  D.getAlreadyMutableContent()[0] = 'X';
  EXPECT_EQ(F.hash().ExecRaw, R.ExecRaw);
}

VersionCodeHash call(uint64_t VA, StringRef Name, uint64_t Target,
                     char Opcode = char(0xe8)) {
  Graph F;
  char Bytes[5] = {Opcode};
  support::endian::write32le(Bytes + 1, uint32_t(Target - (VA + 5)));
  auto &B = F.bytes(F.Text, VA, StringRef(Bytes, 5));
  F.root(B);
  B.addEdge(x86_64::BranchPCRel32, 1, F.target(Name, Target), 0);
  auto R = F.hash();
  EXPECT_EQ(R.NormalizedStatus, S::Ok);
  EXPECT_EQ(R.Raw, digest(StringRef(Bytes, 5)));
  EXPECT_EQ(StringRef(B.getContent().data(), 5), StringRef(Bytes, 5));
  return R;
}

TEST(EJitVersionCodeHash, PlacementAndTargetEvidenceAreDistinct) {
  auto A = call(0x1000, "target", 0x4000);
  auto B = call(0x2000, "target", 0x4000);
  EXPECT_NE(A.Raw, B.Raw);
  EXPECT_EQ(A.Normalized, B.Normalized);
  auto C = call(0x1000, "other", 0x4000);
  EXPECT_EQ(C.Raw, A.Raw);
  EXPECT_NE(C.Normalized, A.Normalized);
  EXPECT_NE(A.Normalized, call(0x2000, "target", 0x5000).Normalized);
  EXPECT_NE(A.Normalized,
            call(0x1000, "target", 0x4000, char(0xe9)).Normalized);
}

TEST(EJitVersionCodeHash, A64InstructionsAreLittleEndianOnBothTargets) {
  for (auto TT : {"aarch64-linux-gnu", "aarch64_be-linux-gnu"}) {
    auto Branch = [&](uint64_t VA, uint32_t Opcode) {
      Graph F(TT);
      char Bytes[4];
      support::endian::write32le(Bytes, Opcode | ((0x4000 - VA) >> 2));
      auto &B = F.bytes(F.Text, VA, StringRef(Bytes, 4));
      F.root(B);
      B.addEdge(aarch64::Branch26PCRel, 0, F.target("target", 0x4000), 0);
      auto R = F.hash();
      EXPECT_EQ(R.NormalizedStatus, S::Ok);
      EXPECT_EQ(R.Raw, digest(StringRef(Bytes, 4)));
      return R;
    };
    auto BL = Branch(0x1000, 0x94000000);
    auto Relocated = Branch(0x2000, 0x94000000);
    EXPECT_NE(BL.Raw, Relocated.Raw);
    EXPECT_EQ(BL.Normalized, Relocated.Normalized);
    EXPECT_NE(BL.Normalized, Branch(0x1000, 0x14000000).Normalized);
  }
}

TEST(EJitVersionCodeHash, UnsupportedRelocationPreservesRawNotNormalized) {
  Graph F;
  auto &B = F.bytes(F.Text, 0x1000, "12345678");
  F.root(B);
  B.addEdge(x86_64::Size64, 0, F.target("target", 0x4000), 0);
  auto R = F.hash();
  EXPECT_EQ(R.RawStatus, S::Ok);
  EXPECT_EQ(R.ExecRaw, R.Raw);
  EXPECT_EQ(R.NormalizedStatus, S::UnsupportedEdge);
  EXPECT_EQ(R.EdgeKind, x86_64::Size64);
}

TEST(EJitVersionCodeHash, AnonymousOutOfEntryTargetIsNotGuessed) {
  Graph F;
  auto &B = F.bytes(F.Text, 0x1000, "12345678");
  auto &Other = F.bytes(F.Text, 0x2000, "other");
  auto &Target = F.G.addAnonymousSymbol(Other, 0, 5, true, true);
  F.root(B);
  B.addEdge(x86_64::BranchPCRel32, 1, Target, 0);
  EXPECT_EQ(F.hash().NormalizedStatus, S::UnsupportedTarget);
}

TEST(EJitVersionCodeHash, InvalidAndBoundedRangesNeverGuessEntryEnd) {
  Graph F;
  auto &B = F.bytes(F.Text, 0x1000, "12345678");
  EXPECT_EQ(F.hash().RawStatus, S::MissingRoot);
  F.root(B, 2, 4);
  auto &T = F.target("target", 0x4000);
  B.addEdge(x86_64::Delta32, 1, T, 0);
  EXPECT_EQ(F.hash().NormalizedStatus, S::InvalidFixup);
  for (unsigned I = 0; I < 8192; ++I)
    B.addEdge(Edge::KeepAlive, 0, T, 0);
  EXPECT_EQ(F.hash().RawStatus, S::Ok);
  EXPECT_EQ(F.hash().NormalizedStatus, S::Budget);
}

TEST(EJitVersionCodeHash, AnonymousReadonlyLiteralsIncludeContentAndSlice) {
  for (auto TT :
       {"x86_64-linux-gnu", "aarch64-linux-gnu", "aarch64_be-linux-gnu"}) {
    auto Literal = [&](uint64_t Shift, StringRef Data, unsigned Offset,
                       unsigned Size) {
      Graph F(TT);
      auto &RO = F.G.createSection(".rodata", orc::MemProt::Read);
      auto &D = F.bytes(RO, 0x4000 + Shift, Data);
      auto &Target = F.G.addAnonymousSymbol(D, Offset, Size, false, true);
      auto &B = F.entryReference(Target, 0x1000 + Shift);
      EXPECT_TRUE(F.finalize());
      std::string Before(B.getContent().begin(), B.getContent().end());
      auto R = F.hash();
      EXPECT_EQ(R.NormalizedStatus, S::Ok);
      EXPECT_EQ(R.Raw, digest(Before));
      EXPECT_EQ(StringRef(B.getContent().data(), B.getSize()), Before);
      EXPECT_EQ(R.EntryRelocations, 1u);
      return R;
    };
    auto A = Literal(0, "xxliteral", 2, 7);
    auto B = Literal(0x10000, "xxliteral", 2, 7);
    EXPECT_NE(A.Raw, B.Raw);
    EXPECT_EQ(A.Normalized, B.Normalized);
    EXPECT_NE(A.Normalized, Literal(0, "xxLiteral", 2, 7).Normalized);
    EXPECT_NE(A.Normalized, Literal(0, "xxliteral", 1, 7).Normalized);
    EXPECT_NE(A.Normalized, Literal(0, "xxliteral", 2, 6).Normalized);
    // Zero-sized labels are bounded by whole-block evidence, not guessed ends.
    auto Label = Literal(0, "xxliteral", 2, 0);
    EXPECT_EQ(Label.Normalized, Literal(0x10000, "xxliteral", 2, 0).Normalized);
    EXPECT_NE(Label.Normalized, Literal(0, "yxliteral", 2, 0).Normalized);
  }
}

TEST(EJitVersionCodeHash, ReadonlyDependencyRelocationsKeepBindingIdentity) {
  for (auto TT :
       {"x86_64-linux-gnu", "aarch64-linux-gnu", "aarch64_be-linux-gnu"}) {
    auto Binding = [&](uint64_t Shift, StringRef Name, uint64_t Address,
                       int64_t Addend, bool Reverse, bool External = false) {
      Graph F(TT);
      auto &RO = F.G.createSection(".rodata", orc::MemProt::Read);
      auto &D = F.bytes(RO, 0x4000 + Shift, std::string(16, '\0'));
      auto &Target = External ? F.G.addExternalSymbol(Name, 0, false)
                              : F.target(Name, Address);
      Target.getAddressable().setAddress(orc::ExecutorAddr(Address));
      for (unsigned Offset : {Reverse ? 8u : 0u, Reverse ? 0u : 8u})
        D.addEdge(F.pointerKind(), Offset, Target, Addend);
      auto &Anonymous = F.G.addAnonymousSymbol(D, 0, 16, false, true);
      F.entryReference(Anonymous, 0x1000 + Shift);
      EXPECT_TRUE(F.finalize());
      auto R = F.hash();
      EXPECT_EQ(R.NormalizedStatus, S::Ok);
      return R;
    };
    auto A = Binding(0, "callee", 0x8000, 0, false);
    EXPECT_EQ(A.Normalized,
              Binding(0x10000, "callee", 0x8000, 0, true).Normalized);
    EXPECT_NE(A.Normalized, Binding(0, "other", 0x8000, 0, false).Normalized);
    EXPECT_NE(A.Normalized, Binding(0, "callee", 0x9000, 0, false).Normalized);
    EXPECT_NE(A.Normalized, Binding(0, "callee", 0x8000, 1, false).Normalized);
    // Same finalized pointer bytes, different binding/addend provenance.
    auto EqualBytes = Binding(0, "callee", 0x7fff, 1, false);
    EXPECT_EQ(A.Raw, EqualBytes.Raw);
    EXPECT_NE(A.Normalized, EqualBytes.Normalized);
    auto External = Binding(0, "callee", 0x8000, 0, false, true);
    EXPECT_NE(A.Normalized, External.Normalized);
    EXPECT_EQ(External.Normalized,
              Binding(0x10000, "callee", 0x8000, 0, true, true).Normalized);
    EXPECT_NE(External.Normalized,
              Binding(0, "other", 0x8000, 0, false, true).Normalized);
    EXPECT_NE(External.Normalized,
              Binding(0, "callee", 0x9000, 0, false, true).Normalized);
  }
}

TEST(EJitVersionCodeHash, StandardStubsAndNestedGOTNormalizeOnBothA64Orders) {
  for (auto TT :
       {"x86_64-linux-gnu", "aarch64-linux-gnu", "aarch64_be-linux-gnu"}) {
    auto Stub = [&](uint64_t Shift, StringRef Name, uint64_t Address,
                    bool Nested, bool Corrupt) {
      Graph F(TT);
      auto &GOT = F.G.createSection("$__GOT", F.a64() ? orc::MemProt::Read |
                                                            orc::MemProt::Exec
                                                      : orc::MemProt::Read);
      auto &Stubs = F.G.createSection("$__STUBS",
                                      orc::MemProt::Read | orc::MemProt::Exec);
      Symbol *Cell =
          &F.pointer(GOT, 0x6000 + 2 * Shift, F.target(Name, Address));
      if (Nested)
        Cell = &F.pointer(GOT, 0x7000 + 2 * Shift, *Cell);
      auto &Target =
          F.a64() ? aarch64::createAnonymousPointerJumpStub(F.G, Stubs, *Cell)
                  : x86_64::createAnonymousPointerJumpStub(F.G, Stubs, *Cell);
      Target.getBlock().setAddress(orc::ExecutorAddr(0x4000 + Shift));
      if (F.a64()) {
        char Insn[4];
        support::endian::write32le(Insn, 0x94000000);
        auto &B = F.bytes(F.Text, 0x1000, StringRef(Insn, 4));
        F.root(B);
        B.addEdge(aarch64::Branch26PCRel, 0, Target, 0);
      } else {
        auto &B = F.bytes(F.Text, 0x1000, StringRef("\xe8\0\0\0\0", 5));
        F.root(B);
        B.addEdge(x86_64::BranchPCRel32ToPtrJumpStub, 1, Target, 0);
      }
      EXPECT_TRUE(F.finalize());
      if (Corrupt)
        Target.getBlock().getAlreadyMutableContent()[0] ^= 1;
      auto R = F.hash();
      EXPECT_EQ(R.NormalizedStatus, Corrupt ? S::UnsupportedTarget : S::Ok);
      return R;
    };
    for (bool Nested : {false, true}) {
      auto A = Stub(0, "callee", 0x8000, Nested, false);
      auto B = Stub(0x10008, "callee", 0x8000, Nested, false);
      EXPECT_NE(A.Raw, B.Raw);
      EXPECT_NE(A.ExecRaw, B.ExecRaw);
      EXPECT_EQ(A.Normalized, B.Normalized);
      EXPECT_NE(A.Normalized,
                Stub(0, "other", 0x8000, Nested, false).Normalized);
      EXPECT_NE(A.Normalized,
                Stub(0, "callee", 0x9000, Nested, false).Normalized);
      Stub(0, "callee", 0x8000, Nested, true);
    }
    EXPECT_NE(Stub(0, "callee", 0x8000, false, false).Normalized,
              Stub(0, "callee", 0x8000, true, false).Normalized);
  }
}

TEST(EJitVersionCodeHash,
     AnonymousMutableOrUnrecognizedDependenciesStayUnknown) {
  for (auto TT :
       {"x86_64-linux-gnu", "aarch64-linux-gnu", "aarch64_be-linux-gnu"}) {
    for (auto Name : {".data", "$__GOT", "$__STUBS"}) {
      Graph F(TT);
      auto &Data =
          F.G.createSection(Name, orc::MemProt::Read | orc::MemProt::Write);
      auto &Cell = F.pointer(Data, 0x4000, F.target("callee", 0x8000));
      F.entryReference(Cell);
      ASSERT_TRUE(F.finalize());
      auto R = F.hash();
      EXPECT_EQ(R.RawStatus, S::Ok);
      EXPECT_EQ(R.NormalizedStatus, S::UnsupportedTarget);
      EXPECT_EQ(R.Normalized, (std::array<uint8_t, 32>{}));
    }
    Graph F(TT);
    auto &GOT = F.G.createSection("$__GOT", orc::MemProt::Read);
    auto &D = F.bytes(GOT, 0x4000, "12345678");
    auto &T = F.G.addAnonymousSymbol(D, 0, 8, false, true);
    F.entryReference(T);
    ASSERT_TRUE(F.finalize());
    // A pointer-looking initial value with no relocation is not binding proof.
    EXPECT_EQ(F.hash().NormalizedStatus, S::UnsupportedTarget);
  }
}

TEST(EJitVersionCodeHash, AnonymousDependencyCyclesAreNotCollapsed) {
  for (auto TT :
       {"x86_64-linux-gnu", "aarch64-linux-gnu", "aarch64_be-linux-gnu"}) {
    for (unsigned Cycle : {0u, 1u, 2u, 3u}) {
      Graph F(TT);
      auto &RO = F.G.createSection(".rodata", orc::MemProt::Read);
      auto &D = F.bytes(RO, 0x4000, std::string(8, '\0'));
      auto &T = F.G.addAnonymousSymbol(D, 0, 8, false, true);
      auto &Entry = F.entryReference(T);
      if (Cycle == 0)
        D.addEdge(F.pointerKind(), 0, T, 0);
      else if (Cycle == 1) {
        auto &Other = F.pointer(RO, 0x5000, T);
        D.addEdge(F.pointerKind(), 0, Other, 0);
      } else if (Cycle == 2) {
        auto &RootAlias = F.G.addAnonymousSymbol(Entry, 0, 8, true, true);
        D.addEdge(F.pointerKind(), 0, RootAlias, 0);
      } else {
        auto &NamedAlias = F.G.addDefinedSymbol(
            D, 0, "named-cycle", 8, Linkage::Strong, Scope::Local, false, true);
        D.addEdge(F.pointerKind(), 0, NamedAlias, 0);
      }
      ASSERT_TRUE(F.finalize());
      auto R = F.hash();
      EXPECT_EQ(R.RawStatus, S::Ok);
      EXPECT_EQ(R.NormalizedStatus, S::UnsupportedTarget);
      EXPECT_EQ(R.EdgeKind, F.pointerKind());
      EXPECT_EQ(R.EdgeOffset, 0);
    }
  }
}

TEST(EJitVersionCodeHash, NestedReadonlyPointerDoesNotAuthorizeMutableLeaf) {
  Graph F;
  auto &RO = F.G.createSection(".rodata", orc::MemProt::Read);
  auto &RW =
      F.G.createSection(".data", orc::MemProt::Read | orc::MemProt::Write);
  auto &D = F.bytes(RW, 0x4000, "mutable");
  auto &Leaf = F.G.addAnonymousSymbol(D, 0, 7, false, true);
  auto &Outer = F.pointer(RO, 0x5000, Leaf);
  F.entryReference(Outer);
  ASSERT_TRUE(F.finalize());
  auto R = F.hash();
  EXPECT_EQ(R.RawStatus, S::Ok);
  EXPECT_EQ(R.NormalizedStatus, S::UnsupportedTarget);
  EXPECT_EQ(R.Normalized, (std::array<uint8_t, 32>{}));
}

TEST(EJitVersionCodeHash, InvalidDependencySlicesAndZeroFillAreRejected) {
  for (unsigned Case = 0; Case != 5; ++Case) {
    Graph F;
    auto &RO = F.G.createSection(".rodata", orc::MemProt::Read);
    auto &D = F.bytes(RO, 0x4000, "12345678");
    auto &T = F.G.addAnonymousSymbol(D, Case == 1 ? 6 : 0, 2, false, true);
    F.entryReference(T);
    ASSERT_TRUE(F.finalize());
    if (Case < 2)
      D.setContent(D.getContent().take_front(Case == 0 ? 1 : 4));
    else if (Case == 2)
      D.setZeroFillSize(8);
    else if (Case == 3) {
      T.setSize(0);
      T.setOffset(8);
    } else
      D.setContent(D.getContent().take_front(0));
    EXPECT_EQ(F.hash().RawStatus, S::Ok);
    EXPECT_EQ(F.hash().NormalizedStatus, S::UnsupportedTarget);
  }
}

TEST(EJitVersionCodeHash, InvalidDependencyFixupsKeepOwningEntryDiagnostic) {
  for (unsigned Case = 0; Case != 4; ++Case) {
    Graph F;
    auto &RO = F.G.createSection(".rodata", orc::MemProt::Read);
    auto &D = F.bytes(RO, 0x4000, "12345678");
    auto &T = F.G.addAnonymousSymbol(D, 0, 8, false, true);
    auto &Target = F.target("callee", 0x8000);
    D.addEdge(Case == 0 ? x86_64::Size64 : x86_64::Pointer64,
              Case == 1   ? 4
              : Case == 2 ? 8
                          : 0,
              Target, 0);
    if (Case == 3)
      D.addEdge(x86_64::Pointer32, 4, Target, 0);
    F.entryReference(T);
    // Intentionally malformed descriptors: do not run JITLink's fixup writer.
    auto R = F.hash();
    EXPECT_EQ(R.RawStatus, S::Ok);
    EXPECT_EQ(R.NormalizedStatus,
              Case == 0 ? S::UnsupportedEdge : S::InvalidFixup);
    EXPECT_EQ(R.EdgeKind, x86_64::Pointer64);
    EXPECT_EQ(R.EdgeOffset, 0);
    EXPECT_EQ(R.Normalized, (std::array<uint8_t, 32>{}));
  }
}

TEST(EJitVersionCodeHash, InternalTargetSliceCannotEscapeEntryEvidence) {
  Graph F;
  auto &B = F.bytes(F.Text, 0x1000, std::string(16, '\0'));
  F.root(B, 0, 8);
  auto &T = F.G.addAnonymousSymbol(B, 4, 12, false, true);
  B.addEdge(F.pointerKind(), 0, T, 0);
  ASSERT_TRUE(F.finalize());
  EXPECT_EQ(F.hash().RawStatus, S::Ok);
  EXPECT_EQ(F.hash().NormalizedStatus, S::UnsupportedTarget);
}

TEST(EJitVersionCodeHash, DependencyNodeAndDepthBudgetsAreBounded) {
  for (unsigned Count : {256u, 257u}) {
    Graph F;
    auto &RO = F.G.createSection(".rodata", orc::MemProt::Read);
    auto &B = F.bytes(F.Text, 0x1000, std::string(Count * 8, '\0'));
    F.root(B);
    for (unsigned I = 0; I != Count; ++I) {
      auto &D = F.bytes(RO, 0x4000 + I * 8, "literal");
      auto &T = F.G.addAnonymousSymbol(D, 0, 7, false, true);
      B.addEdge(F.pointerKind(), I * 8, T, 0);
    }
    ASSERT_TRUE(F.finalize());
    EXPECT_EQ(F.hash().NormalizedStatus, Count == 256 ? S::Ok : S::Budget);
  }
  for (unsigned Depth : {32u, 33u}) {
    Graph F;
    auto &RO = F.G.createSection(".rodata", orc::MemProt::Read);
    Symbol *T = &F.target("callee", 0x8000);
    for (unsigned I = 0; I != Depth; ++I)
      T = &F.pointer(RO, 0x4000 + I * 8, *T);
    F.entryReference(*T);
    ASSERT_TRUE(F.finalize());
    EXPECT_EQ(F.hash().NormalizedStatus, Depth == 32 ? S::Ok : S::Budget);
  }
}

TEST(EJitVersionCodeHash, DependencyByteAndEdgeBudgetsAreCumulative) {
  for (unsigned Size : {(1u << 20) - 8, 1u << 20}) {
    Graph F;
    auto &RO = F.G.createSection(".rodata", orc::MemProt::Read);
    auto &D = F.bytes(RO, 0x4000, std::string(Size, 'x'));
    auto &T = F.G.addAnonymousSymbol(D, 0, Size, false, true);
    F.entryReference(T);
    ASSERT_TRUE(F.finalize());
    EXPECT_EQ(F.hash().NormalizedStatus,
              Size == (1u << 20) - 8 ? S::Ok : S::Budget);
  }
  for (unsigned Count : {8191u, 8192u}) {
    Graph F;
    auto &RO = F.G.createSection(".rodata", orc::MemProt::Read);
    auto &D = F.bytes(RO, 0x4000, "literal");
    auto &T = F.G.addAnonymousSymbol(D, 0, 7, false, true);
    auto &External = F.target("callee", 0x8000);
    for (unsigned I = 0; I != Count; ++I)
      D.addEdge(Edge::KeepAlive, 0, External, 0);
    F.entryReference(T);
    ASSERT_TRUE(F.finalize());
    EXPECT_EQ(F.hash().NormalizedStatus, Count == 8191 ? S::Ok : S::Budget);
  }
}

TEST(EJitVersionCodeHash, RepeatedDependencyUsesDoNotRehashWholeBlocks) {
  Graph F;
  auto &RO = F.G.createSection(".rodata", orc::MemProt::Read);
  auto &D = F.bytes(RO, 0x4000, std::string((1u << 20) - 16, 'x'));
  auto &T = F.G.addAnonymousSymbol(D, 0, D.getSize(), false, true);
  auto &B = F.bytes(F.Text, 0x1000, std::string(16, '\0'));
  F.root(B);
  B.addEdge(F.pointerKind(), 0, T, 0);
  B.addEdge(F.pointerKind(), 8, T, 0);
  ASSERT_TRUE(F.finalize());
  auto R = F.hash();
  EXPECT_EQ(R.NormalizedStatus, S::Ok);
  EXPECT_EQ(R.EntryRelocations, 2u);
}

TEST(EJitVersionCodeHash, AnonymousAddendsStayInsideWholeBlockEvidence) {
  struct Case {
    unsigned Offset;
    int64_t Addend;
    bool Valid;
  };
  const Case Cases[] = {
      {0, 0, true},          {0, 1, true},   {0, 7, true},
      {0, 8, false},         {0, -1, false}, {0, INT64_MIN, false},
      {0, INT64_MAX, false}, {3, -3, true},  {3, -4, false},
      {3, 4, true},          {3, 5, false}};
  for (auto TT :
       {"x86_64-linux-gnu", "aarch64-linux-gnu", "aarch64_be-linux-gnu"})
    for (const auto &C : Cases)
      for (bool Nested : {false, true}) {
        SCOPED_TRACE(::testing::Message()
                     << TT << " offset=" << C.Offset << " addend=" << C.Addend
                     << " nested=" << Nested);
        std::optional<VersionCodeHash> First;
        for (uint64_t Shift : {UINT64_C(0), UINT64_C(0x10000)}) {
          Graph F(TT);
          auto &RO = F.G.createSection(".rodata", orc::MemProt::Read);
          auto &RW = F.G.createSection(".data", orc::MemProt::Read |
                                                    orc::MemProt::Write);
          F.bytes(RW, 0x3ff8 + Shift, "mutable!");
          F.bytes(RW, 0x4008 + Shift, "mutable!");
          auto &D = F.bytes(RO, 0x4000 + Shift, "readonly");
          auto &T =
              F.G.addAnonymousSymbol(D, C.Offset, 8 - C.Offset, false, true);
          if (Nested) {
            auto &Cell = F.pointer(RO, 0x5000 + Shift, T);
            Cell.getBlock().edges().begin()->setAddend(C.Addend);
            F.entryReference(Cell, 0x1000 + Shift);
          } else {
            auto &B = F.entryReference(T, 0x1000 + Shift);
            B.edges().begin()->setAddend(C.Addend);
          }
          ASSERT_TRUE(F.finalize());
          auto R = F.hash();
          EXPECT_EQ(R.RawStatus, S::Ok);
          EXPECT_EQ(R.NormalizedStatus, C.Valid ? S::Ok : S::UnsupportedTarget);
          if (!C.Valid)
            EXPECT_EQ(R.Normalized, (std::array<uint8_t, 32>{}));
          else if (First)
            EXPECT_EQ(R.Normalized, First->Normalized);
          First = R;
        }
      }
}

TEST(EJitVersionCodeHash, InternalEntryAddendsCannotEscapeIntoBlockNeighbors) {
  for (auto TT :
       {"x86_64-linux-gnu", "aarch64-linux-gnu", "aarch64_be-linux-gnu"})
    for (unsigned Offset : {0u, 3u})
      for (int64_t Addend : {INT64_C(0), INT64_C(1), INT64_C(7), INT64_C(8),
                             INT64_C(-1), INT64_C(-3), INT64_MIN, INT64_MAX}) {
        SCOPED_TRACE(::testing::Message()
                     << TT << " offset=" << Offset << " addend=" << Addend);
        Graph F(TT);
        auto &B = F.bytes(F.Text, 0x1000, std::string(16, '\0'));
        F.root(B, 4, 8);
        auto &T = F.G.addAnonymousSymbol(B, 4 + Offset, 0, false, true);
        B.addEdge(F.pointerKind(), 4, T, Addend);
        ASSERT_TRUE(F.finalize());
        // Both neighboring bytes are in B, but not in the hashed entry slice.
        const bool Valid =
            Addend >= -int64_t(Offset) && Addend < int64_t(8 - Offset);
        auto R = F.hash();
        EXPECT_EQ(R.RawStatus, S::Ok);
        EXPECT_EQ(R.NormalizedStatus, Valid ? S::Ok : S::UnsupportedTarget);
        if (!Valid)
          EXPECT_EQ(R.Normalized, (std::array<uint8_t, 32>{}));
      }
}

TEST(EJitVersionCodeHash, AnonymousBlockAddressRangeMustNotWrap) {
  Graph F;
  auto &RO = F.G.createSection(".rodata", orc::MemProt::Read);
  auto &D = F.bytes(RO, UINT64_MAX - 3, "readonly");
  auto &T = F.G.addAnonymousSymbol(D, 0, 8, false, true);
  auto &B = F.entryReference(T);
  B.edges().begin()->setAddend(7);
  ASSERT_TRUE(F.finalize());
  EXPECT_EQ(F.hash().RawStatus, S::Ok);
  EXPECT_EQ(F.hash().NormalizedStatus, S::UnsupportedTarget);
}

TEST(EJitVersionCodeHash, NamedBindingPolicyRetainsSignedAddendIdentity) {
  for (auto TT :
       {"x86_64-linux-gnu", "aarch64-linux-gnu", "aarch64_be-linux-gnu"})
    for (bool External : {false, true}) {
      std::optional<VersionCodeHash> Zero;
      for (int64_t Addend : {INT64_C(0), INT64_C(1), INT64_C(8), INT64_C(-1),
                             INT64_MIN, INT64_MAX}) {
        Graph F(TT);
        auto &T = External ? F.G.addExternalSymbol("binding", 0, false)
                           : F.target("binding", 0x4000);
        T.getAddressable().setAddress(orc::ExecutorAddr(0x4000));
        auto &B = F.entryReference(T);
        B.edges().begin()->setAddend(Addend);
        ASSERT_TRUE(F.finalize());
        auto R = F.hash();
        EXPECT_EQ(R.NormalizedStatus, S::Ok);
        if (Zero)
          EXPECT_NE(R.Normalized, Zero->Normalized);
        else
          Zero = R;
      }
    }
}
} // namespace
