/**
 * @file src/clipboard/file_transfer.cpp
 * @brief Definitions for file transfers started from the clipboard.
 */
// standard includes
#include <algorithm>
#include <functional>
#include <limits>
#include <system_error>
#include <utility>

// platform includes
#ifndef _WIN32
  #include <cerrno>
  #include <fcntl.h>
  #include <sys/stat.h>
  #include <sys/time.h>
  #include <unistd.h>
#endif

// local includes
#include "file_transfer.h"

namespace fs = std::filesystem;

namespace clipboard {
  namespace {
    constexpr std::chrono::seconds TICKET_LIFETIME {30};  ///< Time allowed for a chunk regardless of its size.
    constexpr std::uint32_t MINIMUM_RATE = 64 * 1024;  ///< Slowest accepted upload in bytes per second.
    constexpr std::uint64_t DISK_RESERVE = 512ULL * 1024 * 1024;  ///< Free disk space that transfers never use.

#ifndef _WIN32
    file_identity_t make_identity(const struct stat &info) {
  #ifdef __APPLE__
      const auto &mtime = info.st_mtimespec;
  #else
      const auto &mtime = info.st_mtim;
  #endif
      return {
        static_cast<std::uint64_t>(info.st_dev),
        static_cast<std::uint64_t>(info.st_ino),
        static_cast<std::uint64_t>(info.st_size),
        static_cast<std::int64_t>(mtime.tv_sec),
        static_cast<std::int64_t>(mtime.tv_nsec),
      };
    }

    /**
     * @brief Open a regular file for reading without following a symbolic link.
     *
     * @param path File to open.
     * @param identity Receives the identity of the open file.
     * @return Open file, or an empty handle.
     */
    file_handle_t open_source(const fs::path &path, file_identity_t &identity) {
      // A blocking open would hang on a FIFO that replaced the file
      file_handle_t file {::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)};
      struct stat info {};
      if (!file || fstat(file.get(), &info) != 0 || !S_ISREG(info.st_mode)) {
        return {};
      }
  #ifdef SF_DATALESS
      // Reading a file that exists only in cloud storage would block until it is downloaded
      if (info.st_flags & SF_DATALESS) {
        return {};
      }
  #endif
      identity = make_identity(info);
      return file;
    }

    bool create_file(const fs::path &path) {
      return static_cast<bool>(file_handle_t {::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, S_IRUSR | S_IWUSR)});
    }

    bool create_private_directory(const fs::path &path) {
      return ::mkdir(path.c_str(), S_IRWXU) == 0;
    }

    /**
     * @brief Create the root folder or check that an existing one is private.
     *
     * @param path Root folder.
     * @return True when the folder belongs to the user and nobody else can access it.
     */
    bool prepare_root(const fs::path &path) {
      std::error_code ec;
      fs::create_directories(path.parent_path(), ec);
      struct stat info {};
      if (!create_private_directory(path) && errno != EEXIST) {
        return false;
      }
      return lstat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode) && info.st_uid == geteuid() && chmod(path.c_str(), S_IRWXU) == 0;
    }

    bool write_chunk(const fs::path &path, std::uint64_t offset, std::string_view data) {
      const file_handle_t file {::open(path.c_str(), O_WRONLY | O_NOFOLLOW | O_CLOEXEC)};
      if (!file) {
        return false;
      }
      while (!data.empty()) {
        const auto written = pwrite(file.get(), data.data(), data.size(), static_cast<off_t>(offset));
        if (written < 0 && errno == EINTR) {
          continue;
        }
        if (written <= 0) {
          return false;
        }
        offset += static_cast<std::uint64_t>(written);
        data.remove_prefix(static_cast<std::size_t>(written));
      }
      return true;
    }

    void set_modification_time(const fs::path &path, std::int64_t seconds) {
      const timeval times[2] {{static_cast<time_t>(seconds), 0}, {static_cast<time_t>(seconds), 0}};
      lutimes(path.c_str(), times);
    }
#else
    // No clipboard backend exists on Windows, so transfers are never started there
    file_handle_t open_source(const fs::path &, file_identity_t &) {
      return {};
    }

    bool create_file(const fs::path &) {
      return false;
    }

    bool create_private_directory(const fs::path &) {
      return false;
    }

    bool prepare_root(const fs::path &) {
      return false;
    }

    bool write_chunk(const fs::path &, std::uint64_t, std::string_view) {
      return false;
    }

    void set_modification_time(const fs::path &, std::int64_t) {
    }
#endif

    std::string to_utf8(const fs::path &path) {
      const auto text = path.u8string();
      return {text.begin(), text.end()};
    }

    fs::path from_utf8(std::string_view text) {
      return fs::path {std::u8string {text.begin(), text.end()}};
    }
  }  // namespace

  file_handle_t::file_handle_t(int descriptor):
      descriptor(descriptor) {
  }

  file_handle_t::file_handle_t(file_handle_t &&other) noexcept:
      descriptor(std::exchange(other.descriptor, -1)) {
  }

  file_handle_t &file_handle_t::operator=(file_handle_t &&other) noexcept {
    std::swap(descriptor, other.descriptor);
    return *this;
  }

  file_handle_t::~file_handle_t() {
#ifndef _WIN32
    if (descriptor >= 0) {
      ::close(descriptor);
    }
#endif
  }

  file_handle_t::operator bool() const {
    return descriptor >= 0;
  }

  int file_handle_t::get() const {
    return descriptor;
  }

  bool file_handle_t::read_exact([[maybe_unused]] char *buffer, std::size_t size) const {
#ifndef _WIN32
    while (size > 0) {
      const auto count = ::read(descriptor, buffer, size);
      if (count < 0 && errno == EINTR) {
        continue;
      }
      if (count <= 0) {
        return false;
      }
      buffer += count;
      size -= static_cast<std::size_t>(count);
    }
#endif
    return size == 0;
  }

  outgoing_files_t::outgoing_files_t(fold_fn fold, fold_fn normalize):
      fold(std::move(fold)),
      normalize(std::move(normalize)) {
  }

  std::optional<file_offer_t> outgoing_files_t::add(const std::vector<fs::path> &paths, file_clock_t::time_point now) {
    file_offer_t offer {random_hex(32), {}, 0, OFFER_LIFETIME};
    std::vector<source_t> sources;
    unique_paths_t unique {fold};

    /**
     * @brief Item waiting to be listed.
     */
    struct item_t {
      fs::path path;  ///< Location on the host.
      std::string parent;  ///< Offered path of the parent folder.
    };

    std::vector<item_t> pending;
    for (const auto &path : paths) {
      // A folder URL may end with a slash, which would hide its name
      pending.push_back({path.has_filename() ? path : path.parent_path(), {}});
    }
    std::ranges::reverse(pending);

    while (!pending.empty()) {
      const auto item = std::move(pending.back());
      pending.pop_back();

      std::error_code ec;
      const auto status = fs::symlink_status(item.path, ec);
      const auto directory = fs::is_directory(status);
      if (ec || (!directory && !fs::is_regular_file(status))) {
        continue;
      }

      source_t source {{}, {}};
      std::vector<fs::path> children;
      if (directory) {
        fs::directory_iterator it {item.path, ec};
        while (!ec && it != fs::directory_iterator {}) {
          children.push_back(it->path());
          if (children.size() + pending.size() + offer.files.size() > MAX_FILE_ENTRIES) {
            return std::nullopt;
          }
          it.increment(ec);
        }
        if (ec) {
          continue;
        }
      } else {
        // Opening the file now surfaces privacy prompts and refusals before anything is offered
        if (!open_source(item.path, source.identity)) {
          continue;
        }
        source.path = item.path;
      }

      auto path = unique.add(item.parent, normalize(to_utf8(item.path.filename())));
      if (utf16_length(path) > MAX_PATH_UNITS) {
        continue;
      }
      if (offer.files.size() >= MAX_FILE_ENTRIES || source.identity.size > MAX_JSON_INTEGER - offer.total_size) {
        return std::nullopt;
      }

      std::ranges::sort(children, std::greater {});
      for (auto &child : children) {
        pending.push_back({std::move(child), path});
      }
      offer.total_size += source.identity.size;
      offer.files.push_back({std::move(path), source.identity.size, directory, source.identity.mtime});
      sources.push_back(std::move(source));
    }

    if (offer.files.empty()) {
      return std::nullopt;
    }

    std::lock_guard lock {mutex};
    while (offers.size() >= MAX_OFFERS) {
      offers.pop_front();
    }
    offers.push_back({offer.id, now + std::chrono::seconds {OFFER_LIFETIME}, std::move(sources)});
    return offer;
  }

  opened_file_t outgoing_files_t::open(std::string_view id, std::size_t index, file_clock_t::time_point now) {
    source_t source;
    {
      std::lock_guard lock {mutex};
      const auto it = std::ranges::find(offers, id, &offer_t::id);
      if (it == offers.end() || index >= it->sources.size() || it->sources[index].path.empty()) {
        return {404, {}, 0};
      }
      if (it->expires <= now) {
        return {410, {}, 0};
      }
      source = it->sources[index];
    }

    file_identity_t identity {};
    auto file = open_source(source.path, identity);
    if (!file || identity != source.identity) {
      return {409, {}, 0};
    }
    return {200, std::move(file), identity.size};
  }

  void outgoing_files_t::clear() {
    std::lock_guard lock {mutex};
    offers.clear();
  }

  incoming_files_t::incoming_files_t(fs::path root, incoming_limits_t limits, fold_fn fold):
      root(std::move(root)),
      limits(limits),
      fold(std::move(fold)) {
  }

  incoming_files_t::~incoming_files_t() {
    while (!transfers.empty()) {
      abandon_locked(transfers.begin());
    }
  }

  incoming_step_t incoming_files_t::start(std::uint64_t channel, const std::string &client, file_offer_t offer, file_clock_t::time_point now) {
    std::lock_guard lock {mutex};
    if (const auto it = transfers.find(channel); it != transfers.end()) {
      abandon_locked(it);
    }

    incoming_step_t step;
    step.channel = channel;
    if (offer.total_size > limits.max_total_size || offer.files.size() > limits.max_entries) {
      step.failed = true;
      return step;
    }

    const auto it = transfers.try_emplace(channel).first;
    it->second.client = client;
    it->second.offer = std::move(offer);
    if (!prepare_locked(it->second)) {
      abandon_locked(it);
      step.failed = true;
      return step;
    }
    prune_locked();
    advance_locked(it, step, now);
    return step;
  }

  incoming_step_t incoming_files_t::receive(std::string_view client, std::string_view ticket, std::string_view error, std::string_view data, file_clock_t::time_point now) {
    std::lock_guard lock {mutex};
    incoming_step_t step;
    const auto it = std::ranges::find_if(transfers, [&](const auto &item) {
      return item.second.client == client && item.second.tickets.contains(ticket);
    });
    if (it == transfers.end()) {
      step.status = 404;
      return step;
    }

    step.channel = it->first;
    auto &transfer = it->second;
    const auto request = transfer.tickets.find(ticket)->second;
    transfer.tickets.erase(transfer.tickets.find(ticket));

    if (request.deadline <= now) {
      step.status = 410;
    } else if (data.size() > request.length) {
      step.status = 413;
    } else {
      const auto size = transfer.offer.files[request.index].size;
      const auto expected = std::min<std::uint64_t>(request.length, size - request.offset);
      if (!error.empty() || data.size() != expected) {
        // The file is gone or changed. The client already knows, so the upload itself succeeded.
        step.failed = true;
      } else if (!write_chunk(transfer.paths[request.index], request.offset, data)) {
        step.status = 500;
      }
    }

    if (step.failed || step.status != 204) {
      step.failed = true;
      abandon_locked(it);
      return step;
    }
    advance_locked(it, step, now);
    return step;
  }

  void incoming_files_t::cancel(std::uint64_t channel) {
    std::lock_guard lock {mutex};
    if (const auto it = transfers.find(channel); it != transfers.end()) {
      abandon_locked(it);
    }
  }

  void incoming_files_t::expire(file_clock_t::time_point now) {
    std::lock_guard lock {mutex};
    for (auto it = transfers.begin(); it != transfers.end();) {
      const auto current = it++;
      if (std::ranges::any_of(current->second.tickets, [now](const auto &item) {
            return item.second.deadline <= now;
          })) {
        abandon_locked(current);
      }
    }
  }

  void incoming_files_t::prune() {
    std::lock_guard lock {mutex};
    prune_locked();
  }

  bool incoming_files_t::prepare_locked(transfer_t &transfer) {
    if (!prepare_root(root)) {
      return false;
    }

    std::error_code ec;
    const auto space = fs::space(root, ec);
    if (ec || space.available < DISK_RESERVE || space.available - DISK_RESERVE < transfer.offer.total_size) {
      return false;
    }

    const auto directory = root / random_hex(16);
    if (!create_private_directory(directory)) {
      return false;
    }
    transfer.directory = directory;

    unique_paths_t unique {fold};
    std::map<std::string, std::string, std::less<>> folders;  // offered folder key to local relative path
    for (const auto &entry : transfer.offer.files) {
      const auto slash = entry.path.rfind('/');
      const auto parent = slash == std::string::npos ? std::string {} : folders.at(fold(std::string_view {entry.path}.substr(0, slash)));
      const auto local = unique.add(parent, std::string_view {entry.path}.substr(slash == std::string::npos ? 0 : slash + 1));
      auto path = directory / from_utf8(local);
      if (entry.directory ? !create_private_directory(path) : !create_file(path)) {
        return false;
      }
      if (entry.directory) {
        folders.emplace(fold(entry.path), local);
      }
      transfer.paths.push_back(std::move(path));
    }

    // The client reports success only after a request, even when every offered file is empty
    transfer.acknowledge_empty = transfer.offer.total_size == 0;
    return true;
  }

  void incoming_files_t::advance_locked(transfers_t::iterator it, incoming_step_t &step, file_clock_t::time_point now) {
    auto &transfer = it->second;
    const auto &files = transfer.offer.files;
    while (transfer.tickets.size() < MAX_OUTSTANDING && transfer.next_index < files.size()) {
      const auto &entry = files[transfer.next_index];
      const auto remaining = entry.size - transfer.next_offset;
      const auto empty_request = transfer.acknowledge_empty && !entry.directory;
      if (remaining == 0 && !empty_request) {
        ++transfer.next_index;
        transfer.next_offset = 0;
        continue;
      }

      const auto length = empty_request ? 1U : static_cast<std::uint32_t>(std::min<std::uint64_t>(remaining, MAX_PULL_LENGTH));
      transfer.acknowledge_empty = false;
      const auto index = static_cast<std::uint32_t>(transfer.next_index);
      file_pull_t pull {random_hex(16), transfer.offer.id, index, transfer.next_offset, length};
      transfer.tickets.emplace(pull.ticket, ticket_t {index, pull.offset, length, now + TICKET_LIFETIME + std::chrono::seconds {length / MINIMUM_RATE}});
      if (!empty_request) {
        transfer.next_offset += length;
      }
      step.pulls.push_back(std::move(pull));
    }

    if (!transfer.tickets.empty()) {
      return;
    }

    for (std::size_t i = 0; i < files.size(); ++i) {
      if (!files[i].directory && files[i].mtime > 0 && files[i].mtime <= std::numeric_limits<std::uint32_t>::max()) {
        set_modification_time(transfer.paths[i], files[i].mtime);
      }
      if (!files[i].path.contains('/')) {
        step.top_level.push_back(transfer.paths[i]);
      }
    }
    step.completed = std::move(transfer.paths);
    transfers.erase(it);
    prune_locked();
  }

  void incoming_files_t::abandon_locked(transfers_t::iterator it) {
    if (!it->second.directory.empty()) {
      std::error_code ec;
      fs::remove_all(it->second.directory, ec);
    }
    transfers.erase(it);
  }

  void incoming_files_t::prune_locked() {
    std::error_code ec;
    if (!fs::is_directory(fs::symlink_status(root, ec))) {
      return;
    }

    std::vector<std::pair<fs::file_time_type, fs::path>> finished;
    for (fs::directory_iterator it {root, ec}; !ec && it != fs::directory_iterator {}; it.increment(ec)) {
      const auto &path = it->path();
      const auto active = std::ranges::any_of(transfers, [&path](const auto &item) {
        return item.second.directory == path;
      });
      std::error_code entry_error;
      if (active || !is_lower_hex(to_utf8(path.filename()), 32) || !fs::is_directory(it->symlink_status(entry_error))) {
        continue;
      }
      finished.emplace_back(fs::last_write_time(path, entry_error), path);
    }

    std::ranges::sort(finished, std::greater {});
    const auto oldest = fs::file_time_type::clock::now() - MAX_AGE;
    for (std::size_t i = 0; i < finished.size(); ++i) {
      if (i >= MAX_KEPT_TRANSFERS || finished[i].first < oldest) {
        std::error_code remove_error;
        fs::remove_all(finished[i].second, remove_error);
      }
    }
  }
}  // namespace clipboard
