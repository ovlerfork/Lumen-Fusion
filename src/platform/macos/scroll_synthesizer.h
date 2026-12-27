/**
 * @file src/platform/macos/scroll_synthesizer.h
 * @brief Declarations for turning bare scroll distances into trackpad scrolls with phases and momentum.
 */
#pragma once

// standard includes
#include <chrono>
#include <deque>
#include <functional>
#include <optional>

namespace platf::macos_input {

  /**
   * @brief One scroll event, using the phase values of CGScrollPhase and CGMomentumScrollPhase.
   */
  struct scroll_step_t {
    int vertical = 0;  ///< Vertical distance in points.
    int horizontal = 0;  ///< Horizontal distance in points.
    int phase = 0;  ///< Finger phase: 0 none, 1 began, 2 changed, 4 ended, 8 cancelled.
    int momentum = 0;  ///< Momentum phase: 0 none, 1 begin, 2 continue, 3 end.
  };

  /**
   * @brief Adds the phases and the coasting that a real trackpad produces.
   *
   * Clients send distances only. A gesture begins with the first distance and ends when the caller says so or when
   * no distance arrives for a while. Fingers that were still moving at that point leave the content coasting.
   */
  class scroll_synthesizer_t {
  public:
    using clock = std::chrono::steady_clock;  ///< Clock for sample times.
    using emit_t = std::function<void(const scroll_step_t &)>;  ///< Receives finished scroll events.

    static constexpr std::chrono::milliseconds idle_timeout {50};  ///< Silence that ends a gesture without a lift signal.
    static constexpr std::chrono::milliseconds momentum_interval {8};  ///< Time between coasting events.

    /**
     * @brief Create an idle synthesizer.
     *
     * @param momentum Whether content coasts after a flick.
     * @param emit Receiver of scroll events.
     */
    scroll_synthesizer_t(bool momentum, emit_t emit);

    /**
     * @brief Add a finger movement.
     *
     * @param vertical Vertical distance in points, positive toward the top of the content.
     * @param horizontal Horizontal distance in points, positive toward the left of the content.
     * @param now Current time.
     * @param lift_signalled Whether finish() will report the lift. Otherwise silence ends the gesture.
     */
    void feed(double vertical, double horizontal, clock::time_point now, bool lift_signalled);

    /**
     * @brief End the finger phase because the fingers were lifted.
     *
     * @param now Current time.
     * @param coast Whether the content may coast.
     */
    void finish(clock::time_point now, bool coast);

    /**
     * @brief End the finger phase or the coasting at once.
     */
    void stop();

    /**
     * @brief Run work whose deadline has passed.
     *
     * @param now Current time.
     */
    void tick(clock::time_point now);

    /**
     * @brief Get the time at which tick() has work to do.
     *
     * @return Next deadline, or std::nullopt when idle.
     */
    [[nodiscard]] std::optional<clock::time_point> deadline() const;

    /**
     * @brief Check whether fingers are scrolling.
     *
     * @return True between the first distance and the end of the finger phase.
     */
    [[nodiscard]] bool scrolling() const;

  private:
    /**
     * @brief Finger movement kept to measure the velocity.
     */
    struct sample_t {
      clock::time_point time;  ///< Arrival time.
      double vertical;  ///< Vertical distance in points.
      double horizontal;  ///< Horizontal distance in points.
    };

    /**
     * @brief Current part of a scroll.
     */
    enum class state_e {
      idle,  ///< Nothing is scrolling.
      fingers,  ///< Fingers are scrolling.
      coasting,  ///< Content is coasting.
    };

    /**
     * @brief Move whole points out of the accumulated fractions.
     *
     * @param step Scroll event receiving the distances.
     */
    void take_points(scroll_step_t &step);

    /**
     * @brief End the finger phase and start coasting when the fingers were fast enough.
     *
     * @param now Time of the first coasting event.
     * @param coast Whether the content may coast.
     */
    void lift(clock::time_point now, bool coast);

    bool momentum_;  ///< Whether content coasts after a flick.
    emit_t emit_;  ///< Receiver of scroll events.
    state_e state_ = state_e::idle;  ///< Current part of the scroll.
    std::deque<sample_t> samples_;  ///< Recent finger movement.
    std::optional<clock::time_point> deadline_;  ///< Time of the next tick.
    clock::time_point coast_time_;  ///< Time up to which coasting distance was emitted.
    bool coast_begun_ = false;  ///< Whether the first coasting event was emitted.
    double velocity_v_ = 0;  ///< Vertical velocity in points per second.
    double velocity_h_ = 0;  ///< Horizontal velocity in points per second.
    double remainder_v_ = 0;  ///< Vertical fraction not yet emitted.
    double remainder_h_ = 0;  ///< Horizontal fraction not yet emitted.
  };

}  // namespace platf::macos_input
