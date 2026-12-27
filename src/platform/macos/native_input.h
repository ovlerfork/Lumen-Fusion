/**
 * @file src/platform/macos/native_input.h
 * @brief Declarations for trackpad, pen, touch and text input built from CoreGraphics events.
 */
#pragma once

// standard includes
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// platform includes
#include <ApplicationServices/ApplicationServices.h>

// local includes
#include "input_action.h"
#include "scroll_synthesizer.h"
#include "src/platform/native_input.h"

namespace platf::macos_input {

  /**
   * @brief Receives finished events, so tests can record what production posts.
   */
  class event_sink_t {
  public:
    /**
     * @brief Destroy the sink.
     */
    virtual ~event_sink_t() = default;

    /**
     * @brief Deliver one event.
     *
     * @param tap Place where the event enters the system.
     * @param event Event, valid during the call only.
     */
    virtual void post(CGEventTapLocation tap, CGEventRef event) = 0;

    /**
     * @brief Get the cursor position.
     *
     * @return Position in global display coordinates.
     */
    [[nodiscard]] virtual CGPoint cursor() const = 0;
  };

  /**
   * @brief Create the sink that posts events to the window server.
   *
   * @return Posting sink.
   */
  std::unique_ptr<event_sink_t> create_posting_sink();

  /**
   * @brief Settings of native input injection.
   */
  struct native_input_options_t {
    bool mouse = true;  ///< Allow pointer events.
    bool keyboard = true;  ///< Allow key events.
    bool trackpad_gestures = true;  ///< Handle pinch and rotate packets.
    bool pen = true;  ///< Handle pen packets.
    bool touch = true;  ///< Map touch contacts to the mouse and to gestures.
    bool momentum = true;  ///< Let content coast after a flick.
    double scroll_scale = 1.0;  ///< Scroll distance relative to the finger movement.
    input_action_t double_tap;  ///< Action for a Pencil double tap.
    input_action_t squeeze;  ///< Action held while the Pencil is squeezed.
  };

  /**
   * @brief Pen tilt in the units of NSEvent.tilt.
   */
  struct pen_tilt_t {
    double x = 0;  ///< -1 to 1, positive when the pen leans right.
    double y = 0;  ///< -1 to 1, positive when the pen leans toward the top of the screen.
  };

  /**
   * @brief Convert the client's tilt angles.
   *
   * @param rotation Compass direction the tip points to, in degrees clockwise from the top, or LI_ROT_UNKNOWN.
   * @param tilt Degrees from vertical, 0 to 90, or LI_TILT_UNKNOWN.
   * @return Tilt for CoreGraphics, zero when either angle is unknown or out of range.
   */
  pen_tilt_t convert_tilt(std::uint16_t rotation, std::uint8_t tilt);

  /**
   * @brief Split text into chunks that one keyboard event can carry.
   *
   * Characters that are drawn together stay in one chunk unless they exceed the limit, and surrogate pairs always do.
   *
   * @param text UTF-16 text.
   * @param limit Largest chunk in UTF-16 units, at least 2.
   * @return Chunks in order.
   */
  std::vector<std::u16string> split_text(const std::u16string &text, std::size_t limit);

  /**
   * @brief Decode UTF-8 and drop malformed bytes.
   *
   * @param bytes Input. On return it holds only a trailing incomplete character, which more input can complete.
   * @return Decoded text.
   */
  std::u16string take_utf8(std::string &bytes);

  /**
   * @brief Native input injection for one client on macOS.
   */
  class quartz_input_t final: public native_input_t {
  public:
    using now_t = std::function<clock::time_point()>;  ///< Source of the current time.

    /**
     * @brief Create native input injection.
     *
     * @param options Settings.
     * @param sink Receiver of events.
     * @param now Source of the current time.
     */
    quartz_input_t(native_input_options_t options, std::unique_ptr<event_sink_t> sink, now_t now = clock::now);

    ~quartz_input_t() override;

    quartz_input_t(const quartz_input_t &) = delete;
    quartz_input_t &operator=(const quartz_input_t &) = delete;

    void set_modifiers(std::uint8_t modifiers) override;
    void gesture(trackpad_gesture_e gesture, gesture_phase_e phase, float amount) override;
    bool scroll(int vertical, int horizontal) override;
    void touch(const touch_port_t &port, const touch_input_t &touch) override;
    void pen(const touch_port_t &port, const pen_input_t &pen) override;
    void pencil_gesture(const touch_port_t &port, pencil_event_e event, float x, float y) override;
    void text(std::string_view utf8) override;
    void mouse_activity() override;
    [[nodiscard]] bool holds_left_button() const override;
    [[nodiscard]] std::optional<clock::time_point> deadline() const override;
    void tick() override;
    void cancel() override;

  private:
    /**
     * @brief Pen data attached to mouse events.
     */
    struct pen_sample_t {
      double pressure = 0;  ///< 0 to 1.
      double distance = 0;  ///< Hover distance, 0 to 1.
      double x = 0;  ///< Normalized horizontal position.
      double y = 0;  ///< Normalized vertical position.
      pen_tilt_t tilt;  ///< Tilt.
      std::optional<double> roll;  ///< Barrel roll in degrees.
    };

    /**
     * @brief State of one mouse button.
     */
    struct button_t {
      int holders = 0;  ///< Number of inputs holding the button.
      int clicks = 0;  ///< Click count of the current press.
      CGPoint point {};  ///< Position of the last press.
      std::optional<clock::time_point> time;  ///< Time of the last press.
    };

    /**
     * @brief What touch contacts currently do.
     */
    enum class touch_mode_e {
      idle,  ///< No contact.
      pressing,  ///< One contact that may become a click, a scroll or a long press.
      panning,  ///< One contact scrolls.
      held,  ///< One contact was pressed long enough to right-click on release or to drag.
      dragging,  ///< One contact holds the left button.
      pair,  ///< Two contacts that may become a scroll, a pinch or a two-finger tap.
      pair_tap,  ///< The first of two contacts was lifted without moving.
      scrolling,  ///< Two contacts scroll.
      pinching,  ///< Two contacts zoom.
      done,  ///< The gesture is over; remaining contacts are ignored until all are lifted.
    };

    /**
     * @brief One touch contact.
     */
    struct contact_t {
      std::uint32_t id;  ///< Client pointer ID.
      CGPoint start;  ///< Position at touch-down.
      CGPoint point;  ///< Current position.
    };

    /**
     * @brief State of one trackpad gesture sent by the client.
     */
    struct gesture_state_t {
      bool open = false;  ///< The client began the gesture.
      bool posted = false;  ///< The begin event was posted.
      double pending = 0;  ///< Amount held back until the gesture is deliberate.
    };

    /**
     * @brief Deliver an event unless CoreGraphics failed to create it.
     *
     * @param tap Place where the event enters the system.
     * @param event Event, or null.
     */
    void post(CGEventTapLocation tap, CGEventRef event);

    /**
     * @brief Post a pinch or rotate event.
     *
     * @param gesture Gesture kind.
     * @param phase Gesture phase.
     * @param amount Zoom fraction or degrees.
     */
    void post_gesture(trackpad_gesture_e gesture, gesture_phase_e phase, double amount);

    /**
     * @brief Post a scroll event.
     *
     * @param step Distances and phases.
     */
    void post_scroll(const scroll_step_t &step);

    /**
     * @brief Post a mouse event.
     *
     * @param type Event type.
     * @param button Mouse button of the event.
     * @param point Position in global display coordinates.
     * @param clicks Click count.
     * @param pen Pen data to attach, or null for a plain mouse event.
     */
    void post_mouse(CGEventType type, CGMouseButton button, CGPoint point, int clicks, const pen_sample_t *pen = nullptr);

    /**
     * @brief Post a key event.
     *
     * @param key macOS virtual key code.
     * @param pressed Whether the key goes down.
     * @param flags Modifier flags after the event.
     */
    void post_key(CGKeyCode key, bool pressed, CGEventFlags flags);

    /**
     * @brief Post a key press and release that carry text.
     *
     * @param chunk Text short enough for one event.
     */
    void post_text(const std::u16string &chunk);

    /**
     * @brief Move the cursor, dragging with whichever button is held.
     *
     * @param point New position.
     * @param pen Pen data to attach, or null.
     */
    void move(CGPoint point, const pen_sample_t *pen = nullptr);

    /**
     * @brief Hold a mouse button. Several inputs can hold the same button.
     *
     * @param button Button to hold.
     * @param point Position of the press.
     * @param pen Pen data to attach, or null.
     */
    void press(CGMouseButton button, CGPoint point, const pen_sample_t *pen = nullptr);

    /**
     * @brief Stop holding a mouse button. The last holder releases it.
     *
     * @param button Held button.
     * @param point Position of the release.
     * @param pen Pen data to attach, or null.
     */
    void release(CGMouseButton button, CGPoint point, const pen_sample_t *pen = nullptr);

    /**
     * @brief Bring the pen into range with the current tool.
     */
    void pen_enter();

    /**
     * @brief Release the barrel buttons and take the pen out of range.
     */
    void pen_leave();

    /**
     * @brief Lift the pen tip.
     *
     * @param point Position of the lift.
     */
    void pen_lift(CGPoint point);

    /**
     * @brief Post a tablet proximity event.
     *
     * @param enter Whether the pen comes into range.
     */
    void post_proximity(bool enter);

    /**
     * @brief Map barrel buttons to the right and middle mouse buttons.
     *
     * @param buttons Barrel buttons now held.
     * @param point Pen position.
     * @param sample Pen data to attach.
     */
    void update_pen_buttons(std::uint8_t buttons, CGPoint point, const pen_sample_t &sample);

    /**
     * @brief Turn the pen into an eraser or back. A running stroke keeps its tool.
     *
     * @param eraser Whether the pen erases.
     */
    void set_eraser_override(bool eraser);

    /**
     * @brief Start holding an action.
     *
     * @param action Action to hold.
     * @param point Position for mouse buttons.
     */
    void begin_action(const input_action_t &action, CGPoint point);

    /**
     * @brief Stop holding an action.
     *
     * @param action Held action.
     * @param point Position for mouse buttons.
     */
    void end_action(const input_action_t &action, CGPoint point);

    /**
     * @brief Add a touch contact.
     *
     * @param id Client pointer ID.
     * @param point Position.
     */
    void touch_down(std::uint32_t id, CGPoint point);

    /**
     * @brief Move a touch contact.
     *
     * @param id Client pointer ID.
     * @param point New position.
     */
    void touch_move(std::uint32_t id, CGPoint point);

    /**
     * @brief Remove a touch contact.
     *
     * @param id Client pointer ID.
     * @param point Last position.
     * @param cancelled Whether to end without a click or coasting.
     */
    void touch_up(std::uint32_t id, CGPoint point, bool cancelled);

    /**
     * @brief Remove all touch contacts without clicks or coasting.
     */
    void cancel_touches();

    /**
     * @brief Decide between scroll and pinch once the first two contacts moved far enough.
     */
    void start_pair();

    /**
     * @brief Get the midpoint of the first two contacts.
     *
     * @return Midpoint in global display coordinates.
     */
    [[nodiscard]] CGPoint pair_center() const;

    /**
     * @brief Get the distance between the first two contacts.
     *
     * @return Distance in points.
     */
    [[nodiscard]] double pair_distance() const;

    native_input_options_t options_;  ///< Settings.
    std::unique_ptr<event_sink_t> sink_;  ///< Receiver of events.
    now_t now_;  ///< Source of the current time.
    CGEventFlags flags_ = 0;  ///< Modifier flags held by the client.

    gesture_state_t magnify_;  ///< Pinch sent by the client.
    gesture_state_t rotate_;  ///< Rotation sent by the client.
    scroll_synthesizer_t scroll_;  ///< Scroll phases and coasting.

    std::array<button_t, 3> buttons_ {};  ///< Left, right and middle button.

    bool pen_in_range_ = false;  ///< A proximity-enter event was posted.
    bool pen_hovering_ = false;  ///< The client reports hovering, so the pen stays in range after a stroke.
    bool pen_touching_ = false;  ///< The tip holds the left button.
    bool pen_eraser_ = false;  ///< The pen in range is an eraser.
    bool eraser_override_ = false;  ///< A Pencil gesture turned the pen into an eraser.
    bool client_eraser_ = false;  ///< The client reports an eraser.
    std::uint8_t pen_buttons_ = 0;  ///< Barrel buttons held.
    CGPoint pen_point_ {};  ///< Last pen position.
    pen_sample_t pen_sample_;  ///< Last pen data.

    bool squeezing_ = false;  ///< The squeeze action is held.

    std::vector<contact_t> contacts_;  ///< Touch contacts in the order they started.
    touch_mode_e touch_mode_ = touch_mode_e::idle;  ///< What the contacts do.
    clock::time_point touch_time_;  ///< Start of the current press or pair.
    bool caught_scroll_ = false;  ///< Whether the current press stopped coasting content instead of clicking.
    CGPoint pan_point_ {};  ///< Position up to which the panning contact has scrolled.
    CGPoint pair_center_ {};  ///< Reference midpoint of the first two contacts.
    double pair_distance_ = 0;  ///< Reference distance of the first two contacts.

    std::string partial_text_;  ///< Incomplete UTF-8 character.
  };

}  // namespace platf::macos_input
