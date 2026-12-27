/**
 * @file tests/unit/test_virtual_display_config.cpp
 * @brief Unit tests for the virtual display configuration values.
 */
// test includes
#include "../tests_common.h"

// standard includes
#include <filesystem>

// local includes
#include "src/config.h"

/**
 * @brief Applies configuration text without creating files, and restores the previous settings.
 */
class VirtualDisplayConfigTest: public ::testing::Test {
protected:
  const config::video_t saved_video = config::video;
  const config::audio_t saved_audio = config::audio;
  const config::stream_t saved_stream = config::stream;
  const config::nvhttp_t saved_nvhttp = config::nvhttp;
  const config::input_t saved_input = config::input;
  const config::sunshine_t saved_sunshine = config::sunshine;
  const decltype(config::modified_config_settings) saved_settings = config::modified_config_settings;

  void SetUp() override {
    // Use existing paths so configuration parsing does not create files or directories.
    const auto existing_file = (std::filesystem::path {SUNSHINE_SOURCE_DIR} / "package.json").string();
    config::stream.file_apps = existing_file;
    config::nvhttp.pkey = existing_file;
    config::nvhttp.cert = existing_file;
    config::nvhttp.file_state = existing_file;
    config::sunshine.log_file = existing_file;
  }

  void TearDown() override {
    config::video = saved_video;
    config::audio = saved_audio;
    config::stream = saved_stream;
    config::nvhttp = saved_nvhttp;
    config::input = saved_input;
    config::sunshine = saved_sunshine;
    config::modified_config_settings = saved_settings;
  }

  static void apply(const std::string &text) {
    config::apply_config_for_test(text);
  }
};

TEST_F(VirtualDisplayConfigTest, InvalidValuesKeepDefaults) {
  apply("");
  EXPECT_EQ(config::video.virtual_display, "disabled");
  EXPECT_EQ(config::video.virtual_display_layout, "extend");

  apply("virtual_display = invalid\nvirtual_display_layout = invalid\n");
  EXPECT_EQ(config::video.virtual_display, "disabled");
  EXPECT_EQ(config::video.virtual_display_layout, "extend");
}

TEST_F(VirtualDisplayConfigTest, AcceptsLayouts) {
  apply("virtual_display = enabled\n");
  EXPECT_EQ(config::video.virtual_display, "enabled");
  for (const std::string layout : {"extend", "mirror", "system", "primary"}) {
    apply("virtual_display_layout = " + layout);
    EXPECT_EQ(config::video.virtual_display_layout, layout);
  }
}
