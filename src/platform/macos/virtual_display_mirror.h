/**
 * @file src/platform/macos/virtual_display_mirror.h
 * @brief Admission check for explicit virtual display mirroring, shared with the vd_helper process.
 */
#pragma once

#include <stdbool.h>
#include <string.h>

/**
 * @brief Report whether a hardware model identifies a macOS virtual machine.
 *
 * @param model Value of the `hw.model` sysctl, or NULL.
 * @return True for the VirtualMac model family.
 */
static inline bool vd_model_is_virtual_mac(const char *model) {
  return model && strncmp(model, "VirtualMac", strlen("VirtualMac")) == 0;
}

#ifdef __APPLE__
  #include <stdio.h>
  #include <sys/sysctl.h>

/**
 * @brief Decide whether a layout request may touch the display configuration.
 *
 * Native mirror transactions on VirtualMac have destroyed the online display topology and ended the
 * graphical session. Only explicit mirror requests are refused.
 *
 * @param layout Requested layout name, or NULL.
 * @return False when the request must be refused before any display change.
 */
static inline bool vd_mirror_request_allowed(const char *layout) {
  if (!layout || strcmp(layout, "mirror") != 0) {
    return true;
  }
  char model[128] = {0};
  size_t size = sizeof(model) - 1;
  if (sysctlbyname("hw.model", model, &size, NULL, 0) != 0 || !model[0]) {
    fprintf(stderr, "[virtual_display] Mirror request rejected: unable to read hardware model\n");
    return false;
  }
  if (!vd_model_is_virtual_mac(model)) {
    return true;
  }
  fprintf(stderr, "[virtual_display] Mirror request rejected on VirtualMac before display changes\n");
  return false;
}
#endif
