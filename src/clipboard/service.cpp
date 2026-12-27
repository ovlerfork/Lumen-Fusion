/**
 * @file src/clipboard/service.cpp
 * @brief Definitions for clipboard synchronization between the host and its streaming clients.
 */
// standard includes
#include <algorithm>
#include <format>
#include <utility>

// lib includes
#include <nlohmann/json.hpp>

// local includes
#include "service.h"
#include "src/config.h"
#include "src/crypto.h"
#include "src/logging.h"
#include "src/platform/common.h"

using namespace std::literals;

namespace clipboard {
  namespace {
    constexpr auto ECHO_WINDOW = 5s;  ///< Time during which a repeated value is treated as an echo.
    constexpr std::size_t MAX_PENDING_FRAMES = 32;  ///< Received frames that may wait for the clipboard thread.
    constexpr int MAX_READ_ATTEMPTS = 4;  ///< Checks after which a clipboard value without usable content is skipped.
    constexpr std::size_t MAX_REMEMBERED_OFFERS = 16;  ///< Offer identifiers remembered per session.

    reply_t make_error(int status, std::string_view reason) {
      return {status, nlohmann::json {{"error", reason}}.dump()};
    }

    /**
     * @brief Compute a digest that ignores differences in line endings.
     *
     * @param content Clipboard value.
     * @return SHA-256 digest.
     */
    std::string make_digest(const content_t &content) {
      std::string data;
      if (content.text) {
        data = *content.text;
        std::erase(data, '\r');
      }
      data.push_back('\0');
      if (content.png) {
        data += *content.png;
      }
      const auto digest = crypto::hash(data);
      return {digest.begin(), digest.end()};
    }
  }  // namespace

  channel_t::channel_t(std::uint64_t id, std::string client):
      id(id),
      client(std::move(client)) {
  }

  std::optional<std::string> channel_t::pop() {
    std::lock_guard lock {mutex};
    if (outgoing.empty()) {
      return std::nullopt;
    }
    auto frame = std::move(outgoing.front());
    outgoing.pop_front();
    return frame;
  }

  bool channel_t::push(std::string frame) {
    std::lock_guard lock {mutex};
    if (outgoing.size() >= MAX_QUEUED) {
      return false;
    }
    outgoing.push_back(std::move(frame));
    return true;
  }

  service_t::service_t(std::unique_ptr<pasteboard_t> pasteboard, options_t options):
      pasteboard(std::move(pasteboard)),
      options(std::move(options)),
      outgoing(
        [this](std::string_view path) {
          return this->pasteboard->fold(path);
        },
        [this](std::string_view name) {
          return this->pasteboard->normalize(name);
        }
      ),
      incoming(this->options.cache_path, this->options.incoming_limits, [this](std::string_view path) {
        return this->pasteboard->fold(path);
      }),
      worker([this](const std::stop_token &stop) {
        run(stop);
      }) {
  }

  service_t::~service_t() {
    worker.request_stop();
    worker.join();
  }

  std::shared_ptr<channel_t> service_t::attach(std::string client) {
    channel_p channel;
    {
      std::lock_guard lock {mutex};
      channel = std::make_shared<channel_t>(next_channel++, std::move(client));
      if (channels.empty()) {
        // Whatever was copied before the first session stays on the host
        tasks.emplace_back([this] {
          last_change = pasteboard->change_count();
          last_digest.clear();
          incoming.prune();
        });
      }
      channels.push_back(channel);
    }
    wake.notify_all();
    return channel;
  }

  void service_t::detach(const std::shared_ptr<channel_t> &channel) {
    if (!channel) {
      return;
    }

    {
      std::lock_guard lock {mutex};
      std::erase(channels, channel);
    }
    post([this, id = channel->id] {
      incoming.cancel(id);
      offer_changes.erase(id);
      if (active_channels().empty()) {
        blobs.clear();
        outgoing.clear();
      }
    });
  }

  void service_t::receive(const std::shared_ptr<channel_t> &channel, std::string_view frame) {
    if (!channel || frame.size() < FRAME_HEADER_SIZE || frame.size() > MAX_FRAME_SIZE) {
      BOOST_LOG(debug) << "Clipboard: dropped a frame with an invalid size"sv;
      return;
    }
    if (channel->incoming.fetch_add(1) >= MAX_PENDING_FRAMES) {
      channel->incoming.fetch_sub(1);
      BOOST_LOG(warning) << "Clipboard: dropped a frame because too many are waiting"sv;
      return;
    }

    post([this, channel, bytes = std::string {frame}] {
      channel->incoming.fetch_sub(1);
      if (std::ranges::contains(active_channels(), channel)) {
        handle_frame(channel, bytes);
      }
    });
  }

  reply_t service_t::upload_blob(std::string_view client, std::string_view mime, std::string data) {
    if (!has_client(client) || !options.to_host) {
      return make_error(403, "clipboard_sync_disabled"sv);
    }
    if (mime.empty()) {
      return make_error(400, "missing_mime"sv);
    }
    if (!is_supported_mime(mime)) {
      return make_error(400, "bad_mime"sv);
    }
    if (mime == MIME_FILE_OFFER && !options.files) {
      return make_error(403, "clipboard_sync_disabled"sv);
    }
    if (data.empty()) {
      return make_error(400, "empty_body"sv);
    }
    if (data.size() > (mime == MIME_FILE_OFFER ? MAX_OFFER_SIZE : MAX_BLOB_SIZE)) {
      return make_error(413, "payload_too_large"sv);
    }

    const auto size = data.size();
    const auto id = blobs.put({std::string {client}, std::string {mime}, std::move(data)});
    if (id.empty()) {
      return make_error(413, "payload_too_large"sv);
    }
    return {200, nlohmann::json {{"id", id}, {"size", size}, {"expires_in", blob_store_t::LIFETIME.count()}}.dump()};
  }

  std::shared_ptr<const blob_t> service_t::download_blob(std::string_view client, std::string_view id, reply_t &reply) {
    if (!has_client(client)) {
      reply = make_error(403, "clipboard_sync_disabled"sv);
      return nullptr;
    }

    auto blob = is_blob_id(id) ? blobs.get(id) : nullptr;
    if (!blob || (!blob->owner.empty() && blob->owner != client)) {
      reply = make_error(404, "not_found"sv);
      return nullptr;
    }
    return blob;
  }

  opened_file_t service_t::download_file(std::string_view client, std::string_view id, std::size_t index, reply_t &reply) {
    if (!has_client(client) || !options.files || !options.to_client) {
      reply = make_error(403, "clipboard_sync_disabled"sv);
      return {reply.status, {}, 0};
    }

    auto file = outgoing.open(id, index);
    if (file.status != 200) {
      reply = make_error(file.status, file.status == 409 ? "changed"sv : file.status == 410 ? "gone"sv :
                                                                                              "not_found"sv);
    }
    return file;
  }

  reply_t service_t::upload_chunk(std::string_view client, std::string_view ticket, std::string_view error, std::string_view data) {
    if (!has_client(client) || !options.files || !options.to_host) {
      return make_error(403, "clipboard_sync_disabled"sv);
    }

    auto step = incoming.receive(client, ticket, error, data);
    const auto status = step.status;
    if (step.failed || !step.pulls.empty() || !step.completed.empty()) {
      post([this, step = std::move(step)]() mutable {
        continue_transfer(std::move(step));
      });
    }
    switch (status) {
      case 204:
        return {status, {}};
      case 404:
        return make_error(status, "not_found"sv);
      case 410:
        return make_error(status, "expired"sv);
      case 413:
        return make_error(status, "too_long"sv);
      default:
        return make_error(status, "write_failed"sv);
    }
  }

  bool service_t::has_client(std::string_view client) {
    std::lock_guard lock {mutex};
    return !client.empty() && std::ranges::any_of(channels, [client](const auto &channel) {
      return channel->client == client;
    });
  }

  std::vector<service_t::channel_p> service_t::active_channels() {
    std::lock_guard lock {mutex};
    return channels;
  }

  void service_t::post(task_t task) {
    {
      std::lock_guard lock {mutex};
      tasks.push_back(std::move(task));
    }
    wake.notify_all();
  }

  void service_t::run(const std::stop_token &stop) {
    platf::set_thread_name("clipboard");

    auto next_poll = std::chrono::steady_clock::now();
    while (!stop.stop_requested()) {
      std::deque<task_t> ready;
      bool active;
      {
        std::unique_lock lock {mutex};
        const auto has_tasks = [this] {
          return !tasks.empty();
        };
        if (channels.empty()) {
          wake.wait(lock, stop, has_tasks);
        } else {
          wake.wait_until(lock, stop, next_poll, has_tasks);
        }
        ready.swap(tasks);
        active = !channels.empty();
      }

      for (const auto &task : ready) {
        try {
          task();
        } catch (const std::exception &e) {
          BOOST_LOG(warning) << "Clipboard: task failed: "sv << e.what();
        }
      }

      if (const auto now = std::chrono::steady_clock::now(); active && now >= next_poll) {
        next_poll = now + options.poll_interval;
        try {
          poll();
        } catch (const std::exception &e) {
          BOOST_LOG(warning) << "Clipboard: could not read the clipboard: "sv << e.what();
        }
        blobs.expire(now);
        incoming.expire(now);
      }
    }
  }

  void service_t::poll() {
    if (!options.to_client) {
      return;
    }
    const auto change = pasteboard->change_count();
    if (change == last_change) {
      return;
    }
    if (change != pending_change) {
      // Applications clear the clipboard before they fill it, and may mark the content as private last
      pending_change = change;
      read_attempts = 0;
      return;
    }

    const auto content = pasteboard->read();
    if (pasteboard->change_count() != change || (!content && ++read_attempts < MAX_READ_ATTEMPTS)) {
      return;
    }
    last_change = change;
    if (!content) {
      return;
    }

    if (!content->files.empty()) {
      if (!options.files) {
        return;
      }
      if (const auto offer = outgoing.add(content->files)) {
        BOOST_LOG(info) << "Clipboard: offering "sv << offer->files.size() << " files and folders to clients"sv;
        send_payload(active_channels(), kind_e::file_offer, next_token(), MIME_FILE_OFFER, serialize_file_offer(*offer));
      } else {
        BOOST_LOG(info) << "Clipboard: the copied files cannot be offered to clients"sv;
      }
      return;
    }

    const auto digest = make_digest(*content);
    if (last_from_client && digest == last_digest && std::chrono::steady_clock::now() - last_time < ECHO_WINDOW) {
      return;
    }
    last_digest = digest;
    last_from_client = false;
    last_time = std::chrono::steady_clock::now();
    send_content(*content, nullptr);
  }

  void service_t::handle_frame(const channel_p &channel, std::string_view bytes) {
    const auto frame = decode_frame(bytes);
    if (!frame) {
      BOOST_LOG(warning) << "Clipboard: dropped a malformed frame"sv;
      return;
    }
    if (!options.to_host) {
      return;
    }

    switch (frame->kind) {
      case kind_e::text:
        apply(channel, {std::string {frame->payload}, {}, {}});
        break;
      case kind_e::png:
        apply(channel, {{}, std::string {frame->payload}, {}});
        break;
      case kind_e::reference:
        handle_reference(channel, frame->payload);
        break;
      case kind_e::file_offer:
        handle_offer(channel, frame->payload);
        break;
      case kind_e::file_pull:
        // Clients download host files over HTTPS and never send pulls
        break;
    }
  }

  void service_t::handle_reference(const channel_p &channel, std::string_view json) {
    const auto reference = parse_reference(json);
    if (!reference) {
      BOOST_LOG(warning) << "Clipboard: dropped a malformed reference"sv;
      return;
    }
    const auto blob = blobs.get(reference->id);
    if (!blob || blob->owner != channel->client || blob->mime != reference->mime || blob->data.size() != reference->size) {
      BOOST_LOG(warning) << "Clipboard: dropped a reference to unknown content"sv;
      return;
    }

    if (blob->mime == MIME_FILE_OFFER) {
      handle_offer(channel, blob->data);
    } else if (blob->mime == MIME_PNG) {
      apply(channel, {{}, blob->data, {}});
    } else {
      apply(channel, {blob->data, {}, {}});
    }
  }

  void service_t::apply(const channel_p &channel, content_t content) {
    if ((content.text && !is_valid_text(*content.text)) || (content.png && !is_valid_png(*content.png))) {
      BOOST_LOG(warning) << "Clipboard: dropped invalid content"sv;
      return;
    }

    const auto now = std::chrono::steady_clock::now();
    auto digest = make_digest(content);
    if (!last_from_client && digest == last_digest && now - last_time < ECHO_WINDOW) {
      return;
    }

    last_change = pasteboard->write(content);
    last_digest = std::move(digest);
    last_from_client = true;
    last_time = now;
    BOOST_LOG(debug) << "Clipboard: received "sv << (content.png ? content.png->size() : content.text->size()) << " bytes"sv;

    if (options.to_client) {
      send_content(content, channel.get());
    }
  }

  void service_t::handle_offer(const channel_p &channel, std::string_view json) {
    if (!options.files) {
      return;
    }
    auto offer = parse_file_offer(json, [this](std::string_view path) {
      return pasteboard->fold(path);
    });
    if (!offer) {
      BOOST_LOG(warning) << "Clipboard: dropped a malformed file offer"sv;
      return;
    }
    if (std::ranges::contains(channel->recent_offers, offer->id)) {
      return;
    }
    channel->recent_offers.push_back(offer->id);
    if (channel->recent_offers.size() > MAX_REMEMBERED_OFFERS) {
      channel->recent_offers.pop_front();
    }

    BOOST_LOG(info) << "Clipboard: receiving "sv << offer->files.size() << " files and folders, "sv << offer->total_size << " bytes"sv;
    offer_changes[channel->id] = pasteboard->change_count();
    continue_transfer(incoming.start(channel->id, channel->client, std::move(*offer)));
  }

  void service_t::continue_transfer(incoming_step_t step) {
    if (step.failed) {
      BOOST_LOG(warning) << "Clipboard: the file transfer was refused, failed, or exceeds the configured limits"sv;
      return;
    }
    if (!step.completed.empty()) {
      publish(step);
      return;
    }

    const auto active = active_channels();
    const auto channel = std::ranges::find(active, step.channel, &channel_t::id);
    if (channel == active.end()) {
      return;
    }
    for (const auto &pull : step.pulls) {
      const auto frame = encode_frame(kind_e::file_pull, 0, serialize_file_pull(pull));
      if (!frame || !(*channel)->push(*frame)) {
        incoming.cancel(step.channel);
        BOOST_LOG(warning) << "Clipboard: could not request more file data"sv;
        return;
      }
    }
  }

  void service_t::publish(const incoming_step_t &step) {
    for (const auto &path : step.completed) {
      pasteboard->mark_received(path);
    }

    const auto offered = offer_changes.find(step.channel);
    if (offered == offer_changes.end() || offered->second != pasteboard->change_count()) {
      BOOST_LOG(info) << "Clipboard: kept newer clipboard content instead of the received files in "sv << options.cache_path;
      return;
    }
    last_change = pasteboard->write({{}, {}, step.top_level});
    last_digest.clear();
    offer_changes.erase(offered);
    BOOST_LOG(info) << "Clipboard: "sv << step.completed.size() << " received files and folders are ready to paste"sv;
  }

  void service_t::send_content(const content_t &content, const channel_t *except) {
    auto targets = active_channels();
    std::erase_if(targets, [except](const auto &channel) {
      return channel.get() == except;
    });
    if (targets.empty()) {
      return;
    }

    const auto value = next_token();
    if (content.text && is_valid_text(*content.text)) {
      send_payload(targets, kind_e::text, value, MIME_TEXT, *content.text);
    }
    if (content.png && is_valid_png(*content.png)) {
      send_payload(targets, kind_e::png, value, MIME_PNG, *content.png);
    }
  }

  void service_t::send_payload(const std::vector<channel_p> &targets, kind_e kind, std::uint32_t value, std::string_view mime, const std::string &payload) {
    std::optional<std::string> frame;
    if (payload.size() < INLINE_LIMIT) {
      frame = encode_frame(kind, value, payload);
    } else if (const auto id = blobs.put({{}, std::string {mime}, payload}); !id.empty()) {
      frame = encode_frame(kind_e::reference, value, serialize_reference({id, std::string {mime}, payload.size()}));
    }
    if (!frame) {
      BOOST_LOG(info) << "Clipboard: content of "sv << payload.size() << " bytes is too large to send"sv;
      return;
    }

    for (const auto &channel : targets) {
      if (!channel->push(*frame)) {
        BOOST_LOG(warning) << "Clipboard: dropped a frame because the client is not reading"sv;
      }
    }
  }

  std::uint32_t service_t::next_token() {
    // Zero means that a frame stands alone
    if (++token == 0) {
      ++token;
    }
    return token;
  }

  bool available() {
    return config::clipboard.enabled && platf::has_pasteboard();
  }

  service_t *instance() {
    if (!available()) {
      return nullptr;
    }

    static const auto service = [] {
      options_t options;
      options.to_client = config::clipboard.direction != "to_host"sv;
      options.to_host = config::clipboard.direction != "to_client"sv;
      options.files = config::clipboard.files;
      options.incoming_limits.max_total_size = static_cast<std::uint64_t>(config::clipboard.files_limit) * 1024 * 1024;
      options.cache_path = platf::clipboard_cache_path();
      return std::make_unique<service_t>(platf::make_pasteboard(), std::move(options));
    }();
    return service.get();
  }
}  // namespace clipboard

#ifndef __APPLE__
namespace platf {
  bool has_pasteboard() {
    return false;
  }

  std::unique_ptr<clipboard::pasteboard_t> make_pasteboard() {
    return nullptr;
  }

  std::filesystem::path clipboard_cache_path() {
    return {};
  }
}  // namespace platf
#endif
