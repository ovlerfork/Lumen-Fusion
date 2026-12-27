/**
 * @file src/video_repeat_pacer.h
 * @brief Pacing of repeated frames while the screen is static.
 */
#pragma once

// standard includes
#include <algorithm>
#include <chrono>

namespace video {
  /**
   * @brief Get the rate at which unchanged frames are repeated when the user did not set one.
   *
   * ScreenCaptureKit only delivers changed frames, so on macOS a repeat rate below that of the stream
   * makes the frame times uneven whenever the screen is partly idle.
   *
   * @param framerate Frame rate of the stream.
   * @return Frames per second.
   */
  constexpr double default_minimum_fps(int framerate) {
#ifdef __APPLE__
    return std::max(framerate, 1);
#else
    return std::max(framerate / 2, 1);
#endif
  }

  /**
   * @brief Get the time between repeats of an unchanged frame.
   *
   * @param framerate Frame rate of the stream.
   * @param minimum_fps_target Configured repeat rate, or zero for the default.
   * @return Time between repeats.
   */
  inline std::chrono::steady_clock::duration repeat_interval(int framerate, double minimum_fps_target) {
    const auto rate = minimum_fps_target > 0.0 ? minimum_fps_target : default_minimum_fps(framerate);
    return std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double> {1.0 / rate});
  }

  /**
   * @brief Decides when to repeat the last frame while the capture source delivers nothing new.
   *
   * The first repeat comes at least one and a half frames after a captured frame, so that a frame that
   * is captured slightly late is not preceded by a repeat.
   */
  class repeat_pacer_t {
  public:
    using clock = std::chrono::steady_clock;  ///< Clock for frame times.

    /**
     * @brief Create a pacer.
     *
     * @param framerate Frame rate of the stream.
     * @param minimum_fps Rate at which frames are repeated, greater than zero.
     * @param now Current time.
     */
    repeat_pacer_t(int framerate, double minimum_fps, clock::time_point now):
        next_ {std::chrono::duration_cast<clock::duration>(std::chrono::duration<double> {1.0 / minimum_fps})},
        first_ {std::max(next_, clock::duration {std::chrono::seconds {1}} * 3 / 2 / std::max(framerate, 1))},
        due_ {now + first_} {
    }

    /**
     * @brief Record that a captured frame is encoded.
     *
     * @param now Current time.
     */
    void captured(clock::time_point now) {
      due_ = now + first_;
    }

    /**
     * @brief Record that the last frame is encoded again.
     *
     * @param now Current time.
     */
    void repeated(clock::time_point now) {
      // Keep the rhythm when waking up late, but start over after a stall or an early repeat for an IDR request.
      const auto next = due_ + next_;
      due_ = now >= due_ && next > now ? next : now + next_;
    }

    /**
     * @brief Get the time to wait for a captured frame before repeating the last one.
     *
     * @param now Current time.
     * @return Remaining time, never negative.
     */
    [[nodiscard]] clock::duration timeout(clock::time_point now) const {
      return std::max(due_ - now, clock::duration::zero());
    }

  private:
    clock::duration next_;  ///< Time between repeats.
    clock::duration first_;  ///< Time from a captured frame to its first repeat.
    clock::time_point due_;  ///< Time of the next repeat.
  };
}  // namespace video
