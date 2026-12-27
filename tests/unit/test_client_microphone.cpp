/**
 * @file tests/unit/test_client_microphone.cpp
 * @brief Test src/client_microphone.*.
 */
#include "../tests_common.h"

// standard includes
#include <algorithm>
#include <chrono>
#include <cmath>
#include <mutex>
#include <numbers>
#include <optional>
#include <thread>

// lib includes
#include <opus/opus.h>

// local includes
#include <src/client_extensions.h>
#include <src/client_microphone.h>
#include <src/config.h>
#include <src/utility.h>

using namespace std::literals;
using boost::asio::ip::udp;
using client_mic::FRAME_SAMPLES;

namespace {
  constexpr std::uint32_t KEY_ID = 0x01020304;

  crypto::aes_t test_key(std::uint8_t last = 0xff) {
    return {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, last};
  }

  std::string bytes(std::string_view hex) {
    std::string result;
    for (std::size_t i = 0; i + 1 < hex.size(); i += 2) {
      result.push_back(static_cast<char>(std::stoi(std::string {hex.substr(i, 2)}, nullptr, 16)));
    }
    return result;
  }

  std::string datagram(std::uint16_t sequence, std::uint32_t timestamp_ms, std::string_view opus, const crypto::aes_t *key = nullptr) {
    std::string result {'\0', '\x61'};
    for (int i = 0; i < 2; ++i) {
      result.push_back(static_cast<char>(sequence >> (8 * i)));
    }
    for (int i = 0; i < 4; ++i) {
      result.push_back(static_cast<char>(timestamp_ms >> (8 * i)));
    }
    result += "\x78\x56\x34\x12"sv;
    if (!key) {
      return result.append(opus);
    }

    crypto::aes_t iv(16);
    const auto counter = util::endian::big<std::uint32_t>(KEY_ID + sequence);
    std::memcpy(iv.data(), &counter, sizeof(counter));
    std::array<std::uint8_t, 2048> ciphertext;
    crypto::cipher::cbc_t cipher {*key, true};
    const auto size = cipher.encrypt(opus, ciphertext.data(), &iv);
    return result.append(reinterpret_cast<const char *>(ciphertext.data()), static_cast<std::size_t>(size));
  }

  /**
   * @brief Encode a sine wave the way VoidLink encodes its microphone.
   */
  std::vector<std::string> encode_tone(std::size_t packets, double frequency = 440, double amplitude = 0.5) {
    int status;
    std::unique_ptr<OpusEncoder, decltype(&opus_encoder_destroy)> encoder {opus_encoder_create(client_mic::SAMPLE_RATE, 1, OPUS_APPLICATION_VOIP, &status), opus_encoder_destroy};
    opus_encoder_ctl(encoder.get(), OPUS_SET_BITRATE(64000));
    opus_encoder_ctl(encoder.get(), OPUS_SET_COMPLEXITY(5));

    std::vector<std::string> result;
    std::array<float, FRAME_SAMPLES> pcm;
    for (std::size_t packet = 0; packet < packets; ++packet) {
      for (std::size_t i = 0; i < pcm.size(); ++i) {
        pcm[i] = static_cast<float>(amplitude * std::sin(2 * std::numbers::pi * frequency * static_cast<double>(packet * FRAME_SAMPLES + i) / client_mic::SAMPLE_RATE));
      }
      std::array<unsigned char, 1400> data;
      const auto size = opus_encode_float(encoder.get(), pcm.data(), FRAME_SAMPLES, data.data(), data.size());
      result.emplace_back(reinterpret_cast<const char *>(data.data()), static_cast<std::size_t>(size));
    }
    return result;
  }

  double rms(std::span<const float> samples) {
    double sum = 0;
    for (const auto sample : samples) {
      sum += sample * sample;
    }
    return samples.empty() ? 0 : std::sqrt(sum / static_cast<double>(samples.size()));
  }

  /**
   * @brief Measure the amplitude of one frequency.
   */
  double amplitude_at(std::span<const float> samples, double frequency) {
    double sine = 0;
    double cosine = 0;
    for (std::size_t i = 0; i < samples.size(); ++i) {
      const auto angle = 2 * std::numbers::pi * frequency * static_cast<double>(i) / client_mic::SAMPLE_RATE;
      sine += samples[i] * std::sin(angle);
      cosine += samples[i] * std::cos(angle);
    }
    return 2 * std::hypot(sine, cosine) / static_cast<double>(samples.size());
  }

  /**
   * @brief Drive a source with a simulated clock.
   */
  struct source_test_t {
    client_mic::source_t source;
    client_mic::clock::time_point start {1h};
    std::vector<float> played;

    bool push(std::uint16_t sequence, std::string_view opus, std::chrono::milliseconds at) {
      return source.push(sequence, static_cast<std::uint32_t>(at.count()), opus, start + at);
    }

    bool pull(std::chrono::milliseconds at) {
      std::array<float, FRAME_SAMPLES> frame;
      const bool active = source.pull(frame, start + at);
      played.insert(played.end(), frame.begin(), frame.end());
      return active;
    }
  };

  /**
   * @brief Output that records samples and consumes them in real time, or at the pace of the test.
   */
  class fake_output_t: public platf::mic_output_t {
  public:
    struct record_t {
      std::mutex mutex;
      std::vector<float> samples;
      bool present = true;
      bool released = false;
      std::optional<std::size_t> consumed;  ///< Samples consumed so far. Empty to consume in real time.
    };

    explicit fake_output_t(std::shared_ptr<record_t> record):
        _record {std::move(record)} {
    }

    ~fake_output_t() override {
      std::lock_guard lock {_record->mutex};
      _record->released = true;
    }

    bool maintain() override {
      std::lock_guard lock {_record->mutex};
      if (_record->present && !_started) {
        _started = client_mic::clock::now();
        _written = 0;
      } else if (!_record->present) {
        _started.reset();
      }
      return _record->present;
    }

    std::size_t buffered() const override {
      const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(client_mic::clock::now() - *_started).count();
      std::lock_guard lock {_record->mutex};
      const auto consumed = _record->consumed.value_or(static_cast<std::size_t>(elapsed * 48 / 1000));
      return _written > consumed ? _written - consumed : 0;
    }

    void write(std::span<const float> samples) override {
      _written += samples.size();
      std::lock_guard lock {_record->mutex};
      _record->samples.insert(_record->samples.end(), samples.begin(), samples.end());
    }

  private:
    std::shared_ptr<record_t> _record;
    std::optional<client_mic::clock::time_point> _started;
    std::size_t _written = 0;
  };

  /**
   * @brief Wait up to five seconds for a condition.
   */
  bool wait_for(const auto &condition) {
    for (const auto end = client_mic::clock::now() + 5s; !condition() && client_mic::clock::now() < end;) {
      std::this_thread::sleep_for(1ms);
    }
    return condition();
  }

  /**
   * @brief Let an output at the pace of the test play one frame, and wait until the service has refilled it.
   *
   * Playing one frame for each packet sent keeps a busy machine from delaying only one of the two.
   */
  bool play_frame(fake_output_t::record_t &record) {
    std::size_t consumed;
    {
      std::lock_guard lock {record.mutex};
      consumed = *record.consumed += FRAME_SAMPLES;
    }
    return wait_for([&]() {
      std::lock_guard lock {record.mutex};
      return record.samples.size() > consumed;
    });
  }

  /**
   * @brief Wait until a session has received a number of packets.
   *
   * The service holds back the first two packets until a third one confirms the client.
   */
  bool wait_for_packets(const client_mic::service_t &service, std::uint32_t id, std::uint64_t sent) {
    return sent < 3 || wait_for([&]() {
      const auto stats = service.stats(id);
      return stats && stats->accepted + stats->late >= sent;
    });
  }

  udp::endpoint endpoint(const std::string &address, std::uint16_t port) {
    return {boost::asio::ip::make_address(address), port};
  }

  client_mic::session_params_t session(std::uint32_t id, const std::string &address, bool encrypted = true, std::uint8_t last_key_byte = 0xff) {
    return {id, boost::asio::ip::make_address(address), encrypted, test_key(last_key_byte), KEY_ID};
  }
}  // namespace

TEST(ClientMicPacketTest, ParsesSpecifiedPackets) {
  const auto plain = bytes("0061010014000000" "78563412" "f8fffe");
  const auto packet = client_mic::parse_packet(plain);
  ASSERT_TRUE(packet);
  EXPECT_EQ(packet->sequence, 1);
  EXPECT_EQ(packet->timestamp_ms, 20U);
  EXPECT_EQ(packet->payload, bytes("f8fffe"));
  EXPECT_EQ(client_mic::opus_samples(packet->payload), FRAME_SAMPLES);
}

TEST(ClientMicPacketTest, RejectsMalformedPackets) {
  EXPECT_FALSE(client_mic::parse_packet(""));
  EXPECT_FALSE(client_mic::parse_packet(bytes("0061")));
  EXPECT_FALSE(client_mic::parse_packet(bytes("006101001400000078563412")));
  EXPECT_FALSE(client_mic::parse_packet(bytes("006001001400000078563412f8fffe")));
  EXPECT_FALSE(client_mic::parse_packet(bytes("006101001400000078563412") + std::string(1389, 'x')));
  EXPECT_EQ(client_mic::opus_samples(""), 0U);
  // Code 3 packet that announces zero frames
  EXPECT_EQ(client_mic::opus_samples(bytes("fb00")), 0U);
}

TEST(ClientMicPacketTest, DecryptsSpecifiedPackets) {
  struct case_t {
    const char *packet;
    const char *iv;
    std::uint16_t sequence;
  };
  for (const auto &[hex, iv_hex, sequence] : {
         case_t {"006101001400000078563412" "4988d1c9cde329701a9d1350dbd92a74", "01020305", 1},
         case_t {"0061ffffecff130078563412" "b59400d9548c26560eb0dbdecf33dd74", "01030303", 65535},
       }) {
    const auto raw = bytes(hex);
    const auto packet = client_mic::parse_packet(raw);
    ASSERT_TRUE(packet);
    EXPECT_EQ(packet->sequence, sequence);

    crypto::aes_t iv(16);
    std::ranges::copy(bytes(iv_hex), iv.begin());
    crypto::cipher::cbc_t cipher {test_key(), true};
    std::vector<std::uint8_t> plaintext;
    ASSERT_EQ(cipher.decrypt(packet->payload, plaintext, &iv), 0);
    EXPECT_EQ(plaintext, (std::vector<std::uint8_t> {0xf8, 0xff, 0xfe}));

    const auto key = test_key();
    EXPECT_EQ(datagram(sequence, packet->timestamp_ms, bytes("f8fffe"), &key), raw);

    // The same object must recover after a failure.
    crypto::aes_t wrong_iv(16);
    EXPECT_NE(cipher.decrypt(packet->payload.substr(1), plaintext, &iv), 0);
    EXPECT_NE(cipher.decrypt("", plaintext, &iv), 0);
    EXPECT_EQ(cipher.decrypt(packet->payload, plaintext, &iv), 0);
  }
}

TEST(ClientMicSourceTest, SpecifiedSilenceDecodesToSilence) {
  source_test_t test;
  for (int i = 0; i < 4; ++i) {
    EXPECT_TRUE(test.push(static_cast<std::uint16_t>(i), bytes("f8fffe"), i * 20ms));
  }
  EXPECT_TRUE(test.pull(60ms));
  EXPECT_TRUE(std::ranges::all_of(test.played, [](float sample) {
    return std::abs(sample) < 0.0001f;
  }));
}

TEST(ClientMicSourceTest, ReorderedPacketsPlayLikeOrderedOnes) {
  const auto packets = encode_tone(40);
  source_test_t ordered;
  source_test_t reordered;

  for (int i = 0; i < 40; ++i) {
    // Swap each pair in the second source
    const auto swapped = i ^ 1;
    ordered.push(static_cast<std::uint16_t>(65530 + i), packets[i], i * 20ms);
    reordered.push(static_cast<std::uint16_t>(65530 + swapped), packets[swapped], i * 20ms);
    if (i >= 1) {
      ordered.pull(i * 20ms + 10ms);
      reordered.pull(i * 20ms + 10ms);
    }
  }

  EXPECT_EQ(reordered.source.stats().accepted, 40U);
  EXPECT_EQ(reordered.source.stats().concealed, 0U);
  EXPECT_EQ(reordered.source.stats().late, 0U);
  for (std::size_t frame = 5; frame < 35; frame += 5) {
    const auto expected = rms(std::span {ordered.played}.subspan(frame * FRAME_SAMPLES, 5 * FRAME_SAMPLES));
    EXPECT_NEAR(expected, 0.5 / std::numbers::sqrt2, 0.02);
    EXPECT_NEAR(rms(std::span {reordered.played}.subspan(frame * FRAME_SAMPLES, 5 * FRAME_SAMPLES)), expected, 0.01) << "frame " << frame;
  }
}

TEST(ClientMicSourceTest, RejectsDuplicatesReplaysAndImplausibleJumps) {
  source_test_t test;
  const auto silence = bytes("f8fffe");
  EXPECT_TRUE(test.push(100, silence, 0ms));
  EXPECT_FALSE(test.push(100, silence, 1ms));
  EXPECT_TRUE(test.push(102, silence, 40ms));
  EXPECT_TRUE(test.push(101, silence, 41ms));
  EXPECT_FALSE(test.push(101, silence, 42ms));
  EXPECT_FALSE(test.push(30, silence, 43ms)) << "older than the replay window";
  EXPECT_FALSE(test.push(20000, silence, 60ms)) << "the client can't have sent this many packets";
  EXPECT_TRUE(test.push(103, silence, 61ms)) << "a rejected packet must not move the window";
  EXPECT_FALSE(test.source.is_new(103, test.start + 80ms));
  EXPECT_TRUE(test.source.is_new(104, test.start + 80ms));
  EXPECT_EQ(test.source.stats().replayed, 4U);

  EXPECT_FALSE(test.push(104, "", 80ms));
  EXPECT_EQ(test.source.stats().undecodable, 1U);
}

TEST(ClientMicSourceTest, ConcealsLostPackets) {
  const auto packets = encode_tone(60);
  source_test_t test;
  for (int i = 0; i < 60; ++i) {
    if (i != 20 && i != 30 && i != 31) {
      test.push(static_cast<std::uint16_t>(i), packets[i], i * 20ms);
    }
    test.pull(i * 20ms + 10ms);
  }

  EXPECT_EQ(test.source.stats().concealed, 3U);
  EXPECT_EQ(test.source.stats().late, 0U);
  // Opus fades out quickly during a double loss, but the output never pauses
  const auto tone = 0.5 / std::numbers::sqrt2;
  for (std::size_t frame = 5; frame < 55; ++frame) {
    const auto expected = frame == 32 || frame == 33 ? 0.01 : tone * 0.3;
    EXPECT_GT(rms(std::span {test.played}.subspan(frame * FRAME_SAMPLES, FRAME_SAMPLES)), expected) << "frame " << frame;
  }
}

TEST(ClientMicSourceTest, PlaysSilenceAfterMuteAndResumes) {
  const auto packets = encode_tone(60);
  source_test_t test;
  std::uint16_t sequence = 0;
  bool active = false;
  for (int slot = 0; slot < 100; ++slot) {
    // Muting stops the packets but doesn't leave a gap in the sequence
    if (slot < 30 || slot >= 70) {
      test.push(sequence, packets[sequence], slot * 20ms);
      ++sequence;
    }
    active = test.pull(slot * 20ms + 10ms);
    if (slot > 40 && slot < 70) {
      EXPECT_FALSE(active);
    }
  }

  EXPECT_TRUE(active);
  EXPECT_EQ(test.source.stats().accepted, 60U);
  EXPECT_EQ(test.source.stats().concealed, 0U);
  EXPECT_EQ(test.source.stats().replayed, 0U);
  EXPECT_EQ(test.source.target(), client_mic::MIN_TARGET_SAMPLES) << "a pause isn't jitter";
  EXPECT_EQ(rms(std::span {test.played}.subspan(50 * FRAME_SAMPLES, 10 * FRAME_SAMPLES)), 0.0);
  EXPECT_GT(amplitude_at(std::span {test.played}.subspan(80 * FRAME_SAMPLES, 15 * FRAME_SAMPLES), 440), 0.45);
}

TEST(ClientMicSourceTest, AdaptsToJitterAndRecovers) {
  const auto packets = encode_tone(1);
  source_test_t test;
  int sequence = 0;
  const auto run = [&](int count, auto delay) {
    std::vector<std::pair<std::chrono::milliseconds, int>> arrivals;
    for (int i = 0; i < count; ++i) {
      arrivals.emplace_back((sequence + i) * 20ms + delay(i), sequence + i);
    }
    std::ranges::sort(arrivals);
    std::size_t next = 0;
    for (int i = 0; i < count; ++i) {
      const auto now = (sequence + i) * 20ms + 10ms;
      for (; next < arrivals.size() && arrivals[next].first <= now; ++next) {
        test.source.push(static_cast<std::uint16_t>(arrivals[next].second), static_cast<std::uint32_t>(arrivals[next].second * 20), packets[0], test.start + arrivals[next].first);
      }
      test.pull(now);
    }
    for (; next < arrivals.size(); ++next) {
      test.source.push(static_cast<std::uint16_t>(arrivals[next].second), static_cast<std::uint32_t>(arrivals[next].second * 20), packets[0], test.start + arrivals[next].first);
    }
    sequence += count;
  };

  run(300, [](int) {
    return 0ms;
  });
  EXPECT_EQ(test.source.target(), client_mic::MIN_TARGET_SAMPLES);

  run(600, [](int i) {
    return i % 7 == 0 ? 60ms : 0ms;
  });
  EXPECT_GT(test.source.target(), client_mic::MIN_TARGET_SAMPLES);
  EXPECT_LE(test.source.target(), client_mic::MAX_TARGET_SAMPLES);
  const auto missing = test.source.stats().late + test.source.stats().concealed;
  run(300, [](int i) {
    return i % 7 == 0 ? 60ms : 0ms;
  });
  EXPECT_EQ(test.source.stats().late + test.source.stats().concealed, missing) << "the larger buffer must absorb the jitter";

  run(1000, [](int) {
    return 0ms;
  });
  EXPECT_EQ(test.source.target(), client_mic::MIN_TARGET_SAMPLES);
  EXPECT_LE(test.source.buffered(), client_mic::MIN_TARGET_SAMPLES + FRAME_SAMPLES);
}

TEST(ClientMicSourceTest, CapsLatencyAfterABurst) {
  const auto packets = encode_tone(40);
  source_test_t test;
  for (int i = 0; i < 40; ++i) {
    test.push(static_cast<std::uint16_t>(i), packets[i], 800ms);
  }
  test.pull(800ms);
  EXPECT_LE(test.source.buffered(), client_mic::MAX_TARGET_SAMPLES);
  EXPECT_GT(test.source.stats().skipped, 20U);
}

TEST(ClientMicSourceTest, FollowsClockDrift) {
  // The client's clock runs 0.1% faster or slower than the output device for five minutes
  const auto packets = encode_tone(1);
  for (const auto interval : {19980us, 20020us}) {
    source_test_t test;
    std::int64_t sent = 0;
    std::uint64_t inactive = 0;
    for (int frame = 0; frame < 15000; ++frame) {
      const auto now = frame * 20ms + 10ms;
      for (; sent * interval <= now; ++sent) {
        test.source.push(static_cast<std::uint16_t>(sent), static_cast<std::uint32_t>(sent * 20), packets[0], test.start + sent * interval);
      }
      std::array<float, FRAME_SAMPLES> output;
      inactive += test.source.pull(output, test.start + now) ? 0 : 1;
      EXPECT_LE(test.source.buffered(), client_mic::MAX_TARGET_SAMPLES);
    }
    EXPECT_LE(inactive, 3U);
    EXPECT_EQ(test.source.stats().skipped, 0U);
    EXPECT_EQ(test.source.stats().replayed, 0U);
  }
}

TEST(ClientMicRingTest, PadsUnderflowAndDropsOverflow) {
  client_mic::sample_ring_t ring;
  std::vector<float> samples(client_mic::sample_ring_t::CAPACITY + 10, 0.25f);
  ring.write(samples);
  EXPECT_EQ(ring.size(), client_mic::sample_ring_t::CAPACITY);

  std::vector<float> read(client_mic::sample_ring_t::CAPACITY + 10, 1.0f);
  EXPECT_EQ(ring.read(read), client_mic::sample_ring_t::CAPACITY);
  EXPECT_EQ(read.front(), 0.25f);
  EXPECT_EQ(read.back(), 0.0f);
  EXPECT_EQ(ring.size(), 0U);

  ring.write(std::span {samples}.first(3));
  ring.clear();
  EXPECT_EQ(ring.size(), 0U);
}

TEST(ClientMicDeviceTest, SelectsOnlyLoopbackDevicesAutomatically) {
  const platf::mic_output_device_t speakers {"BuiltInSpeakerDevice", "MacBook Pro Speakers", true, false, false};
  const platf::mic_output_device_t headset {"usb-headset", "USB Headset", true, true, false};
  const platf::mic_output_device_t teams {"MSLoopbackDriverDevice_UID", "Microsoft Teams Audio", true, true, true};
  const platf::mic_output_device_t blackhole16 {"BlackHole16ch_UID", "BlackHole 16ch", true, true, true};
  const platf::mic_output_device_t blackhole2 {"BlackHole2ch_UID", "BlackHole 2ch", true, true, true};
  const platf::mic_output_device_t impostor {"usb-dac", "BlackHole 2ch", true, true, false};

  const auto none = client_mic::select_device({speakers, headset, teams, impostor}, "", "");
  EXPECT_FALSE(none.device);
  EXPECT_FALSE(none.problem.empty());

  const std::vector all {speakers, headset, teams, blackhole16, blackhole2};
  EXPECT_EQ(client_mic::select_device(all, "", "").device->uid, "BlackHole2ch_UID");
  EXPECT_EQ(client_mic::select_device(all, "BlackHole16ch_UID", "").device->uid, "BlackHole16ch_UID");
  EXPECT_EQ(client_mic::select_device(all, "Microsoft Teams Audio", "").device->uid, "MSLoopbackDriverDevice_UID");
  EXPECT_FALSE(client_mic::select_device(all, "missing", "").device) << "a missing device must not be replaced";

  // Capturing the same device would return the microphone to the client
  EXPECT_EQ(client_mic::select_device(all, "", "BlackHole 2ch").device->uid, "BlackHole16ch_UID");
  EXPECT_FALSE(client_mic::select_device({speakers, blackhole2}, "", "BlackHole 2ch").device);
  EXPECT_FALSE(client_mic::select_device(all, "BlackHole2ch_UID", "BlackHole 2ch").device);
}

/**
 * @brief Attribution of datagrams to sessions, without threads.
 */
class ClientMicSessionTest: public testing::Test {
protected:
  bool send(int sequence, const udp::endpoint &from, const crypto::aes_t *key) {
    return service.receive(datagram(static_cast<std::uint16_t>(sequence), static_cast<std::uint32_t>(sequence * 20), silence, key), from, start + sequence * 20ms);
  }

  std::uint64_t accepted(std::uint32_t id) {
    return service.stats(id)->accepted;
  }

  client_mic::service_t service {{}};
  client_mic::clock::time_point start {1h};
  std::string silence = bytes("f8fffe");
  crypto::aes_t key = test_key();
  crypto::aes_t other_key = test_key(0);
};

TEST_F(ClientMicSessionTest, AcceptsOnlyTheSessionsClient) {
  service.add_session(session(1, "192.0.2.1"));
  for (int i = 0; i < 10; ++i) {
    EXPECT_FALSE(send(i, endpoint("192.0.2.2", 5000), &key)) << "other address";
    EXPECT_FALSE(send(i, endpoint("192.0.2.1", 5000), nullptr)) << "not encrypted";
  }
  EXPECT_EQ(accepted(1), 0U);

  // The socket is dual-stack, so IPv4 clients can appear as mapped addresses
  const auto client = endpoint("::ffff:192.0.2.1", 5000);
  EXPECT_TRUE(send(0, client, &key));
  EXPECT_TRUE(send(1, client, &key));
  EXPECT_EQ(accepted(1), 0U) << "a new endpoint must prove itself first";
  EXPECT_TRUE(send(2, client, &key));
  EXPECT_EQ(accepted(1), 3U);

  EXPECT_FALSE(send(2, client, &key)) << "replay";
  EXPECT_FALSE(send(3, endpoint("192.0.2.1", 5000), &other_key)) << "wrong key";
  EXPECT_EQ(accepted(1), 3U);
}

TEST_F(ClientMicSessionTest, RandomDataNeverBindsAnEndpoint) {
  service.add_session(session(1, "192.0.2.1"));
  std::uint32_t random = 1;
  for (int i = 0; i < 20000; ++i) {
    std::string packet = datagram(static_cast<std::uint16_t>(i), static_cast<std::uint32_t>(i * 20), "");
    for (int j = 0; j < 160; ++j) {
      random = random * 1664525 + 1013904223;
      packet.push_back(static_cast<char>(random >> 24));
    }
    service.receive(packet, endpoint("192.0.2.1", 5000), start + i * 20ms);
  }
  EXPECT_EQ(accepted(1), 0U);
}

TEST_F(ClientMicSessionTest, MovesToAnotherPortOnlyWhenIdle) {
  service.add_session(session(1, "192.0.2.1"));
  const auto first = endpoint("192.0.2.1", 5000);
  const auto second = endpoint("192.0.2.1", 5001);
  for (int i = 0; i < 5; ++i) {
    send(i, first, &key);
  }
  for (int i = 5; i < 20; ++i) {
    EXPECT_FALSE(send(i, second, &key));
  }
  EXPECT_EQ(accepted(1), 5U);

  for (int i = 100; i < 110; ++i) {
    EXPECT_TRUE(send(i, second, &key));
  }
  EXPECT_EQ(accepted(1), 15U);
  EXPECT_FALSE(send(110, first, &key));

  // Recorded packets can't take over, even when the client is silent
  const auto attacker = endpoint("192.0.2.1", 6000);
  for (int i = 100; i < 110; ++i) {
    EXPECT_FALSE(service.receive(datagram(static_cast<std::uint16_t>(i), 0, silence, &key), attacker, start + 10s));
  }
}

TEST_F(ClientMicSessionTest, SeparatesSessionsBehindOneAddress) {
  service.add_session(session(1, "192.0.2.1"));
  service.add_session(session(2, "192.0.2.1", true, 0));
  service.add_session(session(3, "192.0.2.1", false));
  for (int i = 0; i < 300; ++i) {
    EXPECT_TRUE(send(i, endpoint("192.0.2.1", 5000), &key));
    EXPECT_TRUE(send(i, endpoint("192.0.2.1", 5001), &other_key));
    EXPECT_FALSE(send(i, endpoint("192.0.2.1", 5002), nullptr)) << "ambiguous";
  }
  EXPECT_EQ(accepted(1), 300U);
  EXPECT_EQ(accepted(2), 300U);
  EXPECT_EQ(accepted(3), 0U);

  EXPECT_EQ(service.remove_session(1), 2U);
  EXPECT_FALSE(send(300, endpoint("192.0.2.1", 5000), &key));
  EXPECT_FALSE(service.stats(1));
}

TEST_F(ClientMicSessionTest, AcceptsPlainAudioFromASingleSession) {
  service.add_session(session(1, "127.0.0.1", false));
  for (int i = 0; i < 5; ++i) {
    EXPECT_TRUE(send(i, endpoint("127.0.0.1", 5000), nullptr));
  }
  EXPECT_EQ(accepted(1), 5U);
}

/**
 * @brief Encrypted packets with loss and reordering travel over loopback UDP into a fake output device.
 */
TEST(ClientMicServiceTest, PlaysAudioReceivedOverUdp) {
  auto record = std::make_shared<fake_output_t::record_t>();
  record->consumed = 0;
  client_mic::service_t service {{endpoint("127.0.0.1", 0), std::make_unique<fake_output_t>(record), 0.5f}};
  ASSERT_FALSE(service.start());
  ASSERT_NE(service.port(), 0);
  service.add_session(session(7, "127.0.0.1"));

  boost::asio::io_context io;
  udp::socket client {io, udp::v4()};
  udp::socket stranger {io, udp::v4()};
  const auto host = endpoint("127.0.0.1", service.port());
  const auto key = test_key();
  const auto wrong_key = test_key(1);
  const auto packets = encode_tone(80);
  const auto start = client_mic::clock::now();
  std::uint64_t sent = 0;
  for (int i = 0; i < 80; ++i) {
    std::this_thread::sleep_until(start + i * 20ms);
    // Deliver 40 before 41 and lose 50
    const auto index = i == 40 ? 41 : i == 41 ? 40 :
                                                i;
    if (index != 50) {
      client.send_to(boost::asio::buffer(datagram(static_cast<std::uint16_t>(index), static_cast<std::uint32_t>(index * 20), packets[index], &key)), host);
      ++sent;
    }
    stranger.send_to(boost::asio::buffer(datagram(static_cast<std::uint16_t>(i), static_cast<std::uint32_t>(i * 20), packets[i], &wrong_key)), host);

    ASSERT_TRUE(wait_for_packets(service, 7, sent)) << "packet " << i;
    ASSERT_TRUE(play_frame(*record)) << "packet " << i;
  }

  const auto stats = service.stats(7);
  ASSERT_TRUE(stats);
  EXPECT_EQ(stats->accepted, 79U);
  EXPECT_EQ(stats->replayed, 0U);
  const auto port = service.port();
  service.stop_receiving();
  udp::socket next_session {io, endpoint("127.0.0.1", port)};
  service.stop();

  std::lock_guard lock {record->mutex};
  EXPECT_TRUE(record->released);
  const auto &samples = record->samples;
  const auto first = std::ranges::find_if(samples, [](float sample) {
    return std::abs(sample) > 0.05f;
  });
  ASSERT_LT(first - samples.begin(), 12 * static_cast<std::ptrdiff_t>(FRAME_SAMPLES)) << "latency";
  ASSERT_GT(samples.end() - first, 70 * static_cast<std::ptrdiff_t>(FRAME_SAMPLES));
  // The gain halves the amplitude of 0.5. The service may play up to 1 % faster or slower to hold its latency, so
  // the phase is only stable for a short time.
  for (int frame = 5; frame < 15; ++frame) {
    EXPECT_NEAR(amplitude_at({first + frame * FRAME_SAMPLES, FRAME_SAMPLES}, 440), 0.25, 0.03) << "frame " << frame;
  }
}

TEST(ClientMicServiceTest, DiscardsAudioWhileTheDeviceIsMissing) {
  auto record = std::make_shared<fake_output_t::record_t>();
  record->present = false;
  record->consumed = 0;
  client_mic::service_t service {{endpoint("127.0.0.1", 0), std::make_unique<fake_output_t>(record)}};
  ASSERT_FALSE(service.start());
  service.add_session(session(7, "127.0.0.1"));

  boost::asio::io_context io;
  udp::socket client {io, udp::v4()};
  const auto host = endpoint("127.0.0.1", service.port());
  const auto key = test_key();
  const auto packets = encode_tone(110);
  const auto start = client_mic::clock::now();
  for (int i = 0; i < 110; ++i) {
    std::this_thread::sleep_until(start + i * 20ms);
    client.send_to(boost::asio::buffer(datagram(static_cast<std::uint16_t>(i), static_cast<std::uint32_t>(i * 20), packets[i], &key)), host);
    ASSERT_TRUE(wait_for_packets(service, 7, i + 1)) << "packet " << i;

    bool started;
    {
      std::lock_guard lock {record->mutex};
      started = !record->samples.empty();
      if (i == 25) {
        EXPECT_FALSE(started);
        record->present = true;
      }
    }
    if (started) {
      ASSERT_TRUE(play_frame(*record)) << "packet " << i;
    }
  }
  service.stop();

  std::lock_guard lock {record->mutex};
  ASSERT_GT(record->samples.size(), 30 * FRAME_SAMPLES);
  for (std::size_t frame = 10; frame < 20; ++frame) {
    EXPECT_NEAR(amplitude_at(std::span {record->samples}.subspan(frame * FRAME_SAMPLES, FRAME_SAMPLES), 440), 0.5, 0.05) << "frame " << frame;
  }
}

TEST(ClientMicServiceTest, ReportsAnOccupiedPort) {
  boost::asio::io_context io;
  udp::socket occupied {io, endpoint("127.0.0.1", 0)};
  auto record = std::make_shared<fake_output_t::record_t>();
  client_mic::service_t service {{endpoint("127.0.0.1", occupied.local_endpoint().port()), std::make_unique<fake_output_t>(record)}};
  EXPECT_TRUE(service.start());
}
