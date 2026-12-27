/**
 * @file tests/unit/test_direct_video.cpp
 * @brief Test src/direct_video.*.
 */
// test includes
#include "../tests_common.h"

// standard includes
#include <chrono>
#include <string>
#include <thread>

// local includes
#include <src/direct_video.h>

using namespace std::literals;
using direct_video::push_e;

TEST(DirectVideoTest, FramesDatagramsWithBigEndianLength) {
  std::string batch;
  EXPECT_TRUE(direct_video::append_datagram(batch, "ab", std::string(256, 'x')));
  EXPECT_TRUE(direct_video::append_datagram(batch, {}, "c"));
  EXPECT_EQ(batch, "\x01\x02"s + "ab" + std::string(256, 'x') + "\x00\x01"s + "c");
}

TEST(DirectVideoTest, RejectsEmptyAndOversizedDatagrams) {
  std::string batch;
  EXPECT_FALSE(direct_video::append_datagram(batch, {}, {}));
  EXPECT_FALSE(direct_video::append_datagram(batch, "a", std::string(direct_video::MAX_DATAGRAM_SIZE, 'x')));
  EXPECT_TRUE(batch.empty());
  EXPECT_TRUE(direct_video::append_datagram(batch, {}, std::string(direct_video::MAX_DATAGRAM_SIZE, 'x')));
}

TEST(DirectVideoTest, KeepsBatchesInOrder) {
  direct_video::channel_t channel;
  int wakes = 0;
  channel.on_wake([&wakes] {
    ++wakes;
  });
  EXPECT_FALSE(channel.pop());
  EXPECT_EQ(channel.push("one"), push_e::queued);
  EXPECT_EQ(channel.push("two"), push_e::queued);
  EXPECT_EQ(wakes, 2);
  EXPECT_EQ(channel.pop(), "one");
  EXPECT_EQ(channel.pop(), "two");
  EXPECT_FALSE(channel.pop());
}

TEST(DirectVideoTest, OverflowDropsFramesUntilIdr) {
  direct_video::channel_t channel {10};
  EXPECT_TRUE(channel.begin_frame(false));
  EXPECT_EQ(channel.push("123456"), push_e::queued);
  EXPECT_EQ(channel.push("7890"), push_e::queued);
  EXPECT_EQ(channel.push("x"), push_e::overflow);
  EXPECT_EQ(channel.push("x"), push_e::dropped);
  EXPECT_FALSE(channel.pop());
  EXPECT_FALSE(channel.begin_frame(false));
  EXPECT_TRUE(channel.begin_frame(true));
  EXPECT_EQ(channel.push("x"), push_e::queued);
  EXPECT_TRUE(channel.begin_frame(false));
}

TEST(DirectVideoTest, UnfinishedWriteCountsAgainstLimit) {
  direct_video::channel_t channel {10};
  ASSERT_EQ(channel.push("1234567890"), push_e::queued);
  ASSERT_TRUE(channel.pop());
  EXPECT_EQ(channel.push("x"), push_e::overflow);
  channel.sent();
  EXPECT_TRUE(channel.begin_frame(true));
  EXPECT_EQ(channel.push("1234567890"), push_e::queued);
}

TEST(DirectVideoTest, CloseWakesBothSidesOnce) {
  direct_video::channel_t channel;
  int wakes = 0;
  channel.on_wake([&wakes] {
    ++wakes;
  });
  ASSERT_EQ(channel.push("data"), push_e::queued);
  std::thread closer {[&channel] {
    std::this_thread::sleep_for(20ms);
    channel.close();
    channel.close();
  }};
  EXPECT_FALSE(channel.wait_for_reader(10s));
  closer.join();
  EXPECT_EQ(wakes, 2);
  EXPECT_FALSE(channel.active());
  EXPECT_FALSE(channel.begin_frame(true));
  EXPECT_EQ(channel.push("data"), push_e::dropped);
  EXPECT_FALSE(channel.pop());
}

TEST(DirectVideoTest, WaitsForReader) {
  direct_video::channel_t channel;
  EXPECT_FALSE(channel.wait_for_reader(1ms));
  channel.reader_started();
  EXPECT_TRUE(channel.wait_for_reader(0ms));
}

TEST(DirectVideoTest, TokenWorksOnce) {
  const auto offer = direct_video::offer();
  EXPECT_EQ(offer.token.size(), 36U);
  EXPECT_NE(offer.token, direct_video::offer().token);
  EXPECT_FALSE(direct_video::claim(""));
  EXPECT_FALSE(direct_video::claim(offer.token.substr(1)));
  EXPECT_FALSE(offer.channel->claimed());

  const auto claimed = direct_video::claim(offer.token);
  ASSERT_TRUE(claimed);
  EXPECT_EQ(claimed.get(), offer.channel.get());
  EXPECT_TRUE(offer.channel->claimed());
  EXPECT_FALSE(direct_video::claim(offer.token));
}

TEST(DirectVideoTest, ClosedOrReleasedOffersCannotBeClaimed) {
  const auto closed = direct_video::offer();
  closed.channel->close();
  EXPECT_FALSE(direct_video::claim(closed.token));

  auto released = direct_video::offer();
  released.channel.reset();
  EXPECT_FALSE(direct_video::claim(released.token));
}

TEST(DirectVideoTest, ReleasingTheClaimClosesTheChannel) {
  const auto offer = direct_video::offer();
  auto claimed = direct_video::claim(offer.token);
  auto copy = claimed;
  claimed.reset();
  EXPECT_TRUE(offer.channel->active());
  copy.reset();
  EXPECT_FALSE(offer.channel->active());
}
