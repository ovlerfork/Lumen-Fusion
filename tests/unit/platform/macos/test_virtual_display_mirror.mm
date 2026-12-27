/**
 * @file tests/unit/platform/macos/test_virtual_display_mirror.mm
 * @brief Unit tests for src/platform/macos/virtual_display_mirror.h.
 */
// Only compile these tests on macOS
#ifdef __APPLE__
  // test includes
  #include "../../../tests_common.h"

  // standard includes
  #include <cstring>

  // platform includes
  #include <sys/sysctl.h>

namespace {
  const char *hardware_model = nullptr;  ///< Model reported to the code under test, or null for a failed lookup.

  int read_hardware_model(const char *name, void *value, size_t *size, void *, size_t) {
    if (std::strcmp(name, "hw.model") != 0 || !hardware_model || *size < std::strlen(hardware_model) + 1) {
      return -1;
    }
    *size = std::strlen(hardware_model) + 1;
    std::memcpy(value, hardware_model, *size);
    return 0;
  }
}  // namespace

  // Substitute only the model lookup; the production admission function runs unchanged.
  #define sysctlbyname read_hardware_model
  #include "src/platform/macos/virtual_display_mirror.h"
  #undef sysctlbyname

TEST(VirtualDisplayMirrorTest, IdentifiesVirtualMacModelFamily) {
  EXPECT_TRUE(vd_model_is_virtual_mac("VirtualMac2,1"));
  EXPECT_FALSE(vd_model_is_virtual_mac("Mac14,7"));
  EXPECT_FALSE(vd_model_is_virtual_mac("MacBookPro18,3"));
  EXPECT_FALSE(vd_model_is_virtual_mac(""));
  EXPECT_FALSE(vd_model_is_virtual_mac(nullptr));
}

TEST(VirtualDisplayMirrorTest, RejectsMirrorWithoutBlockingOtherLayouts) {
  for (const char *model : {"VirtualMac2,1", ""}) {
    hardware_model = model;
    EXPECT_FALSE(vd_mirror_request_allowed("mirror"));
    for (const char *layout : {"extend", "primary", "system", ""}) {
      EXPECT_TRUE(vd_mirror_request_allowed(layout));
    }
    EXPECT_TRUE(vd_mirror_request_allowed(nullptr));
  }
  hardware_model = nullptr;
  EXPECT_FALSE(vd_mirror_request_allowed("mirror"));
  EXPECT_TRUE(vd_mirror_request_allowed("extend"));
  hardware_model = "Mac14,7";
  EXPECT_TRUE(vd_mirror_request_allowed("mirror"));
}
#endif
