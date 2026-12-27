/**
 * @file src/loss_recovery.h
 * @brief Loss reports of the client, and the FEC schedule that lets short losses be repaired.
 */
#pragma once

// standard includes
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace loss_recovery {
  using clock = std::chrono::steady_clock;  ///< Clock for loss events and send times.

  constexpr std::uint16_t MSG_FRAME_FEC_STATUS = 0x5502;  ///< Control message with the FEC status of a video frame, client to host.
  constexpr std::size_t FRAME_FEC_STATUS_SIZE = 21;  ///< Size of the FEC status message.

  constexpr std::size_t MAX_SHARDS = 255;  ///< Data and parity packets in one 8-bit Reed-Solomon block.
  constexpr std::size_t MAX_PERCENTAGE = 255;  ///< Largest value of the FEC percentage in the video packet header.

  constexpr std::size_t LOSS_MIN_PARITY = 4;  ///< Fewest parity packets of a video block while packets are being lost.
  constexpr std::size_t LOSS_MAX_MIN_PARITY = 8;  ///< Limit up to which small video blocks get as many parity as data packets.

  constexpr std::chrono::seconds LOSS_HOLD {20};  ///< Time for which the last sign of loss keeps the extra video FEC on.
  constexpr std::chrono::milliseconds MAX_VIDEO_PARITY_DELAY {8};  ///< Longest gap between video data and parity.
  constexpr std::chrono::seconds SUMMARY_INTERVAL {20};  ///< Time covered by a summary.

  /**
   * @brief What became of the video frame that a FEC status describes.
   */
  enum class outcome_e {
    recovered,  ///< The client restored the missing data packets from parity.
    lost,  ///< Too few packets of the block arrived.
    block_missing,  ///< Nothing of a block arrived. The counts belong to the block before it.
  };

  /**
   * @brief FEC status of one block of a video frame.
   */
  struct fec_status_t {
    std::uint32_t frame;  ///< Frame number.
    std::uint16_t missing_before_highest;  ///< Packets missing before the last one that arrived.
    std::uint16_t data_packets;  ///< Data packets sent.
    std::uint16_t parity_packets;  ///< Parity packets sent.
    std::uint16_t received_data;  ///< Data packets received.
    std::uint16_t received_parity;  ///< Parity packets received.
    std::uint8_t percentage;  ///< FEC percentage from the packet header.
    std::uint8_t block;  ///< Index of the block in the frame.
    std::uint8_t blocks;  ///< Blocks in the frame.

    /**
     * @brief Tell whether the client could restore the frame.
     *
     * The client reports a block once it has restored data packets, or when it gives up on the block.
     *
     * @return Outcome as far as the message tells.
     */
    [[nodiscard]] outcome_e outcome() const;
  };

  /**
   * @brief Parse a FEC status message.
   *
   * @param payload Untrusted message without the control header.
   * @return Status, or empty when the message is malformed.
   */
  std::optional<fec_status_t> parse_fec_status(std::string_view payload);

  /**
   * @brief Parity of one video FEC block.
   */
  struct parity_t {
    std::size_t shards;  ///< Parity packets.
    std::size_t percentage;  ///< Percentage from which the client derives the number of parity packets.
  };

  /**
   * @brief Choose the parity of a video block.
   *
   * The client computes the number of parity packets from the 8-bit percentage in the packet header, so the
   * minimum is lowered where no percentage expresses it. The block never exceeds the Reed-Solomon limit.
   *
   * @param data_shards Data packets in the block.
   * @param percentage Configured FEC percentage. Zero turns FEC off.
   * @param min_parity Fewest parity packets wanted.
   * @return Parity packets and the matching percentage.
   */
  parity_t plan_parity(std::size_t data_shards, std::size_t percentage, std::size_t min_parity);

  /**
   * @brief Get the fewest parity packets for a video block while packets are being lost.
   *
   * Short losses take three or four packets in a row, others the rest of the frame. With up to eight data
   * packets, the parity alone restores the block.
   *
   * @param data_shards Data packets in the block.
   * @param requested Minimum that the client asked for.
   * @return Fewest parity packets.
   */
  std::size_t loss_min_parity(std::size_t data_shards, std::size_t requested);

  /**
   * @brief Get the gap between video data and parity while packets are being lost.
   *
   * The client drops an incomplete frame when the next one starts, so the gap stays within half a frame.
   *
   * @param framerate Frame rate of the stream.
   * @return Gap.
   */
  clock::duration video_parity_delay(int framerate);

  /**
   * @brief Get the time from the last data packet of an audio block to one of its parity packets.
   *
   * The client gives up on an incomplete block when the next one starts, one packet duration after the last data
   * packet. The parity packets divide that time evenly, so that a short loss does not take all three.
   *
   * @param packet_duration Audio packet duration in milliseconds.
   * @param index Index of the parity packet.
   * @param count Parity packets in the block.
   * @return Time after the last data packet.
   */
  clock::duration audio_parity_delay(int packet_duration, std::size_t index, std::size_t count);

  /**
   * @brief Packets that are sent some time after the packets they protect.
   *
   * A sender thread serves several sessions, so it must not sleep until parity is due. It waits for new data no
   * longer than until the next deadline instead.
   *
   * @tparam T What to send.
   */
  template<class T>
  class late_packets_t {
  public:
    /**
     * @brief Add a packet.
     *
     * @param due Time to send it.
     * @param owner Session that it belongs to. Only compared, never dereferenced.
     * @param value What to send.
     */
    void add(clock::time_point due, const void *owner, T value) {
      entries_.push_back({due, owner, std::move(value)});
    }

    /**
     * @brief Send what is due.
     *
     * @param now Current time.
     * @param send Function that sends a value.
     */
    template<class Send>
    void send_due(clock::time_point now, Send &&send) {
      send_if(send, [now](const entry_t &entry) {
        return entry.due <= now;
      });
    }

    /**
     * @brief Send everything of a session, because its next data must not overtake the parity.
     *
     * @param owner Session.
     * @param send Function that sends a value.
     */
    template<class Send>
    void send_owned(const void *owner, Send &&send) {
      send_if(send, [owner](const entry_t &entry) {
        return entry.owner == owner;
      });
    }

    /**
     * @brief Get the time until the next packet is due.
     *
     * @param now Current time.
     * @return Time to wait, or empty when there is nothing to send.
     */
    [[nodiscard]] std::optional<clock::duration> wait_time(clock::time_point now) const {
      std::optional<clock::duration> wait;
      for (const auto &entry : entries_) {
        const auto left = std::max(entry.due - now, clock::duration::zero());
        wait = wait ? std::min(*wait, left) : left;
      }
      return wait;
    }

  private:
    struct entry_t {
      clock::time_point due;
      const void *owner;
      T value;
    };

    template<class Send, class Predicate>
    void send_if(Send &send, const Predicate &predicate) {
      for (auto entry = entries_.begin(); entry != entries_.end();) {
        if (predicate(*entry)) {
          send(entry->value);
          entry = entries_.erase(entry);
        } else {
          ++entry;
        }
      }
    }

    std::vector<entry_t> entries_;
  };

  /**
   * @brief Loss events and FEC effort in one summary interval.
   */
  struct summary_t {
    unsigned recovered = 0;  ///< Reports of restored blocks.
    unsigned lost = 0;  ///< Reports of blocks with too few packets.
    unsigned block_missing = 0;  ///< Reports of blocks of which nothing arrived.
    unsigned idr_requests = 0;  ///< Key frames requested by the client, for loss or any other reason.
    unsigned invalidations = 0;  ///< Reference frame invalidations requested by the client.
    unsigned long long lost_data = 0;  ///< Data packets of the lost blocks.
    unsigned long long lost_received_data = 0;  ///< Data packets that arrived of the lost blocks.
    unsigned long long lost_parity = 0;  ///< Parity packets of the lost blocks.
    unsigned long long lost_received_parity = 0;  ///< Parity packets that arrived of the lost blocks.
    unsigned frames = 0;  ///< Frames sent.
    unsigned late_parity_frames = 0;  ///< Frames sent with parity behind a gap.
    unsigned long long extra_parity = 0;  ///< Parity packets added because of loss.

    /**
     * @brief Format the summary for the log.
     *
     * @return One line of text.
     */
    [[nodiscard]] std::string to_string() const;
  };

  /**
   * @brief Remembers recent video loss of one session. The control and video threads share it.
   */
  class monitor_t {
  public:
    /**
     * @brief Record a FEC status.
     *
     * @param status Parsed status.
     * @param now Current time.
     */
    void report(const fec_status_t &status, clock::time_point now);

    /**
     * @brief Record a request for a key frame. A frame of which nothing arrived causes only this, no FEC status.
     *
     * @param now Current time.
     */
    void idr_requested(clock::time_point now);

    /**
     * @brief Record a request to invalidate reference frames.
     *
     * @param now Current time.
     */
    void frames_invalidated(clock::time_point now);

    /**
     * @brief Check whether loss was seen recently.
     *
     * @param now Current time.
     * @return `true` while the extra FEC should be used.
     */
    [[nodiscard]] bool active(clock::time_point now) const;

    /**
     * @brief Record a sent frame.
     *
     * @param late_parity Whether the parity was sent behind a gap.
     * @param extra_parity Parity packets added because of loss.
     * @param now Current time.
     * @return Summary, when an interval ended in which loss was seen.
     */
    std::optional<summary_t> frame_sent(bool late_parity, std::size_t extra_parity, clock::time_point now);

  private:
    mutable std::mutex mutex_;
    std::optional<clock::time_point> last_loss_;
    std::optional<clock::time_point> summary_start_;
    summary_t summary_;
  };
}  // namespace loss_recovery
