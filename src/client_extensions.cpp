/**
 * @file src/client_extensions.cpp
 * @brief Definitions for protocol extensions negotiated with specific Moonlight-derived clients.
 */
// local includes
#include "client_extensions.h"

#include "platform/common.h"

namespace client_ext {
  bool is_voidlink(std::string_view requested_client_name) {
    return requested_client_name == "VoidLink";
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
    return platform_flags & ~static_cast<std::uint32_t>(platf::platform_caps::controller_model);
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
