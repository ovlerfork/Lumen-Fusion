/**
 * @file src/direct_video.cpp
 * @brief Definitions for video sent over a byte stream instead of the video UDP socket.
 *
 * The protocol and the overflow policy follow the USB tunnel of Foundation Sunshine (GPL-3.0),
 * https://github.com/AlkaidLab/foundation-sunshine.
 */
// standard includes
#include <map>
#include <stdexcept>
#include <utility>

// lib includes
#include <openssl/rand.h>

// local includes
#include "direct_video.h"
#include "utility.h"
#include "uuid.h"

namespace direct_video {
  namespace {
    std::mutex offers_mutex;  ///< Guards offers.
    std::map<std::string, std::weak_ptr<channel_t>, std::less<>> offers;  ///< Unclaimed channels by token.
  }  // namespace

  channel_t::channel_t(std::size_t max_queued_bytes):
      max_queued_bytes_ {max_queued_bytes} {
  }

  bool channel_t::begin_frame(bool idr) {
    std::lock_guard lock {mutex_};
    if (idr) {
      waiting_for_idr_ = false;
    }
    return !closed_ && !waiting_for_idr_;
  }

  push_e channel_t::push(std::string batch) {
    std::lock_guard lock {mutex_};
    if (closed_ || waiting_for_idr_) {
      return push_e::dropped;
    }
    if (queued_bytes_ + in_flight_bytes_ + batch.size() > max_queued_bytes_) {
      // The frames in the queue are late already. Restart from an IDR frame instead of adding delay.
      queue_.clear();
      queued_bytes_ = 0;
      waiting_for_idr_ = true;
      return push_e::overflow;
    }
    queued_bytes_ += batch.size();
    queue_.push_back(std::move(batch));
    if (wake_) {
      wake_();
    }
    return push_e::queued;
  }

  std::optional<std::string> channel_t::pop() {
    std::lock_guard lock {mutex_};
    if (queue_.empty()) {
      return std::nullopt;
    }
    auto batch = std::move(queue_.front());
    queue_.pop_front();
    queued_bytes_ -= batch.size();
    in_flight_bytes_ = batch.size();
    return batch;
  }

  void channel_t::sent() {
    std::lock_guard lock {mutex_};
    in_flight_bytes_ = 0;
  }

  void channel_t::on_wake(std::function<void()> wake) {
    std::lock_guard lock {mutex_};
    wake_ = std::move(wake);
  }

  void channel_t::reader_started() {
    std::lock_guard lock {mutex_};
    reader_started_ = true;
    changed_.notify_all();
  }

  bool channel_t::wait_for_reader(std::chrono::milliseconds timeout) {
    std::unique_lock lock {mutex_};
    changed_.wait_for(lock, timeout, [this] {
      return closed_ || reader_started_;
    });
    return reader_started_ && !closed_;
  }

  bool channel_t::claimed() const {
    std::lock_guard lock {mutex_};
    return claimed_;
  }

  bool channel_t::active() const {
    std::lock_guard lock {mutex_};
    return !closed_;
  }

  void channel_t::close() {
    std::lock_guard lock {mutex_};
    closed_ = true;
    queue_.clear();
    queued_bytes_ = 0;
    changed_.notify_all();
    if (auto wake = std::exchange(wake_, nullptr)) {
      wake();
    }
  }

  offer_t offer() {
    // The token stands in for a UDP address that only this client knows, so it needs a cryptographic source.
    uuid_util::uuid_t token;
    if (RAND_bytes(token.b8.data(), static_cast<int>(token.b8.size())) != 1) {
      throw std::runtime_error("No random data for a video channel token");
    }

    offer_t result {token.string(), std::make_shared<channel_t>()};
    std::lock_guard lock {offers_mutex};
    std::erase_if(offers, [](const auto &entry) {
      return entry.second.expired();
    });
    offers.emplace(result.token, result.channel);
    return result;
  }

  std::shared_ptr<channel_t> claim(std::string_view token) {
    std::shared_ptr<channel_t> channel;
    {
      std::lock_guard lock {offers_mutex};
      const auto entry = offers.find(token);
      if (entry == offers.end()) {
        return nullptr;
      }
      channel = entry->second.lock();
      offers.erase(entry);
    }
    if (!channel) {
      return nullptr;
    }
    {
      std::lock_guard lock {channel->mutex_};
      if (channel->closed_) {
        return nullptr;
      }
      channel->claimed_ = true;
    }

    // Close the channel when the launch expires or the stream ends, whichever released it last.
    auto *raw = channel.get();
    return {raw, [channel = std::move(channel)](channel_t *) {
              channel->close();
            }};
  }

  bool append_datagram(std::string &batch, std::string_view prefix, std::string_view payload) {
    const auto size = prefix.size() + payload.size();
    if (size == 0 || size > MAX_DATAGRAM_SIZE) {
      return false;
    }
    batch.push_back(static_cast<char>(size >> 8));
    batch.push_back(static_cast<char>(size & 0xFF));
    batch.append(prefix);
    batch.append(payload);
    return true;
  }
}  // namespace direct_video
