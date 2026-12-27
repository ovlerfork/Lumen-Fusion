/**
 * @file src/display_selection.h
 * @brief Declarations for the display a client selects when it launches or resumes a stream.
 */
#pragma once

// standard includes
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

// lib includes
#include <display_device/types.h>
#include <nlohmann/json.hpp>

namespace rtsp_stream {
  struct launch_session_t;
}

/**
 * @brief Per-session display selection, as sent by VoidLink and Foundation Sunshine clients.
 *
 * A selection only affects the stream it belongs to. The global configuration never changes, and
 * whatever the selection changed on the host is undone when the stream ends.
 */
namespace display_selection {
  /**
   * @brief Values of the `customScreenMode` launch argument.
   */
  enum class screen_mode_e : int {
    host_default = -1,  ///< The host decides.
    unchanged = 0,  ///< Leave the displays alone. Not sent by VoidLink; treated as the host default.
    ensure_active = 1,  ///< Make sure the target is on. Not sent by VoidLink; treated as the host default.
    primary = 2,  ///< The target becomes the main display.
    only = 3,  ///< The target is the only display. See @ref layout_for for what happens instead.
    extend = 4  ///< The target extends the desktop.
  };

  /**
   * @brief Arrangements this host applies to a target display.
   */
  enum class layout_e {
    host_default,  ///< Follow the host configuration.
    extend,  ///< Extend the desktop.
    primary  ///< Make the target the main display and keep the others on.
  };

  /**
   * @brief Display arguments of one launch or resume request.
   */
  struct request_t {
    screen_mode_e screen_mode = screen_mode_e::host_default;  ///< Requested arrangement.
    std::optional<bool> use_virtual_display;  ///< Virtual or physical target; no value leaves it to the host configuration.
    std::string display_name;  ///< Device ID or display name from `/displays`, or empty.
  };

  /**
   * @brief Displays a stream can target.
   */
  enum class target_e {
    configured,  ///< The configured output.
    physical,  ///< A physical display chosen by the client.
    virtual_display  ///< A virtual display with the size of the client.
  };

  /**
   * @brief What to do for a request, given the displays that are present.
   */
  struct plan_t {
    target_e target = target_e::configured;  ///< Display to capture.
    layout_e layout = layout_e::host_default;  ///< Arrangement of that display.
    std::string output_name;  ///< Selector of a physical target; empty stands for the configured output.
    std::string display_name;  ///< Current platform name of a physical target; empty when it isn't known.
  };

  /**
   * @brief Virtual display wanted for a stream.
   */
  struct virtual_display_request_t {
    int width;  ///< Width in pixels.
    int height;  ///< Height in pixels.
    int fps;  ///< Refresh rate in Hz.
    layout_e layout;  ///< Arrangement relative to the physical displays.
    std::uint32_t launch_id;  ///< Launch session that wants it.
  };

  /**
   * @brief Creates virtual displays. The platform implementation is bound with @ref set_virtual_display_provider.
   */
  class virtual_display_provider_t {
  public:
    virtual ~virtual_display_provider_t() = default;

    /**
     * @brief Create the virtual display, or reuse the existing one, and arrange it.
     *
     * May block while the display starts. The display must be online when this returns.
     *
     * @param request Wanted mode and arrangement.
     * @return Platform ID of the display to capture, or 0 on failure.
     */
    virtual std::uint32_t acquire(const virtual_display_request_t &request) = 0;

    /**
     * @brief Remove the virtual display and restore the previous arrangement.
     */
    virtual void release() = 0;

    /**
     * @brief Get the platform ID of the virtual display without blocking.
     *
     * @return Display ID, or 0 when there is no virtual display.
     */
    virtual std::uint32_t current_id() const = 0;
  };

  /**
   * @brief Rearranges physical displays.
   */
  class physical_layout_t {
  public:
    virtual ~physical_layout_t() = default;

    /**
     * @brief Make a display the main one. All displays stay on.
     *
     * @param display_name Platform name of the display.
     * @return False when nothing changed.
     */
    virtual bool make_primary(const std::string &display_name) = 0;

    /**
     * @brief Undo the last change, unless the user rearranged the displays since.
     */
    virtual void restore() = 0;
  };

  /**
   * @brief Bind the implementation that creates virtual displays.
   *
   * Without one, requests for a virtual display fall back to the configured output.
   *
   * @param provider Implementation, or null to unbind it.
   */
  void set_virtual_display_provider(std::shared_ptr<virtual_display_provider_t> provider);

  /**
   * @brief Create the provider backed by the host's own virtual display.
   *
   * @return Provider, or null when the platform has no virtual displays.
   */
  std::shared_ptr<virtual_display_provider_t> make_host_virtual_display_provider();

  /**
   * @brief Check whether a session runs on the managed virtual desktop.
   *
   * When the client selects a physical display, an unused managed desktop is released, because it
   * would otherwise stay the main display.
   *
   * @param request Display request of the session.
   * @return True when the managed desktop is enabled and the client doesn't refuse a virtual display.
   */
  bool uses_managed_desktop(const request_t &request);

  /**
   * @brief Parse the display arguments of a launch or resume request.
   *
   * Invalid values count as absent, so that they never prevent a stream.
   *
   * @param screen_mode Value of `customScreenMode`, or empty.
   * @param use_virtual_display Value of `useVdd`, or empty.
   * @param display_name Value of `display_name`, or empty.
   * @return Parsed request.
   */
  request_t parse_request(std::string_view screen_mode, std::string_view use_virtual_display, std::string_view display_name);

  /**
   * @brief Map a screen mode to an arrangement this host can apply safely.
   *
   * macOS can't switch other displays off through a public API, and doing so could leave the user
   * without a usable screen when the stream breaks. "Only display" therefore makes the target the
   * main display and keeps the others on. Mirroring is no substitute: the virtual display would then
   * show the main display at that display's size instead of the client's.
   *
   * @param mode Requested screen mode.
   * @return Arrangement to apply.
   */
  layout_e layout_for(screen_mode_e mode);

  /**
   * @brief Decide what to do for a request.
   *
   * @param request Parsed request.
   * @param devices Displays that are present.
   * @return Plan; an unknown display results in the configured output.
   */
  plan_t make_plan(const request_t &request, const display_device::EnumeratedDeviceList &devices);

  /**
   * @brief Build the `/displays` response.
   *
   * @param devices Displays that are present.
   * @param virtual_display_id Platform ID of this host's virtual display, or 0.
   * @return Response with one row per display that can be captured, or an error when there is none.
   *         An empty list would make VoidLink cancel the running stream.
   */
  nlohmann::json describe_displays(const display_device::EnumeratedDeviceList &devices, std::uint32_t virtual_display_id);

  /**
   * @brief Build the `/displays` response for the current displays.
   *
   * @return Response body.
   */
  nlohmann::json describe_displays();

  /**
   * @brief Apply the display request of a launch session.
   *
   * Call it only while no stream is running, before the encoders are probed. It stores the capture
   * target in the session. May block while a virtual display starts. Failures leave the session on
   * the configured output.
   *
   * @param session Launch session whose request is applied.
   */
  void prepare(rtsp_stream::launch_session_t &session);

  /**
   * @brief Note that a launch session became a stream, which now decides when the changes are undone.
   *
   * @param launch_id Launch session ID.
   */
  void claim(std::uint32_t launch_id);

  /**
   * @brief Undo what @ref prepare changed because a launch session never became a stream.
   *
   * @param launch_id Launch session ID. Changes that belong to another session or to a stream stay.
   */
  void abandon(std::uint32_t launch_id);

  /**
   * @brief Undo what @ref prepare changed because no stream is left.
   */
  void release();

#ifdef SUNSHINE_TESTS
  /**
   * @brief Replace the implementation that rearranges physical displays.
   *
   * @param layout Test implementation, or null to restore the platform's.
   */
  void test_set_physical_layout(std::shared_ptr<physical_layout_t> layout);

  /**
   * @brief Apply a request against a fixed list of displays.
   *
   * @param session Launch session whose request is applied.
   * @param devices Displays to resolve the request against.
   */
  void test_prepare(rtsp_stream::launch_session_t &session, const display_device::EnumeratedDeviceList &devices);
#endif
}  // namespace display_selection
