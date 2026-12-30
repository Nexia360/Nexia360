/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/vfs/virtual_file_system.h"
#include "xenia/kernel/xam/content_manager.h"
#include "xenia/vfs/devices/xcontent_container_device.h"

#include "devices/host_path_entry.h"
#include "xenia/base/literals.h"
#include "xenia/base/logging.h"
#include "xenia/base/string.h"
#include "xenia/kernel/xfile.h"

namespace xe {
namespace vfs {

using namespace xe::literals;

VirtualFileSystem::VirtualFileSystem() {}

VirtualFileSystem::~VirtualFileSystem() {
  // Delete all devices.
  // This will explode if anyone is still using data from them.
  Clear();
}

void VirtualFileSystem::Clear() {
  overlay_devices_.clear();
  devices_.clear();
  symlinks_.clear();
}

Device* VirtualFileSystem::RegisterDevice(std::unique_ptr<Device> device) {
  auto global_lock = global_critical_region_.Acquire();
  return devices_.emplace_back(std::move(device)).get();
}

bool VirtualFileSystem::UnregisterDevice(const std::string_view path) {
  auto global_lock = global_critical_region_.Acquire();
  for (auto it = devices_.begin(); it != devices_.end(); ++it) {
    if ((*it)->mount_path() == path) {
      XELOGD("Unregistered device: {}", (*it)->mount_path());
      devices_.erase(it);
      return true;
    }
  }
  return false;
}

bool VirtualFileSystem::RegisterSymbolicLink(const std::string_view path,
                                             const std::string_view target) {
  auto global_lock = global_critical_region_.Acquire();
  auto it = std::ranges::find_if(std::as_const(symlinks_), [&](const auto& s) {
    return xe::utf8::equal_case(path, s.first);
  });
  if (it != symlinks_.end()) {
    XELOGI("Trying to re-register already registered symbolic link: {} => {}",
           path, target);
    return false;
  }

  symlinks_.insert({std::string(path), std::string(target)});
  XELOGD("Registered symbolic link: {} => {}", path, target);

  return true;
}

bool VirtualFileSystem::UnregisterSymbolicLink(const std::string_view path) {
  auto global_lock = global_critical_region_.Acquire();
  auto it = std::ranges::find_if(std::as_const(symlinks_), [&](const auto& s) {
    return xe::utf8::equal_case(path, s.first);
  });
  if (it == symlinks_.end()) {
    return false;
  }
  XELOGD("Unregistered symbolic link: {} => {}", it->first, it->second);

  symlinks_.erase(it);
  return true;
}

bool VirtualFileSystem::IsSymbolicLinkRegistered(const std::string_view path) {
  auto it = std::ranges::find_if(std::as_const(symlinks_), [&](const auto& s) {
    return xe::utf8::equal_case(path, s.first);
  });

  return it != symlinks_.cend();
}

bool VirtualFileSystem::FindSymbolicLink(const std::string_view path,
                                         std::string& target) {
  auto it = std::ranges::find_if(std::as_const(symlinks_), [&](const auto& s) {
    return xe::utf8::starts_with_case(path, s.first);
  });
  if (it == symlinks_.cend()) {
    return false;
  }
  target = (*it).second;
  return true;
}

std::vector<std::pair<std::string, std::string>>
VirtualFileSystem::GetSymbolicLinks() const {
  auto global_lock = global_critical_region_.Acquire();
  std::vector<std::pair<std::string, std::string>> links;
  links.reserve(symlinks_.size());
  for (const auto& [link, target] : symlinks_) {
    links.emplace_back(link, target);
  }
  return links;
}

bool VirtualFileSystem::ResolveSymbolicLink(const std::string_view path,
                                            std::string& result) {
  result = path;
  bool was_resolved = false;
  while (true) {
    auto it =
        std::ranges::find_if(std::as_const(symlinks_), [&](const auto& s) {
          return xe::utf8::starts_with_case(result, s.first);
        });
    if (it == symlinks_.cend()) {
      break;
    }
    // Found symlink!
    auto target_path = (*it).second;
    auto relative_path = result.substr((*it).first.size());
    if (!relative_path.empty() && !target_path.empty()) {
      const char target_last = target_path.back();
      const char relative_first = relative_path.front();
      const bool target_ends_separator =
          target_last == '\\' || target_last == '/';
      const bool relative_starts_separator =
          relative_first == '\\' || relative_first == '/';
      if (!target_ends_separator && !relative_starts_separator) {
        target_path.push_back('\\');
      }
    }
    // The join above can leave a doubled separator (a target that ends in one
    // and a relative part that starts with one); collapse it.
    result = xe::utf8::fix_guest_path_separators(target_path + relative_path);
    was_resolved = true;
  }
  return was_resolved;
}

bool VirtualFileSystem::RegisterOverlayDevice(
    const std::string_view shadowed_mount, std::unique_ptr<Device> device) {
  auto global_lock = global_critical_region_.Acquire();
  overlay_devices_.push_back({std::string(shadowed_mount), std::move(device)});
  XELOGD("Registered overlay device over: {}", shadowed_mount);
  return true;
}

void VirtualFileSystem::UnregisterOverlayDevices() {
  auto global_lock = global_critical_region_.Acquire();
  overlay_devices_.clear();
}

Entry* VirtualFileSystem::ResolveOverlayPath(const std::string_view path) {
  auto global_lock = global_critical_region_.Acquire();
  if (overlay_devices_.empty()) {
    return nullptr;
  }

  auto normalized_path(xe::utf8::canonicalize_guest_path(path));
  std::string resolved_path;
  if (ResolveSymbolicLink(normalized_path, resolved_path)) {
    normalized_path = resolved_path;
  }

  for (const auto& overlay : overlay_devices_) {
    const auto& mount = overlay.shadowed_mount;
    if (!xe::utf8::starts_with_case(normalized_path, mount)) {
      continue;
    }
    auto relative_path = normalized_path.substr(mount.size());
    while (!relative_path.empty() &&
           (relative_path.front() == '\\' || relative_path.front() == '/')) {
      relative_path.erase(0, 1);
    }
    if (relative_path.empty()) {
      continue;
    }
    if (Entry* entry = overlay.device->ResolvePath(relative_path)) {
      return entry;
    }
  }
  return nullptr;
}

Entry* VirtualFileSystem::ResolvePath(const std::string_view path) {
  auto global_lock = global_critical_region_.Acquire();

  // Resolve relative paths
  auto normalized_path(xe::utf8::canonicalize_guest_path(path));

  // Resolve symlinks.
  std::string resolved_path;
  if (ResolveSymbolicLink(normalized_path, resolved_path)) {
    normalized_path = resolved_path;
  }

  // An active title update shadows the disc, file by file. A directory must
  // NOT shadow - returning the update's copy of a folder hides every disc file
  // in it, because lookups then only ever see the update's children. Only fall
  // back to the update's directory when the disc doesn't have one at all.
  Entry* overlay_directory = nullptr;
  if (Entry* overlay_entry = ResolveOverlayPath(normalized_path)) {
    if (!(overlay_entry->attributes() & kFileAttributeDirectory)) {
      return overlay_entry;
    }
    overlay_directory = overlay_entry;
  }

  // Find the device. Match must end on a path-component boundary so that a
  // shorter mount does not swallow a request for a longer one whose name
  // merely starts with it. Either the prefix consumes the whole path (exact
  // match) or the character following the prefix is a path separator.
  //
  // The LONGEST matching mount wins, not the first one registered. Both are
  // registered: the \Device\Harddisk0 NullDevice that answers raw partition
  // and cache reads sits over the \Device\Harddisk0\Partition1 the title was
  // mounted on, and which of them a lookup reached used to depend purely on
  // the order CompleteLaunch happened to register them in. Re-mounting
  // Partition1 for a second title put it behind that NullDevice and every
  // GAME:\ lookup fell into the null one, so an xex launched from a running
  // title could not find itself.
  auto matches = [&](const auto& d) {
    const auto& mount = d->mount_path();
    if (!xe::utf8::starts_with(normalized_path, mount)) {
      return false;
    }
    if (normalized_path.size() == mount.size()) {
      return true;  // exact device-root match
    }
    // A mount that already ends in a separator is itself a component
    // boundary - content mounts carry a trailing separator.
    const char mount_last = mount.back();
    if (mount_last == '\\' || mount_last == '/') {
      return true;
    }
    const char next = normalized_path[mount.size()];
    return next == '\\' || next == '/';
  };
  auto it = devices_.cend();
  for (auto candidate = devices_.cbegin(); candidate != devices_.cend();
       ++candidate) {
    if (!matches(*candidate)) {
      continue;
    }
    if (it == devices_.cend() ||
        (*candidate)->mount_path().size() > (*it)->mount_path().size()) {
      it = candidate;
    }
  }
  if (it == devices_.cend()) {
    if (overlay_directory) {
      return overlay_directory;
    }
    // Supress logging the error for ShaderDumpxe:\CompareBackEnds as this is
    // not an actual problem nor something we care about.
    if (path != "ShaderDumpxe:\\CompareBackEnds") {
      XELOGD("ResolvePath({}) failed - device not found", path);
    }
    return nullptr;
  }

  const auto& device = *it;
  auto relative_path = normalized_path.substr(device->mount_path().size());
  Entry* entry = device->ResolvePath(relative_path);
  // A folder the update adds that the disc doesn't have.
  return entry ? entry : overlay_directory;
}

Entry* VirtualFileSystem::CreatePath(const std::string_view path,
                                     uint32_t attributes) {
  // Create all required directories recursively.
  auto path_parts = xe::utf8::split_path(path);
  if (path_parts.empty()) {
    return nullptr;
  }
  auto partial_path = std::string(path_parts[0]);
  auto partial_entry = ResolvePath(partial_path);
  if (!partial_entry) {
    return nullptr;
  }
  auto parent_entry = partial_entry;
  for (size_t i = 1; i < path_parts.size() - 1; ++i) {
    partial_path = xe::utf8::join_guest_paths(partial_path, path_parts[i]);
    auto child_entry = ResolvePath(partial_path);
    if (!child_entry) {
      child_entry =
          parent_entry->CreateEntry(path_parts[i], kFileAttributeDirectory);
    }
    if (!child_entry) {
      return nullptr;
    }
    parent_entry = child_entry;
  }
  return parent_entry->CreateEntry(path_parts[path_parts.size() - 1],
                                   attributes);
}

bool VirtualFileSystem::DeletePath(const std::string_view path) {
  auto entry = ResolvePath(path);
  if (!entry) {
    return false;
  }
  auto parent = entry->parent();
  if (!parent) {
    // Can't delete root.
    return false;
  }

  auto global_lock = xe::global_critical_region::AcquireDirect();

  if (entry->open_file_count()) {
    entry->SetForDeletion(true);
    return true;
  }

  return parent->Delete(entry);
}

X_STATUS VirtualFileSystem::OpenFile(Entry* root_entry,
                                     const std::string_view path,
                                     FileDisposition creation_disposition,
                                     uint32_t desired_access, bool is_directory,
                                     bool is_non_directory, File** out_file,
                                     FileAction* out_action) {
  // TODO(gibbed): should 'is_directory' remain as a bool or should it be
  // flipped to a generic FileAttributeFlags?

  // Cleanup access.
  if (desired_access & FileAccess::kGenericRead) {
    desired_access |= FileAccess::kFileReadData;
  }
  if (desired_access & FileAccess::kGenericWrite) {
    desired_access |= FileAccess::kFileWriteData;
  }
  if (desired_access & FileAccess::kGenericAll) {
    desired_access |= FileAccess::kFileReadData | FileAccess::kFileWriteData;
  }

  // Lookup host device/parent path.
  // If no device or parent, fail.
  Entry* parent_entry = nullptr;
  Entry* entry = nullptr;

  // A title update shadows the disc for reads. Writes are never sent to the
  // overlay - it is read-only, and a title writing a file that happens to
  // share a name with update content must still write to the real device.
  //
  // A FILE shadows; a DIRECTORY must not, exactly as in ResolvePath. Handing
  // back the update's copy of a folder hides every disc file in it: Orange
  // Box's TU carries hl2\bin, and opening that as game:\hl2 lost
  // hl2\zip0.360.zip - the whole content pack - so the material system never
  // connected and vguimatsurface crashed on a null g_pShaderAPI. Only stand in
  // for a folder the real device does not have.
  Entry* overlay_directory = nullptr;
  if (!root_entry && !(desired_access & FileAccess::kFileWriteData) &&
      creation_disposition != FileDisposition::kCreate &&
      creation_disposition != FileDisposition::kOverwrite &&
      creation_disposition != FileDisposition::kSuperscede) {
    if (Entry* overlay_entry = ResolveOverlayPath(path)) {
      if (!(overlay_entry->attributes() & kFileAttributeDirectory)) {
        *out_action = FileAction::kOpened;
        return overlay_entry->Open(desired_access, out_file);
      }
      if (!is_non_directory) {
        overlay_directory = overlay_entry;
      }
    }
  }

  auto base_path = xe::utf8::find_base_guest_path(path);
  if (!base_path.empty()) {
    parent_entry = !root_entry ? ResolvePath(base_path)
                               : root_entry->ResolvePath(base_path);
    if (!parent_entry) {
      entry = !root_entry ? ResolvePath(path) : nullptr;
      if (!entry && !overlay_directory) {
        *out_action = FileAction::kDoesNotExist;
        return X_STATUS_OBJECT_PATH_NOT_FOUND;
      }
    } else {
      auto file_name = xe::utf8::find_name_from_guest_path(path);
      entry = parent_entry->GetChild(file_name);
      if (!entry) {
        entry = ResolveTileImageAlias(parent_entry, file_name);
      }
    }
  } else {
    entry = !root_entry ? ResolvePath(path) : root_entry->GetChild(path);
    if (!entry && root_entry) {
      entry = ResolveTileImageAlias(root_entry, path);
    }
  }

  if (entry) {
    if (entry->attributes() & kFileAttributeDirectory && is_non_directory) {
      return X_STATUS_FILE_IS_A_DIRECTORY;
    }

    // If the entry does not exist on the host then remove the cached entry
    if (parent_entry) {
      const xe::vfs::HostPathEntry* host_path =
          dynamic_cast<const xe::vfs::HostPathEntry*>(parent_entry);

      if (host_path) {
        auto const file_path = host_path->host_path() / entry->name();

        if (!std::filesystem::exists(file_path)) {
          // Remove cached entry
          entry->Delete();
          entry = nullptr;
        }
      }
    }
  }

  // A folder the update adds that the real device doesn't have.
  if (!entry && overlay_directory) {
    entry = overlay_directory;
  }

  // Check if exists (if we need it to), or that it doesn't (if it shouldn't).
  switch (creation_disposition) {
    case FileDisposition::kOpen:
    case FileDisposition::kOverwrite:
      // Must exist.
      if (!entry) {
        *out_action = FileAction::kDoesNotExist;
        return X_STATUS_OBJECT_NAME_NOT_FOUND;
      }
      break;
    case FileDisposition::kCreate:
      // Must not exist.
      if (entry) {
        *out_action = FileAction::kExists;
        return X_STATUS_OBJECT_NAME_COLLISION;
      }
      break;
    default:
      // Either way, ok.
      break;
  }

  // Verify permissions.
  bool wants_write = desired_access & FileAccess::kFileWriteData ||
                     desired_access & FileAccess::kFileAppendData;
  if (wants_write && ((parent_entry && parent_entry->is_read_only()) ||
                      (entry && entry->is_read_only()))) {
    // Fail if read only device and wants write.
    // return X_STATUS_ACCESS_DENIED;
    // TODO(benvanik): figure out why games are opening read-only files with
    // write modes.
    assert_always();
    XELOGW("Attempted to open the file/dir for create/write");
    desired_access = FileAccess::kGenericRead | FileAccess::kFileReadData;
  }

  bool created = false;
  if (!entry) {
    // Remember that we are creating this new, instead of replacing.
    created = true;
    *out_action = FileAction::kCreated;
  } else {
    // May need to delete, if it exists.
    switch (creation_disposition) {
      case FileDisposition::kCreate:
        // Shouldn't be possible to hit this.
        assert_always();
        return X_STATUS_ACCESS_DENIED;
      case FileDisposition::kSuperscede:
        // Replace (by delete + recreate).
        XELOGI("[vfs-delete] supersede {} replaces the existing {}", path,
               entry->attributes() & kFileAttributeDirectory ? "directory"
                                                             : "file");
        if (!entry->Delete()) {
          return X_STATUS_ACCESS_DENIED;
        }
        entry = nullptr;
        *out_action = FileAction::kSuperseded;
        break;
      case FileDisposition::kOpen:
      case FileDisposition::kOpenIf:
        // Normal open.
        *out_action = FileAction::kOpened;
        break;
      case FileDisposition::kOverwrite:
      case FileDisposition::kOverwriteIf:
        // Overwrite (we do by delete + recreate).
        XELOGI("[vfs-delete] overwrite {} replaces the existing {}", path,
               entry->attributes() & kFileAttributeDirectory ? "directory"
                                                             : "file");
        if (!entry->Delete()) {
          return X_STATUS_ACCESS_DENIED;
        }
        entry = nullptr;
        *out_action = FileAction::kOverwritten;
        break;
    }
  }
  if (!entry) {
    // Create if needed (either new or as a replacement).
    const uint32_t attributes =
        !is_directory ? kFileAttributeNormal : kFileAttributeDirectory;
    if (parent_entry) {
      entry = parent_entry->CreateEntry(
          xe::utf8::find_name_from_guest_path(path), attributes);
    } else {
      entry = CreatePath(path, attributes);
    }
    if (!entry) {
      return X_STATUS_ACCESS_DENIED;
    }
  }

  // Open.
  auto result = entry->Open(desired_access, out_file);
  if (XFAILED(result)) {
    *out_action = FileAction::kDoesNotExist;
  }
  return result;
}

X_STATUS VirtualFileSystem::ExtractDeviceFile(Entry* entry,
                                              std::filesystem::path base_path,
                                              uint64_t& progress,
                                              bool extract_to_root) {
  // Allocate a buffer when needed.
  size_t buffer_size = 0;
  uint8_t* buffer = nullptr;

  XELOGI("Extracting file: {}", entry->path());

  auto dest_name =
      base_path / xe::to_path(utf8::fix_path_separators(entry->path()));

  if (extract_to_root) {
    dest_name = base_path / xe::to_path(entry->name());
  }

  if (entry->attributes() & kFileAttributeDirectory) {
    std::error_code error_code;
    std::filesystem::create_directories(dest_name, error_code);
    if (error_code) {
      return error_code.value();
    }
    return 0;
  }

  vfs::File* in_file = nullptr;
  X_STATUS result = entry->Open(FileAccess::kFileReadData, &in_file);
  if (result != X_STATUS_SUCCESS) {
    return result;
  }

  auto file = xe::filesystem::OpenFile(dest_name, "wb");
  if (!file) {
    in_file->Destroy();
    return 1;
  }
  constexpr size_t write_buffer_size = 4_MiB;

  if (entry->can_map()) {
    auto map = entry->OpenMapped(xe::MappedMemory::Mode::kRead);

    size_t remaining_size = map->size();
    size_t offset = 0;

    while (remaining_size > 0) {
      const auto bytes_to_read = std::min(write_buffer_size, remaining_size);
      fwrite(map->data() + offset, bytes_to_read, 1, file);
      offset += bytes_to_read;
      remaining_size -= bytes_to_read;
      progress += bytes_to_read;
    }
    map->Close();
  } else {
    size_t remaining_size = entry->size();
    size_t offset = 0;
    buffer = new uint8_t[write_buffer_size];

    while (remaining_size > 0) {
      size_t bytes_read = 0;
      result = in_file->ReadSync(
          std::span<uint8_t>(buffer,
                             std::min(write_buffer_size, remaining_size)),
          offset, &bytes_read);

      if (result != X_STATUS_SUCCESS || !bytes_read) {
        XELOGE("Failed to read {} at offset {}", entry->path(), offset);
        if (result == X_STATUS_SUCCESS) {
          result = X_STATUS_UNSUCCESSFUL;
        }
        break;
      }

      fwrite(buffer, bytes_read, 1, file);
      offset += bytes_read;
      remaining_size -= bytes_read;
      progress += bytes_read;
    }
  }

  fclose(file);
  in_file->Destroy();

  if (buffer) {
    delete[] buffer;
  }
  return result;
}

X_STATUS VirtualFileSystem::ExtractDeviceFiles(Device* device,
                                               std::filesystem::path base_path,
                                               uint64_t& progress) {
  // Run through all the files, breadth-first style.
  std::queue<vfs::Entry*> queue;
  auto root = device->ResolvePath("/");
  queue.push(root);

  while (!queue.empty()) {
    auto entry = queue.front();
    queue.pop();
    for (auto& entry : entry->children()) {
      queue.push(entry.get());
    }

    const X_STATUS result = ExtractDeviceFile(entry, base_path, progress);

    if (result != X_STATUS_SUCCESS) {
      return result;
    }
  }
  return X_STATUS_SUCCESS;
}

}  // namespace vfs
}  // namespace xe
