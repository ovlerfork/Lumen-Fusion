/**
 * @file src/platform/macos/adaptive_display.mm
 * @brief Native topology, power and status panel support for the managed virtual desktop.
 */

// standard includes
#include <algorithm>
#include <functional>
#include <limits>
#include <optional>
#include <vector>

// platform includes
#include <AppKit/AppKit.h>
#include <CoreGraphics/CoreGraphics.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/pwr_mgt/IOPMLib.h>

// local includes
#include "src/adaptive_display.h"
#include "src/logging.h"
#include "src/platform/macos/virtual_display.h"

namespace adaptive_display {
  namespace {
    IOPMAssertionID retention_assertion = kIOPMNullAssertionID;
    std::string assertion_kind = "none";

    using display_list_reader = std::function<CGError(std::uint32_t, CGDirectDisplayID *, std::uint32_t *)>;

    std::optional<std::vector<CGDirectDisplayID>> read_display_list(const display_list_reader &read) {
      std::uint32_t expected = 0, fetched = 0, confirmed = 0;
      if (read(0, nullptr, &expected) != kCGErrorSuccess || expected == std::numeric_limits<std::uint32_t>::max()) {
        return std::nullopt;
      }
      // One spare entry exposes growth that a count-sized buffer could truncate.
      std::vector<CGDirectDisplayID> ids(expected + 1);
      if (read(static_cast<std::uint32_t>(ids.size()), ids.data(), &fetched) != kCGErrorSuccess || fetched != expected ||
          read(0, nullptr, &confirmed) != kCGErrorSuccess || confirmed != fetched) {
        return std::nullopt;
      }
      ids.resize(fetched);
      std::sort(ids.begin(), ids.end());
      if ((!ids.empty() && ids.front() == 0) || std::adjacent_find(ids.begin(), ids.end()) != ids.end()) {
        return std::nullopt;
      }
      return ids;
    }

    struct display_lists {
      std::vector<CGDirectDisplayID> online, active;
      bool operator==(const display_lists &) const = default;
    };

    std::optional<display_lists> read_display_lists(const display_list_reader &online_reader, const display_list_reader &active_reader) {
      auto online = read_display_list(online_reader);
      auto active = read_display_list(active_reader);
      if (!online || !active || !std::includes(online->begin(), online->end(), active->begin(), active->end())) {
        return std::nullopt;
      }
      return display_lists {std::move(*online), std::move(*active)};
    }

    topology inspect(std::uint32_t own_display) {
      topology result;
      std::optional<bool> lid_closed;
      auto root = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOPMrootDomain"));
      if (root) {
        auto value = IORegistryEntryCreateCFProperty(root, CFSTR("AppleClamshellState"), kCFAllocatorDefault, 0);
        if (value) {
          if (CFGetTypeID(value) == CFBooleanGetTypeID()) {
            lid_closed = CFBooleanGetValue(static_cast<CFBooleanRef>(value));
          }
          CFRelease(value);
        }
        IOObjectRelease(root);
      }

      const auto lists = read_display_lists(CGGetOnlineDisplayList, CGGetActiveDisplayList);
      if (!lists) {
        return result;
      }
      const auto main = CGMainDisplayID();
      if ((main || !lists->active.empty()) && !std::binary_search(lists->active.begin(), lists->active.end(), main)) {
        return result;
      }
      bool uncertain = false;
      std::uint32_t local_main = 0;
      for (auto id : lists->online) {
        const bool active = std::binary_search(lists->active.begin(), lists->active.end(), id);
        // Scalar properties must agree with the complete lists, including our
        // own display. Contradictions indicate an in-progress reconfiguration.
        if (!CGDisplayIsOnline(id) || static_cast<bool>(CGDisplayIsActive(id)) != active) {
          return result;
        }
        if (id == own_display || !active || CGDisplayIsAsleep(id)) {
          continue;
        }
        if (CGDisplayIsBuiltin(id)) {
          if (!lid_closed) {
            uncertain = true;
            continue;
          }
          if (*lid_closed) {
            continue;
          }
        }
        auto bounds = CGDisplayBounds(id);
        if (bounds.size.width <= 0 || bounds.size.height <= 0) {
          return result;
        }
        if (!local_main || id == main) {
          local_main = id;
        }
      }
      const auto confirmed = read_display_lists(CGGetOnlineDisplayList, CGGetActiveDisplayList);
      if (!confirmed || *confirmed != *lists || main != CGMainDisplayID()) {
        return result;
      }
      result.local_main = local_main;
      result.main_display = main;
      result.local = local_main ? presence::present : uncertain ? presence::unknown : presence::absent;
      return result;
    }

    void retention_power(const std::string &kind) {
      if (kind == assertion_kind) {
        return;
      }
      // Acquire the replacement before releasing the old assertion.
      IOPMAssertionID replacement = kIOPMNullAssertionID;
      if (kind != "none") {
        auto type = kind == "system" ? kIOPMAssertionTypePreventUserIdleSystemSleep : kIOPMAssertionTypePreventUserIdleDisplaySleep;
        auto result = IOPMAssertionCreateWithName(type, kIOPMAssertionLevelOn, CFSTR("Paused virtual desktop"), &replacement);
        if (result != kIOReturnSuccess) {
          BOOST_LOG(warning) << "Could not acquire paused-desktop idle assertion: " << result;
          return;
        }
      }
      if (retention_assertion != kIOPMNullAssertionID) {
        IOPMAssertionRelease(retention_assertion);
      }
      retention_assertion = replacement;
      assertion_kind = replacement == kIOPMNullAssertionID ? "none" : kind;
    }
  }

  backend macos_backend() {
    namespace virtual_display = platf::virtual_display;
    return {
      .inspect = inspect,
      .ensure = [](mode m, const char *layout) {
        return virtual_display::ensure(m.width, m.height, m.fps, layout);
      },
      .layout = [](const char *layout, std::uint32_t local) {
        return virtual_display::apply_layout(layout, local);
      },
      .healthy = [](std::uint32_t id) {
        return id && virtual_display::id() == id;
      },
      .destroy = virtual_display::destroy,
      .retention_power = retention_power,
      .ready = [](std::uint32_t id) {
        // A managed desktop is never mirrored, so the capture target is the display itself.
        const auto bounds = CGDisplayBounds(id);
        return id && virtual_display::target_id() == id && bounds.size.width > 0 && bounds.size.height > 0;
      },
    };
  }

  void show_status_panel() {
    const auto s = snapshot();
    const bool idle = s.display && !s.preparing && !s.active;
    NSString *message = @"No retained virtual desktop.";
    if (idle) {
      message = @"The virtual desktop is kept so that you can resume. It is released when you quit the app.";
    } else if (s.display) {
      message = @"The virtual desktop is in use. You can release it after all clients disconnect.";
    }

    NSAlert *panel = [[[NSAlert alloc] init] autorelease];
    panel.messageText = @"Virtual Desktop";
    panel.informativeText = message;
    [panel addButtonWithTitle:@"Close"];
    if (idle) {
      [panel addButtonWithTitle:@"Release Desktop"];
    }
    if ([panel runModal] == NSAlertSecondButtonReturn && !release_inactive()) {
      NSAlert *busy = [[[NSAlert alloc] init] autorelease];
      busy.messageText = @"The virtual desktop is now in use.";
      [busy runModal];
    }
  }
}  // namespace adaptive_display

#ifdef SUNSHINE_TESTS
  #include "tests/unit/platform/macos/adaptive_display_topology_tests.h"
#endif
