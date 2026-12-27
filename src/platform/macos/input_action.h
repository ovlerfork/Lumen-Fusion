/**
 * @file src/platform/macos/input_action.h
 * @brief Declarations for keyboard and mouse actions that settings assign to Apple Pencil gestures.
 */
#pragma once

// standard includes
#include <optional>
#include <string_view>
#include <vector>

// platform includes
#include <ApplicationServices/ApplicationServices.h>

namespace platf::macos_input {

  /**
   * @brief Action performed for an Apple Pencil gesture.
   */
  struct input_action_t {
    /**
     * @brief Kinds of actions.
     */
    enum class kind_e {
      none,  ///< Ignore the gesture.
      keys,  ///< Hold a key combination.
      mouse,  ///< Hold a mouse button.
      eraser,  ///< Turn the pen into an eraser.
    };

    kind_e kind = kind_e::none;  ///< Kind of action.
    CGMouseButton button = kCGMouseButtonLeft;  ///< Mouse button for `kind_e::mouse`.
    std::vector<CGKeyCode> keys;  ///< Keys for `kind_e::keys`, in the order they are pressed.
  };

  /**
   * @brief Parse an action setting.
   *
   * Accepts `none`, `eraser`, `left_click`, `right_click`, `middle_click`, or keys joined with `+`, such as
   * `cmd+shift+z`. Case and spaces are ignored. Letters and symbols name positions on a US keyboard.
   *
   * @param text Setting value.
   * @return Parsed action, or std::nullopt when the value is not understood.
   */
  std::optional<input_action_t> parse_input_action(std::string_view text);

  /**
   * @brief Get the modifier flag of a key.
   *
   * @param key macOS virtual key code.
   * @return Modifier flag, or zero for keys that are not modifiers.
   */
  CGEventFlags modifier_flag(CGKeyCode key);

  /**
   * @brief Get the flags macOS sets on every event of a key, such as the function flag of arrow keys.
   *
   * @param key macOS virtual key code.
   * @return Implicit flags.
   */
  CGEventFlags implicit_flags(CGKeyCode key);

}  // namespace platf::macos_input
