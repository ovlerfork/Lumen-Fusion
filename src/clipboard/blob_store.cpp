/**
 * @file src/clipboard/blob_store.cpp
 * @brief Definitions for the short-lived store behind the clipboard blob endpoints.
 */
// standard includes
#include <algorithm>
#include <utility>

// local includes
#include "blob_store.h"
#include "protocol.h"

namespace clipboard {
  blob_store_t::blob_store_t(std::size_t capacity):
      capacity(capacity) {
  }

  std::string blob_store_t::put(blob_t blob, clock_t::time_point now) {
    const auto size = blob.data.size();
    if (size == 0 || size > MAX_BLOB_SIZE || size > capacity) {
      return {};
    }

    auto id = random_hex(16);
    std::lock_guard lock {mutex};
    expire_locked(now);
    while (used > capacity - size) {
      pop_front_locked();
    }
    entries.push_back({id, now + LIFETIME, std::make_shared<const blob_t>(std::move(blob))});
    used += size;
    return id;
  }

  std::shared_ptr<const blob_t> blob_store_t::get(std::string_view id, clock_t::time_point now) {
    std::lock_guard lock {mutex};
    expire_locked(now);
    const auto it = std::ranges::find(entries, id, &entry_t::id);
    return it == entries.end() ? nullptr : it->blob;
  }

  void blob_store_t::expire(clock_t::time_point now) {
    std::lock_guard lock {mutex};
    expire_locked(now);
  }

  void blob_store_t::clear() {
    std::lock_guard lock {mutex};
    entries.clear();
    used = 0;
  }

  std::size_t blob_store_t::size() const {
    std::lock_guard lock {mutex};
    return used;
  }

  void blob_store_t::expire_locked(clock_t::time_point now) {
    while (!entries.empty() && entries.front().expires <= now) {
      pop_front_locked();
    }
  }

  void blob_store_t::pop_front_locked() {
    used -= entries.front().blob->data.size();
    entries.pop_front();
  }
}  // namespace clipboard
