/**
 * @file tests/unit/platform/macos/test_usb_tunnel.mm
 * @brief Test src/platform/macos/usb_tunnel.* against a fake usbmuxd and a fake VoidLink app.
 */
// test includes
#include "../../../tests_common.h"

// standard includes
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <format>
#include <map>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <vector>

// platform includes
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

// lib includes
#include <nlohmann/json.hpp>

// local includes
#include <src/direct_video.h>
#include <src/platform/macos/usb_tunnel.h>
#include <src/uuid.h>

using namespace std::literals;
namespace fs = std::filesystem;

namespace {
  constexpr auto PATIENCE = 5s;  ///< Time after which a test gives up waiting.
  constexpr auto QUIET = 150ms;  ///< Time during which nothing may happen.

  /**
   * @brief Owned socket with blocking helpers that never wait longer than PATIENCE.
   */
  class socket_t {
  public:
    explicit socket_t(int fd):
        fd_ {fd} {
      const timeval timeout {std::chrono::seconds {PATIENCE}.count(), 0};
      setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
      setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
      const int on = 1;
      setsockopt(fd_, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
    }

    ~socket_t() {
      ::close(fd_);
    }

    socket_t(const socket_t &) = delete;
    socket_t &operator=(const socket_t &) = delete;

    int fd() const {
      return fd_;
    }

    bool write(std::string_view data) const {
      while (!data.empty()) {
        const auto count = ::send(fd_, data.data(), data.size(), 0);
        if (count <= 0) {
          return false;
        }
        data.remove_prefix(count);
      }
      return true;
    }

    /**
     * @brief Write in pieces of one byte, which forces partial reads.
     */
    bool dribble(std::string_view data) const {
      return std::ranges::all_of(data, [this](const char &byte) {
        std::this_thread::sleep_for(100us);
        return write({&byte, 1});
      });
    }

    /**
     * @brief Read exactly `size` bytes, or fewer when the stream ends or the wait times out.
     */
    std::string read(std::size_t size) const {
      std::string data(size, '\0');
      std::size_t done = 0;
      while (done < size) {
        const auto count = ::recv(fd_, data.data() + done, size - done, 0);
        if (count <= 0) {
          break;
        }
        done += count;
      }
      data.resize(done);
      return data;
    }

    std::string read_datagram() const {
      std::string data(65536, '\0');
      const auto count = ::recv(fd_, data.data(), data.size(), 0);
      data.resize(std::max<ssize_t>(count, 0));
      return data;
    }

    /**
     * @brief Read one 16-bit big-endian length and that many bytes.
     */
    std::string read_framed() const {
      const auto length = read(2);
      return length.size() == 2 ? read(static_cast<unsigned char>(length[0]) << 8 | static_cast<unsigned char>(length[1])) : ""s;
    }

    /**
     * @brief Wait for the peer to close or reset the connection, discarding data.
     */
    bool closed() const {
      std::array<char, 4096> buffer;
      for (;;) {
        const auto count = ::recv(fd_, buffer.data(), buffer.size(), 0);
        if (count <= 0) {
          return count == 0 || (errno != EAGAIN && errno != EWOULDBLOCK);
        }
      }
    }

    /**
     * @brief Check that neither data nor the end of the stream arrives.
     */
    bool quiet() const {
      pollfd item {fd_, POLLIN, 0};
      return ::poll(&item, 1, std::chrono::milliseconds {QUIET}.count()) == 0;
    }

  private:
    int fd_;
  };

  using socket_p = std::shared_ptr<socket_t>;

  std::string le32(std::uint32_t value) {
    std::string bytes;
    for (int shift = 0; shift < 32; shift += 8) {
      bytes.push_back(static_cast<char>(value >> shift));
    }
    return bytes;
  }

  std::string mux_message(std::string_view dict, std::uint32_t tag = 0) {
    const auto body = std::format(R"(<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
{}
</dict>
</plist>
)",
                                  dict);
    return le32(16 + body.size()) + le32(1) + le32(8) + le32(tag) + body;
  }

  std::string mux_result(int number) {
    return mux_message(std::format("<key>MessageType</key><string>Result</string><key>Number</key><integer>{}</integer>", number), 1);
  }

  std::string attached(int device, std::string_view connection = "USB") {
    return mux_message(std::format(
      "<key>MessageType</key><string>Attached</string><key>DeviceID</key><integer>{0}</integer>"
      "<key>Properties</key><dict><key>ConnectionType</key><string>{1}</string><key>DeviceID</key><integer>{0}</integer>"
      "<key>SerialNumber</key><string>TEST</string></dict>",
      device,
      connection
    ));
  }

  std::string detached(int device) {
    return mux_message(std::format("<key>MessageType</key><string>Detached</string><key>DeviceID</key><integer>{}</integer>", device));
  }

  /**
   * @brief Queue of sockets handed from the fake server to the test.
   */
  class socket_queue_t {
  public:
    void push(socket_p socket) {
      std::lock_guard lock {mutex_};
      sockets_.push_back(std::move(socket));
      changed_.notify_all();
    }

    socket_p pop(std::chrono::milliseconds timeout = PATIENCE) {
      std::unique_lock lock {mutex_};
      if (!changed_.wait_for(lock, timeout, [this] {
            return !sockets_.empty();
          })) {
        return nullptr;
      }
      auto socket = std::move(sockets_.front());
      sockets_.pop_front();
      return socket;
    }

  private:
    std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<socket_p> sockets_;
  };

  /**
   * @brief Unix socket server that speaks the usbmuxd protocol.
   */
  class fake_usbmuxd_t {
  public:
    explicit fake_usbmuxd_t(const fs::path &path) {
      sockaddr_un address {};
      address.sun_family = AF_UNIX;
      strlcpy(address.sun_path, path.c_str(), sizeof(address.sun_path));
      listener_ = ::socket(AF_UNIX, SOCK_STREAM, 0);
      EXPECT_EQ(::bind(listener_, reinterpret_cast<sockaddr *>(&address), sizeof(address)), 0) << path;
      EXPECT_EQ(::listen(listener_, 64), 0);
      thread_ = std::thread {[this] {
        while (!stop_) {
          pollfd item {listener_, POLLIN, 0};
          if (::poll(&item, 1, 10) == 1) {
            if (const int fd = ::accept(listener_, nullptr, nullptr); fd >= 0) {
              serve(std::make_shared<socket_t>(fd));
            }
          }
        }
      }};
    }

    ~fake_usbmuxd_t() {
      stop_ = true;
      thread_.join();
      ::close(listener_);
    }

    std::atomic_bool app_running {true};  ///< Whether Connect succeeds.
    std::atomic_bool dribble {false};  ///< Whether replies arrive byte by byte.
    std::atomic_int refused {0};  ///< Refused Connect requests.
    std::atomic_int malformed {0};  ///< Requests that differ from the protocol.
    socket_queue_t listeners;  ///< Connections that asked for device events.
    socket_queue_t connections;  ///< Connections to the app.

  private:
    void serve(const socket_p &socket) {
      const auto header = socket->read(16);
      if (header.empty()) {
        return;  // The tunnel stopped before it sent its request.
      }
      std::uint32_t size = 0;
      for (int i = 3; i >= 0 && header.size() == 16; --i) {
        size = size << 8 | static_cast<unsigned char>(header[i]);
      }
      if (size < 16 || size > 65536 || header.substr(4) != le32(1) + le32(8) + le32(1)) {
        ++malformed;
        return;
      }
      const auto body = socket->read(size - 16);
      const auto reply = [&](int number) {
        const auto message = mux_result(number);
        return dribble ? socket->dribble(message) : socket->write(message);
      };
      if (body.contains("<string>Listen</string>")) {
        reply(0);
        listeners.push(socket);
      } else if (body.contains("<string>Connect</string>") && body.contains("<key>PortNumber</key><integer>31139</integer>")) {
        if (app_running) {
          reply(0);
          connections.push(socket);
        } else {
          ++refused;
          reply(3);
        }
      } else {
        ++malformed;
      }
    }

    int listener_;
    std::atomic_bool stop_ {false};
    std::thread thread_;
  };

  /**
   * @brief Local TCP or UDP endpoint in place of a GameStream service.
   */
  class service_t {
  public:
    explicit service_t(int type):
        type_ {type},
        socket_ {std::make_unique<socket_t>(::socket(AF_INET, type, 0))} {
      sockaddr_in address {};
      address.sin_family = AF_INET;
      address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      EXPECT_EQ(::bind(socket_->fd(), reinterpret_cast<sockaddr *>(&address), sizeof(address)), 0);
      if (type == SOCK_STREAM) {
        EXPECT_EQ(::listen(socket_->fd(), 64), 0);
      }
      socklen_t size = sizeof(address);
      getsockname(socket_->fd(), reinterpret_cast<sockaddr *>(&address), &size);
      port = ntohs(address.sin_port);
    }

    socket_p accept(std::chrono::milliseconds timeout = PATIENCE) const {
      pollfd item {socket_->fd(), POLLIN, 0};
      if (::poll(&item, 1, timeout.count()) != 1) {
        return nullptr;
      }
      return std::make_shared<socket_t>(::accept(socket_->fd(), nullptr, nullptr));
    }

    std::string receive() {
      std::string data(65536, '\0');
      socklen_t size = sizeof(peer_);
      const auto count = ::recvfrom(socket_->fd(), data.data(), data.size(), 0, reinterpret_cast<sockaddr *>(&peer_), &size);
      EXPECT_EQ(ntohl(peer_.sin_addr.s_addr), INADDR_LOOPBACK);
      data.resize(std::max<ssize_t>(count, 0));
      return data;
    }

    /**
     * @brief Answer the sender of the last received datagram.
     */
    bool reply(std::string_view data) const {
      return ::sendto(socket_->fd(), data.data(), data.size(), 0, reinterpret_cast<const sockaddr *>(&peer_), sizeof(peer_)) == static_cast<ssize_t>(data.size());
    }

    /**
     * @brief Release the port but keep its number.
     */
    void stop() {
      socket_.reset();
    }

    /**
     * @brief Bind the released port again.
     */
    void restart() {
      socket_ = std::make_unique<socket_t>(::socket(AF_INET, type_, 0));
      sockaddr_in address {};
      address.sin_family = AF_INET;
      address.sin_port = htons(port);
      address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      EXPECT_EQ(::bind(socket_->fd(), reinterpret_cast<sockaddr *>(&address), sizeof(address)), 0);
    }

    std::uint16_t port;

  private:
    int type_;
    std::unique_ptr<socket_t> socket_;
    sockaddr_in peer_ {};
  };

  std::string random_bytes(std::size_t size, unsigned seed) {
    std::mt19937_64 engine {seed};
    std::string data(size, '\0');
    std::ranges::generate(data, [&engine] {
      return static_cast<char>(engine());
    });
    return data;
  }

  /**
   * @brief Fake device side, local services and a tunnel between them.
   */
  class UsbTunnelTest: public BaseTest {
  protected:
    void SetUp() override {
      BaseTest::SetUp();
      path_ = fs::temp_directory_path() / std::format("mux-{}-{}", getpid(), counter_++);
      ASSERT_LT(path_.string().size(), sizeof(sockaddr_un::sun_path));
      mux_ = std::make_unique<fake_usbmuxd_t>(path_);
    }

    void TearDown() override {
      tunnel_.reset();
      if (mux_) {
        EXPECT_EQ(mux_->malformed, 0);
      }
      mux_.reset();
      fs::remove(path_);
      BaseTest::TearDown();
    }

    usb_tunnel::config_t config() const {
      return {
        .host_id = HOST_ID,
        .host_name = "Mac \"测试\"",
        .address = boost::asio::ip::make_address("127.0.0.1"),
        .ports = {http_.port, https_.port, rtsp_.port, video_.port, control_.port, audio_.port, mic_.port},
        .mux_path = path_.string(),
        .retry_delay = 20ms,
      };
    }

    /**
     * @brief Start the tunnel and accept its request for device events.
     */
    void start() {
      tunnel_ = std::make_unique<usb_tunnel::tunnel_t>(config());
      events_ = mux_->listeners.pop();
      ASSERT_TRUE(events_);
    }

    static nlohmann::json read_header(const socket_p &socket) {
      return socket ? nlohmann::json::parse(socket->read_framed(), nullptr, false) : nlohmann::json {};
    }

    /**
     * @brief Accept the next offer as the app would.
     */
    void accept_offer() {
      control_connection_ = mux_->connections.pop();
      ASSERT_TRUE(control_connection_);
      offer_ = read_header(control_connection_);
      ASSERT_EQ(offer_.value("type", ""), "offer");
    }

    /**
     * @brief Start the tunnel, attach a device and accept the offer.
     */
    void connect() {
      ASSERT_NO_FATAL_FAILURE(start());
      ASSERT_TRUE(events_->write(attached(7)));
      ASSERT_NO_FATAL_FAILURE(accept_offer());
    }

    /**
     * @brief Request a connection and check its header.
     */
    socket_p open(unsigned id, unsigned service) {
      EXPECT_TRUE(control_connection_->write(std::format("OPEN {} {}\n", id, service)));
      auto socket = mux_->connections.pop();
      const auto header = read_header(socket);
      EXPECT_EQ(header.value("type", ""), service == 7 ? "video" : "channel");
      EXPECT_EQ(header.value("session", ""), offer_.value("session", "-"));
      EXPECT_EQ(header.value("id", 0U), id);
      token_ = header.value("token", "");
      return socket;
    }

    static constexpr auto HOST_ID = "AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE";
    static inline int counter_ = 0;

    fs::path path_;
    service_t http_ {SOCK_STREAM};
    service_t https_ {SOCK_STREAM};
    service_t rtsp_ {SOCK_STREAM};
    service_t video_ {SOCK_DGRAM};
    service_t control_ {SOCK_DGRAM};
    service_t audio_ {SOCK_DGRAM};
    service_t mic_ {SOCK_DGRAM};
    std::unique_ptr<fake_usbmuxd_t> mux_;
    std::unique_ptr<usb_tunnel::tunnel_t> tunnel_;
    socket_p events_;
    socket_p control_connection_;
    nlohmann::json offer_;
    std::string token_;
  };
}  // namespace

TEST(UsbTunnelConfigTest, FindsLoopbackAddressForBindAddress) {
  const auto find = [](const std::string &address) {
    const auto result = usb_tunnel::loopback_address(address);
    return result ? result->to_string() : "none"s;
  };
  EXPECT_EQ(find("0.0.0.0"), "127.0.0.1");
  EXPECT_EQ(find("::"), "::1");
  EXPECT_EQ(find("127.0.0.1"), "127.0.0.1");
  EXPECT_EQ(find("::1"), "::1");
  EXPECT_EQ(find("192.168.1.2"), "none");
  EXPECT_EQ(find("not an address"), "none");
}

TEST_F(UsbTunnelTest, RejectsSettingsTheClientCannotUse) {
  const auto rejects = [this](auto change) {
    auto settings = config();
    change(settings);
    EXPECT_THROW(usb_tunnel::tunnel_t {settings}, std::invalid_argument);
  };
  rejects([](auto &settings) {
    settings.host_id = "0123456789ABCDEF";
  });
  rejects([](auto &settings) {
    settings.ports[0] = 0;
  });
  rejects([](auto &settings) {
    settings.ports[1] = usb_tunnel::APP_PORT;
  });
  rejects([](auto &settings) {
    settings.ports[6] = settings.ports[4];
  });
  rejects([](auto &settings) {
    settings.ports[2] = settings.ports[0];
  });
  rejects([](auto &settings) {
    settings.address = boost::asio::ip::make_address("192.168.1.2");
  });
}

TEST_F(UsbTunnelTest, AllowsTcpAndUdpServicesToShareAPort) {
  auto settings = config();
  settings.ports[4] = settings.ports[0];
  EXPECT_NO_THROW(usb_tunnel::tunnel_t {settings});
}

TEST_F(UsbTunnelTest, OffersHostToAttachedDevice) {
  ASSERT_NO_FATAL_FAILURE(connect());
  EXPECT_EQ(offer_["hostId"], HOST_ID);
  EXPECT_EQ(offer_["hostName"], "Mac \"测试\"");
  EXPECT_EQ(offer_["ports"], nlohmann::json(config().ports));
  EXPECT_EQ(offer_["directVideo"], true);
  EXPECT_EQ(offer_["session"].get<std::string>().size(), 36U);
  // The app closes the tunnel when anything follows the offer.
  EXPECT_TRUE(control_connection_->quiet());
}

TEST_F(UsbTunnelTest, IgnoresNetworkDevicesAndDuplicates) {
  ASSERT_NO_FATAL_FAILURE(start());
  ASSERT_TRUE(events_->write(attached(6, "Network")));
  EXPECT_FALSE(mux_->connections.pop(QUIET));
  ASSERT_TRUE(events_->write(attached(7)));
  ASSERT_NO_FATAL_FAILURE(accept_offer());
  ASSERT_TRUE(events_->write(attached(7)));
  EXPECT_FALSE(mux_->connections.pop(QUIET));
}

TEST_F(UsbTunnelTest, IgnoresIncompleteEvents) {
  ASSERT_NO_FATAL_FAILURE(start());
  for (const auto dict : {
         "<key>MessageType</key><string>Attached</string>",
         "<key>MessageType</key><string>Attached</string><key>DeviceID</key><integer>5</integer>",
         "<key>MessageType</key><string>Attached</string><key>DeviceID</key><string>x</string>",
         "<key>MessageType</key><string>Paired</string><key>DeviceID</key><integer>5</integer>",
         "<key>MessageType</key>",
         "<key>DeviceID</key><integer>5</integer>",
       }) {
    ASSERT_TRUE(events_->write(mux_message(dict)));
  }
  EXPECT_FALSE(mux_->connections.pop(QUIET));
  ASSERT_TRUE(events_->write(attached(7)));
  ASSERT_NO_FATAL_FAILURE(accept_offer());
}

TEST_F(UsbTunnelTest, HandlesPartialReads) {
  mux_->dribble = true;
  ASSERT_NO_FATAL_FAILURE(start());
  ASSERT_TRUE(events_->dribble(attached(6, "Network") + attached(7)));
  ASSERT_NO_FATAL_FAILURE(accept_offer());
  ASSERT_TRUE(control_connection_->dribble("OPEN 1 1\n"));
  EXPECT_EQ(read_header(mux_->connections.pop()).value("id", 0), 1);
}

TEST_F(UsbTunnelTest, RetriesUntilTheAppRuns) {
  mux_->app_running = false;
  ASSERT_NO_FATAL_FAILURE(start());
  ASSERT_TRUE(events_->write(attached(7)));
  for (int i = 0; i < 500 && mux_->refused < 3; ++i) {
    std::this_thread::sleep_for(10ms);
  }
  EXPECT_GE(mux_->refused, 3);
  mux_->app_running = true;
  ASSERT_NO_FATAL_FAILURE(accept_offer());
}

TEST_F(UsbTunnelTest, OffersAgainAfterTheAppDisconnects) {
  ASSERT_NO_FATAL_FAILURE(connect());
  const auto channel = open(1, 1);
  ASSERT_TRUE(https_.accept());
  const auto old_session = offer_["session"];
  control_connection_.reset();
  EXPECT_TRUE(channel->closed());
  ASSERT_NO_FATAL_FAILURE(accept_offer());
  EXPECT_NE(offer_["session"], old_session);
}

TEST_F(UsbTunnelTest, DetachEndsOnlyThatDevice) {
  ASSERT_NO_FATAL_FAILURE(connect());
  const auto channel = open(1, 4);
  const auto first = control_connection_;
  ASSERT_TRUE(events_->write(attached(8)));
  ASSERT_NO_FATAL_FAILURE(accept_offer());

  ASSERT_TRUE(events_->write(detached(7)));
  EXPECT_TRUE(first->closed());
  EXPECT_TRUE(channel->closed());
  EXPECT_TRUE(control_connection_->quiet());
  EXPECT_FALSE(mux_->connections.pop(QUIET));

  ASSERT_TRUE(events_->write(detached(99) + attached(9)));
  ASSERT_NO_FATAL_FAILURE(accept_offer());
}

TEST_F(UsbTunnelTest, RecoversWhenUsbmuxdRestarts) {
  ASSERT_NO_FATAL_FAILURE(connect());
  events_.reset();
  EXPECT_TRUE(control_connection_->closed());
  events_ = mux_->listeners.pop();
  ASSERT_TRUE(events_);
  ASSERT_TRUE(events_->write(attached(1)));
  ASSERT_NO_FATAL_FAILURE(accept_offer());
}

TEST_F(UsbTunnelTest, WaitsForUsbmuxdToAppear) {
  mux_.reset();
  fs::remove(path_);
  tunnel_ = std::make_unique<usb_tunnel::tunnel_t>(config());
  std::this_thread::sleep_for(QUIET);
  mux_ = std::make_unique<fake_usbmuxd_t>(path_);
  events_ = mux_->listeners.pop();
  ASSERT_TRUE(events_);
}

TEST_F(UsbTunnelTest, RecoversFromMalformedUsbmuxdMessages) {
  ASSERT_NO_FATAL_FAILURE(start());
  const auto valid = attached(5);
  for (const auto &message : {
         le32(15) + valid.substr(4),
         le32(0xFFFFFFFF) + valid.substr(4),
         le32(1024 * 1024 + 1) + valid.substr(4),
         valid.substr(0, 8) + le32(1) + valid.substr(12),
         le32(16) + le32(1) + le32(8) + le32(0),
         le32(21) + le32(1) + le32(8) + le32(0) + "<dict",
         le32(24) + le32(1) + le32(8) + le32(0) + "<plist/>",
       }) {
    ASSERT_TRUE(events_->write(message));
    EXPECT_TRUE(events_->closed());
    events_ = mux_->listeners.pop();
    ASSERT_TRUE(events_);
  }
  // A message cut off by the end of the connection.
  ASSERT_TRUE(events_->write(valid.substr(0, valid.size() / 2)));
  events_ = nullptr;
  events_ = mux_->listeners.pop();
  ASSERT_TRUE(events_);
  EXPECT_FALSE(mux_->connections.pop(QUIET));
  ASSERT_TRUE(events_->write(attached(7)));
  ASSERT_NO_FATAL_FAILURE(accept_offer());
}

TEST_F(UsbTunnelTest, MalformedRequestsEndTheSession) {
  ASSERT_NO_FATAL_FAILURE(connect());
  for (const auto request : {
         "OPEN 0 1\n",
         "OPEN 1 9\n",
         "OPEN 1 8\n",
         "OPEN 1 3\n",
         "OPEN 1 -1\n",
         "OPEN 4294967296 1\n",
         "OPEN 1\n",
         "OPEN 1 \n",
         "OPEN 1 1 \n",
         "OPEN  1 1\n",
         "OPEN\n",
         "\n",
         "CLOSE 1 1\n",
         "OPEN 00000000000000000000000001 1\n",
         "0123456789012345678901234567890123456789",
       }) {
    SCOPED_TRACE(request);
    ASSERT_TRUE(control_connection_->write(request));
    EXPECT_TRUE(control_connection_->closed());
    ASSERT_NO_FATAL_FAILURE(accept_offer());
  }
}

TEST_F(UsbTunnelTest, AcceptsSplitAndCombinedRequests) {
  ASSERT_NO_FATAL_FAILURE(connect());
  ASSERT_TRUE(control_connection_->write("OPEN 4294967295 0\nOPEN 2 1\nOPE"));
  std::vector<std::uint32_t> ids {read_header(mux_->connections.pop()).value("id", 0U), read_header(mux_->connections.pop()).value("id", 0U)};
  std::ranges::sort(ids);
  EXPECT_EQ(ids, (std::vector<std::uint32_t> {2, 4294967295}));
  ASSERT_TRUE(control_connection_->write("N 3 2\n"));
  EXPECT_EQ(read_header(mux_->connections.pop()).value("id", 0U), 3U);
  EXPECT_TRUE(rtsp_.accept());
}

TEST_F(UsbTunnelTest, ReachesOnlyTheRequestedService) {
  ASSERT_NO_FATAL_FAILURE(connect());
  const std::array services {&http_, &https_, &rtsp_};
  for (unsigned i = 0; i < services.size(); ++i) {
    const auto usb = open(i + 1, i);
    const auto local = services[i]->accept();
    ASSERT_TRUE(local);
    ASSERT_TRUE(usb->write("request"));
    EXPECT_EQ(local->read(7), "request");
    for (const auto *other : services) {
      EXPECT_FALSE(other->accept(0ms));
    }
  }
}

TEST_F(UsbTunnelTest, RelaysTcpBothWaysAndHalfClose) {
  ASSERT_NO_FATAL_FAILURE(connect());
  const auto usb = open(1, 1);
  const auto local = https_.accept();
  ASSERT_TRUE(local);

  const auto up = random_bytes(5'000'011, 1);
  const auto down = random_bytes(7'000'003, 2);
  std::thread app_writer {[&] {
    EXPECT_TRUE(usb->write(up));
    ::shutdown(usb->fd(), SHUT_WR);
  }};
  std::string received;
  std::thread service_reader {[&] {
    received = local->read(up.size());
    // The service can still answer after the app has finished sending.
    EXPECT_TRUE(local->closed());
    EXPECT_TRUE(local->write(down));
    ::shutdown(local->fd(), SHUT_WR);
  }};
  const auto answer = usb->read(down.size());
  EXPECT_TRUE(usb->closed());
  app_writer.join();
  service_reader.join();
  EXPECT_TRUE(received == up);
  EXPECT_TRUE(answer == down);
}

TEST_F(UsbTunnelTest, RelaysTcpInBothDirectionsAtOnce) {
  ASSERT_NO_FATAL_FAILURE(connect());
  const auto usb = open(1, 2);
  const auto local = rtsp_.accept();
  ASSERT_TRUE(local);
  const auto up = random_bytes(3'000'000, 3);
  const auto down = random_bytes(3'000'000, 4);
  std::thread first {[&] {
    EXPECT_TRUE(usb->write(up));
  }};
  std::thread second {[&] {
    EXPECT_TRUE(local->write(down));
  }};
  std::string received;
  std::thread third {[&] {
    received = local->read(up.size());
  }};
  EXPECT_TRUE(usb->read(down.size()) == down);
  first.join();
  second.join();
  third.join();
  EXPECT_TRUE(received == up);
}

TEST_F(UsbTunnelTest, EndsTcpRelayWhenEitherSideDisappears) {
  ASSERT_NO_FATAL_FAILURE(connect());
  auto usb = open(1, 1);
  auto local = https_.accept();
  ASSERT_TRUE(local);
  ASSERT_TRUE(usb->write(random_bytes(100'000, 5)));
  usb.reset();
  EXPECT_TRUE(local->closed());
  local.reset();

  usb = open(2, 1);
  local = https_.accept();
  ASSERT_TRUE(local);
  ASSERT_TRUE(usb->write("unread"));
  const linger reset {1, 0};
  setsockopt(local->fd(), SOL_SOCKET, SO_LINGER, &reset, sizeof(reset));
  local.reset();
  EXPECT_TRUE(usb->closed());
  EXPECT_TRUE(control_connection_->quiet());
}

TEST_F(UsbTunnelTest, UnreachableServiceOpensNoConnection) {
  http_.stop();
  ASSERT_NO_FATAL_FAILURE(connect());
  ASSERT_TRUE(control_connection_->write("OPEN 1 0\n"));
  EXPECT_FALSE(mux_->connections.pop(QUIET));
  EXPECT_TRUE(open(1, 1));
}

TEST_F(UsbTunnelTest, RelaysDatagramsWithBoundaries) {
  ASSERT_NO_FATAL_FAILURE(connect());
  const std::array services {&control_, &audio_, &mic_};
  for (unsigned i = 0; i < services.size(); ++i) {
    const auto usb = open(i + 1, i + 4);
    ASSERT_TRUE(usb->dribble("\x00\x03\x01\x02\x03"s));
    EXPECT_EQ(services[i]->receive(), "\x01\x02\x03");
    ASSERT_TRUE(services[i]->reply("\x01\x02\x03"));
    EXPECT_EQ(usb->read(5), "\x00\x03\x01\x02\x03"s);

    for (const std::size_t size : {1, 255, 256, 1392, 9000, 65507}) {
      SCOPED_TRACE(size);
      const auto datagram = random_bytes(size, size);
      std::string framed;
      ASSERT_TRUE(direct_video::append_datagram(framed, {}, datagram));
      ASSERT_TRUE(usb->write(framed));
      EXPECT_TRUE(services[i]->receive() == datagram);
      if (size <= 9000) {
        ASSERT_TRUE(services[i]->reply(datagram));
        EXPECT_TRUE(usb->read_framed() == datagram);
      }
    }

    // Several datagrams in one write stay separate, including an empty one.
    ASSERT_TRUE(usb->write(
      "\x00\x01"
      "a\x00\x00\x00\x02"
      "bc"s
    ));
    EXPECT_EQ(services[i]->receive(), "a");
    EXPECT_EQ(services[i]->receive(), "");
    EXPECT_EQ(services[i]->receive(), "bc");
  }
}

TEST_F(UsbTunnelTest, DatagramRelaySurvivesUnboundService) {
  mic_.stop();
  ASSERT_NO_FATAL_FAILURE(connect());
  const auto usb = open(1, 6);
  for (int i = 0; i < 5; ++i) {
    ASSERT_TRUE(usb->write("\x00\x01x"s));
    std::this_thread::sleep_for(5ms);
  }
  mic_.restart();
  // The first datagram can still be lost to an earlier error.
  ASSERT_TRUE(usb->write("\x00\x01y\x00\x01y"s));
  EXPECT_EQ(mic_.receive(), "y");
  EXPECT_TRUE(usb->quiet());
}

TEST_F(UsbTunnelTest, OversizedOrTruncatedDatagramEndsOnlyItsConnection) {
  ASSERT_NO_FATAL_FAILURE(connect());
  const auto oversized = open(1, 4);
  ASSERT_TRUE(oversized->write("\xFF\xE4"));
  EXPECT_TRUE(oversized->closed());

  auto truncated = open(2, 4);
  ASSERT_TRUE(truncated->write(
    "\x00\x05"
    "abc"s
  ));
  truncated.reset();
  const auto valid = open(3, 4);
  ASSERT_TRUE(valid->write("\x00\x02ok"s));
  EXPECT_EQ(control_.receive(), "ok");
  EXPECT_TRUE(control_connection_->quiet());
}

TEST_F(UsbTunnelTest, LimitsConnectionsPerDevice) {
  ASSERT_NO_FATAL_FAILURE(connect());
  std::vector<socket_p> connections;
  for (unsigned id = 1; id <= 32; ++id) {
    connections.push_back(open(id, 4));
  }
  ASSERT_TRUE(control_connection_->write("OPEN 33 4\n"));
  EXPECT_FALSE(mux_->connections.pop(QUIET));
  connections.pop_back();
  std::this_thread::sleep_for(QUIET);
  ASSERT_TRUE(control_connection_->write("OPEN 1 4\n"));
  EXPECT_FALSE(mux_->connections.pop(QUIET));
  EXPECT_TRUE(open(33, 4));
}

TEST_F(UsbTunnelTest, StreamsDirectVideoIntact) {
  ASSERT_NO_FATAL_FAILURE(connect());
  const auto usb = open(1, 7);
  const auto channel = direct_video::claim(token_);
  ASSERT_TRUE(channel);
  EXPECT_FALSE(channel->wait_for_reader(0ms));
  ASSERT_TRUE(usb->write("V"));
  ASSERT_TRUE(channel->wait_for_reader(PATIENCE));

  // About 60 MB, sent as fast as the bounded queue allows.
  constexpr std::uint32_t datagrams = 42'000;
  const auto noise = random_bytes(1424 + 256, 6);
  const auto payload = [&noise](std::uint32_t index) {
    return le32(index) + noise.substr(index % 256, 1420);
  };
  std::thread sender {[&] {
    std::string batch;
    for (std::uint32_t index = 0; index < datagrams; ++index) {
      const auto datagram = payload(index);
      ASSERT_TRUE(direct_video::append_datagram(batch, std::string_view {datagram}.substr(0, 32), std::string_view {datagram}.substr(32)));
      if (index % 40 == 39 || index + 1 == datagrams) {
        const auto pushed = channel->push(std::move(batch));
        ASSERT_EQ(pushed, direct_video::push_e::queued);
        batch.clear();
        std::this_thread::sleep_for(500us);
      }
    }
  }};
  std::uint32_t intact = 0;
  while (intact < datagrams && usb->read_framed() == payload(intact)) {
    ++intact;
  }
  sender.join();
  EXPECT_EQ(intact, datagrams);
}

TEST_F(UsbTunnelTest, DirectVideoRecoversAfterCongestion) {
  ASSERT_NO_FATAL_FAILURE(connect());
  const auto usb = open(1, 7);
  const auto channel = direct_video::claim(token_);
  ASSERT_TRUE(channel);
  ASSERT_TRUE(usb->write("V"));
  ASSERT_TRUE(channel->wait_for_reader(PATIENCE));

  std::string batch;
  for (int i = 0; i < 45; ++i) {
    ASSERT_TRUE(direct_video::append_datagram(batch, {}, std::string(1400, 'p')));
  }
  auto pushed = direct_video::push_e::queued;
  std::size_t accepted = 0;
  while (pushed == direct_video::push_e::queued && accepted < 1000) {
    pushed = channel->push(batch);
    ++accepted;
  }
  ASSERT_EQ(pushed, direct_video::push_e::overflow);
  EXPECT_FALSE(channel->begin_frame(false));
  ASSERT_TRUE(channel->begin_frame(true));
  std::string idr;
  ASSERT_TRUE(direct_video::append_datagram(idr, {}, std::string(1400, 'I')));
  ASSERT_EQ(channel->push(idr), direct_video::push_e::queued);

  // Framing stays valid across the gap.
  std::string datagram;
  do {
    datagram = usb->read_framed();
    ASSERT_EQ(datagram.size(), 1400U);
  } while (datagram.front() == 'p');
  EXPECT_EQ(datagram, std::string(1400, 'I'));
}

TEST_F(UsbTunnelTest, DirectVideoEndsWithEitherSide) {
  ASSERT_NO_FATAL_FAILURE(connect());
  auto usb = open(1, 7);
  auto channel = direct_video::claim(token_);
  ASSERT_TRUE(channel);
  usb.reset();
  EXPECT_FALSE(channel->wait_for_reader(PATIENCE));
  EXPECT_FALSE(channel->active());

  usb = open(2, 7);
  channel = direct_video::claim(token_);
  ASSERT_TRUE(channel);
  ASSERT_TRUE(usb->write("V"));
  ASSERT_TRUE(channel->wait_for_reader(PATIENCE));
  channel.reset();
  EXPECT_TRUE(usb->closed());

  usb = open(3, 7);
  channel = direct_video::claim(token_);
  ASSERT_TRUE(channel);
  ASSERT_TRUE(usb->write("Vx"));
  EXPECT_TRUE(usb->closed());
  EXPECT_FALSE(channel->active());
  EXPECT_TRUE(control_connection_->quiet());
}

TEST_F(UsbTunnelTest, DirectVideoRequiresClaimBeforeReading) {
  ASSERT_NO_FATAL_FAILURE(connect());
  const auto unclaimed = open(1, 7);
  const auto token = token_;
  ASSERT_TRUE(unclaimed->write("V"));
  EXPECT_TRUE(unclaimed->closed());
  EXPECT_FALSE(direct_video::claim(token));

  const auto wrong = open(2, 7);
  const auto channel = direct_video::claim(token_);
  ASSERT_TRUE(channel);
  ASSERT_TRUE(wrong->write("W"));
  EXPECT_TRUE(wrong->closed());
  EXPECT_FALSE(channel->active());
}

TEST_F(UsbTunnelTest, StopsPromptlyWithOpenConnections) {
  ASSERT_NO_FATAL_FAILURE(connect());
  const auto tcp = open(1, 1);
  const auto local = https_.accept();
  ASSERT_TRUE(local);
  const auto udp = open(2, 4);
  const auto video = open(3, 7);
  const auto channel = direct_video::claim(token_);
  ASSERT_TRUE(channel);
  ASSERT_TRUE(video->write("V"));
  ASSERT_TRUE(channel->wait_for_reader(PATIENCE));
  // Leave a write blocked in every direction that can block.
  std::string batch;
  ASSERT_TRUE(direct_video::append_datagram(batch, {}, std::string(60'000, 'v')));
  for (int i = 0; i < 40; ++i) {
    channel->push(batch);
  }

  const auto begin = std::chrono::steady_clock::now();
  tunnel_.reset();
  EXPECT_LT(std::chrono::steady_clock::now() - begin, 1s);
  EXPECT_FALSE(channel->active());
  EXPECT_EQ(channel->push("late"), direct_video::push_e::dropped);
  for (const auto &socket : {control_connection_, tcp, local, udp, video, events_}) {
    EXPECT_TRUE(socket->closed());
  }
}
