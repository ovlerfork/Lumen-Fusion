/**
 * @file src/client_extensions.h
 * @brief Declarations for protocol extensions negotiated with specific Moonlight-derived clients.
 */
#pragma once

// standard includes
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// local includes
#include "platform/native_input.h"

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

  constexpr std::uint32_t SS_ENC_MICROPHONE = 0x08;  ///< Encryption flag for the client microphone stream.
  constexpr int MAX_BITRATE_KBPS = 800000;  ///< Highest total bitrate accepted from a live bitrate request.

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
   * @brief Check whether an HTTP request came from VoidLink.
   *
   * VoidLink's `/serverinfo` and `/displays` requests carry no client name, only the User-Agent that
   * the system derives from the app name. Like the name, it is not an authentication.
   *
   * @param user_agent Value of the User-Agent header.
   * @return True when the client identifies itself as VoidLink.
   */
  bool is_voidlink_user_agent(std::string_view user_agent);

  /**
   * @brief Build the `SunshineVersion` value that makes VoidLink offer its host display settings.
   *
   * VoidLink enables them only for versions that end like those of Foundation Sunshine.
   *
   * @param product Name and version of this host.
   * @return Product string with the expected suffix.
   */
  std::string foundation_version(std::string_view product);

  /**
   * @brief Parse the `bitrate` argument of a live bitrate request.
   *
   * @param value Untrusted argument value.
   * @return Total stream bitrate in Kbps, or no value when it is not a decimal number from 1 to
   *         @ref MAX_BITRATE_KBPS.
   */
  std::optional<int> parse_bitrate(std::string_view value);

  /**
   * @brief Compose the feature flags advertised in the RTSP DESCRIBE response.
   *
   * @param platform_flags Flags reported by the platform input backend.
   * @param requested_client_name Value of the `clientname` launch argument.
   * @param native_input Extended input packets the host handles.
   * @return Flags whose meaning matches what this client expects.
   */
  std::uint32_t feature_flags(
    std::uint32_t platform_flags,
    std::string_view requested_client_name,
    const platf::native_input_support_t &native_input = {}
  );

  /**
   * @brief List extra SDP attribute lines for the RTSP DESCRIBE response.
   *
   * @param requested_client_name Value of the `clientname` launch argument.
   * @param native_input Extended input packets the host handles.
   * @return Attribute lines without a line terminator.
   */
  std::vector<std::string_view> describe_attributes(
    std::string_view requested_client_name,
    const platf::native_input_support_t &native_input = {}
  );
}  // namespace client_ext
