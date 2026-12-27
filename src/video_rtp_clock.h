/**
 * @file src/video_rtp_clock.h
 * @brief RTP presentation timestamps for captured and repeated video frames.
 */
#pragma once

// standard includes
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>

namespace video {
  /**
   * @brief Presentation clock of one video session.
   *
   * Captured frames are stamped with their capture time. Repeated frames have none, so they are
   * stamped with the time they are sent, back-dated by the delay of the last captured frame. That
   * keeps both kinds of frames on one timeline.
   *
   * The first repeat is sent late on purpose, see repeat_pacer_t. Repeats are therefore stamped up to one
   * interval earlier, where the frame was due, which keeps the spacing that a client sees even and leaves
   * room for a captured frame that follows.
   */
  class rtp_clock_t {
  public:
    using time_point = std::chrono::steady_clock::time_point;  ///< Time on the clock of the capture timestamps.
    using ticks_t = std::chrono::duration<std::int64_t, std::ratio<1, 90000>>;  ///< Ticks of the 90 kHz RTP video clock.

    /**
     * @brief Get the RTP timestamp of the next frame.
     *
     * @param capture Capture time of the frame, or empty when it repeats the previous frame.
     * @param frame_start Time at which sending the frame starts.
     * @param epoch Time that corresponds to RTP timestamp zero.
     * @param repeat_interval Time between repeats, or zero to stamp repeats only by the time they are sent.
     * @return RTP timestamp, later than that of the previous frame apart from the 32-bit wrap.
     */
    std::uint32_t next(std::optional<time_point> capture, time_point frame_start, time_point epoch, time_point::duration repeat_interval = {}) {
      if (capture) {
        delay_ = std::max(frame_start - *capture, time_point::duration::zero());
      }
      auto ticks = std::max(std::chrono::round<ticks_t>(capture.value_or(frame_start - delay_) - epoch), ticks_t::zero());

      if (!capture && last_) {
        // Further behind than one interval the stream has stalled, and the timeline must catch up.
        const auto interval = std::chrono::round<ticks_t>(repeat_interval);
        if (const auto due = *last_ + interval; due < ticks && ticks - due < interval) {
          ticks = due;
        }
      }

      // A captured frame can predate a repeat that was sent just before it.
      if (last_ && ticks <= *last_) {
        ticks = *last_ + ticks_t {1};
      }

      interval_ = last_ ? std::optional {ticks - *last_} : std::nullopt;
      last_ = ticks;

      // Truncate only here, so that the wrap of the wire format does not reset the clock.
      return static_cast<std::uint32_t>(ticks.count());
    }

    /**
     * @brief Get the time between the last two frames, as the client sees it.
     *
     * @return Interval, or empty before the second frame.
     */
    [[nodiscard]] std::optional<ticks_t> interval() const {
      return interval_;
    }

  private:
    time_point::duration delay_ {};  ///< Time from capturing the last captured frame to sending it.
    std::optional<ticks_t> last_;  ///< Timestamp of the last frame, without the 32-bit wrap.
    std::optional<ticks_t> interval_;  ///< Time between the last two frames.
  };
}  // namespace video
