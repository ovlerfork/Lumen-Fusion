/**
 * @file tests/unit/test_video_repeat_pacer.cpp
 * @brief Tests for the pacing of repeated frames.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <algorithm>
#include <chrono>
#include <optional>

// local includes
#include <src/video_repeat_pacer.h>
#include <src/video_rtp_clock.h>

namespace {
  using namespace std::chrono_literals;
  using pacer_t = video::repeat_pacer_t;

  const pacer_t::clock::time_point start {1s};
}  // namespace

TEST(VideoRepeatPacerTests, DefaultRate) {
#ifdef __APPLE__
  EXPECT_EQ(video::default_minimum_fps(30), 30);
#else
  EXPECT_EQ(video::default_minimum_fps(30), 15);
#endif
  EXPECT_GT(video::default_minimum_fps(1), 0);
  EXPECT_GT(video::default_minimum_fps(0), 0);
}

TEST(VideoRepeatPacerTests, LeavesRoomForLateFrames) {
  pacer_t pacer {25, 25, start};
  EXPECT_EQ(pacer.timeout(start), 60ms);
  EXPECT_EQ(pacer.timeout(start + 41ms), 19ms);
  EXPECT_EQ(pacer.timeout(start + 61ms), 0ms);

  pacer.captured(start + 41ms);
  EXPECT_EQ(pacer.timeout(start + 41ms), 60ms);
}

TEST(VideoRepeatPacerTests, KeepsRhythmWhenWakingUpLate) {
  pacer_t pacer {25, 25, start};
  pacer.repeated(start + 63ms);
  EXPECT_EQ(pacer.timeout(start + 63ms), 37ms);
}

TEST(VideoRepeatPacerTests, StartsOverAfterStall) {
  pacer_t pacer {25, 25, start};
  pacer.repeated(start + 500ms);
  EXPECT_EQ(pacer.timeout(start + 500ms), 40ms);
}

TEST(VideoRepeatPacerTests, StartsOverAfterEarlyRepeat) {
  pacer_t pacer {25, 25, start};
  pacer.repeated(start + 10ms);
  EXPECT_EQ(pacer.timeout(start + 10ms), 40ms);
}

TEST(VideoRepeatPacerTests, LowerRateSetByUser) {
  pacer_t pacer {50, 10, start};
  EXPECT_EQ(pacer.timeout(start), 100ms);
  pacer.repeated(start + 100ms);
  EXPECT_EQ(pacer.timeout(start + 100ms), 100ms);
}

/**
 * The screen changes, is static for two and a half frames, and changes again. The client used to see
 * the repeat right after the captured frame and then a gap of several frames.
 */
TEST(VideoRepeatPacerTests, PartlyIdleScreenHasEvenTimestamps) {
  constexpr auto frame = 40ms;
  constexpr auto capture_delay = 2ms;
  constexpr auto encode_delay = 6ms;

  pacer_t pacer {25, 25, start};
  video::rtp_clock_t rtp_clock;
  auto shortest = std::chrono::duration<double, std::milli>::max();
  auto longest = std::chrono::duration<double, std::milli>::zero();

  auto now = start;
  auto capture = start + frame;
  int captured = 0;
  int repeated = 0;
  while (captured < 50) {
    const auto wait = pacer.timeout(now);
    if (const auto arrival = capture + capture_delay; arrival <= now + wait) {
      now = std::max(now, arrival);
      pacer.captured(now);
      rtp_clock.next(capture, now + encode_delay, start);
      capture += ++captured % 5 ? frame : frame * 7 / 2;
    } else {
      now += wait;
      pacer.repeated(now);
      rtp_clock.next(std::nullopt, now + encode_delay, start);
      ++repeated;
    }
    if (const auto interval = rtp_clock.interval()) {
      shortest = std::min<std::chrono::duration<double, std::milli>>(shortest, *interval);
      longest = std::max<std::chrono::duration<double, std::milli>>(longest, *interval);
    }
  }

  EXPECT_GT(repeated, 0);
  EXPECT_GE(shortest, 39ms);
  EXPECT_LE(longest, 61ms);
}
