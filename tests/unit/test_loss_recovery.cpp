/**
 * @file tests/unit/test_loss_recovery.cpp
 * @brief Test src/loss_recovery.*, partly against the RTP queues of the Moonlight client.
 */

// standard includes
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <format>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

// lib includes
#include <rs.h>

// test includes
#include "../moonlight_client_queues.h"
#include "../tests_common.h"

// local includes
#include <src/loss_recovery.h>

using namespace std::literals;

namespace stream {
  std::array<std::vector<std::string>, 2> test_send_media(std::string_view fec_status, const std::vector<std::tuple<int, int, std::size_t>> &frames, const std::vector<int> &audio, const std::array<std::size_t, 2> &expected);
}  // namespace stream

namespace {
  using loss_recovery::clock;
  using loss_recovery::outcome_e;

  /// Message from a VoidLink session: frame 98, 6 of 7 data and 0 of 2 parity packets, no gap.
  constexpr std::array<std::uint8_t, 21> LOST_TAIL {0, 0, 0, 0x62, 0x06, 0xCA, 0x06, 0xCB, 0, 0, 0, 7, 0, 2, 0, 6, 0, 0, 0x14, 0, 1};

  std::optional<loss_recovery::fec_status_t> parse(const std::array<std::uint8_t, 21> &message, std::size_t size = 21) {
    return loss_recovery::parse_fec_status({reinterpret_cast<const char *>(message.data()), size});
  }

  /// Parity packets as computed by the client.
  std::size_t client_parity(std::size_t data, std::size_t percentage) {
    return (data * percentage + 99) / 100;
  }

  /// A time during which nothing reaches the client.
  struct outage_t {
    clock::time_point begin;
    clock::time_point end;
  };

  constexpr auto PACKET_TIME = 14us;  ///< Time per video packet at the rate limit of the host.

  /// Random numbers that are the same on every platform.
  class random_t {
  public:
    explicit random_t(unsigned seed):
        engine_ {seed} {
    }

    int between(int low, int high) {
      return low + static_cast<int>(engine_() % static_cast<unsigned>(high - low + 1));
    }

  private:
    std::mt19937 engine_;
  };

  /// Sends frames through the FEC schedule to the client queue, except for what falls into an outage.
  class video_link_t {
  public:
    video_link_t(int framerate, std::vector<outage_t> outages, bool loss_active):
        framerate_ {framerate},
        outages_ {std::move(outages)},
        loss_active_ {loss_active} {
      client_start(5);
    }

    void send_frame(clock::time_point start, std::size_t data_packets) {
      advance(start);
      late_.send_owned(this, [&](const late_t &parity) {
        for (const auto &shard : parity.shards) {
          transmit(shard, start);
        }
      });

      const auto blocks = (data_packets + 211) / 212;
      ++frame_;
      auto time = start;
      for (std::size_t block = 0; block < blocks; ++block) {
        const auto data = data_packets / blocks + (block < data_packets % blocks ? 1 : 0);
        auto parity = loss_recovery::plan_parity(data, 20, loss_active_ ? loss_recovery::loss_min_parity(data, 2) : 2);
        auto shards = build_block(data, parity, static_cast<unsigned>(block), static_cast<unsigned>(blocks));
        parity_packets_ += parity.shards;

        const bool late = loss_active_ && block + 1 == blocks;
        for (std::size_t x = 0; x < (late ? data : shards.size()); ++x) {
          transmit(shards[x], time);
          time += PACKET_TIME;
        }
        if (late) {
          shards.erase(shards.begin(), shards.begin() + static_cast<std::ptrdiff_t>(data));
          const auto due = time + loss_recovery::video_parity_delay(framerate_);
          late_.add(due, this, {due, std::move(shards)});
        }
      }
    }

    client_result_t finish() {
      advance(clock::time_point::max());
      return client_stop();
    }

    std::size_t parity_packets() const {
      return parity_packets_;
    }

  private:
    using shard_t = std::vector<std::uint8_t>;

    struct late_t {
      clock::time_point due;
      std::vector<shard_t> shards;
    };

    void advance(clock::time_point now) {
      late_.send_due(now, [&](const late_t &parity) {
        auto time = parity.due;
        for (const auto &shard : parity.shards) {
          transmit(shard, time);
          time += PACKET_TIME;
        }
      });
    }

    void transmit(const shard_t &shard, clock::time_point time) {
      const bool lost = std::ranges::any_of(outages_, [time](const outage_t &outage) {
        return time >= outage.begin && time < outage.end;
      });
      if (!lost) {
        client_receive_video(shard.data());
      }
    }

    std::vector<shard_t> build_block(std::size_t data, const loss_recovery::parity_t &parity, unsigned block, unsigned blocks) {
      std::vector<shard_t> shards(data + parity.shards, shard_t(CLIENT_VIDEO_SHARD_SIZE));
      std::vector<std::uint8_t *> pointers;
      for (auto &shard : shards) {
        pointers.push_back(shard.data());
      }
      for (std::size_t x = 0; x < data; ++x) {
        client_build_video_data(pointers[x], frame_, block, blocks, sequence_ + static_cast<std::uint32_t>(x), x == 0, x + 1 == data);
      }
      auto *rs = reed_solomon_new(static_cast<int>(data), static_cast<int>(parity.shards));
      reed_solomon_encode(rs, pointers.data(), static_cast<int>(shards.size()), CLIENT_VIDEO_SHARD_SIZE);
      reed_solomon_release(rs);
      for (std::size_t x = 0; x < shards.size(); ++x) {
        client_finish_video_packet(pointers[x], frame_, block, blocks, static_cast<std::uint16_t>(sequence_ + x), static_cast<unsigned>(x), static_cast<unsigned>(data), static_cast<unsigned>(parity.percentage));
      }
      sequence_ += static_cast<std::uint32_t>(shards.size());
      return shards;
    }

    int framerate_;
    std::vector<outage_t> outages_;
    bool loss_active_;
    loss_recovery::late_packets_t<late_t> late_;
    std::uint32_t frame_ = 0;
    std::uint32_t sequence_ = 0;
    std::size_t parity_packets_ = 0;
  };

  /// Frame and outage pattern of one simulated stream.
  struct video_scenario_t {
    int framerate;
    int min_packets;  ///< Smallest frame in data packets.
    int max_packets;  ///< Largest frame in data packets.
    std::chrono::microseconds min_outage;
    std::chrono::microseconds max_outage;
    bool while_sending;  ///< Whether an outage starts while a frame is sent, or at any time.
  };

  struct video_result_t {
    unsigned lost_before = 0;  ///< Frames lost with parity directly behind the data.
    unsigned lost_after = 0;  ///< Frames lost with the schedule for loss.
    std::size_t parity_before = 0;
    std::size_t parity_after = 0;
  };

  video_result_t simulate_video(const video_scenario_t &scenario) {
    constexpr int FRAMES = 6000;
    random_t random {1};
    const auto interval = std::chrono::duration_cast<std::chrono::microseconds>(1s) / scenario.framerate;
    std::vector<std::pair<clock::time_point, std::size_t>> frames;
    std::vector<outage_t> outages;
    for (int frame = 0; frame < FRAMES; ++frame) {
      const auto start = clock::time_point {} + 1s + frame * interval + std::chrono::microseconds {random.between(0, static_cast<int>(interval.count() / 8))};
      const auto packets = random.between(scenario.min_packets, scenario.max_packets);
      frames.emplace_back(start, packets);

      // An outage in one of thirty frames
      if (random.between(1, 30) == 1) {
        const auto sent = packets + static_cast<int>(client_parity(packets, 20));
        const auto span = scenario.while_sending ? sent * PACKET_TIME : interval;
        const auto begin = start + std::chrono::microseconds {random.between(0, static_cast<int>(span.count()) - 1)};
        const auto length = std::chrono::microseconds {random.between(static_cast<int>(scenario.min_outage.count()), static_cast<int>(scenario.max_outage.count()))};
        outages.push_back({begin, begin + length});
      }
    }

    video_result_t result;
    for (const bool loss_active : {false, true}) {
      video_link_t link {scenario.framerate, outages, loss_active};
      for (const auto &[start, packets] : frames) {
        link.send_frame(start, packets);
      }
      const auto client = link.finish();
      EXPECT_EQ(client.corrupt_packets, 0);
      (loss_active ? result.lost_after : result.lost_before) = FRAMES - client.video_frames;
      (loss_active ? result.parity_after : result.parity_before) = link.parity_packets();
    }
    return result;
  }

  /// Send audio through the FEC schedule to the client queue and return what it played.
  client_result_t simulate_audio(const std::vector<outage_t> &outages, int packets, bool spaced) {
    constexpr int DURATION = 5;
    client_start(DURATION);
    random_t random {7};
    loss_recovery::late_packets_t<std::pair<clock::time_point, std::pair<std::uint16_t, unsigned>>> late;
    const auto arrives = [&](clock::time_point time) {
      client_set_time(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(time.time_since_epoch()).count()));
      return std::ranges::none_of(outages, [time](const outage_t &outage) {
        return time >= outage.begin && time < outage.end;
      });
    };

    for (int x = 0; x < packets; ++x) {
      const auto now = clock::time_point {} + 1s + x * std::chrono::milliseconds {DURATION} + std::chrono::microseconds {random.between(0, 600)};
      late.send_due(now, [&](auto &parity) {
        if (arrives(parity.first)) {
          client_receive_audio_parity(parity.second.first, parity.second.second);
        }
      });
      late.send_owned(nullptr, [&](auto &parity) {
        if (arrives(now)) {
          client_receive_audio_parity(parity.second.first, parity.second.second);
        }
      });

      const auto sequence = static_cast<std::uint16_t>(x);
      if (arrives(now)) {
        client_receive_audio_data(sequence);
      }
      if (sequence % CLIENT_AUDIO_DATA_SHARDS == CLIENT_AUDIO_DATA_SHARDS - 1) {
        for (unsigned index = 0; index < CLIENT_AUDIO_FEC_SHARDS; ++index) {
          const auto due = now + (spaced ? loss_recovery::audio_parity_delay(DURATION, index, CLIENT_AUDIO_FEC_SHARDS) : 20us * (index + 1));
          late.add(due, nullptr, {due, {static_cast<std::uint16_t>(sequence - (CLIENT_AUDIO_DATA_SHARDS - 1)), index}});
        }
      }
    }
    return client_stop();
  }
}  // namespace

/// The counts of a real message are read in network byte order.
TEST(LossRecoveryStatusTests, ParsesAReportOfALostTail) {
  const auto status = parse(LOST_TAIL);
  ASSERT_TRUE(status);
  EXPECT_EQ(status->frame, 98);
  EXPECT_EQ(status->data_packets, 7);
  EXPECT_EQ(status->received_data, 6);
  EXPECT_EQ(status->parity_packets, 2);
  EXPECT_EQ(status->received_parity, 0);
  EXPECT_EQ(status->missing_before_highest, 0);
  EXPECT_EQ(status->percentage, 20);
  EXPECT_EQ(status->block, 0);
  EXPECT_EQ(status->blocks, 1);
  EXPECT_EQ(status->outcome(), outcome_e::lost);
}

/// The client also reports frames that it repaired, and blocks that never arrived.
TEST(LossRecoveryStatusTests, TellsRepairedFramesFromLostOnes) {
  auto message = LOST_TAIL;
  message[17] = 1;  // one parity packet replaces the missing data packet
  EXPECT_EQ(parse(message)->outcome(), outcome_e::recovered);

  message[15] = 7;
  EXPECT_EQ(parse(message)->outcome(), outcome_e::block_missing);

  // Nothing was received yet
  EXPECT_EQ(parse({0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1})->outcome(), outcome_e::block_missing);
}

/// Truncated and contradictory messages are rejected.
TEST(LossRecoveryStatusTests, RejectsMalformedReports) {
  for (std::size_t size = 0; size < LOST_TAIL.size(); ++size) {
    EXPECT_FALSE(parse(LOST_TAIL, size)) << size;
  }

  const auto rejects = [](std::size_t offset, std::uint8_t value) {
    auto message = LOST_TAIL;
    message[offset] = value;
    return !parse(message);
  };
  EXPECT_TRUE(rejects(8, 1));  // more missing than sent
  EXPECT_TRUE(rejects(10, 4));  // more data packets than the header can express
  EXPECT_TRUE(rejects(13, 3));  // parity that does not match the percentage
  EXPECT_TRUE(rejects(15, 8));  // more data received than sent
  EXPECT_TRUE(rejects(17, 3));  // more parity received than sent
  EXPECT_TRUE(rejects(19, 4));  // block index out of range
  EXPECT_TRUE(rejects(20, 0));  // no blocks
  EXPECT_TRUE(rejects(20, 5));  // too many blocks
}

/// The client derives the parity packets from the percentage, so both have to agree within the header and encoder limits.
TEST(LossRecoveryParityTests, MatchesTheClientWithinTheLimits) {
  for (std::size_t percentage : {1, 5, 20, 50, 100, 255}) {
    for (std::size_t data = 1; data < 255; ++data) {
      for (std::size_t minimum : {0, 2, 4, 8, 300}) {
        const auto parity = loss_recovery::plan_parity(data, percentage, minimum);
        EXPECT_EQ(parity.shards, client_parity(data, parity.percentage)) << data << ' ' << percentage << ' ' << minimum;
        EXPECT_LE(parity.percentage, 255);
        EXPECT_LE(data + parity.shards, 255);
        if (minimum == 8 && data >= 4 && data <= 240) {
          EXPECT_GE(parity.shards, 8) << data << ' ' << percentage;
        }
      }
    }
  }
}

/// Without loss, the parity is what the client asked for. FEC that is turned off stays off.
TEST(LossRecoveryParityTests, KeepsTheConfiguredParity) {
  EXPECT_EQ(loss_recovery::plan_parity(100, 20, 2).shards, 20);
  EXPECT_EQ(loss_recovery::plan_parity(100, 20, 2).percentage, 20);
  EXPECT_EQ(loss_recovery::plan_parity(3, 20, 2).shards, 2);
  EXPECT_EQ(loss_recovery::plan_parity(3, 20, 2).percentage, 66);
  EXPECT_EQ(loss_recovery::plan_parity(212, 20, 2).shards, 43);
  EXPECT_EQ(loss_recovery::plan_parity(3, 0, 8).shards, 0);
  EXPECT_EQ(loss_recovery::plan_parity(300, 0, 0).percentage, 0);
}

/// Small blocks can be rebuilt from parity alone, large ones keep the configured percentage.
TEST(LossRecoveryParityTests, RaisesTheParityOfSmallBlocks) {
  const auto shards = [](std::size_t data) {
    return loss_recovery::plan_parity(data, 20, loss_recovery::loss_min_parity(data, 2)).shards;
  };
  EXPECT_EQ(shards(1), 3);  // limit of the 8-bit percentage
  EXPECT_EQ(shards(2), 4);
  EXPECT_EQ(shards(6), 6);
  EXPECT_EQ(shards(8), 8);
  EXPECT_EQ(shards(40), 8);
  EXPECT_EQ(shards(41), 9);
  EXPECT_EQ(shards(212), 43);
  EXPECT_EQ(loss_recovery::loss_min_parity(3, 12), 12);
}

/// Parity never waits longer than half a frame, or until the next audio packet.
TEST(LossRecoveryParityTests, KeepsParityWithinTheClientWindow) {
  EXPECT_EQ(loss_recovery::video_parity_delay(30), 8ms);
  EXPECT_EQ(loss_recovery::video_parity_delay(60), 8ms);
  EXPECT_LE(loss_recovery::video_parity_delay(120), 4167us);
  EXPECT_LE(loss_recovery::video_parity_delay(240), 2084us);
  EXPECT_GT(loss_recovery::video_parity_delay(0), 0ms);

  EXPECT_LT(loss_recovery::audio_parity_delay(5, 0, 2), 1700us);
  EXPECT_LT(loss_recovery::audio_parity_delay(5, 1, 2), 3400us);
  EXPECT_GT(loss_recovery::audio_parity_delay(5, 1, 2), 3300us);
  EXPECT_EQ(loss_recovery::audio_parity_delay(-1, 1, 2), 0ms);
}

/// A session's own next data flushes its parity, that of other sessions only waits for its deadline.
TEST(LossRecoveryLatePacketsTests, KeepsSessionsApart) {
  const auto start = clock::time_point {} + 1s;
  const int first = 0;
  const int second = 0;
  std::vector<int> sent;
  const auto send = [&sent](int value) {
    sent.push_back(value);
  };

  loss_recovery::late_packets_t<int> late;
  EXPECT_FALSE(late.wait_time(start));
  late.add(start + 5ms, &first, 1);
  late.add(start + 2ms, &second, 2);
  late.add(start + 6ms, &first, 3);
  EXPECT_EQ(late.wait_time(start), 2ms);
  EXPECT_EQ(late.wait_time(start + 3ms), 0ms);

  late.send_due(start + 1ms, send);
  EXPECT_TRUE(sent.empty());
  late.send_owned(&first, send);
  EXPECT_EQ(sent, (std::vector {1, 3}));
  late.send_due(start + 2ms, send);
  EXPECT_EQ(sent, (std::vector {1, 3, 2}));
  EXPECT_FALSE(late.wait_time(start));
}

/// Every kind of loss report turns the extra FEC on for a while.
TEST(LossRecoveryMonitorTests, IsActiveAfterLoss) {
  const auto start = clock::time_point {} + 1s;
  loss_recovery::monitor_t monitor;
  EXPECT_FALSE(monitor.active(start));

  monitor.idr_requested(start);
  EXPECT_TRUE(monitor.active(start + loss_recovery::LOSS_HOLD - 1ms));
  EXPECT_FALSE(monitor.active(start + loss_recovery::LOSS_HOLD));

  monitor.report(*parse(LOST_TAIL), start + 1min);
  EXPECT_TRUE(monitor.active(start + 1min));
  monitor.frames_invalidated(start + 2min);
  EXPECT_TRUE(monitor.active(start + 2min));
}

/// Intervals with loss are summarized once, quiet ones are not mentioned.
TEST(LossRecoveryMonitorTests, SummarizesIntervalsWithLoss) {
  const auto start = clock::time_point {} + 1s;
  loss_recovery::monitor_t monitor;
  EXPECT_FALSE(monitor.frame_sent(false, 0, start));
  EXPECT_FALSE(monitor.frame_sent(false, 0, start + 20s));

  auto recovered = *parse(LOST_TAIL);
  recovered.received_parity = 1;
  monitor.report(*parse(LOST_TAIL), start + 21s);
  monitor.report(recovered, start + 22s);
  monitor.idr_requested(start + 22s);
  EXPECT_FALSE(monitor.frame_sent(true, 5, start + 23s));
  const auto summary = monitor.frame_sent(true, 3, start + 40s);
  ASSERT_TRUE(summary);
  EXPECT_EQ(summary->to_string(), "1 frames recovered, 1 lost, 0 with a missing block, 1 key frame requests, 0 invalidations; lost frames had 6/7 data and 0/2 parity packets; 2 of 2 frames sent with late parity, 8 parity packets added");
  EXPECT_FALSE(monitor.frame_sent(false, 0, start + 60s));
}

/// The client accepts the raised parity of every block size, also when only parity arrives.
TEST(LossRecoveryClientTests, RebuildsSmallFramesFromParityAlone) {
  for (std::size_t packets = 1; packets <= 8; ++packets) {
    const auto start = clock::time_point {} + 1s;
    video_link_t link {60, {{start + 16ms, start + 17ms}}, true};
    link.send_frame(start, packets);
    link.send_frame(start + 16ms, packets);
    link.send_frame(start + 33ms, packets);
    const auto client = link.finish();
    EXPECT_EQ(client.video_frames, 3) << packets;
    EXPECT_EQ(client.corrupt_packets, 0) << packets;
    EXPECT_EQ(client.video_status_reports, 1) << packets;
    const auto status = loss_recovery::parse_fec_status({reinterpret_cast<const char *>(client.last_status), sizeof(client.last_status)});
    ASSERT_TRUE(status) << packets;
    EXPECT_EQ(status->outcome(), outcome_e::recovered) << packets;
  }
}

/// Late parity of the last block does not disturb frames of several blocks.
TEST(LossRecoveryClientTests, KeepsLargeFramesIntact) {
  const auto start = clock::time_point {} + 1s;
  // Four packets are missing in the first block of the second frame, and four in the last one
  video_link_t link {60, {{start + 16ms + 20 * PACKET_TIME, start + 16ms + 24 * PACKET_TIME}, {start + 16ms + 500 * PACKET_TIME, start + 16ms + 504 * PACKET_TIME}}, true};
  for (int frame = 0; frame < 4; ++frame) {
    link.send_frame(start + frame * 16ms, 500);
  }
  const auto client = link.finish();
  EXPECT_EQ(client.video_frames, 4);
  EXPECT_EQ(client.corrupt_packets, 0);
  EXPECT_EQ(client.video_status_reports, 2);
}

namespace {
  /// Header fields of a sent video packet.
  struct sent_video_t {
    unsigned sequence;
    unsigned frame;
    unsigned index;
    unsigned data;
    unsigned percentage;
  };

  sent_video_t parse_video(const std::string &packet) {
    const auto byte = [&packet](std::size_t offset) {
      return static_cast<unsigned>(static_cast<std::uint8_t>(packet.at(offset)));
    };
    const auto little = [&byte](std::size_t offset) {
      return byte(offset) | byte(offset + 1) << 8 | byte(offset + 2) << 16 | byte(offset + 3) << 24;
    };
    const auto fec = little(28);
    return {byte(2) << 8 | byte(3), little(20), fec >> 12 & 0x3FF, fec >> 22, fec >> 4 & 0xFF};
  }

  /// Send two frames of a session with a frame of another session in between, and return the packets of a session.
  std::vector<sent_video_t> send_video(std::string_view fec_status, std::size_t expected, bool second_session) {
    // Three data packets each
    const auto sent = stream::test_send_media(fec_status, {{0, 1, 3000}, {1, 101, 3000}, {0, 2, 3000}}, {}, {expected, 0});
    EXPECT_EQ(sent[0].size(), expected);
    std::vector<sent_video_t> packets;
    for (const auto &packet : sent[0]) {
      if (const auto header = parse_video(packet); (header.frame > 100) == second_session) {
        packets.push_back(header);
      }
    }
    return packets;
  }
}  // namespace

/// The video thread adds parity after a loss report, and each session's packets stay in order.
TEST(LossRecoverySenderTests, SendsMoreVideoParityAfterALossReport) {
  const std::string_view report {reinterpret_cast<const char *>(LOST_TAIL.data()), LOST_TAIL.size()};
  for (const bool loss : {false, true}) {
    const unsigned parity = loss ? 4 : 2;
    for (const bool second_session : {false, true}) {
      const auto packets = send_video(loss ? report : ""sv, 3 * (3 + parity), second_session);
      ASSERT_EQ(packets.size(), (second_session ? 1 : 2) * (3 + parity));
      for (unsigned x = 0; x < packets.size(); ++x) {
        EXPECT_EQ(packets[x].sequence, x);
        EXPECT_EQ(packets[x].frame, (second_session ? 101 : 1) + x / (3 + parity));
        EXPECT_EQ(packets[x].index, x % (3 + parity));
        EXPECT_EQ(packets[x].data, 3);
        EXPECT_EQ(client_parity(3, packets[x].percentage), parity);
      }
    }
  }
}

/// The audio parity goes out before the session's next data, with the content of its own block.
TEST(LossRecoverySenderTests, SendsAudioParityBeforeTheNextBlock) {
  const auto sent = stream::test_send_media({}, {}, {0, 0, 0, 0, 0, 0, 0, 0}, {0, 12});
  ASSERT_EQ(sent[1].size(), 12);
  for (std::size_t x = 0; x < sent[1].size(); ++x) {
    const auto &packet = sent[1][x];
    const auto position = x % 6;
    const auto block = static_cast<char>(x / 6 * 4);
    if (position < 4) {
      EXPECT_EQ(packet[1], 97) << x;
      EXPECT_EQ(packet[3], static_cast<char>(block + position)) << x;
      EXPECT_EQ(packet[12], static_cast<char>(block + position)) << x;
    } else {
      EXPECT_EQ(packet[1], 127) << x;
      EXPECT_EQ(packet[12], static_cast<char>(position - 4)) << x;
      EXPECT_EQ(packet[15], block) << x;
    }
  }

  // Both parity packets repair the block: P = A * D over GF(256) with the matrix of the client
  auto *rs = reed_solomon_new(4, 2);
  constexpr std::array<unsigned char, 8> matrix {0x77, 0x40, 0x38, 0x0e, 0xc7, 0xa7, 0x0d, 0x6c};
  std::ranges::copy(matrix, rs->p);
  std::array<std::array<std::uint8_t, 100>, 6> shards {};
  std::array<std::uint8_t *, 6> pointers {};
  for (std::size_t x = 0; x < shards.size(); ++x) {
    pointers[x] = shards[x].data();
    if (x < 4) {
      shards[x].fill(static_cast<std::uint8_t>(4 + x));
    }
  }
  reed_solomon_encode(rs, pointers.data(), 6, 100);
  reed_solomon_release(rs);
  for (std::size_t x = 0; x < 2; ++x) {
    EXPECT_EQ(sent[1][10 + x].substr(24), std::string(reinterpret_cast<const char *>(shards[4 + x].data()), 100));
  }
}

/// Compare lost frames with and without the schedule for loss, for loss patterns like those in reports of a Wi-Fi client.
TEST(LossRecoverySimulationTests, LosesFewerVideoFramesInBursts) {
  const auto run = [](const std::string &name, const video_scenario_t &scenario) {
    const auto result = simulate_video(scenario);
    ::testing::Test::RecordProperty(name, std::format("lost {} -> {}, parity {} -> {}", result.lost_before, result.lost_after, result.parity_before, result.parity_after));
    return result;
  };

  // Three or four packets in a row
  const auto small_run = run("small_frames_run", {60, 2, 8, 3 * PACKET_TIME, 4 * PACKET_TIME, true});
  EXPECT_GT(small_run.lost_before, 0);
  EXPECT_EQ(small_run.lost_after, 0);

  // The rest of the frame, up to a few milliseconds
  const auto small_short = run("small_frames_0.5_to_4_ms", {60, 2, 8, 500us, 4ms, true});
  EXPECT_LT(small_short.lost_after * 10, small_short.lost_before);

  // Up to most of a frame
  const auto small_long = run("small_frames_1_to_15_ms", {60, 2, 8, 1ms, 15ms, true});
  EXPECT_LT(small_long.lost_after, small_long.lost_before * 3 / 4);
  const auto small_any = run("small_frames_1_to_15_ms_any_time", {60, 2, 8, 1ms, 15ms, false});
  EXPECT_LT(small_any.lost_after, small_any.lost_before);

  const auto small_120 = run("small_frames_1_to_15_ms_120_fps", {120, 2, 8, 1ms, 15ms, true});
  EXPECT_LE(small_120.lost_after, small_120.lost_before);

  // Larger frames mostly lack more data than they have parity
  const auto large = run("large_frames_0.5_to_4_ms", {60, 30, 130, 500us, 4ms, true});
  EXPECT_LE(large.lost_after, large.lost_before);
  EXPECT_LT(large.parity_after, large.parity_before * 102 / 100);
}

/// Compare the audio that the client plays with parity directly behind the data and with spaced parity.
TEST(LossRecoverySimulationTests, LosesLessAudioInBursts) {
  constexpr int PACKETS = 60000;
  const auto run = [](const std::string &name, std::chrono::microseconds min, std::chrono::microseconds max) {
    random_t random {3};
    std::vector<outage_t> outages;
    for (int x = 0; x < PACKETS * 5 / 200 - 2; ++x) {
      const auto begin = clock::time_point {} + 1100ms + x * 200ms + std::chrono::microseconds {random.between(0, 180000)};
      outages.push_back({begin, begin + std::chrono::microseconds {random.between(static_cast<int>(min.count()), static_cast<int>(max.count()))}});
    }
    const auto before = simulate_audio(outages, PACKETS, false);
    const auto after = simulate_audio(outages, PACKETS, true);
    EXPECT_EQ(before.corrupt_packets + after.corrupt_packets, 0);
    ::testing::Test::RecordProperty(name, std::format("outages {}, lost packets {} -> {}", outages.size(), PACKETS - 4 - before.audio_packets, PACKETS - 4 - after.audio_packets));
    return std::pair {PACKETS - before.audio_packets, PACKETS - after.audio_packets};
  };

  const auto none = run("audio_none", 0us, 0us);
  EXPECT_EQ(none.first, none.second);
  const auto lossless = none.second;

  const auto brief = run("audio_0.1_to_3_ms", 100us, 3ms);
  EXPECT_GT(brief.first, lossless);
  EXPECT_EQ(brief.second, lossless);

  const auto medium = run("audio_1_to_8_ms", 1ms, 8ms);
  EXPECT_LT(medium.second, medium.first);
  const auto longer = run("audio_5_to_15_ms", 5ms, 15ms);
  EXPECT_LE(longer.second, longer.first);
}
