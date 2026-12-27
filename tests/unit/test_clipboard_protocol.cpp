/**
 * @file tests/unit/test_clipboard_protocol.cpp
 * @brief Test the wire formats and storage in src/clipboard/.
 */
// test includes
#include "../tests_common.h"

// standard includes
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>

// local includes
#include <src/clipboard/blob_store.h>
#include <src/clipboard/file_transfer.h>
#include <src/clipboard/protocol.h>
#include <src/utility.h>

using namespace std::literals;
namespace fs = std::filesystem;

namespace {
  const auto OFFER_ID = [] {
    std::string id;
    for (int i = 0; i < 32; ++i) {
      id += "ab";
    }
    return id;
  }();

  std::string bytes(std::string_view hex) {
    std::string out;
    for (std::size_t i = 0; i + 1 < hex.size(); i += 2) {
      out.push_back(static_cast<char>(std::stoi(std::string {hex.substr(i, 2)}, nullptr, 16)));
    }
    return out;
  }

  std::string offer_json(std::string_view files, std::string_view total = "4", std::string_view extra = "") {
    return std::format(R"({{"version":2,"type":"files","source":"clipboard","expires_in":3600,"id":"{}","total_size":{},"files":[{}]{}}})", OFFER_ID, total, files, extra);
  }

  bool accepts(const std::string &json) {
    return clipboard::parse_file_offer(json, clipboard::fold_ascii).has_value();
  }
}  // namespace

TEST(ClipboardFrameTest, MatchesReferenceVectors) {
  const auto hi = clipboard::decode_frame(bytes("010100000000020000006869"));
  ASSERT_TRUE(hi);
  EXPECT_EQ(hi->kind, clipboard::kind_e::text);
  EXPECT_EQ(hi->token, 0U);

  EXPECT_EQ(clipboard::encode_frame(clipboard::kind_e::text, 7, "你好"), bytes("01010700000006000000e4bda0e5a5bd"));

  constexpr auto reference = R"({"id":"3f2b8c1e-7d4a-4c6b-9e0f-112233445566","mime":"image/png","size":70000})"sv;
  const auto frame = clipboard::encode_frame(clipboard::kind_e::reference, 0, clipboard::serialize_reference({"3f2b8c1e-7d4a-4c6b-9e0f-112233445566", "image/png", 70000}));
  EXPECT_EQ(frame, bytes("0103000000004d000000") + std::string {reference});

  const auto pull = clipboard::encode_frame(clipboard::kind_e::file_pull, 0, clipboard::serialize_file_pull({"0123456789abcdef0123456789abcdef", OFFER_ID, 0, 0, 4}));
  EXPECT_EQ(pull, bytes("01050000000095000000") + R"({"id":")" + OFFER_ID + R"(","index":0,"length":4,"offset":0,"ticket":"0123456789abcdef0123456789abcdef"})");
}

TEST(ClipboardFrameTest, RejectsMalformedFrames) {
  for (const auto hex : {
         "",
         "01",
         "010100000000000000",  // truncated header
         "010100000000030000006869",  // length too large
         "010100000000010000006869",  // length too small
         "0101000000000200008068",  // length with the high bit set
         "02010000000000000000",  // version
         "01000000000000000000",  // kind
         "01060000000000000000",  // kind
       }) {
    EXPECT_FALSE(clipboard::decode_frame(bytes(hex))) << hex;
  }
}

TEST(ClipboardFrameTest, EnforcesSizeLimit) {
  const std::string largest(clipboard::MAX_FRAME_SIZE - clipboard::FRAME_HEADER_SIZE, 'a');
  const auto frame = clipboard::encode_frame(clipboard::kind_e::text, 1, largest);
  ASSERT_TRUE(frame);
  EXPECT_EQ(frame->size(), 65500U);
  EXPECT_TRUE(clipboard::decode_frame(*frame));

  EXPECT_FALSE(clipboard::encode_frame(clipboard::kind_e::text, 1, largest + 'a'));
  auto oversized = *frame + 'a';
  ++oversized[6];
  EXPECT_FALSE(clipboard::decode_frame(oversized));
}

TEST(ClipboardReferenceTest, ValidatesEveryField) {
  EXPECT_TRUE(clipboard::parse_reference(R"({"id":"a_-9","mime":"image\/png","size":67108864})"));
  EXPECT_TRUE(clipboard::parse_reference(R"({"id":"a","mime":"text/plain;charset=utf-8","size":1})"));
  for (const auto json : {
         R"(not json)",
         R"([])",
         R"({"id":"a","mime":"image/png"})",
         R"({"id":"a","mime":"image/png","size":-1})",
         R"({"id":"a","mime":"image/png","size":1.5})",
         R"({"id":"a","mime":"image/png","size":"1"})",
         R"({"id":"a","mime":"image/png","size":67108865})",
         R"({"id":"","mime":"image/png","size":1})",
         R"({"id":"../a","mime":"image/png","size":1})",
         R"({"id":5,"mime":"image/png","size":1})",
         R"({"id":"a","mime":"text/html","size":1})",
       }) {
    EXPECT_FALSE(clipboard::parse_reference(json)) << json;
  }
  EXPECT_TRUE(clipboard::is_blob_id(std::string(128, 'a')));
  EXPECT_FALSE(clipboard::is_blob_id(std::string(129, 'a')));
}

TEST(ClipboardContentTest, ValidatesText) {
  EXPECT_TRUE(clipboard::is_valid_text("héllo 你好 😀"));
  EXPECT_TRUE(clipboard::is_valid_text(""));
  for (const auto text : {"a\0b"sv, "\xC0\x80"sv, "\xE4\xBD"sv, "\xED\xA0\x80"sv, "\xF4\x90\x80\x80"sv, "\xFF"sv, "\x80"sv}) {
    EXPECT_FALSE(clipboard::is_valid_text(text));
  }
}

TEST(ClipboardContentTest, ValidatesPngHeader) {
  const auto header = bytes("89504e470d0a1a0a0000000d49484452");
  EXPECT_TRUE(clipboard::is_valid_png(header + bytes("00002000000010000806000000")));  // 8192x4096 is the limit
  EXPECT_FALSE(clipboard::is_valid_png(header + bytes("00002000000010010806000000")));
  EXPECT_FALSE(clipboard::is_valid_png(header + bytes("ffffffffffffffff0806000000")));
  EXPECT_FALSE(clipboard::is_valid_png(header + bytes("00000000000010000806000000")));
  EXPECT_FALSE(clipboard::is_valid_png(header + bytes("000020")));
  EXPECT_FALSE(clipboard::is_valid_png("GIF89a"));
}

TEST(ClipboardOfferTest, RoundTrips) {
  const auto offer = clipboard::parse_file_offer(offer_json(R"({"path":"dir","size":0,"dir":true,"mtime":0},{"path":"dir/a.txt","size":4,"dir":false,"mtime":1766700000})"), clipboard::fold_ascii);
  ASSERT_TRUE(offer);
  ASSERT_EQ(offer->files.size(), 2U);
  EXPECT_TRUE(offer->files[0].directory);
  EXPECT_EQ(offer->files[1].path, "dir/a.txt");
  EXPECT_EQ(offer->files[1].mtime, 1766700000);
  EXPECT_EQ(offer->total_size, 4U);

  const auto again = clipboard::parse_file_offer(clipboard::serialize_file_offer(*offer), clipboard::fold_ascii);
  ASSERT_TRUE(again);
  EXPECT_EQ(again->files.size(), 2U);
  EXPECT_EQ(again->id, OFFER_ID);
}

TEST(ClipboardOfferTest, RejectsInvalidOffers) {
  constexpr auto file = R"({"path":"a.txt","size":4,"dir":false})"sv;
  ASSERT_TRUE(accepts(offer_json(file)));
  EXPECT_FALSE(accepts(offer_json(file, "5")));
  EXPECT_FALSE(accepts(offer_json("", "0")));
  EXPECT_FALSE(accepts(offer_json(R"({"path":"a/b.txt","size":4,"dir":false})")));  // missing parent
  EXPECT_FALSE(accepts(offer_json(R"({"path":"a","size":0,"dir":false},{"path":"a/b","size":4,"dir":false})")));  // parent is a file
  EXPECT_FALSE(accepts(offer_json(R"({"path":"A.txt","size":4,"dir":false},{"path":"a.txt","size":0,"dir":false})")));  // duplicate
  EXPECT_FALSE(accepts(offer_json(R"({"path":"a","size":4,"dir":true})")));  // folder with a size
  EXPECT_FALSE(accepts(offer_json(R"({"path":"a","size":4})")));
  EXPECT_FALSE(accepts(offer_json(R"({"path":"a","size":-4,"dir":false})")));
  EXPECT_FALSE(accepts(offer_json(R"({"path":"a","size":9007199254740991,"dir":false},{"path":"b","size":9007199254740991,"dir":false})", "4")));
  EXPECT_FALSE(accepts(offer_json("5")));
  EXPECT_FALSE(accepts(R"({"version":2,"type":"files","id":"AB","files":[]})"));
  EXPECT_FALSE(accepts(std::string(1000, '[')));

  for (const auto path : {"", "/a", "a/", "a//b", ".", "..", "../a", "a/../../b", "a\\\\b", "C:a", "a?", "a.", "a ", "nul", "COM1.txt", "a\\u0000b", "a\\nb"}) {
    EXPECT_FALSE(accepts(offer_json(std::format(R"({{"path":"{}","size":4,"dir":false}})", path)))) << path;
  }
}

TEST(ClipboardOfferTest, EnforcesLimits) {
  const auto with_path = [](std::size_t length) {
    return offer_json(std::format(R"({{"path":"{}","size":4,"dir":false}})", std::string(length, 'a')));
  };
  EXPECT_TRUE(accepts(with_path(259)));
  EXPECT_FALSE(accepts(with_path(260)));

  std::string files;
  for (std::size_t i = 0; i < clipboard::MAX_FILE_ENTRIES; ++i) {
    files += std::format(R"({}{{"path":"{}","size":0,"dir":false}})", i ? "," : "", i);
  }
  EXPECT_TRUE(accepts(offer_json(files, "0")));
  EXPECT_FALSE(accepts(offer_json(files + R"(,{"path":"x","size":0,"dir":false})", "0")));
  EXPECT_FALSE(accepts(offer_json("", "0", std::string(clipboard::MAX_OFFER_SIZE, ' '))));
}

TEST(ClipboardPullTest, ValidatesEveryField) {
  const auto json = [](std::string_view ticket, std::string_view index, std::string_view length) {
    return std::format(R"({{"ticket":"{}","id":"{}","index":{},"offset":0,"length":{}}})", ticket, OFFER_ID, index, length);
  };
  constexpr auto ticket = "0123456789abcdef0123456789abcdef"sv;
  EXPECT_TRUE(clipboard::parse_file_pull(json(ticket, "9999", "4194304")));
  EXPECT_FALSE(clipboard::parse_file_pull(json(ticket, "10000", "1")));
  EXPECT_FALSE(clipboard::parse_file_pull(json(ticket, "0", "4194305")));
  EXPECT_FALSE(clipboard::parse_file_pull(json(ticket, "0", "0")));
  EXPECT_FALSE(clipboard::parse_file_pull(json("0123", "0", "1")));
}

TEST(ClipboardNameTest, SanitizesNames) {
  EXPECT_EQ(clipboard::sanitize_name("report.pdf"), "report.pdf");
  EXPECT_EQ(clipboard::sanitize_name("a:b?/c"), "a_b__c");
  EXPECT_EQ(clipboard::sanitize_name("trailing. ."), "trailing");
  EXPECT_EQ(clipboard::sanitize_name(".."), "_");
  EXPECT_EQ(clipboard::sanitize_name("CON.txt"), "_CON.txt");
  EXPECT_EQ(clipboard::sanitize_name("a\u202Egpj.exe"), "a_gpj.exe");
  EXPECT_EQ(clipboard::sanitize_name("bad\xFFname"), "bad_name");

  std::string long_name;
  for (int i = 0; i < 100; ++i) {
    long_name += "你";
  }
  const auto shortened = clipboard::sanitize_name(long_name + ".txt");
  EXPECT_LE(shortened.size(), 200U);
  EXPECT_TRUE(shortened.ends_with("你.txt"));
  EXPECT_TRUE(clipboard::is_valid_name(shortened));

  clipboard::unique_paths_t unique {clipboard::fold_ascii};
  EXPECT_EQ(unique.add("", "a.txt"), "a.txt");
  EXPECT_EQ(unique.add("", "A.txt"), "A (2).txt");
  EXPECT_EQ(unique.add("", "a.txt"), "a (3).txt");
  EXPECT_EQ(unique.add("dir", "a.txt"), "dir/a.txt");
}

TEST(ClipboardBlobStoreTest, ExpiresAndEvictsBlobs) {
  clipboard::blob_store_t store {10};
  const auto start = clipboard::blob_store_t::clock_t::now();
  EXPECT_TRUE(store.put({"", "text/plain", ""}, start).empty());
  EXPECT_TRUE(store.put({"", "text/plain", std::string(11, 'a')}, start).empty());

  const auto first = store.put({"", "text/plain", "aaaa"}, start);
  const auto second = store.put({"", "text/plain", "bbbb"}, start + 1s);
  EXPECT_TRUE(clipboard::is_blob_id(first));
  EXPECT_NE(first, second);
  ASSERT_TRUE(store.get(first, start + 2s));
  EXPECT_EQ(store.get(first, start + 2s)->data, "aaaa");
  EXPECT_EQ(store.size(), 8U);

  const auto third = store.put({"", "text/plain", "cccc"}, start + 2s);
  EXPECT_FALSE(store.get(first, start + 2s));
  EXPECT_TRUE(store.get(second, start + 2s));
  EXPECT_EQ(store.size(), 8U);

  EXPECT_TRUE(store.get(third, start + 61s));
  EXPECT_FALSE(store.get(second, start + 61s));
  store.expire(start + 62s);
  EXPECT_EQ(store.size(), 0U);
}

#ifndef _WIN32
/**
 * @brief Runs file transfers inside a private temporary folder.
 */
class ClipboardFileTest: public BaseTest {
protected:
  void SetUp() override {
    BaseTest::SetUp();
    folder = fs::canonical(fs::temp_directory_path()) / ("clipboard-" + clipboard::random_hex(8));
    ASSERT_TRUE(fs::create_directory(folder));
  }

  void TearDown() override {
    std::error_code ec;
    fs::remove_all(folder, ec);
    BaseTest::TearDown();
  }

  fs::path create(const fs::path &name, std::string_view content) const {
    fs::create_directories((folder / name).parent_path());
    std::ofstream {folder / name, std::ios::binary} << content;
    return folder / name;
  }

  static std::string load(const fs::path &path) {
    std::stringstream content;
    content << std::ifstream {path, std::ios::binary}.rdbuf();
    return content.str();
  }

  static clipboard::file_offer_t make_offer(std::vector<clipboard::file_entry_t> files) {
    clipboard::file_offer_t offer {OFFER_ID, std::move(files), 0, 3600};
    for (const auto &file : offer.files) {
      offer.total_size += file.size;
    }
    return offer;
  }

  std::size_t cached_transfers() const {
    std::error_code ec;
    return static_cast<std::size_t>(std::distance(fs::directory_iterator {folder / "cache", ec}, fs::directory_iterator {}));
  }

  clipboard::incoming_files_t make_incoming(clipboard::incoming_limits_t limits = {}) const {
    return {folder / "cache", limits, clipboard::fold_ascii};
  }

  clipboard::outgoing_files_t outgoing {clipboard::fold_ascii, [](std::string_view name) {
                                          return std::string {name};
                                        }};
  fs::path folder;
};

TEST_F(ClipboardFileTest, OffersFoldersWithoutLinks) {
  create("dir/b:c.txt", "1234");
  create("dir/sub/d", "56");
  create("secret", "x");
  fs::create_symlink(folder / "secret", folder / "dir/link");
  const auto offer = outgoing.add({folder / "dir/", folder / "missing"});
  ASSERT_TRUE(offer);
  std::vector<std::string> paths;
  for (const auto &file : offer->files) {
    paths.push_back(file.path);
  }
  EXPECT_EQ(paths, (std::vector<std::string> {"dir", "dir/b_c.txt", "dir/sub", "dir/sub/d"}));
  EXPECT_EQ(offer->total_size, 6U);
  EXPECT_TRUE(accepts(clipboard::serialize_file_offer(*offer)));

  auto opened = outgoing.open(offer->id, 1);
  ASSERT_EQ(opened.status, 200);
  std::string content(4, '\0');
  EXPECT_TRUE(opened.file.read_exact(content.data(), content.size()));
  EXPECT_EQ(content, "1234");
  EXPECT_FALSE(opened.file.read_exact(content.data(), 1));

  EXPECT_EQ(outgoing.open(offer->id, 0).status, 404);
  EXPECT_EQ(outgoing.open(offer->id, 4).status, 404);
  EXPECT_EQ(outgoing.open(OFFER_ID, 0).status, 404);
  EXPECT_EQ(outgoing.open(offer->id, 1, clipboard::file_clock_t::now() + 1h).status, 410);
}

TEST_F(ClipboardFileTest, RefusesFilesChangedAfterTheOffer) {
  const auto modified = create("modified", "1234");
  const auto replaced = create("replaced", "1234");
  const auto offer = outgoing.add({modified, replaced});
  ASSERT_TRUE(offer);
  std::ofstream {modified, std::ios::app} << "5";
  fs::remove(replaced);
  fs::create_symlink(modified, replaced);
  EXPECT_EQ(outgoing.open(offer->id, 0).status, 409);
  EXPECT_EQ(outgoing.open(offer->id, 1).status, 409);
}

TEST_F(ClipboardFileTest, KeepsLimitedNumberOfOffers) {
  const auto path = create("a", "1");
  const auto first = outgoing.add({path});
  ASSERT_TRUE(first);
  for (std::size_t i = 0; i < clipboard::outgoing_files_t::MAX_OFFERS; ++i) {
    ASSERT_TRUE(outgoing.add({path}));
  }
  EXPECT_EQ(outgoing.open(first->id, 0).status, 404);
  EXPECT_FALSE(outgoing.add({folder / "missing"}));
}

TEST_F(ClipboardFileTest, ReceivesFilesInChunks) {
  auto incoming = make_incoming();
  const std::string big = std::string(clipboard::MAX_PULL_LENGTH, 'a') + "tail";
  auto step = incoming.start(1, "client", make_offer({{"dir", 0, true, 0}, {"dir/big", big.size(), false, 1766700000}, {"empty", 0, false, 0}}));
  ASSERT_FALSE(step.failed);
  ASSERT_EQ(step.pulls.size(), 2U);
  EXPECT_EQ(step.pulls[1].offset, clipboard::MAX_PULL_LENGTH);
  EXPECT_EQ(step.pulls[1].length, 4U);

  // Chunks may arrive in any order
  const auto pulls = step.pulls;
  EXPECT_EQ(incoming.receive("other", pulls[1].ticket, "", "tail").status, 404);
  step = incoming.receive("client", pulls[1].ticket, "", "tail");
  EXPECT_EQ(step.status, 204);
  EXPECT_TRUE(step.completed.empty());
  EXPECT_EQ(incoming.receive("client", pulls[1].ticket, "", "tail").status, 404);
  step = incoming.receive("client", pulls[0].ticket, "", std::string_view {big}.substr(0, clipboard::MAX_PULL_LENGTH));
  EXPECT_EQ(step.status, 204);
  ASSERT_EQ(step.completed.size(), 3U);
  ASSERT_EQ(step.top_level.size(), 2U);
  EXPECT_EQ(load(step.completed[1]), big);
  EXPECT_EQ(step.top_level[0].filename(), "dir");
  EXPECT_EQ(fs::status(folder / "cache").permissions(), fs::perms::owner_all);
}

TEST_F(ClipboardFileTest, ConfirmsOffersWithoutContent) {
  auto incoming = make_incoming();
  auto step = incoming.start(1, "client", make_offer({{"a", 0, false, 0}, {"b", 0, false, 0}}));
  ASSERT_EQ(step.pulls.size(), 1U);
  EXPECT_EQ(step.pulls[0].length, 1U);
  step = incoming.receive("client", step.pulls[0].ticket, "", "");
  EXPECT_EQ(step.status, 204);
  EXPECT_EQ(step.completed.size(), 2U);
}

TEST_F(ClipboardFileTest, AbandonsFailedTransfers) {
  auto incoming = make_incoming();
  const auto offer = make_offer({{"a", 4, false, 0}});
  const auto now = clipboard::file_clock_t::now();

  auto step = incoming.start(1, "client", offer, now);
  ASSERT_EQ(step.pulls.size(), 1U);
  step = incoming.receive("client", step.pulls[0].ticket, "", "12345", now);
  EXPECT_EQ(step.status, 413);
  EXPECT_TRUE(step.failed);
  EXPECT_EQ(cached_transfers(), 0U);

  step = incoming.start(1, "client", offer, now);
  step = incoming.receive("client", step.pulls.at(0).ticket, "gone", "", now);
  EXPECT_EQ(step.status, 204);
  EXPECT_TRUE(step.failed);

  step = incoming.start(1, "client", offer, now);
  step = incoming.receive("client", step.pulls.at(0).ticket, "", "123", now);
  EXPECT_TRUE(step.failed);

  step = incoming.start(1, "client", offer, now);
  const auto late = step.pulls.at(0).ticket;
  EXPECT_EQ(incoming.receive("client", late, "", "1234", now + 1min).status, 410);

  step = incoming.start(1, "client", offer, now);
  incoming.expire(now + 1min);
  EXPECT_EQ(incoming.receive("client", step.pulls.at(0).ticket, "", "1234", now).status, 404);

  step = incoming.start(1, "client", offer, now);
  incoming.cancel(1);
  EXPECT_EQ(incoming.receive("client", step.pulls.at(0).ticket, "", "1234", now).status, 404);
  EXPECT_EQ(cached_transfers(), 0U);
}

TEST_F(ClipboardFileTest, EnforcesLimitsAndPrunesOldTransfers) {
  auto limited = make_incoming({.max_total_size = 4, .max_entries = 2});
  EXPECT_TRUE(limited.start(1, "client", make_offer({{"a", 5, false, 0}})).failed);
  EXPECT_TRUE(limited.start(1, "client", make_offer({{"a", 1, false, 0}, {"b", 1, false, 0}, {"c", 1, false, 0}})).failed);

  for (int i = 0; i < 4; ++i) {
    const auto step = limited.start(1, "client", make_offer({{"a", 1, false, 0}}));
    ASSERT_FALSE(step.failed);
    ASSERT_EQ(limited.receive("client", step.pulls.at(0).ticket, "", "1").completed.size(), 1U);
  }
  EXPECT_EQ(cached_transfers(), clipboard::incoming_files_t::MAX_KEPT_TRANSFERS);

  create("cache/keep.txt", "not a transfer");
  for (const auto &entry : fs::directory_iterator {folder / "cache"}) {
    fs::last_write_time(entry, fs::file_time_type::clock::now() - 25h);
  }
  limited.prune();
  EXPECT_EQ(cached_transfers(), 1U);
  EXPECT_TRUE(fs::exists(folder / "cache/keep.txt"));
}

TEST_F(ClipboardFileTest, RefusesLinkedCacheFolder) {
  fs::create_directory(folder / "elsewhere");
  fs::create_directory_symlink(folder / "elsewhere", folder / "cache");
  auto incoming = make_incoming();
  EXPECT_TRUE(incoming.start(1, "client", make_offer({{"a", 1, false, 0}})).failed);
  EXPECT_TRUE(fs::is_empty(folder / "elsewhere"));
}
#endif
