/**
 * @file tests/unit/test_display_selection.cpp
 * @brief Test src/display_selection.*.
 */
// test includes
#include "../tests_common.h"

// standard includes
#include <format>
#include <memory>
#include <string>
#include <variant>
#include <vector>

// local includes
#include <src/config.h>
#include <src/display_device.h>
#include <src/display_selection.h>
#include <src/rtsp.h>

namespace {
  using namespace display_selection;

  constexpr auto BUILT_IN = "37D8832A-2D66-02CA-B9F7-8F30A301B230";  ///< Device ID of the first test display.
  constexpr auto EXTERNAL = "11112222-3333-4444-5555-666677778888";  ///< Device ID of the second test display.

  /**
   * @brief List two physical displays, one of which is the main display.
   *
   * @return Displays as the platform enumerates them.
   */
  display_device::EnumeratedDeviceList two_displays() {
    display_device::EnumeratedDeviceList devices(2);
    devices[0].m_device_id = BUILT_IN;
    devices[0].m_display_name = "1";
    devices[0].m_friendly_name = "Built-in Display";
    devices[0].m_info.emplace().m_primary = true;
    devices[1].m_device_id = EXTERNAL;
    devices[1].m_display_name = "3";
    devices[1].m_friendly_name = "External";
    devices[1].m_info.emplace();
    return devices;
  }

  /**
   * @brief Virtual display provider that only records what it is asked to do.
   */
  struct fake_provider_t: virtual_display_provider_t {
    /**
     * @brief Record the creation.
     *
     * @param request Wanted display.
     * @return Configured display ID.
     */
    std::uint32_t acquire(const virtual_display_request_t &request) override {
      calls.push_back(std::format("acquire {}x{}@{} layout {}", request.width, request.height, request.fps, static_cast<int>(request.layout)));
      id = next_id;
      return id;
    }

    /**
     * @brief Record the removal.
     */
    void release() override {
      calls.emplace_back("release");
      id = 0;
    }

    /**
     * @brief Report the display that currently exists.
     *
     * @return Display ID.
     */
    std::uint32_t current_id() const override {
      return id;
    }

    std::vector<std::string> calls;  ///< Calls in order.
    std::uint32_t next_id = 77;  ///< ID of the display that acquire() creates, or 0 to fail.
    std::uint32_t id = 0;  ///< ID of the current display.
  };

  /**
   * @brief Physical layout that only records what it is asked to do.
   */
  struct fake_layout_t: physical_layout_t {
    /**
     * @brief Record the change.
     *
     * @param display_name Display that should become the main one.
     * @return Configured result.
     */
    bool make_primary(const std::string &display_name) override {
      calls.push_back("primary " + display_name);
      return succeed;
    }

    /**
     * @brief Record that the change is undone.
     */
    void restore() override {
      calls.emplace_back("restore");
    }

    std::vector<std::string> calls;  ///< Calls in order.
    bool succeed = true;  ///< Whether changes succeed.
  };

  /**
   * @brief Fixture with fakes bound, so that no test touches the displays of the host.
   */
  struct DisplaySelectionTest: BaseTest {
    void SetUp() override {
      BaseTest::SetUp();
      original_output = config::video.output_name;
      config::video.output_name.clear();
      set_virtual_display_provider(provider);
      test_set_physical_layout(layout);
    }

    void TearDown() override {
      release();
      set_virtual_display_provider(nullptr);
      test_set_physical_layout(nullptr);
      config::video.output_name = original_output;
      BaseTest::TearDown();
    }

    /**
     * @brief Apply a request like `/launch` does.
     *
     * @param request Display request of the client.
     * @param id Launch session ID.
     * @return Prepared launch session.
     */
    std::shared_ptr<rtsp_stream::launch_session_t> launch(request_t request, std::uint32_t id = 1) {
      auto session = std::make_shared<rtsp_stream::launch_session_t>();
      session->id = id;
      session->width = 2732;
      session->height = 2048;
      session->fps = 120;
      session->display_request = std::move(request);
      test_prepare(*session, two_displays());
      return session;
    }

    std::shared_ptr<fake_provider_t> provider = std::make_shared<fake_provider_t>();  ///< Bound provider.
    std::shared_ptr<fake_layout_t> layout = std::make_shared<fake_layout_t>();  ///< Bound layout.
    std::string original_output;  ///< Configured output before the test.
  };

  using calls_t = std::vector<std::string>;
}  // namespace

TEST(DisplayRequestTest, ParsesTheArgumentsOfVoidLink) {
  const auto automatic = parse_request("-1", "", "");
  EXPECT_EQ(automatic.screen_mode, screen_mode_e::host_default);
  EXPECT_FALSE(automatic.use_virtual_display.has_value());
  EXPECT_TRUE(automatic.display_name.empty());

  const auto physical = parse_request("2", "0", BUILT_IN);
  EXPECT_EQ(physical.screen_mode, screen_mode_e::primary);
  EXPECT_EQ(physical.use_virtual_display, false);
  EXPECT_EQ(physical.display_name, BUILT_IN);

  const auto virtual_display = parse_request("4", "1", "");
  EXPECT_EQ(virtual_display.screen_mode, screen_mode_e::extend);
  EXPECT_EQ(virtual_display.use_virtual_display, true);
}

TEST(DisplayRequestTest, TreatsInvalidArgumentsAsAbsent) {
  for (const auto *mode : {"", "5", "-2", "3x", " 3", "99999999999", "only"}) {
    EXPECT_EQ(parse_request(mode, "", "").screen_mode, screen_mode_e::host_default) << mode;
  }
  for (const auto *use_vdd : {"", "2", "true", "-1", "11"}) {
    EXPECT_FALSE(parse_request("", use_vdd, "").use_virtual_display.has_value()) << use_vdd;
  }
  EXPECT_TRUE(parse_request("", "", "forged\nlog line").display_name.empty());
  EXPECT_TRUE(parse_request("", "", std::string(257, 'a')).display_name.empty());
  EXPECT_EQ(parse_request("", "", "\xe6\x98\xbe").display_name, "\xe6\x98\xbe");
}

TEST(DisplayRequestTest, MapsScreenModesToSafeLayouts) {
  EXPECT_EQ(layout_for(screen_mode_e::host_default), layout_e::host_default);
  EXPECT_EQ(layout_for(screen_mode_e::unchanged), layout_e::host_default);
  EXPECT_EQ(layout_for(screen_mode_e::ensure_active), layout_e::host_default);
  EXPECT_EQ(layout_for(screen_mode_e::primary), layout_e::primary);
  EXPECT_EQ(layout_for(screen_mode_e::only), layout_e::primary);
  EXPECT_EQ(layout_for(screen_mode_e::extend), layout_e::extend);
}

TEST(DisplayListTest, DescribesEachDisplay) {
  auto devices = two_displays();
  devices.emplace_back().m_device_id = "switched off";
  devices.emplace_back().m_display_name = "77";

  const auto body = describe_displays(devices, 77);
  EXPECT_EQ(body, nlohmann::json::parse(R"({
    "status_code": 200, "status_message": "OK", "count": 3, "displays": [
      {"display_name": "1", "friendly_name": "Built-in Display", "device_id": "37D8832A-2D66-02CA-B9F7-8F30A301B230", "is_primary": true, "is_virtual": false},
      {"display_name": "3", "friendly_name": "External", "device_id": "11112222-3333-4444-5555-666677778888", "is_primary": false, "is_virtual": false},
      {"display_name": "77", "friendly_name": "77", "device_id": "", "is_primary": false, "is_virtual": true}
    ]})"));
  EXPECT_TRUE(body["status_code"].is_number_integer());
}

TEST(DisplayListTest, ReportsAnErrorInsteadOfAnEmptyList) {
  const auto body = describe_displays({}, 0);
  EXPECT_EQ(body["status_code"], 503);
  EXPECT_FALSE(body.contains("displays"));
}

TEST_F(DisplaySelectionTest, AutomaticUsesTheConfiguredOutput) {
  // VoidLink sends its last screen mode along with the automatic target.
  for (const auto mode : {screen_mode_e::host_default, screen_mode_e::primary, screen_mode_e::only}) {
    const auto session = launch({mode, std::nullopt, ""});
    EXPECT_TRUE(session->output_name.empty());
    EXPECT_FALSE(session->virtual_display);
  }
  EXPECT_TRUE(provider->calls.empty());
  EXPECT_TRUE(layout->calls.empty());
}

TEST_F(DisplaySelectionTest, SelectsAPhysicalDisplayForTheSessionOnly) {
  config::video.output_name = BUILT_IN;
  const auto session = launch({screen_mode_e::extend, false, EXTERNAL});
  EXPECT_EQ(session->output_name, EXTERNAL);
  EXPECT_FALSE(session->virtual_display);
  EXPECT_EQ(config::video.output_name, BUILT_IN);
  EXPECT_TRUE(provider->calls.empty());
  EXPECT_TRUE(layout->calls.empty());

  // Clients fall back to the display name when a display has no device ID.
  EXPECT_EQ(launch({screen_mode_e::host_default, false, "3"})->output_name, EXTERNAL);
}

TEST_F(DisplaySelectionTest, UnknownDisplaysUseTheConfiguredOutput) {
  const auto session = launch({screen_mode_e::primary, false, "nonsense"});
  EXPECT_TRUE(session->output_name.empty());
  EXPECT_TRUE(layout->calls.empty());
}

TEST_F(DisplaySelectionTest, PrimaryAndOnlyMakeAPhysicalDisplayTheMainOneUntilTheStreamEnds) {
  for (const auto mode : {screen_mode_e::primary, screen_mode_e::only}) {
    layout->calls.clear();
    launch({mode, false, EXTERNAL});
    EXPECT_EQ(layout->calls, (calls_t {"primary 3"}));
    claim(1);
    release();
    release();
    EXPECT_EQ(layout->calls, (calls_t {"primary 3", "restore"}));
  }
}

TEST_F(DisplaySelectionTest, NothingIsRestoredWhenTheMainDisplayDidNotChange) {
  layout->succeed = false;
  EXPECT_EQ(launch({screen_mode_e::primary, false, EXTERNAL})->output_name, EXTERNAL);
  release();
  EXPECT_EQ(layout->calls, (calls_t {"primary 3"}));
}

TEST_F(DisplaySelectionTest, PhysicalTargetWithoutANameArrangesTheConfiguredOutput) {
  config::video.output_name = EXTERNAL;
  EXPECT_TRUE(launch({screen_mode_e::primary, false, ""})->output_name.empty());
  EXPECT_EQ(layout->calls, (calls_t {"primary 3"}));
}

TEST_F(DisplaySelectionTest, CreatesAVirtualDisplayWithTheClientsModeAndLayout) {
  const auto session = launch({screen_mode_e::extend, true, ""});
  EXPECT_EQ(session->output_name, "77");
  EXPECT_TRUE(session->virtual_display);
  EXPECT_EQ(provider->calls, (calls_t {std::format("acquire 2732x2048@120 layout {}", static_cast<int>(layout_e::extend))}));

  claim(1);
  release();
  EXPECT_EQ(provider->calls.back(), "release");
  EXPECT_EQ(provider->calls.size(), 2);
}

TEST_F(DisplaySelectionTest, FallsBackWhenTheVirtualDisplayCannotBeCreated) {
  provider->next_id = 0;
  auto session = launch({screen_mode_e::only, true, ""});
  EXPECT_TRUE(session->output_name.empty());
  EXPECT_FALSE(session->virtual_display);

  set_virtual_display_provider(nullptr);
  session = launch({screen_mode_e::only, true, ""});
  EXPECT_TRUE(session->output_name.empty());
  EXPECT_FALSE(session->virtual_display);
}

TEST_F(DisplaySelectionTest, RefusesVirtualDisplaysOfImpossibleSizes) {
  auto session = std::make_shared<rtsp_stream::launch_session_t>();
  session->display_request = {screen_mode_e::extend, true, ""};
  for (const auto &[width, height, fps] : {std::tuple {0, 1080, 60}, {1920, -1, 60}, {1920, 1080, 0}, {100000, 1080, 60}, {1920, 1080, 100000}}) {
    session->width = width;
    session->height = height;
    session->fps = fps;
    test_prepare(*session, two_displays());
    EXPECT_FALSE(session->virtual_display);
  }
  EXPECT_TRUE(provider->calls.empty());
}

TEST_F(DisplaySelectionTest, ResumeReusesTheVirtualDisplayOrRemovesIt) {
  launch({screen_mode_e::extend, true, ""}, 1);
  launch({screen_mode_e::extend, true, ""}, 2);
  EXPECT_EQ(provider->calls.size(), 2);
  EXPECT_NE(provider->calls.back(), "release");

  launch({screen_mode_e::host_default, false, BUILT_IN}, 3);
  EXPECT_EQ(provider->calls.back(), "release");
}

TEST_F(DisplaySelectionTest, AnAbandonedLaunchIsUndoneOnlyByItself) {
  launch({screen_mode_e::extend, true, ""}, 5);
  abandon(0);
  abandon(4);
  EXPECT_EQ(provider->calls.size(), 1);
  abandon(5);
  EXPECT_EQ(provider->calls.back(), "release");
}

TEST_F(DisplaySelectionTest, ATimeoutDoesNotUndoARunningStream) {
  launch({screen_mode_e::extend, true, ""}, 5);
  claim(5);
  abandon(5);
  EXPECT_EQ(provider->calls.size(), 1);
}

TEST_F(DisplaySelectionTest, DeviceConfigurationFollowsTheSession) {
  config::video_t video {};
  video.output_name = BUILT_IN;
  video.dd.configuration_option = config::video_t::dd_t::config_option_e::verify_only;

  auto session = launch({screen_mode_e::host_default, false, EXTERNAL});
  auto parsed = display_device::parse_configuration(video, *session);
  ASSERT_TRUE(std::holds_alternative<display_device::SingleDisplayConfiguration>(parsed));
  EXPECT_EQ(std::get<display_device::SingleDisplayConfiguration>(parsed).m_device_id, EXTERNAL);

  session = launch({});
  parsed = display_device::parse_configuration(video, *session);
  ASSERT_TRUE(std::holds_alternative<display_device::SingleDisplayConfiguration>(parsed));
  EXPECT_EQ(std::get<display_device::SingleDisplayConfiguration>(parsed).m_device_id, BUILT_IN);

  session = launch({screen_mode_e::extend, true, ""});
  EXPECT_TRUE(std::holds_alternative<display_device::configuration_disabled_tag_t>(display_device::parse_configuration(video, *session)));
}

TEST_F(DisplaySelectionTest, ManagedDesktopServesSessionsThatDoNotRefuseAVirtualDisplay) {
  const auto original_mode = config::video.virtual_display;
  const auto original_layout = config::video.virtual_display_layout;
  config::video.virtual_display = "enabled";
  config::video.virtual_display_layout = "adaptive";
#ifdef __APPLE__
  EXPECT_TRUE(uses_managed_desktop({}));
  EXPECT_TRUE(uses_managed_desktop({.use_virtual_display = true}));
#endif
  EXPECT_FALSE(uses_managed_desktop({.use_virtual_display = false}));

  config::video.virtual_display_layout = "extend";
  EXPECT_FALSE(uses_managed_desktop({}));
  config::video.virtual_display = original_mode;
  config::video.virtual_display_layout = original_layout;
}
