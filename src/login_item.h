/**
 * @file src/login_item.h
 * @brief Declarations for the macOS Launch at Login setting.
 */
#pragma once

// standard includes
#include <iosfwd>
#include <string>
#ifdef SUNSHINE_TESTS
  #include <functional>
  #include <utility>
#endif

namespace login_item {
  /**
   * @brief Registration state reported by macOS.
   */
  enum class status {
    enabled,  ///< The app starts at login.
    requires_approval,  ///< Registered, but the user has to approve it in System Settings.
    not_registered,  ///< The app does not start at login.
    not_found,  ///< macOS has no record of the app.
    unavailable,  ///< The macOS version does not support the setting.
    error,  ///< The state could not be read.
  };

  /**
   * @brief State shown by the settings panel.
   */
  struct view_state {
    status service_status;  ///< Current registration state.
    bool checkbox_checked;  ///< Whether the checkbox is on.
    bool checkbox_enabled;  ///< Whether the user can change the checkbox.
    bool show_approval_button;  ///< Whether to offer opening System Settings.
    bool show_unregister_button;  ///< Whether to offer removing the login item.
    std::string message;  ///< Explanation of the state or of a failed action.
    bool action_failed {false};  ///< Whether the requested action failed.
  };

  /**
   * @brief Applies user actions and reports the resulting state of macOS.
   */
  class settings_controller {
  public:
    settings_controller() = default;

#ifdef SUNSHINE_TESTS
    /**
     * @brief Replacements for the native calls.
     */
    struct test_api {
      std::function<status()> current_status;  ///< Replaces native_status.
      std::function<bool(std::string &)> register_service;  ///< Replaces native_register.
      std::function<bool(std::string &)> unregister_service;  ///< Replaces native_unregister.
      std::function<void()> open_system_settings_login_items;  ///< Replaces native_open_login_items.
    };

    /**
     * @brief Construct a controller that uses replaced native calls.
     *
     * @param api Replacements for the native calls.
     */
    explicit settings_controller(test_api api):
        test_api_ {std::move(api)} {
    }
#endif

    /**
     * @brief Read the current state.
     *
     * @param installed_in_applications Whether the app is in an Applications folder.
     * @return State to show.
     */
    [[nodiscard]] view_state refresh(bool installed_in_applications) const;

    /**
     * @brief Register or remove the login item.
     *
     * @param enabled Whether the app should start at login.
     * @param installed_in_applications Whether the app is in an Applications folder, which registration requires.
     * @return State after the action.
     */
    [[nodiscard]] view_state set_enabled(bool enabled, bool installed_in_applications);

    /**
     * @brief Open the Login Items page of System Settings.
     *
     * @param installed_in_applications Whether the app is in an Applications folder.
     * @return State to show.
     */
    [[nodiscard]] view_state open_approval(bool installed_in_applications);

  private:
    [[nodiscard]] view_state state_for(status service_status, bool installed_in_applications, std::string message = {}, bool action_failed = false) const;
    [[nodiscard]] status current_status() const;
    bool register_service(std::string &error);
    bool unregister_service(std::string &error);
    void open_system_settings_login_items();

#ifdef SUNSHINE_TESTS
    test_api test_api_ {};
#endif
  };

  /**
   * @brief Describe a state for the user.
   *
   * @param service_status State to describe.
   * @return English description.
   */
  [[nodiscard]] const char *status_description(status service_status);

  /**
   * @brief Name a state for scripts.
   *
   * @param service_status State to name.
   * @return SMAppService status name.
   */
  [[nodiscard]] const char *status_token(status service_status);

  /**
   * @brief Run the `--login-item status|enable|disable` command.
   *
   * @param name Program name for the usage message.
   * @param argc Number of command arguments.
   * @param argv Command arguments.
   * @return 0 on success, 1 when the action failed, or 2 for wrong usage.
   */
  int command(const char *name, int argc, char *argv[]);

#ifdef SUNSHINE_TESTS
  /**
   * @brief Run the command with a replaced controller and output streams.
   *
   * @param name Program name for the usage message.
   * @param argc Number of command arguments.
   * @param argv Command arguments.
   * @param settings Controller to use.
   * @param installed_in_applications Whether the app is in an Applications folder.
   * @param output Receives the resulting state.
   * @param errors Receives error messages.
   * @return Exit code of the command.
   */
  int command(const char *name, int argc, char *argv[], settings_controller &settings, bool installed_in_applications, std::ostream &output, std::ostream &errors);
#endif

#ifdef __APPLE__
  /**
   * @brief Show the Launch at Login panel.
   */
  void show_settings_panel();
#endif

  /**
   * @brief Read the registration state from macOS.
   *
   * @return Current state.
   */
  [[nodiscard]] status native_status();

  /**
   * @brief Register the running app as a login item.
   *
   * @param error Receives the reason of a failure.
   * @return True on success.
   */
  bool native_register(std::string &error);

  /**
   * @brief Remove the running app from the login items.
   *
   * @param error Receives the reason of a failure.
   * @return True on success.
   */
  bool native_unregister(std::string &error);

  /**
   * @brief Open the Login Items page of System Settings.
   */
  void native_open_login_items();

  /**
   * @brief Report whether the running app is in an Applications folder.
   *
   * @return True when the bundle path will survive ejecting a disk image or an app translocation.
   */
  [[nodiscard]] bool native_is_durable_app_install();

  /**
   * @brief Report whether an app bundle is in the system's or the user's Applications folder.
   *
   * @param bundle_path Path of the app bundle.
   * @param home_path Home directory of the user.
   * @return True when the resolved bundle path is below one of the folders.
   */
  [[nodiscard]] bool durable_app_path(const std::string &bundle_path, const std::string &home_path);
}  // namespace login_item
