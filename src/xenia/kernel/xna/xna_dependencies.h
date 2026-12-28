/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XNA_XNA_DEPENDENCIES_H_
#define XENIA_KERNEL_XNA_XNA_DEPENDENCIES_H_

#include <filesystem>
#include <string>

namespace xe {
namespace kernel {
namespace xna {

// Runtime\v4.0 of the XNA Indie Player's title update (584E07D2), as the
// dashboard installs it into the library: the active update first, then any
// other that carries one. Empty when none is installed.
std::filesystem::path FindIndiePlayerRuntime();

bool ExtractZipArchive(const std::filesystem::path& archive,
                       const std::filesystem::path& destination);

bool WriteStandInFont(const std::string& name,
                      const std::filesystem::path& target);

}  // namespace xna
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XNA_XNA_DEPENDENCIES_H_
