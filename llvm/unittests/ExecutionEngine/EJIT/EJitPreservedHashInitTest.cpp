//===----------------------------------------------------------------------===//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//===----------------------------------------------------------------------===//

#include "llvm/ExecutionEngine/EJIT/EJitRuntime.h"
#include "llvm/ExecutionEngine/EJIT/EJitVersionHashes.h"
#include "gtest/gtest.h"

using llvm::ejit::versionHashStats;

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
} // namespace
