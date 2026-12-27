/**
 * @file src/clipboard/pasteboard.h
 * @brief Interface between clipboard synchronization and the platform clipboard.
 */
#pragma once

// standard includes
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// local includes
#include "protocol.h"

namespace clipboard {
  /**
   * @brief One clipboard value in the representations that can be synchronized.
   */
  struct content_t {
    std::optional<std::string> text;  ///< UTF-8 text.
    std::optional<std::string> png;  ///< Complete PNG file.
    std::vector<std::filesystem::path> files;  ///< Local files and folders.
  };

  /**
   * @brief Platform clipboard. All calls are made from one thread, except for the constant path helpers.
   */
  class pasteboard_t {
  public:
    virtual ~pasteboard_t() = default;

    /**
     * @brief Get the number of the current clipboard value.
     *
     * @return Number that changes whenever any application writes to the clipboard.
     */
    virtual std::int64_t change_count() = 0;

    /**
     * @brief Read the current clipboard value.
     *
     * @return Value, or `std::nullopt` when it is private, temporary, came from another device or has no usable type.
     */
    virtual std::optional<content_t> read() = 0;

    /**
     * @brief Replace the clipboard value.
     *
     * @param content New value.
     * @return Number of the new clipboard value.
     */
    virtual std::int64_t write(const content_t &content) = 0;

    /**
     * @brief Mark a file as received from another device.
     *
     * @param path Received file.
     */
    virtual void mark_received(const std::filesystem::path &path) = 0;

    /**
     * @brief Map a path to a key that is equal for paths the file system may treat as the same.
     *
     * @param path UTF-8 path.
     * @return Comparison key.
     */
    virtual std::string fold(std::string_view path) const {
      return fold_ascii(path);
    }

    /**
     * @brief Convert a file name to the Unicode form used by the protocol.
     *
     * @param name UTF-8 name.
     * @return Name in normalization form C.
     */
    virtual std::string normalize(std::string_view name) const {
      return std::string {name};
    }
  };
}  // namespace clipboard

namespace platf {
  /**
   * @brief Check whether this platform has a clipboard backend.
   *
   * @return True when `make_pasteboard` returns a clipboard.
   */
  bool has_pasteboard();

  /**
   * @brief Open the user's clipboard.
   *
   * @return Clipboard, or `nullptr` when this platform has no backend.
   */
  std::unique_ptr<clipboard::pasteboard_t> make_pasteboard();

  /**
   * @brief Get the folder for files received through the clipboard.
   *
   * @return Folder that only clipboard transfers use.
   */
  std::filesystem::path clipboard_cache_path();
}  // namespace platf
