/**
 * @file tests/unit/test_client_extensions.cpp
 * @brief Test src/client_extensions.*.
 */
#include "../tests_common.h"

#include <src/client_extensions.h>
#include <src/config.h>
#include <src/platform/common.h>
#include <utility>

TEST(ClientExtensionsTest, RecognizesVoidLinkByExactName) {
  EXPECT_TRUE(client_ext::is_voidlink("VoidLink"));
  EXPECT_FALSE(client_ext::is_voidlink("voidlink"));
  EXPECT_FALSE(client_ext::is_voidlink(""));
}

TEST(ClientExtensionsTest, KeepsControllerModelFlagForOtherClients) {
  EXPECT_EQ(client_ext::feature_flags(platf::platform_caps::pen_touch, "Moonlight"), 0x05U);
  EXPECT_EQ(client_ext::feature_flags(0, ""), 0x04U);
}

TEST(ClientExtensionsTest, HidesControllerModelFlagFromVoidLink) {
  const auto enabled = std::exchange(config::clipboard.enabled, false);
  EXPECT_EQ(client_ext::feature_flags(platf::platform_caps::pen_touch | platf::platform_caps::controller_model, "VoidLink"), 0x01U);
  config::clipboard.enabled = enabled;
}
