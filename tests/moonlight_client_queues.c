/**
 * @file tests/moonlight_client_queues.c
 * @brief Drives the RTP queues of the Moonlight client with simulated packets.
 *
 * The queue sources are compiled here together with stand-ins for the rest of the client, so that the FEC
 * schedule is checked against the code that has to cope with it.
 */
#include "moonlight_client_queues.h"

#include <Limelight-internal.h>
#include <rs.h>

#include <RtpAudioQueue.c>
#undef FEC_VALIDATION_MODE
#undef FEC_VERBOSE
#include <RtpVideoQueue.c>

int AppVersionQuad[4] = {7, 1, 431, -1};
int AudioPacketDuration;
STREAM_CONFIGURATION StreamConfig;
CONNECTION_LISTENER_CALLBACKS ListenerCallbacks;

static RTP_VIDEO_QUEUE video;
static RTP_AUDIO_QUEUE audio;
static reed_solomon *audio_rs;
static client_result_t result;
static uint64_t now_us;

static void ignore_message(const char *format, ...) {
  (void) format;
}

uint64_t PltGetMicroseconds(void) {
  return now_us;
}

bool isReferenceFrameInvalidationEnabled(void) {
  return false;
}

void notifyFrameLost(unsigned int frame, bool speculative) {
  (void) frame;
  (void) speculative;
}

void connectionSawFrame(uint32_t frame) {
  (void) frame;
}

void connectionSendFrameFecStatus(PSS_FRAME_FEC_STATUS status) {
  _Static_assert(sizeof(*status) == sizeof(result.last_status), "FEC status size");
  memcpy(result.last_status, status, sizeof(*status));
  ++result.video_status_reports;
}

static uint8_t video_byte(uint32_t frame, uint32_t stream_index, size_t offset) {
  return (uint8_t) (frame * 31 + stream_index * 7 + offset * 13);
}

static uint8_t audio_byte(uint16_t sequence, size_t offset) {
  return (uint8_t) (sequence * 17 + offset * 5);
}

static NV_VIDEO_PACKET *video_header(uint8_t *packet) {
  return (NV_VIDEO_PACKET *) (packet + sizeof(RTP_PACKET) + 4);
}

void queueRtpPacket(PRTPV_QUEUE_ENTRY entry) {
  uint8_t *packet = (uint8_t *) entry->packet;
  const NV_VIDEO_PACKET *header = video_header(packet);
  const uint8_t *content = (const uint8_t *) (header + 1);
  const size_t size = CLIENT_VIDEO_SHARD_SIZE - (size_t) (content - packet);
  for (size_t i = 0; i < size; ++i) {
    if (content[i] != video_byte(header->frameIndex, header->streamPacketIndex >> 8, i)) {
      ++result.corrupt_packets;
      break;
    }
  }
  if ((header->flags & FLAG_EOF) && ((header->multiFecBlocks >> 4) & 3) == ((header->multiFecBlocks >> 6) & 3)) {
    ++result.video_frames;
  }
  free(entry->packet);
}

void client_start(int audio_packet_duration_ms) {
  // The matrix that both the host and the client use for audio
  static const unsigned char parity[] = {0x77, 0x40, 0x38, 0x0e, 0xc7, 0xa7, 0x0d, 0x6c};

  AudioPacketDuration = audio_packet_duration_ms;
  StreamConfig.packetSize = CLIENT_VIDEO_PACKET_SIZE;
  ListenerCallbacks.logMessage = ignore_message;
  memset(&result, 0, sizeof(result));
  now_us = 1;
  RtpvInitializeQueue(&video);
  RtpaInitializeQueue(&audio);
  audio_rs = reed_solomon_new(CLIENT_AUDIO_DATA_SHARDS, CLIENT_AUDIO_FEC_SHARDS);
  memcpy(audio_rs->p, parity, sizeof(parity));
}

void client_set_time(uint64_t microseconds) {
  now_us = microseconds;
}

void client_build_video_data(uint8_t *packet, uint32_t frame, unsigned block, unsigned blocks, uint32_t stream_index, int first, int last) {
  NV_VIDEO_PACKET *header = video_header(packet);
  uint8_t *content = (uint8_t *) (header + 1);

  memset(packet, 0, CLIENT_VIDEO_SHARD_SIZE);
  header->frameIndex = LE32(frame);
  header->streamPacketIndex = LE32(stream_index << 8);
  header->multiFecFlags = 0x10;
  header->multiFecBlocks = (uint8_t) (block << 4 | (blocks - 1) << 6);
  header->flags = FLAG_CONTAINS_PIC_DATA | (first ? FLAG_SOF : 0) | (last ? FLAG_EOF : 0);
  for (size_t i = 0; content + i < packet + CLIENT_VIDEO_SHARD_SIZE; ++i) {
    content[i] = video_byte(frame, stream_index, i);
  }
}

void client_finish_video_packet(uint8_t *packet, uint32_t frame, unsigned block, unsigned blocks, uint16_t sequence, unsigned index, unsigned data_shards, unsigned percentage) {
  RTP_PACKET *rtp = (RTP_PACKET *) packet;
  NV_VIDEO_PACKET *header = video_header(packet);

  rtp->header = 0x80 | FLAG_EXTENSION;
  rtp->sequenceNumber = BE16(sequence);
  rtp->timestamp = BE32(frame * 1500);
  header->frameIndex = LE32(frame);
  header->multiFecBlocks = (uint8_t) (block << 4 | (blocks - 1) << 6);
  header->fecInfo = LE32(index << 12 | data_shards << 22 | percentage << 4);
}

void client_receive_video(const uint8_t *packet) {
  // The client keeps the queue entry behind the packet
  uint8_t *buffer = malloc(CLIENT_VIDEO_SHARD_SIZE + sizeof(RTPV_QUEUE_ENTRY));
  RTPV_QUEUE_ENTRY *entry = (RTPV_QUEUE_ENTRY *) (buffer + CLIENT_VIDEO_SHARD_SIZE);
  RTP_PACKET *rtp = (RTP_PACKET *) buffer;

  memcpy(buffer, packet, CLIENT_VIDEO_SHARD_SIZE);
  memset(entry, 0, sizeof(*entry));
  rtp->sequenceNumber = BE16(rtp->sequenceNumber);
  rtp->timestamp = BE32(rtp->timestamp);
  rtp->ssrc = BE32(rtp->ssrc);
  if (RtpvAddPacket(&video, rtp, CLIENT_VIDEO_SHARD_SIZE, entry) == RTPF_RET_REJECTED) {
    free(buffer);
  }
}

static void drain_audio(int status) {
  uint16_t length;
  RTP_PACKET *packet;

  if (RTPQ_HANDLE_NOW(status)) {
    ++result.audio_packets;
  }
  if (!RTPQ_PACKET_READY(status)) {
    return;
  }
  while ((packet = RtpaGetQueuedPacket(&audio, 0, &length)) != NULL) {
    if (length == 0) {
      ++result.audio_concealed;
    } else {
      const uint8_t *content = (const uint8_t *) (packet + 1);
      ++result.audio_packets;
      for (size_t i = 0; i < CLIENT_AUDIO_SHARD_SIZE; ++i) {
        if (content[i] != audio_byte(packet->sequenceNumber, i)) {
          ++result.corrupt_packets;
          break;
        }
      }
    }
    free(packet);
  }
}

void client_receive_audio_data(uint16_t sequence) {
  uint8_t packet[sizeof(RTP_PACKET) + CLIENT_AUDIO_SHARD_SIZE] = {0};
  RTP_PACKET *rtp = (RTP_PACKET *) packet;

  rtp->header = 0x80;
  rtp->packetType = 97;
  rtp->sequenceNumber = sequence;
  rtp->timestamp = (uint32_t) sequence * AudioPacketDuration;
  for (size_t i = 0; i < CLIENT_AUDIO_SHARD_SIZE; ++i) {
    packet[sizeof(RTP_PACKET) + i] = audio_byte(sequence, i);
  }
  drain_audio(RtpaAddPacket(&audio, rtp, sizeof(packet)));
}

void client_receive_audio_parity(uint16_t base_sequence, unsigned index) {
  uint8_t shards[CLIENT_AUDIO_DATA_SHARDS + CLIENT_AUDIO_FEC_SHARDS][CLIENT_AUDIO_SHARD_SIZE] = {{0}};
  uint8_t *pointers[CLIENT_AUDIO_DATA_SHARDS + CLIENT_AUDIO_FEC_SHARDS];
  uint8_t packet[sizeof(RTP_PACKET) + sizeof(AUDIO_FEC_HEADER) + CLIENT_AUDIO_SHARD_SIZE] = {0};
  RTP_PACKET *rtp = (RTP_PACKET *) packet;
  AUDIO_FEC_HEADER *fec = (AUDIO_FEC_HEADER *) (rtp + 1);

  for (size_t shard = 0; shard < CLIENT_AUDIO_DATA_SHARDS + CLIENT_AUDIO_FEC_SHARDS; ++shard) {
    pointers[shard] = shards[shard];
    for (size_t i = 0; shard < CLIENT_AUDIO_DATA_SHARDS && i < CLIENT_AUDIO_SHARD_SIZE; ++i) {
      shards[shard][i] = audio_byte((uint16_t) (base_sequence + shard), i);
    }
  }
  reed_solomon_encode(audio_rs, pointers, CLIENT_AUDIO_DATA_SHARDS + CLIENT_AUDIO_FEC_SHARDS, CLIENT_AUDIO_SHARD_SIZE);

  rtp->header = 0x80;
  rtp->packetType = 127;
  rtp->sequenceNumber = (uint16_t) (base_sequence + CLIENT_AUDIO_DATA_SHARDS + index);
  fec->fecShardIndex = (uint8_t) index;
  fec->payloadType = 97;
  fec->baseSequenceNumber = BE16(base_sequence);
  fec->baseTimestamp = BE32((uint32_t) base_sequence * AudioPacketDuration);
  memcpy(fec + 1, shards[CLIENT_AUDIO_DATA_SHARDS + index], CLIENT_AUDIO_SHARD_SIZE);
  drain_audio(RtpaAddPacket(&audio, rtp, sizeof(packet)));
}

client_result_t client_stop(void) {
  RtpvCleanupQueue(&video);
  RtpaCleanupQueue(&audio);
  reed_solomon_release(audio_rs);
  audio_rs = NULL;
  return result;
}
