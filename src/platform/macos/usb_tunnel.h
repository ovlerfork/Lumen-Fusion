/**
 * @file src/platform/macos/usb_tunnel.h
 * @brief Declarations for GameStream connections over a USB cable.
 */
#pragma once

// standard includes
#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

// lib includes
#include <boost/asio/ip/address.hpp>

/**
 * @brief GameStream tunnel to the VoidLink app on iPads and iPhones connected by cable.
 *
 * The system's usbmuxd opens connections to a TCP port of the device. The app listens there and mirrors the
 * GameStream ports on its own loopback interface. Each connection made to a mirrored port arrives here as a request
 * and is relayed to the same port of this host, so pairing and certificate checks run in the normal servers.
 */
namespace usb_tunnel {
  constexpr std::uint16_t APP_PORT = 41849;  ///< Port on which VoidLink listens on the device.

  /**
   * @brief Tunnel settings.
   */
  struct config_t {
    std::string host_id;  ///< UUID reported as `uniqueid` in serverinfo.
    std::string host_name;  ///< Name shown on the device.
    boost::asio::ip::address address;  ///< Loopback address on which the GameStream servers listen.
    std::array<std::uint16_t, 7> ports;  ///< HTTP, HTTPS, RTSP, video, control, audio and microphone ports, in protocol order.
    std::string mux_path = "/var/run/usbmuxd";  ///< Unix socket of usbmuxd.
    std::chrono::milliseconds retry_delay = std::chrono::seconds {2};  ///< Pause before connecting to a device or usbmuxd again.
  };

  /**
   * @brief Find the loopback address that reaches servers bound to an address.
   *
   * @param bind_address Address the servers are bound to.
   * @return Loopback address, or nothing when the servers do not listen on loopback.
   */
  std::optional<boost::asio::ip::address> loopback_address(const std::string &bind_address);

  /**
   * @brief Running tunnel. Watches for devices until it is destroyed.
   */
  class tunnel_t {
  public:
    /**
     * @brief Start the tunnel on its own thread.
     *
     * @param config Tunnel settings.
     * @throws std::invalid_argument When the settings cannot work with the client.
     */
    explicit tunnel_t(config_t config);

    /**
     * @brief Close every connection and wait for the thread to finish.
     */
    ~tunnel_t();

    tunnel_t(const tunnel_t &) = delete;
    tunnel_t &operator=(const tunnel_t &) = delete;

  private:
    class impl_t;
    std::unique_ptr<impl_t> impl_;  ///< Connections and worker thread.
  };
}  // namespace usb_tunnel
