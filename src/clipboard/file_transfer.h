/**
 * @file src/clipboard/file_transfer.h
 * @brief Declarations for file transfers started from the clipboard.
 */
#pragma once

// standard includes
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// local includes
#include "protocol.h"

namespace clipboard {
  using file_clock_t = std::chrono::steady_clock;  ///< Clock used for offers and tickets.

  /**
   * @brief Owning file descriptor.
   */
  class file_handle_t {
  public:
    file_handle_t() = default;

    /**
     * @brief Take ownership of a descriptor.
     *
     * @param descriptor Open descriptor, or a negative value.
     */
    explicit file_handle_t(int descriptor);

    /**
     * @brief Move ownership from another handle.
     *
     * @param other Handle left empty.
     */
    file_handle_t(file_handle_t &&other) noexcept;

    /**
     * @brief Move ownership from another handle.
     *
     * @param other Handle that receives the previous descriptor.
     * @return This handle.
     */
    file_handle_t &operator=(file_handle_t &&other) noexcept;

    ~file_handle_t();

    /**
     * @brief Check whether a descriptor is open.
     *
     * @return True when a descriptor is owned.
     */
    explicit operator bool() const;

    /**
     * @brief Get the descriptor without giving up ownership.
     *
     * @return Descriptor, or a negative value.
     */
    int get() const;

    /**
     * @brief Read the next bytes of the file.
     *
     * @param buffer Destination.
     * @param size Number of bytes requested.
     * @return True when exactly `size` bytes were read.
     */
    bool read_exact(char *buffer, std::size_t size) const;

  private:
    int descriptor = -1;  ///< Owned descriptor.
  };

  /**
   * @brief Attributes that reveal whether a file was replaced or modified.
   */
  struct file_identity_t {
    std::uint64_t device;  ///< Device number.
    std::uint64_t inode;  ///< File number on the device.
    std::uint64_t size;  ///< File size in bytes.
    std::int64_t mtime;  ///< Modification time in seconds.
    std::int64_t mtime_nanoseconds;  ///< Fraction of the modification time.

    /**
     * @brief Compare all attributes.
     *
     * @return True when both identities describe the same unmodified file.
     */
    bool operator==(const file_identity_t &) const = default;
  };

  /**
   * @brief File opened for a download.
   */
  struct opened_file_t {
    int status;  ///< HTTP status: 200, 404, 409 or 410.
    file_handle_t file;  ///< Open file when the status is 200.
    std::uint64_t size;  ///< File size in bytes.
  };

  /**
   * @brief Files copied on the host that clients may download.
   */
  class outgoing_files_t {
  public:
    static constexpr std::size_t MAX_OFFERS = 8;  ///< Number of offers kept at the same time.

    /**
     * @brief Create an empty set of offers.
     *
     * @param fold Folding used to keep offered paths unique.
     * @param normalize Unicode normalization applied to offered names.
     */
    outgoing_files_t(fold_fn fold, fold_fn normalize);

    /**
     * @brief List files and folders and register them for download.
     *
     * Symbolic links, special files and files that cannot be read are left out.
     *
     * @param paths Files and folders copied by the user.
     * @param now Current time.
     * @return Offer for the client, or `std::nullopt` when there is nothing to offer or too much.
     */
    std::optional<file_offer_t> add(const std::vector<std::filesystem::path> &paths, file_clock_t::time_point now = file_clock_t::now());

    /**
     * @brief Open an offered file that has not changed since it was listed.
     *
     * @param id Offer identifier.
     * @param index Position in the offer's file list.
     * @param now Current time.
     * @return Open file or the HTTP status that explains the failure.
     */
    opened_file_t open(std::string_view id, std::size_t index, file_clock_t::time_point now = file_clock_t::now());

    /**
     * @brief Withdraw all offers.
     */
    void clear();

  private:
    /**
     * @brief File on the host behind an offered entry.
     */
    struct source_t {
      std::filesystem::path path;  ///< Location on the host, empty for folders.
      file_identity_t identity;  ///< Identity at listing time.
    };

    /**
     * @brief Registered offer.
     */
    struct offer_t {
      std::string id;  ///< Offer identifier.
      file_clock_t::time_point expires;  ///< Time at which downloads are refused.
      std::vector<source_t> sources;  ///< Files in the order of the offer.
    };

    fold_fn fold;  ///< Folding used to keep offered paths unique.
    fold_fn normalize;  ///< Unicode normalization applied to offered names.
    std::mutex mutex;  ///< Protects the offers.
    std::deque<offer_t> offers;  ///< Offers ordered from oldest to newest.
  };

  /**
   * @brief Limits for files received from clients.
   */
  struct incoming_limits_t {
    std::uint64_t max_total_size = 1024ULL * 1024 * 1024;  ///< Largest accepted offer in bytes.
    std::size_t max_entries = 2000;  ///< Largest accepted number of files and folders.
  };

  /**
   * @brief What to do after a step of an incoming transfer.
   */
  struct incoming_step_t {
    int status = 204;  ///< HTTP status for a chunk upload.
    std::uint64_t channel = 0;  ///< Channel that offered the files.
    std::vector<file_pull_t> pulls;  ///< Chunks to request next.
    std::vector<std::filesystem::path> completed;  ///< All received files and folders, set once at the end.
    std::vector<std::filesystem::path> top_level;  ///< Received items to place on the clipboard, set once at the end.
    bool failed = false;  ///< Whether the transfer was abandoned.
  };

  /**
   * @brief Files that are being pulled from clients into a private folder.
   */
  class incoming_files_t {
  public:
    static constexpr std::size_t MAX_OUTSTANDING = 4;  ///< Number of chunks requested at the same time.
    static constexpr std::size_t MAX_KEPT_TRANSFERS = 2;  ///< Number of finished transfers kept on disk.
    static constexpr std::chrono::hours MAX_AGE {24};  ///< Age after which finished transfers are deleted.

    /**
     * @brief Prepare transfers into a folder that is created on demand.
     *
     * @param root Folder that is used only by this class.
     * @param limits Limits for accepted offers.
     * @param fold Folding used to keep local paths unique.
     */
    incoming_files_t(std::filesystem::path root, incoming_limits_t limits, fold_fn fold);

    /**
     * @brief Delete unfinished transfers.
     */
    ~incoming_files_t();

    /**
     * @brief Start receiving an offer, replacing the channel's previous transfer.
     *
     * @param channel Channel that received the offer.
     * @param client Certificate of the client.
     * @param offer Validated offer.
     * @param now Current time.
     * @return First chunks to request, or a failed step when the offer is refused.
     */
    incoming_step_t start(std::uint64_t channel, const std::string &client, file_offer_t offer, file_clock_t::time_point now = file_clock_t::now());

    /**
     * @brief Accept the answer to a chunk request.
     *
     * @param client Certificate of the client that sent the answer.
     * @param ticket Ticket from the request.
     * @param error Error reported by the client, empty on success.
     * @param data Chunk bytes.
     * @param now Current time.
     * @return HTTP status and next chunks to request.
     */
    incoming_step_t receive(std::string_view client, std::string_view ticket, std::string_view error, std::string_view data, file_clock_t::time_point now = file_clock_t::now());

    /**
     * @brief Abandon the unfinished transfer of a channel.
     *
     * @param channel Channel whose session ended.
     */
    void cancel(std::uint64_t channel);

    /**
     * @brief Abandon transfers whose chunks did not arrive in time.
     *
     * @param now Current time.
     */
    void expire(file_clock_t::time_point now = file_clock_t::now());

    /**
     * @brief Delete finished transfers that are too old or too many.
     */
    void prune();

  private:
    /**
     * @brief Chunk request that has not been answered.
     */
    struct ticket_t {
      std::uint32_t index;  ///< Position in the offer's file list.
      std::uint64_t offset;  ///< First requested byte.
      std::uint32_t length;  ///< Number of requested bytes.
      file_clock_t::time_point deadline;  ///< Time at which the transfer is abandoned.
    };

    /**
     * @brief Unfinished transfer.
     */
    struct transfer_t {
      std::string client;  ///< Certificate of the client.
      file_offer_t offer;  ///< Offer being received.
      std::filesystem::path directory;  ///< Private folder of this transfer.
      std::vector<std::filesystem::path> paths;  ///< Local paths in the order of the offer.
      std::map<std::string, ticket_t, std::less<>> tickets;  ///< Unanswered requests keyed by ticket.
      std::size_t next_index = 0;  ///< File of the next request.
      std::uint64_t next_offset = 0;  ///< Offset of the next request.
      bool acknowledge_empty = false;  ///< Whether one empty chunk is still requested to complete an offer without content.
    };

    using transfers_t = std::map<std::uint64_t, transfer_t>;  ///< Unfinished transfers keyed by channel.

    bool prepare_locked(transfer_t &transfer);
    void advance_locked(transfers_t::iterator it, incoming_step_t &step, file_clock_t::time_point now);
    void abandon_locked(transfers_t::iterator it);
    void prune_locked();

    const std::filesystem::path root;  ///< Folder that holds one folder per transfer.
    const incoming_limits_t limits;  ///< Limits for accepted offers.
    const fold_fn fold;  ///< Folding used to keep local paths unique.
    std::mutex mutex;  ///< Protects the transfers and the folder.
    transfers_t transfers;  ///< Unfinished transfers.
  };
}  // namespace clipboard
