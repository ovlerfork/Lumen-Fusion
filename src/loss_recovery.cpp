/**
 * @file src/loss_recovery.cpp
 * @brief Loss reports of the client, and the FEC schedule that lets short losses be repaired.
 */
// standard includes
#include <format>

// local includes
#include "loss_recovery.h"

namespace loss_recovery {
  namespace {
    constexpr std::size_t MAX_DATA_PACKETS = 1023;  ///< Limit of the 10-bit packet count in the video header.
    constexpr std::uint8_t MAX_BLOCKS = 4;  ///< Limit of the 2-bit block index in the video header.

    /**
     * @brief Compute the parity packets like the client does.
     *
     * @param data_shards Data packets in the block.
     * @param percentage FEC percentage.
     * @return Parity packets.
     */
    constexpr std::size_t client_parity(std::size_t data_shards, std::size_t percentage) {
      return (data_shards * percentage + 99) / 100;
    }
  }  // namespace

  outcome_e fec_status_t::outcome() const {
    if (received_data >= data_packets) {
      return outcome_e::block_missing;
    }
    return received_data + received_parity >= data_packets ? outcome_e::recovered : outcome_e::lost;
  }

  std::optional<fec_status_t> parse_fec_status(std::string_view payload) {
    if (payload.size() < FRAME_FEC_STATUS_SIZE) {
      return std::nullopt;
    }

    const auto byte = [&payload](std::size_t offset) {
      return static_cast<std::uint8_t>(payload[offset]);
    };
    const auto word = [&byte](std::size_t offset) {
      return static_cast<std::uint16_t>(byte(offset) << 8 | byte(offset + 1));
    };

    // The sequence numbers at offsets 4 and 6 say nothing that the counts do not
    const fec_status_t status {
      .frame = static_cast<std::uint32_t>(word(0)) << 16 | word(2),
      .missing_before_highest = word(8),
      .data_packets = word(10),
      .parity_packets = word(12),
      .received_data = word(14),
      .received_parity = word(16),
      .percentage = byte(18),
      .block = byte(19),
      .blocks = byte(20),
    };

    if (status.data_packets > MAX_DATA_PACKETS || status.parity_packets != client_parity(status.data_packets, status.percentage) ||
        status.received_data > status.data_packets || status.received_parity > status.parity_packets ||
        status.missing_before_highest > status.data_packets + status.parity_packets ||
        status.blocks < 1 || status.blocks > MAX_BLOCKS || status.block >= MAX_BLOCKS) {
      return std::nullopt;
    }

    return status;
  }

  parity_t plan_parity(std::size_t data_shards, std::size_t percentage, std::size_t min_parity) {
    if (percentage == 0 || data_shards == 0 || data_shards >= MAX_SHARDS) {
      return {0, 0};
    }

    percentage = std::min(percentage, MAX_PERCENTAGE);
    const auto limit = MAX_SHARDS - data_shards;
    const auto usual = client_parity(data_shards, percentage);
    if (usual >= min_parity && usual <= limit) {
      return {usual, percentage};
    }

    const auto wanted = std::min(std::max(usual, min_parity), limit);
    percentage = std::min(100 * wanted / data_shards, MAX_PERCENTAGE);

    // Rounding down can fall short of the wanted number in large blocks
    if (client_parity(data_shards, percentage) < wanted && percentage < MAX_PERCENTAGE && client_parity(data_shards, percentage + 1) <= limit) {
      ++percentage;
    }
    return {client_parity(data_shards, percentage), percentage};
  }

  std::size_t loss_min_parity(std::size_t data_shards, std::size_t requested) {
    return std::max(requested, std::clamp(data_shards, LOSS_MIN_PARITY, LOSS_MAX_MIN_PARITY));
  }

  clock::duration video_parity_delay(int framerate) {
    const clock::duration interval = clock::duration {std::chrono::seconds {1}} / std::max(framerate, 1);
    return std::min<clock::duration>(interval / 2, MAX_VIDEO_PARITY_DELAY);
  }

  clock::duration audio_parity_delay(int packet_duration, std::size_t index, std::size_t count) {
    const clock::duration interval = std::chrono::milliseconds {std::clamp(packet_duration, 0, 100)};
    return interval * static_cast<int>(index + 1) / static_cast<int>(count + 1);
  }

  std::string summary_t::to_string() const {
    return std::format(
      "{} frames recovered, {} lost, {} with a missing block, {} key frame requests, {} invalidations; "
      "lost frames had {}/{} data and {}/{} parity packets; {} of {} frames sent with late parity, {} parity packets added",
      recovered,
      lost,
      block_missing,
      idr_requests,
      invalidations,
      lost_received_data,
      lost_data,
      lost_received_parity,
      lost_parity,
      late_parity_frames,
      frames,
      extra_parity
    );
  }

  void monitor_t::report(const fec_status_t &status, clock::time_point now) {
    std::lock_guard lock {mutex_};
    last_loss_ = now;
    switch (status.outcome()) {
      case outcome_e::recovered:
        ++summary_.recovered;
        break;
      case outcome_e::lost:
        ++summary_.lost;
        summary_.lost_data += status.data_packets;
        summary_.lost_received_data += status.received_data;
        summary_.lost_parity += status.parity_packets;
        summary_.lost_received_parity += status.received_parity;
        break;
      case outcome_e::block_missing:
        ++summary_.block_missing;
        break;
    }
  }

  void monitor_t::idr_requested(clock::time_point now) {
    std::lock_guard lock {mutex_};
    last_loss_ = now;
    ++summary_.idr_requests;
  }

  void monitor_t::frames_invalidated(clock::time_point now) {
    std::lock_guard lock {mutex_};
    last_loss_ = now;
    ++summary_.invalidations;
  }

  bool monitor_t::active(clock::time_point now) const {
    std::lock_guard lock {mutex_};
    return last_loss_ && now - *last_loss_ < LOSS_HOLD;
  }

  std::optional<summary_t> monitor_t::frame_sent(bool late_parity, std::size_t extra_parity, clock::time_point now) {
    std::lock_guard lock {mutex_};
    if (!summary_start_) {
      summary_start_ = now;
    }

    ++summary_.frames;
    summary_.late_parity_frames += late_parity ? 1 : 0;
    summary_.extra_parity += extra_parity;
    if (now - *summary_start_ < SUMMARY_INTERVAL) {
      return std::nullopt;
    }

    summary_start_ = now;
    const auto summary = std::exchange(summary_, {});
    if (summary.recovered + summary.lost + summary.block_missing + summary.idr_requests + summary.invalidations == 0) {
      return std::nullopt;
    }
    return summary;
  }
}  // namespace loss_recovery
