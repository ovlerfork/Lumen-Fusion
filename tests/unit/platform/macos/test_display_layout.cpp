/**
 * @file tests/unit/platform/macos/test_display_layout.cpp
 * @brief Test src/platform/macos/display_layout.* without changing the displays of the host.
 */
// Only compile these tests on macOS
#ifdef __APPLE__
  // test includes
  #include "../../../tests_common.h"

  // local includes
  #include <src/platform/macos/display_layout.h>

using origins_t = std::vector<platf::display_origin_t>;

TEST(DisplayLayoutTest, MovesTheDesktopSoThatTheTargetIsAtTheOrigin) {
  const origins_t origins {{1, 0, 0}, {3, 1512, -200}, {4, -1920, 40}};
  EXPECT_EQ(platf::origins_with_primary(origins, 3), (origins_t {{1, -1512, 200}, {3, 0, 0}, {4, -3432, 240}}));
}

TEST(DisplayLayoutTest, ChangesNothingForTheMainOrAMissingDisplay) {
  const origins_t origins {{1, 0, 0}, {3, 1512, 0}};
  EXPECT_FALSE(platf::origins_with_primary(origins, 1).has_value());
  EXPECT_FALSE(platf::origins_with_primary(origins, 9).has_value());
  EXPECT_FALSE(platf::origins_with_primary({}, 1).has_value());
}

TEST(DisplayLayoutTest, RefusesNamesThatAreNotDisplayIds) {
  const auto layout = platf::make_physical_layout();
  EXPECT_FALSE(layout->make_primary(""));
  EXPECT_FALSE(layout->make_primary("1x"));
  EXPECT_FALSE(layout->make_primary("-1"));
  layout->restore();
}
#endif
