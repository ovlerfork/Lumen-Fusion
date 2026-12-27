/**
 * @file tests/unit/test_nvhttp_extensions.cpp
 * @brief Test the authenticated endpoints that VoidLink uses beyond the GameStream protocol.
 */
// test includes
#include "../tests_common.h"

// standard includes
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <future>
#include <memory>
#include <optional>
#include <string>

// lib includes
#include <boost/asio.hpp>
#include <boost/asio/ssl.hpp>
#include <nlohmann/json.hpp>

// local includes
#include <src/config.h>
#include <src/crypto.h>
#include <src/nvhttp.h>
#include <src/utility.h>
#include <src/uuid.h>

namespace {
  using namespace std::literals;
  namespace asio = boost::asio;
  using tcp = asio::ip::tcp;

  constexpr auto VOIDLINK = "VoidLink/1 CFNetwork/3826.500.111 Darwin/25.0.0"sv;  ///< User-Agent of VoidLink on iPadOS.
  constexpr auto VERSION_MARKER = "\xe6\x9d\x82\xe9\xb1\xbc</SunshineVersion>"sv;  ///< Ending that VoidLink looks for.

  /**
   * @brief Fixture that serves the production handlers with client certificate checks on a loopback port.
   */
  struct NvhttpExtensionsTest: BaseTest {
    void SetUp() override {
      BaseTest::SetUp();
      original_state_file = config::nvhttp.file_state;
      original_setting = config::nvhttp.voidlink_display_settings;
      config::nvhttp.voidlink_display_settings = true;
      const auto prefix = std::filesystem::path {SUNSHINE_TEST_BIN_DIR} / ("extensions-" + uuid_util::uuid_t::generate().string());
      certificate_file = prefix.string() + "-cert.pem";
      private_key_file = prefix.string() + "-key.pem";
      config::nvhttp.file_state = prefix.string() + "-state.json";

      const auto server_credentials = crypto::gen_creds("Sunshine extensions test", 2048);
      std::ofstream {certificate_file} << server_credentials.x509;
      std::ofstream {private_key_file} << server_credentials.pkey;

      nvhttp::test_support::reset_client_state();
      paired = crypto::gen_creds("Paired client", 2048);
      stranger = crypto::gen_creds("Unpaired client", 2048);
      ASSERT_FALSE(nvhttp::test_support::add_client("iPad", paired.x509, true).empty());

      server = nvhttp::test_support::make_https_server(certificate_file, private_key_file, handler_scope, true);
      server->io_service = std::make_shared<asio::io_context>();
      server->config.address = "127.0.0.1";
      server->config.port = 0;
      server->start([this](unsigned short assigned_port) {
        port = assigned_port;
      });
      server->io_service->poll();
      ASSERT_NE(port, 0);
    }

    void TearDown() override {
      if (server) {
        server->stop();
        server->io_service->restart();
        server->io_service->poll();
        server.reset();
      }
      nvhttp::test_support::reset_client_state();
      std::error_code error;
      for (const auto &file : {certificate_file, private_key_file, config::nvhttp.file_state}) {
        std::filesystem::remove(file, error);
      }
      config::nvhttp.file_state = original_state_file;
      config::nvhttp.voidlink_display_settings = original_setting;
      BaseTest::TearDown();
    }

    /**
     * @brief Send a request and read the whole response.
     *
     * @param path Path and query.
     * @param credentials Client certificate and key, or null to connect without a certificate.
     * @param user_agent User-Agent header.
     * @return Response with its headers, or no value when the connection was refused.
     */
    std::optional<std::string> get(const std::string &path, const crypto::creds_t *credentials, std::string_view user_agent = VOIDLINK) {
      auto response = std::async(std::launch::async, [this, path, credentials, user_agent = std::string {user_agent}]() -> std::optional<std::string> {
        asio::io_context io;
        asio::ssl::context context {asio::ssl::context::tls_client};
        if (credentials) {
          context.use_certificate(asio::buffer(credentials->x509), asio::ssl::context::pem);
          context.use_private_key(asio::buffer(credentials->pkey), asio::ssl::context::pem);
        }
        asio::ssl::stream<tcp::socket> stream {io, context};
        boost::system::error_code error;
        stream.lowest_layer().connect({asio::ip::address_v4::loopback(), port}, error);
        if (!error) {
          stream.handshake(asio::ssl::stream_base::client, error);
        }
        if (!error) {
          const auto request = std::format("GET {} HTTP/1.1\r\nHost: localhost\r\nUser-Agent: {}\r\n\r\n", path, user_agent);
          asio::write(stream, asio::buffer(request), error);
        }
        std::string body;
        if (!error) {
          asio::read(stream, asio::dynamic_buffer(body), error);
        }
        return body.empty() ? std::nullopt : std::optional {body};
      });

      const auto deadline = std::chrono::steady_clock::now() + 10s;
      while (response.wait_for(0s) != std::future_status::ready && std::chrono::steady_clock::now() < deadline) {
        server->io_service->restart();
        server->io_service->run_for(10ms);
      }
      return response.get();
    }

    crypto::creds_t paired;  ///< Credentials of a paired client.
    crypto::creds_t stranger;  ///< Credentials of an unpaired client.
    std::shared_ptr<SimpleWeb::ScopeRunner> handler_scope;  ///< Guard used by the server destructor.
    std::unique_ptr<SimpleWeb::ServerBase<nvhttp::SunshineHTTPS>> server;  ///< Server under test.
    unsigned short port = 0;  ///< Assigned loopback port.
    std::string certificate_file;  ///< Generated server certificate.
    std::string private_key_file;  ///< Generated server private key.
    std::string original_state_file;  ///< Configured state file before the test.
    bool original_setting = true;  ///< Configured display settings option before the test.
  };
}  // namespace

TEST_F(NvhttpExtensionsTest, BitrateRequestsAreValidatedAndMatchedToASession) {
  for (const auto *query : {"", "?bitrate=", "?bitrate=0", "?bitrate=800001", "?bitrate=abc"}) {
    const auto response = get("/bitrate"s + query, &paired);
    ASSERT_TRUE(response) << query;
    EXPECT_TRUE(response->starts_with("HTTP/1.1 200")) << query;
    EXPECT_TRUE(response->contains("status_code=\"400\"")) << query;
    EXPECT_TRUE(response->contains("<bitrate>0</bitrate>")) << query;
  }

  const auto response = get("/bitrate?uniqueid=0123456789ABCDEF&clientname=VoidLink&bitrate=20000", &paired);
  ASSERT_TRUE(response);
  EXPECT_TRUE(response->contains("status_code=\"404\""));
}

TEST_F(NvhttpExtensionsTest, UnpairedClientsAreRefused) {
  for (const auto *path : {"/bitrate?bitrate=20000", "/displays", "/serverinfo?uniqueid=1"}) {
    const auto response = get(path, &stranger);
    ASSERT_TRUE(response) << path;
    EXPECT_TRUE(response->contains("status_code=\"401\"")) << path;
    EXPECT_FALSE(response->contains(VERSION_MARKER)) << path;
    EXPECT_FALSE(get(path, nullptr)) << path;
  }
}

TEST_F(NvhttpExtensionsTest, DisplaysAnswersWithJson) {
  const auto response = get("/displays?uniqueid=0123456789ABCDEF", &paired);
  ASSERT_TRUE(response);
  EXPECT_TRUE(response->contains("Content-Type: application/json"));

  // Tests run without a display settings manager, so there is nothing to list.
  const auto body = nlohmann::json::parse(response->substr(response->find("\r\n\r\n") + 4));
  EXPECT_EQ(body["status_code"], 503);
}

TEST_F(NvhttpExtensionsTest, OnlyPairedVoidLinkClientsSeeTheVersionMarker) {
  auto response = get("/serverinfo?uniqueid=0123456789ABCDEF", &paired);
  ASSERT_TRUE(response);
  EXPECT_TRUE(response->contains(VERSION_MARKER));

  response = get("/serverinfo?uniqueid=0123456789ABCDEF", &paired, "Moonlight/1 CFNetwork/3826.500.111 Darwin/25.0.0");
  ASSERT_TRUE(response);
  EXPECT_FALSE(response->contains("SunshineVersion"));

  config::nvhttp.voidlink_display_settings = false;
  response = get("/serverinfo?uniqueid=0123456789ABCDEF", &paired);
  ASSERT_TRUE(response);
  EXPECT_FALSE(response->contains("SunshineVersion"));
}
