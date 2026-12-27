/**
 * @file src/platform/macos/input.cpp
 * @brief Definitions for libvirtualhid-backed macOS input handling.
 */

// platform includes
#include <ApplicationServices/ApplicationServices.h>

// standard includes
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// lib includes
#include <libvirtualhid/license.hpp>

// local includes
#include "native_input.h"
#include "src/config.h"
#include "src/logging.h"
#include "src/platform/virtualhid_input.h"

using namespace std::literals;

namespace platf {

  namespace {
    /**
     * @brief Parse the action setting of an Apple Pencil gesture.
     *
     * @param name Setting name for the log.
     * @param value Setting value.
     * @return Parsed action, or no action when the value is not understood.
     */
    macos_input::input_action_t configured_action(std::string_view name, const std::string &value) {
      auto action = macos_input::parse_input_action(value);
      if (!action) {
        BOOST_LOG(warning) << "Ignoring unknown action ["sv << value << "] for "sv << name;
        return {};
      }
      return *std::move(action);
    }
  }  // namespace

  native_input_support_t native_input_support() {
    using enum macos_input::input_action_t::kind_e;
    const auto usable = [](const std::string &value) {
      const auto action = macos_input::parse_input_action(value);
      return action && action->kind != none && (action->kind == keys ? config::input.keyboard : config::input.mouse);
    };
    return {
      .pen_touch = config::input.mouse && config::input.native_pen_touch,
      .trackpad_gestures = config::input.mouse && config::input.trackpad_gestures,
      .pencil_gestures = usable(config::input.pencil_double_tap) || usable(config::input.pencil_squeeze),
    };
  }

  std::unique_ptr<native_input_t> create_native_input() {
    return std::make_unique<macos_input::quartz_input_t>(
      macos_input::native_input_options_t {
        .mouse = config::input.mouse,
        .keyboard = config::input.keyboard,
        .trackpad_gestures = config::input.trackpad_gestures,
        .pen = config::input.native_pen_touch,
        .touch = config::input.native_pen_touch && config::input.touch_to_mouse,
        .momentum = config::input.trackpad_momentum,
        .scroll_scale = config::input.trackpad_scroll_scale / 100.0,
        .double_tap = configured_action("pencil_double_tap"sv, config::input.pencil_double_tap),
        .squeeze = configured_action("pencil_squeeze"sv, config::input.pencil_squeeze),
      },
      macos_input::create_posting_sink()
    );
  }

  std::optional<util::point_t> get_mouse_loc(input_t & /*input*/) {
    const auto event = CGEventCreate(nullptr);
    if (!event) {
      return std::nullopt;
    }

    const auto current = CGEventGetLocation(event);
    CFRelease(event);
    return util::point_t {current.x, current.y};
  }

  platform_caps::caps_t get_capabilities() {
    platform_caps::caps_t caps = 0;
    const auto runtime = virtualhid::create_runtime();
    if (!runtime) {
      return caps;
    }

    const auto &capabilities = runtime->capabilities();
    if (config::input.gamepad_driver != config::GAMEPAD_DRIVER_NONE && capabilities.supports_gamepad && lvh::get_license_status().license.licensed() && virtualhid::configured_gamepad_supports_controller_extensions()) {
      caps |= platform_caps::controller_touch;
    }
    if (config::input.native_pen_touch && (capabilities.supports_touchscreen || capabilities.supports_pen_tablet)) {
      caps |= platform_caps::pen_touch;
    }

    return caps;
  }

  std::vector<supported_gamepad_t> &supported_gamepads(input_t *input) {
    static std::vector<supported_gamepad_t> gamepads;
    if (!input || !input->get()) {
      gamepads = virtualhid::static_supported_gamepads();
      return gamepads;
    }

    if (config::input.gamepad_driver == config::GAMEPAD_DRIVER_NONE) {
      gamepads.clear();
      return gamepads;
    }

    const auto licensed = lvh::get_license_status().license.licensed();
    gamepads = virtualhid::supported_gamepads(virtualhid::get_input_context(*input).runtime.get(), false, licensed, true);
    return gamepads;
  }

}  // namespace platf
