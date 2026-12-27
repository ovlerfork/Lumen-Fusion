/**
 * @file src/platform/macos/gesture_events.h
 * @brief Declarations for trackpad gesture events, which CoreGraphics has no public API for.
 */
#pragma once

// platform includes
#include <ApplicationServices/ApplicationServices.h>

// local includes
#include "src/platform/native_input.h"

namespace platf::macos_input {

  /**
   * @brief Create a pinch or rotate event that AppKit delivers as NSEventTypeMagnify or NSEventTypeRotate.
   *
   * This is the only place that uses undocumented event fields; see the definition for the evidence.
   *
   * @param source Event source, or null for the default.
   * @param gesture Gesture kind.
   * @param phase Gesture phase.
   * @param amount Zoom fraction or counter-clockwise degrees since the previous event.
   * @return Event owned by the caller, or null when CoreGraphics cannot create one.
   */
  CGEventRef create_gesture_event(CGEventSourceRef source, trackpad_gesture_e gesture, gesture_phase_e phase, double amount);

}  // namespace platf::macos_input
