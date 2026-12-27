/**
 * @file src/platform/macos/native_input.cpp
 * @brief Definitions for trackpad, pen, touch and text input built from CoreGraphics events.
 */
// standard includes
#include <algorithm>
#include <cmath>
#include <iterator>
#include <numbers>
#include <type_traits>
#include <utility>

// platform includes
#include <Carbon/Carbon.h>
#include <IOKit/hidsystem/IOLLEvent.h>

// lib includes
extern "C" {
#include <moonlight-common-c/src/Limelight.h>
}

// local includes
#include "gesture_events.h"
#include "native_input.h"
#include "src/extended_input_packets.h"

using namespace std::chrono_literals;

namespace platf::macos_input {

  namespace {
    constexpr int wheel_detent = 120;  ///< Wheel units of one mouse wheel detent.
    constexpr double wheel_units_per_point = 5.5;  ///< Wheel units VoidLink sends per point of finger movement.

    constexpr double rotation_threshold = 6.0;  ///< Degrees of rotation that count as deliberate.
    constexpr double maximum_magnification = 4.0;  ///< Largest zoom fraction accepted in one event.
    constexpr double maximum_rotation = 180.0;  ///< Largest rotation in degrees accepted in one event.

    constexpr auto multi_click_time = 500ms;  ///< Longest gap between the clicks of a double click.
    constexpr double multi_click_distance = 6.0;  ///< Longest distance in points between the clicks of a double click.

    constexpr std::size_t maximum_contacts = 10;  ///< Contacts tracked per client; more are ignored.
    constexpr double drag_threshold = 6.0;  ///< Movement in points that turns a press into a scroll or a drag.
    constexpr double pair_threshold = 8.0;  ///< Movement in points that decides between scroll and pinch.
    constexpr auto long_press_time = 500ms;  ///< Time after which a resting contact can right-click or drag.
    constexpr auto pair_tap_time = 350ms;  ///< Longest two-finger tap.

    constexpr int pen_device_id = 1;  ///< Links proximity events to pen events.
    constexpr std::int64_t pen_unique_id = 0x564C50454E;  ///< Arbitrary nonzero serial number of the virtual pen.
    // Qt derives the tool from these vendor types. Known from its source in general, not checked against a release.
    constexpr int stylus_type = 0x0802;  ///< Vendor type that Qt applications recognize as a stylus.
    constexpr int rotation_stylus_type = 0x0804;  ///< Vendor type that Qt applications recognize as a stylus with rotation.
    constexpr double tablet_resolution = 65535.0;  ///< Size of the virtual tablet surface.
    constexpr int pen_capabilities = NX_TABLET_CAPABILITY_DEVICEIDMASK | NX_TABLET_CAPABILITY_ABSXMASK |
                                     NX_TABLET_CAPABILITY_ABSYMASK | NX_TABLET_CAPABILITY_BUTTONSMASK |
                                     NX_TABLET_CAPABILITY_TILTXMASK | NX_TABLET_CAPABILITY_TILTYMASK |
                                     NX_TABLET_CAPABILITY_PRESSUREMASK | NX_TABLET_CAPABILITY_ROTATIONMASK;

    constexpr std::size_t text_limit = 20;  ///< UTF-16 units per keyboard event; some applications ignore more.

    /**
     * @brief Releases a Core Foundation object.
     */
    struct cf_release_t {
      /**
       * @brief Release the object.
       *
       * @param object Object to release.
       */
      void operator()(CFTypeRef object) const {
        CFRelease(object);
      }
    };

    using event_ptr = std::unique_ptr<std::remove_pointer_t<CGEventRef>, cf_release_t>;  ///< Owned event.
    using source_ptr = std::unique_ptr<std::remove_pointer_t<CGEventSourceRef>, cf_release_t>;  ///< Owned event source.

    /**
     * @brief Create a source for pointer events.
     *
     * A source created before the session locks or unlocks stops moving the cursor, so every event gets a new one.
     *
     * @return Source that does not suppress following events.
     */
    source_ptr pointer_source() {
      source_ptr source {CGEventSourceCreate(kCGEventSourceStateHIDSystemState)};
      if (source) {
        CGEventSourceSetLocalEventsSuppressionInterval(source.get(), 0);
      }
      return source;
    }

    /**
     * @brief Convert a normalized position to global display coordinates.
     *
     * @param port Bounds of the streamed display.
     * @param x Normalized horizontal position.
     * @param y Normalized vertical position.
     * @param fallback Result when the position is unknown.
     * @return Position inside the display.
     */
    CGPoint to_point(const touch_port_t &port, float x, float y, CGPoint fallback) {
      if (std::isnan(x) || std::isnan(y) || port.width <= 0 || port.height <= 0) {
        return fallback;
      }
      return {
        port.offset_x + std::min<double>(std::clamp(x, 0.0F, 1.0F) * static_cast<double>(port.width), port.width - 1),
        port.offset_y + std::min<double>(std::clamp(y, 0.0F, 1.0F) * static_cast<double>(port.height), port.height - 1),
      };
    }

    double distance(CGPoint a, CGPoint b) {
      return std::hypot(a.x - b.x, a.y - b.y);
    }

    bool is_high_surrogate(char16_t unit) {
      return (unit & 0xFC00) == 0xD800;
    }

    /**
     * @brief Sink that posts to the window server.
     */
    class posting_sink_t final: public event_sink_t {
    public:
      void post(CGEventTapLocation tap, CGEventRef event) override {
        CGEventPost(tap, event);
      }

      [[nodiscard]] CGPoint cursor() const override {
        const event_ptr event {CGEventCreate(nullptr)};
        return event ? CGEventGetLocation(event.get()) : CGPoint {};
      }
    };
  }  // namespace

  std::unique_ptr<event_sink_t> create_posting_sink() {
    return std::make_unique<posting_sink_t>();
  }

  pen_tilt_t convert_tilt(std::uint16_t rotation, std::uint8_t tilt) {
    if (rotation >= 360 || tilt > 90) {
      return {};
    }

    // The pen leans away from the direction its tip points to. A flat pen would make the projection degenerate.
    constexpr auto radians = std::numbers::pi / 180.0;
    const auto angle = std::min<double>(tilt, 89.0) * radians;
    const auto direction = rotation * radians;
    const auto project = [angle](double component) {
      return std::atan2(component * std::sin(angle), std::cos(angle)) / radians / 90.0;
    };
    return {.x = project(-std::sin(direction)), .y = project(-std::cos(direction))};
  }

  std::u16string take_utf8(std::string &bytes) {
    std::u16string text;
    std::size_t position = 0;
    while (position < bytes.size()) {
      const auto first = static_cast<std::uint8_t>(bytes[position]);
      std::size_t length = 0;
      char32_t character = 0;
      char32_t minimum = 0;
      if (first < 0x80) {
        length = 1;
        character = first;
      } else if ((first & 0xE0) == 0xC0) {
        length = 2;
        character = first & 0x1F;
        minimum = 0x80;
      } else if ((first & 0xF0) == 0xE0) {
        length = 3;
        character = first & 0x0F;
        minimum = 0x800;
      } else if ((first & 0xF8) == 0xF0) {
        length = 4;
        character = first & 0x07;
        minimum = 0x10000;
      } else {
        ++position;
        continue;
      }

      std::size_t used = 1;
      while (used < length && position + used < bytes.size() && (static_cast<std::uint8_t>(bytes[position + used]) & 0xC0) == 0x80) {
        character = character << 6 | (static_cast<std::uint8_t>(bytes[position + used]) & 0x3F);
        ++used;
      }
      if (used < length && position + used == bytes.size()) {
        break;  // More input can complete this character.
      }
      position += used;
      if (used < length || character < minimum || character > 0x10FFFF || (character >= 0xD800 && character < 0xE000)) {
        continue;
      }

      if (character >= 0x10000) {
        text += static_cast<char16_t>(0xD800 + ((character - 0x10000) >> 10));
        text += static_cast<char16_t>(0xDC00 + ((character - 0x10000) & 0x3FF));
      } else {
        text += static_cast<char16_t>(character);
      }
    }
    bytes.erase(0, position);
    return text;
  }

  std::vector<std::u16string> split_text(const std::u16string &text, std::size_t limit) {
    std::vector<std::u16string> chunks;
    const std::unique_ptr<std::remove_pointer_t<CFStringRef>, cf_release_t> string {
      CFStringCreateWithCharacters(kCFAllocatorDefault, reinterpret_cast<const UniChar *>(text.data()), static_cast<CFIndex>(text.size()))
    };
    if (!string) {
      return chunks;
    }

    std::u16string chunk;
    for (std::size_t position = 0; position < text.size();) {
      const auto range = CFStringGetRangeOfComposedCharactersAtIndex(string.get(), static_cast<CFIndex>(position));
      const auto end = std::clamp(static_cast<std::size_t>(range.location + range.length), position + 1, text.size());
      if (!chunk.empty() && chunk.size() + end - position > limit) {
        chunks.push_back(std::exchange(chunk, {}));
      }
      while (position < end) {
        const auto units = is_high_surrogate(text[position]) && position + 1 < end ? 2 : 1;
        if (chunk.size() + units > limit) {
          chunks.push_back(std::exchange(chunk, {}));
        }
        chunk.append(text, position, units);
        position += units;
      }
    }
    if (!chunk.empty()) {
      chunks.push_back(std::move(chunk));
    }
    return chunks;
  }

  quartz_input_t::quartz_input_t(native_input_options_t options, std::unique_ptr<event_sink_t> sink, now_t now):
      options_ {std::move(options)},
      sink_ {std::move(sink)},
      now_ {std::move(now)},
      scroll_ {options_.momentum, [this](const scroll_step_t &step) {
                 post_scroll(step);
               }} {
  }

  quartz_input_t::~quartz_input_t() {
    cancel();
  }

  // Event construction

  void quartz_input_t::post(CGEventTapLocation tap, CGEventRef event) {
    if (event) {
      sink_->post(tap, event);
    }
  }

  void quartz_input_t::post_gesture(trackpad_gesture_e gesture, gesture_phase_e phase, double amount) {
    const auto source = pointer_source();
    const event_ptr event {create_gesture_event(source.get(), gesture, phase, amount)};
    if (event) {
      CGEventSetFlags(event.get(), flags_);
      post(kCGHIDEventTap, event.get());
    }
  }

  void quartz_input_t::post_scroll(const scroll_step_t &step) {
    const auto source = pointer_source();
    const event_ptr event {CGEventCreateScrollWheelEvent(source.get(), kCGScrollEventUnitPixel, 2, step.vertical, step.horizontal)};
    if (event) {
      CGEventSetIntegerValueField(event.get(), kCGScrollWheelEventIsContinuous, 1);
      CGEventSetIntegerValueField(event.get(), kCGScrollWheelEventScrollPhase, step.phase);
      CGEventSetIntegerValueField(event.get(), kCGScrollWheelEventMomentumPhase, step.momentum);
      CGEventSetFlags(event.get(), flags_);
      post(kCGHIDEventTap, event.get());
    }
  }

  void quartz_input_t::post_mouse(CGEventType type, CGMouseButton button, CGPoint point, int clicks, const pen_sample_t *pen) {
    const auto source = pointer_source();
    const event_ptr event {CGEventCreateMouseEvent(source.get(), type, point, button)};
    if (!event) {
      return;
    }

    const auto previous = sink_->cursor();
    CGEventSetIntegerValueField(event.get(), kCGMouseEventClickState, clicks);
    CGEventSetDoubleValueField(event.get(), kCGMouseEventDeltaX, point.x - previous.x);
    CGEventSetDoubleValueField(event.get(), kCGMouseEventDeltaY, point.y - previous.y);
    CGEventSetFlags(event.get(), flags_);

    if (pen) {
      // Keep every point of a stroke.
      CGEventSetFlags(event.get(), flags_ | kCGEventFlagMaskNonCoalesced);
      CGEventSetIntegerValueField(event.get(), kCGMouseEventSubtype, kCGEventMouseSubtypeTabletPoint);
      // NSEvent.pressure reads the mouse field, other consumers read the tablet field.
      CGEventSetDoubleValueField(event.get(), kCGMouseEventPressure, pen->pressure);
      CGEventSetDoubleValueField(event.get(), kCGTabletEventPointPressure, pen->pressure);
      CGEventSetIntegerValueField(event.get(), kCGTabletEventPointX, std::llround(pen->x * tablet_resolution));
      CGEventSetIntegerValueField(event.get(), kCGTabletEventPointY, std::llround(pen->y * tablet_resolution));
      CGEventSetIntegerValueField(event.get(), kCGTabletEventPointZ, std::llround(pen->distance * tablet_resolution));
      CGEventSetIntegerValueField(event.get(), kCGTabletEventPointButtons, (pen_touching_ ? 1 : 0) | (pen_buttons_ & 0x03) << 1);
      CGEventSetDoubleValueField(event.get(), kCGTabletEventTiltX, pen->tilt.x);
      CGEventSetDoubleValueField(event.get(), kCGTabletEventTiltY, pen->tilt.y);
      CGEventSetDoubleValueField(event.get(), kCGTabletEventRotation, pen->roll.value_or(0));
      CGEventSetIntegerValueField(event.get(), kCGTabletEventDeviceID, pen_device_id);
    }
    post(kCGHIDEventTap, event.get());
  }

  void quartz_input_t::post_key(CGKeyCode key, bool pressed, CGEventFlags flags) {
    const source_ptr source {CGEventSourceCreate(kCGEventSourceStatePrivate)};
    const event_ptr event {CGEventCreateKeyboardEvent(source.get(), key, pressed)};
    if (event) {
      if (modifier_flag(key) != 0) {
        CGEventSetType(event.get(), kCGEventFlagsChanged);
      }
      CGEventSetFlags(event.get(), flags | implicit_flags(key));
      post(kCGSessionEventTap, event.get());
    }
  }

  void quartz_input_t::post_text(const std::u16string &chunk) {
    const source_ptr source {CGEventSourceCreate(kCGEventSourceStatePrivate)};
    for (const bool pressed : {true, false}) {
      const event_ptr event {CGEventCreateKeyboardEvent(source.get(), 0, pressed)};
      if (event) {
        CGEventKeyboardSetUnicodeString(event.get(), chunk.size(), reinterpret_cast<const UniChar *>(chunk.data()));
        // A modifier the client still holds must not turn the text into a shortcut.
        CGEventSetFlags(event.get(), 0);
        post(kCGSessionEventTap, event.get());
      }
    }
  }

  // Mouse buttons, shared by the pen, touch contacts and Pencil gestures

  void quartz_input_t::move(CGPoint point, const pen_sample_t *pen) {
    if (buttons_[kCGMouseButtonLeft].holders > 0) {
      post_mouse(kCGEventLeftMouseDragged, kCGMouseButtonLeft, point, buttons_[kCGMouseButtonLeft].clicks, pen);
    } else if (buttons_[kCGMouseButtonRight].holders > 0) {
      post_mouse(kCGEventRightMouseDragged, kCGMouseButtonRight, point, buttons_[kCGMouseButtonRight].clicks, pen);
    } else if (buttons_[kCGMouseButtonCenter].holders > 0) {
      post_mouse(kCGEventOtherMouseDragged, kCGMouseButtonCenter, point, buttons_[kCGMouseButtonCenter].clicks, pen);
    } else {
      post_mouse(kCGEventMouseMoved, kCGMouseButtonLeft, point, 0, pen);
    }
  }

  void quartz_input_t::press(CGMouseButton button, CGPoint point, const pen_sample_t *pen) {
    auto &state = buttons_[button];
    if (state.holders++ > 0) {
      return;
    }

    scroll_.stop();
    const auto now = now_();
    const bool repeated = state.time && now - *state.time <= multi_click_time && distance(state.point, point) <= multi_click_distance;
    state.clicks = repeated ? state.clicks + 1 : 1;
    state.time = now;
    state.point = point;
    constexpr std::array types {kCGEventLeftMouseDown, kCGEventRightMouseDown, kCGEventOtherMouseDown};
    post_mouse(types[button], button, point, state.clicks, pen);
  }

  void quartz_input_t::release(CGMouseButton button, CGPoint point, const pen_sample_t *pen) {
    auto &state = buttons_[button];
    if (state.holders == 0 || --state.holders > 0) {
      return;
    }
    constexpr std::array types {kCGEventLeftMouseUp, kCGEventRightMouseUp, kCGEventOtherMouseUp};
    post_mouse(types[button], button, point, state.clicks, pen);
  }

  void quartz_input_t::set_modifiers(std::uint8_t modifiers) {
    flags_ = 0;
    if (modifiers & held_modifier::shift) {
      flags_ |= kCGEventFlagMaskShift;
    }
    if (modifiers & held_modifier::control) {
      flags_ |= kCGEventFlagMaskControl;
    }
    if (modifiers & held_modifier::alt) {
      flags_ |= kCGEventFlagMaskAlternate;
    }
    if (modifiers & held_modifier::meta) {
      flags_ |= kCGEventFlagMaskCommand;
    }
  }

  // Trackpad

  void quartz_input_t::gesture(trackpad_gesture_e gesture, gesture_phase_e phase, float amount) {
    if (!options_.mouse || !options_.trackpad_gestures) {
      return;
    }

    const bool magnify = gesture == trackpad_gesture_e::magnify;
    auto &state = magnify ? magnify_ : rotate_;
    switch (phase) {
      case gesture_phase_e::begin:
        if (state.open) {
          return;
        }
        state = {.open = true};
        if (magnify) {
          scroll_.stop();
          post_gesture(gesture, phase, 0);
          state.posted = true;
        }
        return;
      case gesture_phase_e::change:
        {
          if (!state.open || !std::isfinite(amount)) {
            return;
          }
          double value = magnify ? std::clamp<double>(amount, -0.99, maximum_magnification) : std::clamp<double>(amount, -maximum_rotation, maximum_rotation);
          if (!state.posted) {
            // Two fingers always turn a little, also while they scroll. Wait until the turn is deliberate.
            state.pending += value;
            if (std::abs(state.pending) < rotation_threshold) {
              return;
            }
            value = state.pending - std::copysign(rotation_threshold, state.pending);
            post_gesture(gesture, gesture_phase_e::begin, 0);
            state.posted = true;
          }
          if (value != 0) {
            post_gesture(gesture, phase, value);
          }
          return;
        }
      case gesture_phase_e::end:
      case gesture_phase_e::cancel:
        if (!state.open) {
          return;
        }
        if (state.posted) {
          post_gesture(gesture, phase, 0);
        }
        state = {};
        // The client ends its gestures when the fingers are lifted, which also ends a scroll made with them.
        if (touch_mode_ != touch_mode_e::scrolling && touch_mode_ != touch_mode_e::panning) {
          scroll_.finish(now_(), phase == gesture_phase_e::end);
        }
        return;
    }
  }

  bool quartz_input_t::scroll(int vertical, int horizontal) {
    if (!options_.mouse) {
      return true;
    }
    if (!scroll_.scrolling() && vertical % wheel_detent == 0 && horizontal % wheel_detent == 0) {
      // A finger rarely starts with exactly a detent, a mouse wheel always does.
      scroll_.stop();
      return false;
    }
    const auto scale = options_.scroll_scale / wheel_units_per_point;
    scroll_.feed(vertical * scale, horizontal * scale, now_(), false);
    return true;
  }

  void quartz_input_t::mouse_activity() {
    scroll_.stop();
  }

  // Pen

  void quartz_input_t::post_proximity(bool enter) {
    const auto source = pointer_source();
    const event_ptr event {CGEventCreate(source.get())};
    if (!event) {
      return;
    }

    CGEventSetType(event.get(), kCGEventTabletProximity);
    CGEventSetLocation(event.get(), pen_point_);
    CGEventSetFlags(event.get(), flags_);
    CGEventSetIntegerValueField(event.get(), kCGTabletProximityEventTabletID, pen_device_id);
    CGEventSetIntegerValueField(event.get(), kCGTabletProximityEventPointerID, pen_device_id);
    CGEventSetIntegerValueField(event.get(), kCGTabletProximityEventDeviceID, pen_device_id);
    CGEventSetIntegerValueField(event.get(), kCGTabletProximityEventSystemTabletID, 0);
    CGEventSetIntegerValueField(event.get(), kCGTabletProximityEventVendorPointerType, pen_sample_.roll ? rotation_stylus_type : stylus_type);
    CGEventSetIntegerValueField(event.get(), kCGTabletProximityEventVendorPointerSerialNumber, pen_device_id);
    CGEventSetIntegerValueField(event.get(), kCGTabletProximityEventVendorUniqueID, pen_unique_id);
    CGEventSetIntegerValueField(event.get(), kCGTabletProximityEventCapabilityMask, pen_capabilities);
    CGEventSetIntegerValueField(event.get(), kCGTabletProximityEventPointerType, pen_eraser_ ? NX_TABLET_POINTER_ERASER : NX_TABLET_POINTER_PEN);
    CGEventSetIntegerValueField(event.get(), kCGTabletProximityEventEnterProximity, enter ? 1 : 0);
    post(kCGHIDEventTap, event.get());
  }

  void quartz_input_t::pen_enter() {
    const bool eraser = client_eraser_ || eraser_override_;
    if (pen_in_range_ && pen_eraser_ == eraser) {
      return;
    }
    if (pen_in_range_) {
      post_proximity(false);
    }
    pen_eraser_ = eraser;
    pen_in_range_ = true;
    post_proximity(true);
  }

  void quartz_input_t::pen_leave() {
    if (!pen_in_range_) {
      return;
    }
    update_pen_buttons(0, pen_point_, pen_sample_);
    post_proximity(false);
    pen_in_range_ = false;
  }

  void quartz_input_t::pen_lift(CGPoint point) {
    if (!pen_touching_) {
      return;
    }
    pen_touching_ = false;
    pen_point_ = point;
    pen_sample_.pressure = 0;
    release(kCGMouseButtonLeft, point, &pen_sample_);
  }

  void quartz_input_t::update_pen_buttons(std::uint8_t buttons, CGPoint point, const pen_sample_t &sample) {
    constexpr std::array mapping {
      std::pair {LI_PEN_BUTTON_PRIMARY, kCGMouseButtonRight},
      std::pair {LI_PEN_BUTTON_SECONDARY, kCGMouseButtonCenter},
    };
    const auto changed = pen_buttons_ ^ buttons;
    pen_buttons_ = buttons;
    for (const auto &[mask, button] : mapping) {
      if (changed & mask) {
        if (buttons & mask) {
          press(button, point, &sample);
        } else {
          release(button, point, &sample);
        }
      }
    }
  }

  void quartz_input_t::set_eraser_override(bool eraser) {
    eraser_override_ = eraser;
    if (pen_in_range_ && !pen_touching_) {
      pen_enter();
    }
  }

  void quartz_input_t::pen(const touch_port_t &port, const pen_input_t &pen) {
    if (!options_.mouse || !options_.pen) {
      return;
    }

    const auto point = to_point(port, pen.x, pen.y, pen_point_);
    const bool contact = pen.eventType == LI_TOUCH_EVENT_DOWN || pen.eventType == LI_TOUCH_EVENT_MOVE;
    const auto update_sample = [&]() {
      const auto value = std::isfinite(pen.pressureOrDistance) ? std::clamp<double>(pen.pressureOrDistance, 0.0, 1.0) : 0.0;
      pen_point_ = point;
      pen_sample_ = {
        .pressure = contact ? value : 0.0,
        .distance = contact ? 0.0 : value,
        .x = std::isnan(pen.x) ? pen_sample_.x : std::clamp<double>(pen.x, 0.0, 1.0),
        .y = std::isnan(pen.y) ? pen_sample_.y : std::clamp<double>(pen.y, 0.0, 1.0),
        .tilt = convert_tilt(pen.rotation, pen.tilt),
        .roll = pen.barrelRoll < 360 ? std::optional<double> {pen.barrelRoll} : std::nullopt,
      };
    };

    switch (pen.eventType) {
      case LI_TOUCH_EVENT_HOVER:
        if (pen_touching_) {
          return;  // A late hover report must not lift the tip.
        }
        client_eraser_ = pen.toolType == LI_TOOL_TYPE_ERASER;
        update_sample();
        pen_hovering_ = true;
        pen_enter();
        update_pen_buttons(pen.penButtons, point, pen_sample_);
        move(point, &pen_sample_);
        return;
      case LI_TOUCH_EVENT_DOWN:
        if (!pen_touching_) {
          cancel_touches();
          client_eraser_ = pen.toolType == LI_TOOL_TYPE_ERASER;
          update_sample();
          pen_enter();
          update_pen_buttons(pen.penButtons, point, pen_sample_);
          pen_touching_ = true;
          press(kCGMouseButtonLeft, point, &pen_sample_);
          return;
        }
        [[fallthrough]];
      case LI_TOUCH_EVENT_MOVE:
        if (pen_touching_) {
          update_sample();
          update_pen_buttons(pen.penButtons, point, pen_sample_);
          move(point, &pen_sample_);
        }
        return;
      case LI_TOUCH_EVENT_BUTTON_ONLY:
        if (pen_in_range_) {
          update_pen_buttons(pen.penButtons, pen_point_, pen_sample_);
        }
        return;
      case LI_TOUCH_EVENT_UP:
      case LI_TOUCH_EVENT_CANCEL:
        if (pen_touching_) {
          pen_lift(point);
          if (!pen_hovering_) {
            pen_leave();
          }
        }
        return;
      case LI_TOUCH_EVENT_HOVER_LEAVE:
        // The client may stop hovering because the tip touched down.
        pen_hovering_ = false;
        if (!pen_touching_) {
          pen_leave();
        }
        return;
      case LI_TOUCH_EVENT_CANCEL_ALL:
        pen_lift(pen_point_);
        pen_hovering_ = false;
        pen_leave();
        return;
      default:
        return;
    }
  }

  // Apple Pencil gestures

  void quartz_input_t::begin_action(const input_action_t &action, CGPoint point) {
    switch (action.kind) {
      using enum input_action_t::kind_e;
      case none:
        return;
      case eraser:
        set_eraser_override(true);
        return;
      case mouse:
        if (options_.mouse) {
          press(action.button, point);
        }
        return;
      case keys:
        if (options_.keyboard) {
          auto flags = flags_;
          for (const auto key : action.keys) {
            flags |= modifier_flag(key);
            post_key(key, true, flags);
          }
        }
        return;
    }
  }

  void quartz_input_t::end_action(const input_action_t &action, CGPoint point) {
    switch (action.kind) {
      using enum input_action_t::kind_e;
      case none:
        return;
      case eraser:
        set_eraser_override(false);
        return;
      case mouse:
        if (options_.mouse) {
          release(action.button, point);
        }
        return;
      case keys:
        if (options_.keyboard) {
          auto held = flags_;
          for (const auto key : action.keys) {
            held |= modifier_flag(key);
          }
          for (auto key = action.keys.rbegin(); key != action.keys.rend(); ++key) {
            held &= ~modifier_flag(*key) | flags_;
            post_key(*key, false, held);
          }
        }
        return;
    }
  }

  void quartz_input_t::pencil_gesture(const touch_port_t &port, pencil_event_e event, float x, float y) {
    const auto point = to_point(port, x, y, pen_in_range_ ? pen_point_ : sink_->cursor());
    switch (event) {
      using enum pencil_event_e;
      case double_tap:
        if (options_.double_tap.kind == input_action_t::kind_e::eraser) {
          set_eraser_override(!eraser_override_);
        } else {
          begin_action(options_.double_tap, point);
          end_action(options_.double_tap, point);
        }
        return;
      case squeeze_begin:
        if (!squeezing_) {
          squeezing_ = true;
          begin_action(options_.squeeze, point);
        }
        return;
      case squeeze_change:
        return;
      case squeeze_end:
      case squeeze_cancel:
        if (squeezing_) {
          squeezing_ = false;
          end_action(options_.squeeze, point);
        }
        return;
    }
  }

  // Touch

  CGPoint quartz_input_t::pair_center() const {
    return {(contacts_[0].point.x + contacts_[1].point.x) / 2, (contacts_[0].point.y + contacts_[1].point.y) / 2};
  }

  double quartz_input_t::pair_distance() const {
    return distance(contacts_[0].point, contacts_[1].point);
  }

  void quartz_input_t::touch(const touch_port_t &port, const touch_input_t &touch) {
    if (!options_.mouse || !options_.touch) {
      return;
    }

    const auto contact = std::ranges::find(contacts_, touch.pointerId, &contact_t::id);
    const auto point = to_point(port, touch.x, touch.y, contact != contacts_.end() ? contact->point : CGPoint {});
    switch (touch.eventType) {
      case LI_TOUCH_EVENT_DOWN:
        // The palm rests on the screen while the pen draws.
        if (!pen_touching_ && !std::isnan(touch.x) && !std::isnan(touch.y)) {
          touch_down(touch.pointerId, point);
        }
        return;
      case LI_TOUCH_EVENT_MOVE:
        touch_move(touch.pointerId, point);
        return;
      case LI_TOUCH_EVENT_UP:
        touch_up(touch.pointerId, point, false);
        return;
      case LI_TOUCH_EVENT_CANCEL:
        touch_up(touch.pointerId, point, true);
        return;
      case LI_TOUCH_EVENT_CANCEL_ALL:
        cancel_touches();
        return;
      default:
        return;
    }
  }

  void quartz_input_t::touch_down(std::uint32_t id, CGPoint point) {
    if (const auto contact = std::ranges::find(contacts_, id, &contact_t::id); contact != contacts_.end()) {
      touch_up(id, contact->point, true);
    }
    if (contacts_.size() >= maximum_contacts) {
      return;
    }

    contacts_.push_back({.id = id, .start = point, .point = point});
    if (touch_mode_ == touch_mode_e::idle) {
      // Hold the click back: movement or a second finger may turn it into a scroll or a pinch.
      caught_scroll_ = scroll_.deadline().has_value();
      scroll_.stop();
      touch_mode_ = touch_mode_e::pressing;
      touch_time_ = now_();
      move(point);
    } else if (contacts_.size() == 2 && touch_mode_ != touch_mode_e::done) {
      if (touch_mode_ == touch_mode_e::dragging) {
        release(kCGMouseButtonLeft, contacts_[0].point);
      } else if (touch_mode_ == touch_mode_e::panning) {
        scroll_.finish(now_(), false);
      } else if (touch_mode_ == touch_mode_e::pressing) {
        // Only two fingers that land together can be a two-finger tap.
        touch_time_ = now_();
      }
      touch_mode_ = touch_mode_e::pair;
      pair_center_ = pair_center();
      pair_distance_ = pair_distance();
    }
  }

  void quartz_input_t::start_pair() {
    const auto center = pair_center();
    const auto spread = pair_distance();
    const auto travel = distance(center, pair_center_);
    const auto stretch = std::abs(spread - pair_distance_);
    if (std::max(travel, stretch) < pair_threshold) {
      return;
    }

    if (stretch > travel && options_.trackpad_gestures) {
      touch_mode_ = touch_mode_e::pinching;
      post_gesture(trackpad_gesture_e::magnify, gesture_phase_e::begin, 0);
    } else {
      touch_mode_ = touch_mode_e::scrolling;
    }
  }

  void quartz_input_t::touch_move(std::uint32_t id, CGPoint point) {
    const auto contact = std::ranges::find(contacts_, id, &contact_t::id);
    if (contact == contacts_.end()) {
      return;
    }
    contact->point = point;
    const auto index = std::distance(contacts_.begin(), contact);

    if (distance(contact->start, point) >= drag_threshold) {
      if (touch_mode_ == touch_mode_e::pressing) {
        touch_mode_ = touch_mode_e::panning;
        pan_point_ = contact->start;
      } else if (touch_mode_ == touch_mode_e::held) {
        touch_mode_ = touch_mode_e::dragging;
        press(kCGMouseButtonLeft, contact->start);
      }
    }
    if (touch_mode_ == touch_mode_e::panning) {
      scroll_.feed((point.y - pan_point_.y) * options_.scroll_scale, (point.x - pan_point_.x) * options_.scroll_scale, now_(), true);
      pan_point_ = point;
      return;
    }
    if (touch_mode_ == touch_mode_e::dragging) {
      if (index == 0) {
        move(point);
      }
      return;
    }
    if (index > 1) {
      return;
    }

    if (touch_mode_ == touch_mode_e::pair) {
      start_pair();
    }
    if (touch_mode_ == touch_mode_e::scrolling) {
      const auto center = pair_center();
      scroll_.feed((center.y - pair_center_.y) * options_.scroll_scale, (center.x - pair_center_.x) * options_.scroll_scale, now_(), true);
      pair_center_ = center;
    } else if (touch_mode_ == touch_mode_e::pinching) {
      const auto spread = pair_distance();
      if (pair_distance_ >= 1 && spread != pair_distance_) {
        post_gesture(trackpad_gesture_e::magnify, gesture_phase_e::change, std::clamp((spread - pair_distance_) / pair_distance_, -0.99, maximum_magnification));
      }
      pair_distance_ = spread;
    }
  }

  void quartz_input_t::touch_up(std::uint32_t id, CGPoint point, bool cancelled) {
    const auto contact = std::ranges::find(contacts_, id, &contact_t::id);
    if (contact == contacts_.end()) {
      return;
    }
    const auto start = contact->start;
    const auto index = std::distance(contacts_.begin(), contact);
    contacts_.erase(contact);

    if (index < 2) {
      switch (touch_mode_) {
        using enum touch_mode_e;
        case pressing:
          if (!cancelled && !caught_scroll_) {
            press(kCGMouseButtonLeft, start);
            release(kCGMouseButtonLeft, start);
          }
          touch_mode_ = done;
          break;
        case panning:
          scroll_.finish(now_(), !cancelled);
          touch_mode_ = done;
          break;
        case held:
          if (!cancelled) {
            press(kCGMouseButtonRight, start);
            release(kCGMouseButtonRight, start);
          }
          touch_mode_ = done;
          break;
        case dragging:
          if (index == 0) {
            release(kCGMouseButtonLeft, point);
            touch_mode_ = done;
          }
          break;
        case pair:
          touch_mode_ = !cancelled && now_() - touch_time_ <= pair_tap_time ? pair_tap : done;
          break;
        case pair_tap:
          if (!cancelled && contacts_.empty() && now_() - touch_time_ <= pair_tap_time) {
            press(kCGMouseButtonRight, pair_center_);
            release(kCGMouseButtonRight, pair_center_);
          }
          touch_mode_ = done;
          break;
        case scrolling:
          scroll_.finish(now_(), !cancelled);
          touch_mode_ = done;
          break;
        case pinching:
          post_gesture(trackpad_gesture_e::magnify, cancelled ? gesture_phase_e::cancel : gesture_phase_e::end, 0);
          touch_mode_ = done;
          break;
        case idle:
        case done:
          break;
      }
    }
    if (contacts_.empty()) {
      touch_mode_ = touch_mode_e::idle;
    }
  }

  void quartz_input_t::cancel_touches() {
    while (!contacts_.empty()) {
      touch_up(contacts_.back().id, contacts_.back().point, true);
    }
  }

  // Text

  void quartz_input_t::text(std::string_view utf8) {
    if (!options_.keyboard) {
      return;
    }

    partial_text_ += utf8;
    const auto text = take_utf8(partial_text_);
    std::u16string run;
    const auto flush = [&]() {
      for (const auto &chunk : split_text(run, text_limit)) {
        post_text(chunk);
      }
      run.clear();
    };
    for (std::size_t index = 0; index < text.size(); ++index) {
      const auto unit = text[index];
      if (unit == u'\n' && index > 0 && text[index - 1] == u'\r') {
        continue;
      }
      if (unit == u'\r' || unit == u'\n' || unit == u'\t') {
        flush();
        const auto key = static_cast<CGKeyCode>(unit == u'\t' ? kVK_Tab : kVK_Return);
        post_key(key, true, 0);
        post_key(key, false, 0);
      } else {
        run += unit;
      }
    }
    flush();
  }

  // Lifecycle

  bool quartz_input_t::holds_left_button() const {
    return buttons_[kCGMouseButtonLeft].holders > 0;
  }

  std::optional<quartz_input_t::clock::time_point> quartz_input_t::deadline() const {
    auto next = scroll_.deadline();
    if (touch_mode_ == touch_mode_e::pressing) {
      const auto long_press = touch_time_ + long_press_time;
      next = next ? std::min(*next, long_press) : long_press;
    }
    return next;
  }

  void quartz_input_t::tick() {
    const auto now = now_();
    scroll_.tick(now);
    if (touch_mode_ == touch_mode_e::pressing && now - touch_time_ >= long_press_time) {
      touch_mode_ = touch_mode_e::held;
    }
  }

  void quartz_input_t::cancel() {
    flags_ = 0;
    if (squeezing_) {
      squeezing_ = false;
      end_action(options_.squeeze, pen_in_range_ ? pen_point_ : sink_->cursor());
    }
    cancel_touches();
    pen_lift(pen_point_);
    pen_leave();
    pen_hovering_ = false;
    eraser_override_ = false;
    for (const auto gesture : {trackpad_gesture_e::magnify, trackpad_gesture_e::rotate}) {
      auto &state = gesture == trackpad_gesture_e::magnify ? magnify_ : rotate_;
      if (state.posted) {
        post_gesture(gesture, gesture_phase_e::cancel, 0);
      }
      state = {};
    }
    scroll_.stop();
    partial_text_.clear();
  }

}  // namespace platf::macos_input
