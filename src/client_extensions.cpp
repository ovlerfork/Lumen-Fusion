/**
 * @file src/client_extensions.cpp
 * @brief Definitions for protocol extensions negotiated with specific Moonlight-derived clients.
 */
// local includes
#include "client_extensions.h"

#include "clipboard/service.h"
#include "platform/common.h"

namespace client_ext {
  bool is_voidlink(std::string_view requested_client_name) {
    return requested_client_name == "VoidLink";
  }

  std::uint32_t feature_flags(std::uint32_t platform_flags, std::string_view requested_client_name) {
    if (!is_voidlink(requested_client_name)) {
      return platform_flags | platf::platform_caps::controller_model;
    }

    // VoidLink reads 0x04 as clipboard text, so Sunshine's controller model flag must not reach it.
    auto flags = platform_flags & ~static_cast<std::uint32_t>(platf::platform_caps::controller_model);
    if (clipboard::available()) {
      // The clipboard settings in VoidLink require both flags.
      flags |= FF_CLIPBOARD_TEXT | FF_CLIPBOARD_IMAGE;
    }
    return flags;
  }

  std::vector<std::string_view> describe_attributes([[maybe_unused]] std::string_view requested_client_name) {
    return {};
  }
}  // namespace client_ext
