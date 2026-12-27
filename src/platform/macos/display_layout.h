/**
 * @file src/platform/macos/display_layout.h
 * @brief Declarations for rearranging physical displays on macOS.
 */
#pragma once

// standard includes
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

// local includes
#include "src/display_selection.h"

namespace platf {
  /**
   * @brief Position of one display on the desktop.
   */
  struct display_origin_t {
    std::uint32_t id;  ///< CGDirectDisplayID.
    int x;  ///< Horizontal position; the main display is at zero.
    int y;  ///< Vertical position; the main display is at zero.

    /**
     * @brief Compare two positions.
     */
    friend bool operator==(const display_origin_t &, const display_origin_t &) = default;
  };

  /**
   * @brief Move the desktop so that another display becomes the main one.
   *
   * All displays keep their positions relative to each other.
   *
   * @param origins Current positions.
   * @param id Display that should become the main one.
   * @return New positions, or no value when the display is missing or already the main one.
   */
  std::optional<std::vector<display_origin_t>> origins_with_primary(std::vector<display_origin_t> origins, std::uint32_t id);

  /**
   * @brief Create the implementation that rearranges the displays of this Mac.
   *
   * Changes only last as long as this process, so macOS undoes them if Sunshine crashes.
   *
   * @return Display layout control.
   */
  std::shared_ptr<display_selection::physical_layout_t> make_physical_layout();
}  // namespace platf
