/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/content_manager.h"
#include "xenia/kernel/xam/xcontent/xcontent_package.h"
#include "xenia/kernel/xam/xcontent/xcontent_package_container.h"
#include "xenia/kernel/xam/xcontent/xcontent_package_directory.h"

#include <algorithm>
#include <cctype>
#include <fstream>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/string.h"
#include "xenia/emulator.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/title_id_utils.h"
#include "xenia/kernel/util/played_db.h"
#include "xenia/kernel/xam/profile_manager.h"
#include "xenia/kernel/xam/user_profile.h"
#include "xenia/kernel/xam/xam_content_device.h"
#include "xenia/kernel/xam/xam_state.h"
#include "xenia/kernel/xfile.h"
#include "xenia/kernel/xna/xna_launcher.h"
#include "xenia/kernel/xobject.h"
#include "xenia/vfs/devices/host_path_device.h"
#include "xenia/vfs/devices/xcontent_container_device.h"

DECLARE_int32(license_mask);

namespace xe {
namespace kernel {
namespace xam {

static std::string_view kSpaFilename = "spa.bin";

bool ContentManager::IsPerTitleUpdateContent(XContentType content_type) {
  switch (content_type) {
    case XContentType::kSavedGame:
    case XContentType::kXboxSavedGame:
    case XContentType::kMarketplaceContent:
    case XContentType::kPublisher:
    case XContentType::kCacheFile:
    case XContentType::kStorageDownload:
      return true;
    default:
      return false;
  }
}

ContentManager::ContentManager(KernelState* kernel_state,
                               const std::filesystem::path& root_path)
    : kernel_state_(kernel_state), root_path_(root_path) {}

ContentManager::~ContentManager() = default;

std::filesystem::path ContentManager::ActiveTitleUpdateContentRoot(
    uint64_t xuid, uint32_t title_id) const {
  // Title 0 is not a title. Enumeration walks whatever title ids it is handed.
  if (!title_id || title_id == kCurrentlyRunningTitleId) {
    return {};
  }

  Emulator* emulator = kernel_state_->emulator();
  if (!emulator || !emulator->title_update_manager()) {
    return {};
  }

  return emulator->title_update_manager()->GetActiveContentRoot(title_id, xuid);
}

std::string ContentManager::GeneratePackageDevicePath(
    [[maybe_unused]] const std::filesystem::path& root_path) {
  return fmt::format("\\Device\\Content\\{0}\\", ++content_device_id_);
}

X_STATUS ContentManager::ExtractContentHeader(
    const std::filesystem::path& header_path,
    const XContentContainerHeader& container_header) {
  if (!std::filesystem::exists(header_path.parent_path())) {
    if (!std::filesystem::create_directories(header_path.parent_path())) {
      return X_STATUS_ACCESS_DENIED;
    }
  }

  xe::filesystem::CreateEmptyFile(header_path);
  if (!std::filesystem::exists(header_path)) {
    return X_STATUS_NO_SUCH_FILE;
  }

  std::filesystem::resize_file(
      header_path, xe::round_up(sizeof(XContentContainerHeader), 0x1000));

  auto file = xe::filesystem::OpenFile(header_path, "r+b");
  if (!file) {
    return X_STATUS_UNSUCCESSFUL;
  }

  fwrite(&container_header, 1, sizeof(XContentContainerHeader), file);
  fclose(file);
  return X_STATUS_SUCCESS;
}

// A save directory with no usable header - kept by a build that wrote none, or
// zeroed by one that wrote an empty header back. Minecraft's world-name saves
// ("New World 3 - Copy") are these, and one of them emptied its whole save
// list: rebuilding _MinecraftSaveInfo it asks each save for its thumbnail,
// stops at the first that has none, and leaves the count at zero. On a console
// every save has one - XAM gives a save the title's icon when it is created -
// so the header is rebuilt as XAM would have written it.
//
// Only for the running title's own content: its icon and execution info are
// the only ones to hand, and stamping them on another title's save would be
// wrong. The path says whose it is - content/<xuid>/<title>/<type>/<name>, or
// Library/<title>/.../Content/<xuid>/<type>/<name> for a title update's tree.
void ContentManager::RepairDirectoryHeader(
    ContentPackageDirectory* package, const std::filesystem::path& host_path) {
  const auto is_hex = [](const std::string& name) {
    return !name.empty() &&
           std::all_of(name.begin(), name.end(), [](const char c) {
             return std::isxdigit(static_cast<unsigned char>(c)) != 0;
           });
  };
  const uint32_t running_title = kernel_state_->title_id();
  const auto type_name = xe::path_to_utf8(host_path.parent_path().filename());
  if (!running_title || type_name.size() != 8 || !is_hex(type_name)) {
    return;
  }
  uint64_t xuid = 0;
  bool owned_by_running_title = false;
  for (auto at = host_path.parent_path().parent_path();
       at.has_relative_path() && at != at.parent_path();
       at = at.parent_path()) {
    const auto name = xe::path_to_utf8(at.filename());
    if (!is_hex(name)) {
      continue;
    }
    if (name.size() == 16 && !xuid) {
      xuid = xe::string_util::from_string<uint64_t>(name, true);
    } else if (name.size() == 8 && xe::string_util::from_string<uint32_t>(
                                       name, true) == running_title) {
      owned_by_running_title = true;
      break;
    }
  }
  if (!owned_by_running_title) {
    return;
  }
  const auto folder = xe::path_to_utf8(host_path.filename());
  XCONTENT_DATA_INTERNAL data{};
  data.device_id = 1;
  data.content_type =
      XContentType(xe::string_util::from_string<uint32_t>(type_name, true));
  data.set_display_name(xe::to_utf16(folder));
  data.set_file_name(folder);
  data.title_id = running_title;
  data.xuid = xuid;
  const X_RESULT result =
      package->RebuildHeader(data, kernel_state_->GetExecutionInfo(),
                             kernel_state_->xam_state()->spa_info());
  XELOGI("Content: rebuilt the missing header of {} for title {:08X}: {:08X}",
         xe::path_to_utf8(host_path), running_title, result);
}

std::unique_ptr<ContentPackage> ContentManager::OpenPackage(
    const std::filesystem::path host_path) {
  const std::string device_path = GeneratePackageDevicePath(host_path);

  if (std::filesystem::is_directory(host_path)) {
    auto package = std::make_unique<ContentPackageDirectory>(
        kernel_state_->file_system(), device_path, host_path);
    if (!package->IsValidPackage()) {
      RepairDirectoryHeader(package.get(), host_path);
    }
    return package;
  } else {
    auto package = std::make_unique<ContentPackageContainer>(
        kernel_state_->file_system(), device_path, host_path);

    return package->IsValidPackage() ? std::move(package) : nullptr;
  }
}
static constexpr std::string_view kShortcutLinkName = "nexia_shortcut.txt";

static std::filesystem::path ShortcutTarget(
    const std::filesystem::path& package) {
  std::error_code ec;
  const std::filesystem::path link = package / kShortcutLinkName;
  if (!std::filesystem::is_regular_file(link, ec)) {
    return {};
  }
  std::ifstream in(link, std::ios::binary);
  const std::string text((std::istreambuf_iterator<char>(in)),
                         std::istreambuf_iterator<char>());
  if (text.empty()) {
    return {};
  }
  std::filesystem::path target = xe::to_path(text);
  if (std::filesystem::is_regular_file(target, ec) &&
      xe::utf8::lower_ascii(xe::path_to_utf8(target.filename())) ==
          "default.xex") {
    target = target.parent_path();
  }
  return std::filesystem::exists(target, ec) ? target : std::filesystem::path{};
}

static uint64_t SizeOfPath(const std::filesystem::path& path) {
  std::error_code ec;
  if (std::filesystem::is_regular_file(path, ec)) {
    const uint64_t size = std::filesystem::file_size(path, ec);
    return ec ? 0 : size;
  }
  uint64_t total = 0;
  if (std::filesystem::is_directory(path, ec)) {
    for (const auto& entry : std::filesystem::recursive_directory_iterator(
             path, std::filesystem::directory_options::skip_permission_denied,
             ec)) {
      if (entry.is_regular_file(ec)) {
        total += entry.file_size(ec);
      }
    }
  }
  return total;
}

uint64_t ContentManager::PackageSizeOnDisk(const std::filesystem::path& path) {
  const std::filesystem::path target = ShortcutTarget(path);
  return SizeOfPath(target.empty() ? path : target);
}

std::unique_ptr<ContentPackage> ContentManager::OpenPackage(
    const uint64_t xuid, const XCONTENT_DATA_INTERNAL& data) {
  auto host_path = ResolvePackagePath(xuid, data);

  if (!std::filesystem::exists(host_path)) {
    return nullptr;
  }

  return OpenPackage(host_path);
}

std::string ContentManager::DiscPackageGuestPath(
    const uint64_t xuid, const XCONTENT_DATA_INTERNAL& data) const {
  const uint32_t title_id =
      data.title_id == kCurrentlyRunningTitleId || data.title_id == 0
          ? kernel_state_->title_id()
          : data.title_id.get();
  const uint64_t used_xuid =
      (data.xuid != -1 && data.xuid != 0) ? data.xuid.get() : xuid;
  return fmt::format("{}\\content\\{:016X}\\{:08X}\\{:08X}\\{}",
                     kDefaultGameSymbolicLink, used_xuid, title_id,
                     static_cast<uint32_t>(data.content_type.get()),
                     xe::string_util::trim(data.file_name()));
}

vfs::Entry* ContentManager::ResolveDiscPackageEntry(
    const uint64_t xuid, const XCONTENT_DATA_INTERNAL& data) const {
  vfs::Entry* entry = kernel_state_->file_system()->ResolvePath(
      DiscPackageGuestPath(xuid, data));
  if (!entry || (entry->attributes() & vfs::kFileAttributeDirectory)) {
    return nullptr;
  }
  return entry;
}

std::unique_ptr<ContentPackage> ContentManager::OpenDiscPackage(
    const uint64_t xuid, const XCONTENT_DATA_INTERNAL& data) {
  vfs::Entry* entry = ResolveDiscPackageEntry(xuid, data);
  if (!entry) {
    return nullptr;
  }
  std::unique_ptr<MappedMemory> mapping =
      entry->OpenMapped(MappedMemory::Mode::kRead);
  const std::string guest_path = DiscPackageGuestPath(xuid, data);
  if (!mapping) {
    XELOGE("Content: cannot map {} off the disc", guest_path);
    return nullptr;
  }
  auto package = std::make_unique<ContentPackageContainer>(
      kernel_state_->file_system(), GeneratePackageDevicePath({}),
      xe::to_path(guest_path), std::move(mapping));
  if (!package->IsValidPackage()) {
    XELOGE("Content: {} on the disc is not a content package", guest_path);
    return nullptr;
  }
  return package;
}

std::unique_ptr<ContentPackage> ContentManager::CreatePackage(
    const std::filesystem::path host_path, const XCONTENT_DATA_INTERNAL& data) {
#if 0
  auto package = std::make_unique<ContentPackageContainer>(
      kernel_state_->file_system(), root_name, host_path, data);

  return package->GetContainerHeader() ? std::move(package) : nullptr;
#else
  return std::make_unique<ContentPackageDirectory>(
      kernel_state_->file_system(), GeneratePackageDevicePath(host_path),
      host_path, data, kernel_state_->GetExecutionInfo(),
      kernel_state_->xam_state()->spa_info());
#endif
}

ContentPackage* ContentManager::OpenAndMountPackage(
    const std::filesystem::path host_path, const std::string_view root_name,
    const std::string_view root_path) {
  auto global_lock = global_critical_region_.Acquire();

  return MountPackage(root_name, OpenPackage(host_path), root_path);
}

ContentPackage* ContentManager::CreateAndMountPackage(
    const std::filesystem::path host_path, const std::string_view root_name,
    const XCONTENT_DATA_INTERNAL& data) {
  auto global_lock = global_critical_region_.Acquire();

  return MountPackage(root_name, CreatePackage(host_path, data));
}

ContentPackage* ContentManager::FindPackage(
    const XCONTENT_DATA_INTERNAL& data) {
  auto global_lock = global_critical_region_.Acquire();

  auto it = std::ranges::find_if(
      std::as_const(mounted_packages_), [&data](const auto& e) {
        return e.second->GetContentMetadata() == data;
      });

  if (it == mounted_packages_.end()) {
    return nullptr;
  }
  return it->second.get();
}

ContentPackage* ContentManager::FindPackage(const std::string_view root_name) {
  const auto key = string_key_insensitive::create(root_name);
  auto global_lock = global_critical_region_.Acquire();

  auto it = std::ranges::find_if(
      std::as_const(mounted_packages_),
      [&key](const auto& e) { return e.second->GetRootName() == key; });

  if (it == mounted_packages_.end()) {
    return nullptr;
  }
  return it->second.get();
}

ContentPackage* ContentManager::MountPackage(
    const std::string_view root_name, std::unique_ptr<ContentPackage> package,
    const std::string_view root_path) {
  if (!package || !package->MountPackageAndRegister(root_name, root_path)) {
    return nullptr;
  }

  auto [it, inserted] =
      mounted_packages_.emplace(package->GetDevicePath(), std::move(package));
  if (!inserted) {
    return nullptr;
  }

  return it->second.get();
}

std::unique_ptr<vfs::Device> ContentManager::MountPackageUnregistered(
    const std::string_view root_name, std::unique_ptr<ContentPackage> package) {
  if (!package) {
    return nullptr;
  }

  auto global_lock = global_critical_region_.Acquire();
  // No matter if package is returned in unregistered state it MUST be tracked.
  auto [it, inserted] =
      mounted_packages_.emplace(package->GetDevicePath(), std::move(package));
  if (!inserted) {
    return nullptr;
  }

  it->second->RegisterRootName(xe::string_key_insensitive::create(root_name));

  return it->second->MountPackage();
}

std::filesystem::path ContentManager::ResolvePackageRoot(
    uint64_t xuid, uint32_t title_id, XContentType content_type) const {
  if (title_id == kCurrentlyRunningTitleId) {
    title_id = kernel_state_->title_id();
  }

  auto xuid_str = fmt::format("{:016X}", xuid);
  auto title_id_str = fmt::format("{:08X}", title_id);
  auto content_type_str =
      fmt::format("{:08X}", static_cast<uint32_t>(content_type));

  // Saves and add-ons follow the active title update, so each update keeps
  // its own. Everything else - installers, and whole titles like games,
  // demos and arcade titles - stays in the global tree.
  if (IsPerTitleUpdateContent(content_type)) {
    auto tu_content = ActiveTitleUpdateContentRoot(xuid, title_id);
    if (!tu_content.empty()) {
      return tu_content / content_type_str;
    }
  }

  // Package root path:
  // content_root/title_id/content_type/
  return root_path_ / xuid_str / title_id_str / content_type_str;
}

std::filesystem::path ContentManager::AlternatePackageRoot(
    uint64_t xuid, uint32_t title_id, XContentType content_type) const {
  if (title_id == kCurrentlyRunningTitleId) {
    title_id = kernel_state_->title_id();
  }
  const auto content_type_str =
      fmt::format("{:08X}", static_cast<uint32_t>(content_type));

  // The root ResolvePackageRoot did NOT pick. Older builds sent every
  // installed type into the active update's content folder, so anything they
  // installed is still there and has to stay reachable.
  if (IsPerTitleUpdateContent(content_type)) {
    return root_path_ / fmt::format("{:016X}", xuid) /
           fmt::format("{:08X}", title_id) / content_type_str;
  }
  auto tu_content = ActiveTitleUpdateContentRoot(xuid, title_id);
  if (tu_content.empty()) {
    return {};
  }
  return tu_content / content_type_str;
}

std::filesystem::path ContentManager::ChosenPackageRoot(
    uint64_t xuid, uint32_t title_id, XContentType content_type,
    const std::string_view file_name, uint32_t disc_number) const {
  const auto primary = ResolvePackageRoot(xuid, title_id, content_type);

  auto slot_of = [&](const std::filesystem::path& root) {
    std::filesystem::path path =
        root / xe::to_path(xe::string_util::trim(std::string(file_name)));
    if (disc_number != -1) {
      path /= fmt::format("disc{:03}", disc_number);
    }
    return path;
  };

  if (std::filesystem::exists(slot_of(primary))) {
    return primary;
  }

  const auto alternate = AlternatePackageRoot(xuid, title_id, content_type);
  if (!alternate.empty() && std::filesystem::exists(slot_of(alternate))) {
    return alternate;
  }

  return primary;
}

std::filesystem::path ContentManager::ResolvePackagePath(
    const uint64_t xuid, const XCONTENT_DATA_INTERNAL& data) {
  // The memory unit and the USB stick are storage devices of their own. They
  // shared the hard drive's tree, so whatever the dashboard asked of one it
  // got from the hard drive: it keeps a ContentCache.pkg per device, read the
  // hard drive's three times over, and listed every game in My Games once per
  // device. Their content lives under Devices\mu0 and Devices\usb0 - the
  // volume names XamContentGetDeviceVolumePath gives them - and nothing else
  // about the content tree applies to them.
  if (data.device_id == static_cast<uint32_t>(DummyDeviceId::MU) ||
      data.device_id == static_cast<uint32_t>(DummyDeviceId::USB)) {
    const uint32_t title_id = data.title_id == kCurrentlyRunningTitleId
                                  ? kernel_state_->title_id()
                                  : data.title_id.get();
    uint64_t used_xuid =
        (data.xuid != -1 && data.xuid != 0) ? data.xuid.get() : xuid;
    if (data.content_type == XContentType::kMarketplaceContent ||
        data.content_type == XContentType::kInstaller) {
      used_xuid = 0;
    }
    const char* volume =
        data.device_id == static_cast<uint32_t>(DummyDeviceId::MU) ? "mu0"
                                                                   : "usb0";
    return kernel_state_->emulator()->storage_root() / "Devices" / volume /
           fmt::format("{:016X}", used_xuid) / fmt::format("{:08X}", title_id) /
           fmt::format("{:08X}",
                       static_cast<uint32_t>(data.content_type.get())) /
           xe::to_path(
               xe::ensure_utf8(xe::string_util::trim(data.file_name())));
  }

  // Content path:
  // content_root/title_id/content_type/data_file_name/
  auto get_package_path = [&, data](const uint32_t title_id) {
    uint64_t used_xuid =
        (data.xuid != -1 && data.xuid != 0) ? data.xuid.get() : xuid;

    // All DLCs are stored in common directory, so we need to override xuid for
    // them and probably some other types. Title updates are likewise not
    // profile-specific and always live under xuid 0.
    if (data.content_type == XContentType::kMarketplaceContent ||
        data.content_type == XContentType::kInstaller) {
      used_xuid = 0;
    }

    const std::string final_name =
        xe::ensure_utf8(xe::string_util::trim(data.file_name()));

    // One decision for the slot. A directory package derives its .header path
    // from this one (ComputeHeaderPath), so content and its header can never
    // end up in different trees. A disc is a folder inside the package, chosen
    // when it is mounted, so it plays no part here.
    const auto package_root =
        ChosenPackageRoot(used_xuid, title_id, data.content_type, final_name);

    const std::filesystem::path package_path =
        package_root / xe::to_path(final_name);

    // An XBLIG is content of the XNA Indie Player (584E07D2), but it lives in
    // the XNA library, not the content tree. The 4.0 launcher is handed the
    // game's file name in its launch data and opens it by that name - the
    // same name XamContentLaunchImage resolves through the library.
    const uint32_t resolved_title = title_id == kCurrentlyRunningTitleId
                                        ? kernel_state_->title_id()
                                        : title_id;
    //
    // The library package wins even when something exists at package_path: a
    // folder of the game's name in the update's content tree (on 2026-11-02 an
    // empty one, holding only an empty 584E07D1 and a header Nexia had written
    // for it) shadowed the real package, and the launcher gave up on the game
    // with 0x0C because there was no spa.bin in it.
    std::error_code ec;
    if (resolved_title == kXN_2002) {
      const auto candidate = kernel_state_->emulator()->storage_root() /
                             "xna_library" / xe::to_path(final_name);
      xna::XnaPackageInfo xna_info;
      if (std::filesystem::exists(candidate, ec) &&
          xna::IsXnaPackage(candidate, &xna_info)) {
        XELOGI("ContentManager: '{}' is the XNA library package {}", final_name,
               xe::path_to_utf8(candidate));
        return candidate;
      }
    }
    return package_path;
  };

  if (data.content_type == XContentType::kPublisher) {
    const std::unordered_set<uint32_t> title_ids =
        FindPublisherTitleIds(xuid, data.title_id);

    for (const auto& title_id : title_ids) {
      auto package_path = get_package_path(title_id);

      if (!std::filesystem::exists(package_path)) {
        continue;
      }
      return package_path;
    }
  }

  // Default handling for current title
  return get_package_path(data.title_id);
}

std::unordered_set<uint32_t> ContentManager::FindPublisherTitleIds(
    const uint64_t xuid, uint32_t base_title_id) const {
  if (base_title_id == kCurrentlyRunningTitleId) {
    base_title_id = kernel_state_->title_id();
  }
  std::unordered_set<uint32_t> title_ids = {};

  std::string publisher_id_regex =
      fmt::format("^{:04X}.*", static_cast<uint16_t>(base_title_id >> 16));
  // Get all publisher entries
  auto publisher_entries = xe::filesystem::FilterByName(
      xe::filesystem::ListDirectories(root_path_ /
                                      fmt::format("{:016X}", xuid)),
      std::regex(publisher_id_regex));

  for (const auto& entry : publisher_entries) {
    std::filesystem::path path_to_publisher_dir =
        entry.path / entry.name /
        fmt::format("{:08X}", static_cast<uint32_t>(XContentType::kPublisher));

    if (!std::filesystem::exists(path_to_publisher_dir)) {
      continue;
    }

    title_ids.insert(xe::string_util::from_string<uint32_t>(
        xe::path_to_utf8(entry.name), true));
  }

  // Always remove current title. It will be handled differently
  if (title_ids.count(base_title_id)) {
    title_ids.erase(base_title_id);
  }
  return title_ids;
}

std::unordered_set<uint32_t> ContentManager::FindAllTitleIds(
    const uint64_t xuid) const {
  std::unordered_set<uint32_t> title_ids;

  const std::regex title_dir("^[0-9A-Fa-f]{8}$");

  const auto entries = xe::filesystem::FilterByName(
      xe::filesystem::ListDirectories(root_path_ /
                                      fmt::format("{:016X}", xuid)),
      title_dir);

  for (const auto& entry : entries) {
    title_ids.insert(xe::string_util::from_string<uint32_t>(
        xe::path_to_utf8(entry.name), true));
  }

  // A title whose content all lives under a title update has nothing in the
  // global tree, so the library has to be walked too or it is invisible.
  Emulator* emulator = kernel_state_->emulator();
  if (emulator && emulator->title_update_manager()) {
    const auto library = root_path_.parent_path() / "Library";
    for (const auto& entry : xe::filesystem::FilterByName(
             xe::filesystem::ListDirectories(library), title_dir)) {
      title_ids.insert(xe::string_util::from_string<uint32_t>(
          xe::path_to_utf8(entry.name), true));
    }
  }
  return title_ids;
}

std::vector<XCONTENT_DATA_INTERNAL> ContentManager::ListContent(
    const uint32_t device_id, const uint64_t xuid, const uint32_t title_id,
    const XContentType content_type, const XContentFlag content_flags) {
  std::vector<XCONTENT_DATA_INTERNAL> result;

  std::unordered_set<uint32_t> title_ids = {title_id};
  std::set<uint64_t> xuids = {xuid};

  if (content_type == XContentType::kPublisher) {
    title_ids = FindPublisherTitleIds(xuid, title_id);
  }

  if (content_type == XContentType::kProfile) {
    const auto xuid_dir = xe::filesystem::FilterByName(
        xe::filesystem::ListDirectories(root_path_),
        std::regex("[A-Fa-f0-9]{16}"));

    for (const auto& xuid : xuid_dir) {
      auto package_root =
          ResolvePackageRoot(xe::string_util::from_string<uint64_t>(
                                 xe::path_to_utf8(xuid.name), true),
                             kDashboardID, content_type);
      auto file_infos = xe::filesystem::ListFiles(package_root);

      for (const auto& file_info : file_infos) {
        if (std::unique_ptr<ContentPackage> package =
                OpenPackage(file_info.path / file_info.name)) {
          result.emplace_back(package->GetContentMetadata());
        }
      }
    }
    return result;
  }

  // kAll is "every type" for the xuid and titles asked about - each type
  // directory that is actually there is walked below. It does not widen the
  // query to every profile: the cross-title enumerator already walks every
  // title itself, and widening here too would hand it each item once per
  // title. Only the flag widens it.
  if (content_flags & XContentFlag::kEnumerateAllProfiles) {
    const auto xuid_dir = xe::filesystem::FilterByName(
        xe::filesystem::ListDirectories(root_path_),
        std::regex("[A-Fa-f0-9]{16}"));

    for (const auto& xuid : xuid_dir) {
      xuids.emplace(xe::string_util::from_string<uint64_t>(
          xe::path_to_utf8(xuid.name), true));

      const auto titles = xe::filesystem::FilterByName(
          xe::filesystem::ListDirectories(xuid.path),
          std::regex("[A-Fa-f0-9]{8}"));

      for (const auto& title : titles) {
        title_ids.emplace(xe::string_util::from_string<uint32_t>(
            xe::path_to_utf8(title.name), true));
      }
    }
  }

  // Search for all titles. Used in 1888 dashboard
  if (title_id == kDashboardID && xuid == 0) {
    const auto common_titles = xe::filesystem::FilterByName(
        xe::filesystem::ListDirectories(root_path_ / kCommonContentDirectory),
        std::regex("[A-Fa-f0-9]{8}"));

    for (const auto& title : common_titles) {
      title_ids.emplace(xe::string_util::from_string<uint32_t>(
          xe::path_to_utf8(title.name), true));
    }

    // Installed games live in the library, and a title with nothing else in
    // the common tree has no folder there at all - Tetris Splash was
    // installed and missing from Installed Content, while Castle Crashers
    // only showed because it also had a save folder. Same walk as
    // FindAllTitleIds.
    if (kernel_state_->emulator() &&
        kernel_state_->emulator()->title_update_manager()) {
      const auto library = root_path_.parent_path() / "Library";
      for (const auto& title : xe::filesystem::FilterByName(
               xe::filesystem::ListDirectories(library),
               std::regex("^[A-Fa-f0-9]{8}$"))) {
        title_ids.emplace(xe::string_util::from_string<uint32_t>(
            xe::path_to_utf8(title.name), true));
      }
    }
  }

  // One slot directory's worth of content. `slot_type` is the real type,
  // which for a wildcard query is whichever directory we are standing in.
  auto scan_root = [&](const std::filesystem::path& package_root,
                       const uint64_t slot_xuid, const uint32_t slot_title_id,
                       const XContentType slot_type) {
    auto file_infos = xe::filesystem::ListFiles(package_root);

    for (const auto& file_info : file_infos) {
      // Installed containers and extracted directories with a header alike.
      // A header Nexia wrote for a directory - every save - says 0 bytes, and
      // Storage shows the record's size as it is, so the size is measured.
      if (std::unique_ptr<ContentPackage> package =
              OpenPackage(file_info.path / file_info.name);
          package && package->IsValidPackage()) {
        XCONTENT_DATA_INTERNAL content_data = package->GetContentMetadata();
        if (!content_data.content_size) {
          content_data.content_size =
              PackageSizeOnDisk(file_info.path / file_info.name);
        }
        result.emplace_back(std::move(content_data));
        continue;
      }

      // A file that is not a readable container is not content.
      if (file_info.type != xe::filesystem::FileInfo::Type::kDirectory) {
        continue;
      }

      // A directory with no usable header - written by a build that kept none,
      // or whose header was lost. It is still the title's content; dropping it
      // would make the save vanish from the game.
      XCONTENT_DATA_INTERNAL content_data{};
      content_data.device_id = device_id;
      content_data.content_type = slot_type;
      content_data.set_display_name(xe::path_to_utf16(file_info.name));
      content_data.set_file_name(xe::path_to_utf8(file_info.name));
      content_data.title_id = slot_title_id;
      content_data.xuid = slot_xuid;
      content_data.content_size =
          PackageSizeOnDisk(file_info.path / file_info.name);
      result.emplace_back(std::move(content_data));
    }
  };

  for (const uint64_t user_xuid : xuids) {
    for (const uint32_t raw_id : title_ids) {
      const uint32_t id = raw_id == kCurrentlyRunningTitleId
                              ? kernel_state_->title_id()
                              : raw_id;

      // Search paths:
      // content_root/xuid/title_id/type_name/* and, if the title has an active
      // title update with bundled content, that update's content root too.
      std::vector<std::filesystem::path> roots;
      roots.push_back(root_path_ / fmt::format("{:016X}", user_xuid) /
                      fmt::format("{:08X}", id));
      auto tu_root = ActiveTitleUpdateContentRoot(user_xuid, id);
      if (!tu_root.empty()) {
        roots.push_back(std::move(tu_root));
      }

      for (const auto& root : roots) {
        if (content_type == XContentType::kAll) {
          // "Any type" - walk every type directory that is actually there.
          std::error_code ec;
          if (!std::filesystem::is_directory(root, ec)) {
            continue;
          }
          for (const auto& type_dir : std::filesystem::directory_iterator(
                   root,
                   std::filesystem::directory_options::skip_permission_denied,
                   ec)) {
            if (!type_dir.is_directory(ec)) {
              continue;
            }
            const auto type_name = xe::path_to_utf8(type_dir.path().filename());
            if (type_name == kGameContentHeaderDirName) {
              continue;
            }
            if (type_name.size() != 8) {
              continue;
            }
            const uint32_t type_value =
                xe::string_util::from_string<uint32_t>(type_name, true);
            scan_root(type_dir.path(), user_xuid, id, XContentType(type_value));
          }
          continue;
        }

        scan_root(root / fmt::format("{:08X}", uint32_t(content_type)),
                  user_xuid, id, content_type);
      }

      // The XNA library, laid over the signed-in profile's Indie Player
      // marketplace content - Content\<xuid>\584E07D2\00000002 - which is
      // where a console keeps an XBLIG and where the dashboard looks for
      // installed games. Only for a signed-in profile, so an enumeration that
      // walks the profile and then xuid 0 sees each game once.
      // ResolvePackagePath sends the records back to the library package.
      if (id == kXN_2002 && user_xuid &&
          (content_type == XContentType::kMarketplaceContent ||
           content_type == XContentType::kAll)) {
        auto* xam_state = kernel_state_->xam_state();
        auto* profiles = xam_state ? xam_state->profile_manager() : nullptr;
        if (profiles && profiles->GetProfile(user_xuid)) {
          const auto library =
              kernel_state_->emulator()->storage_root() / "xna_library";
          std::error_code ec;
          for (const auto& entry :
               std::filesystem::directory_iterator(library, ec)) {
            // A locally built title is a directory; a shipped one a container.
            if (!entry.is_regular_file(ec) && !entry.is_directory(ec)) {
              continue;
            }
            xna::XnaPackageInfo info;
            if (!xna::IsXnaPackage(entry.path(), &info)) {
              continue;
            }
            const std::string file_name =
                xe::path_to_utf8(entry.path().filename());
            if (std::any_of(result.begin(), result.end(), [&](const auto& c) {
                  return c.title_id == kXN_2002 &&
                         c.content_type == XContentType::kMarketplaceContent &&
                         xe::string_util::trim(c.file_name()) == file_name;
                })) {
              continue;
            }
            XCONTENT_DATA_INTERNAL content_data{};
            if (std::unique_ptr<ContentPackage> package =
                    OpenPackage(entry.path());
                package && package->IsValidPackage()) {
              content_data = package->GetContentMetadata();
            } else {
              std::string name = info.display_name;
              const size_t dot = name.find_last_of('.');
              if (dot != std::string::npos) {
                name = name.substr(0, dot);
              }
              content_data.set_display_name(xe::to_utf16(name));
              content_data.set_file_name(file_name);
            }
            content_data.device_id = device_id;
            content_data.content_type = XContentType::kMarketplaceContent;
            content_data.title_id = kXN_2002;
            content_data.xuid = user_xuid;
            if (!content_data.content_size) {
              content_data.content_size = PackageSizeOnDisk(entry.path());
            }
            // Temporary: which enumeration the dashboard's installed list
            // makes, and that the library reaches it.
            XELOGE(
                "[xna-overlay] {:016X} '{}' file '{}' {} bytes (asked type "
                "{:08X})",
                user_xuid, xe::to_utf8(content_data.display_name()),
                content_data.file_name(), content_data.content_size.get(),
                uint32_t(content_type));
            result.emplace_back(std::move(content_data));
          }
        }
      }
    }
  }
  return result;
}

std::vector<XCONTENT_DATA_INTERNAL> ContentManager::ListContentODD(
    const uint32_t device_id, const uint64_t xuid, const uint32_t title_id,
    const XContentType content_type) const {
  std::vector<XCONTENT_DATA_INTERNAL> result;

  auto xuid_str = fmt::format("{:016X}", xuid);
  auto title_id_str = fmt::format("{:08X}", title_id);
  auto content_type_str =
      fmt::format("{:08X}", static_cast<uint32_t>(content_type));

  const std::filesystem::path game_content_path =
      std::filesystem::path(kDefaultGameSymbolicLink) / "content" / xuid_str /
      title_id_str / content_type_str;

  auto entry = kernel_state_->file_system()->ResolvePath(
      xe::path_to_utf8(game_content_path));

  if (!entry) {
    return {};
  }

  for (const auto& child : entry->children()) {
    XCONTENT_DATA_AGGREGATE content_data;

    content_data.device_id = device_id;
    content_data.content_type = content_type;
    content_data.set_display_name(xe::path_to_utf16(child->name()));
    content_data.set_file_name(xe::path_to_utf8(child->name()));
    content_data.title_id = title_id;
    content_data.xuid = xuid;
    result.emplace_back(std::move(content_data));
  }

  return result;
}

bool ContentManager::ContentExists(const uint64_t xuid,
                                   const XCONTENT_DATA_INTERNAL& data) {
  if (data.device_id == static_cast<uint32_t>(DummyDeviceId::ODD)) {
    return ResolveDiscPackageEntry(xuid, data) != nullptr;
  }
  auto path = ResolvePackagePath(xuid, data);
  return std::filesystem::exists(path);
}

X_RESULT ContentManager::CreateContent(const std::string_view root_name,
                                       const uint64_t xuid,
                                       const XCONTENT_DATA_INTERNAL& data) {
  auto global_lock = global_critical_region_.Acquire();

  if (IsContentOpen(root_name)) {
    // Already content open with this root name.
    return X_ERROR_ALREADY_EXISTS;
  }

  if (data.device_id == static_cast<uint32_t>(DummyDeviceId::ODD)) {
    return X_ERROR_ACCESS_DENIED;
  }

  auto package_path = ResolvePackagePath(xuid, data);
  if (std::filesystem::exists(package_path)) {
    // Exists, must not!
    return X_ERROR_ALREADY_EXISTS;
  }

  // Ensure that parent path exists
  std::filesystem::create_directories(package_path.parent_path());

  XELOGE("[content-create] {} type {:08X} '{}' for title {:08X} -> {}",
         root_name, static_cast<uint32_t>(data.content_type.get()),
         data.file_name(), kernel_state_->title_id(),
         xe::path_to_utf8(package_path));
  if (!CreateAndMountPackage(package_path, root_name, data)) {
    // Nothing mounted behind the root name. Do not leave an empty slot behind
    // that the next ContentExists would report as the content being there.
    XELOGE("ContentManager: {} did not mount for root '{}'",
           xe::path_to_utf8(package_path), root_name);
    std::error_code ec;
    std::filesystem::remove(package_path, ec);
    return X_ERROR_ACCESS_DENIED;
  }

  return X_ERROR_SUCCESS;
}

X_RESULT ContentManager::OpenContent(const std::string_view root_name,
                                     const uint64_t xuid,
                                     const XCONTENT_DATA_INTERNAL& data,
                                     uint32_t& content_license,
                                     const uint32_t disc_number) {
  auto global_lock = global_critical_region_.Acquire();

  if (IsContentOpen(root_name)) {
    // Already content open with this root name.
    return X_ERROR_ALREADY_EXISTS;
  }

  const std::string root_path =
      disc_number != -1 ? fmt::format("disc{:03}", disc_number) : "";

  ContentPackage* package = nullptr;
  std::filesystem::path package_path;
  if (data.device_id == static_cast<uint32_t>(DummyDeviceId::ODD)) {
    package_path = xe::to_path(DiscPackageGuestPath(xuid, data));
    auto disc_package = OpenDiscPackage(xuid, data);
    if (!disc_package) {
      return X_ERROR_FILE_NOT_FOUND;
    }
    package = MountPackage(root_name, std::move(disc_package), root_path);
  } else {
    package_path = ResolvePackagePath(xuid, data);
    if (!std::filesystem::exists(package_path)) {
      // Does not exist, must be created.
      return X_ERROR_FILE_NOT_FOUND;
    }

    // Open package.
    package = OpenAndMountPackage(package_path, root_name, root_path);
  }
  if (!package) {
    // No device behind the root name. Handing back success would give the
    // guest a drive letter that answers nothing, which a game reports as its
    // save device being unavailable or the save being damaged.
    // The package is there (checked above), so this is not "not found".
    XELOGE("ContentManager: {} did not mount for root '{}'",
           xe::path_to_utf8(package_path), root_name);
    return X_ERROR_ACCESS_DENIED;
  }

  content_license = package->GetContentMetadata().license_mask;

  const uint32_t license_cvar = static_cast<uint32_t>(cvars::license_mask);
  if (license_cvar == 0xFFFFFFFF || license_cvar == 1) {
    content_license |= 1;
  }
  if (license_cvar > 1) {
    content_license |= license_cvar;
  }

  // Check for SPA file in package. Check it only for DLCs
  if (data.content_type == XContentType::kMarketplaceContent) {
    std::string spa_path = fmt::format("{}:\\{}", root_name, kSpaFilename);
    auto spa_update = kernel_state_->file_system()->ResolvePath(spa_path);
    if (spa_update) {
      UpdateSpaData(spa_update);
    }
  }

  return X_ERROR_SUCCESS;
}

X_RESULT ContentManager::CloseContent(const std::string_view root_name) {
  auto global_lock = global_critical_region_.Acquire();

  // 415607D6 - Uses XamContentCreate with name "save", but XamContentClose with
  // "SAVE".
  auto itr = std::ranges::find_if(
      std::as_const(mounted_packages_), [root_name](const auto& content) {
        if (const auto name = content.second->GetRootName(); name) {
          return name.value() == string_key_insensitive::create(root_name);
        }
        return false;
      });

  if (itr == mounted_packages_.cend()) {
    return X_ERROR_FILE_NOT_FOUND;
  }
  CloseOpenedFilesFromContent(root_name);

  mounted_packages_.erase(itr);
  return X_ERROR_SUCCESS;
}

void ContentManager::CloseAllContent() {
  // Everything the title opened through XamContentCreate/Open. Profiles are
  // packages too now, and they belong to the signed-in user, not the title -
  // closing them would leave the profile unmounted for the next title. A root
  // name that is a device path is the title's own image, mounted by the
  // emulator, which the title switch replaces itself.
  std::vector<std::string> roots;
  {
    auto global_lock = global_critical_region_.Acquire();
    for (const auto& [device_path, package] : mounted_packages_) {
      const auto root_name = package->GetRootName();
      if (!root_name || root_name->view().empty() ||
          root_name->view().front() == '\\') {
        continue;
      }
      if (package->GetContainerMetadata()->content_type ==
          XContentType::kProfile) {
        continue;
      }
      roots.emplace_back(root_name->view());
    }
  }
  for (const std::string& root : roots) {
    CloseContent(root);
  }
}

X_RESULT ContentManager::CloseContentByDeviceName(
    const std::string_view device_name) {
  auto global_lock = global_critical_region_.Acquire();

  auto it = std::ranges::find_if(
      std::as_const(mounted_packages_), [device_name](const auto& entry) {
        return entry.second->GetDevicePath() == device_name;
      });

  if (it == mounted_packages_.end()) {
    return X_ERROR_FILE_NOT_FOUND;
  }

  mounted_packages_.erase(it);
  return X_ERROR_SUCCESS;
}

X_RESULT ContentManager::GetContentThumbnail(const uint64_t xuid,
                                             const XCONTENT_DATA_INTERNAL& data,
                                             std::vector<uint8_t>& buffer) {
  auto global_lock = global_critical_region_.Acquire();
  X_RESULT result = X_ERROR_FILE_NOT_FOUND;

  // Find pacakge based on provided data.
  if (auto itr = std::ranges::find_if(
          as_const(mounted_packages_),
          [data](const auto& content) {
            return data == content.second->GetContentMetadata();
          });
      itr != mounted_packages_.cend()) {
    result = itr->second->GetThumbnail(buffer);
  } else if (auto package = OpenPackage(xuid, data); package) {
    // Package is not mounted. Fallback to opening package.
    result = package->GetThumbnail(buffer);
  }

  if ((result != X_ERROR_SUCCESS || buffer.empty()) &&
      data.file_name() == "NexiaShortcut") {
    Emulator* emulator = kernel_state_->emulator();
    PlayedDB* played = emulator ? emulator->played_db() : nullptr;
    if (played && played->is_open()) {
      for (const PlayedTitle& title : played->GetRecent(0)) {
        if (title.title_id == data.title_id && !title.icon.empty()) {
          buffer = title.icon;
          return X_ERROR_SUCCESS;
        }
      }
    }
  }

  if (result == X_ERROR_SUCCESS ||
      data.content_type != XContentType::kProfile) {
    return result;
  }

  // A profile's thumbnail IS its gamerpic. A profile made before its package
  // header carried one has only the picture, as a file inside the profile.
  const auto package_path = ResolvePackagePath(xuid, data);
  for (const auto tile : {XTileType::kGamerTile, XTileType::kGamerTileSmall}) {
    const auto name = kTileFileNames.find(tile);
    if (name == kTileFileNames.end()) {
      continue;
    }
    const auto icon_path = package_path / name->second;
    std::error_code ec;
    if (!std::filesystem::is_regular_file(icon_path, ec)) {
      continue;
    }
    auto file = xe::filesystem::OpenFile(icon_path, "rb");
    if (!file) {
      continue;
    }
    buffer.resize(std::filesystem::file_size(icon_path, ec));
    buffer.resize(fread(buffer.data(), 1, buffer.size(), file));
    fclose(file);
    return X_ERROR_SUCCESS;
  }
  return X_ERROR_FILE_NOT_FOUND;
}

X_RESULT ContentManager::SetContentThumbnail(const uint64_t xuid,
                                             const XCONTENT_DATA_INTERNAL& data,
                                             std::span<const uint8_t> buffer) {
  auto global_lock = global_critical_region_.Acquire();
  if (auto itr = std::ranges::find_if(
          as_const(mounted_packages_),
          [data](const auto& content) {
            return data == content.second->GetContentMetadata();
          });
      itr != mounted_packages_.cend()) {
    return itr->second->SetThumbnail(buffer);
  }

  // Package is not mounted. Fallback to opening package.
  auto package = OpenPackage(xuid, data);
  if (!package) {
    return X_ERROR_FILE_NOT_FOUND;
  }
  return package->SetThumbnail(buffer);
}

X_RESULT ContentManager::DeleteContent(const uint64_t xuid,
                                       const XCONTENT_DATA_INTERNAL& data) {
  auto global_lock = global_critical_region_.Acquire();

  if (IsContentOpen(data)) {
    // TODO(Gliniak): Get real error code for this case.
    return X_ERROR_ACCESS_DENIED;
  }

  auto package_path = ResolvePackagePath(xuid, data);
  XELOGE("[vfs-delete] DeleteContent xuid {:016X} type {:08X} -> {}", xuid,
         static_cast<uint32_t>(data.content_type.get()),
         xe::path_to_utf8(package_path));
  std::error_code ec;
  const auto removed = std::filesystem::remove_all(package_path, ec);

  if (ec) {
    XELOGE("ContentManager: Failed to delete {}: {}",
           xe::path_to_utf8(package_path), ec.message());
    return X_ERROR_ACCESS_DENIED;
  }

  if (removed == 0) {
    return X_ERROR_FILE_NOT_FOUND;
  }

  std::filesystem::remove(ComputeHeaderPath(package_path), ec);
  return X_ERROR_SUCCESS;
}

std::filesystem::path ContentManager::ResolveGameUserContentPath(
    const uint64_t xuid) {
  auto xuid_str = fmt::format("{:016X}", xuid);
  auto title_id = fmt::format("{:08X}", kernel_state_->title_id());

  return root_path_ / xuid_str / kDashboardStringID / "00010000" / xuid_str /
         title_id;
}

bool ContentManager::IsContentOpen(const XCONTENT_DATA_INTERNAL& data) const {
  auto global_lock = global_critical_region_.Acquire();
  return std::ranges::any_of(mounted_packages_, [&data](const auto& content) {
    return data == content.second->GetContentMetadata();
  });
}

bool ContentManager::IsContentOpen(const std::string_view root_name) const {
  auto global_lock = global_critical_region_.Acquire();
  const auto key = string_key_insensitive::create(root_name);
  return std::ranges::any_of(mounted_packages_, [&key](const auto& content) {
    return content.second->GetRootName() == key;
  });
}

void ContentManager::CloseOpenedFilesFromContent(
    const std::string_view root_name) {
  // TODO(Gliniak): Cleanup this code to care only about handles
  // related to provided content
  const std::vector<object_ref<XFile>> all_files_handles =
      kernel_state_->object_table()->GetObjectsByType<XFile>(
          XObject::Type::File);

  std::string resolved_path = "";
  if (!kernel_state_->file_system()->FindSymbolicLink(
          std::string(root_name) + ':', resolved_path)) {
    // There is no symbolic link, so no files to close.
    return;
  }

  for (const object_ref<XFile>& file : all_files_handles) {
    std::string file_path = file->entry()->absolute_path();
    bool is_file_inside_content = utf8::starts_with(file_path, resolved_path);

    if (is_file_inside_content) {
      file->ReleaseHandle();
    }
  }
}

uint64_t ContentManager::GetContentTotalSpace() const {
  std::error_code ec;
  const auto drive_stats = std::filesystem::space(root_path_, ec);
  if (ec) {
    XELOGW("{}: {} (:08X)", __func__, ec.message(), ec.value());
    return 0;
  }

  return drive_stats.capacity;
}

uint64_t ContentManager::GetContentFreeSpace() const {
  std::error_code ec;
  const auto drive_stats = std::filesystem::space(root_path_, ec);
  if (ec) {
    XELOGW("{}: {} (:08X)", __func__, ec.message(), ec.value());
    return 0;
  }

  return drive_stats.free;
}

bool ContentManager::UpdateSpaData(vfs::Entry* spa_file_update) {
  vfs::File* file;
  if (spa_file_update->Open(vfs::FileAccess::kFileReadData, &file) !=
      X_STATUS_SUCCESS) {
    return false;
  }

  std::vector<uint8_t> data(spa_file_update->size());

  size_t read_bytes = 0;
  if (file->ReadSync(std::span<uint8_t>(data.data(), spa_file_update->size()),
                     0, &read_bytes) != X_STATUS_SUCCESS) {
    return false;
  }

  xam::SpaInfo new_spa_data(std::span<uint8_t>(data.data(), data.size()));
  kernel_state_->xam_state()->LoadSpaInfo(&new_spa_data);
  kernel_state_->emulator()->game_info_database()->Update(&new_spa_data);
  return true;
}

X_STATUS ContentManager::InstallContentPackage(
    const ContentPackage* package,
    const std::filesystem::path& installation_path,
    const std::filesystem::path& header_path, uint64_t& installation_progress,
    bool force_extract) {
  // Remove this path when STFS Writer is available.
  if (!package->IsReadOnly() || force_extract) {
    // Check if file with the same name exists. Directory and File cannot
    // coexist.
    if (const auto info = xe::filesystem::GetInfo(installation_path); info) {
      if (info->type != xe::filesystem::FileInfo::Type::kDirectory) {
        return X_ERROR_ALREADY_EXISTS;
      }
    }

    const std::error_code ec = xe::filesystem::CreateFolder(installation_path);
    if (ec) {
      return X_STATUS_UNSUCCESSFUL;
    }
    // No need to create header if we just want to extract some data outside of
    // content.
    if (!force_extract) {
      ExtractContentHeader(header_path, *package->GetContainerHeader());
    }
    return vfs::VirtualFileSystem::ExtractDeviceFiles(
        package->GetDevice(), installation_path, installation_progress);
  }

  X_STATUS result = X_STATUS_UNSUCCESSFUL;
  // Copying package. For STFS it's easy as there is only one file to copy.
  // For SVOD we need to copy main header file + .data directory with files
  // inside.
  switch (package->GetContainerMetadata()->volume_type) {
    case XContentVolumeType::kStfs:
      if (xe::filesystem::Copy(package->GetPackageHostPath(), installation_path,
                               installation_progress)) {
        result = X_STATUS_SUCCESS;
      }
      break;
    case XContentVolumeType::kSvod: {
      const auto host_path = package->GetPackageHostPath();

      // Copy main file
      if (xe::filesystem::Copy(host_path, installation_path,
                               installation_progress)) {
        result = X_STATUS_SUCCESS;
      }

      // Copy .data directory with files.
      std::filesystem::path dest_data_fragment_path = installation_path;
      dest_data_fragment_path += ".data";

      xe::filesystem::CreateFolder(dest_data_fragment_path);

      std::filesystem::path src_package_path = host_path;
      src_package_path += ".data";

      auto fragment_files = filesystem::ListFiles(src_package_path);

      for (const auto& fragment : fragment_files) {
        const auto path = fragment.path / fragment.name;
        xe::filesystem::Copy(path, dest_data_fragment_path / fragment.name,
                             installation_progress);
      }

    } break;
    default:
      XELOGE("{}: Unsupported package type: {}", __func__,
             static_cast<uint32_t>(
                 package->GetContainerMetadata()->volume_type.get()));
  }
  return result;
}

}  // namespace xam
}  // namespace kernel
}  // namespace xe
