/**
 * @file src/platform/macos/virtual_display.mm
 * @brief Definitions for the CGVirtualDisplay helper lifecycle on macOS.
 */

// standard includes
#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <format>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <thread>
#include <utility>

// platform includes
#include <CoreGraphics/CoreGraphics.h>
#include <crt_externs.h>
#include <fcntl.h>
#include <Foundation/Foundation.h>
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

// local includes
#include "src/logging.h"
#include "src/utility.h"
#include "virtual_display.h"
#include "virtual_display_mirror.h"

using namespace std::literals;

namespace platf::virtual_display {
  namespace {
    using clock = std::chrono::steady_clock;

    constexpr std::uint32_t MAX_DISPLAYS = 64;  ///< Display list capacity; a full list may be truncated and is rejected.

    /**
     * @brief Liveness of the helper process.
     */
    enum class child_state_e {
      none,  ///< No helper is owned.
      live,  ///< The helper is running.
      unknown,  ///< The state could not be read; ownership is kept.
    };

    /**
     * @brief State of the owned helper process, protected by `mutex`.
     */
    struct helper_t {
      std::mutex mutex;  ///< Serializes every operation on the helper.
      pid_t pid {};  ///< Helper process ID, or 0.
      std::uint32_t display_id {};  ///< Display owned by the helper, or 0.
      int reply_fd {-1};  ///< Pipe carrying helper replies.
      int command_fd {-1};  ///< Pipe carrying commands; closing it tells the helper to exit.
      int width {};  ///< Requested width in pixels.
      int height {};  ///< Requested height in pixels.
      int fps {};  ///< Requested refresh rate in Hz.

      // Only one command may be in flight. Its framing is kept across bounded retries.
      bool pending_reply {};  ///< Whether a reply line is still expected.
      std::string reply_line;  ///< Partial reply line.
    };

    helper_t helper;  ///< The single virtual display helper owned by this process.

    /**
     * @brief Find the helper executable next to the running executable.
     *
     * @return Absolute helper path, or an empty string.
     */
    std::string helper_path() {
      @autoreleasepool {
        NSString *executable = [[[NSBundle mainBundle] executablePath] stringByResolvingSymlinksInPath];
        NSString *path = [[executable stringByDeletingLastPathComponent] stringByAppendingPathComponent:@"vd_helper"];
        return path ? std::string {[path fileSystemRepresentation]} : std::string {};
      }
    }

    bool valid_layout(std::string_view layout) {
      return layout == "extend"sv || layout == "primary"sv || layout == "mirror"sv || layout == "system"sv;
    }

    void close_fd(int &fd) {
      if (fd >= 0) {
        close(fd);
        fd = -1;
      }
    }

    /**
     * @brief Read one reply line from the helper.
     *
     * A malformed line consumes its reply slot; a timeout does not.
     *
     * @param deadline Time at which to give up.
     * @return Parsed display ID, or no value on timeout, error or a malformed line.
     */
    std::optional<std::uint32_t> read_reply(clock::time_point deadline) {
      constexpr std::size_t max_line = 32;
      while (helper.pending_reply) {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - clock::now()).count();
        if (remaining <= 0) {
          return std::nullopt;
        }

        pollfd fd {helper.reply_fd, POLLIN, 0};
        const int ready = poll(&fd, 1, static_cast<int>(remaining) + 1);
        if (ready < 0 && errno == EINTR) {
          continue;
        }
        if (ready <= 0) {
          return std::nullopt;
        }

        char c;
        const auto bytes_read = read(helper.reply_fd, &c, 1);
        if (bytes_read < 0 && errno == EINTR) {
          continue;
        }
        if (bytes_read != 1) {
          return std::nullopt;
        }

        if (c != '\n') {
          // Keep one excess character so an overlong line is rejected.
          if (helper.reply_line.size() <= max_line) {
            helper.reply_line += c;
          }
          continue;
        }

        const auto line = std::exchange(helper.reply_line, {});
        helper.pending_reply = false;
        std::uint32_t value {};
        const auto *const line_end = line.data() + line.size();
        const auto [end, ec] = std::from_chars(line.data(), line_end, value);
        if (line.size() > max_line || ec != std::errc {} || end != line_end) {
          return std::nullopt;
        }
        return value;
      }
      return std::nullopt;
    }

    bool wait_for_child(pid_t pid, std::chrono::milliseconds timeout) {
      const auto deadline = clock::now() + timeout;
      do {
        const auto result = waitpid(pid, nullptr, WNOHANG);
        if (result == pid || (result < 0 && errno == ECHILD)) {
          return true;
        }
        if (result < 0 && errno != EINTR) {
          return false;
        }
        std::this_thread::sleep_for(10ms);
      } while (clock::now() < deadline);
      return false;
    }

    /**
     * @brief Stop the helper and forget its display.
     *
     * If even SIGKILL cannot be reaped in time, the PID is kept for the next call. This prevents
     * starting another helper while the old one may still own a display.
     *
     * @return True when no helper remains.
     */
    bool stop_locked() {
      helper.pending_reply = false;
      helper.reply_line.clear();
      close_fd(helper.command_fd);
      close_fd(helper.reply_fd);
      helper.display_id = 0;
      if (helper.pid <= 0) {
        return true;
      }

      // Closing the command pipe asks the helper to restore the layout and exit.
      if (!wait_for_child(helper.pid, 2s)) {
        kill(helper.pid, SIGTERM);
        if (!wait_for_child(helper.pid, 1s)) {
          kill(helper.pid, SIGKILL);
          if (!wait_for_child(helper.pid, 1s)) {
            BOOST_LOG(error) << "Virtual display helper did not exit"sv;
            return false;
          }
        }
      }
      helper.pid = 0;
      return true;
    }

    /**
     * @brief Check the helper process.
     *
     * Only a confirmed exit releases ownership. Interrupted waits and visibility changes during
     * display reconfiguration must not turn a resume into a replacement.
     *
     * @return Current helper liveness.
     */
    child_state_e child_state_locked() {
      if (helper.pid <= 0) {
        return child_state_e::none;
      }
      const auto result = waitpid(helper.pid, nullptr, WNOHANG);
      if (result == helper.pid || (result < 0 && errno == ECHILD)) {
        helper.pid = 0;
        stop_locked();
        return child_state_e::none;
      }
      return result == 0 ? child_state_e::live : child_state_e::unknown;
    }

    /**
     * @brief Resolve the capturable display for the owned virtual display.
     *
     * Errors, possibly truncated lists and topology changes between the two enumerations are
     * rejected, because per-display flags can outlive the display they describe.
     *
     * @return Virtual display, its mirror master, or 0 when neither is usable.
     */
    std::uint32_t visible_locked() {
      if (!helper.display_id) {
        return 0;
      }

      std::array<CGDirectDisplayID, MAX_DISPLAYS> online_ids;
      std::array<CGDirectDisplayID, MAX_DISPLAYS> active_ids;
      std::uint32_t online_count = 0;
      std::uint32_t active_count = 0;
      if (CGGetOnlineDisplayList(MAX_DISPLAYS, online_ids.data(), &online_count) != kCGErrorSuccess || online_count >= MAX_DISPLAYS ||
          CGGetActiveDisplayList(MAX_DISPLAYS, active_ids.data(), &active_count) != kCGErrorSuccess || active_count >= MAX_DISPLAYS) {
        return 0;
      }

      const auto listed = [](std::span<const CGDirectDisplayID> ids, CGDirectDisplayID id) {
        return std::ranges::find(ids, id) != ids.end();
      };
      const std::span<const CGDirectDisplayID> online {online_ids.data(), online_count};
      const std::span<const CGDirectDisplayID> active {active_ids.data(), active_count};
      const bool consistent = std::ranges::all_of(active, [&](auto id) {
        return listed(online, id);
      });
      if (!consistent || !listed(online, helper.display_id)) {
        return 0;
      }

      const auto master = CGDisplayMirrorsDisplay(helper.display_id);
      const auto target = master ? master : helper.display_id;
      // Software mirroring may list both members as active, so also require that the target is not
      // itself a slave of another display.
      if (!listed(active, target) || (master && CGDisplayMirrorsDisplay(master))) {
        return 0;
      }
      return target;
    }

    /**
     * @brief Wait until this process sees the new display with the requested backing pixels.
     *
     * The helper's acknowledgement precedes this process's display notifications.
     *
     * @return True when the display can be captured.
     */
    bool wait_for_creation_locked() {
      const auto deadline = clock::now() + 2s;
      std::size_t observed_width = 0;
      std::size_t observed_height = 0;
      do {
        if (child_state_locked() != child_state_e::live) {
          return false;
        }
        const auto target = visible_locked();
        // A mirror master drives its own resolution.
        if (target && target != helper.display_id) {
          return true;
        }
        observed_width = observed_height = 0;
        if (auto mode = target ? CGDisplayCopyDisplayMode(helper.display_id) : nullptr) {
          observed_width = CGDisplayModeGetPixelWidth(mode);
          observed_height = CGDisplayModeGetPixelHeight(mode);
          CGDisplayModeRelease(mode);
        }
        if (observed_width == static_cast<std::size_t>(helper.width) && observed_height == static_cast<std::size_t>(helper.height)) {
          return true;
        }
        if (CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, false) == kCFRunLoopRunFinished) {
          std::this_thread::sleep_for(50ms);
        }
      } while (clock::now() < deadline);

      BOOST_LOG(error) << "Virtual display "sv << helper.display_id << " was not usable in time: expected "sv
                       << helper.width << 'x' << helper.height << ", observed "sv << observed_width << 'x' << observed_height;
      return false;
    }

    bool apply_layout_locked(const std::string &layout, std::uint32_t local_main_id) {
      if (!valid_layout(layout) || !vd_mirror_request_allowed(layout.c_str()) || child_state_locked() != child_state_e::live) {
        return false;
      }

      const auto deadline = clock::now() + 5s;
      if (helper.pending_reply) {
        // Consume the reply of an earlier command that timed out; never use it for this one.
        read_reply(deadline);
        if (child_state_locked() != child_state_e::live || helper.pending_reply) {
          return false;
        }
      }
      if (!visible_locked() || clock::now() >= deadline) {
        return false;
      }

      const auto command = std::format("{} {}\n", layout, local_main_id);
      ssize_t sent;
      do {
        sent = write(helper.command_fd, command.data(), command.size());
      } while (sent < 0 && errno == EINTR && clock::now() < deadline);
      helper.pending_reply = sent > 0;
      const auto reply = sent == static_cast<ssize_t>(command.size()) ? read_reply(deadline) : std::nullopt;
      return child_state_locked() == child_state_e::live && reply == helper.display_id;
    }

    /**
     * @brief Start the helper process with managed pipes.
     *
     * @param path Helper executable.
     * @param layout Initial layout.
     * @return True when the process started.
     */
    bool spawn_locked(const std::string &path, const std::string &layout) {
      // The command pipe is also the parent-lifetime pipe: the helper sees EOF if this process dies.
      std::array<int, 4> fds {-1, -1, -1, -1};
      const auto close_all = util::fail_guard([&fds] {
        std::ranges::for_each(fds, close_fd);
      });
      if (pipe(fds.data()) != 0 || pipe(fds.data() + 2) != 0) {
        return false;
      }
      // Keep the descriptors above stdio, even when stdin was closed.
      for (auto &fd : fds) {
        const int moved = fcntl(fd, F_DUPFD_CLOEXEC, 3);
        close(fd);
        fd = moved;
        if (fd < 0) {
          return false;
        }
      }
      // Commands fit PIPE_BUF, so a nonblocking write enqueues a whole line or fails.
      if (fcntl(fds[1], F_SETNOSIGPIPE, 1) < 0 || fcntl(fds[1], F_SETFL, O_NONBLOCK) < 0) {
        return false;
      }

      std::array<std::string, 6> arguments {path, std::to_string(helper.width), std::to_string(helper.height), std::to_string(helper.fps), layout, "--managed"};
      std::array<char *, 7> argv {};
      std::ranges::transform(arguments, argv.begin(), [](auto &argument) {
        return argument.data();
      });

      posix_spawnattr_t attributes;
      posix_spawn_file_actions_t actions;
      posix_spawnattr_init(&attributes);
      posix_spawn_file_actions_init(&actions);
      // Do not let the helper hold this process's sockets open.
      posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT);
      posix_spawn_file_actions_adddup2(&actions, fds[0], STDIN_FILENO);
      posix_spawn_file_actions_adddup2(&actions, fds[3], STDOUT_FILENO);
      if (fcntl(STDERR_FILENO, F_GETFD) >= 0) {
        posix_spawn_file_actions_addinherit_np(&actions, STDERR_FILENO);
      }
      const int result = posix_spawn(&helper.pid, path.c_str(), &actions, &attributes, argv.data(), *_NSGetEnviron());
      posix_spawn_file_actions_destroy(&actions);
      posix_spawnattr_destroy(&attributes);
      if (result != 0) {
        BOOST_LOG(error) << "Could not start the virtual display helper ["sv << path << "]: error "sv << result;
        helper.pid = 0;
        return false;
      }

      helper.command_fd = std::exchange(fds[1], -1);
      helper.reply_fd = std::exchange(fds[2], -1);
      return true;
    }

    std::uint32_t create_locked(int width, int height, int fps, const std::string &layout) {
      const auto path = helper_path();
      if (path.empty() || access(path.c_str(), X_OK) != 0) {
        BOOST_LOG(error) << "Virtual display helper is missing: ["sv << path << ']';
        return 0;
      }
      if (!stop_locked()) {
        return 0;
      }

      helper.width = width;
      helper.height = height;
      helper.fps = fps;
      if (!spawn_locked(path, layout)) {
        return 0;
      }

      helper.pending_reply = true;
      helper.display_id = read_reply(clock::now() + 10s).value_or(0);
      if (!helper.display_id || !wait_for_creation_locked()) {
        BOOST_LOG(error) << "Virtual display startup failed"sv;
        stop_locked();
        return 0;
      }
      return helper.display_id;
    }
  }  // namespace

  std::uint32_t ensure(int width, int height, int fps, const std::string &layout) {
    if (width <= 0 || height <= 0 || fps <= 0 || !valid_layout(layout) || !vd_mirror_request_allowed(layout.c_str())) {
      return 0;
    }

    std::lock_guard lock {helper.mutex};
    const auto state = child_state_locked();
    if (state == child_state_e::unknown) {
      return 0;
    }
    if (state == child_state_e::live && width == helper.width && height == helper.height && fps == helper.fps) {
      return apply_layout_locked(layout, 0) ? helper.display_id : 0;
    }
    return create_locked(width, height, fps, layout);
  }

  bool apply_layout(const std::string &layout, std::uint32_t local_main_id) {
    std::lock_guard lock {helper.mutex};
    return apply_layout_locked(layout, local_main_id);
  }

  void destroy() {
    std::lock_guard lock {helper.mutex};
    stop_locked();
  }

  std::uint32_t id() {
    std::lock_guard lock {helper.mutex};
    return child_state_locked() != child_state_e::none ? helper.display_id : 0;
  }

  std::uint32_t target_id() {
    std::lock_guard lock {helper.mutex};
    return child_state_locked() == child_state_e::live ? visible_locked() : 0;
  }
}  // namespace platf::virtual_display
