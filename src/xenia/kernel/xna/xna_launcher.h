/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XNA_XNA_LAUNCHER_H_
#define XENIA_KERNEL_XNA_XNA_LAUNCHER_H_

#include <cstdint>
#include <filesystem>
#include <string>

namespace xe {
namespace kernel {
namespace xna {

// Recognises an XNA title inside an STFS/LIVE package.
//
// An XBLIG package looks nothing like a normal title: there is no default.xex
// to launch, only a folder named after the GAME's title id (the package itself
// is stamped with the XNA Indie Player's) holding a managed .exe, its
// dependency assemblies, and Content\.
//
// Detection is by evidence, not by name: a PE whose COM descriptor directory is
// present is managed, and nothing else in a 360 package is.

struct XnaPackageInfo {
  // Where the managed entry assembly sits INSIDE the package, e.g.
  // "584E07D1\\BlockWorld.exe".
  std::string entry_path;
  // The folder holding it, which is also the game's title id.
  std::string root_directory;
  std::string display_name;
  uint32_t title_id = 0;
};

// True if `path` is a package holding a managed XNA title. Cheap enough to call
// on any file the user picks - it opens the container and walks its entries,
// but reads only PE headers.
bool IsXnaPackage(const std::filesystem::path& path, XnaPackageInfo* out_info);

}  // namespace xna
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XNA_XNA_LAUNCHER_H_
