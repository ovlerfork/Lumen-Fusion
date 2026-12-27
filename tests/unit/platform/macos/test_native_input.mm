/**
 * @file tests/unit/platform/macos/test_native_input.mm
 * @brief Tests for trackpad, pen, touch and text input on macOS. Events are recorded and never posted.
 */

// test includes
#include "../../../tests_common.h"

// standard includes
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

// platform includes
#import <AppKit/AppKit.h>
#include <Carbon/Carbon.h>

// lib includes
extern "C" {
#include <moonlight-common-c/src/Input.h>
#include <moonlight-common-c/src/Limelight.h>
}

// local includes
#include "src/config.h"
#include "src/extended_input_packets.h"
#include "src/globals.h"
#include "src/input.h"
#include "src/platform/macos/gesture_events.h"
#include "src/platform/macos/native_input.h"
#include "src/platform/virtualhid_input.h"
#include "src/utility.h"

using namespace std::chrono_literals;
using namespace std::literals;
using namespace platf;
using namespace platf::macos_input;

namespace {
  constexpr float nan_value = std::numeric_limits<float>::quiet_NaN();
  constexpr float infinity = std::numeric_limits<float>::infinity();

  /**
   * @brief Recorded event.
   */
  struct recorded_t {
    std::shared_ptr<std::remove_pointer_t<CGEventRef>> event;  ///< Copy of the event.
    CGEventTapLocation tap;  ///< Place it would have been posted to.

    [[nodiscard]] CGEventType type() const {
      return CGEventGetType(event.get());
    }

    [[nodiscard]] CGPoint point() const {
      return CGEventGetLocation(event.get());
    }

    [[nodiscard]] std::int64_t integer(CGEventField field) const {
      return CGEventGetIntegerValueField(event.get(), field);
    }

    [[nodiscard]] double real(CGEventField field) const {
      return CGEventGetDoubleValueField(event.get(), field);
    }

    [[nodiscard]] NSEvent *appkit() const {
      return [NSEvent eventWithCGEvent:event.get()];
    }

    [[nodiscard]] std::u16string text() const {
      UniChar buffer[64];
      UniCharCount length = 0;
      CGEventKeyboardGetUnicodeString(event.get(), 64, &length, buffer);
      return {reinterpret_cast<const char16_t *>(buffer), length};
    }
  };

  /**
   * @brief Events and cursor position shared between a test and its sink.
   */
  struct log_t {
    std::vector<recorded_t> events;  ///< Recorded events.
    CGPoint cursor {10, 20};  ///< Simulated cursor.
    native_input_t::clock::time_point now {1h};  ///< Simulated time.

    /**
     * @brief Get and clear the recorded events.
     *
     * @return Recorded events.
     */
    std::vector<recorded_t> take() {
      return std::exchange(events, {});
    }

    /**
     * @brief Get the types of the recorded events and clear them.
     *
     * @return Event types.
     */
    std::vector<int> take_types() {
      std::vector<int> types;
      for (const auto &event : take()) {
        types.push_back(event.type());
      }
      return types;
    }
  };

  /**
   * @brief Sink that records events.
   */
  class recording_sink_t: public event_sink_t {
  public:
    explicit recording_sink_t(std::shared_ptr<log_t> log):
        log_ {std::move(log)} {
    }

    void post(CGEventTapLocation tap, CGEventRef event) override {
      log_->events.push_back({{CGEventCreateCopy(event), CFRelease}, tap});
      switch (CGEventGetType(event)) {
        case kCGEventMouseMoved:
        case kCGEventLeftMouseDown:
        case kCGEventLeftMouseUp:
        case kCGEventLeftMouseDragged:
          log_->cursor = CGEventGetLocation(event);
          break;
        default:
          break;
      }
    }

    [[nodiscard]] CGPoint cursor() const override {
      return log_->cursor;
    }

  private:
    std::shared_ptr<log_t> log_;  ///< Destination of events.
  };

  std::unique_ptr<quartz_input_t> make_input(const std::shared_ptr<log_t> &log, native_input_options_t options = {}) {
    return std::make_unique<quartz_input_t>(std::move(options), std::make_unique<recording_sink_t>(log), [log]() {
      return log->now;
    });
  }

  /**
   * @brief Fixture with a recording input and a display that does not start at the origin.
   */
  class NativeInputTest: public ::testing::Test {
  protected:
    touch_port_t port {.offset_x = 100, .offset_y = -50, .width = 1000, .height = 500, .logical_width = 1000, .logical_height = 500};  ///< Streamed display.
    std::shared_ptr<log_t> log = std::make_shared<log_t>();  ///< Recorded events.
    std::unique_ptr<quartz_input_t> input = make_input(log);  ///< Input under test.

    void use(native_input_options_t options) {
      input = make_input(log, std::move(options));
      log->events.clear();
    }

    void pen(int event, float x, float y, float pressure = 0.5F, std::uint8_t buttons = 0, std::uint8_t tool = LI_TOOL_TYPE_PEN) {
      input->pen(port, {.eventType = static_cast<std::uint8_t>(event), .toolType = tool, .penButtons = buttons, .tilt = 30, .rotation = 90, .x = x, .y = y, .pressureOrDistance = pressure, .barrelRoll = 45});
    }

    void touch(int event, std::uint32_t id, float x, float y) {
      input->touch(port, {.eventType = static_cast<std::uint8_t>(event), .rotation = LI_ROT_UNKNOWN, .pointerId = id, .x = x, .y = y, .pressureOrDistance = 1});
    }

    void run_until_idle() {
      for (int step = 0; step < 5000; ++step) {
        const auto deadline = input->deadline();
        if (!deadline) {
          return;
        }
        log->now = std::max(log->now, *deadline);
        input->tick();
      }
      FAIL() << "native input never became idle";
    }
  };

  using types_t = std::vector<int>;
  constexpr int gesture_type = NSEventTypeGesture;

  void expect_point(CGPoint point, double x, double y) {
    EXPECT_NEAR(point.x, x, 0.01);
    EXPECT_NEAR(point.y, y, 0.01);
  }
}  // namespace

// Undocumented gesture events, as AppKit understands them

TEST_F(NativeInputTest, AppKitDecodesGestureEvents) {
  const std::pair<gesture_phase_e, NSEventPhase> phases[] {
    {gesture_phase_e::begin, NSEventPhaseBegan},
    {gesture_phase_e::change, NSEventPhaseChanged},
    {gesture_phase_e::end, NSEventPhaseEnded},
    {gesture_phase_e::cancel, NSEventPhaseCancelled},
  };
  for (const auto &[phase, expected] : phases) {
    const auto magnify = create_gesture_event(nullptr, trackpad_gesture_e::magnify, phase, 0.1);
    NSEvent *event = [NSEvent eventWithCGEvent:magnify];
    EXPECT_EQ(event.type, NSEventTypeMagnify);
    EXPECT_EQ(event.phase, expected);
    EXPECT_NEAR(event.magnification, 0.1, 1e-6);
    CFRelease(magnify);

    const auto rotate = create_gesture_event(nullptr, trackpad_gesture_e::rotate, phase, -1.5);
    event = [NSEvent eventWithCGEvent:rotate];
    EXPECT_EQ(event.type, NSEventTypeRotate);
    EXPECT_EQ(event.phase, expected);
    EXPECT_NEAR(event.rotation, -1.5, 1e-6);
    CFRelease(rotate);
  }
}

TEST_F(NativeInputTest, MagnifyFollowsPhases) {
  using enum gesture_phase_e;
  constexpr auto magnify = trackpad_gesture_e::magnify;
  input->gesture(magnify, change, 0.1F);
  input->gesture(magnify, end, 0);
  EXPECT_TRUE(log->events.empty());

  input->gesture(magnify, begin, 0);
  input->gesture(magnify, begin, 0);
  input->gesture(magnify, change, 0.1F);
  input->gesture(magnify, change, nan_value);
  input->gesture(magnify, change, infinity);
  input->gesture(magnify, change, -50.0F);
  input->gesture(magnify, end, 0);
  const auto events = log->take();
  ASSERT_EQ(events.size(), 4U);
  EXPECT_EQ(events[0].appkit().phase, NSEventPhaseBegan);
  EXPECT_NEAR(events[1].appkit().magnification, 0.1, 1e-6);
  EXPECT_NEAR(events[2].appkit().magnification, -0.99, 1e-6);
  EXPECT_EQ(events[3].appkit().phase, NSEventPhaseEnded);
}

TEST_F(NativeInputTest, RotationStartsWhenDeliberate) {
  using enum gesture_phase_e;
  constexpr auto rotate = trackpad_gesture_e::rotate;
  input->gesture(rotate, begin, 0);
  input->gesture(rotate, change, 2);
  input->gesture(rotate, change, -3);
  input->gesture(rotate, end, 0);
  EXPECT_TRUE(log->events.empty());

  input->gesture(rotate, begin, 0);
  input->gesture(rotate, change, -4);
  input->gesture(rotate, change, -4);
  input->gesture(rotate, change, -1.5F);
  input->gesture(rotate, cancel, 0);
  const auto events = log->take();
  ASSERT_EQ(events.size(), 4U);
  EXPECT_EQ(events[0].appkit().type, NSEventTypeRotate);
  EXPECT_EQ(events[0].appkit().phase, NSEventPhaseBegan);
  EXPECT_NEAR(events[1].appkit().rotation, -2, 1e-6);
  EXPECT_NEAR(events[2].appkit().rotation, -1.5, 1e-6);
  EXPECT_EQ(events[3].appkit().phase, NSEventPhaseCancelled);
}

TEST_F(NativeInputTest, DisabledGesturesPostNothing) {
  use({.trackpad_gestures = false});
  input->gesture(trackpad_gesture_e::magnify, gesture_phase_e::begin, 0);
  input->gesture(trackpad_gesture_e::magnify, gesture_phase_e::change, 0.5F);
  EXPECT_TRUE(log->events.empty());
}

// Scrolling

TEST_F(NativeInputTest, ScrollTracksFingersAndKeepsFractions) {
  // 5.5 units are one point of finger movement.
  EXPECT_TRUE(input->scroll(11, 0));
  EXPECT_TRUE(input->scroll(3, 0));
  EXPECT_TRUE(input->scroll(3, 0));
  EXPECT_TRUE(input->scroll(0, -55));
  auto events = log->take();
  ASSERT_EQ(events.size(), 3U);
  EXPECT_EQ(events[0].type(), kCGEventScrollWheel);
  EXPECT_EQ(events[0].appkit().phase, NSEventPhaseBegan);
  EXPECT_TRUE(events[0].appkit().hasPreciseScrollingDeltas);
  EXPECT_EQ(events[0].appkit().scrollingDeltaY, 2);
  EXPECT_EQ(events[1].appkit().phase, NSEventPhaseChanged);
  EXPECT_EQ(events[1].appkit().scrollingDeltaY, 1);
  EXPECT_EQ(events[2].appkit().scrollingDeltaX, -10);
}

TEST_F(NativeInputTest, ScrollScaleApplies) {
  use({.scroll_scale = 2.0});
  input->scroll(55, 0);
  EXPECT_EQ(log->take().front().appkit().scrollingDeltaY, 20);
}

TEST_F(NativeInputTest, WheelDetentsUseTheRegularPath) {
  EXPECT_FALSE(input->scroll(120, 0));
  EXPECT_FALSE(input->scroll(0, -240));
  EXPECT_TRUE(log->events.empty());

  input->scroll(50, 0);
  EXPECT_TRUE(input->scroll(120, 0)) << "a running gesture keeps every distance";
}

TEST_F(NativeInputTest, FlickCoastsAndSlowsDown) {
  for (int step = 0; step < 6; ++step) {
    input->scroll(110, 0);
    log->now += 16ms;
  }
  log->take();
  run_until_idle();

  const auto events = log->take();
  ASSERT_GT(events.size(), 10U);
  EXPECT_EQ(events[0].appkit().phase, NSEventPhaseEnded);
  EXPECT_EQ(events[1].appkit().momentumPhase, NSEventPhaseBegan);
  EXPECT_EQ(events[2].appkit().momentumPhase, NSEventPhaseChanged);
  EXPECT_EQ(events.back().appkit().momentumPhase, NSEventPhaseEnded);
  double total = 0;
  for (std::size_t index = 1; index < events.size(); ++index) {
    EXPECT_EQ(events[index].appkit().phase, NSEventPhaseNone);
    EXPECT_GE(events[index].appkit().scrollingDeltaY, 0);
    total += events[index].appkit().scrollingDeltaY;
  }
  // 20 points per 16 ms decay to a total of speed times time constant.
  EXPECT_NEAR(total, 1250 * 0.325, 15);
}

TEST_F(NativeInputTest, SlowScrollAndDisabledMomentumDoNotCoast) {
  for (int step = 0; step < 6; ++step) {
    input->scroll(6, 0);
    log->now += 16ms;
  }
  log->take();
  run_until_idle();
  ASSERT_EQ(log->events.size(), 1U);
  EXPECT_EQ(log->take().front().appkit().phase, NSEventPhaseEnded);

  use({.momentum = false});
  for (int step = 0; step < 6; ++step) {
    input->scroll(110, 0);
    log->now += 16ms;
  }
  log->take();
  run_until_idle();
  EXPECT_EQ(log->events.size(), 1U);
}

TEST_F(NativeInputTest, MouseAndNewScrollStopCoasting) {
  const auto flick = [&]() {
    for (int step = 0; step < 6; ++step) {
      input->scroll(110, 0);
      log->now += 16ms;
    }
    log->now = *input->deadline();
    input->tick();
    log->take();
  };
  flick();
  input->mouse_activity();
  auto events = log->take();
  ASSERT_EQ(events.size(), 1U);
  EXPECT_EQ(events[0].appkit().momentumPhase, NSEventPhaseEnded);
  EXPECT_FALSE(input->deadline());

  flick();
  input->scroll(11, 0);
  events = log->take();
  ASSERT_EQ(events.size(), 2U);
  EXPECT_EQ(events[0].appkit().momentumPhase, NSEventPhaseEnded);
  EXPECT_EQ(events[1].appkit().phase, NSEventPhaseBegan);
}

TEST_F(NativeInputTest, RotationEndSignalsTheLiftOfAScroll) {
  input->gesture(trackpad_gesture_e::rotate, gesture_phase_e::begin, 0);
  for (int step = 0; step < 6; ++step) {
    input->scroll(110, 0);
    log->now += 16ms;
  }
  log->take();
  input->gesture(trackpad_gesture_e::rotate, gesture_phase_e::end, 0);
  input->tick();
  const auto events = log->take();
  ASSERT_EQ(events.size(), 2U);
  EXPECT_EQ(events[0].appkit().phase, NSEventPhaseEnded);
  EXPECT_EQ(events[1].appkit().momentumPhase, NSEventPhaseBegan);
}

TEST_F(NativeInputTest, HeldModifiersReachPointerEventsOnly) {
  input->set_modifiers(held_modifier::meta | held_modifier::alt);
  input->scroll(55, 0);
  input->text("a");
  const auto events = log->take();
  EXPECT_EQ(CGEventGetFlags(events[0].event.get()), kCGEventFlagMaskCommand | kCGEventFlagMaskAlternate);
  EXPECT_EQ(CGEventGetFlags(events[1].event.get()) & (kCGEventFlagMaskCommand | kCGEventFlagMaskAlternate), 0U);
}

// Pen

TEST(PenTiltTest, ConvertsCompassDirectionToLean) {
  // The tip points right, so the pen leans left.
  auto tilt = convert_tilt(90, 30);
  EXPECT_NEAR(tilt.x, -30.0 / 90, 1e-9);
  EXPECT_NEAR(tilt.y, 0, 1e-9);
  // The tip points up, so the pen leans toward the user.
  tilt = convert_tilt(0, 45);
  EXPECT_NEAR(tilt.x, 0, 1e-9);
  EXPECT_NEAR(tilt.y, -0.5, 1e-9);
  // A pen lying flat must not produce a sideways tilt from rounding.
  tilt = convert_tilt(180, 90);
  EXPECT_NEAR(tilt.x, 0, 1e-9);
  EXPECT_GT(tilt.y, 0.95);
  for (const auto &unknown : {convert_tilt(LI_ROT_UNKNOWN, 30), convert_tilt(90, LI_TILT_UNKNOWN), convert_tilt(400, 30), convert_tilt(90, 91)}) {
    EXPECT_EQ(unknown.x, 0);
    EXPECT_EQ(unknown.y, 0);
  }
}

TEST_F(NativeInputTest, PenStrokeWithoutHover) {
  pen(LI_TOUCH_EVENT_DOWN, 0.5F, 0.25F, 0.4F);
  EXPECT_TRUE(input->holds_left_button());
  pen(LI_TOUCH_EVENT_MOVE, 0.6F, 0.5F, 1.7F);
  pen(LI_TOUCH_EVENT_UP, 0.6F, 0.5F, 0);
  EXPECT_FALSE(input->holds_left_button());

  const auto events = log->take();
  ASSERT_EQ(events.size(), 5U);
  NSEvent *enter = events[0].appkit();
  EXPECT_EQ(enter.type, NSEventTypeTabletProximity);
  EXPECT_TRUE(enter.enteringProximity);
  EXPECT_EQ(enter.pointingDeviceType, NSPointingDeviceTypePen);

  NSEvent *down = events[1].appkit();
  EXPECT_EQ(down.type, NSEventTypeLeftMouseDown);
  EXPECT_EQ(down.subtype, NSEventSubtypeTabletPoint);
  EXPECT_EQ(down.deviceID, enter.deviceID);
  EXPECT_EQ(down.clickCount, 1);
  EXPECT_NEAR(down.pressure, 0.4, 0.005);
  EXPECT_NEAR(events[1].real(kCGTabletEventPointPressure), 0.4, 0.0001);
  EXPECT_NEAR(down.tilt.x, -30.0 / 90, 0.001);
  EXPECT_NEAR(down.tilt.y, 0, 0.001);
  EXPECT_NEAR(down.rotation, 45, 0.1);
  EXPECT_EQ(down.buttonMask, NSEventButtonMaskPenTip);
  expect_point(events[1].point(), 600, 75);

  EXPECT_EQ(events[2].type(), kCGEventLeftMouseDragged);
  EXPECT_NEAR(events[2].appkit().pressure, 1, 0.005);
  expect_point(events[2].point(), 700, 200);
  EXPECT_NEAR(events[2].real(kCGMouseEventDeltaX), 100, 1);

  EXPECT_EQ(events[3].type(), kCGEventLeftMouseUp);
  EXPECT_EQ(events[3].appkit().pressure, 0);
  EXPECT_EQ(events[3].appkit().subtype, NSEventSubtypeTabletPoint);
  EXPECT_FALSE(events[4].appkit().enteringProximity);
}

TEST_F(NativeInputTest, HoveringPenStaysInRangeBetweenStrokes) {
  pen(LI_TOUCH_EVENT_HOVER, 0.1F, 0.1F);
  pen(LI_TOUCH_EVENT_DOWN, 0.1F, 0.1F);
  pen(LI_TOUCH_EVENT_HOVER, 0.9F, 0.9F);  // Late report during the stroke.
  pen(LI_TOUCH_EVENT_UP, 0.1F, 0.1F);
  pen(LI_TOUCH_EVENT_HOVER, 0.2F, 0.1F);
  pen(LI_TOUCH_EVENT_HOVER_LEAVE, 0.2F, 0.1F);
  EXPECT_EQ(log->take_types(), (types_t {kCGEventTabletProximity, kCGEventMouseMoved, kCGEventLeftMouseDown, kCGEventLeftMouseUp, kCGEventMouseMoved, kCGEventTabletProximity}));
}

TEST_F(NativeInputTest, HoverLeaveDuringStrokeWaitsForTheLift) {
  pen(LI_TOUCH_EVENT_HOVER, 0.1F, 0.1F);
  pen(LI_TOUCH_EVENT_DOWN, 0.1F, 0.1F);
  log->take();
  pen(LI_TOUCH_EVENT_HOVER_LEAVE, 0.1F, 0.1F);
  EXPECT_TRUE(log->events.empty());
  pen(LI_TOUCH_EVENT_UP, 0.1F, 0.1F);
  EXPECT_EQ(log->take_types(), (types_t {kCGEventLeftMouseUp, kCGEventTabletProximity}));
}

TEST_F(NativeInputTest, PenIgnoresMovementWithoutContactAndUnknownEvents) {
  pen(LI_TOUCH_EVENT_MOVE, 0.1F, 0.1F);
  pen(LI_TOUCH_EVENT_UP, 0.1F, 0.1F);
  pen(LI_TOUCH_EVENT_BUTTON_ONLY, 0.1F, 0.1F, 0, LI_PEN_BUTTON_PRIMARY);
  pen(200, 0.1F, 0.1F);
  EXPECT_TRUE(log->events.empty());
}

TEST_F(NativeInputTest, PenEraserAndBarrelButtons) {
  pen(LI_TOUCH_EVENT_HOVER, 0.1F, 0.1F, 0, 0, LI_TOOL_TYPE_ERASER);
  EXPECT_EQ(log->take().front().appkit().pointingDeviceType, NSPointingDeviceTypeEraser);
  pen(LI_TOUCH_EVENT_HOVER, 0.1F, 0.1F, 0, LI_PEN_BUTTON_PRIMARY);
  EXPECT_EQ(log->take_types(), (types_t {kCGEventTabletProximity, kCGEventTabletProximity, kCGEventRightMouseDown, kCGEventRightMouseDragged}));
  pen(LI_TOUCH_EVENT_HOVER_LEAVE, 0.1F, 0.1F);
  EXPECT_EQ(log->take_types(), (types_t {kCGEventRightMouseUp, kCGEventTabletProximity}));
}

TEST_F(NativeInputTest, PenPositionsStayInsideTheDisplay) {
  pen(LI_TOUCH_EVENT_HOVER, 7.0F, -3.0F, nan_value);
  const auto events = log->take();
  expect_point(events[1].point(), 1099, -50);
  EXPECT_EQ(events[1].appkit().pressure, 0);
  // A release without a position lifts the pen where it was.
  pen(LI_TOUCH_EVENT_DOWN, 0.5F, 0.5F);
  log->take();
  pen(LI_TOUCH_EVENT_UP, nan_value, nan_value);
  expect_point(log->take().front().point(), 600, 200);
}

TEST_F(NativeInputTest, PenTapsCountAsDoubleClick) {
  const auto tap = [&](float x) {
    pen(LI_TOUCH_EVENT_DOWN, x, 0.5F);
    pen(LI_TOUCH_EVENT_UP, x, 0.5F);
    for (const auto &event : log->take()) {
      if (event.type() == kCGEventLeftMouseDown) {
        return event.integer(kCGMouseEventClickState);
      }
    }
    return std::int64_t {0};
  };
  EXPECT_EQ(tap(0.5F), 1);
  log->now += 200ms;
  EXPECT_EQ(tap(0.502F), 2);
  log->now += 200ms;
  EXPECT_EQ(tap(0.9F), 1);
  log->now += 600ms;
  EXPECT_EQ(tap(0.9F), 1);
}

// Apple Pencil gestures

TEST(InputActionTest, ParsesSettings) {
  using enum input_action_t::kind_e;
  EXPECT_EQ(parse_input_action("")->kind, none);
  EXPECT_EQ(parse_input_action("None")->kind, none);
  EXPECT_EQ(parse_input_action("eraser")->kind, eraser);
  EXPECT_EQ(parse_input_action("right_click")->button, kCGMouseButtonRight);
  EXPECT_EQ(parse_input_action("Cmd + Shift+Z")->keys, (std::vector<CGKeyCode> {kVK_Command, kVK_Shift, kVK_ANSI_Z}));
  EXPECT_EQ(parse_input_action("z+cmd")->keys, (std::vector<CGKeyCode> {kVK_Command, kVK_ANSI_Z}));
  EXPECT_EQ(parse_input_action("space")->keys, (std::vector<CGKeyCode> {kVK_Space}));
  for (const auto *invalid : {"cmd+", "+z", "cmd++z", "cmd+cmd", "launch", "cmd+zz"}) {
    EXPECT_FALSE(parse_input_action(invalid)) << invalid;
  }
}

TEST_F(NativeInputTest, DoubleTapPressesShortcut) {
  use({.double_tap = *parse_input_action("cmd+z")});
  input->pencil_gesture(port, pencil_event_e::double_tap, 0.5F, 0.25F);
  const auto events = log->take();
  ASSERT_EQ(events.size(), 4U);
  const std::pair<CGEventType, int> expected[] {{kCGEventFlagsChanged, kVK_Command}, {kCGEventKeyDown, kVK_ANSI_Z}, {kCGEventKeyUp, kVK_ANSI_Z}, {kCGEventFlagsChanged, kVK_Command}};
  const bool command[] {true, true, true, false};
  for (std::size_t index = 0; index < events.size(); ++index) {
    EXPECT_EQ(events[index].type(), expected[index].first);
    EXPECT_EQ(events[index].integer(kCGKeyboardEventKeycode), expected[index].second);
    EXPECT_EQ((CGEventGetFlags(events[index].event.get()) & kCGEventFlagMaskCommand) != 0, command[index]);
    EXPECT_EQ(events[index].tap, kCGSessionEventTap);
  }
}

TEST_F(NativeInputTest, SqueezeHoldsMouseButton) {
  use({.squeeze = *parse_input_action("right_click")});
  input->pencil_gesture(port, pencil_event_e::squeeze_end, 0.5F, 0.25F);
  EXPECT_TRUE(log->events.empty());
  input->pencil_gesture(port, pencil_event_e::squeeze_begin, 0.5F, 0.25F);
  input->pencil_gesture(port, pencil_event_e::squeeze_begin, 0.5F, 0.25F);
  input->pencil_gesture(port, pencil_event_e::squeeze_change, 0.5F, 0.25F);
  input->pencil_gesture(port, pencil_event_e::squeeze_cancel, nan_value, nan_value);
  const auto events = log->take();
  ASSERT_EQ(events.size(), 2U);
  EXPECT_EQ(events[0].type(), kCGEventRightMouseDown);
  expect_point(events[0].point(), 600, 75);
  EXPECT_EQ(events[1].type(), kCGEventRightMouseUp);
  expect_point(events[1].point(), 10, 20);
}

TEST_F(NativeInputTest, EraserActionChangesThePen) {
  use({.double_tap = *parse_input_action("eraser")});
  pen(LI_TOUCH_EVENT_HOVER, 0.1F, 0.1F);
  log->take();
  input->pencil_gesture(port, pencil_event_e::double_tap, nan_value, nan_value);
  auto events = log->take();
  ASSERT_EQ(events.size(), 2U);
  EXPECT_FALSE(events[0].appkit().enteringProximity);
  EXPECT_EQ(events[1].appkit().pointingDeviceType, NSPointingDeviceTypeEraser);
  input->pencil_gesture(port, pencil_event_e::double_tap, nan_value, nan_value);
  EXPECT_EQ(log->take().back().appkit().pointingDeviceType, NSPointingDeviceTypePen);
}

TEST_F(NativeInputTest, ActionsRespectDisabledKeyboardAndMouse) {
  use({.mouse = false, .keyboard = false, .double_tap = *parse_input_action("cmd+z"), .squeeze = *parse_input_action("right_click")});
  input->pencil_gesture(port, pencil_event_e::double_tap, 0.1F, 0.1F);
  input->pencil_gesture(port, pencil_event_e::squeeze_begin, 0.1F, 0.1F);
  input->text("x");
  pen(LI_TOUCH_EVENT_DOWN, 0.1F, 0.1F);
  touch(LI_TOUCH_EVENT_DOWN, 1, 0.1F, 0.1F);
  touch(LI_TOUCH_EVENT_UP, 1, 0.1F, 0.1F);
  EXPECT_TRUE(input->scroll(5, 0));
  input->cancel();
  EXPECT_TRUE(log->events.empty());
}

// Touch

TEST_F(NativeInputTest, TouchTapClicks) {
  touch(LI_TOUCH_EVENT_DOWN, 42, 0.5F, 0.25F);
  EXPECT_FALSE(input->holds_left_button());
  touch(LI_TOUCH_EVENT_UP, 42, 0.5F, 0.25F);
  const auto events = log->take();
  ASSERT_EQ(events.size(), 3U);
  EXPECT_EQ(events[0].type(), kCGEventMouseMoved);
  EXPECT_EQ(events[1].type(), kCGEventLeftMouseDown);
  expect_point(events[1].point(), 600, 75);
  EXPECT_EQ(events[2].type(), kCGEventLeftMouseUp);
  EXPECT_FALSE(input->deadline());
}

TEST_F(NativeInputTest, OneFingerScrollsAndCoasts) {
  touch(LI_TOUCH_EVENT_DOWN, 1, 0.5F, 0.5F);
  touch(LI_TOUCH_EVENT_MOVE, 1, 0.502F, 0.5F);
  log->take();
  double total = 0;
  for (int step = 1; step <= 5; ++step) {
    log->now += 16ms;
    touch(LI_TOUCH_EVENT_MOVE, 1, 0.5F, 0.5F + step * 0.04F);
  }
  for (const auto &event : log->take()) {
    ASSERT_EQ(event.type(), kCGEventScrollWheel) << "a scroll must not select anything";
    total += event.appkit().scrollingDeltaY;
  }
  EXPECT_NEAR(total, 100, 1.01) << "the content follows the finger from the touch-down";
  EXPECT_FALSE(input->holds_left_button());
  touch(LI_TOUCH_EVENT_UP, 1, 0.5F, 0.7F);
  EXPECT_EQ(log->take().front().appkit().phase, NSEventPhaseEnded);
  ASSERT_TRUE(input->deadline()) << "the flick coasts";

  // A tap on coasting content only stops it.
  touch(LI_TOUCH_EVENT_DOWN, 2, 0.5F, 0.5F);
  touch(LI_TOUCH_EVENT_UP, 2, 0.5F, 0.5F);
  for (const auto type : log->take_types()) {
    EXPECT_NE(type, kCGEventLeftMouseDown);
  }
  touch(LI_TOUCH_EVENT_DOWN, 3, 0.5F, 0.5F);
  touch(LI_TOUCH_EVENT_UP, 3, 0.5F, 0.5F);
  EXPECT_EQ(log->take_types(), (types_t {kCGEventMouseMoved, kCGEventLeftMouseDown, kCGEventLeftMouseUp}));
}

TEST_F(NativeInputTest, OneFingerScrollCanBecomeAPinch) {
  touch(LI_TOUCH_EVENT_DOWN, 1, 0.4F, 0.5F);
  touch(LI_TOUCH_EVENT_MOVE, 1, 0.4F, 0.55F);
  log->take();
  touch(LI_TOUCH_EVENT_DOWN, 2, 0.6F, 0.55F);
  EXPECT_EQ(log->take().back().appkit().phase, NSEventPhaseEnded);
  EXPECT_FALSE(input->deadline()) << "the scroll does not coast";
  touch(LI_TOUCH_EVENT_MOVE, 2, 0.7F, 0.55F);
  EXPECT_EQ(log->take().front().appkit().type, NSEventTypeMagnify);
}

TEST_F(NativeInputTest, LongPressDragStartsAtTheTouchDown) {
  touch(LI_TOUCH_EVENT_DOWN, 1, 0.5F, 0.5F);
  run_until_idle();
  touch(LI_TOUCH_EVENT_MOVE, 1, 0.502F, 0.5F);
  log->take();
  touch(LI_TOUCH_EVENT_MOVE, 1, 0.55F, 0.5F);
  touch(LI_TOUCH_EVENT_UP, 1, 0.6F, 0.5F);
  const auto events = log->take();
  ASSERT_EQ(events.size(), 3U);
  EXPECT_EQ(events[0].type(), kCGEventLeftMouseDown);
  expect_point(events[0].point(), 600, 200);
  EXPECT_EQ(events[1].type(), kCGEventLeftMouseDragged);
  expect_point(events[1].point(), 650, 200);
  EXPECT_EQ(events[2].type(), kCGEventLeftMouseUp);
  expect_point(events[2].point(), 700, 200);
}

TEST_F(NativeInputTest, TouchLongPressAndTwoFingerTapRightClick) {
  touch(LI_TOUCH_EVENT_DOWN, 1, 0.5F, 0.5F);
  log->take();
  run_until_idle();
  EXPECT_TRUE(log->events.empty()) << "the finger may still start a drag";
  touch(LI_TOUCH_EVENT_UP, 1, 0.5F, 0.5F);
  EXPECT_EQ(log->take_types(), (types_t {kCGEventRightMouseDown, kCGEventRightMouseUp}));

  touch(LI_TOUCH_EVENT_DOWN, 1, 0.4F, 0.5F);
  touch(LI_TOUCH_EVENT_DOWN, 2, 0.6F, 0.5F);
  log->take();
  log->now += 100ms;
  touch(LI_TOUCH_EVENT_UP, 1, 0.4F, 0.5F);
  touch(LI_TOUCH_EVENT_UP, 2, 0.6F, 0.5F);
  const auto events = log->take();
  ASSERT_EQ(events.size(), 2U);
  EXPECT_EQ(events[0].type(), kCGEventRightMouseDown);
  expect_point(events[0].point(), 600, 200);
}

TEST_F(NativeInputTest, TwoFingersScrollInDisplayPoints) {
  touch(LI_TOUCH_EVENT_DOWN, 1, 0.4F, 0.5F);
  touch(LI_TOUCH_EVENT_DOWN, 2, 0.6F, 0.5F);
  log->take();
  double total = 0;
  for (int step = 1; step <= 5; ++step) {
    log->now += 16ms;
    touch(LI_TOUCH_EVENT_MOVE, 1, 0.4F, 0.5F + step * 0.04F);
    touch(LI_TOUCH_EVENT_MOVE, 2, 0.6F, 0.5F + step * 0.04F);
  }
  auto events = log->take();
  EXPECT_EQ(events.front().appkit().phase, NSEventPhaseBegan);
  for (const auto &event : events) {
    ASSERT_EQ(event.type(), kCGEventScrollWheel);
    total += event.appkit().scrollingDeltaY;
  }
  EXPECT_NEAR(total, 100, 1.01);

  touch(LI_TOUCH_EVENT_UP, 1, 0.4F, 0.7F);
  touch(LI_TOUCH_EVENT_MOVE, 2, 0.6F, 0.9F);
  touch(LI_TOUCH_EVENT_UP, 2, 0.6F, 0.9F);
  EXPECT_EQ(log->events.size(), 1U) << "the remaining finger does nothing";
  EXPECT_EQ(log->take().front().appkit().phase, NSEventPhaseEnded);
  EXPECT_TRUE(input->deadline()) << "the flick coasts";
  touch(LI_TOUCH_EVENT_DOWN, 3, 0.5F, 0.5F);
  EXPECT_EQ(log->take_types(), (types_t {kCGEventMouseMoved})) << "coasting had not begun yet";
}

TEST_F(NativeInputTest, TwoFingersPinch) {
  touch(LI_TOUCH_EVENT_DOWN, 1, 0.4F, 0.5F);
  touch(LI_TOUCH_EVENT_DOWN, 2, 0.6F, 0.5F);
  log->take();
  touch(LI_TOUCH_EVENT_MOVE, 1, 0.35F, 0.5F);
  touch(LI_TOUCH_EVENT_MOVE, 2, 0.65F, 0.5F);
  touch(LI_TOUCH_EVENT_UP, 1, 0.35F, 0.5F);
  touch(LI_TOUCH_EVENT_UP, 2, 0.65F, 0.5F);
  const auto events = log->take();
  ASSERT_EQ(events.size(), 4U);
  double scale = 1;
  for (const auto &event : events) {
    ASSERT_EQ(event.appkit().type, NSEventTypeMagnify);
    scale *= 1 + event.appkit().magnification;
  }
  EXPECT_NEAR(scale, 1.5, 0.001);
  EXPECT_EQ(events.front().appkit().phase, NSEventPhaseBegan);
  EXPECT_EQ(events.back().appkit().phase, NSEventPhaseEnded);
}

TEST_F(NativeInputTest, SecondFingerReleasesADrag) {
  touch(LI_TOUCH_EVENT_DOWN, 1, 0.4F, 0.5F);
  run_until_idle();
  touch(LI_TOUCH_EVENT_MOVE, 1, 0.5F, 0.5F);
  EXPECT_TRUE(input->holds_left_button());
  touch(LI_TOUCH_EVENT_DOWN, 2, 0.6F, 0.5F);
  EXPECT_FALSE(input->holds_left_button());
}

TEST_F(NativeInputTest, TouchIgnoresUnknownContactsAndExcessContacts) {
  touch(LI_TOUCH_EVENT_MOVE, 5, 0.5F, 0.5F);
  touch(LI_TOUCH_EVENT_UP, 5, 0.5F, 0.5F);
  touch(LI_TOUCH_EVENT_DOWN, 5, nan_value, 0.5F);
  EXPECT_TRUE(log->events.empty());
  for (std::uint32_t id = 0; id < 1000; ++id) {
    touch(LI_TOUCH_EVENT_DOWN, id * 7919, 0.5F, 0.5F);
  }
  EXPECT_LT(log->events.size(), 5U);
  touch(LI_TOUCH_EVENT_CANCEL_ALL, 0, 0, 0);
  log->take();
  touch(LI_TOUCH_EVENT_DOWN, 1, 0.5F, 0.5F);
  touch(LI_TOUCH_EVENT_UP, 1, 0.5F, 0.5F);
  EXPECT_EQ(log->take().size(), 3U) << "contacts start over";
}

TEST_F(NativeInputTest, PenSuppressesThePalm) {
  touch(LI_TOUCH_EVENT_DOWN, 1, 0.4F, 0.5F);
  run_until_idle();
  touch(LI_TOUCH_EVENT_MOVE, 1, 0.5F, 0.5F);
  log->take();
  pen(LI_TOUCH_EVENT_DOWN, 0.1F, 0.1F);
  EXPECT_EQ(log->take_types(), (types_t {kCGEventLeftMouseUp, kCGEventTabletProximity, kCGEventLeftMouseDown}));
  touch(LI_TOUCH_EVENT_DOWN, 2, 0.9F, 0.9F);
  EXPECT_TRUE(log->events.empty());
}

// Text

TEST(TextInputTest, DecodesAcrossPacketsAndDropsMalformedBytes) {
  std::string bytes = "中😀a";
  EXPECT_EQ(take_utf8(bytes), u"中😀a");
  EXPECT_TRUE(bytes.empty());

  const std::string emoji = "😀";
  for (std::size_t split = 1; split < emoji.size(); ++split) {
    bytes = emoji.substr(0, split);
    EXPECT_EQ(take_utf8(bytes), u"");
    EXPECT_EQ(bytes.size(), split);
    bytes += emoji.substr(split);
    EXPECT_EQ(take_utf8(bytes), u"😀");
  }

  // Stray continuation, overlong form, surrogate, value beyond Unicode, invalid byte, interrupted character.
  for (const std::string malformed : {"\x80", "\xC0\xAF", "\xED\xA0\x80", "\xF4\x90\x80\x80", "\xFF", "\xE4\xB8"}) {
    bytes = malformed + "b";
    EXPECT_EQ(take_utf8(bytes), u"b");
    EXPECT_TRUE(bytes.empty());
  }
}

TEST(TextInputTest, KeepsCharactersTogetherWhenSplitting) {
  const std::u16string family = u"👨\u200D👩\u200D👧";
  const auto text = std::u16string(15, u'x') + family + u"é中";
  const auto chunks = split_text(text, 20);
  ASSERT_EQ(chunks.size(), 2U);
  EXPECT_EQ(chunks[0], std::u16string(15, u'x'));
  EXPECT_EQ(chunks[1], family + u"é中");

  std::u16string joined;
  for (const auto &chunk : split_text(family + family, 3)) {
    EXPECT_LE(chunk.size(), 3U);
    EXPECT_NE(chunk.front() & 0xFC00, 0xDC00) << "a chunk starts inside a surrogate pair";
    joined += chunk;
  }
  EXPECT_EQ(joined, family + family);
  EXPECT_TRUE(split_text(u"", 20).empty());
}

TEST_F(NativeInputTest, TypesChineseEmojiAndLineBreaks) {
  input->text("你好😀\r\n\t");
  const auto events = log->take();
  ASSERT_EQ(events.size(), 6U);
  EXPECT_EQ(events[0].type(), kCGEventKeyDown);
  EXPECT_EQ(events[0].text(), u"你好😀");
  EXPECT_TRUE([events[0].appkit().characters isEqualToString:@"你好😀"]);
  EXPECT_EQ(events[1].type(), kCGEventKeyUp);
  EXPECT_EQ(events[2].integer(kCGKeyboardEventKeycode), kVK_Return);
  EXPECT_EQ(events[4].integer(kCGKeyboardEventKeycode), kVK_Tab);
}

// Cleanup

TEST_F(NativeInputTest, CancelReleasesEverything) {
  use({.squeeze = *parse_input_action("cmd+space")});
  pen(LI_TOUCH_EVENT_HOVER, 0.5F, 0.5F, 0, LI_PEN_BUTTON_PRIMARY);
  pen(LI_TOUCH_EVENT_DOWN, 0.5F, 0.5F, 0.5F, LI_PEN_BUTTON_PRIMARY);
  input->pencil_gesture(port, pencil_event_e::squeeze_begin, 0.5F, 0.1F);
  input->gesture(trackpad_gesture_e::magnify, gesture_phase_e::begin, 0);
  input->gesture(trackpad_gesture_e::rotate, gesture_phase_e::begin, 0);
  input->gesture(trackpad_gesture_e::rotate, gesture_phase_e::change, 20);
  input->scroll(7, 0);
  input->text("\xE4\xB8");
  log->take();

  input->cancel();
  EXPECT_EQ(log->take_types(), (types_t {kCGEventKeyUp, kCGEventFlagsChanged, kCGEventLeftMouseUp, kCGEventRightMouseUp, kCGEventTabletProximity, gesture_type, gesture_type, kCGEventScrollWheel}));
  EXPECT_FALSE(input->holds_left_button());
  EXPECT_FALSE(input->deadline());

  input->cancel();
  EXPECT_TRUE(log->events.empty());
  input->text("\xAD");
  EXPECT_TRUE(log->events.empty()) << "the partial character is gone";
}

TEST_F(NativeInputTest, DestructionReleasesTheTouch) {
  touch(LI_TOUCH_EVENT_DOWN, 1, 0.4F, 0.5F);
  run_until_idle();
  touch(LI_TOUCH_EVENT_MOVE, 1, 0.5F, 0.5F);
  log->take();
  input.reset();
  EXPECT_EQ(log->take_types(), (types_t {kCGEventLeftMouseUp}));
}

// Packets through the dispatcher

namespace {
  /**
   * @brief Fixture that sends raw packets through the input dispatcher into a recording input.
   */
  class NativeInputPacketTest: public ::testing::Test {
  protected:
    void SetUp() override {
      original_config_ = config::input;
      config::input.mouse = true;
      config::input.keyboard = true;
      config::input.high_resolution_scrolling = true;

      auto platform_input = platf::input();
      ASSERT_TRUE(platform_input);
      auto &context = virtualhid::get_input_context(platform_input);
      context = virtualhid::input_context_t {lvh::BackendKind::fake};
      context_ = &context;
      input::testing::set_platform_input(std::move(platform_input));
      input::testing::set_input_task_sink([](std::shared_ptr<input::input_t>) {
        // Packets are processed by send().
      });
      input::testing::set_native_input_factory([this]() {
        return make_input(log, {.double_tap = *parse_input_action("right_click")});
      });
      mail_ = std::make_shared<safe::mail_raw_t>();
      stream_ = input::alloc(mail_, "native-input-packets", true);

      input::touch_port_t port {};
      port.offset_x = 100;
      port.offset_y = -50;
      port.width = 2000;
      port.height = 1000;
      port.logical_width = 1000;
      port.logical_height = 500;
      port.env_width = port.env_logical_width = 1000;
      port.env_height = port.env_logical_height = 500;
      port.scalar_inv = 1;
      port.scalar_tpcoords = 2;
      mail_->event<input::touch_port_t>(mail::touch_port)->raise(port);
    }

    void TearDown() override {
      input::reset(stream_, mail_);
      stream_.reset();
      input::testing::set_native_input_factory({});
      input::testing::set_input_task_sink({});
      input::terminate_gamepads();
      input::testing::set_platform_input({});
      config::input = std::move(original_config_);
    }

    /**
     * @brief Decode hexadecimal packets, queue them and process the queue.
     *
     * @param packets Packets as hexadecimal digits with optional spaces.
     */
    void send(std::initializer_list<std::string_view> packets) {
      for (const auto packet : packets) {
        std::string digits;
        std::ranges::copy_if(packet, std::back_inserter(digits), [](char digit) {
          return digit != ' ';
        });
        std::vector<std::uint8_t> bytes;
        for (std::size_t index = 0; index + 1 < digits.size(); index += 2) {
          bytes.push_back(static_cast<std::uint8_t>(std::stoi(digits.substr(index, 2), nullptr, 16)));
        }
        input::passthrough(stream_, std::move(bytes), mail_);
      }
      input::testing::process_queued_messages(stream_);
    }

    std::shared_ptr<log_t> log = std::make_shared<log_t>();  ///< Recorded events.
    virtualhid::input_context_t *context_ = nullptr;  ///< Fake shared devices.
    safe::mail_t mail_;  ///< Mailbox of the connection.
    std::shared_ptr<input::input_t> stream_;  ///< Stream under test.

  private:
    config::input_t original_config_;  ///< Configuration restored after each test.
  };
}  // namespace

TEST_F(NativeInputPacketTest, MagnifyVectors) {
  // An invalid size is dropped, the changes are combined.
  send({"00000009 0c000055 01 00000000", "00000008 0c000055 02 cdcccc", "00000009 0c000055 02 cdcccc3d", "00000009 0c000055 02 cdcccc3d", "00000009 0c000055 04 00000000"});
  const auto events = log->take();
  ASSERT_EQ(events.size(), 3U);
  EXPECT_NEAR(events[1].appkit().magnification, 0.21, 1e-5);

  send({"00000009 0c000055 03 00000000", "00000009 0c000055 01 00000000", "00000009 0c000055 02 0000c07f"});
  EXPECT_EQ(log->take().size(), 1U);
}

TEST_F(NativeInputPacketTest, RotateVectors) {
  send({"00000009 0e000055 01 00000000"});
  for (int step = 0; step < 6; ++step) {
    send({"00000009 0e000055 02 0000c0bf"});
  }
  const auto events = log->take();
  ASSERT_GE(events.size(), 2U);
  EXPECT_EQ(events[0].appkit().type, NSEventTypeRotate);
  EXPECT_NEAR(events.back().appkit().rotation, -1.5, 1e-5);
}

TEST_F(NativeInputPacketTest, PencilVector) {
  send({"0000000d 0d000055 00 0000003f 0000803e"});
  auto events = log->take();
  ASSERT_EQ(events.size(), 2U);
  EXPECT_EQ(events[0].type(), kCGEventRightMouseDown);
  expect_point(events[0].point(), 600, 75);

  // The exact center means that the position is unknown.
  send({"0000000d 0d000055 00 0000003f 0000003f"});
  expect_point(log->take().front().point(), log->cursor.x, log->cursor.y);
  send({"0000000d 0d000055 07 0000003f 0000003f", "0000000c 0d000055 00 0000003f 000000"});
  EXPECT_TRUE(log->events.empty());
}

TEST_F(NativeInputPacketTest, PenVector) {
  constexpr auto tail = "01 00 00 0000003f 0000803e 0000003f 5a00 1e 00 00000000 00000000 2d00 0000"sv;
  send({std::string {"00000024 0b000055 01"}.append(tail), std::string {"00000024 0b000055 03"}.append(tail)});
  auto events = log->take();
  ASSERT_EQ(events.size(), 3U);
  EXPECT_EQ(events[2].type(), kCGEventLeftMouseDragged);
  expect_point(events[2].point(), 600, 75);
  EXPECT_NEAR(events[2].appkit().pressure, 0.5, 0.005);
  EXPECT_NEAR(events[2].appkit().rotation, 45, 0.1);
  EXPECT_NEAR(events[2].appkit().tilt.x, -30.0 / 90, 0.001);

  // The mouse button of the same client must not interrupt the stroke.
  input::testing::send_mouse_button_packet(stream_, BUTTON_LEFT, false);
  input::testing::send_mouse_button_packet(stream_, BUTTON_LEFT, true);
  EXPECT_EQ(context_->mouse->submit_count(), 0U);

  // A disconnect lifts the pen.
  input::reset(stream_, mail_);
  EXPECT_EQ(log->take_types(), (types_t {kCGEventLeftMouseUp, kCGEventTabletProximity}));
  stream_ = input::alloc(mail_, "native-input-packets", true);
}

TEST_F(NativeInputPacketTest, StockPenPacketHasNoRoll) {
  send({"00000020 03000055 01 01 00 00 0000003f 0000803e 0000003f 5a00 1e 00 00000000 00000000"});
  const auto events = log->take();
  ASSERT_EQ(events.size(), 2U);
  EXPECT_EQ(events[1].appkit().rotation, 0);
}

TEST_F(NativeInputPacketTest, TouchVector) {
  send({"00000020 02000055 01 00 ffff 2a000000 0000003f 0000803e 0000803f 00000000 00000000"});
  expect_point(log->take().front().point(), 600, 75);
  // The release carries no usable position.
  send({"00000020 02000055 02 00 ffff 2a000000 0000c07f 0000803e 0000803f 00000000 00000000"});
  const auto events = log->take();
  ASSERT_EQ(events.size(), 2U);
  EXPECT_EQ(events[1].type(), kCGEventLeftMouseUp);
  expect_point(events[1].point(), 600, 75);
}

TEST_F(NativeInputPacketTest, TouchReleasesTheHeldMouseButton) {
  input::testing::send_mouse_button_packet(stream_, BUTTON_LEFT, false);
  ASSERT_EQ(context_->mouse->submit_count(), 1U);
  send({"00000020 02000055 01 00 ffff 2a000000 0000003f 0000803e 0000803f 00000000 00000000"});
  EXPECT_EQ(context_->mouse->submit_count(), 2U);
}

TEST_F(NativeInputPacketTest, ScrollPacketsDependOnTheClient) {
  // 55 units vertically, then 120 units as a wheel detent would send.
  send({"0000000a 0a000000 0037 0037 0000"});
  ASSERT_EQ(log->events.size(), 1U);
  EXPECT_EQ(log->take().front().appkit().scrollingDeltaY, 10);
  EXPECT_EQ(context_->mouse->submit_count(), 0U);

  input::reset(stream_, mail_);
  log->take();
  stream_ = input::alloc(mail_, "native-input-packets");
  send({"0000000a 0a000000 0037 0037 0000"});
  EXPECT_TRUE(log->events.empty());
  EXPECT_EQ(context_->mouse->submit_count(), 1U);
}

TEST_F(NativeInputPacketTest, TextPacketsReachNativeInput) {
  send({"00000008 17000000 f09f9880", "00000007 17000000 e4b8ad"});
  const auto events = log->take();
  ASSERT_EQ(events.size(), 4U);
  EXPECT_EQ(events[0].text(), u"😀");
  EXPECT_EQ(events[2].text(), u"中");
}

TEST_F(NativeInputPacketTest, WorkerRunsDeadlines) {
  ASSERT_FALSE(task_pool.running());
  // Stand in for the input worker. Only the fake devices of this fixture can receive anything.
  const auto run_tasks = [&](std::chrono::milliseconds duration, const auto &done) {
    for (const auto end = std::chrono::steady_clock::now() + duration; !done() && std::chrono::steady_clock::now() < end;) {
      if (auto task = task_pool.pop()) {
        (*task)->run();
      } else {
        // A busy machine can stretch a short sleep to many times its length.
        std::this_thread::yield();
      }
    }
  };

  input::reset(stream_, mail_);
  input::terminate_gamepads();
  // The fingers move at a fixed pace, because their speed decides whether the content coasts. Everything else
  // happens in real time.
  const auto finger_time = std::make_shared<std::optional<native_input_t::clock::time_point>>();
  input::testing::set_native_input_factory([this, finger_time]() {
    return std::make_unique<quartz_input_t>(native_input_options_t {}, std::make_unique<recording_sink_t>(log), [finger_time]() {
      return finger_time->value_or(native_input_t::clock::now());
    });
  });
  stream_ = input::alloc(mail_, "native-input-worker", true);
  log->take();
  *finger_time = native_input_t::clock::now();
  for (int step = 0; step < 6; ++step) {
    send({"0000000a 0a000000 0037 0037 0000"});
    **finger_time += 10ms;
  }
  finger_time->reset();

  const auto momentum = [&]() {
    return log->events.back().integer(kCGScrollWheelEventMomentumPhase);
  };
  run_tasks(5s, [&]() {
    return momentum() == kCGMomentumScrollPhaseEnd;
  });
  EXPECT_EQ(momentum(), kCGMomentumScrollPhaseEnd);
  EXPECT_GT(log->events.size(), 20U);

  // A disconnect stops the timer together with the gesture.
  send({"0000000a 0a000000 0037 0037 0000"});
  input::reset(stream_, mail_);
  EXPECT_EQ(log->events.back().integer(kCGScrollWheelEventScrollPhase), kCGScrollPhaseEnded);
  log->take();
  run_tasks(150ms, []() {
    return false;
  });
  EXPECT_TRUE(log->events.empty());
  stream_ = input::alloc(mail_, "native-input-worker", true);
}
