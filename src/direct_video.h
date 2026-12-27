/**
 * @file src/direct_video.h
 * @brief Declarations for video sent over a byte stream instead of the video UDP socket.
 */
#pragma once

// standard includes
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

/**
 * @brief Hand-over of video datagrams from a streaming session to a transport such as the USB tunnel.
 *
 * The transport offers a channel and passes its single-use token to the client. The client names the token
 * in `/launch` or `/resume`, which binds the channel to that streaming session.
 */
namespace direct_video {
  constexpr std::size_t MAX_DATAGRAM_SIZE = 65507;  ///< Largest datagram the client accepts, equal to the UDP limit.
  constexpr std::size_t MAX_QUEUED_BYTES = 8 * 1024 * 1024;  ///< Video held for a transport that cannot keep up.
  constexpr int MIN_PACKET_SIZE = 1024;  ///< Smallest `packetSize` accepted for direct video.
  constexpr int MAX_PACKET_SIZE = 65000;  ///< Largest `packetSize` that leaves room for RTP and encryption headers.

  /**
   * @brief Outcome of queueing a batch of datagrams.
   */
  enum class push_e {
    queued,  ///< The batch will be sent.
    overflow,  ///< The queue was full and has been emptied. The caller must request an IDR frame.
    dropped,  ///< The batch was discarded because the channel is closed or waits for an IDR frame.
  };

  /**
   * @brief Bounded queue between the video sender thread and one transport connection.
   */
  class channel_t {
  public:
    /**
     * @brief Create an open channel.
     *
     * @param max_queued_bytes Limit for queued and unfinished data.
     */
    explicit channel_t(std::size_t max_queued_bytes = MAX_QUEUED_BYTES);

    /**
     * @brief Decide whether a frame may be sent.
     *
     * @param idr Whether the frame is an IDR frame.
     * @return False when the channel is closed, or when it overflowed and this frame depends on lost data.
     */
    bool begin_frame(bool idr);

    /**
     * @brief Queue framed datagrams.
     *
     * @param batch Data built with append_datagram().
     * @return Outcome. `overflow` is reported once per lost sequence of frames.
     */
    push_e push(std::string batch);

    /**
     * @brief Take the next batch. Its size counts against the limit until sent() is called.
     *
     * @return Next batch, or nothing when the queue is empty or the channel is closed.
     */
    std::optional<std::string> pop();

    /**
     * @brief Report that the batch returned by the last pop() was written.
     */
    void sent();

    /**
     * @brief Set the function that wakes the transport after push() and close().
     *
     * @param wake Function called from any thread with the channel locked. It must not call the channel.
     */
    void on_wake(std::function<void()> wake);

    /**
     * @brief Record that the client reads from the channel.
     */
    void reader_started();

    /**
     * @brief Wait until the client reads from the channel.
     *
     * @param timeout Maximum time to wait.
     * @return True when the client is reading and the channel is open.
     */
    bool wait_for_reader(std::chrono::milliseconds timeout);

    /**
     * @brief Check whether a streaming session owns the channel.
     *
     * @return True after a successful claim().
     */
    bool claimed() const;

    /**
     * @brief Check whether the channel is open.
     *
     * @return False after close().
     */
    bool active() const;

    /**
     * @brief Close the channel, discard queued data and wake both sides.
     */
    void close();

  private:
    friend std::shared_ptr<channel_t> claim(std::string_view token);

    mutable std::mutex mutex_;  ///< Guards all members below.
    std::condition_variable changed_;  ///< Signals wait_for_reader().
    std::deque<std::string> queue_;  ///< Batches not yet taken by the transport.
    std::function<void()> wake_;  ///< Wakes the transport.
    const std::size_t max_queued_bytes_;  ///< Limit for queued_bytes_ plus in_flight_bytes_.
    std::size_t queued_bytes_ = 0;  ///< Size of queue_.
    std::size_t in_flight_bytes_ = 0;  ///< Size of the batch being written.
    bool claimed_ = false;  ///< Whether a session owns the channel.
    bool reader_started_ = false;  ///< Whether the client reads.
    bool waiting_for_idr_ = false;  ///< Whether frames are dropped until an IDR frame.
    bool closed_ = false;  ///< Whether the channel is closed.
  };

  /**
   * @brief Channel offered to a client together with its token.
   */
  struct offer_t {
    std::string token;  ///< Unpredictable, single-use UUID that names the channel.
    std::shared_ptr<channel_t> channel;  ///< Channel, usable until it is closed or released by the transport.
  };

  /**
   * @brief Create a channel that a paired client can claim.
   *
   * @return New offer.
   */
  offer_t offer();

  /**
   * @brief Claim an offered channel for a streaming session. A token works once.
   *
   * @param token Token received from the client.
   * @return Channel that closes when the last copy of this pointer is released, or null for an invalid token.
   */
  std::shared_ptr<channel_t> claim(std::string_view token);

  /**
   * @brief Append one datagram with its big-endian 16-bit length.
   *
   * @param batch Destination.
   * @param prefix Encryption header, or empty.
   * @param payload Datagram contents after the prefix.
   * @return False, without changing `batch`, when the datagram is empty or too large.
   */
  bool append_datagram(std::string &batch, std::string_view prefix, std::string_view payload);
}  // namespace direct_video
