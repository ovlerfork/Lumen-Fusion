/**
 * @file src/clipboard/protocol.cpp
 * @brief Definitions for the wire formats of the clipboard extension.
 */
// standard includes
#include <algorithm>
#include <array>
#include <cctype>
#include <format>
#include <utility>

// lib includes
#include <nlohmann/json.hpp>

// local includes
#include "protocol.h"
#include "src/crypto.h"

using namespace std::literals;

namespace clipboard {
  namespace {
    using json_t = nlohmann::json;

    constexpr std::uint8_t FRAME_VERSION = 1;  ///< Only frame version in use.
    constexpr std::size_t MAX_NAME_BYTES = 200;  ///< Longest sanitized name; leaves room for a counter within 255 bytes.
    constexpr std::size_t MAX_EXTENSION_BYTES = 32;  ///< Longest extension kept when a name is shortened.

    void append_u32(std::string &out, std::uint32_t value) {
      for (int shift = 0; shift < 32; shift += 8) {
        out.push_back(static_cast<char>((value >> shift) & 0xFF));
      }
    }

    std::uint32_t read_u32(std::string_view in, std::size_t offset) {
      std::uint32_t value = 0;
      for (std::size_t i = 0; i < 4; ++i) {
        value |= static_cast<std::uint32_t>(static_cast<std::uint8_t>(in[offset + i])) << (i * 8);
      }
      return value;
    }

    std::uint32_t read_u32_big(std::string_view in, std::size_t offset) {
      std::uint32_t value = 0;
      for (std::size_t i = 0; i < 4; ++i) {
        value = value << 8 | static_cast<std::uint8_t>(in[offset + i]);
      }
      return value;
    }

    /**
     * @brief Decode one UTF-8 code point.
     *
     * @param text Text to decode.
     * @param position Offset of the code point, advanced past it on success.
     * @return Code point, or `std::nullopt` for overlong, truncated or otherwise invalid sequences.
     */
    std::optional<char32_t> next_code_point(std::string_view text, std::size_t &position) {
      const auto lead = static_cast<std::uint8_t>(text[position]);
      if (lead < 0x80) {
        ++position;
        return lead;
      }

      std::size_t length;
      char32_t value;
      char32_t minimum;
      if ((lead & 0xE0) == 0xC0) {
        length = 2;
        value = lead & 0x1F;
        minimum = 0x80;
      } else if ((lead & 0xF0) == 0xE0) {
        length = 3;
        value = lead & 0x0F;
        minimum = 0x800;
      } else if ((lead & 0xF8) == 0xF0) {
        length = 4;
        value = lead & 0x07;
        minimum = 0x10000;
      } else {
        return std::nullopt;
      }

      if (text.size() - position < length) {
        return std::nullopt;
      }
      for (std::size_t i = 1; i < length; ++i) {
        const auto next = static_cast<std::uint8_t>(text[position + i]);
        if ((next & 0xC0) != 0x80) {
          return std::nullopt;
        }
        value = value << 6 | (next & 0x3F);
      }
      if (value < minimum || value > 0x10FFFF || (value >= 0xD800 && value <= 0xDFFF)) {
        return std::nullopt;
      }

      position += length;
      return value;
    }

    /**
     * @brief Parse a JSON object without throwing.
     *
     * @param text JSON text.
     * @return Parsed object, or a discarded value when the text is not an object.
     */
    json_t parse_object(std::string_view text) {
      auto value = json_t::parse(text, nullptr, false);
      return value.is_object() ? value : json_t(json_t::value_t::discarded);
    }

    std::optional<std::string> get_string(const json_t &object, const char *key) {
      const auto it = object.find(key);
      if (it == object.end() || !it->is_string()) {
        return std::nullopt;
      }
      return it->get<std::string>();
    }

    std::optional<std::uint64_t> get_unsigned(const json_t &object, const char *key, std::uint64_t maximum) {
      const auto it = object.find(key);
      if (it == object.end() || !it->is_number_unsigned()) {
        return std::nullopt;
      }
      const auto value = it->get<std::uint64_t>();
      return value <= maximum ? std::optional {value} : std::nullopt;
    }

    bool is_reserved_character(char32_t c) {
      return c < 0x20 || (c < 0x80 && "/\\:*?\"<>|"sv.contains(static_cast<char>(c)));
    }

    /**
     * @brief Check for characters that can disguise a file name.
     *
     * @param c Code point to check.
     * @return True for control characters and text-direction overrides.
     */
    bool is_deceptive_character(char32_t c) {
      return (c >= 0x7F && c < 0xA0) || c == 0x200E || c == 0x200F || (c >= 0x202A && c <= 0x202E) || (c >= 0x2066 && c <= 0x2069);
    }

    /**
     * @brief Check whether a name addresses a Windows device.
     *
     * @param name File or folder name.
     * @return True for reserved device names, with or without an extension.
     */
    bool is_device_name(std::string_view name) {
      auto base = std::string {name.substr(0, name.find('.'))};
      std::ranges::transform(base, base.begin(), [](unsigned char c) {
        return static_cast<char>(std::toupper(c));
      });

      if (base == "CON"sv || base == "PRN"sv || base == "AUX"sv || base == "NUL"sv) {
        return true;
      }
      if (!base.starts_with("COM"sv) && !base.starts_with("LPT"sv)) {
        return false;
      }
      const auto number = std::string_view {base}.substr(3);
      return (number.size() == 1 && number[0] >= '1' && number[0] <= '9') || number == "\u00B9"sv || number == "\u00B2"sv || number == "\u00B3"sv;
    }

    /**
     * @brief Shorten text without splitting a UTF-8 sequence.
     *
     * @param text Valid UTF-8 text.
     * @param bytes Maximum length in bytes.
     * @return Shortened text.
     */
    std::string_view truncate(std::string_view text, std::size_t bytes) {
      if (text.size() <= bytes) {
        return text;
      }
      while (bytes > 0 && (static_cast<std::uint8_t>(text[bytes]) & 0xC0) == 0x80) {
        --bytes;
      }
      return text.substr(0, bytes);
    }

    /**
     * @brief Split a file name into its stem and extension.
     *
     * @param name File name.
     * @return Stem and extension including the dot.
     */
    std::pair<std::string_view, std::string_view> split_extension(std::string_view name) {
      const auto dot = name.rfind('.');
      if (dot == std::string_view::npos || dot == 0 || name.size() - dot > MAX_EXTENSION_BYTES) {
        return {name, {}};
      }
      return {name.substr(0, dot), name.substr(dot)};
    }

    std::string_view parent_of(std::string_view path) {
      const auto slash = path.rfind('/');
      return slash == std::string_view::npos ? std::string_view {} : path.substr(0, slash);
    }

    bool is_valid_path(std::string_view path) {
      if (path.empty() || !is_valid_text(path) || utf16_length(path) > MAX_PATH_UNITS) {
        return false;
      }
      while (true) {
        const auto slash = path.find('/');
        if (!is_valid_name(path.substr(0, slash))) {
          return false;
        }
        if (slash == std::string_view::npos) {
          return true;
        }
        path.remove_prefix(slash + 1);
      }
    }
  }  // namespace

  std::string fold_ascii(std::string_view path) {
    std::string key {path};
    std::ranges::transform(key, key.begin(), [](char c) {
      return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    });
    return key;
  }

  std::optional<frame_t> decode_frame(std::string_view frame) {
    if (frame.size() < FRAME_HEADER_SIZE || frame.size() > MAX_FRAME_SIZE) {
      return std::nullopt;
    }

    const auto version = static_cast<std::uint8_t>(frame[0]);
    const auto kind = static_cast<std::uint8_t>(frame[1]);
    if (version != FRAME_VERSION || kind < std::to_underlying(kind_e::text) || kind > std::to_underlying(kind_e::file_pull)) {
      return std::nullopt;
    }
    if (read_u32(frame, 6) != frame.size() - FRAME_HEADER_SIZE) {
      return std::nullopt;
    }

    return frame_t {static_cast<kind_e>(kind), read_u32(frame, 2), frame.substr(FRAME_HEADER_SIZE)};
  }

  std::optional<std::string> encode_frame(kind_e kind, std::uint32_t token, std::string_view payload) {
    if (payload.size() > MAX_FRAME_SIZE - FRAME_HEADER_SIZE) {
      return std::nullopt;
    }

    std::string frame;
    frame.reserve(FRAME_HEADER_SIZE + payload.size());
    frame.push_back(static_cast<char>(FRAME_VERSION));
    frame.push_back(static_cast<char>(kind));
    append_u32(frame, token);
    append_u32(frame, static_cast<std::uint32_t>(payload.size()));
    frame.append(payload);
    return frame;
  }

  std::optional<reference_t> parse_reference(std::string_view json) {
    const auto object = parse_object(json);
    if (object.is_discarded()) {
      return std::nullopt;
    }

    auto id = get_string(object, "id");
    auto mime = get_string(object, "mime");
    const auto size = get_unsigned(object, "size", MAX_BLOB_SIZE);
    if (!id || !mime || !size || !is_blob_id(*id) || !is_supported_mime(*mime)) {
      return std::nullopt;
    }
    return reference_t {std::move(*id), std::move(*mime), *size};
  }

  std::string serialize_reference(const reference_t &reference) {
    return json_t {{"id", reference.id}, {"mime", reference.mime}, {"size", reference.size}}.dump();
  }

  std::optional<file_offer_t> parse_file_offer(std::string_view json, const fold_fn &fold) {
    if (json.size() > MAX_OFFER_SIZE) {
      return std::nullopt;
    }
    const auto object = parse_object(json);
    if (object.is_discarded()) {
      return std::nullopt;
    }

    auto id = get_string(object, "id");
    const auto files = object.find("files");
    if (!id || !is_lower_hex(*id, 64) || get_unsigned(object, "version", 2) != 2 || get_string(object, "type") != "files"s || files == object.end() || !files->is_array() || files->empty() || files->size() > MAX_FILE_ENTRIES) {
      return std::nullopt;
    }

    file_offer_t offer {std::move(*id), {}, 0, OFFER_LIFETIME};
    if (object.contains("expires_in")) {
      const auto lifetime = get_unsigned(object, "expires_in", MAX_JSON_INTEGER);
      if (!lifetime) {
        return std::nullopt;
      }
      offer.expires_in = static_cast<std::uint32_t>(std::min<std::uint64_t>(*lifetime, OFFER_LIFETIME));
    }

    std::set<std::string, std::less<>> seen;
    std::set<std::string, std::less<>> directories;
    offer.files.reserve(files->size());
    for (const auto &item : *files) {
      if (!item.is_object()) {
        return std::nullopt;
      }
      auto path = get_string(item, "path");
      const auto size = get_unsigned(item, "size", MAX_JSON_INTEGER);
      const auto directory = item.find("dir");
      if (!path || !size || directory == item.end() || !directory->is_boolean() || !is_valid_path(*path)) {
        return std::nullopt;
      }

      const auto is_directory = directory->get<bool>();
      const auto key = fold(*path);
      if (!seen.insert(key).second || (is_directory && *size != 0) || *size > MAX_JSON_INTEGER - offer.total_size) {
        return std::nullopt;
      }
      if (const auto parent = parent_of(*path); !parent.empty() && !directories.contains(fold(parent))) {
        return std::nullopt;
      }
      if (is_directory) {
        directories.insert(key);
      }

      const auto mtime = item.find("mtime");
      offer.total_size += *size;
      offer.files.push_back({std::move(*path), *size, is_directory, mtime != item.end() && mtime->is_number_integer() ? mtime->get<std::int64_t>() : 0});
    }

    if (object.contains("total_size") && get_unsigned(object, "total_size", MAX_JSON_INTEGER) != offer.total_size) {
      return std::nullopt;
    }
    return offer;
  }

  std::string serialize_file_offer(const file_offer_t &offer) {
    auto files = json_t::array();
    for (const auto &entry : offer.files) {
      files.push_back({{"path", entry.path}, {"size", entry.size}, {"dir", entry.directory}, {"mtime", entry.mtime}});
    }
    const json_t object {
      {"version", 2},
      {"type", "files"},
      {"source", "clipboard"},
      {"expires_in", offer.expires_in},
      {"id", offer.id},
      {"total_size", offer.total_size},
      {"files", std::move(files)},
    };
    return object.dump(-1, ' ', false, json_t::error_handler_t::replace);
  }

  std::optional<file_pull_t> parse_file_pull(std::string_view json) {
    const auto object = parse_object(json);
    if (object.is_discarded()) {
      return std::nullopt;
    }

    auto ticket = get_string(object, "ticket");
    auto id = get_string(object, "id");
    const auto index = get_unsigned(object, "index", MAX_FILE_ENTRIES - 1);
    const auto offset = get_unsigned(object, "offset", MAX_JSON_INTEGER);
    const auto length = get_unsigned(object, "length", MAX_PULL_LENGTH);
    if (!ticket || !is_lower_hex(*ticket, 32) || !id || !is_lower_hex(*id, 64) || !index || !offset || !length || *length == 0) {
      return std::nullopt;
    }
    return file_pull_t {std::move(*ticket), std::move(*id), static_cast<std::uint32_t>(*index), *offset, static_cast<std::uint32_t>(*length)};
  }

  std::string serialize_file_pull(const file_pull_t &pull) {
    return json_t {{"ticket", pull.ticket}, {"id", pull.id}, {"index", pull.index}, {"offset", pull.offset}, {"length", pull.length}}.dump();
  }

  bool is_supported_mime(std::string_view mime) {
    return mime == MIME_PNG || mime == MIME_TEXT || mime == MIME_TEXT_PLAIN || mime == MIME_FILE_OFFER;
  }

  bool is_blob_id(std::string_view id) {
    return !id.empty() && id.size() <= 128 && std::ranges::all_of(id, [](char c) {
      return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
    });
  }

  bool is_lower_hex(std::string_view text, std::size_t digits) {
    return text.size() == digits && std::ranges::all_of(text, [](char c) {
             return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
           });
  }

  bool is_valid_text(std::string_view text) {
    for (std::size_t position = 0; position < text.size();) {
      if (const auto c = next_code_point(text, position); !c || *c == 0) {
        return false;
      }
    }
    return true;
  }

  bool is_valid_png(std::string_view png) {
    constexpr auto signature = "\x89PNG\r\n\x1A\n\0\0\0\rIHDR"sv;
    if (png.size() < signature.size() + 8 || !png.starts_with(signature)) {
      return false;
    }
    const std::uint64_t width = read_u32_big(png, signature.size());
    const std::uint64_t height = read_u32_big(png, signature.size() + 4);
    return width > 0 && height > 0 && width * height <= MAX_IMAGE_PIXELS;
  }

  bool is_valid_name(std::string_view name) {
    if (name.empty() || name.ends_with('.') || name.ends_with(' ') || is_device_name(name)) {
      return false;
    }
    for (std::size_t position = 0; position < name.size();) {
      if (const auto c = next_code_point(name, position); !c || is_reserved_character(*c)) {
        return false;
      }
    }
    return true;
  }

  std::string sanitize_name(std::string_view name) {
    std::string clean;
    clean.reserve(name.size());
    for (std::size_t position = 0; position < name.size();) {
      const auto start = position;
      const auto c = next_code_point(name, position);
      if (!c) {
        ++position;
      }
      if (!c || is_reserved_character(*c) || is_deceptive_character(*c)) {
        clean.push_back('_');
      } else {
        clean.append(name.substr(start, position - start));
      }
    }

    if (clean.size() > MAX_NAME_BYTES) {
      const auto [stem, extension] = split_extension(clean);
      clean = std::string {truncate(stem, MAX_NAME_BYTES - extension.size())} + std::string {extension};
    }
    while (clean.ends_with('.') || clean.ends_with(' ')) {
      clean.pop_back();
    }
    if (clean.empty() || is_device_name(clean)) {
      clean.insert(clean.begin(), '_');
    }
    return clean;
  }

  std::size_t utf16_length(std::string_view text) {
    std::size_t units = 0;
    for (const auto c : text) {
      const auto byte = static_cast<std::uint8_t>(c);
      if ((byte & 0xC0) != 0x80) {
        units += byte >= 0xF0 ? 2 : 1;
      }
    }
    return units;
  }

  std::string random_hex(std::size_t bytes) {
    std::string text;
    text.reserve(bytes * 2);
    for (const auto byte : crypto::rand(bytes)) {
      text += std::format("{:02x}", static_cast<std::uint8_t>(byte));
    }
    return text;
  }

  unique_paths_t::unique_paths_t(fold_fn fold):
      fold(std::move(fold)) {
  }

  std::string unique_paths_t::add(const std::string &parent, std::string_view name) {
    const auto clean = sanitize_name(name);
    const auto prefix = parent.empty() ? std::string {} : parent + "/";
    auto path = prefix + clean;
    const auto [stem, extension] = split_extension(clean);
    for (int counter = 2; !used.insert(fold(path)).second; ++counter) {
      path = std::format("{}{} ({}){}", prefix, stem, counter, extension);
    }
    return path;
  }
}  // namespace clipboard
