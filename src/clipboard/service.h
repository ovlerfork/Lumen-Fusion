/**
 * @file src/clipboard/service.h
 * @brief Declarations for clipboard synchronization between the host and its streaming clients.
 */
#pragma once

// standard includes
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

// local includes
#include "blob_store.h"
#include "file_transfer.h"
#include "pasteboard.h"
#include "protocol.h"

namespace clipboard {
  /**
   * @brief Behavior of a clipboard service.
   */
  struct options_t {
    bool to_client = true;  ///< Send host clipboard changes to clients.
    bool to_host = true;  ///< Accept clipboard changes from clients.
    bool files = false;  ///< Transfer files as well as text and images.
    std::chrono::milliseconds poll_interval {250};  ///< Time between checks for clipboard changes.
    std::filesystem::path cache_path;  ///< Folder for received files.
    incoming_limits_t incoming_limits;  ///< Limits for received files.
  };

  /**
   * @brief Clipboard connection of one streaming session.
   */
  class channel_t {
  public:
    static constexpr std::size_t MAX_QUEUED = 64;  ///< Number of frames that may wait for the control stream.

    /**
     * @brief Create a channel.
     *
     * @param id Unique channel number.
     * @param client Certificate of the paired client.
     */
    channel_t(std::uint64_t id, std::string client);

    /**
     * @brief Take the next frame for the client.
     *
     * @return Encoded frame, or `std::nullopt` when nothing is waiting.
     */
    std::optional<std::string> pop();

    /**
     * @brief Queue a frame for the client.
     *
     * @param frame Encoded frame.
     * @return False when the queue is full.
     */
    bool push(std::string frame);

    const std::uint64_t id;  ///< Unique channel number.
    const std::string client;  ///< Certificate of the paired client.

  private:
    friend class service_t;

    std::mutex mutex;  ///< Protects the outgoing frames.
    std::deque<std::string> outgoing;  ///< Frames waiting for the control stream.
    std::atomic<std::size_t> incoming = 0;  ///< Frames waiting for the worker thread.
    std::deque<std::string> recent_offers;  ///< Latest offer identifiers, used by the worker thread only.
  };

  /**
   * @brief Response to a clipboard HTTP request.
   */
  struct reply_t {
    int status;  ///< HTTP status code.
    std::string body;  ///< JSON document, or empty.
  };

  /**
   * @brief Synchronizes one platform clipboard with any number of streaming sessions.
   *
   * Clipboard access happens on a private thread. The other methods may be called from any thread and never wait for
   * the clipboard.
   */
  class service_t {
  public:
    /**
     * @brief Start the service without any sessions.
     *
     * @param pasteboard Clipboard to synchronize.
     * @param options Behavior.
     */
    service_t(std::unique_ptr<pasteboard_t> pasteboard, options_t options);

    ~service_t();

    service_t(const service_t &) = delete;
    service_t &operator=(const service_t &) = delete;

    /**
     * @brief Connect a streaming session. The clipboard is watched while any session is connected.
     *
     * @param client Certificate of the paired client.
     * @return Channel used to exchange frames.
     */
    std::shared_ptr<channel_t> attach(std::string client);

    /**
     * @brief Disconnect a streaming session and abandon its unfinished transfer.
     *
     * @param channel Channel returned by `attach`.
     */
    void detach(const std::shared_ptr<channel_t> &channel);

    /**
     * @brief Accept a frame from the control stream.
     *
     * @param channel Channel of the session.
     * @param frame Untrusted frame bytes, copied before returning.
     */
    void receive(const std::shared_ptr<channel_t> &channel, std::string_view frame);

    /**
     * @brief Handle a blob upload.
     *
     * @param client Certificate presented on the HTTPS connection.
     * @param mime Declared MIME type.
     * @param data Content bytes.
     * @return HTTP response.
     */
    reply_t upload_blob(std::string_view client, std::string_view mime, std::string data);

    /**
     * @brief Look up a blob for download.
     *
     * @param client Certificate presented on the HTTPS connection.
     * @param id Blob identifier.
     * @param reply Receives the error response when no blob is returned.
     * @return Blob, or `nullptr`.
     */
    std::shared_ptr<const blob_t> download_blob(std::string_view client, std::string_view id, reply_t &reply);

    /**
     * @brief Open an offered host file for download.
     *
     * @param client Certificate presented on the HTTPS connection.
     * @param id Offer identifier.
     * @param index Position in the offer's file list.
     * @param reply Receives the error response when no file is returned.
     * @return Open file whose handle is empty on failure.
     */
    opened_file_t download_file(std::string_view client, std::string_view id, std::size_t index, reply_t &reply);

    /**
     * @brief Handle the answer to a file chunk request.
     *
     * @param client Certificate presented on the HTTPS connection.
     * @param ticket Ticket from the request.
     * @param error Error reported by the client, empty on success.
     * @param data Chunk bytes.
     * @return HTTP response.
     */
    reply_t upload_chunk(std::string_view client, std::string_view ticket, std::string_view error, std::string_view data);

  private:
    using channel_p = std::shared_ptr<channel_t>;  ///< Shared channel.
    using task_t = std::function<void()>;  ///< Work for the clipboard thread.

    bool has_client(std::string_view client);
    std::vector<channel_p> active_channels();
    void post(task_t task);
    void run(const std::stop_token &stop);

    void poll();
    void handle_frame(const channel_p &channel, std::string_view bytes);
    void handle_reference(const channel_p &channel, std::string_view json);
    void apply(const channel_p &channel, content_t content);
    void handle_offer(const channel_p &channel, std::string_view json);
    void continue_transfer(incoming_step_t step);
    void publish(const incoming_step_t &step);

    void send_content(const content_t &content, const channel_t *except);
    void send_payload(const std::vector<channel_p> &channels, kind_e kind, std::uint32_t token, std::string_view mime, const std::string &payload);
    std::uint32_t next_token();

    const std::unique_ptr<pasteboard_t> pasteboard;  ///< Synchronized clipboard.
    const options_t options;  ///< Behavior.
    blob_store_t blobs;  ///< Content too large for control messages.
    outgoing_files_t outgoing;  ///< Host files offered to clients.
    incoming_files_t incoming;  ///< Client files being received.

    std::mutex mutex;  ///< Protects the channels and tasks.
    std::condition_variable_any wake;  ///< Signals new tasks and channels.
    std::vector<channel_p> channels;  ///< Connected sessions.
    std::deque<task_t> tasks;  ///< Work for the clipboard thread.
    std::uint64_t next_channel = 1;  ///< Number of the next channel.

    // The members below are used by the clipboard thread only
    std::int64_t last_change = 0;  ///< Number of the last clipboard value that was handled.
    std::int64_t pending_change = 0;  ///< Number of a new clipboard value that may still be incomplete.
    int read_attempts = 0;  ///< Failed attempts to read the new clipboard value.
    std::uint32_t token = 0;  ///< Token of the last value sent to clients.
    std::string last_digest;  ///< Digest of the last value that was sent or received.
    bool last_from_client = false;  ///< Whether that value came from a client.
    std::chrono::steady_clock::time_point last_time;  ///< Time at which that value was sent or received.
    std::map<std::uint64_t, std::int64_t> offer_changes;  ///< Clipboard value number at the time of each channel's offer.

    std::jthread worker;  ///< Clipboard thread; declared last so that it stops before the other members are destroyed.
  };

  /**
   * @brief Check whether clipboard synchronization is enabled and supported on this host.
   *
   * @return True when the extension may be advertised.
   */
  bool available();

  /**
   * @brief Get the service for the user's clipboard, starting it on first use.
   *
   * @return Service, or `nullptr` when clipboard synchronization is unavailable.
   */
  service_t *instance();
}  // namespace clipboard
