/**
 * @file src/platform/macos/virtual_display.h
 * @brief Declarations for the CGVirtualDisplay helper lifecycle on macOS.
 *
 * The display is owned by a `vd_helper` child process. Calls are serialized; every function
 * except `id()` can block while the helper starts, answers a command, or stops.
 */
#pragma once

// standard includes
#include <cstdint>
#include <string>

namespace platf::virtual_display {
  /**
   * @brief Create the virtual display, or reuse the live one, and apply a layout.
   *
   * A live helper with the same mode keeps its display ID. A changed mode replaces the helper, so
   * the display ID changes and a running capture has to reinitialize. A helper that is alive but
   * temporarily not visible returns 0 without losing ownership; retry the same mode to resume it.
   *
   * @param width Display width in pixels.
   * @param height Display height in pixels.
   * @param fps Refresh rate in Hz.
   * @param layout One of "extend", "primary", "mirror" or "system". "system" leaves the arrangement
   *               to the configuration WindowServer saved. "mirror" is refused on virtual Macs.
   * @return CGDirectDisplayID of the display, or 0 on failure.
   */
  std::uint32_t ensure(int width, int height, int fps, const std::string &layout);

  /**
   * @brief Change the layout without replacing the helper or the display ID.
   *
   * A "mirror" request succeeds only after the helper observed the mirror set. The arrangement the
   * helper changed is restored when the display is released.
   *
   * @param layout One of "extend", "primary", "mirror" or "system".
   * @param local_main_id Local display that should become main, or 0 for the original main display.
   * @return True when the helper acknowledged the layout.
   */
  bool apply_layout(const std::string &layout, std::uint32_t local_main_id);

  /**
   * @brief Release the virtual display and wait for the helper to restore the local layout.
   */
  void destroy();

  /**
   * @brief Get the owned display ID, including while the display is temporarily invisible.
   *
   * @return CGDirectDisplayID, or 0 when no helper is alive.
   */
  std::uint32_t id();

  /**
   * @brief Get the display that capture should target.
   *
   * A mirror slave cannot be captured, so this resolves to the mirror master in that case.
   *
   * @return Capturable CGDirectDisplayID, or 0 when no virtual display is visible.
   */
  std::uint32_t target_id();
}  // namespace platf::virtual_display
