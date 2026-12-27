/**
 * @file tests/unit/test_clipboard_service.cpp
 * @brief Test clipboard synchronization with a simulated clipboard.
 */
// test includes
#include "../clipboard_test_utils.h"

// standard includes
#include <atomic>
#include <mutex>

// lib includes
#include <nlohmann/json.hpp>

// local includes
#include <src/client_extensions.h>
#include <src/utility.h>

using namespace std::literals;
using namespace test_utils::clipboard_client;
using clipboard::kind_e;

namespace stream {
  std::string test_encode_clipboard(const crypto::aes_t &key, std::uint32_t seq, std::string_view frame);
  bool test_receive_clipboard(const crypto::aes_t &key, std::string_view packet, clipboard::service_t *service, const std::shared_ptr<clipboard::channel_t> &channel);
}  // namespace stream

namespace {
  /**
   * @brief Clipboard state shared between a test and the clipboard thread.
   */
  struct fake_state_t {
    std::mutex mutex;
    std::int64_t change = 1;
    std::optional<clipboard::content_t> content;
    int writes = 0;
    std::vector<std::filesystem::path> marked;

    void copy(std::optional<clipboard::content_t> value) {
      std::lock_guard lock {mutex};
      ++change;
      content = std::move(value);
    }

    std::optional<std::string> text() {
      std::lock_guard lock {mutex};
      return content ? content->text : std::nullopt;
    }

    int write_count() {
      std::lock_guard lock {mutex};
      return writes;
    }
  };

  /**
   * @brief In-memory clipboard.
   */
  class fake_pasteboard_t: public clipboard::pasteboard_t {
  public:
    explicit fake_pasteboard_t(std::shared_ptr<fake_state_t> state):
        state(std::move(state)) {
    }

    std::int64_t change_count() override {
      std::lock_guard lock {state->mutex};
      return state->change;
    }

    std::optional<clipboard::content_t> read() override {
      std::lock_guard lock {state->mutex};
      return state->content;
    }

    std::int64_t write(const clipboard::content_t &content) override {
      std::lock_guard lock {state->mutex};
      state->content = content;
      ++state->writes;
      return ++state->change;
    }

    void mark_received(const std::filesystem::path &path) override {
      std::lock_guard lock {state->mutex};
      state->marked.push_back(path);
    }

  private:
    std::shared_ptr<fake_state_t> state;
  };

  const std::string PNG = "\x89PNG\r\n\x1A\n\0\0\0\rIHDR\0\0\0\1\0\0\0\1"s;

  crypto::aes_t test_key() {
    crypto::aes_t key;
    for (int i = 0; i < 16; ++i) {
      key.push_back(static_cast<std::uint8_t>(i * 0x11));
    }
    return key;
  }

  std::string to_hex(std::string_view data) {
    std::string text;
    for (const auto c : data) {
      text += std::format("{:02x}", static_cast<std::uint8_t>(c));
    }
    return text;
  }

  std::string from_hex(std::string_view hex) {
    std::string out;
    for (std::size_t i = 0; i + 1 < hex.size(); i += 2) {
      out.push_back(static_cast<char>(std::stoi(std::string {hex.substr(i, 2)}, nullptr, 16)));
    }
    return out;
  }
}  // namespace

/**
 * @brief Runs a clipboard service with a simulated clipboard.
 */
class ClipboardServiceTest: public BaseTest {
protected:
  clipboard::service_t &start(clipboard::options_t options = {}) {
    options.poll_interval = 5ms;
    options.cache_path = folder;
    service = std::make_unique<clipboard::service_t>(std::make_unique<fake_pasteboard_t>(state), options);
    return *service;
  }

  std::shared_ptr<clipboard::channel_t> connect(const std::string &client) {
    auto channel = service->attach(client);
    // The first poll must see the baseline before the test copies anything
    std::this_thread::sleep_for(30ms);
    return channel;
  }

  void TearDown() override {
    service.reset();
    std::error_code ec;
    std::filesystem::remove_all(folder, ec);
    BaseTest::TearDown();
  }

  std::shared_ptr<fake_state_t> state = std::make_shared<fake_state_t>();
  std::filesystem::path folder = std::filesystem::path {SUNSHINE_TEST_BIN_DIR} / ("clipboard-cache-" + clipboard::random_hex(8));
  std::unique_ptr<clipboard::service_t> service;
};

TEST_F(ClipboardServiceTest, SendsOnlyChangesMadeDuringSession) {
  state->copy(clipboard::content_t {"before", {}, {}});
  start();
  const auto channel = connect("ipad");
  EXPECT_TRUE(next_frame(*channel, 50ms).empty());

  state->copy(clipboard::content_t {"during", PNG, {}});
  const auto first = next_frame(*channel);
  const auto second = next_frame(*channel);
  const auto text = clipboard::decode_frame(first);
  const auto image = clipboard::decode_frame(second);
  ASSERT_TRUE(text);
  ASSERT_TRUE(image);
  EXPECT_EQ(text->kind, kind_e::text);
  EXPECT_EQ(text->payload, "during");
  EXPECT_EQ(image->kind, kind_e::png);
  EXPECT_NE(text->token, 0U);
  EXPECT_EQ(text->token, image->token);

  // Content that appears shortly after the clipboard was cleared is not missed
  state->copy(std::nullopt);
  std::this_thread::sleep_for(8ms);
  {
    std::lock_guard lock {state->mutex};
    state->content = clipboard::content_t {"late", {}, {}};
  }
  EXPECT_TRUE(next_frame(*channel).ends_with("late"));

  state->copy(std::nullopt);  // private content
  EXPECT_TRUE(next_frame(*channel, 50ms).empty());
}

TEST_F(ClipboardServiceTest, AppliesClientContentWithoutEcho) {
  auto &active = start();
  const auto first = connect("ipad");
  const auto second = connect("iphone");
  active.receive(first, make_frame(kind_e::text, "a\r\nb"));
  ASSERT_TRUE(wait_for([&] {
    return state->text() == "a\r\nb";
  }));

  // Other sessions receive the value, its sender does not
  const auto forwarded = next_frame(*second);
  ASSERT_TRUE(clipboard::decode_frame(forwarded));
  EXPECT_EQ(clipboard::decode_frame(forwarded)->payload, "a\r\nb");

  // A clipboard manager that writes the same value again does not cause an echo either
  state->copy(clipboard::content_t {"a\nb", {}, {}});
  EXPECT_TRUE(next_frame(*first, 50ms).empty());

  // The client reports its own clipboard change after applying a host value
  state->copy(clipboard::content_t {"host", {}, {}});
  EXPECT_FALSE(next_frame(*first).empty());
  const auto writes = state->write_count();
  active.receive(first, make_frame(kind_e::text, "host"));
  std::this_thread::sleep_for(50ms);
  EXPECT_EQ(state->write_count(), writes);
}

TEST_F(ClipboardServiceTest, IgnoresInvalidClientContent) {
  auto &active = start();
  const auto channel = connect("ipad");
  active.receive(channel, "");
  active.receive(channel, std::string(70000, 'a'));
  active.receive(channel, "\x01\x06\0\0\0\0\0\0\0\0"sv);
  active.receive(channel, make_frame(kind_e::text, "a\0b"sv));
  active.receive(channel, make_frame(kind_e::text, "\xFF"));
  active.receive(channel, make_frame(kind_e::png, "GIF89a"));
  active.receive(channel, make_frame(kind_e::reference, R"({"id":"missing","mime":"image/png","size":1})"));
  active.receive(channel, make_frame(kind_e::file_offer, "{}"));
  active.receive(channel, make_frame(kind_e::text, "valid"));
  ASSERT_TRUE(wait_for([&] {
    return state->text() == "valid";
  }));
  EXPECT_EQ(state->write_count(), 1);

  active.detach(channel);
  active.receive(channel, make_frame(kind_e::text, "late"));
  std::this_thread::sleep_for(50ms);
  EXPECT_EQ(state->text(), "valid");
}

TEST_F(ClipboardServiceTest, HonorsDirection) {
  auto &to_client = start({.to_host = false});
  auto channel = connect("ipad");
  to_client.receive(channel, make_frame(kind_e::text, "from client"));
  state->copy(clipboard::content_t {"from host", {}, {}});
  EXPECT_FALSE(next_frame(*channel).empty());
  EXPECT_EQ(state->write_count(), 0);
  EXPECT_EQ(to_client.upload_blob("ipad", "image/png", PNG).status, 403);

  auto &to_host = start({.to_client = false});
  channel = connect("ipad");
  state->copy(clipboard::content_t {"from host", {}, {}});
  EXPECT_TRUE(next_frame(*channel, 50ms).empty());
  to_host.receive(channel, make_frame(kind_e::text, "from client"));
  EXPECT_TRUE(wait_for([&] {
    return state->text() == "from client";
  }));
}

TEST_F(ClipboardServiceTest, TransfersLargeContentThroughHttps) {
  auto &active = start();
  https_fixture_t https {active};
  const auto large = std::string(clipboard::INLINE_LIMIT, 'a');
  const SimpleWeb::CaseInsensitiveMultimap mime {{"X-Clipboard-Mime", "text/plain;charset=utf-8"}};
  constexpr auto endpoint = "/api/v1/clipboard/blob";

  EXPECT_EQ(https.request("POST", endpoint, large, mime).status, 403) << "no active session";
  const auto channel = connect(https.certificate);
  // The server answers and closes before it reads the request, which can interrupt a client that is still sending
  // a large body.
  EXPECT_EQ(https.request("POST", endpoint, "a", mime, "stranger").status, 401);
  EXPECT_EQ(https.request("POST", endpoint, large).status, 400);
  EXPECT_EQ(https.request("POST", endpoint, large, {{"X-Clipboard-Mime", "text/html"}}).status, 400);
  EXPECT_EQ(https.request("POST", endpoint, "", mime).status, 400);
  EXPECT_EQ(https.request("POST", endpoint, std::string(clipboard::MAX_BLOB_SIZE + 1, 'a'), mime).status, 413);

  // Client to host
  const auto uploaded = https.request("POST", endpoint, large, mime);
  ASSERT_EQ(uploaded.status, 200);
  const auto id = nlohmann::json::parse(uploaded.body).at("id").get<std::string>();
  EXPECT_EQ(https.request("GET", endpoint + "/"s + id).body, large);
  const auto wrong_size = clipboard::serialize_reference({id, "text/plain;charset=utf-8", large.size() - 1});
  active.receive(channel, make_frame(kind_e::reference, wrong_size));
  const auto stranger = active.attach("other client");
  active.receive(stranger, make_frame(kind_e::reference, clipboard::serialize_reference({id, "text/plain;charset=utf-8", large.size()})));
  std::this_thread::sleep_for(50ms);
  EXPECT_EQ(state->write_count(), 0);
  active.receive(channel, make_frame(kind_e::reference, clipboard::serialize_reference({id, "text/plain;charset=utf-8", large.size()})));
  EXPECT_TRUE(wait_for([&] {
    return state->text() == large;
  }));

  // Host to client
  const auto image = PNG + std::string(clipboard::INLINE_LIMIT, 'b');
  state->copy(clipboard::content_t {{}, image, {}});
  const auto bytes = next_frame(*channel);
  const auto frame = clipboard::decode_frame(bytes);
  ASSERT_TRUE(frame);
  ASSERT_EQ(frame->kind, kind_e::reference);
  const auto reference = clipboard::parse_reference(frame->payload);
  ASSERT_TRUE(reference);
  EXPECT_EQ(reference->size, image.size());
  EXPECT_EQ(https.request("GET", endpoint + "/"s + reference->id).body, image);
  EXPECT_EQ(https.request("GET", endpoint + "/"s + reference->id, "", {}, "stranger").status, 401);
  EXPECT_EQ(https.request("GET", endpoint + "/"s + std::string(128, 'a')).status, 404);
  EXPECT_EQ(https.request("GET", endpoint + "/"s + std::string(129, 'a')).status, 404);

  active.detach(channel);
  EXPECT_EQ(https.request("GET", endpoint + "/"s + reference->id).status, 403);
}

TEST_F(ClipboardServiceTest, KeepsFilesDisabledByDefault) {
  auto &active = start();
  const auto channel = connect("ipad");
  state->copy(clipboard::content_t {{}, {}, {std::filesystem::path {SUNSHINE_TEST_BIN_DIR}}});
  EXPECT_TRUE(next_frame(*channel, 50ms).empty());
  active.receive(channel, make_frame(kind_e::file_offer, clipboard::serialize_file_offer({std::string(64, 'a'), {{"a", 1, false, 0}}, 1, 60})));
  EXPECT_TRUE(next_frame(*channel, 50ms).empty());
  EXPECT_EQ(active.upload_blob("ipad", clipboard::MIME_FILE_OFFER, "{}").status, 403);
  EXPECT_EQ(active.upload_chunk("ipad", std::string(32, 'a'), "", "a").status, 403);
  clipboard::reply_t reply;
  EXPECT_EQ(active.download_file("ipad", std::string(64, 'a'), 0, reply).status, 403);
}

#ifndef _WIN32
TEST_F(ClipboardServiceTest, KeepsNewerClipboardInsteadOfReceivedFiles) {
  auto &active = start({.files = true});
  const auto channel = connect("ipad");
  const auto offer = make_frame(kind_e::file_offer, clipboard::serialize_file_offer({std::string(64, 'a'), {{"a", 1, false, 0}}, 1, 60}));
  active.receive(channel, offer);
  const auto bytes = next_frame(*channel);
  const auto pull = clipboard::parse_file_pull(clipboard::decode_frame(bytes).value().payload);
  ASSERT_TRUE(pull);
  state->copy(clipboard::content_t {"newer", {}, {}});
  EXPECT_EQ(active.upload_chunk("ipad", pull->ticket, "", "1").status, 204);
  EXPECT_TRUE(wait_for([&] {
    std::lock_guard lock {state->mutex};
    return state->marked.size() == 1;
  }));
  std::this_thread::sleep_for(20ms);
  EXPECT_EQ(state->write_count(), 0);

  // A repeated offer is ignored
  while (channel->pop()) {
  }
  active.receive(channel, offer);
  EXPECT_TRUE(next_frame(*channel, 50ms).empty());
}
#endif

TEST_F(ClipboardServiceTest, MatchesEncryptedControlVectors) {
  const auto key = test_key();
  EXPECT_EQ(to_hex(stream::test_encode_clipboard(key, 9, clipboard::encode_frame(kind_e::text, 7, "你好").value())), "010028000900000083d998ea1c0455a63fcd820ab1df3cd062183066941fc5f7dd78136b90af0d74c3129390");

  auto &active = start();
  const auto channel = connect("ipad");
  const auto packet = from_hex("01002400050000001b52b89438af52c08e2e0969c85dff6e7c86ced8ba5d3575f4915bfb44fb0e62");
  EXPECT_TRUE(stream::test_receive_clipboard(key, packet, &active, channel));
  EXPECT_TRUE(wait_for([&] {
    return state->text() == "hi";
  }));
  EXPECT_TRUE(next_frame(*channel, 50ms).empty());

  // Without a clipboard session the frame is consumed silently
  EXPECT_TRUE(stream::test_receive_clipboard(key, packet, nullptr, nullptr));

  const std::string largest(clipboard::MAX_FRAME_SIZE - clipboard::FRAME_HEADER_SIZE, 'a');
  EXPECT_EQ(stream::test_encode_clipboard(key, 0, clipboard::encode_frame(kind_e::text, 1, largest).value()).size(), 65528U);
}

TEST_F(ClipboardServiceTest, AdvertisesFlagsOnlyWhenAvailable) {
  const auto original = config::clipboard.enabled;
  auto restore = util::fail_guard([original] {
    config::clipboard.enabled = original;
  });
  config::clipboard.enabled = false;
  EXPECT_FALSE(clipboard::available());
  EXPECT_EQ(client_ext::feature_flags(0, "VoidLink"), 0U);
  config::clipboard.enabled = true;
  EXPECT_EQ(clipboard::available(), platf::has_pasteboard());
  EXPECT_EQ(client_ext::feature_flags(0, "VoidLink"), platf::has_pasteboard() ? 0x0CU : 0U);
  EXPECT_EQ(client_ext::feature_flags(0, "Moonlight"), 0x04U);
}
