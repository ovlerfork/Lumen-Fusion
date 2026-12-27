/**
 * @file src/platform/macos/scroll_synthesizer.cpp
 * @brief Definitions for turning bare scroll distances into trackpad scrolls with phases and momentum.
 */
// standard includes
#include <algorithm>
#include <cmath>
#include <utility>

// local includes
#include "scroll_synthesizer.h"

using namespace std::chrono_literals;

namespace platf::macos_input {

  namespace {
    constexpr int phase_began = 1;  ///< kCGScrollPhaseBegan.
    constexpr int phase_changed = 2;  ///< kCGScrollPhaseChanged.
    constexpr int phase_ended = 4;  ///< kCGScrollPhaseEnded.
    constexpr int momentum_begin = 1;  ///< kCGMomentumScrollPhaseBegin.
    constexpr int momentum_continue = 2;  ///< kCGMomentumScrollPhaseContinue.
    constexpr int momentum_end = 3;  ///< kCGMomentumScrollPhaseEnd.

    constexpr auto velocity_window = 60ms;  ///< Movement considered for the lift velocity.
    constexpr auto minimum_span = 12ms;  ///< Shortest movement with a trustworthy velocity; packets can arrive in bursts.
    constexpr double decay_seconds = 0.325;  ///< Time constant of the exponential slowdown.
    constexpr double start_speed = 150;  ///< Slowest lift, in points per second, that makes content coast.
    constexpr double stop_speed = 15;  ///< Speed, in points per second, at which coasting ends.
    constexpr double maximum_speed = 8000;  ///< Upper bound for the lift speed, in points per second.
  }  // namespace

  scroll_synthesizer_t::scroll_synthesizer_t(bool momentum, emit_t emit):
      momentum_ {momentum},
      emit_ {std::move(emit)} {
  }

  void scroll_synthesizer_t::take_points(scroll_step_t &step) {
    step.vertical = static_cast<int>(remainder_v_);
    step.horizontal = static_cast<int>(remainder_h_);
    remainder_v_ -= step.vertical;
    remainder_h_ -= step.horizontal;
  }

  void scroll_synthesizer_t::feed(double vertical, double horizontal, clock::time_point now, bool lift_signalled) {
    if (state_ == state_e::coasting) {
      stop();
    }

    remainder_v_ += vertical;
    remainder_h_ += horizontal;
    samples_.push_back({now, vertical, horizontal});
    while (now - samples_.front().time > velocity_window) {
      samples_.pop_front();
    }
    deadline_ = lift_signalled ? std::nullopt : std::optional {now + idle_timeout};

    scroll_step_t step {.phase = state_ == state_e::idle ? phase_began : phase_changed};
    state_ = state_e::fingers;
    take_points(step);
    if (step.phase == phase_began || step.vertical != 0 || step.horizontal != 0) {
      emit_(step);
    }
  }

  void scroll_synthesizer_t::finish(clock::time_point now, bool coast) {
    if (state_ != state_e::fingers) {
      return;
    }
    // Fingers that rested before the lift do not throw the content.
    lift(now, coast && !samples_.empty() && now - samples_.back().time <= idle_timeout);
  }

  void scroll_synthesizer_t::lift(clock::time_point now, bool coast) {
    emit_({.phase = phase_ended});
    state_ = state_e::idle;
    deadline_.reset();

    velocity_v_ = 0;
    velocity_h_ = 0;
    if (coast && momentum_ && samples_.size() >= 3) {
      if (const std::chrono::duration<double> span = samples_.back().time - samples_.front().time; span >= minimum_span) {
        // The first sample covers movement from before the window.
        for (auto sample = std::next(samples_.begin()); sample != samples_.end(); ++sample) {
          velocity_v_ += sample->vertical / span.count();
          velocity_h_ += sample->horizontal / span.count();
        }
      }
    }

    const auto speed = std::hypot(velocity_v_, velocity_h_);
    if (speed >= start_speed) {
      if (speed > maximum_speed) {
        velocity_v_ *= maximum_speed / speed;
        velocity_h_ *= maximum_speed / speed;
      }
      state_ = state_e::coasting;
      coast_begun_ = false;
      // Cover the time spent waiting for the lift, so the movement does not stall.
      coast_time_ = samples_.back().time;
      deadline_ = now;
    } else {
      remainder_v_ = 0;
      remainder_h_ = 0;
    }
    samples_.clear();
  }

  void scroll_synthesizer_t::stop() {
    if (state_ == state_e::fingers) {
      emit_({.phase = phase_ended});
    } else if (state_ == state_e::coasting && coast_begun_) {
      emit_({.momentum = momentum_end});
    }
    state_ = state_e::idle;
    deadline_.reset();
    samples_.clear();
    remainder_v_ = 0;
    remainder_h_ = 0;
  }

  void scroll_synthesizer_t::tick(clock::time_point now) {
    if (!deadline_ || now < *deadline_) {
      return;
    }

    if (state_ == state_e::fingers) {
      // Nothing tells a lift from resting fingers, but resting fingers slow down first.
      lift(now, true);
      if (state_ != state_e::coasting) {
        return;
      }
    }

    const auto elapsed = std::chrono::duration<double> {now - coast_time_}.count();
    const auto decay = std::exp(-elapsed / decay_seconds);
    remainder_v_ += velocity_v_ * decay_seconds * (1 - decay);
    remainder_h_ += velocity_h_ * decay_seconds * (1 - decay);
    velocity_v_ *= decay;
    velocity_h_ *= decay;
    coast_time_ = now;

    scroll_step_t step {.momentum = coast_begun_ ? momentum_continue : momentum_begin};
    take_points(step);
    if (!coast_begun_ || step.vertical != 0 || step.horizontal != 0) {
      emit_(step);
    }
    coast_begun_ = true;

    if (std::hypot(velocity_v_, velocity_h_) < stop_speed) {
      stop();
    } else {
      deadline_ = now + momentum_interval;
    }
  }

  std::optional<scroll_synthesizer_t::clock::time_point> scroll_synthesizer_t::deadline() const {
    return deadline_;
  }

  bool scroll_synthesizer_t::scrolling() const {
    return state_ == state_e::fingers;
  }

}  // namespace platf::macos_input
