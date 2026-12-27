/**
 * @file tools/macos_input_probe.cpp
 * @brief Posts one trackpad, pen, touch or text input on macOS, to check how applications react to it.
 */
// standard includes
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <numbers>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

// platform includes
#include <ApplicationServices/ApplicationServices.h>

// lib includes
extern "C" {
#include <moonlight-common-c/src/Limelight.h>
}

// local includes
#include "src/platform/macos/native_input.h"

using namespace std::chrono_literals;
using namespace std::literals;
using namespace platf;
using namespace platf::macos_input;

namespace {
  constexpr auto frame = 16ms;  ///< Time between simulated client packets.

  /**
   * @brief Sink that prints events instead of posting them.
   */
  class printing_sink_t final: public event_sink_t {
  public:
    void post(CGEventTapLocation, CGEventRef event) override {
      const auto point = CGEventGetLocation(event);
      std::cout << "type " << CGEventGetType(event) << " at " << point.x << ',' << point.y
                << " pressure " << CGEventGetDoubleValueField(event, kCGTabletEventPointPressure)
                << " scroll " << CGEventGetIntegerValueField(event, kCGScrollWheelEventPointDeltaAxis1)
                << " phase " << CGEventGetIntegerValueField(event, kCGScrollWheelEventScrollPhase)
                << " momentum " << CGEventGetIntegerValueField(event, kCGScrollWheelEventMomentumPhase) << '\n';
    }

    [[nodiscard]] CGPoint cursor() const override {
      return {};
    }
  };

  /**
   * @brief Wait like the host does, running deadlines that pass meanwhile.
   *
   * @param input Input under test.
   * @param duration Time to wait.
   */
  void wait(quartz_input_t &input, std::chrono::milliseconds duration) {
    const auto end = std::chrono::steady_clock::now() + duration;
    for (auto deadline = input.deadline(); deadline && *deadline < end; deadline = input.deadline()) {
      std::this_thread::sleep_until(*deadline);
      input.tick();
    }
    std::this_thread::sleep_until(end);
  }

  /**
   * @brief Post a pinch or a rotation around the cursor.
   *
   * @param input Input under test.
   * @param gesture Gesture kind.
   * @param total Zoom fraction or counter-clockwise degrees.
   */
  void run_gesture(quartz_input_t &input, trackpad_gesture_e gesture, double total) {
    constexpr int steps = 30;
    input.gesture(gesture, gesture_phase_e::begin, 0);
    for (int step = 0; step < steps; ++step) {
      wait(input, frame);
      input.gesture(gesture, gesture_phase_e::change, static_cast<float>(total / steps));
    }
    input.gesture(gesture, gesture_phase_e::end, 0);
  }

  /**
   * @brief Draw a wave with changing pressure, tilt and roll across the middle of the main display.
   *
   * @param input Input under test.
   * @param port Bounds of the main display.
   * @param tool Pen tool.
   */
  void run_pen(quartz_input_t &input, const touch_port_t &port, std::uint8_t tool) {
    constexpr int steps = 120;
    const auto send = [&](int event, int step) {
      const auto progress = static_cast<float>(step) / steps;
      const auto wave = std::sin(progress * 4 * std::numbers::pi_v<float>);
      input.pen(port, {
                        .eventType = static_cast<std::uint8_t>(event),
                        .toolType = tool,
                        .tilt = static_cast<std::uint8_t>(60 * progress),
                        .rotation = 270,
                        .x = 0.35F + 0.3F * progress,
                        .y = 0.5F + 0.05F * wave,
                        .pressureOrDistance = event == LI_TOUCH_EVENT_HOVER ? 0.5F : 0.05F + 0.9F * std::sin(progress * std::numbers::pi_v<float>),
                        .barrelRoll = static_cast<std::uint16_t>(359 * progress),
                      });
      wait(input, 8ms);
    };
    for (int step = 0; step < 10; ++step) {
      send(LI_TOUCH_EVENT_HOVER, 0);
    }
    send(LI_TOUCH_EVENT_DOWN, 0);
    for (int step = 1; step <= steps; ++step) {
      send(LI_TOUCH_EVENT_MOVE, step);
    }
    send(LI_TOUCH_EVENT_UP, steps);
    send(LI_TOUCH_EVENT_HOVER_LEAVE, steps);
  }

  int usage() {
    std::cerr << "usage: macos-input-probe [--dry-run] [--delay SECONDS] COMMAND\n"
                 "  magnify FRACTION   pinch at the cursor; 0.5 enlarges, -0.5 shrinks\n"
                 "  rotate DEGREES     turn at the cursor, counter-clockwise positive\n"
                 "  scroll POINTS      flick at the cursor, then coast\n"
                 "  pen | eraser       draw a stroke across the middle of the main display\n"
                 "  text TEXT          type text\n"
                 "  action ACTION      perform a Pencil action such as cmd+z or right_click\n"
                 "Focus the target application before the delay (default 3 s) ends.\n";
    return EXIT_FAILURE;
  }
}  // namespace

/**
 * @brief Run one probe command.
 *
 * @param argc Number of arguments.
 * @param argv Arguments.
 * @return Process exit code.
 */
int main(int argc, char *argv[]) {
  bool dry_run = false;
  int delay = 3;
  int index = 1;
  for (; index < argc && std::string_view {argv[index]}.starts_with("--"); ++index) {
    if (argv[index] == "--dry-run"sv) {
      dry_run = true;
    } else if (argv[index] == "--delay"sv && index + 1 < argc) {
      delay = std::atoi(argv[++index]);
    } else {
      return usage();
    }
  }
  if (index >= argc) {
    return usage();
  }
  const std::string_view command {argv[index]};
  const std::string argument {index + 1 < argc ? argv[index + 1] : ""};
  const bool needs_argument = command != "pen"sv && command != "eraser"sv;
  const auto action = parse_input_action(command == "action"sv ? argument : "none"s);
  if ((needs_argument && argument.empty()) || !action) {
    return usage();
  }

  if (!dry_run) {
    // This only reads the permission and never asks for it.
    if (!CGPreflightPostEventAccess()) {
      std::cerr << "The terminal lacks the Accessibility permission, so macOS will drop the events.\n";
      return EXIT_FAILURE;
    }
    std::this_thread::sleep_for(std::chrono::seconds {delay});
  }

  const auto bounds = CGDisplayBounds(CGMainDisplayID());
  const touch_port_t port {
    .offset_x = static_cast<int>(bounds.origin.x),
    .offset_y = static_cast<int>(bounds.origin.y),
    .width = static_cast<int>(bounds.size.width),
    .height = static_cast<int>(bounds.size.height),
    .logical_width = static_cast<int>(bounds.size.width),
    .logical_height = static_cast<int>(bounds.size.height),
  };
  quartz_input_t input {
    {.double_tap = *action},
    dry_run ? std::make_unique<printing_sink_t>() : create_posting_sink(),
  };

  const auto value = std::strtod(argument.c_str(), nullptr);
  if (command == "magnify"sv) {
    run_gesture(input, trackpad_gesture_e::magnify, value);
  } else if (command == "rotate"sv) {
    run_gesture(input, trackpad_gesture_e::rotate, value);
  } else if (command == "scroll"sv) {
    constexpr int steps = 12;
    for (int step = 0; step < steps; ++step) {
      // An odd distance cannot be mistaken for a wheel detent.
      input.scroll(static_cast<int>(value * 5.5 / steps) | 1, 0);
      wait(input, frame);
    }
    wait(input, 3s);
  } else if (command == "pen"sv) {
    run_pen(input, port, LI_TOOL_TYPE_PEN);
  } else if (command == "eraser"sv) {
    run_pen(input, port, LI_TOOL_TYPE_ERASER);
  } else if (command == "text"sv) {
    input.text(argument);
  } else if (command == "action"sv) {
    input.pencil_gesture(port, pencil_event_e::double_tap, std::nanf(""), std::nanf(""));
  } else {
    return usage();
  }
  return EXIT_SUCCESS;
}
