/**
 * @file tests/unit/test_video_rtp_clock.cpp
 * @brief Tests for the RTP presentation timestamps of captured and repeated frames.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <chrono>
#include <optional>

// local includes
#include <src/video_rtp_clock.h>

namespace {
  using namespace std::chrono_literals;

  const video::rtp_clock_t::time_point epoch {10s};
}  // namespace

TEST(VideoRtpClockTests, CapturedFramesUseCaptureTimeNotSendTime) {
  video::rtp_clock_t clock;
  EXPECT_EQ(clock.next(epoch + 10ms, epoch + 30ms, epoch), 900u);
  EXPECT_EQ(clock.interval(), std::nullopt);
  EXPECT_EQ(clock.next(epoch + 20ms, epoch + 40ms, epoch), 1800u);
  EXPECT_EQ(clock.interval(), video::rtp_clock_t::ticks_t {900});
}

TEST(VideoRtpClockTests, RepeatsContinueTheTimelineOfCapturedFrames) {
  video::rtp_clock_t clock;
  EXPECT_EQ(clock.next(epoch + 10ms, epoch + 18ms, epoch), 900u);
  // The repeats are sent 50 ms and 100 ms after the captured frame.
  EXPECT_EQ(clock.next(std::nullopt, epoch + 68ms, epoch), 5400u);
  EXPECT_EQ(clock.next(std::nullopt, epoch + 118ms, epoch), 9900u);
  EXPECT_EQ(clock.next(epoch + 160ms, epoch + 168ms, epoch), 14400u);
}

TEST(VideoRtpClockTests, RepeatsBeforeTheFirstCaptureUseSendTime) {
  video::rtp_clock_t clock;
  EXPECT_EQ(clock.next(std::nullopt, epoch + 1s, epoch), 90000u);
  EXPECT_EQ(clock.next(std::nullopt, epoch + 2s, epoch), 180000u);
}

TEST(VideoRtpClockTests, CapturedFrameAfterRepeatCannotMoveClockBackward) {
  video::rtp_clock_t clock;
  EXPECT_EQ(clock.next(std::nullopt, epoch + 40ms, epoch), 3600u);
  EXPECT_EQ(clock.next(epoch + 35ms, epoch + 50ms, epoch), 3601u);
  EXPECT_EQ(clock.next(epoch + 60ms, epoch + 80ms, epoch), 5400u);
}

TEST(VideoRtpClockTests, EqualCaptureTimesStillIdentifyDifferentFrames) {
  video::rtp_clock_t clock;
  EXPECT_EQ(clock.next(epoch + 20ms, epoch + 30ms, epoch), 1800u);
  EXPECT_EQ(clock.next(epoch + 20ms, epoch + 40ms, epoch), 1801u);
}

TEST(VideoRtpClockTests, WireWrapDoesNotResetClock) {
  video::rtp_clock_t clock;
  // 2^32 ticks are just beyond 47721.8588 seconds at 90 kHz.
  const auto before = epoch + 47721858811111ns;
  const auto after = epoch + 47721858855556ns;
  EXPECT_EQ(clock.next(before, before, epoch), 0xfffffffdu);
  EXPECT_EQ(clock.next(after, after, epoch), 1u);
  EXPECT_EQ(clock.interval(), video::rtp_clock_t::ticks_t {4});
  EXPECT_EQ(clock.next(before, after, epoch), 2u);
}

TEST(VideoRtpClockTests, CaptureBeforeEpochCannotUnderflow) {
  video::rtp_clock_t clock;
  EXPECT_EQ(clock.next(epoch - 1s, epoch + 1s, epoch), 0u);
  EXPECT_EQ(clock.next(epoch, epoch + 1s, epoch), 1u);
}

TEST(VideoRtpClockTests, RepeatsAreStampedWhereTheFrameWasDue) {
  video::rtp_clock_t clock;
  const auto interval = 40ms;
  EXPECT_EQ(clock.next(epoch + 10ms, epoch + 18ms, epoch, interval), 900u);
  // The first repeat is sent one and a half intervals after the captured frame, the next one interval later.
  EXPECT_EQ(clock.next(std::nullopt, epoch + 78ms, epoch, interval), 4500u);
  EXPECT_EQ(clock.next(std::nullopt, epoch + 118ms, epoch, interval), 8100u);
  // A frame captured just before the last repeat was sent still gets its own capture time.
  EXPECT_EQ(clock.next(epoch + 108ms, epoch + 126ms, epoch, interval), 9720u);
}

TEST(VideoRtpClockTests, RepeatsCatchUpAfterAStallAndNeverLead) {
  video::rtp_clock_t clock;
  const auto interval = 40ms;
  EXPECT_EQ(clock.next(epoch + 10ms, epoch + 18ms, epoch, interval), 900u);
  EXPECT_EQ(clock.next(std::nullopt, epoch + 518ms, epoch, interval), 45900u) << "a stall is not hidden";
  EXPECT_EQ(clock.next(std::nullopt, epoch + 528ms, epoch, interval), 46800u) << "an early repeat is not stamped in the future";
}
