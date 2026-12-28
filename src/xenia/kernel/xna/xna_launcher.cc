/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xna/xna_launcher.h"

#include <cctype>
#include <cstring>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <system_error>
#include <utility>

#include "xenia/base/filesystem.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/xcontent/xcontent_package_container.h"
#include "xenia/vfs/devices/host_path_device.h"
#include "xenia/vfs/devices/xcontent_devices/stfs_container_device.h"
#include "xenia/vfs/entry.h"
#include "xenia/vfs/file.h"

namespace xe {
namespace kernel {
namespace xna {

namespace {

// Enough of a PE to answer one question. A managed image is an ordinary PE
// whose 15th data directory (the COM descriptor / CLI header) is present; a
// 360 xex or a native exe has it empty.
constexpr size_t kComDescriptorIndex = 14;

bool ReadEntry(vfs::Entry* entry, size_t offset, void* buffer, size_t length) {
  vfs::File* file = nullptr;
  if (entry->Open(vfs::FileAccess::kGenericRead, &file) != X_STATUS_SUCCESS ||
      !file) {
    return false;
  }
  size_t read = 0;
  const X_STATUS status = file->ReadSync(
      std::span<uint8_t>(static_cast<uint8_t*>(buffer), length), offset, &read);
  file->Destroy();
  return status == X_STATUS_SUCCESS && read == length;
}

template <typename T>
bool ReadValue(vfs::Entry* entry, size_t offset, T* out) {
  return ReadEntry(entry, offset, out, sizeof(T));
}

// PE headers are little-endian even on the 360, because these images were
// built for the desktop CLR's format and never byte-swapped.
bool IsManagedAssembly(vfs::Entry* entry) {
  uint16_t mz = 0;
  if (!ReadValue(entry, 0, &mz) || mz != 0x5A4D) {  // 'MZ'
    return false;
  }
  uint32_t pe_offset = 0;
  if (!ReadValue(entry, 0x3C, &pe_offset)) {
    return false;
  }
  // A believable e_lfanew: inside the file and past the DOS header.
  if (pe_offset < 0x40 || pe_offset + 0x100 > entry->size()) {
    return false;
  }
  uint32_t pe_signature = 0;
  if (!ReadValue(entry, pe_offset, &pe_signature) ||
      pe_signature != 0x00004550) {  // 'PE\0\0'
    return false;
  }

  const size_t optional_header = pe_offset + 0x18;
  uint16_t magic = 0;
  if (!ReadValue(entry, optional_header, &magic)) {
    return false;
  }
  // PE32 puts the directories at 0x60, PE32+ at 0x70 - the extra 16 bytes are
  // the widened stack/heap fields.
  size_t directories;
  if (magic == 0x010B) {
    directories = optional_header + 0x60;
  } else if (magic == 0x020B) {
    directories = optional_header + 0x70;
  } else {
    return false;
  }

  struct {
    uint32_t rva;
    uint32_t size;
  } com_descriptor = {};
  if (!ReadValue(entry, directories + kComDescriptorIndex * 8,
                 &com_descriptor)) {
    return false;
  }
  return com_descriptor.rva != 0 && com_descriptor.size != 0;
}

// Local rather than borrowed: these names are ASCII filenames out of a package
// table, and a full Unicode-aware fold would be answering a bigger question
// than the one asked.
bool HasExtension(const std::string& name, const char* extension) {
  const size_t length = std::strlen(extension);
  if (name.size() <= length) {
    return false;
  }
  const char* tail = name.c_str() + (name.size() - length);
  for (size_t i = 0; i < length; ++i) {
    char a = tail[i];
    if (a >= 'A' && a <= 'Z') {
      a = static_cast<char>(a - 'A' + 'a');
    }
    if (a != extension[i]) {
      return false;
    }
  }
  return true;
}

// Depth-first, but shallow in practice: the managed exe sits one directory down
// from the package root.
//
// The path is accumulated on the way down rather than read back from
// Entry::absolute_path(), which carries the device's mount prefix. ResolvePath
// wants a path RELATIVE to the device - the file system normally strips that
// prefix before calling it - so the path built here is the one that can be
// handed straight back.
vfs::Entry* FindManagedEntry(vfs::Entry* directory, int depth,
                             const std::string& prefix,
                             std::string* out_relative) {
  if (depth > 4) {
    return nullptr;
  }
  for (const auto& child : directory->children()) {
    if (child->attributes() & vfs::kFileAttributeDirectory) {
      continue;
    }
    if (HasExtension(child->name(), ".exe") && IsManagedAssembly(child.get())) {
      *out_relative = prefix + child->name();
      return child.get();
    }
  }
  for (const auto& child : directory->children()) {
    if (!(child->attributes() & vfs::kFileAttributeDirectory)) {
      continue;
    }
    if (auto* found =
            FindManagedEntry(child.get(), depth + 1,
                             prefix + child->name() + "\\", out_relative)) {
      return found;
    }
  }
  return nullptr;
}

// Every XBLIG package reports the XNA Indie Player rather than a per-game id,
// so a title built here that has no content header reports the same thing and
// nothing is lost.
constexpr uint32_t kXnaIndiePlayerTitleId = 0x584E07D2;

// A PACKAGE OR A PLAIN DIRECTORY.
//
// Shipped titles arrive as an STFS container and that stays the normal case.
// A directory is accepted too, because a title built here has no container to
// arrive in: Xenia can read STFS but cannot write it, so a locally built XNA
// binary would otherwise need a packer before it could be run at all. The two
// are interchangeable from here on - both are a vfs::Device rooted at \XNA,
// and everything below asks the device rather than the file.
//
// A container's device reads through the package's mapped file, so the
// package is kept beside it and outlives it: the device is declared last, is
// destroyed first, and is dropped first when another package replaces it.
struct OpenedPackage {
  std::unique_ptr<xam::ContentPackageContainer> container;
  std::unique_ptr<vfs::Device> device;

  OpenedPackage() = default;
  OpenedPackage(OpenedPackage&&) = default;

  explicit operator bool() const { return device != nullptr; }
  vfs::Device* get() const { return device.get(); }
  // The content header, for a container; a directory has none.
  const xam::XContentContainerHeader* header() const {
    return container ? container->GetContainerHeader() : nullptr;
  }
};

OpenedPackage OpenPackage(const std::filesystem::path& path) {
  OpenedPackage opened;
  std::error_code ec;
  if (std::filesystem::is_directory(path, ec)) {
    auto device = std::make_unique<vfs::HostPathDevice>("\\XNA", path,
                                                        /*read_only=*/true);
    if (device->Initialize()) {
      opened.device = std::move(device);
    }
    return opened;
  }

  {
    // Never registered with the file system, so it needs none.
    auto* state = kernel_state();
    auto container = std::make_unique<xam::ContentPackageContainer>(
        state ? state->file_system() : nullptr, "\\XNA", path);
    if (container->IsValidPackage()) {
      auto device = container->MountPackage();
      if (device && device->Initialize()) {
        opened.container = std::move(container);
        opened.device = std::move(device);
        return opened;
      }
    }
  }

  // POINTED AT THE EXE ITSELF.
  //
  // Opening the game's exe is the obvious gesture for a title that was built
  // rather than downloaded, and it is not an STFS container, so the attempt
  // above fails and there is nothing to say why. The folder it lives in is
  // mounted instead - which is the same thing a container would have provided,
  // since the exe and the assemblies beside it are the whole title.
  auto extension = path.extension().string();
  for (auto& c : extension) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  if (extension == ".exe") {
    auto parent = path.parent_path();
    if (!parent.empty() && std::filesystem::is_directory(parent, ec)) {
      auto device = std::make_unique<vfs::HostPathDevice>("\\XNA", parent,
                                                          /*read_only=*/true);
      if (device->Initialize()) {
        opened.device = std::move(device);
      }
    }
  }
  return opened;
}

// ResolvePath is public on Device but protected on XContentContainerDevice, so
// it has to be reached through the base - access is checked against the static
// type, and Device is where the interface actually lives.
vfs::Entry* ResolveInPackage(vfs::Device* device, const std::string_view path) {
  return device->ResolvePath(path);
}

}  // namespace

bool IsXnaPackage(const std::filesystem::path& path, XnaPackageInfo* out_info) {
  auto device = OpenPackage(path);
  if (!device) {
    return false;
  }
  auto* root = ResolveInPackage(device.get(), "");
  if (!root) {
    return false;
  }
  std::string relative;
  auto* entry = FindManagedEntry(root, 0, "", &relative);
  if (!entry) {
    return false;
  }

  if (out_info) {
    out_info->entry_path = relative;
    // The managed exe's own folder is the game's title id, and is what the
    // whole title unpacks into.
    const size_t slash = relative.find_last_of("\\/");
    out_info->root_directory =
        slash == std::string::npos ? std::string() : relative.substr(0, slash);
    out_info->display_name = entry->name();

    // The XNA Indie Player's id, and every XBLIG package carries it. There is
    // no per-game title id to be had: the folder inside is the Player's game
    // folder and is identical too. Reporting the Player is at least true.
    //
    // Which is why a directory can be answered with the constant. There is no
    // content header to read, and no information lost by not reading one -
    // every XNA title reports this same id anyway.
    // The cast is not decoration: title_id is a big endian store, and letting
    // the conditional pick a common type between that and a plain uint32_t is
    // ambiguous.
    const auto* header = device.header();
    out_info->title_id =
        header ? static_cast<uint32_t>(
                     header->content_metadata.execution_info.title_id)
               : kXnaIndiePlayerTitleId;
  }
  return true;
}

}  // namespace xna
}  // namespace kernel
}  // namespace xe
