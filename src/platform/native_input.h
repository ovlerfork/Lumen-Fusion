/**
 * @file src/platform/native_input.h
 * @brief Interface for pointer input that the shared virtual HID devices cannot express.
 */
#pragma once

// standard includes
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>

// local includes
#include "src/platform/common.h"

namespace platf {

  /**
   * @brief Kind of a two-finger trackpad gesture.
   */
  enum class trackpad_gesture_e {
    magnify,  ///< Pinch. Amounts are fractions of the current size.
    rotate,  ///< Rotation. Amounts are degrees, counter-clockwise positive.
  };

  /**
   * @brief Phase of a trackpad gesture, with the values used on the wire.
   */
  enum class gesture_phase_e : std::uint8_t {
    begin = 1,  ///< Fingers started the gesture.
    change = 2,  ///< Fingers moved.
    end = 4,  ///< Fingers were lifted.
    cancel = 8,  ///< The client abandoned the gesture.
  };

  /**
   * @brief Apple Pencil gesture event, with the values used on the wire.
   */
  enum class pencil_event_e : std::uint8_t {
    double_tap = 0,  ///< Double tap on the barrel.
    squeeze_begin = 1,  ///< Squeeze started.
    squeeze_change = 2,  ///< Pencil moved while squeezed.
    squeeze_end = 4,  ///< Squeeze released.
    squeeze_cancel = 8,  ///< Squeeze abandoned by the client.
  };

  /**
   * @brief Modifier keys a client holds while it sends pointer input.
   */
  namespace held_modifier {
    constexpr std::uint8_t shift = 0x01;  ///< Either Shift key.
    constexpr std::uint8_t control = 0x02;  ///< Either Control key.
    constexpr std::uint8_t alt = 0x04;  ///< Either Alt or Option key.
    constexpr std::uint8_t meta = 0x08;  ///< Either Windows or Command key.
  }  // namespace held_modifier

  /**
   * @brief Extended input the host can currently inject, taking its settings into account.
   */
  struct native_input_support_t {
    bool pen_touch = false;  ///< Pen and touch packets, including barrel roll.
    bool trackpad_gestures = false;  ///< Pinch and rotate packets.
    bool pencil_gestures = false;  ///< Apple Pencil double tap and squeeze packets.
  };

  /**
   * @brief Pointer, gesture and text injection for one client.
   *
   * Called from the input worker only. An implementation keeps the state it needs to release everything the client
   * holds, and does so in cancel() and in its destructor.
   */
  class native_input_t {
  public:
    using clock = std::chrono::steady_clock;  ///< Clock used for deadlines.

    /**
     * @brief Release everything the client still holds.
     */
    virtual ~native_input_t() = default;

    /**
     * @brief Set the modifier keys applied to following pointer events.
     *
     * @param modifiers Combination of `held_modifier` bits.
     */
    virtual void set_modifiers(std::uint8_t modifiers) = 0;

    /**
     * @brief Advance a trackpad gesture.
     *
     * @param gesture Gesture kind.
     * @param phase Gesture phase.
     * @param amount Increment, only used while the gesture changes.
     */
    virtual void gesture(trackpad_gesture_e gesture, gesture_phase_e phase, float amount) = 0;

    /**
     * @brief Scroll with trackpad semantics.
     *
     * @param vertical Vertical wheel units, 120 per detent.
     * @param horizontal Horizontal wheel units, 120 per detent.
     * @return False when the event is a plain wheel detent that the regular scroll path should handle.
     */
    virtual bool scroll(int vertical, int horizontal) = 0;

    /**
     * @brief Handle a touch contact.
     *
     * @param port Bounds of the streamed display.
     * @param touch Touch event. The position is NaN when a release carried no usable position.
     */
    virtual void touch(const touch_port_t &port, const touch_input_t &touch) = 0;

    /**
     * @brief Handle a pen event.
     *
     * @param port Bounds of the streamed display.
     * @param pen Pen event. The position is NaN when a release carried no usable position.
     */
    virtual void pen(const touch_port_t &port, const pen_input_t &pen) = 0;

    /**
     * @brief Run the action assigned to an Apple Pencil gesture.
     *
     * @param port Bounds of the streamed display.
     * @param event Gesture event.
     * @param x Normalized horizontal position, or NaN when unknown.
     * @param y Normalized vertical position, or NaN when unknown.
     */
    virtual void pencil_gesture(const touch_port_t &port, pencil_event_e event, float x, float y) = 0;

    /**
     * @brief Type text regardless of the keyboard layout.
     *
     * @param utf8 UTF-8 text. A trailing incomplete character is completed by the next call.
     */
    virtual void text(std::string_view utf8) = 0;

    /**
     * @brief Report that the client moved or clicked the ordinary mouse, which stops coasting scrolls.
     */
    virtual void mouse_activity() = 0;

    /**
     * @brief Check whether a pen or touch contact holds the left mouse button.
     *
     * @return True while the button is held.
     */
    [[nodiscard]] virtual bool holds_left_button() const = 0;

    /**
     * @brief Get the time at which tick() has work to do.
     *
     * @return Next deadline, or std::nullopt when idle.
     */
    [[nodiscard]] virtual std::optional<clock::time_point> deadline() const = 0;

    /**
     * @brief Run work whose deadline has passed. Calling it early has no effect.
     */
    virtual void tick() = 0;

    /**
     * @brief Release buttons and keys, lift the pen and end open gestures.
     */
    virtual void cancel() = 0;
  };

#ifdef __APPLE__
  /**
   * @brief Report which extended input packets this host handles.
   *
   * @return Supported packets under the current configuration.
   */
  native_input_support_t native_input_support();

  /**
   * @brief Create native input injection for one client.
   *
   * @return Injector that posts to the operating system.
   */
  std::unique_ptr<native_input_t> create_native_input();
#else
  /**
   * @brief Report which extended input packets this host handles.
   *
   * @return Nothing, because the shared virtual devices are used on this platform.
   */
  inline native_input_support_t native_input_support() {
    return {};
  }

  /**
   * @brief Create native input injection for one client.
   *
   * @return Null, because the shared virtual devices are used on this platform.
   */
  inline std::unique_ptr<native_input_t> create_native_input() {
    return nullptr;
  }
#endif

}  // namespace platf
