/**
 * @file src/display_selection.cpp
 * @brief Definitions for the display a client selects when it launches or resumes a stream.
 */
// standard includes
#include <algorithm>
#include <charconv>
#include <mutex>
#include <utility>

// local includes
#include "adaptive_display.h"
#include "config.h"
#include "display_device.h"
#include "display_selection.h"
#include "logging.h"
#include "rtsp.h"

#ifdef __APPLE__
  #include "platform/macos/display_layout.h"
  #include "platform/macos/virtual_display.h"
#endif

using namespace std::literals;

namespace display_selection {
  namespace {
    constexpr std::size_t MAX_DISPLAY_NAME_SIZE = 256;  ///< Longest display name accepted from a client.
    constexpr int MAX_VIRTUAL_DISPLAY_SIZE = 8192;  ///< Largest width or height of a virtual display.
    constexpr int MAX_VIRTUAL_DISPLAY_FPS = 240;  ///< Highest refresh rate of a virtual display.

    /**
     * @brief Implementations bound to this host.
     */
    struct bindings_t {
      std::mutex mutex;  ///< Guards the pointers.
      std::shared_ptr<virtual_display_provider_t> virtual_display;  ///< Creates virtual displays; null when unsupported.
      std::shared_ptr<physical_layout_t> physical_layout;  ///< Rearranges physical displays; null for the platform's.
    };

    /**
     * @brief Changes made for the current stream.
     */
    struct state_t {
      std::mutex mutex;  ///< Serializes changes; held while displays are reconfigured.
      std::uint32_t pending_launch = 0;  ///< Launch session that waits for its stream, or 0.
      std::shared_ptr<virtual_display_provider_t> virtual_display;  ///< Provider with an acquired display.
      std::shared_ptr<physical_layout_t> physical_layout;  ///< Layout with a change to undo.
    };

    /**
     * @brief Access the bound implementations.
     *
     * @return Process-wide bindings.
     */
    bindings_t &bindings() {
      static bindings_t instance;
      return instance;
    }

    /**
     * @brief Access the changes made for the current stream.
     *
     * @return Process-wide state.
     */
    state_t &state() {
      static state_t instance;
      return instance;
    }

    /**
     * @brief Get the bound virtual display provider.
     *
     * @return Provider, or null when none is bound.
     */
    std::shared_ptr<virtual_display_provider_t> virtual_display_provider() {
      std::lock_guard lock {bindings().mutex};
      return bindings().virtual_display;
    }

    /**
     * @brief Get the implementation that rearranges physical displays.
     *
     * @return Implementation, or null when the platform has none.
     */
    std::shared_ptr<physical_layout_t> physical_layout() {
      std::lock_guard lock {bindings().mutex};
#ifdef __APPLE__
      if (!bindings().physical_layout) {
        bindings().physical_layout = platf::make_physical_layout();
      }
#endif
      return bindings().physical_layout;
    }

#ifdef __APPLE__
    /**
     * @brief Virtual display created by the host's helper process.
     */
    class host_virtual_display_t: public virtual_display_provider_t {
    public:
      std::uint32_t acquire(const virtual_display_request_t &request) override {
        // The launch already prepared a managed desktop with the size of the client.
        if (!adaptive_display::enabled()) {
          const auto layout = request.layout == layout_e::primary ? "primary"s : request.layout == layout_e::extend ? "extend"s : std::string {};
          if (!display_device::ensure_virtual_display(request.width, request.height, request.fps, request.launch_id, layout)) {
            return 0;
          }
        }
        // A mirrored display is captured through its mirror master.
        return platf::virtual_display::target_id();
      }

      void release() override {
        display_device::release_virtual_display();
      }

      std::uint32_t current_id() const override {
        return platf::virtual_display::id();
      }
    };
#endif

    /**
     * @brief Undo the changes in @p current.
     *
     * @param current State whose lock the caller holds.
     * @param keep_virtual_display Whether the next stream reuses the virtual display.
     */
    void undo(state_t &current, bool keep_virtual_display) {
      current.pending_launch = 0;
      if (const auto layout = std::exchange(current.physical_layout, nullptr)) {
        layout->restore();
      }
      if (!keep_virtual_display) {
        if (const auto provider = std::exchange(current.virtual_display, nullptr)) {
          provider->release();
        }
      }
    }

    /**
     * @brief Create the virtual display for a launch session.
     *
     * @param current State whose lock the caller holds.
     * @param session Launch session that receives the capture target.
     * @param layout Arrangement of the display.
     * @return False when the session has to use the configured output.
     */
    bool acquire_virtual_display(state_t &current, rtsp_stream::launch_session_t &session, layout_e layout) {
      const auto provider = virtual_display_provider();
      if (!provider) {
        BOOST_LOG(warning) << "The client asked for a virtual display, which this host doesn't support; using the configured display"sv;
        return false;
      }
      if (session.width <= 0 || session.height <= 0 || session.fps <= 0 || session.width > MAX_VIRTUAL_DISPLAY_SIZE || session.height > MAX_VIRTUAL_DISPLAY_SIZE || session.fps > MAX_VIRTUAL_DISPLAY_FPS) {
        BOOST_LOG(warning) << "Can't create a virtual display of "sv << session.width << 'x' << session.height << '@' << session.fps << "; using the configured display"sv;
        return false;
      }

      const auto id = provider->acquire({session.width, session.height, session.fps, layout, session.id});
      if (!id) {
        BOOST_LOG(warning) << "Couldn't create a virtual display; using the configured display"sv;
        return false;
      }

      current.virtual_display = provider;
      session.output_name = std::to_string(id);
      session.virtual_display = true;
      BOOST_LOG(info) << "This session streams virtual display "sv << id;
      return true;
    }

    /**
     * @brief Apply the display request of a launch session.
     *
     * @param session Launch session whose request is applied.
     * @param devices Displays to resolve the request against.
     */
    void apply_request(rtsp_stream::launch_session_t &session, const display_device::EnumeratedDeviceList &devices) {
      const auto plan = make_plan(session.display_request, devices);

      auto &current = state();
      std::lock_guard lock {current.mutex};
      undo(current, plan.target == target_e::virtual_display);
      session.output_name.clear();
      session.virtual_display = false;

      if (plan.target == target_e::virtual_display) {
        if (!acquire_virtual_display(current, session, plan.layout)) {
          // Nothing uses a display that was kept for reuse.
          undo(current, false);
        }
      } else if (plan.target == target_e::physical) {
        session.output_name = plan.output_name;
        if (!plan.output_name.empty()) {
          BOOST_LOG(info) << "This session streams the display that the client selected: "sv << plan.output_name;
        }
        if (plan.layout == layout_e::primary && !plan.display_name.empty()) {
          if (const auto layout = physical_layout(); layout && layout->make_primary(plan.display_name)) {
            current.physical_layout = layout;
          }
        }
      }

      if (current.virtual_display || current.physical_layout) {
        current.pending_launch = session.id;
      }
    }
  }  // namespace

  void set_virtual_display_provider(std::shared_ptr<virtual_display_provider_t> provider) {
    std::lock_guard lock {bindings().mutex};
    bindings().virtual_display = std::move(provider);
  }

  std::shared_ptr<virtual_display_provider_t> make_host_virtual_display_provider() {
#ifdef __APPLE__
    return std::make_shared<host_virtual_display_t>();
#else
    return nullptr;
#endif
  }

  bool uses_managed_desktop(const request_t &request) {
    if (!adaptive_display::enabled()) {
      return false;
    }
    if (request.use_virtual_display.value_or(true)) {
      return true;
    }
    if (!adaptive_display::release_inactive()) {
      BOOST_LOG(info) << "Another session uses the managed desktop, so it stays in place"sv;
    }
    return false;
  }

  request_t parse_request(std::string_view screen_mode, std::string_view use_virtual_display, std::string_view display_name) {
    request_t request;

    int mode = 0;
    const auto *end = screen_mode.data() + screen_mode.size();
    if (const auto [parsed_end, error] = std::from_chars(screen_mode.data(), end, mode); error == std::errc {} && parsed_end == end && mode >= std::to_underlying(screen_mode_e::host_default) && mode <= std::to_underlying(screen_mode_e::extend)) {
      request.screen_mode = static_cast<screen_mode_e>(mode);
    }

    if (use_virtual_display == "1"sv) {
      request.use_virtual_display = true;
    } else if (use_virtual_display == "0"sv) {
      request.use_virtual_display = false;
    }

    // The name ends up in the log, so control characters are refused.
    if (display_name.size() <= MAX_DISPLAY_NAME_SIZE && std::ranges::none_of(display_name, [](const char c) {
          return static_cast<unsigned char>(c) < 0x20 || c == 0x7f;
        })) {
      request.display_name = display_name;
    }
    return request;
  }

  layout_e layout_for(screen_mode_e mode) {
    switch (mode) {
      case screen_mode_e::primary:
      case screen_mode_e::only:
        return layout_e::primary;
      case screen_mode_e::extend:
        return layout_e::extend;
      default:
        return layout_e::host_default;
    }
  }

  plan_t make_plan(const request_t &request, const display_device::EnumeratedDeviceList &devices) {
    plan_t plan;
    if (request.use_virtual_display.value_or(false)) {
      plan.target = target_e::virtual_display;
      plan.layout = layout_for(request.screen_mode);
      return plan;
    }
    if (!request.use_virtual_display && request.display_name.empty()) {
      // VoidLink's automatic setting: the arrangement has no target to apply to.
      return plan;
    }

    // Without a name, or with an unknown one, the arrangement applies to the configured output.
    auto name = request.display_name;
    const auto find = [&devices](const std::string &wanted) {
      // Display names can be reused by another monitor after a restart, so prefer device IDs.
      auto device = std::ranges::find(devices, wanted, &display_device::EnumeratedDevice::m_device_id);
      if (device == devices.end()) {
        device = std::ranges::find(devices, wanted, &display_device::EnumeratedDevice::m_display_name);
      }
      return device;
    };
    auto device = name.empty() ? devices.end() : find(name);
    if (!name.empty() && (device == devices.end() || device->m_display_name.empty())) {
      BOOST_LOG(warning) << "The client selected an unknown display ["sv << name << "]; using the configured display"sv;
      return plan;
    }

    plan.target = target_e::physical;
    plan.layout = layout_for(request.screen_mode);
    if (name.empty()) {
      device = config::video.output_name.empty() ? devices.end() : find(config::video.output_name);
    } else {
      plan.output_name = device->m_device_id.empty() ? device->m_display_name : device->m_device_id;
    }
    if (device != devices.end()) {
      plan.display_name = device->m_display_name;
    }
    return plan;
  }

  nlohmann::json describe_displays(const display_device::EnumeratedDeviceList &devices, std::uint32_t virtual_display_id) {
    const auto virtual_name = virtual_display_id ? std::to_string(virtual_display_id) : std::string {};
    auto displays = nlohmann::json::array();
    for (const auto &device : devices) {
      // Displays without a name are off and can't be captured.
      if (device.m_display_name.empty()) {
        continue;
      }
      displays.push_back({
        {"display_name", device.m_display_name},
        {"friendly_name", device.m_friendly_name.empty() ? device.m_display_name : device.m_friendly_name},
        {"device_id", device.m_device_id},
        {"is_primary", device.m_info && device.m_info->m_primary},
        {"is_virtual", device.m_display_name == virtual_name},
      });
    }

    if (displays.empty()) {
      return {{"status_code", 503}, {"status_message", "No displays are available"}};
    }
    const auto count = displays.size();
    return {{"status_code", 200}, {"status_message", "OK"}, {"count", count}, {"displays", std::move(displays)}};
  }

  nlohmann::json describe_displays() {
    const auto provider = virtual_display_provider();
    return describe_displays(display_device::enumerate_devices(), provider ? provider->current_id() : 0);
  }

  void prepare(rtsp_stream::launch_session_t &session) {
    apply_request(session, display_device::enumerate_devices());
  }

  void claim(std::uint32_t launch_id) {
    std::lock_guard lock {state().mutex};
    if (state().pending_launch == launch_id) {
      state().pending_launch = 0;
    }
  }

  void abandon(std::uint32_t launch_id) {
    auto &current = state();
    std::lock_guard lock {current.mutex};
    if (launch_id && current.pending_launch == launch_id) {
      undo(current, false);
    }
  }

  void release() {
    auto &current = state();
    std::lock_guard lock {current.mutex};
    undo(current, false);
  }

#ifdef SUNSHINE_TESTS
  void test_set_physical_layout(std::shared_ptr<physical_layout_t> layout) {
    std::lock_guard lock {bindings().mutex};
    bindings().physical_layout = std::move(layout);
  }

  void test_prepare(rtsp_stream::launch_session_t &session, const display_device::EnumeratedDeviceList &devices) {
    apply_request(session, devices);
  }
#endif
}  // namespace display_selection
