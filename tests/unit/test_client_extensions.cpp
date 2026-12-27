/**
 * @file tests/unit/test_client_extensions.cpp
 * @brief Test src/client_extensions.*.
 */
#include "../tests_common.h"

#include <src/client_extensions.h>
#include <src/platform/common.h>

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
  EXPECT_EQ(client_ext::feature_flags(platf::platform_caps::pen_touch | platf::platform_caps::controller_model, "VoidLink"), 0x01U);
}

TEST(ClientExtensionsTest, AdvertisesNativeInputToVoidLinkOnly) {
  const platf::native_input_support_t support {.pen_touch = true, .trackpad_gestures = true, .pencil_gestures = true};
  EXPECT_EQ(client_ext::feature_flags(0, "VoidLink", support), 0x01U);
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
