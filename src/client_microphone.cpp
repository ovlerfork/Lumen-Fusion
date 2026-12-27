/**
 * @file src/client_microphone.cpp
 * @brief Definitions for receiving microphone audio from a client and playing it into a loopback device.
 */
// standard includes
#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <format>
#include <mutex>
#include <thread>
#include <utility>

// lib includes
#include <opus/opus.h>

// local includes
#include "client_microphone.h"
#include "config.h"
#include "logging.h"
#include "network.h"
#include "rtsp.h"  // IWYU pragma: keep (stream.h uses it)
#include "stream.h"
#include "utility.h"

using namespace std::literals;

namespace client_mic {
  using boost::asio::ip::udp;

  namespace {
    constexpr std::size_t HEADER_SIZE = 12;  // flags, type, sequence, timestamp, SSRC
    constexpr std::uint8_t PACKET_TYPE_OPUS = 0x61;

    constexpr int REPLAY_WINDOW = 64;  // Packets behind the newest one that can still be accepted
    constexpr std::size_t MAX_QUEUED_PACKETS = 50;
    constexpr std::size_t JITTER_WINDOW = 256;  // Packets over which jitter is measured, about 5 s
    constexpr int TIMESTAMP_JUMP_MS = 200;  // A larger difference to the media clock means the client paused
    constexpr int MAX_CONCEALED_FRAMES = 2;
    constexpr int MAX_CONCEALED_GAP = 10;  // Skip a longer gap instead of filling it
    constexpr float SILENCE_PEAK = 0.002f;  // Frames below about -54 dBFS can be skipped to reduce latency

    // Samples kept around the playback position for interpolation: one before it and two after it.
    constexpr std::size_t HISTORY_SAMPLES = 1;
    constexpr std::size_t LOOKAHEAD_SAMPLES = 2;

    constexpr int BIND_PACKETS = 3;  // Valid packets that a new endpoint must send before its audio is played
    constexpr auto ENDPOINT_IDLE = 1s;  // Silence after which another port of the same client can take over

    constexpr std::size_t OUTPUT_LEVEL_SAMPLES = 1200;  // Keep at least 25 ms in the output queue
    constexpr auto MIX_INTERVAL = 5ms;
    constexpr auto MAINTAIN_INTERVAL = 1s;

    std::uint32_t read_le(const char *data, int size) {
      std::uint32_t value = 0;
      for (int i = 0; i < size; ++i) {
        value |= static_cast<std::uint32_t>(static_cast<std::uint8_t>(data[i])) << (8 * i);
      }
      return value;
    }

    /**
     * @brief Interpolate between b and c with a Catmull-Rom spline. A fraction of 0 returns b exactly.
     */
    float interpolate(float a, float b, float c, float d, float fraction) {
      const float slope = 0.5f * (c - a);
      const float curve = a - 2.5f * b + 2.0f * c - 0.5f * d;
      const float bend = 0.5f * (d - a) + 1.5f * (b - c);
      return ((bend * fraction + curve) * fraction + slope) * fraction + b;
    }
  }  // namespace

  std::optional<packet_t> parse_packet(std::string_view datagram) {
    if (datagram.size() <= HEADER_SIZE || datagram.size() > MAX_PACKET_SIZE || static_cast<std::uint8_t>(datagram[1]) != PACKET_TYPE_OPUS) {
      return std::nullopt;
    }

    return packet_t {
      static_cast<std::uint16_t>(read_le(datagram.data() + 2, 2)),
      read_le(datagram.data() + 4, 4),
      datagram.substr(HEADER_SIZE),
    };
  }

  std::size_t opus_samples(std::string_view payload) {
    if (payload.empty() || payload.size() > MAX_PACKET_SIZE) {
      return 0;
    }

    // Parsing the frame sizes rejects most random data, which the padding check alone lets through.
    const auto data = reinterpret_cast<const unsigned char *>(payload.data());
    const auto size = static_cast<opus_int32>(payload.size());
    std::array<opus_int16, 48> frame_sizes;
    if (opus_packet_parse(data, size, nullptr, nullptr, frame_sizes.data(), nullptr) <= 0) {
      return 0;
    }

    const auto samples = opus_packet_get_nb_samples(data, size, SAMPLE_RATE);
    return samples > 0 && static_cast<std::size_t>(samples) <= MAX_OPUS_SAMPLES ? static_cast<std::size_t>(samples) : 0;
  }

  void source_t::decoder_deleter_t::operator()(OpusDecoder *decoder) const {
    opus_decoder_destroy(decoder);
  }

  source_t::source_t() {
    int status = OPUS_OK;
    _decoder.reset(opus_decoder_create(SAMPLE_RATE, 1, &status));
    if (status != OPUS_OK) {
      BOOST_LOG(error) << "Couldn't create the microphone decoder: "sv << opus_strerror(status);
      _decoder.reset();
    }
  }

  source_t::~source_t() = default;

  std::optional<int> source_t::sequence_distance(std::uint16_t sequence, clock::time_point now) const {
    if (!_highest) {
      return 0;
    }

    const int distance = static_cast<std::int16_t>(static_cast<std::uint16_t>(sequence - static_cast<std::uint16_t>(*_highest)));
    if (distance > 0) {
      // Initialization vectors repeat every 65536 packets, so a recorded packet decrypts again later. Reject
      // numbers that the client can't have reached yet; it sends one packet every 20 ms.
      const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - _highest_at).count();
      return distance <= REPLAY_WINDOW + elapsed_ms / 10 ? std::optional {distance} : std::nullopt;
    }

    return -distance < REPLAY_WINDOW && !(_seen >> -distance & 1) ? std::optional {distance} : std::nullopt;
  }

  bool source_t::is_new(std::uint16_t sequence, clock::time_point now) const {
    return sequence_distance(sequence, now).has_value();
  }

  std::optional<std::int64_t> source_t::accept_sequence(std::uint16_t sequence, clock::time_point now) {
    const auto distance_opt = sequence_distance(sequence, now);
    if (!distance_opt) {
      return std::nullopt;
    }

    if (!_highest) {
      _highest = sequence;
      _seen = 1;
      _highest_at = now;
      return _highest;
    }

    const auto distance = *distance_opt;
    if (distance > 0) {
      _seen = distance < REPLAY_WINDOW ? (_seen << distance) | 1 : 1;
      *_highest += distance;
      _highest_at = now;
      return _highest;
    }

    _seen |= std::uint64_t {1} << -distance;
    return *_highest + distance;
  }

  void source_t::observe_arrival(std::int64_t sequence, std::uint32_t timestamp_ms, clock::time_point now) {
    const bool newest = _offsets.empty() || sequence > _timed_sequence;
    if (!newest && sequence < _first_timed_sequence) {
      return;  // Sent before the pause that cleared the measurements
    }

    if (!_offsets.empty() && newest) {
      const std::int64_t elapsed_ms = static_cast<std::int32_t>(timestamp_ms - _timed_timestamp_ms);
      const auto media_ms = (sequence - _timed_sequence) * static_cast<std::int64_t>(_packet_samples) * 1000 / SAMPLE_RATE;
      if (std::abs(elapsed_ms - media_ms) > TIMESTAMP_JUMP_MS) {
        // Muting stops the packets without a gap in the sequence. The pause is not jitter.
        _offsets.clear();
      }
    }
    if (_offsets.empty()) {
      _first_timed_sequence = sequence;
    }
    if (newest) {
      _timed_sequence = sequence;
      _timed_timestamp_ms = timestamp_ms;
    }

    const auto arrival = std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count() * (SAMPLE_RATE / 1000) / 1000;
    _offsets.push_back(arrival - sequence * static_cast<std::int64_t>(_packet_samples));
    if (_offsets.size() > JITTER_WINDOW) {
      _offsets.pop_front();
    }

    const auto [earliest, latest] = std::ranges::minmax(_offsets);
    _target = std::clamp<std::size_t>(FRAME_SAMPLES + FRAME_SAMPLES / 2 + static_cast<std::size_t>(latest - earliest), MIN_TARGET_SAMPLES, MAX_TARGET_SAMPLES);
  }

  bool source_t::push(std::uint16_t sequence, std::uint32_t timestamp_ms, std::string_view payload, clock::time_point now) {
    const auto samples = opus_samples(payload);
    if (!samples || !_decoder) {
      ++_stats.undecodable;
      return false;
    }

    const auto extended = accept_sequence(sequence, now);
    if (!extended) {
      ++_stats.replayed;
      return false;
    }

    if (samples != _packet_samples) {
      _packet_samples = samples;
      _offsets.clear();
    }
    observe_arrival(*extended, timestamp_ms, now);

    if (_playing && *extended < _next) {
      ++_stats.late;
      return false;
    }

    if (!_playing && _queue.empty()) {
      _waiting_since = now;
    }

    const auto data = reinterpret_cast<const std::uint8_t *>(payload.data());
    _queue.try_emplace(*extended, queued_t {{data, data + payload.size()}, samples});
    ++_stats.accepted;

    // Only reached when nothing consumes the audio.
    while (_queue.size() > MAX_QUEUED_PACKETS) {
      _next = _queue.begin()->first + 1;
      _queue.erase(_queue.begin());
      ++_stats.skipped;
    }

    return true;
  }

  std::size_t source_t::target() const {
    return _target;
  }

  std::size_t source_t::buffered() const {
    std::size_t samples = 0;
    if (_playing) {
      const auto available = static_cast<double>(_pcm.size()) - LOOKAHEAD_SAMPLES - _position;
      samples = available > 0 ? static_cast<std::size_t>(available) : 0;
    }

    if (!_queue.empty()) {
      const auto first = _playing ? _next : _queue.begin()->first;
      samples += static_cast<std::size_t>(_queue.rbegin()->first - first + 1) * _packet_samples;
    }

    return samples;
  }

  void source_t::restart() {
    _playing = true;
    _next = _queue.begin()->first;
    _concealed_in_row = 0;
    _starved_frames = 0;
    _level = static_cast<double>(_target);

    // Zeros stand in for the samples that interpolation reads around the first real one.
    _pcm.assign(HISTORY_SAMPLES + LOOKAHEAD_SAMPLES, 0.0f);
    _position = HISTORY_SAMPLES;
  }

  bool source_t::decode(const queued_t *packet, std::size_t samples, bool recover_previous) {
    const auto decoded = opus_decode_float(
      _decoder.get(),
      packet ? packet->payload.data() : nullptr,
      packet ? static_cast<opus_int32>(packet->payload.size()) : 0,
      _decoded.data(),
      static_cast<int>(packet && !recover_previous ? MAX_OPUS_SAMPLES : samples),
      recover_previous ? 1 : 0
    );
    if (decoded <= 0) {
      return false;
    }

    _pcm.insert(_pcm.end(), _decoded.begin(), _decoded.begin() + decoded);
    return true;
  }

  bool source_t::decode_next() {
    if (_queue.empty()) {
      // The buffer ran dry: the packets are delayed, lost, or the client muted its microphone. Keep _next, so that
      // delayed packets are still played. The extra latency is removed later.
      if (_concealed_in_row >= MAX_CONCEALED_FRAMES) {
        return false;
      }

      const auto begin = _pcm.size();
      if (!decode(nullptr, _packet_samples, false)) {
        return false;
      }
      ++_starved_frames;
      if (++_concealed_in_row == MAX_CONCEALED_FRAMES) {
        // Fade out to avoid a click before the silence that follows.
        const auto count = _pcm.size() - begin;
        for (std::size_t i = 0; i < count; ++i) {
          _pcm[begin + i] *= static_cast<float>(count - 1 - i) / static_cast<float>(count);
        }
      }
      return true;
    }

    const auto front = _queue.begin();
    if (_starved_frames) {
      // The packets that kept the buffer empty are lost after all, and their time has already been filled.
      const auto filled = std::min<std::int64_t>(_starved_frames, front->first - _next);
      _next += filled;
      _stats.concealed += static_cast<std::uint64_t>(filled);
      _starved_frames = 0;
    }
    if (front->first - _next > MAX_CONCEALED_GAP) {
      _stats.concealed += front->first - _next;
      _next = front->first;
    }

    if (front->first != _next) {
      ++_stats.concealed;
      ++_next;
      if (++_concealed_in_row > MAX_CONCEALED_FRAMES) {
        _pcm.insert(_pcm.end(), _packet_samples, 0.0f);
        return true;
      }

      // The following packet may carry redundant data for the lost one. Otherwise this is plain concealment.
      const bool following = front->first == _next;
      if (!decode(following ? &front->second : nullptr, _packet_samples, following) && !decode(nullptr, _packet_samples, false)) {
        _pcm.insert(_pcm.end(), _packet_samples, 0.0f);
      }
      return true;
    }

    const auto packet = std::move(front->second);
    _queue.erase(front);
    ++_next;
    _concealed_in_row = 0;

    const auto begin = _pcm.size();
    if (!decode(&packet, packet.samples, false)) {
      ++_stats.undecodable;
      _pcm.insert(_pcm.end(), packet.samples, 0.0f);
      return true;
    }

    if (_level - static_cast<double>(_target) >= static_cast<double>(packet.samples)) {
      const auto silent = std::ranges::all_of(_pcm.begin() + static_cast<std::ptrdiff_t>(begin), _pcm.end(), [](float sample) {
        return std::abs(sample) < SILENCE_PEAK;
      });
      if (silent) {
        _pcm.resize(begin);
        _level -= static_cast<double>(packet.samples);
        ++_stats.skipped;
      }
    }

    return true;
  }

  void source_t::limit_latency() {
    if (buffered() <= MAX_BUFFERED_SAMPLES) {
      return;
    }

    while (!_queue.empty() && buffered() > _target) {
      if (_queue.begin()->first == _next) {
        _queue.erase(_queue.begin());
      }
      ++_next;
      ++_stats.skipped;
    }
    _level = static_cast<double>(_target);
  }

  bool source_t::pull(std::span<float> samples, clock::time_point now) {
    if (!_playing) {
      const auto target_time = std::chrono::microseconds {_target * 1000 / (SAMPLE_RATE / 1000)};
      if (_queue.empty() || (buffered() < _target && now - _waiting_since < target_time)) {
        std::ranges::fill(samples, 0.0f);
        return false;
      }
      restart();
    }

    limit_latency();

    // The client and the output device use different clocks. Play slightly faster or slower to hold the target level.
    _level += (static_cast<double>(buffered()) - _level) * 0.02;
    const auto excess = _level - static_cast<double>(_target);
    const auto rate = std::abs(excess) <= FRAME_SAMPLES / 2.0 ? 1.0 : 1.0 + std::clamp(excess / (5.0 * SAMPLE_RATE), -0.01, 0.01);

    const auto last = _position + static_cast<double>(samples.size() - 1) * rate;
    const auto needed = static_cast<std::size_t>(last) + LOOKAHEAD_SAMPLES + 1;
    while (_pcm.size() < needed) {
      if (!decode_next()) {
        _playing = false;
        break;
      }
    }

    for (auto &sample : samples) {
      const auto index = static_cast<std::size_t>(_position);
      if (index + LOOKAHEAD_SAMPLES >= _pcm.size()) {
        sample = 0.0f;
        continue;
      }

      const auto fraction = static_cast<float>(_position - static_cast<double>(index));
      sample = interpolate(_pcm[index - HISTORY_SAMPLES], _pcm[index], _pcm[index + 1], _pcm[index + 2], fraction);
      _position += rate;
    }

    if (!_playing) {
      _pcm.clear();
      _position = 0;
      return true;
    }

    const auto played = static_cast<std::size_t>(_position) - HISTORY_SAMPLES;
    _pcm.erase(_pcm.begin(), _pcm.begin() + static_cast<std::ptrdiff_t>(played));
    _position -= static_cast<double>(played);
    return true;
  }

  void sample_ring_t::write(std::span<const float> samples) {
    const auto written = _written.load(std::memory_order_relaxed);
    const auto free = CAPACITY - static_cast<std::size_t>(written - _read.load(std::memory_order_acquire));
    const auto count = std::min(samples.size(), free);
    for (std::size_t i = 0; i < count; ++i) {
      _samples[(written + i) % CAPACITY] = samples[i];
    }
    _written.store(written + count, std::memory_order_release);
  }

  std::size_t sample_ring_t::read(std::span<float> samples) {
    const auto read = _read.load(std::memory_order_relaxed);
    const auto available = static_cast<std::size_t>(_written.load(std::memory_order_acquire) - read);
    const auto count = std::min(samples.size(), available);
    for (std::size_t i = 0; i < count; ++i) {
      samples[i] = _samples[(read + i) % CAPACITY];
    }
    std::fill(samples.begin() + static_cast<std::ptrdiff_t>(count), samples.end(), 0.0f);
    _read.store(read + count, std::memory_order_release);
    return count;
  }

  std::size_t sample_ring_t::size() const {
    const auto read = _read.load(std::memory_order_acquire);
    return static_cast<std::size_t>(_written.load(std::memory_order_acquire) - read);
  }

  void sample_ring_t::clear() {
    _read.store(_written.load(std::memory_order_acquire), std::memory_order_release);
  }

  device_selection_t select_device(const std::vector<platf::mic_output_device_t> &devices, const std::string &preference, const std::string &capture_sink) {
    const auto is_capture_sink = [&](const platf::mic_output_device_t &device) {
      return !capture_sink.empty() && (device.uid == capture_sink || device.name == capture_sink);
    };

    if (!preference.empty()) {
      auto chosen = std::ranges::find_if(devices, [&](const auto &device) {
        return device.has_output && device.uid == preference;
      });
      if (chosen == devices.end()) {
        chosen = std::ranges::find_if(devices, [&](const auto &device) {
          return device.has_output && device.name == preference;
        });
      }
      if (chosen == devices.end()) {
        return {std::nullopt, std::format("the configured device '{}' is not available", preference)};
      }
      if (is_capture_sink(*chosen)) {
        return {std::nullopt, std::format("'{}' is also the audio_sink that is streamed to the client, so the client would hear itself", chosen->name)};
      }
      return {*chosen, {}};
    }

    // Other virtual devices belong to conferencing or remote control software and must not be used without consent.
    constexpr std::array loopback_drivers {"BlackHole 2ch"sv, "BlackHole"sv, "VB-Cable"sv, "Soundflower (2ch)"sv, "Loopback Audio"sv};
    bool found_capture_sink = false;
    for (const auto &driver : loopback_drivers) {
      for (const auto &device : devices) {
        if (!device.has_output || !device.has_input || !device.is_virtual || !device.name.starts_with(driver)) {
          continue;
        }
        if (is_capture_sink(device)) {
          found_capture_sink = true;
          continue;
        }
        return {device, {}};
      }
    }

    if (found_capture_sink) {
      return {std::nullopt, "the only virtual audio device is also the audio_sink that is streamed to the client, so the client would hear itself. Clear audio_sink or install a second virtual device"};
    }
    return {std::nullopt, "no virtual audio device was found. Install BlackHole 2ch, or select a device with mic_device"};
  }

  /**
   * @brief Threads, socket, and sessions of a service.
   */
  struct service_t::impl_t {
    /**
     * @brief Decrypted packet from an endpoint that has not proven itself yet.
     */
    struct pending_t {
      std::uint16_t sequence;  ///< Sequence number.
      std::uint32_t timestamp_ms;  ///< Client timestamp.
      std::string payload;  ///< Opus packet.
      clock::time_point arrival;  ///< Arrival time.
    };

    /**
     * @brief Reception state of one session.
     */
    struct session_t {
      session_params_t params;  ///< Identity and key.
      crypto::cipher::cbc_t cipher;  ///< Decrypts packets.
      source_t source;  ///< Jitter buffer and decoder.
      std::optional<udp::endpoint> endpoint;  ///< Endpoint whose audio is played.
      clock::time_point last_valid;  ///< Arrival time of the last packet from `endpoint`.
      udp::endpoint candidate;  ///< Endpoint that is proving itself.
      std::vector<pending_t> pending;  ///< Packets from `candidate`.
    };

    options_t options;
    boost::asio::io_context io_context;
    udp::socket socket {io_context};
    udp::endpoint sender;
    std::array<char, 2048> buffer;

    mutable std::mutex mutex;  ///< Protects `sessions`, `plaintext`, and `warned_ambiguous`.
    std::vector<std::unique_ptr<session_t>> sessions;
    std::vector<std::uint8_t> plaintext;
    bool warned_ambiguous = false;

    std::mutex stop_mutex;
    std::condition_variable stop_condition;
    bool stopping = false;

    std::thread receive_thread;
    std::thread mix_thread;

    /**
     * @brief Decrypt a packet with a session's key and check that it contains Opus.
     *
     * @return Opus packet, valid until the next call, or an empty view.
     */
    std::string_view open(session_t &session, const packet_t &packet) {
      auto payload = packet.payload;
      if (session.params.encrypted) {
        crypto::aes_t iv(16);
        const auto counter = util::endian::big<std::uint32_t>(session.params.key_id + packet.sequence);
        std::memcpy(iv.data(), &counter, sizeof(counter));
        if (session.cipher.decrypt(payload, plaintext, &iv)) {
          return {};
        }
        payload = {reinterpret_cast<const char *>(plaintext.data()), plaintext.size()};
      }
      return opus_samples(payload) ? payload : std::string_view {};
    }

    /**
     * @brief Collect packets from a new endpoint and adopt it once enough of them are valid.
     *
     * Random data passes the padding check once in 256 tries, so one valid packet proves little.
     */
    void consider(session_t &session, const packet_t &packet, std::string_view payload, const udp::endpoint &from, clock::time_point now) {
      auto &pending = session.pending;
      if (session.candidate != from || (!pending.empty() && now - pending.back().arrival > ENDPOINT_IDLE)) {
        pending.clear();
      }
      if (!pending.empty()) {
        const auto distance = static_cast<std::uint16_t>(packet.sequence - pending.back().sequence);
        if (distance == 0 || distance > REPLAY_WINDOW) {
          pending.clear();
        }
      }

      session.candidate = from;
      pending.push_back({packet.sequence, packet.timestamp_ms, std::string {payload}, now});
      if (pending.size() < BIND_PACKETS) {
        return;
      }

      for (auto &other : sessions) {
        if (other->endpoint == from) {
          other->endpoint.reset();
        }
      }

      BOOST_LOG(info) << "Receiving microphone audio from "sv << from.address() << ':' << from.port() << (session.params.encrypted ? " (encrypted)"sv : " (not encrypted)"sv);
      session.endpoint = from;
      session.last_valid = now;
      for (const auto &item : pending) {
        session.source.push(item.sequence, item.timestamp_ms, item.payload, item.arrival);
      }
      pending.clear();
    }

    void receive_next() {
      socket.async_receive_from(boost::asio::buffer(buffer), sender, [this](const boost::system::error_code &error, std::size_t size) {
        if (error == boost::asio::error::operation_aborted || !socket.is_open()) {
          return;
        }
        if (!error) {
          owner->receive({buffer.data(), size}, sender, clock::now());
        }
        receive_next();
      });
    }

    void mix_loop() {
      platf::set_thread_name("mic::mix");
      platf::adjust_thread_priority(platf::thread_priority_e::high);

      std::array<float, FRAME_SAMPLES> frame;
      bool playing = false;
      auto next_maintain = clock::now();
      auto next_discard = next_maintain;

      std::unique_lock lock {stop_mutex};
      while (!stopping) {
        lock.unlock();

        const auto now = clock::now();
        if (now >= next_maintain) {
          playing = options.output->maintain();
          next_maintain = clock::now() + MAINTAIN_INTERVAL;
        }

        if (playing) {
          while (options.output->buffered() < OUTPUT_LEVEL_SAMPLES) {
            owner->mix(frame, now);
            options.output->write(frame);
          }
          next_discard = now + 20ms;
        } else if (now >= next_discard) {
          // Keep consuming, so that old audio isn't played when the device comes back.
          owner->mix(frame, now);
          next_discard += 20ms;
        }

        lock.lock();
        stop_condition.wait_for(lock, MIX_INTERVAL, [this] {
          return stopping;
        });
      }
      lock.unlock();

      // Release the device on the thread that used it.
      options.output.reset();
    }

    service_t *owner;  ///< Service that owns this state.
  };

  service_t::service_t(options_t options):
      _impl {std::make_unique<impl_t>()} {
    _impl->options = std::move(options);
    _impl->owner = this;
  }

  service_t::~service_t() {
    stop();
  }

  boost::system::error_code service_t::start() {
    boost::system::error_code error;
    const auto &endpoint = _impl->options.endpoint;
    _impl->socket.open(endpoint.protocol(), error);
    if (!error) {
      _impl->socket.bind(endpoint, error);
    }
    if (error) {
      boost::system::error_code ignored;
      _impl->socket.close(ignored);
      return error;
    }

    _impl->receive_next();
    _impl->receive_thread = std::thread {[impl = _impl.get()] {
      platf::set_thread_name("mic::recv");
      impl->io_context.run();
    }};
    _impl->mix_thread = std::thread {[impl = _impl.get()] {
      impl->mix_loop();
    }};
    return {};
  }

  void service_t::stop_receiving() {
    if (!_impl->receive_thread.joinable()) {
      return;
    }

    _impl->io_context.stop();
    _impl->receive_thread.join();
    boost::system::error_code ignored;
    _impl->socket.close(ignored);
  }

  void service_t::stop() {
    stop_receiving();
    if (!_impl->mix_thread.joinable()) {
      return;
    }

    {
      std::lock_guard lock {_impl->stop_mutex};
      _impl->stopping = true;
    }
    _impl->stop_condition.notify_all();
    _impl->mix_thread.join();
  }

  std::uint16_t service_t::port() const {
    boost::system::error_code error;
    const auto endpoint = _impl->socket.local_endpoint(error);
    return error ? 0 : endpoint.port();
  }

  void service_t::add_session(session_params_t params) {
    params.address = net::normalize_address(params.address);

    auto session = std::make_unique<impl_t::session_t>();
    session->cipher = crypto::cipher::cbc_t {params.key, true};
    session->params = std::move(params);

    std::lock_guard lock {_impl->mutex};
    _impl->sessions.push_back(std::move(session));
  }

  std::size_t service_t::remove_session(std::uint32_t id) {
    std::lock_guard lock {_impl->mutex};
    std::erase_if(_impl->sessions, [id](const auto &session) {
      return session->params.id == id;
    });
    return _impl->sessions.size();
  }

  std::optional<source_stats_t> service_t::stats(std::uint32_t id) const {
    std::lock_guard lock {_impl->mutex};
    for (const auto &session : _impl->sessions) {
      if (session->params.id == id) {
        return session->source.stats();
      }
    }
    return std::nullopt;
  }

  bool service_t::receive(std::string_view datagram, const udp::endpoint &sender, clock::time_point now) {
    const auto packet = parse_packet(datagram);
    if (!packet) {
      return false;
    }

    const auto address = net::normalize_address(sender.address());
    std::lock_guard lock {_impl->mutex};

    std::vector<impl_t::session_t *> candidates;
    for (const auto &session : _impl->sessions) {
      if (session->params.address == address) {
        candidates.push_back(session.get());
      }
    }

    // The session that already uses this endpoint comes first, so the usual case costs one decryption.
    std::ranges::stable_partition(candidates, [&](const auto *session) {
      return session->endpoint == sender;
    });

    for (auto *session : candidates) {
      const bool bound = session->endpoint == sender;
      if (!session->params.encrypted && candidates.size() > 1) {
        // Nothing in a plain packet tells which of the sessions it belongs to.
        if (!std::exchange(_impl->warned_ambiguous, true)) {
          BOOST_LOG(warning) << "Ignoring unencrypted microphone audio, because several sessions use the address "sv << address;
        }
        continue;
      }
      if (!bound && session->endpoint && now - session->last_valid < ENDPOINT_IDLE) {
        continue;
      }

      if (!bound && !session->source.is_new(packet->sequence, now)) {
        continue;
      }

      const auto payload = _impl->open(*session, *packet);
      if (payload.empty()) {
        continue;
      }

      if (!bound) {
        _impl->consider(*session, *packet, payload, sender, now);
        return true;
      }

      const auto accepted = session->source.push(packet->sequence, packet->timestamp_ms, payload, now);
      if (accepted) {
        session->last_valid = now;
      }
      return accepted;
    }

    return false;
  }

  void service_t::mix(std::span<float> samples, clock::time_point now) {
    std::array<float, FRAME_SAMPLES> buffer;
    const auto part = std::span {buffer}.first(std::min(samples.size(), buffer.size()));

    std::ranges::fill(samples, 0.0f);
    {
      std::lock_guard lock {_impl->mutex};
      for (const auto &session : _impl->sessions) {
        if (!session->source.pull(part, now)) {
          continue;
        }
        for (std::size_t i = 0; i < part.size(); ++i) {
          samples[i] += part[i];
        }
      }
    }

    for (auto &sample : samples) {
      sample = std::clamp(sample * _impl->options.gain, -1.0f, 1.0f);
    }
  }

  namespace {
    /**
     * @brief Service shared by all sessions. It exists while a session with a microphone runs.
     */
    struct {
      std::mutex mutex;
      std::unique_ptr<service_t> service;
    } shared;
  }  // namespace

#ifndef __APPLE__
}  // namespace client_mic

namespace platf {
  std::vector<mic_output_device_t> mic_output_devices() {
    return {};
  }

  std::unique_ptr<mic_output_t> mic_output(const std::string &, const std::string &) {
    return nullptr;
  }
}  // namespace platf

namespace client_mic {
#endif

  bool enabled() {
#ifdef __APPLE__
    return config::audio.stream_mic;
#else
    return false;
#endif
  }

  bool available() {
    if (!enabled()) {
      BOOST_LOG(debug) << "Client microphone is disabled or not supported on this platform"sv;
      return false;
    }

    const auto selection = select_device(platf::mic_output_devices(), config::audio.mic_device, config::audio.sink);
    if (!selection.device) {
      BOOST_LOG(warning) << "Client microphone is off for this session: "sv << selection.problem << '.';
      return false;
    }

    BOOST_LOG(info) << "Client microphone will be played into '"sv << selection.device->name << "'. Select this device as the microphone in your applications."sv;
    if (!selection.device->is_virtual || !selection.device->has_input) {
      BOOST_LOG(warning) << "'"sv << selection.device->name << "' may be a physical output, so the client's voice could be heard at the host."sv;
    }
    return true;
  }

  void session_started(session_params_t params) {
    std::lock_guard lock {shared.mutex};
    if (!shared.service) {
      auto output = platf::mic_output(config::audio.mic_device, config::audio.sink);
      if (!output) {
        return;
      }

      const auto address_family = net::get_effective_address_family(net::af_from_enum_string(config::sunshine.address_family));
      const auto port = net::map_port(stream::MIC_STREAM_PORT);
      boost::system::error_code ec;
      const auto address = boost::asio::ip::make_address(net::get_bind_address(address_family), ec);

      std::unique_ptr<service_t> service;
      if (!ec) {
        service = std::make_unique<service_t>(service_t::options_t {
          {address, port},
          std::move(output),
          static_cast<float>(config::audio.mic_volume) / 100.0f,
        });
        ec = service->start();
      }
      if (ec) {
        BOOST_LOG(error) << "Client microphone is off for this session: couldn't bind UDP port "sv << port << ": "sv << ec.message();
        return;
      }
      shared.service = std::move(service);
    }

    if (!params.encrypted) {
      BOOST_LOG(warning) << "The client doesn't encrypt its microphone audio."sv;
    }
    shared.service->add_session(std::move(params));
  }

  void session_ended(std::uint32_t id) {
    std::lock_guard lock {shared.mutex};
    if (!shared.service) {
      return;
    }

    if (const auto stats = shared.service->stats(id); stats && stats->accepted) {
      BOOST_LOG(info) << "Microphone packets: "sv << stats->accepted << " received, "sv << stats->concealed << " lost, "sv << stats->late << " late, "sv
                      << stats->replayed << " duplicate, "sv << stats->undecodable << " undecodable, "sv << stats->skipped << " skipped to reduce latency"sv;
    }

    if (!shared.service->remove_session(id)) {
      // Free the port for the next session now. Core Audio can take seconds to release a device when its daemon is
      // busy, which must not delay the end of the session.
      shared.service->stop_receiving();
      std::thread {[service = std::move(shared.service)]() mutable {
        service.reset();
      }}.detach();
    }
  }
}  // namespace client_mic
