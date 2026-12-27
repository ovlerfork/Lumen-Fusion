/**
 * @file src/platform/macos/gesture_events.cpp
 * @brief Definitions for trackpad gesture events, which CoreGraphics has no public API for.
 */
// local includes
#include "gesture_events.h"

namespace platf::macos_input {

  namespace {
    // CGEventTypes.h names neither the gesture event type nor its fields. Evidence for the values below:
    // - Checked: NSEventTypeGesture is 29 in NSEvent.h, and CoreGraphics event types share that numbering.
    // - Checked on macOS 26.5.1: +[NSEvent eventWithCGEvent:] turns these events into NSEventTypeMagnify and
    //   NSEventTypeRotate with the expected phase, magnification and rotation. NativeInputTest repeats this, so a
    //   macOS release that renumbers the fields fails the tests.
    // - From general knowledge, not looked up: the type and phase values are those of Apple's open-source
    //   IOHIDEventTypes.h, and WebKit's test runner and Mac Mouse Fix inject the same events.
    constexpr auto gesture_event_type = static_cast<CGEventType>(29);  ///< NSEventTypeGesture.
    constexpr auto field_hid_type = static_cast<CGEventField>(110);  ///< IOHIDEventType of the gesture.
    constexpr auto field_magnification = static_cast<CGEventField>(113);  ///< Zoom fraction.
    constexpr auto field_rotation = static_cast<CGEventField>(114);  ///< Degrees, counter-clockwise positive.
    constexpr auto field_phase = static_cast<CGEventField>(132);  ///< IOHIDEventPhaseBits.
    constexpr std::int64_t hid_type_rotation = 5;  ///< kIOHIDEventTypeRotation.
    constexpr std::int64_t hid_type_zoom = 8;  ///< kIOHIDEventTypeZoom.
  }  // namespace

  CGEventRef create_gesture_event(CGEventSourceRef source, trackpad_gesture_e gesture, gesture_phase_e phase, double amount) {
    const auto event = CGEventCreate(source);
    if (!event) {
      return nullptr;
    }

    const bool magnify = gesture == trackpad_gesture_e::magnify;
    CGEventSetType(event, gesture_event_type);
    CGEventSetIntegerValueField(event, field_hid_type, magnify ? hid_type_zoom : hid_type_rotation);
    // The wire phases are the IOHIDEventPhaseBits values.
    CGEventSetIntegerValueField(event, field_phase, static_cast<std::int64_t>(phase));
    CGEventSetDoubleValueField(event, magnify ? field_magnification : field_rotation, amount);
    return event;
  }

}  // namespace platf::macos_input
