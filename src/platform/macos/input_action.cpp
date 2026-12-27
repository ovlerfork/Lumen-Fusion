/**
 * @file src/platform/macos/input_action.cpp
 * @brief Definitions for keyboard and mouse actions that settings assign to Apple Pencil gestures.
 */
// standard includes
#include <algorithm>
#include <iterator>
#include <string>

// platform includes
#include <Carbon/Carbon.h>

// local includes
#include "input_action.h"

using namespace std::literals;

namespace platf::macos_input {

  namespace {
    /**
     * @brief Name of a key in settings.
     */
    struct key_name_t {
      std::string_view name;  ///< Lower-case name.
      int key;  ///< macOS virtual key code.
    };

    constexpr key_name_t key_names[] {
      {"cmd"sv, kVK_Command},
      {"command"sv, kVK_Command},
      {"shift"sv, kVK_Shift},
      {"ctrl"sv, kVK_Control},
      {"control"sv, kVK_Control},
      {"alt"sv, kVK_Option},
      {"option"sv, kVK_Option},
      {"space"sv, kVK_Space},
      {"tab"sv, kVK_Tab},
      {"enter"sv, kVK_Return},
      {"return"sv, kVK_Return},
      {"esc"sv, kVK_Escape},
      {"escape"sv, kVK_Escape},
      {"backspace"sv, kVK_Delete},
      {"delete"sv, kVK_Delete},
      {"forward_delete"sv, kVK_ForwardDelete},
      {"left"sv, kVK_LeftArrow},
      {"right"sv, kVK_RightArrow},
      {"up"sv, kVK_UpArrow},
      {"down"sv, kVK_DownArrow},
      {"home"sv, kVK_Home},
      {"end"sv, kVK_End},
      {"pageup"sv, kVK_PageUp},
      {"pagedown"sv, kVK_PageDown},
      {"f1"sv, kVK_F1},
      {"f2"sv, kVK_F2},
      {"f3"sv, kVK_F3},
      {"f4"sv, kVK_F4},
      {"f5"sv, kVK_F5},
      {"f6"sv, kVK_F6},
      {"f7"sv, kVK_F7},
      {"f8"sv, kVK_F8},
      {"f9"sv, kVK_F9},
      {"f10"sv, kVK_F10},
      {"f11"sv, kVK_F11},
      {"f12"sv, kVK_F12},
      {"a"sv, kVK_ANSI_A},
      {"b"sv, kVK_ANSI_B},
      {"c"sv, kVK_ANSI_C},
      {"d"sv, kVK_ANSI_D},
      {"e"sv, kVK_ANSI_E},
      {"f"sv, kVK_ANSI_F},
      {"g"sv, kVK_ANSI_G},
      {"h"sv, kVK_ANSI_H},
      {"i"sv, kVK_ANSI_I},
      {"j"sv, kVK_ANSI_J},
      {"k"sv, kVK_ANSI_K},
      {"l"sv, kVK_ANSI_L},
      {"m"sv, kVK_ANSI_M},
      {"n"sv, kVK_ANSI_N},
      {"o"sv, kVK_ANSI_O},
      {"p"sv, kVK_ANSI_P},
      {"q"sv, kVK_ANSI_Q},
      {"r"sv, kVK_ANSI_R},
      {"s"sv, kVK_ANSI_S},
      {"t"sv, kVK_ANSI_T},
      {"u"sv, kVK_ANSI_U},
      {"v"sv, kVK_ANSI_V},
      {"w"sv, kVK_ANSI_W},
      {"x"sv, kVK_ANSI_X},
      {"y"sv, kVK_ANSI_Y},
      {"z"sv, kVK_ANSI_Z},
      {"0"sv, kVK_ANSI_0},
      {"1"sv, kVK_ANSI_1},
      {"2"sv, kVK_ANSI_2},
      {"3"sv, kVK_ANSI_3},
      {"4"sv, kVK_ANSI_4},
      {"5"sv, kVK_ANSI_5},
      {"6"sv, kVK_ANSI_6},
      {"7"sv, kVK_ANSI_7},
      {"8"sv, kVK_ANSI_8},
      {"9"sv, kVK_ANSI_9},
      {"["sv, kVK_ANSI_LeftBracket},
      {"]"sv, kVK_ANSI_RightBracket},
      {"-"sv, kVK_ANSI_Minus},
      {"="sv, kVK_ANSI_Equal},
      {","sv, kVK_ANSI_Comma},
      {"."sv, kVK_ANSI_Period},
      {"/"sv, kVK_ANSI_Slash},
      {";"sv, kVK_ANSI_Semicolon},
      {"'"sv, kVK_ANSI_Quote},
      {"`"sv, kVK_ANSI_Grave},
      {"\\"sv, kVK_ANSI_Backslash},
    };
  }  // namespace

  std::optional<input_action_t> parse_input_action(std::string_view text) {
    using enum input_action_t::kind_e;

    std::string value;
    for (const char character : text) {
      if (character != ' ' && character != '\t') {
        value += character >= 'A' && character <= 'Z' ? static_cast<char>(character - 'A' + 'a') : character;
      }
    }

    if (value.empty() || value == "none") {
      return input_action_t {};
    }
    if (value == "eraser") {
      return input_action_t {.kind = eraser};
    }
    if (value == "left_click") {
      return input_action_t {.kind = mouse, .button = kCGMouseButtonLeft};
    }
    if (value == "right_click") {
      return input_action_t {.kind = mouse, .button = kCGMouseButtonRight};
    }
    if (value == "middle_click") {
      return input_action_t {.kind = mouse, .button = kCGMouseButtonCenter};
    }

    input_action_t action {.kind = keys};
    for (std::size_t begin = 0; begin <= value.size();) {
      const auto end = std::min(value.find('+', begin), value.size());
      const auto name = std::string_view {value}.substr(begin, end - begin);
      const auto match = std::ranges::find(key_names, name, &key_name_t::name);
      if (match == std::end(key_names)) {
        return std::nullopt;
      }
      const auto key = static_cast<CGKeyCode>(match->key);
      if (std::ranges::find(action.keys, key) != action.keys.end()) {
        return std::nullopt;
      }
      action.keys.push_back(key);
      begin = end + 1;
    }

    // Press modifiers first, so `z+cmd` works like `cmd+z`.
    std::ranges::stable_partition(action.keys, [](CGKeyCode key) {
      return modifier_flag(key) != 0;
    });
    return action;
  }

  CGEventFlags modifier_flag(CGKeyCode key) {
    switch (key) {
      case kVK_Command:
        return kCGEventFlagMaskCommand;
      case kVK_Shift:
        return kCGEventFlagMaskShift;
      case kVK_Control:
        return kCGEventFlagMaskControl;
      case kVK_Option:
        return kCGEventFlagMaskAlternate;
      default:
        return 0;
    }
  }

  CGEventFlags implicit_flags(CGKeyCode key) {
    switch (key) {
      case kVK_LeftArrow:
      case kVK_RightArrow:
      case kVK_UpArrow:
      case kVK_DownArrow:
        return kCGEventFlagMaskNumericPad | kCGEventFlagMaskSecondaryFn;
      case kVK_Home:
      case kVK_End:
      case kVK_PageUp:
      case kVK_PageDown:
      case kVK_ForwardDelete:
      case kVK_F1:
      case kVK_F2:
      case kVK_F3:
      case kVK_F4:
      case kVK_F5:
      case kVK_F6:
      case kVK_F7:
      case kVK_F8:
      case kVK_F9:
      case kVK_F10:
      case kVK_F11:
      case kVK_F12:
        return kCGEventFlagMaskSecondaryFn;
      default:
        return 0;
    }
  }

}  // namespace platf::macos_input
