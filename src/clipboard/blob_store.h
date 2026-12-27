/**
 * @file src/clipboard/blob_store.h
 * @brief Declarations for the short-lived store behind the clipboard blob endpoints.
 */
#pragma once

// standard includes
#include <chrono>
#include <cstddef>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

namespace clipboard {
  /**
   * @brief Clipboard content that is too large for a control message.
   */
  struct blob_t {
    std::string owner;  ///< Certificate of the client that uploaded the blob, empty for host content.
    std::string mime;  ///< MIME type of the content.
    std::string data;  ///< Content bytes.
  };

  /**
   * @brief Memory-bounded blob store whose entries expire after a fixed time.
   */
  class blob_store_t {
  public:
    using clock_t = std::chrono::steady_clock;  ///< Clock used for expiry.

    static constexpr std::chrono::seconds LIFETIME {60};  ///< Lifetime of a blob.
    static constexpr std::size_t DEFAULT_CAPACITY = 200 * 1024 * 1024;  ///< Default limit for the content of all blobs.

    /**
     * @brief Create an empty store.
     *
     * @param capacity Limit for the content of all blobs in bytes.
     */
    explicit blob_store_t(std::size_t capacity = DEFAULT_CAPACITY);

    /**
     * @brief Store a blob, evicting the oldest blobs when the store is full.
     *
     * @param blob Content to store.
     * @param now Current time.
     * @return Random identifier, or an empty string when the blob is empty or too large.
     */
    std::string put(blob_t blob, clock_t::time_point now = clock_t::now());

    /**
     * @brief Look up a blob without removing it.
     *
     * @param id Blob identifier.
     * @param now Current time.
     * @return Blob, or `nullptr` when it is missing or expired.
     */
    std::shared_ptr<const blob_t> get(std::string_view id, clock_t::time_point now = clock_t::now());

    /**
     * @brief Remove expired blobs.
     *
     * @param now Current time.
     */
    void expire(clock_t::time_point now = clock_t::now());

    /**
     * @brief Remove all blobs.
     */
    void clear();

    /**
     * @brief Get the amount of stored content.
     *
     * @return Size of all blobs in bytes.
     */
    std::size_t size() const;

  private:
    /**
     * @brief Stored blob with its expiry time.
     */
    struct entry_t {
      std::string id;  ///< Random identifier.
      clock_t::time_point expires;  ///< Time at which the blob is dropped.
      std::shared_ptr<const blob_t> blob;  ///< Stored content.
    };

    void expire_locked(clock_t::time_point now);
    void pop_front_locked();

    const std::size_t capacity;  ///< Limit for the content of all blobs in bytes.
    mutable std::mutex mutex;  ///< Protects all members below.
    std::list<entry_t> entries;  ///< Blobs ordered from oldest to newest.
    std::size_t used = 0;  ///< Size of all blobs in bytes.
  };
}  // namespace clipboard
