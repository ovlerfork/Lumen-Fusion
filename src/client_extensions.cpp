/**
 * @file src/client_extensions.cpp
 * @brief Definitions for protocol extensions negotiated with specific Moonlight-derived clients.
 */
// standard includes
#include <charconv>
#include <format>

// local includes
#include "client_extensions.h"

#include "clipboard/service.h"
#include "platform/common.h"

namespace client_ext {
  bool is_voidlink(std::string_view requested_client_name) {
    return requested_client_name == "VoidLink";
  }

  bool is_voidlink_user_agent(std::string_view user_agent) {
    return user_agent.starts_with("VoidLink");
  }

  std::string foundation_version(std::string_view product) {
    // UTF-8 for the two characters that end every Foundation Sunshine version
    return std::format("{}.\xe6\x9d\x82\xe9\xb1\xbc", product);
  }

  std::optional<int> parse_bitrate(std::string_view value) {
    int bitrate = 0;
    const auto *end = value.data() + value.size();
    if (const auto [parsed_end, error] = std::from_chars(value.data(), end, bitrate); error != std::errc {} || parsed_end != end) {
      return std::nullopt;
    }
    if (bitrate < 1 || bitrate > MAX_BITRATE_KBPS) {
      return std::nullopt;
    }
    return bitrate;
  }

  std::uint32_t feature_flags(
    std::uint32_t platform_flags,
    std::string_view requested_client_name,
    const platf::native_input_support_t &native_input
  ) {
    if (!is_voidlink(requested_client_name)) {
      return platform_flags | platf::platform_caps::controller_model;
    }

    if (native_input.pen_touch) {
      platform_flags |= platf::platform_caps::pen_touch;
    }

    // VoidLink reads 0x04 as clipboard text, so Sunshine's controller model flag must not reach it.
    auto flags = platform_flags & ~static_cast<std::uint32_t>(platf::platform_caps::controller_model);
    if (clipboard::available()) {
      // The clipboard settings in VoidLink require both flags.
      flags |= FF_CLIPBOARD_TEXT | FF_CLIPBOARD_IMAGE;
    }
    return flags;
  }

  std::vector<std::string_view> describe_attributes(
    std::string_view requested_client_name,
    const platf::native_input_support_t &native_input
  ) {
    std::vector<std::string_view> attributes;
    if (!is_voidlink(requested_client_name)) {
      return attributes;
    }

    if (native_input.trackpad_gestures) {
      // The client ignores macTrackpadRotate without macTrackpadSimulation.
      attributes.emplace_back("a=x-ss-general.macTrackpadSimulation:1");
      attributes.emplace_back("a=x-ss-general.macTrackpadRotate:1");
    }
    if (native_input.pencil_gestures) {
      attributes.emplace_back("a=x-ss-general.applePencilSideButtons:1");
    }
    if (native_input.pen_touch) {
      attributes.emplace_back("a=x-ss-general.penBarrelRoll:1");
    }
    return attributes;
  }
}  // namespace client_ext
