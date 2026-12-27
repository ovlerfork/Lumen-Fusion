/**
 * @file src/client_microphone.h
 * @brief Declarations for receiving microphone audio from a client and playing it into a loopback device.
 *
 * VoidLink and Foundation Sunshine compatible clients send Opus in their own UDP datagrams to a port learned from
 * RTSP `SETUP streamid=mic`. The protocol has no feedback, retransmission, or authentication tag.
 */
#pragma once

// standard includes
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// lib includes
#include <boost/asio.hpp>

// local includes
#include "crypto.h"
#include "platform/common.h"

struct OpusDecoder;

/**
 * @brief Client microphone reception, decoding, and playback.
 */
namespace client_mic {
  using clock = std::chrono::steady_clock;  ///< Clock used for arrival times and pacing.

  constexpr int SAMPLE_RATE = 48000;  ///< Sample rate of decoded audio in hertz.
  constexpr std::size_t FRAME_SAMPLES = 960;  ///< Samples mixed at once, 20 ms.
  constexpr std::size_t MAX_PACKET_SIZE = 1400;  ///< Largest datagram a client sends.
  constexpr std::size_t MAX_OPUS_SAMPLES = 5760;  ///< Samples in the longest Opus packet, 120 ms.
  constexpr std::size_t MIN_TARGET_SAMPLES = 2 * FRAME_SAMPLES;  ///< Jitter buffer target on a steady network, 40 ms.
  constexpr std::size_t MAX_TARGET_SAMPLES = 6 * FRAME_SAMPLES;  ///< Jitter buffer target on a poor network, 120 ms.
  constexpr std::size_t MAX_BUFFERED_SAMPLES = 9 * FRAME_SAMPLES;  ///< Latency cap of the jitter buffer, 180 ms.

  /**
   * @brief Fields of a microphone datagram.
   */
  struct packet_t {
    std::uint16_t sequence;  ///< Sequence number, increased by one per packet.
    std::uint32_t timestamp_ms;  ///< Client monotonic clock in milliseconds.
    std::string_view payload;  ///< Opus packet or its ciphertext.
  };

  /**
   * @brief Parse a microphone datagram.
   *
   * @param datagram Bytes received from the network.
   * @return Packet referring to `datagram`, or no value when it is malformed.
   */
  std::optional<packet_t> parse_packet(std::string_view datagram);

  /**
   * @brief Get the duration of an Opus packet.
   *
   * @param payload Opus packet.
   * @return Samples at 48 kHz, or 0 when the packet is invalid.
   */
  std::size_t opus_samples(std::string_view payload);

  /**
   * @brief Counters that describe reception quality.
   */
  struct source_stats_t {
    std::uint64_t accepted;  ///< Packets queued for playback.
    std::uint64_t replayed;  ///< Packets rejected as duplicates, replays, or implausible jumps.
    std::uint64_t late;  ///< Packets that arrived after their audio was concealed.
    std::uint64_t concealed;  ///< Missing packets replaced by concealment or silence.
    std::uint64_t undecodable;  ///< Packets that the decoder rejected.
    std::uint64_t skipped;  ///< Packets skipped to reduce latency.
  };

  /**
   * @brief Adaptive jitter buffer and Opus decoder for the microphone of one session.
   *
   * The object is not synchronized. Time is supplied by the caller.
   */
  class source_t {
  public:
    /**
     * @brief Create a decoder.
     */
    source_t();
    ~source_t();
    source_t(const source_t &) = delete;
    source_t &operator=(const source_t &) = delete;

    /**
     * @brief Check whether a sequence number is plausible and unused, without accepting it.
     *
     * @param sequence Sequence number from the datagram.
     * @param now Arrival time.
     * @return False for duplicates, replays, and implausible jumps.
     */
    bool is_new(std::uint16_t sequence, clock::time_point now) const;

    /**
     * @brief Queue a decrypted packet.
     *
     * @param sequence Sequence number from the datagram.
     * @param timestamp_ms Client timestamp from the datagram.
     * @param payload Opus packet.
     * @param now Arrival time.
     * @return True when the packet was queued.
     */
    bool push(std::uint16_t sequence, std::uint32_t timestamp_ms, std::string_view payload, clock::time_point now);

    /**
     * @brief Produce the next samples for playback.
     *
     * @param samples Destination, filled completely; silence is written when no audio is available.
     * @param now Current time.
     * @return True when the samples contain client audio or concealment.
     */
    bool pull(std::span<float> samples, clock::time_point now);

    /**
     * @brief Get the amount of buffered audio, including gaps left by missing packets.
     *
     * @return Samples between the playback position and the newest packet.
     */
    std::size_t buffered() const;

    /**
     * @brief Get the buffer level that the current network jitter calls for.
     *
     * @return Target level in samples.
     */
    std::size_t target() const;

    /**
     * @brief Get reception counters.
     *
     * @return Counters since creation.
     */
    const source_stats_t &stats() const {
      return _stats;
    }

  private:
    struct queued_t {
      std::vector<std::uint8_t> payload;  ///< Opus packet.
      std::size_t samples;  ///< Duration in samples.
    };

    struct decoder_deleter_t {
      void operator()(OpusDecoder *decoder) const;
    };

    std::optional<int> sequence_distance(std::uint16_t sequence, clock::time_point now) const;
    std::optional<std::int64_t> accept_sequence(std::uint16_t sequence, clock::time_point now);
    void observe_arrival(std::int64_t sequence, std::uint32_t timestamp_ms, clock::time_point now);
    bool decode(const queued_t *packet, std::size_t samples, bool recover_previous);
    bool decode_next();
    void limit_latency();
    void restart();

    std::unique_ptr<OpusDecoder, decoder_deleter_t> _decoder;
    std::map<std::int64_t, queued_t> _queue;  ///< Packets by extended sequence number.
    std::int64_t _next = 0;  ///< Extended sequence number to decode next.
    std::size_t _packet_samples = FRAME_SAMPLES;  ///< Duration of the latest packet.

    std::optional<std::int64_t> _highest;  ///< Highest extended sequence number accepted.
    std::uint64_t _seen = 0;  ///< Bitmap of accepted packets below and including the highest.
    clock::time_point _highest_at;  ///< Arrival time of the highest packet.

    std::int64_t _first_timed_sequence = 0;  ///< Extended sequence number that started `_offsets`.
    std::int64_t _timed_sequence = 0;  ///< Extended sequence number of the newest packet in `_offsets`.
    std::uint32_t _timed_timestamp_ms = 0;  ///< Client timestamp of the newest packet in `_offsets`.
    std::deque<std::int64_t> _offsets;  ///< Recent arrival times relative to the media clock, in samples.
    std::size_t _target = MIN_TARGET_SAMPLES;  ///< Desired buffer level in samples.
    double _level = MIN_TARGET_SAMPLES;  ///< Smoothed buffer level in samples.

    std::vector<float> _pcm;  ///< Decoded samples, including a few already played for interpolation.
    std::vector<float> _decoded = std::vector<float>(MAX_OPUS_SAMPLES);  ///< Decoder output.
    double _position = 0;  ///< Playback position in `_pcm`.
    bool _playing = false;  ///< Whether playback started after the last pause.
    clock::time_point _waiting_since;  ///< Arrival time of the first packet after a pause.
    int _concealed_in_row = 0;  ///< Consecutive frames without a packet.
    int _starved_frames = 0;  ///< Frames concealed since the buffer ran dry.
    source_stats_t _stats {};
  };

  /**
   * @brief Lock-free sample queue between one writer and one real-time reader.
   */
  class sample_ring_t {
  public:
    static constexpr std::size_t CAPACITY = 16384;  ///< Capacity in samples; a power of two.

    /**
     * @brief Append samples. Samples that do not fit are dropped.
     *
     * @param samples Samples to append.
     */
    void write(std::span<const float> samples);

    /**
     * @brief Remove samples and pad with silence. Safe to call from a real-time thread.
     *
     * @param samples Destination, filled completely.
     * @return Number of queued samples that were read.
     */
    std::size_t read(std::span<float> samples);

    /**
     * @brief Count queued samples.
     *
     * @return Samples written but not read.
     */
    std::size_t size() const;

    /**
     * @brief Discard all samples. The reader must be stopped.
     */
    void clear();

  private:
    std::array<float, CAPACITY> _samples {};
    std::atomic<std::uint64_t> _written {0};
    std::atomic<std::uint64_t> _read {0};
  };

  /**
   * @brief Device chosen for playback, or the reason why none was chosen.
   */
  struct device_selection_t {
    std::optional<platf::mic_output_device_t> device;  ///< Chosen device.
    std::string problem;  ///< Explanation for the log when no device was chosen.
  };

  /**
   * @brief Choose the device that receives microphone audio.
   *
   * Automatic selection only considers known loopback drivers, so the client's voice is never played on speakers.
   *
   * @param devices Available devices.
   * @param preference Configured UID or name, or empty for automatic selection.
   * @param capture_sink Configured capture device. It is never chosen, because the client would hear itself.
   * @return Chosen device or the problem.
   */
  device_selection_t select_device(const std::vector<platf::mic_output_device_t> &devices, const std::string &preference, const std::string &capture_sink);

  /**
   * @brief Session whose client may send microphone audio.
   */
  struct session_params_t {
    std::uint32_t id;  ///< Launch session identifier.
    boost::asio::ip::address address;  ///< Address of the client's RTSP connection.
    bool encrypted;  ///< Whether the client negotiated microphone encryption.
    crypto::aes_t key;  ///< AES-128 key from the launch request.
    std::uint32_t key_id;  ///< Base for the per-packet initialization vector.
  };

  /**
   * @brief Receives microphone datagrams, attributes them to sessions, and plays the mixed audio.
   */
  class service_t {
  public:
    /**
     * @brief Settings for a service.
     */
    struct options_t {
      boost::asio::ip::udp::endpoint endpoint;  ///< Local UDP endpoint; port 0 selects a free port.
      std::unique_ptr<platf::mic_output_t> output;  ///< Destination for mixed audio.
      float gain = 1.0f;  ///< Linear gain applied before playback.
    };

    /**
     * @brief Store settings without starting.
     *
     * @param options Service settings.
     */
    explicit service_t(options_t options);
    ~service_t();
    service_t(const service_t &) = delete;
    service_t &operator=(const service_t &) = delete;

    /**
     * @brief Bind the socket and start the receiver and mixer threads.
     *
     * @return Error from binding, if any.
     */
    boost::system::error_code start();

    /**
     * @brief Close the socket.
     */
    void stop_receiving();

    /**
     * @brief Close the socket, stop playback, and release the output device.
     */
    void stop();

    /**
     * @brief Get the bound UDP port.
     *
     * @return Local port.
     */
    std::uint16_t port() const;

    /**
     * @brief Accept audio from a session's client.
     *
     * @param params Session identity and key.
     */
    void add_session(session_params_t params);

    /**
     * @brief Reject further audio from a session and discard what is buffered.
     *
     * @param id Launch session identifier.
     * @return Number of sessions left.
     */
    std::size_t remove_session(std::uint32_t id);

    /**
     * @brief Get reception counters of a session.
     *
     * @param id Launch session identifier.
     * @return Counters, or no value for an unknown session.
     */
    std::optional<source_stats_t> stats(std::uint32_t id) const;

    /**
     * @brief Process one datagram.
     *
     * @param datagram Received bytes.
     * @param sender Source endpoint.
     * @param now Arrival time.
     * @return True when the datagram belongs to a session and is valid.
     */
    bool receive(std::string_view datagram, const boost::asio::ip::udp::endpoint &sender, clock::time_point now);

    /**
     * @brief Mix the next frame of all sessions.
     *
     * @param samples Destination, filled completely.
     * @param now Current time.
     */
    void mix(std::span<float> samples, clock::time_point now);

  private:
    struct impl_t;
    std::unique_ptr<impl_t> _impl;
  };

  /**
   * @brief Check whether the feature is enabled and supported on this platform.
   *
   * @return True when microphone encryption should be offered to clients.
   */
  bool enabled();

  /**
   * @brief Check whether a client may set up a microphone stream, and log the reason if not.
   *
   * @return True when the feature is enabled and a playback device exists.
   */
  bool available();

  /**
   * @brief Start receiving microphone audio for a session. Failures are logged and leave the stream running.
   *
   * @param params Session identity and key.
   */
  void session_started(session_params_t params);

  /**
   * @brief Stop receiving microphone audio for a session. Unknown sessions are ignored.
   *
   * @param id Launch session identifier.
   */
  void session_ended(std::uint32_t id);
}  // namespace client_mic
