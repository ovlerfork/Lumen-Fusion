/**
 * @file src/adaptive_display.h
 * @brief Declarations for the managed virtual desktop that follows the local display topology.
 *
 * The controller decides the role of the virtual display and whether it outlives a disconnect. Each
 * client that uses the desktop holds an ownership token from preparation until its stream has
 * drained, so late cleanup of one client or app cannot tear down the desktop of another.
 */
#pragma once

// standard includes
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace adaptive_display {
  /**
   * @brief Whether a usable local display exists.
   */
  enum class presence {
    unknown,  ///< The topology could not be determined.
    absent,  ///< No local display is usable.
    present,  ///< At least one local display is usable.
  };

  /**
   * @brief Observed display topology, without the virtual display itself.
   */
  struct topology {
    presence local = presence::unknown;  ///< Local display availability.
    std::uint32_t local_main = 0;  ///< Local display that should be main, or 0.
    std::uint32_t main_display = 0;  ///< Current main display, or 0 when unknown.
  };

  /**
   * @brief User policy captured when a desktop is launched.
   */
  struct policy {
    bool adaptive = true;  ///< Follow the local displays; otherwise the desktop is always primary.
    bool local_retain = false;  ///< Keep the desktop after a disconnect while a local display is usable.
    bool headless_retain = true;  ///< Keep the desktop after a disconnect while no local display is usable.
    std::string power = "display";  ///< Idle sleep to prevent while retained: "display", "system" or "none".
    presence override_local = presence::unknown;  ///< Replaces the detected local display state unless unknown.
  };

  /**
   * @brief Display mode of the virtual desktop.
   */
  struct mode {
    int width;  ///< Width in pixels.
    int height;  ///< Height in pixels.
    int fps;  ///< Refresh rate in Hz.

    bool operator==(const mode &) const = default;
  };

  /**
   * @brief Ownership of the desktop by one connection attempt; empty for unmanaged sessions.
   */
  struct token {
    std::uint64_t epoch = 0;  ///< Desktop generation, advanced by every app launch.
    std::uint64_t attempt = 0;  ///< Connection attempt within the process lifetime.

    /**
     * @brief Report whether the token owns a managed desktop.
     */
    explicit operator bool() const {
      return attempt != 0;
    }

    bool operator==(const token &) const = default;
  };

  /**
   * @brief Snapshot of the controller state.
   */
  struct status {
    std::uint32_t display = 0;  ///< Virtual display, or 0.
    std::size_t preparing = 0;  ///< Owners that have not started streaming.
    std::size_t active = 0;  ///< Owners that are streaming.
    bool paused = false;  ///< Whether the desktop is retained without a client.
    bool closed = false;  ///< Whether the controller has shut down.
    bool revoked = false;  ///< Whether the desktop no longer admits clients.
    presence role = presence::unknown;  ///< Local display state the current layout was chosen for.
    std::vector<token> revoked_owners;  ///< Streaming owners that must stop.
  };

  /**
   * @brief Native operations used by the controller.
   *
   * The controller serializes these calls. They must not call back into the controller or acquire
   * stream, process or RTSP locks.
   */
  struct backend {
    std::function<topology(std::uint32_t)> inspect;  ///< Observe the topology, ignoring the given virtual display.
    std::function<std::uint32_t(mode, const char *)> ensure;  ///< Create or reuse the display with a layout.
    std::function<bool(const char *, std::uint32_t)> layout;  ///< Apply a layout with a preferred local main display.
    std::function<bool(std::uint32_t)> healthy;  ///< Report ownership, which survives temporary invisibility.
    std::function<void()> destroy;  ///< Release the display.
    std::function<void(const std::string &)> retention_power;  ///< Hold the idle sleep assertion of this kind.
    std::function<bool(std::uint32_t)> ready;  ///< Report whether the display can be captured now.
  };

  /**
   * @brief State machine that owns the virtual desktop.
   */
  class controller {
  public:
    /**
     * @brief Construct a controller.
     *
     * @param native Native operations.
     */
    explicit controller(backend native):
        native(std::move(native)) {
    }

    /**
     * @brief Prepare the desktop for a connection attempt.
     *
     * A resume keeps the mode of a retained desktop.
     *
     * @param new_launch True for an app launch, which starts a new desktop; false for a resume.
     * @param requested Display mode requested by the client.
     * @param requested_rules Policy to use for a new desktop.
     * @return Ownership token, or an empty token when the desktop is unavailable.
     */
    token prepare(bool new_launch, mode requested, policy requested_rules);

    /**
     * @brief Replace the desktop's display with one that has another mode, keeping its owners.
     *
     * @param requested New display mode.
     * @return Display ID, which changes when the mode does, or 0 on failure. When the old display was
     *         already gone, the desktop stops admitting clients and its owners are reported as revoked.
     */
    std::uint32_t resize(mode requested);

    /**
     * @brief Report whether an owner may continue.
     *
     * @param owner Ownership token.
     * @return True while the desktop admits this owner.
     */
    bool valid(token owner);

    /**
     * @brief Mark an owner as streaming.
     *
     * @param owner Ownership token.
     * @return False when the desktop cannot be captured or the owner is no longer admitted.
     */
    bool activate(token owner);

    /**
     * @brief Record that the client completed its connection, so a disconnect may retain the desktop.
     *
     * @param owner Ownership token.
     */
    void established(token owner);

    /**
     * @brief Release an owner after its stream has drained.
     *
     * @param owner Ownership token.
     */
    void finish(token owner);

    /**
     * @brief Release an owner that never started streaming.
     *
     * @param owner Ownership token.
     */
    void abort(token owner);

    /**
     * @brief End a desktop generation; streaming owners still drain before the display is released.
     *
     * @param target_epoch Generation to end, or 0 for the current one.
     */
    void revoke(std::uint64_t target_epoch = 0);

    /**
     * @brief Release the desktop if nobody uses it.
     *
     * @return False when an owner exists.
     */
    bool release_inactive();

    /**
     * @brief Compare the desktop with the current topology and repair or release it.
     */
    void reconcile();

    /**
     * @brief Refuse new owners permanently and release the desktop once the last owner drains.
     */
    void close();

    /**
     * @brief Read the current state.
     *
     * @return State snapshot.
     */
    status snapshot();

  private:
    struct owner {
      bool active = false;
      bool established = false;
    };

    bool matches(token t) const;
    topology inspect();
    bool update_role(const topology &t);
    bool may_retain(bool role_confirmed) const;
    void update_retention_power();
    void settle(bool connected);
    void destroy();

    backend native;
    std::mutex mutex;
    std::map<std::uint64_t, owner> owners;
    std::uint64_t epoch = 0;
    std::uint64_t next_attempt = 0;
    bool revoked = true;
    bool closed = false;
    bool paused = false;
    bool retained = false;
    bool disconnected = false;
    bool helper_failed = false;
    std::uint32_t display = 0;
    policy rules;
    presence role = presence::unknown;
    std::uint32_t local_main = 0;
  };

  /**
   * @brief Report whether the configuration selects a managed desktop.
   *
   * Every function below works on the process-wide desktop. Unmanaged sessions get an empty token,
   * which the other functions accept and ignore.
   *
   * @return True for the "adaptive" and "primary" layouts on macOS.
   */
  bool enabled();

  /**
   * @brief Prepare the process-wide desktop; see controller::prepare.
   *
   * @param new_launch True for an app launch, false for a resume.
   * @param width Display width in pixels.
   * @param height Display height in pixels.
   * @param fps Refresh rate in Hz.
   * @return Ownership token, or an empty token on failure.
   */
  token prepare(bool new_launch, int width, int height, int fps);

  /**
   * @brief Resize the process-wide desktop; see controller::resize.
   *
   * @param width Display width in pixels.
   * @param height Display height in pixels.
   * @param fps Refresh rate in Hz.
   * @return Display ID, or 0 on failure.
   */
  std::uint32_t resize(int width, int height, int fps);

  /**
   * @brief Report whether a session may continue; see controller::valid.
   *
   * @param owner Ownership token.
   * @return True for unmanaged sessions and admitted owners, unless the host is shutting down.
   */
  bool valid(token owner);

  /**
   * @brief Mark a session as streaming; see controller::activate.
   *
   * @param owner Ownership token.
   * @return True when the session may start.
   */
  bool activate(token owner);

  /**
   * @brief Record a completed connection; see controller::established.
   *
   * @param owner Ownership token.
   */
  void established(token owner);

  /**
   * @brief Release a session after its stream has drained; see controller::finish.
   *
   * @param owner Ownership token.
   */
  void finish(token owner);

  /**
   * @brief Release a session that never started streaming; see controller::abort.
   *
   * @param owner Ownership token.
   */
  void abort(token owner);

  /**
   * @brief End a desktop generation; see controller::revoke.
   *
   * @param epoch Generation to end, or 0 for the current one.
   */
  void revoke(std::uint64_t epoch = 0);

  /**
   * @brief Release the process-wide desktop if nobody uses it.
   *
   * @return False when a session uses it.
   */
  bool release_inactive();

  /**
   * @brief Read the state of the process-wide desktop.
   *
   * @return State snapshot.
   */
  status snapshot();

  /**
   * @brief Refuse new sessions because the host is shutting down.
   */
  void close();

  /**
   * @brief Stop watching the topology and release the desktop. Call after all sessions have drained.
   */
  void shutdown();

#ifdef __APPLE__
  /**
   * @brief Build the native operations for macOS.
   *
   * @return Backend using CoreGraphics and the virtual display helper.
   */
  backend macos_backend();

  /**
   * @brief Show the state of the desktop and offer to release it when idle.
   */
  void show_status_panel();
#endif
}  // namespace adaptive_display
