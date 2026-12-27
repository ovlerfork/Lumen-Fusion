/**
 * @file src/platform/macos/usb_tunnel.cpp
 * @brief Definitions for GameStream connections over a USB cable.
 *
 * The protocol was defined by VoidLink and Foundation Sunshine (GPL-3.0),
 * https://github.com/AlkaidLab/foundation-sunshine, whose Windows implementation served as the reference.
 */
// standard includes
#include <algorithm>
#include <charconv>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

// lib includes
#include <boost/asio.hpp>
#include <boost/asio/experimental/awaitable_operators.hpp>
#include <boost/property_tree/ptree.hpp>
#include <boost/property_tree/xml_parser.hpp>
#include <nlohmann/json.hpp>

// local includes
#include "src/direct_video.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/utility.h"
#include "src/uuid.h"
#include "usb_tunnel.h"

using namespace std::literals;

namespace usb_tunnel {
  namespace {
    namespace asio = boost::asio;
    namespace pt = boost::property_tree;
    using asio::awaitable;
    using asio::use_awaitable;
    using asio::experimental::awaitable_operators::operator&&;
    using asio::ip::tcp;
    using asio::ip::udp;
    using boost::system::error_code;
    using mux_socket_t = asio::local::stream_protocol::socket;

    constexpr std::size_t MUX_HEADER_SIZE = 16;  ///< Size, version, type and tag, each 32-bit little-endian.
    constexpr std::size_t MAX_MUX_MESSAGE = 1024 * 1024;  ///< Largest usbmuxd message accepted.
    constexpr std::uint32_t MUX_VERSION = 1;  ///< Protocol version with property list messages.
    constexpr std::uint32_t MUX_PLIST = 8;  ///< Message type of property lists.
    constexpr std::size_t MAX_HEADER = 8192;  ///< Largest JSON header the client accepts.
    constexpr std::size_t MAX_COMMAND = 32;  ///< Longest line the client may send on the control connection.
    constexpr std::size_t MAX_CHANNELS = 32;  ///< Concurrent connections per device, as in the client.
    constexpr std::size_t MAX_DEVICES = 8;  ///< Devices served at the same time.
    constexpr std::size_t RELAY_BUFFER = 64 * 1024;  ///< Bytes read at once from a TCP connection.
    constexpr int USB_SEND_BUFFER = 256 * 1024;  ///< Send buffer of usbmuxd connections. The system default is 8 KiB.
    constexpr unsigned VIDEO_PORT_SERVICE = 3;  ///< Service index of the video UDP port, which the client does not use.
    constexpr unsigned DIRECT_VIDEO_SERVICE = 7;  ///< Service index of the direct video channel.

    constexpr auto SETUP_TIMEOUT = 5s;  ///< Limit for each setup step. The client gives up after 5 seconds.
    constexpr auto VIDEO_START_TIMEOUT = 120s;  ///< Limit for the time between offering and reading a video channel.
    constexpr auto VIDEO_STALL_TIMEOUT = 30s;  ///< Limit for writing one batch of video.

    /**
     * @brief Run an operation with a time limit.
     *
     * @param operation Operation to run.
     * @param timeout Time limit.
     * @return Result of the operation. Throws `operation_aborted` after the time limit.
     */
    template<class T>
    awaitable<T> within(awaitable<T> operation, std::chrono::steady_clock::duration timeout) {
      co_return co_await asio::co_spawn(co_await asio::this_coro::executor, std::move(operation), asio::cancel_after(timeout, use_awaitable));
    }

    /**
     * @brief Find a value in a property list dictionary.
     *
     * @param dict Parsed `dict` element.
     * @param name Key to find.
     * @return Value element, or null.
     */
    const pt::ptree *find_value(const pt::ptree &dict, std::string_view name) {
      for (auto it = dict.begin(); it != dict.end(); ++it) {
        if (it->first == "key" && it->second.data() == name) {
          return ++it == dict.end() ? nullptr : &it->second;
        }
      }
      return nullptr;
    }

    /**
     * @brief Read an unsigned integer from a property list dictionary.
     *
     * @param dict Parsed `dict` element.
     * @param name Key to find.
     * @return Value, or nothing when it is missing or not a number.
     */
    std::optional<unsigned> find_number(const pt::ptree &dict, std::string_view name) {
      const auto *value = find_value(dict, name);
      const auto number = value ? value->get_value_optional<unsigned>() : boost::none;
      return number ? std::optional {*number} : std::nullopt;
    }

    /**
     * @brief Send a request to usbmuxd.
     *
     * @param socket Connection to usbmuxd.
     * @param type Request name.
     * @param arguments Further dictionary entries as XML.
     */
    awaitable<void> send_mux_request(mux_socket_t &socket, std::string_view type, std::string_view arguments = {}) {
      const auto body = std::format(
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?><plist version=\"1.0\"><dict>"
        "<key>MessageType</key><string>{}</string>"
        "<key>ProgName</key><string>Sunshine</string>"
        "<key>ClientVersionString</key><string>Sunshine</string>"
        "<key>kLibUSBMuxVersion</key><integer>3</integer>{}</dict></plist>",
        type,
        arguments
      );
      const std::array<std::uint32_t, 4> header {
        util::endian::little(static_cast<std::uint32_t>(MUX_HEADER_SIZE + body.size())),
        util::endian::little(MUX_VERSION),
        util::endian::little(MUX_PLIST),
        util::endian::little(1U),
      };
      const std::array<asio::const_buffer, 2> buffers {asio::buffer(header), asio::buffer(body)};
      co_await asio::async_write(socket, buffers, use_awaitable);
    }

    /**
     * @brief Receive one message from usbmuxd.
     *
     * @param socket Connection to usbmuxd.
     * @return Top-level dictionary.
     */
    awaitable<pt::ptree> receive_mux_message(mux_socket_t &socket) {
      std::array<std::uint32_t, 4> header;
      co_await asio::async_read(socket, asio::buffer(header), use_awaitable);
      const std::size_t size = util::endian::little(header[0]);
      if (size < MUX_HEADER_SIZE || size > MAX_MUX_MESSAGE || util::endian::little(header[2]) != MUX_PLIST) {
        throw std::runtime_error("unexpected message from usbmuxd");
      }
      std::string body(size - MUX_HEADER_SIZE, '\0');
      co_await asio::async_read(socket, asio::buffer(body), use_awaitable);

      std::istringstream input {std::move(body)};
      pt::ptree document;
      pt::read_xml(input, document, pt::xml_parser::trim_whitespace);
      co_return std::move(document.get_child("plist.dict"));
    }

    /**
     * @brief Connect to usbmuxd and send a request that it answers with a result code.
     *
     * @param socket Unconnected socket. It is ready for use after a successful request.
     * @param path Unix socket of usbmuxd.
     * @param type Request name.
     * @param arguments Further dictionary entries as XML.
     */
    awaitable<void> open_mux(mux_socket_t &socket, const std::string &path, std::string_view type, std::string arguments = {}) {
      co_await socket.async_connect({path}, use_awaitable);
      error_code ignored;
      socket.set_option(asio::socket_base::send_buffer_size {USB_SEND_BUFFER}, ignored);
      co_await send_mux_request(socket, type, arguments);
      const auto reply = co_await receive_mux_message(socket);
      if (const auto number = find_number(reply, "Number"); number != 0U) {
        throw std::runtime_error(std::format("usbmuxd refused {} with result {}", type, number ? std::to_string(*number) : "missing"));
      }
    }

    /**
     * @brief Send the JSON header that starts every connection to the app.
     *
     * @param socket Connection to the app.
     * @param header Header contents.
     */
    awaitable<void> send_header(mux_socket_t &socket, nlohmann::json header) {
      const auto text = header.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
      if (text.size() > MAX_HEADER) {
        throw std::length_error("tunnel header too long");
      }
      const std::array size {static_cast<char>(text.size() >> 8), static_cast<char>(text.size() & 0xFF)};
      const std::array<asio::const_buffer, 2> buffers {asio::buffer(size), asio::buffer(text)};
      co_await asio::async_write(socket, buffers, use_awaitable);
    }

    /**
     * @brief Copy one direction of a TCP connection, then pass on the end of the stream.
     *
     * @param from Source.
     * @param to Destination.
     */
    template<class From, class To>
    awaitable<void> relay_stream(From &from, To &to) {
      std::vector<char> buffer(RELAY_BUFFER);
      for (;;) {
        const auto [error, size] = co_await from.async_read_some(asio::buffer(buffer), asio::as_tuple(use_awaitable));
        if (error == asio::error::eof) {
          error_code ignored;
          to.shutdown(asio::socket_base::shutdown_send, ignored);
          co_return;
        }
        if (error) {
          throw boost::system::system_error(error);
        }
        co_await asio::async_write(to, asio::buffer(buffer.data(), size), use_awaitable);
      }
    }

    /**
     * @brief Check for errors that lose one datagram but leave a UDP socket usable.
     *
     * @param error Result of a send or receive operation.
     * @return True when the relay can continue. The service may not have bound its port yet.
     */
    bool is_datagram_loss(const error_code &error) {
      return error == asio::error::connection_refused || error == asio::error::message_size || error == asio::error::no_buffer_space;
    }

    /**
     * @brief Send length-prefixed datagrams from the app to a local service.
     *
     * @param usb Connection to the app.
     * @param local Socket connected to the service.
     */
    awaitable<void> relay_datagrams_in(mux_socket_t &usb, udp::socket &local) {
      std::vector<char> datagram(direct_video::MAX_DATAGRAM_SIZE);
      for (;;) {
        std::array<unsigned char, 2> length;
        co_await asio::async_read(usb, asio::buffer(length), use_awaitable);
        const auto size = static_cast<std::size_t>(length[0] << 8 | length[1]);
        if (size > datagram.size()) {
          throw std::length_error("datagram too large");
        }
        co_await asio::async_read(usb, asio::buffer(datagram.data(), size), use_awaitable);
        const auto [error, sent] = co_await local.async_send(asio::buffer(datagram.data(), size), asio::as_tuple(use_awaitable));
        if (error && !is_datagram_loss(error)) {
          throw boost::system::system_error(error);
        }
      }
    }

    /**
     * @brief Send datagrams from a local service to the app with their length.
     *
     * @param usb Connection to the app.
     * @param local Socket connected to the service.
     */
    awaitable<void> relay_datagrams_out(mux_socket_t &usb, udp::socket &local) {
      std::vector<char> datagram(direct_video::MAX_DATAGRAM_SIZE);
      for (;;) {
        const auto [error, size] = co_await local.async_receive(asio::buffer(datagram), asio::as_tuple(use_awaitable));
        if (error) {
          if (is_datagram_loss(error)) {
            continue;
          }
          throw boost::system::system_error(error);
        }
        const std::array length {static_cast<char>(size >> 8), static_cast<char>(size & 0xFF)};
        const std::array<asio::const_buffer, 2> buffers {asio::buffer(length), asio::buffer(datagram.data(), size)};
        co_await asio::async_write(usb, buffers, use_awaitable);
      }
    }

    /**
     * @brief Wait until the client reads video, then until it ends the connection.
     *
     * @param usb Connection to the app.
     * @param channel Channel offered on this connection.
     */
    awaitable<void> watch_video_reader(mux_socket_t &usb, direct_video::channel_t &channel) {
      char byte;
      co_await asio::async_read(usb, asio::buffer(&byte, 1), asio::cancel_after(VIDEO_START_TIMEOUT, use_awaitable));
      if (byte != 'V' || !channel.claimed()) {
        throw std::runtime_error("unexpected start of the video channel");
      }
      channel.reader_started();
      co_await asio::async_read(usb, asio::buffer(&byte, 1), use_awaitable);
      throw std::runtime_error("unexpected data on the video channel");
    }

    /**
     * @brief Write queued video until the channel closes.
     *
     * @param usb Connection to the app.
     * @param channel Channel offered on this connection.
     * @param wake Timer that is cancelled when the channel changes.
     */
    awaitable<void> write_video(mux_socket_t &usb, direct_video::channel_t &channel, asio::steady_timer &wake) {
      while (channel.active()) {
        if (const auto batch = channel.pop()) {
          co_await asio::async_write(usb, asio::buffer(*batch), asio::cancel_after(VIDEO_STALL_TIMEOUT, use_awaitable));
          channel.sent();
        } else {
          // A wake-up is posted to this thread, so it cannot run between pop() and the wait.
          co_await wake.async_wait(asio::as_tuple(use_awaitable));
        }
      }
      throw std::runtime_error("the stream ended");
    }

    /**
     * @brief Describe why a connection ended.
     *
     * @param error Exception that ended it, or null.
     * @return Text for the log.
     */
    std::string describe(const std::exception_ptr &error) {
      try {
        if (error) {
          std::rethrow_exception(error);
        }
        return "finished";
      } catch (const asio::multiple_exceptions &e) {
        // The second exception only reports that the other direction was cancelled.
        return describe(e.first_exception());
      } catch (const boost::system::system_error &e) {
        return e.code().message();
      } catch (const std::exception &e) {
        return e.what();
      }
    }

    /**
     * @brief Connection request from the app.
     */
    struct open_command_t {
      std::uint32_t id;  ///< Nonzero identifier chosen by the app.
      unsigned service;  ///< Index of the requested service.
    };

    /**
     * @brief Parse a line from the control connection.
     *
     * @param line Line without its terminator.
     * @return Request, or nothing when the line is malformed.
     */
    std::optional<open_command_t> parse_command(std::string_view line) {
      constexpr auto prefix = "OPEN "sv;
      if (!line.starts_with(prefix)) {
        return std::nullopt;
      }
      open_command_t command {};
      const auto *end = line.data() + line.size();
      const auto id = std::from_chars(line.data() + prefix.size(), end, command.id);
      if (id.ec != std::errc {} || command.id == 0 || id.ptr == end || *id.ptr != ' ') {
        return std::nullopt;
      }
      const auto service = std::from_chars(id.ptr + 1, end, command.service);
      if (service.ec != std::errc {} || service.ptr != end || command.service > DIRECT_VIDEO_SERVICE || command.service == VIDEO_PORT_SERVICE) {
        return std::nullopt;
      }
      return command;
    }

    /**
     * @brief One offer accepted by the app and the connections opened for it.
     */
    struct session_t {
      unsigned device;  ///< Device number assigned by usbmuxd.
      std::string id;  ///< Session UUID sent with every connection.
      std::map<std::uint32_t, std::shared_ptr<asio::cancellation_signal>> channels;  ///< Open connections by identifier.
    };
  }  // namespace

  /**
   * @brief Tunnel state. Everything except construction and destruction runs on the worker thread.
   */
  class tunnel_t::impl_t {
  public:
    /**
     * @brief Start the worker thread.
     *
     * @param config Validated settings.
     */
    explicit impl_t(config_t config):
        config_ {std::move(config)} {
      asio::co_spawn(io_, watch_devices(), asio::bind_cancellation_slot(stop_.slot(), asio::detached));
      thread_ = std::thread {[this] {
        platf::set_thread_name("usb_tunnel");
        platf::adjust_thread_priority(platf::thread_priority_e::high);
        io_.run();
      }};
    }

    /**
     * @brief Cancel all operations and wait until they have ended.
     */
    ~impl_t() {
      asio::post(io_, [this] {
        stop_.emit(asio::cancellation_type::terminal);
      });
      thread_.join();
    }

    impl_t(const impl_t &) = delete;
    impl_t &operator=(const impl_t &) = delete;

  private:
    /**
     * @brief Follow attach and detach events until cancelled.
     */
    awaitable<void> watch_devices() {
      const auto cleanup = util::fail_guard([this] {
        detach_all();
      });
      std::string last_error;
      for (;;) {
        std::exception_ptr failure;
        try {
          mux_socket_t mux {io_};
          co_await within(open_mux(mux, config_.mux_path, "Listen"), SETUP_TIMEOUT);
          BOOST_LOG(debug) << "USB streaming: waiting for devices"sv;
          last_error.clear();
          for (;;) {
            handle_event(co_await receive_mux_message(mux));
          }
        } catch (const std::exception &) {
          failure = std::current_exception();
        }
        if ((co_await asio::this_coro::cancellation_state).cancelled() != asio::cancellation_type::none) {
          co_return;
        }
        // Report a lasting problem once.
        if (auto error = describe(failure); last_error != error) {
          BOOST_LOG(warning) << "USB streaming: device discovery failed: "sv << error;
          last_error = std::move(error);
        }
        // Device numbers are only valid for the lifetime of this connection.
        detach_all();
        co_await pause();
      }
    }

    /**
     * @brief Start or stop serving a device.
     *
     * @param event Message from usbmuxd.
     */
    void handle_event(const pt::ptree &event) {
      const auto *type = find_value(event, "MessageType");
      const auto device = find_number(event, "DeviceID");
      if (!type || !device) {
        return;
      }

      if (type->data() == "Detached") {
        if (const auto entry = devices_.find(*device); entry != devices_.end()) {
          BOOST_LOG(debug) << "USB streaming: device "sv << *device << " detached"sv;
          entry->second->emit(asio::cancellation_type::terminal);
          devices_.erase(entry);
        }
        return;
      }

      // Paired devices also appear when they are reachable over Wi-Fi, where the normal network path applies.
      const auto *properties = find_value(event, "Properties");
      const auto *connection = properties ? find_value(*properties, "ConnectionType") : nullptr;
      if (type->data() != "Attached" || !connection || connection->data() != "USB" || devices_.contains(*device)) {
        return;
      }
      if (devices_.size() >= MAX_DEVICES) {
        BOOST_LOG(warning) << "USB streaming: too many devices, ignoring device "sv << *device;
        return;
      }
      BOOST_LOG(debug) << "USB streaming: device "sv << *device << " attached"sv;
      const auto signal = std::make_shared<asio::cancellation_signal>();
      devices_.emplace(*device, signal);
      // The handler keeps the signal alive until the coroutine has ended.
      asio::co_spawn(io_, serve_device(*device), asio::bind_cancellation_slot(signal->slot(), [this, signal](const std::exception_ptr &) {
                       release(signal);
                     }));
    }

    /**
     * @brief Stop serving all devices.
     */
    void detach_all() {
      for (const auto &[device, signal] : std::exchange(devices_, {})) {
        signal->emit(asio::cancellation_type::terminal);
      }
    }

    /**
     * @brief Destroy a cancellation signal after its operation's handler has returned.
     *
     * @param signal Signal to destroy.
     */
    void release(std::shared_ptr<asio::cancellation_signal> signal) {
      asio::post(io_, [signal = std::move(signal)] {
      });
    }

    /**
     * @brief Wait before trying again.
     */
    awaitable<void> pause() {
      asio::steady_timer timer {io_, config_.retry_delay};
      co_await timer.async_wait(use_awaitable);
    }

    /**
     * @brief Offer this host to a device until cancelled.
     *
     * @param device Device number.
     */
    awaitable<void> serve_device(unsigned device) {
      for (;;) {
        try {
          co_await run_session(device);
        } catch (const std::exception &) {
          // This is the normal state while the app is not running.
          BOOST_LOG(verbose) << "USB streaming: device "sv << device << ": "sv << describe(std::current_exception());
        }
        co_await pause();
      }
    }

    /**
     * @brief Offer this host once and answer connection requests until the app disconnects.
     *
     * @param device Device number.
     */
    awaitable<void> run_session(unsigned device) {
      const auto session = std::make_shared<session_t>(device, uuid_util::uuid_t::generate().string());
      const auto cleanup = util::fail_guard([&session] {
        for (const auto &[id, signal] : session->channels) {
          signal->emit(asio::cancellation_type::terminal);
        }
      });

      mux_socket_t control {io_};
      co_await within(connect_app(control, session->device), SETUP_TIMEOUT);
      const nlohmann::json offer {
        {"type", "offer"},
        {"session", session->id},
        {"hostId", config_.host_id},
        {"hostName", config_.host_name},
        {"ports", config_.ports},
        {"directVideo", true},
      };
      co_await within(send_header(control, offer), SETUP_TIMEOUT);
      BOOST_LOG(debug) << "USB streaming: offered this host to device "sv << session->device;

      // The app closes the tunnel if anything else is sent on this connection.
      std::string line;
      for (;;) {
        const auto size = co_await asio::async_read_until(control, asio::dynamic_buffer(line, MAX_COMMAND + 1), '\n', use_awaitable);
        const auto command = parse_command(std::string_view {line}.substr(0, size - 1));
        if (!command) {
          throw std::runtime_error("malformed request from the app");
        }
        line.erase(0, size);
        open_channel(session, *command);
      }
    }

    /**
     * @brief Connect to the app on a device.
     *
     * @param socket Unconnected socket. It leads to the app afterwards.
     * @param device Device number.
     */
    awaitable<void> connect_app(mux_socket_t &socket, unsigned device) {
      // usbmuxd expects the port in network byte order.
      constexpr auto port = static_cast<std::uint16_t>(APP_PORT << 8 | APP_PORT >> 8);
      return open_mux(socket, config_.mux_path, "Connect", std::format("<key>DeviceID</key><integer>{}</integer><key>PortNumber</key><integer>{}</integer>", device, port));
    }

    /**
     * @brief Start relaying a connection requested by the app.
     *
     * @param session Session of the request.
     * @param command Request.
     */
    void open_channel(const std::shared_ptr<session_t> &session, open_command_t command) {
      if (session->channels.size() >= MAX_CHANNELS || session->channels.contains(command.id)) {
        BOOST_LOG(debug) << "USB streaming: ignoring request "sv << command.id << ", its number is in use or there are too many connections"sv;
        return;
      }
      const auto signal = std::make_shared<asio::cancellation_signal>();
      session->channels.emplace(command.id, signal);
      auto channel = command.service == DIRECT_VIDEO_SERVICE ? run_video(session, command.id) : run_relay(session, command);
      asio::co_spawn(io_, std::move(channel), asio::bind_cancellation_slot(signal->slot(), [this, session, signal, command](const std::exception_ptr &error) {
                       BOOST_LOG(debug) << "USB streaming: connection "sv << command.id << " to service "sv << command.service << " ended: "sv << describe(error);
                       session->channels.erase(command.id);
                       release(signal);
                     }));
    }

    /**
     * @brief Relay one connection to a local service.
     *
     * @param session Session of the request.
     * @param command Request with a service that has a port.
     */
    awaitable<void> run_relay(std::shared_ptr<session_t> session, open_command_t command) {
      const nlohmann::json header {{"type", "channel"}, {"session", session->id}, {"id", command.id}};
      const auto port = config_.ports.at(command.service);
      if (command.service < VIDEO_PORT_SERVICE) {
        tcp::socket local {io_};
        co_await local.async_connect({config_.address, port}, asio::cancel_after(SETUP_TIMEOUT, use_awaitable));
        local.set_option(tcp::no_delay {true});
        mux_socket_t usb {io_};
        co_await within(connect_app(usb, session->device), SETUP_TIMEOUT);
        co_await within(send_header(usb, header), SETUP_TIMEOUT);
        co_await (relay_stream(usb, local) && relay_stream(local, usb));
      } else {
        udp::socket local {io_};
        local.connect({config_.address, port});
        error_code ignored;
        local.set_option(asio::socket_base::send_buffer_size {USB_SEND_BUFFER}, ignored);
        mux_socket_t usb {io_};
        co_await within(connect_app(usb, session->device), SETUP_TIMEOUT);
        co_await within(send_header(usb, header), SETUP_TIMEOUT);
        co_await (relay_datagrams_in(usb, local) && relay_datagrams_out(usb, local));
      }
    }

    /**
     * @brief Offer a direct video channel and write the claimed stream to it.
     *
     * @param session Session of the request.
     * @param id Identifier of the request.
     */
    awaitable<void> run_video(std::shared_ptr<session_t> session, std::uint32_t id) {
      // Declared before the channel so that a channel can no longer be claimed once its connection closes.
      mux_socket_t usb {io_};
      const auto [token, channel] = direct_video::offer();
      const auto cleanup = util::fail_guard([&channel] {
        channel->close();
      });
      const auto wake = std::make_shared<asio::steady_timer>(io_, asio::steady_timer::time_point::max());
      channel->on_wake([this, weak_wake = std::weak_ptr {wake}] {
        asio::post(io_, [weak_wake] {
          if (const auto timer = weak_wake.lock()) {
            timer->cancel();
          }
        });
      });

      co_await within(connect_app(usb, session->device), SETUP_TIMEOUT);
      co_await within(send_header(usb, {{"type", "video"}, {"session", session->id}, {"id", id}, {"token", token}}), SETUP_TIMEOUT);
      co_await (watch_video_reader(usb, *channel) && write_video(usb, *channel, *wake));
    }

    const config_t config_;  ///< Tunnel settings.
    asio::io_context io_;  ///< Runs all connections on one thread.
    asio::cancellation_signal stop_;  ///< Ends watch_devices().
    std::map<unsigned, std::shared_ptr<asio::cancellation_signal>> devices_;  ///< Attached USB devices by number.
    std::thread thread_;  ///< Worker thread.
  };

  std::optional<asio::ip::address> loopback_address(const std::string &bind_address) {
    error_code error;
    const auto address = asio::ip::make_address(bind_address, error);
    if (error) {
      return std::nullopt;
    }
    if (address.is_loopback()) {
      return address;
    }
    if (!address.is_unspecified()) {
      return std::nullopt;
    }
    return address.is_v4() ? asio::ip::address {asio::ip::address_v4::loopback()} : asio::ip::address {asio::ip::address_v6::loopback()};
  }

  tunnel_t::tunnel_t(config_t config) {
    // The client silently rejects offers that break these rules.
    static const std::regex uuid {"[0-9a-fA-F]{8}(-[0-9a-fA-F]{4}){3}-[0-9a-fA-F]{12}"};
    if (!std::regex_match(config.host_id, uuid)) {
      throw std::invalid_argument("the host's unique ID is not a UUID");
    }
    // TCP and UDP services may share a number.
    const std::set tcp_ports(config.ports.begin(), config.ports.begin() + VIDEO_PORT_SERVICE);
    const std::set udp_ports(config.ports.begin() + VIDEO_PORT_SERVICE, config.ports.end());
    if (std::ranges::contains(config.ports, 0) || std::ranges::contains(config.ports, APP_PORT) || tcp_ports.size() + udp_ports.size() != config.ports.size()) {
      throw std::invalid_argument("the configured ports cannot be used over USB");
    }
    if (!config.address.is_loopback()) {
      throw std::invalid_argument("the servers must be reached over loopback");
    }
    impl_ = std::make_unique<impl_t>(std::move(config));
  }

  tunnel_t::~tunnel_t() = default;
}  // namespace usb_tunnel
