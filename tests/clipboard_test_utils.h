/**
 * @file tests/clipboard_test_utils.h
 * @brief Simulated streaming client and HTTPS server for clipboard tests.
 */
#pragma once

// test includes
#include "tests_common.h"

// standard includes
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>

// lib includes
#include <Simple-Web-Server/client_https.hpp>

// local includes
#include <src/clipboard/service.h>
#include <src/config.h>
#include <src/crypto.h>
#include <src/nvhttp.h>

namespace test_utils::clipboard_client {
  /**
   * @brief Wait until a condition holds.
   *
   * @param condition Condition to evaluate repeatedly.
   * @param timeout Longest wait.
   * @return True when the condition became true in time.
   */
  inline bool wait_for(const std::function<bool()> &condition, std::chrono::milliseconds timeout = std::chrono::seconds {5}) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!condition()) {
      if (std::chrono::steady_clock::now() > deadline) {
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds {2});
    }
    return true;
  }

  /**
   * @brief Wait for the next frame sent to a client.
   *
   * @param channel Channel of the client.
   * @param timeout Longest wait.
   * @return Frame, or an empty string when none arrived.
   */
  inline std::string next_frame(clipboard::channel_t &channel, std::chrono::milliseconds timeout = std::chrono::seconds {5}) {
    std::optional<std::string> frame;
    wait_for([&] {
      frame = channel.pop();
      return frame.has_value();
    },
             timeout);
    return frame.value_or("");
  }

  /**
   * @brief Encode a frame like the client does.
   *
   * @param kind Payload kind.
   * @param payload Payload bytes.
   * @return Frame with token zero.
   */
  inline std::string make_frame(clipboard::kind_e kind, std::string_view payload) {
    return clipboard::encode_frame(kind, 0, payload).value();
  }

  /**
   * @brief HTTP response received by the simulated client.
   */
  struct response_t {
    int status;  ///< HTTP status code, or zero when the request failed.
    std::string body;  ///< Response body.
  };

  /**
   * @brief Runs the production clipboard endpoints on a loopback port with one paired client.
   */
  class https_fixture_t {
  public:
    /**
     * @brief Create credentials, pair the client and start the server.
     *
     * @param service Clipboard service behind the endpoints.
     */
    explicit https_fixture_t(clipboard::service_t &service):
        original_state(config::nvhttp.file_state),
        original_fresh_state(config::sunshine.flags[config::flag::FRESH_STATE]),
        folder(std::filesystem::path {SUNSHINE_TEST_BIN_DIR} / ("clipboard-https-" + clipboard::random_hex(8))) {
      std::filesystem::create_directory(folder);
      config::nvhttp.file_state = (folder / "state.json").string();
      config::sunshine.flags[config::flag::FRESH_STATE] = true;
      nvhttp::test_support::reset_client_state();

      save("server", crypto::gen_creds("Clipboard test server", 2048));
      const auto paired = crypto::gen_creds("Clipboard test client", 2048);
      save("paired", paired);
      save("stranger", crypto::gen_creds("Clipboard test stranger", 2048));
      const auto uuid = nvhttp::test_support::add_client("iPad", paired.x509, true);
      certificate = nvhttp::get_cert_by_uuid(uuid);

      server = nvhttp::test_support::make_clipboard_server(path("server-cert"), path("server-key"), &service);
      server->config.address = "127.0.0.1";
      server->config.port = 0;
      std::promise<unsigned short> assigned;
      thread = std::jthread {[this, &assigned] {
        server->start([&assigned](unsigned short value) {
          assigned.set_value(value);
        });
      }};
      port = assigned.get_future().get();
    }

    ~https_fixture_t() {
      server->stop();
      thread.join();
      server.reset();
      nvhttp::test_support::reset_client_state();
      config::nvhttp.file_state = original_state;
      config::sunshine.flags[config::flag::FRESH_STATE] = original_fresh_state;
      std::error_code ec;
      std::filesystem::remove_all(folder, ec);
    }

    /**
     * @brief Send one request on a new connection.
     *
     * @param method HTTP method.
     * @param target Request path; the client's `uniqueid` argument is appended.
     * @param body Request body.
     * @param headers Request headers.
     * @param identity Credentials to present: `paired` or `stranger`.
     * @return Response.
     */
    response_t request(const std::string &method, const std::string &target, std::string_view body = {}, const SimpleWeb::CaseInsensitiveMultimap &headers = {}, const std::string &identity = "paired") const {
      SimpleWeb::Client<SimpleWeb::HTTPS> client {std::format("127.0.0.1:{}", port), false, path(identity + "-cert"), path(identity + "-key")};
      client.config.timeout = 20;
      client.config.timeout_connect = 5;
      try {
        const auto response = client.request(method, target + "?uniqueid=0123456789ABCDEF", body, headers);
        return {std::stoi(response->status_code), response->content.string()};
      } catch (const SimpleWeb::system_error &) {
        return {0, {}};
      }
    }

    std::string certificate;  ///< Certificate of the paired client as seen by the server.

  private:
    std::string path(const std::string &name) const {
      return (folder / (name + ".pem")).string();
    }

    void save(const std::string &name, const crypto::creds_t &credentials) const {
      std::ofstream {path(name + "-cert")} << credentials.x509;
      std::ofstream {path(name + "-key")} << credentials.pkey;
    }

    std::string original_state;  ///< State file restored afterwards.
    bool original_fresh_state;  ///< Fresh-state flag restored afterwards.
    std::filesystem::path folder;  ///< Credentials and state of this fixture.
    std::unique_ptr<SimpleWeb::ServerBase<nvhttp::SunshineHTTPS>> server;  ///< Production server.
    unsigned short port = 0;  ///< Assigned loopback port.
    std::jthread thread;  ///< Runs the server.
  };
}  // namespace test_utils::clipboard_client
