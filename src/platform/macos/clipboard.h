/**
 * @file src/platform/macos/clipboard.h
 * @brief Declarations for the macOS pasteboard backend of clipboard synchronization.
 */
#pragma once

// standard includes
#include <memory>

// platform includes
#import <AppKit/AppKit.h>

// local includes
#include "src/clipboard/pasteboard.h"

namespace platf {
  /**
   * @brief Open a specific pasteboard.
   *
   * @param pasteboard Pasteboard to read and write. It is retained.
   * @return Clipboard backed by the pasteboard.
   */
  std::unique_ptr<clipboard::pasteboard_t> make_pasteboard(NSPasteboard *pasteboard);
}  // namespace platf
