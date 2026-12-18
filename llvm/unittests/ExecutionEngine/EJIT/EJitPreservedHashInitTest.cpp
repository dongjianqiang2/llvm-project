//===----------------------------------------------------------------------===//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//===----------------------------------------------------------------------===//

#include "llvm/ExecutionEngine/EJIT/EJitRuntime.h"
#include "llvm/ExecutionEngine/EJIT/EJitVersionHashes.h"
#include "llvm/ExecutionEngine/EJIT/EJitFuncRegistry.h"
#include "llvm/ExecutionEngine/EJIT/EJitModuleLoader.h"
#include "llvm/ExecutionEngine/EJIT/EJitRegistrationStore.h"
#include "llvm/ExecutionEngine/EJIT/EJitRegistryEntry.h"
#include "gtest/gtest.h"

using llvm::ejit::versionHashStats;
using namespace llvm::ejit;

namespace {
class EJitPreservedHashInitTest : public testing::Test {
protected:
  ejit_config_t Cfg{};

  void SetUp() override {
    Cfg.compileMode = EJIT_COMPILE_ASYNC;
    ASSERT_EQ(ejit_version_hash_enable(0), 0);
  }

  void TearDown() override {
    ejit_shutdown();
    EXPECT_EQ(ejit_version_hash_enable(0), 0);
  }
};

TEST_F(EJitPreservedHashInitTest, RepresentativeAndPreservedOwnCapture) {
  for (auto Init : {ejit_init_representative, ejit_init_pgo_preserved}) {
    ASSERT_EQ(Init(&Cfg), EJIT_OK);
    EXPECT_TRUE(versionHashStats().enabled);
    ASSERT_EQ(Init(&Cfg), EJIT_OK);
    EXPECT_TRUE(versionHashStats().enabled);
    ejit_shutdown();
    EXPECT_FALSE(versionHashStats().enabled);
  }
}

TEST_F(EJitPreservedHashInitTest, OrdinaryInitDoesNotArmCapture) {
  for (auto Init : {ejit_init, ejit_init_pgo}) {
    ASSERT_EQ(Init(&Cfg), EJIT_OK);
    EXPECT_FALSE(versionHashStats().enabled);
    ejit_shutdown();
  }
}

TEST_F(EJitPreservedHashInitTest, RepresentativeReinitRespectsExplicitDisable) {
  ASSERT_EQ(ejit_init_representative(&Cfg), EJIT_OK);
  ASSERT_TRUE(versionHashStats().enabled);
  ASSERT_EQ(ejit_version_hash_enable(0), 0);
  EXPECT_FALSE(versionHashStats().enabled);
  ASSERT_EQ(ejit_init_representative(&Cfg), EJIT_OK);
  EXPECT_FALSE(versionHashStats().enabled);

  ejit_shutdown();
  ASSERT_EQ(ejit_init_representative(&Cfg), EJIT_OK);
  EXPECT_TRUE(versionHashStats().enabled);
}

TEST(EJitVersionPolicyTest, MissingPolicyInheritsAndDoesNotChangeFingerprint) {
  EJitModuleLoader Loader;
  EXPECT_EQ(Loader.getVersionPolicy(123), EJIT_VERSION_POLICY_INHERIT);
  EXPECT_EQ(Loader.versionPolicyFingerprint(), 0u);
}

TEST(EJitVersionPolicyTest, RegistrationOrderDoesNotChangePolicyOrFingerprint) {
  static const uint8_t Payload[] = {1};
  EJitModuleLoader First, Second;
  ASSERT_TRUE(First.registerVersionPolicy("policy_a", EJIT_VERSION_POLICY_SELECTED));
  ASSERT_TRUE(First.registerBitcode("policy_a", Payload, sizeof(Payload)));
  ASSERT_TRUE(First.registerVersionPolicy("policy_b", EJIT_VERSION_POLICY_TRADITIONAL));
  ASSERT_TRUE(Second.registerVersionPolicy("policy_b", EJIT_VERSION_POLICY_TRADITIONAL));
  ASSERT_TRUE(Second.registerBitcode("policy_a", Payload, sizeof(Payload)));
  ASSERT_TRUE(Second.registerVersionPolicy("policy_a", EJIT_VERSION_POLICY_SELECTED));
  uint32_t A = EJitFuncRegistry::instance().resolveAssign("policy_a");
  uint32_t B = EJitFuncRegistry::instance().resolveAssign("policy_b");
  EXPECT_EQ(First.getVersionPolicy(A), EJIT_VERSION_POLICY_SELECTED);
  EXPECT_EQ(Second.getVersionPolicy(B), EJIT_VERSION_POLICY_TRADITIONAL);
  EXPECT_NE(First.versionPolicyFingerprint(), 0u);
  EXPECT_EQ(First.versionPolicyFingerprint(), Second.versionPolicyFingerprint());
}

TEST(EJitVersionPolicyTest, ConflictAndMalformedInputLeaveExistingPolicyIntact) {
  EJitModuleLoader Loader;
  ASSERT_TRUE(Loader.registerVersionPolicy("policy_conflict", EJIT_VERSION_POLICY_SELECTED));
  uint32_t Id = EJitFuncRegistry::instance().resolveAssign("policy_conflict");
  uint64_t Fingerprint = Loader.versionPolicyFingerprint();
  EXPECT_TRUE(Loader.registerVersionPolicy("policy_conflict", EJIT_VERSION_POLICY_SELECTED));
  EXPECT_FALSE(Loader.registerVersionPolicy("policy_conflict", EJIT_VERSION_POLICY_TRADITIONAL));
  EXPECT_FALSE(Loader.registerVersionPolicy("", EJIT_VERSION_POLICY_SELECTED));
  EXPECT_FALSE(Loader.registerVersionPolicy("policy_invalid", 3));
  EXPECT_EQ(Loader.getVersionPolicy(Id), EJIT_VERSION_POLICY_SELECTED);
  EXPECT_EQ(Loader.versionPolicyFingerprint(), Fingerprint);
}

TEST(EJitVersionPolicyTest, FingerprintDistinguishesNamesAndPolicies) {
  EJitModuleLoader A, B, C;
  ASSERT_TRUE(A.registerVersionPolicy("policy_fingerprint", EJIT_VERSION_POLICY_SELECTED));
  ASSERT_TRUE(B.registerVersionPolicy("policy_fingerprint", EJIT_VERSION_POLICY_TRADITIONAL));
  ASSERT_TRUE(C.registerVersionPolicy("policy_other", EJIT_VERSION_POLICY_SELECTED));
  EXPECT_NE(A.versionPolicyFingerprint(), B.versionPolicyFingerprint());
  EXPECT_NE(A.versionPolicyFingerprint(), C.versionPolicyFingerprint());
}

TEST(EJitVersionPolicyTest, PoliciesByNameAreSortedAndComplete) {
  EJitModuleLoader Loader;
  static const uint8_t Payload[] = {1};
  ASSERT_TRUE(Loader.registerVersionPolicy("policy_zeta", EJIT_VERSION_POLICY_TRADITIONAL));
  ASSERT_TRUE(Loader.registerVersionPolicy("policy_alpha", EJIT_VERSION_POLICY_TRADITIONAL));
  // INHERIT functions stay absent from the printed list.
  ASSERT_TRUE(Loader.registerBitcode("policy_inherit", Payload, sizeof(Payload)));
  auto Policies = Loader.versionPoliciesByName();
  ASSERT_EQ(Policies.size(), 2u);
  EXPECT_EQ(Policies[0].first, "policy_alpha");
  EXPECT_EQ(Policies[1].first, "policy_zeta");
  EXPECT_EQ(Policies[0].second, unsigned(EJIT_VERSION_POLICY_TRADITIONAL));
}

#if defined(EJIT_DIAG_ENABLE) && !defined(EJIT_FREESTANDING) && \
    GTEST_HAS_STREAM_REDIRECTION
TEST_F(EJitPreservedHashInitTest, PrintVersionPoliciesListsRegisteredEntries) {
  ejit_register_version_policy("policy_print_b", EJIT_VERSION_POLICY_TRADITIONAL);
  ejit_register_version_policy("policy_print_a", EJIT_VERSION_POLICY_TRADITIONAL);
  // Selected entries are unlisted functions: never printed.
  ejit_register_version_policy("policy_print_unlisted", EJIT_VERSION_POLICY_SELECTED);
  ASSERT_EQ(ejit_init(&Cfg), EJIT_OK);
  testing::internal::CaptureStdout();
  ejit_print_version_policies();
  std::string Out = testing::internal::GetCapturedStdout();
  EXPECT_NE(Out.find("multi-version list (2):"), std::string::npos);
  EXPECT_NE(Out.find("  policy_print_a"), std::string::npos);
  EXPECT_NE(Out.find("  policy_print_b"), std::string::npos);
  EXPECT_NE(Out.find("policy_print_a"), Out.find("policy_print_b"));
  EXPECT_EQ(Out.find("policy_print_unlisted"), std::string::npos);
}
#endif

TEST_F(EJitPreservedHashInitTest, PolicyCallbackRejectsConflictingCtorRecords) {
  auto &Store = EJitRegistrationStore::instance();
  Store.consume();
  Store.consumeError();
  ejit_register_version_policy("policy_ctor", EJIT_VERSION_POLICY_SELECTED);
  ejit_register_version_policy("policy_ctor", EJIT_VERSION_POLICY_SELECTED);
  EXPECT_FALSE(Store.hasError());
  ejit_register_version_policy("policy_ctor", EJIT_VERSION_POLICY_TRADITIONAL);
  ASSERT_TRUE(Store.hasError());
  EXPECT_EQ(ejit_init_pgo_preserved(&Cfg), EJIT_ERR_INVALID_PARAM);
  EXPECT_TRUE(Store.consume().versionPolicies.empty());
  Store.consumeError();
}

TEST_F(EJitPreservedHashInitTest, PolicyCallbackRejectsInvalidAndLateRegistration) {
  auto &Store = EJitRegistrationStore::instance();
  Store.consume();
  Store.consumeError();
  ejit_register_version_policy(nullptr, EJIT_VERSION_POLICY_SELECTED);
  EXPECT_TRUE(Store.hasError());
  Store.consumeError();
  ejit_register_version_policy("policy_bad", 3);
  EXPECT_TRUE(Store.hasError());
  Store.consumeError();
  EXPECT_TRUE(Store.consume().versionPolicies.empty());
  ASSERT_EQ(ejit_init_pgo(&Cfg), EJIT_OK);
  ejit_register_version_policy("policy_late", EJIT_VERSION_POLICY_SELECTED);
  EXPECT_TRUE(Store.hasError());
  Store.consumeError();
}
} // namespace
