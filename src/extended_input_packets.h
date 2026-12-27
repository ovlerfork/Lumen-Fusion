/**
 * @file src/extended_input_packets.h
 * @brief Input packets that VoidLink and Foundation Sunshine add to the GameStream protocol.
 *
 * The pinned moonlight-common-c ends at packet type 0x55000007, so the layouts live here under their own names.
 */
#pragma once

// standard includes
#include <cstdint>

extern "C" {
#include <moonlight-common-c/src/Input.h>
}

namespace input::ext {
  constexpr std::uint32_t PEN_BARREL_ROLL_MAGIC = 0x5500000B;  ///< Pen packet with barrel roll appended.
  constexpr std::uint32_t MAGNIFY_MAGIC = 0x5500000C;  ///< Trackpad pinch.
  constexpr std::uint32_t PENCIL_GESTURE_MAGIC = 0x5500000D;  ///< Apple Pencil double tap or squeeze.
  constexpr std::uint32_t ROTATE_MAGIC = 0x5500000E;  ///< Trackpad rotation.

  constexpr std::uint16_t BARREL_ROLL_UNKNOWN = 0xFFFF;  ///< The client cannot measure barrel roll.

#pragma pack(push, 1)

  /**
   * @brief Trackpad pinch or rotation, sent as one phase of a running gesture.
   */
  struct trackpad_gesture_packet_t {
    NV_INPUT_HEADER header;  ///< Size and packet type.
    std::uint8_t phase;  ///< Value of `platf::gesture_phase_e`.
    netfloat amount;  ///< Incremental zoom fraction, or incremental degrees counter-clockwise.
  };

  /**
   * @brief Apple Pencil double tap or squeeze.
   */
  struct pencil_gesture_packet_t {
    NV_INPUT_HEADER header;  ///< Size and packet type.
    std::uint8_t event;  ///< Value of `platf::pencil_event_e`.
    netfloat x;  ///< Horizontal position in the video, 0 to 1.
    netfloat y;  ///< Vertical position in the video, 0 to 1.
  };

  /**
   * @brief Stock pen packet followed by the barrel roll angle.
   */
  struct pen_barrel_roll_packet_t {
    SS_PEN_PACKET pen;  ///< Stock pen fields, with a different packet type and size.
    std::uint16_t barrel_roll;  ///< Degrees, or BARREL_ROLL_UNKNOWN.
    std::uint16_t reserved;  ///< Zero.
  };

#pragma pack(pop)

  static_assert(sizeof(trackpad_gesture_packet_t) == 13);
  static_assert(sizeof(pencil_gesture_packet_t) == 17);
  static_assert(sizeof(pen_barrel_roll_packet_t) == 40);
}  // namespace input::ext
