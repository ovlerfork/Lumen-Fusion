/**
 * @file src/clipboard/protocol.h
 * @brief Wire formats of the clipboard extension used by VoidLink and Foundation Sunshine clients.
 */
#pragma once

// standard includes
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

/**
 * @brief Clipboard synchronization between the host and a streaming client.
 */
namespace clipboard {
  constexpr std::size_t FRAME_HEADER_SIZE = 10;  ///< Bytes before the payload of a clipboard frame.
  constexpr std::size_t MAX_FRAME_SIZE = 65500;  ///< Largest clipboard frame, including its header.
  constexpr std::size_t INLINE_LIMIT = 60000;  ///< Payloads of this size or more are sent as a blob reference.
  constexpr std::size_t MAX_BLOB_SIZE = 64 * 1024 * 1024;  ///< Largest blob accepted by the client.
  constexpr std::size_t MAX_OFFER_SIZE = 16 * 1024 * 1024;  ///< Largest file offer document accepted by the host.
  constexpr std::uint64_t MAX_IMAGE_PIXELS = 32 * 1024 * 1024;  ///< Largest image accepted by the client.
  constexpr std::size_t MAX_FILE_ENTRIES = 10000;  ///< Largest number of entries in a file offer.
  constexpr std::size_t MAX_PATH_UNITS = 259;  ///< Longest relative path in UTF-16 code units.
  constexpr std::uint64_t MAX_JSON_INTEGER = 9007199254740991;  ///< Largest integer that JSON readers represent exactly.
  constexpr std::uint32_t MAX_PULL_LENGTH = 4 * 1024 * 1024;  ///< Largest file chunk requested in one pull.
  constexpr std::uint32_t OFFER_LIFETIME = 3600;  ///< Lifetime of a file offer in seconds.

  constexpr std::string_view MIME_PNG = "image/png";  ///< MIME type of image blobs.
  constexpr std::string_view MIME_TEXT = "text/plain;charset=utf-8";  ///< MIME type of text blobs.
  constexpr std::string_view MIME_TEXT_PLAIN = "text/plain";  ///< Alternative MIME type of text blobs.
  constexpr std::string_view MIME_FILE_OFFER = "application/vnd.sunshine.file-offer+json";  ///< MIME type of file offer blobs.

  /**
   * @brief Clipboard frame kinds.
   */
  enum class kind_e : std::uint8_t {
    text = 1,  ///< UTF-8 text.
    png = 2,  ///< Complete PNG file.
    reference = 3,  ///< JSON reference to a blob.
    file_offer = 4,  ///< JSON list of files that can be transferred.
    file_pull = 5,  ///< JSON request for one file chunk.
  };

  /**
   * @brief Decoded clipboard frame.
   */
  struct frame_t {
    kind_e kind;  ///< Payload kind.
    std::uint32_t token;  ///< Groups frames that belong to one clipboard value.
    std::string_view payload;  ///< Payload inside the decoded buffer.
  };

  /**
   * @brief Reference to clipboard content stored behind the blob endpoints.
   */
  struct reference_t {
    std::string id;  ///< Blob identifier.
    std::string mime;  ///< MIME type of the blob.
    std::uint64_t size;  ///< Blob size in bytes.
  };

  /**
   * @brief One file or folder of a file offer.
   */
  struct file_entry_t {
    std::string path;  ///< Relative path separated by `/`.
    std::uint64_t size;  ///< File size in bytes, zero for folders.
    bool directory;  ///< Whether the entry is a folder.
    std::int64_t mtime;  ///< Modification time in seconds since the Unix epoch.
  };

  /**
   * @brief Set of files offered by one side.
   */
  struct file_offer_t {
    std::string id;  ///< 64 lowercase hexadecimal digits.
    std::vector<file_entry_t> files;  ///< Entries with every folder listed before its children.
    std::uint64_t total_size;  ///< Sum of all file sizes.
    std::uint32_t expires_in;  ///< Lifetime in seconds.
  };

  /**
   * @brief Request for one chunk of a file offered by the client.
   */
  struct file_pull_t {
    std::string ticket;  ///< 32 lowercase hexadecimal digits.
    std::string id;  ///< Offer identifier.
    std::uint32_t index;  ///< Position in the offer's file list.
    std::uint64_t offset;  ///< First requested byte.
    std::uint32_t length;  ///< Number of requested bytes.
  };

  /**
   * @brief Maps a UTF-8 path to a key that is equal for paths a file system may treat as the same.
   */
  using fold_fn = std::function<std::string(std::string_view)>;

  /**
   * @brief Fold a path by lowercasing ASCII letters.
   *
   * @param path UTF-8 path.
   * @return Comparison key.
   */
  std::string fold_ascii(std::string_view path);

  /**
   * @brief Decode a clipboard frame.
   *
   * @param frame Frame as carried by the control message.
   * @return Decoded view into `frame`, or `std::nullopt` when any field is invalid.
   */
  std::optional<frame_t> decode_frame(std::string_view frame);

  /**
   * @brief Encode a clipboard frame.
   *
   * @param kind Payload kind.
   * @param token Clipboard value token.
   * @param payload Payload bytes.
   * @return Frame, or `std::nullopt` when the payload does not fit.
   */
  std::optional<std::string> encode_frame(kind_e kind, std::uint32_t token, std::string_view payload);

  /**
   * @brief Parse a blob reference.
   *
   * @param json JSON payload of a reference frame.
   * @return Reference, or `std::nullopt` when it is malformed, oversized or of an unknown type.
   */
  std::optional<reference_t> parse_reference(std::string_view json);

  /**
   * @brief Serialize a blob reference.
   *
   * @param reference Reference to serialize.
   * @return JSON payload.
   */
  std::string serialize_reference(const reference_t &reference);

  /**
   * @brief Parse and validate a file offer.
   *
   * @param json Offer document.
   * @param fold Folding used to detect duplicate paths.
   * @return Offer, or `std::nullopt` when any rule is violated.
   */
  std::optional<file_offer_t> parse_file_offer(std::string_view json, const fold_fn &fold);

  /**
   * @brief Serialize a file offer.
   *
   * @param offer Offer to serialize.
   * @return Offer document.
   */
  std::string serialize_file_offer(const file_offer_t &offer);

  /**
   * @brief Parse and validate a file chunk request.
   *
   * @param json JSON payload of a pull frame.
   * @return Request, or `std::nullopt` when any rule is violated.
   */
  std::optional<file_pull_t> parse_file_pull(std::string_view json);

  /**
   * @brief Serialize a file chunk request.
   *
   * @param pull Request to serialize.
   * @return JSON payload.
   */
  std::string serialize_file_pull(const file_pull_t &pull);

  /**
   * @brief Check whether a MIME type may be stored as a clipboard blob.
   *
   * @param mime MIME type supplied by the client.
   * @return True for text, PNG images and file offers.
   */
  bool is_supported_mime(std::string_view mime);

  /**
   * @brief Check a blob identifier.
   *
   * @param id Identifier supplied by the client.
   * @return True for 1 to 128 URL-safe characters.
   */
  bool is_blob_id(std::string_view id);

  /**
   * @brief Check for lowercase hexadecimal text of an exact length.
   *
   * @param text Text to check.
   * @param digits Required number of digits.
   * @return True when every character is a lowercase hexadecimal digit.
   */
  bool is_lower_hex(std::string_view text, std::size_t digits);

  /**
   * @brief Check clipboard text.
   *
   * @param text Text supplied by the client or the platform.
   * @return True for valid UTF-8 without NUL characters.
   */
  bool is_valid_text(std::string_view text);

  /**
   * @brief Check the header of a PNG image.
   *
   * @param png Image supplied by the client or the platform.
   * @return True for a PNG whose dimensions are within the client's limit.
   */
  bool is_valid_png(std::string_view png);

  /**
   * @brief Check one component of an offered path.
   *
   * @param name File or folder name.
   * @return True when the name is valid on every platform supported by the protocol.
   */
  bool is_valid_name(std::string_view name);

  /**
   * @brief Turn any file name into a valid and harmless one.
   *
   * Replaces reserved, control and text-direction characters, and shortens names that are too long for a file system.
   *
   * @param name File or folder name.
   * @return Name accepted by `is_valid_name`.
   */
  std::string sanitize_name(std::string_view name);

  /**
   * @brief Count the UTF-16 code units of a string.
   *
   * @param text Valid UTF-8 text.
   * @return Number of UTF-16 code units.
   */
  std::size_t utf16_length(std::string_view text);

  /**
   * @brief Generate a random identifier from a cryptographically secure source.
   *
   * @param bytes Number of random bytes.
   * @return Twice as many lowercase hexadecimal digits.
   */
  std::string random_hex(std::size_t bytes);

  /**
   * @brief Builds relative paths that are sanitized and never collide.
   */
  class unique_paths_t {
  public:
    /**
     * @brief Create an empty path set.
     *
     * @param fold Folding used to detect collisions.
     */
    explicit unique_paths_t(fold_fn fold);

    /**
     * @brief Add a file or folder.
     *
     * @param parent Path returned earlier for the parent folder, or an empty string.
     * @param name Original name.
     * @return Unique relative path separated by `/`.
     */
    std::string add(const std::string &parent, std::string_view name);

  private:
    fold_fn fold;  ///< Folding used to detect collisions.
    std::set<std::string, std::less<>> used;  ///< Keys of all paths handed out.
  };
}  // namespace clipboard
