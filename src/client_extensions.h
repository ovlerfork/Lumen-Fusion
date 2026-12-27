/**
 * @file src/client_extensions.h
 * @brief Declarations for protocol extensions negotiated with specific Moonlight-derived clients.
 */
#pragma once

// standard includes
#include <cstdint>
#include <string_view>
#include <vector>

/**
 * @brief Protocol extensions understood by VoidLink and Foundation Sunshine compatible clients.
 */
namespace client_ext {
  constexpr std::uint32_t FF_CLIPBOARD_TEXT = 0x04;  ///< Clipboard text sync. Same bit as Sunshine's controller model flag.
  constexpr std::uint32_t FF_CLIPBOARD_IMAGE = 0x08;  ///< Clipboard image sync.

  constexpr std::uint16_t MSG_CLIPBOARD = 0x5508;  ///< Clipboard frame, both directions.

  constexpr std::string_view DIRECT_VIDEO_TOKEN_HEADER = "X-SS-USB-Direct-Video";  ///< `/launch` and `/resume` header with the video channel token.
  constexpr std::string_view DIRECT_VIDEO_ATTRIBUTE = "x-ml-video.usbStreamVersion";  ///< ANNOUNCE attribute that requests direct video.
  constexpr std::string_view DIRECT_VIDEO_VERSION_HEADER = "X-SS-USB-Video-Version";  ///< ANNOUNCE response header that confirms direct video.
  constexpr std::string_view DIRECT_VIDEO_VERSION = "1";  ///< Only defined version of direct video.

  /**
   * @brief Check whether a launch request came from VoidLink.
   *
   * The name is chosen by the client, so use it for compatibility decisions only, never for authorization.
   *
   * @param requested_client_name Value of the `clientname` launch argument.
   * @return True when the client identifies itself as VoidLink.
   */
  bool is_voidlink(std::string_view requested_client_name);

  /**
   * @brief Compose the feature flags advertised in the RTSP DESCRIBE response.
   *
   * @param platform_flags Flags reported by the platform input backend.
   * @param requested_client_name Value of the `clientname` launch argument.
   * @return Flags whose meaning matches what this client expects.
   */
  std::uint32_t feature_flags(std::uint32_t platform_flags, std::string_view requested_client_name);

  /**
   * @brief List extra SDP attribute lines for the RTSP DESCRIBE response.
   *
   * @param requested_client_name Value of the `clientname` launch argument.
   * @return Attribute lines without a line terminator.
   */
  std::vector<std::string_view> describe_attributes(std::string_view requested_client_name);
}  // namespace client_ext
