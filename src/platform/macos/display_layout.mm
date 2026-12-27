/**
 * @file src/platform/macos/display_layout.mm
 * @brief Definitions for rearranging physical displays on macOS.
 */
// standard includes
#include <algorithm>
#include <array>
#include <charconv>
#include <string>

// platform includes
#include <CoreGraphics/CoreGraphics.h>

// local includes
#include "src/logging.h"
#include "src/platform/macos/display_layout.h"

using namespace std::literals;

namespace platf {
  std::optional<std::vector<display_origin_t>> origins_with_primary(std::vector<display_origin_t> origins, std::uint32_t id) {
    const auto target = std::ranges::find(origins, id, &display_origin_t::id);
    if (target == origins.end() || (target->x == 0 && target->y == 0)) {
      return std::nullopt;
    }

    const auto [target_id, x, y] = *target;
    for (auto &origin : origins) {
      origin.x -= x;
      origin.y -= y;
    }
    return origins;
  }

  namespace {
    /**
     * @brief Read the positions of all displays that show a part of the desktop.
     *
     * @return Positions, or no value when they can't be read or some displays are mirrored.
     */
    std::optional<std::vector<display_origin_t>> read_origins() {
      std::array<CGDirectDisplayID, 32> ids;
      std::uint32_t count = 0;
      if (CGGetOnlineDisplayList(static_cast<std::uint32_t>(ids.size()), ids.data(), &count) != kCGErrorSuccess) {
        return std::nullopt;
      }

      std::vector<display_origin_t> origins;
      for (std::uint32_t i = 0; i < count; ++i) {
        if (CGDisplayIsInMirrorSet(ids[i])) {
          return std::nullopt;
        }
        if (CGDisplayIsActive(ids[i])) {
          const auto bounds = CGDisplayBounds(ids[i]);
          origins.push_back({ids[i], static_cast<int>(bounds.origin.x), static_cast<int>(bounds.origin.y)});
        }
      }
      return origins;
    }

    /**
     * @brief Move the displays in one transaction.
     *
     * @param origins New positions.
     * @return False when macOS refused the change; the arrangement is then unchanged.
     */
    bool write_origins(const std::vector<display_origin_t> &origins) {
      CGDisplayConfigRef config = nullptr;
      if (CGBeginDisplayConfiguration(&config) != kCGErrorSuccess) {
        return false;
      }
      for (const auto &origin : origins) {
        if (CGConfigureDisplayOrigin(config, origin.id, origin.x, origin.y) != kCGErrorSuccess) {
          CGCancelDisplayConfiguration(config);
          return false;
        }
      }
      return CGCompleteDisplayConfiguration(config, kCGConfigureForAppOnly) == kCGErrorSuccess;
    }

    /**
     * @brief Rearranges the displays of this Mac with Quartz Display Services.
     */
    class physical_layout_t final: public display_selection::physical_layout_t {
    public:
      bool make_primary(const std::string &display_name) override {
        CGDirectDisplayID id = 0;
        if (const auto [end, error] = std::from_chars(display_name.data(), display_name.data() + display_name.size(), id); error != std::errc {} || end != display_name.data() + display_name.size()) {
          return false;
        }

        const auto origins = read_origins();
        if (!origins) {
          BOOST_LOG(warning) << "Can't change the main display while displays are mirrored"sv;
          return false;
        }
        const auto wanted = origins_with_primary(*origins, id);
        if (!wanted) {
          return false;
        }
        if (!write_origins(*wanted)) {
          BOOST_LOG(warning) << "Couldn't make display "sv << id << " the main display"sv;
          return false;
        }

        BOOST_LOG(info) << "Display "sv << id << " is the main display while streaming"sv;
        original = *origins;
        // macOS may adjust the positions, so remember what it made of them.
        applied = read_origins().value_or(*wanted);
        return true;
      }

      void restore() override {
        if (original.empty()) {
          return;
        }
        if (read_origins() != applied) {
          BOOST_LOG(info) << "The displays were rearranged during the stream; keeping the new arrangement"sv;
        } else if (!write_origins(original)) {
          BOOST_LOG(warning) << "Couldn't restore the main display"sv;
        }
        original.clear();
        applied.clear();
      }

    private:
      std::vector<display_origin_t> original;  ///< Positions before the change, or empty when there is none.
      std::vector<display_origin_t> applied;  ///< Positions after the change.
    };
  }  // namespace

  std::shared_ptr<display_selection::physical_layout_t> make_physical_layout() {
    return std::make_shared<physical_layout_t>();
  }
}  // namespace platf
