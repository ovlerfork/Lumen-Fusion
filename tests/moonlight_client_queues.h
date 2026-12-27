/**
 * @file tests/moonlight_client_queues.h
 * @brief Drives the RTP queues of the Moonlight client with simulated packets.
 */
#pragma once

// standard includes
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CLIENT_VIDEO_PACKET_SIZE 64  ///< Negotiated video packet size, without the RTP header.
#define CLIENT_VIDEO_SHARD_SIZE (CLIENT_VIDEO_PACKET_SIZE + 16)  ///< Size of a video packet on the wire.
#define CLIENT_AUDIO_DATA_SHARDS 4  ///< Data packets in an audio FEC block.
#define CLIENT_AUDIO_FEC_SHARDS 2  ///< Parity packets in an audio FEC block.
#define CLIENT_AUDIO_SHARD_SIZE 40  ///< Size of the audio payload.

/// What the client received.
typedef struct {
  unsigned video_frames;  ///< Complete video frames.
  unsigned video_status_reports;  ///< FEC status messages.
  uint8_t last_status[21];  ///< Last FEC status message.
  unsigned audio_packets;  ///< Audio packets passed to the decoder.
  unsigned audio_concealed;  ///< Audio packets the decoder had to conceal.
  unsigned corrupt_packets;  ///< Packets with wrong content after recovery.
} client_result_t;

void client_start(int audio_packet_duration_ms);
void client_set_time(uint64_t microseconds);

/// Fill in the headers and content of a video data packet. Parity is computed from the whole packet.
void client_build_video_data(uint8_t *packet, uint32_t frame, unsigned block, unsigned blocks, uint32_t stream_index, int first, int last);

/// Set the header fields that are not covered by parity.
void client_finish_video_packet(uint8_t *packet, uint32_t frame, unsigned block, unsigned blocks, uint16_t sequence, unsigned index, unsigned data_shards, unsigned percentage);
void client_receive_video(const uint8_t *packet);

void client_receive_audio_data(uint16_t sequence);
void client_receive_audio_parity(uint16_t base_sequence, unsigned index);

/// Stop the client and return its counters.
client_result_t client_stop(void);

#ifdef __cplusplus
}
#endif
