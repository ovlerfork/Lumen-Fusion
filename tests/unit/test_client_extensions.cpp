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

TEST(ClientExtensionsTest, RecognizesVoidLinkByUserAgent) {
  EXPECT_TRUE(client_ext::is_voidlink_user_agent("VoidLink/1 CFNetwork/3826.500.111 Darwin/25.0.0"));
  EXPECT_TRUE(client_ext::is_voidlink_user_agent("VoidLink%20TV/1 CFNetwork/3826.500.111 Darwin/25.0.0"));
  EXPECT_FALSE(client_ext::is_voidlink_user_agent("Moonlight/1 CFNetwork/3826.500.111 Darwin/25.0.0"));
  EXPECT_FALSE(client_ext::is_voidlink_user_agent("Mozilla/5.0 VoidLink"));
  EXPECT_FALSE(client_ext::is_voidlink_user_agent(""));
}

TEST(ClientExtensionsTest, FoundationVersionEndsWithTheMarkerOfVoidLink) {
  EXPECT_EQ(client_ext::foundation_version("Lumen 1.2"), "Lumen 1.2.\xe6\x9d\x82\xe9\xb1\xbc");
}

TEST(ClientExtensionsTest, ParsesOnlyCompleteBitratesInRange) {
  EXPECT_EQ(client_ext::parse_bitrate("1"), 1);
  EXPECT_EQ(client_ext::parse_bitrate("20000"), 20000);
  EXPECT_EQ(client_ext::parse_bitrate("800000"), 800000);
  for (const auto *invalid : {"", "0", "-5", "+5", "800001", "99999999999999999999", "abc", "20000abc", " 20000", "2e4", "0x10", "20000.5"}) {
    EXPECT_EQ(client_ext::parse_bitrate(invalid), std::nullopt) << invalid;
  }
}

TEST(ClientExtensionsTest, AdvertisesNativeInputToVoidLinkOnly) {
  const platf::native_input_support_t support {.pen_touch = true, .trackpad_gestures = true, .pencil_gestures = true};
  const auto original_clipboard = config::clipboard.enabled;
  config::clipboard.enabled = false;
  EXPECT_EQ(client_ext::feature_flags(0, "VoidLink", support), 0x01U);
  config::clipboard.enabled = original_clipboard;
  EXPECT_EQ(client_ext::feature_flags(0, "Moonlight", support), 0x04U);

  const std::vector<std::string_view> expected {
    "a=x-ss-general.macTrackpadSimulation:1",
    "a=x-ss-general.macTrackpadRotate:1",
    "a=x-ss-general.applePencilSideButtons:1",
    "a=x-ss-general.penBarrelRoll:1",
  };
  EXPECT_EQ(client_ext::describe_attributes("VoidLink", support), expected);
  EXPECT_TRUE(client_ext::describe_attributes("Moonlight", support).empty());
  EXPECT_TRUE(client_ext::describe_attributes("VoidLink").empty());
}
