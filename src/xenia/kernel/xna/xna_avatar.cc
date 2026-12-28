/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xna/xna_avatar.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/string.h"
#include "xenia/emulator.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/title_id_utils.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/profile_manager.h"
#include "xenia/kernel/xam/user_profile.h"
#include "xenia/kernel/xam/user_settings.h"
#include "xenia/kernel/xam/user_tracker.h"
#include "xenia/kernel/xam/xam_state.h"
#include "xenia/kernel/xam/xcontent/xcontent_package_container.h"
#include "xenia/vfs/devices/xcontent_container_device.h"
#include "xenia/vfs/entry.h"
#include "xenia/vfs/file.h"

namespace xe {
namespace kernel {
namespace xna {

namespace {

constexpr uint32_t kAvatarTitleId = 0xFFFE07DFu;
constexpr uint32_t kWireMale = 1;
constexpr uint32_t kWireFemale = 0;

std::mutex random_mutex;
std::mt19937 random_generator{std::random_device{}()};

XnaAvatarDescriptionBytes Serialize(const avatar::Description& description) {
  return avatar::SerializeDescription(description);
}

uint64_t SlotXuid(uint32_t slot) {
  auto* state = kernel_state();
  if (!state || !state->xam_state() || slot >= 4) {
    return 0;
  }
  auto* profiles = state->xam_state()->profile_manager();
  auto* profile =
      profiles ? profiles->GetProfile(static_cast<uint8_t>(slot)) : nullptr;
  return profile ? profile->xuid() : 0;
}

bool ReadPackageFile(const std::filesystem::path& package,
                     const std::string_view name, std::vector<uint8_t>* out) {
  // The device reads through the package's mapped file, so the package has to
  // outlive it. Never registered, so nothing else can see it.
  auto* state = kernel_state();
  if (!state) {
    return false;
  }
  xam::ContentPackageContainer container(state->file_system(),
                                         "\\NexiaAvatarAsset", package);
  if (!container.IsValidPackage()) {
    return false;
  }
  auto device = container.MountPackage();
  if (!device || !device->Initialize()) {
    return false;
  }
  vfs::Device* base = device.get();
  vfs::Entry* entry = base->ResolvePath(name);
  if (!entry) {
    return false;
  }
  vfs::File* file = nullptr;
  if (entry->Open(vfs::FileAccess::kGenericRead, &file) != X_STATUS_SUCCESS ||
      !file) {
    return false;
  }
  out->resize(static_cast<size_t>(entry->size()));
  size_t read = 0;
  const bool ok = out->empty() ||
                  file->ReadSync(std::span<uint8_t>(out->data(), out->size()),
                                 0, &read) == X_STATUS_SUCCESS;
  file->Destroy();
  if (!ok) {
    return false;
  }
  out->resize(read);
  return !out->empty();
}

// Every item the scan accepted, in the order it found them. Written once
// under the same call_once that builds the catalogue and only read after, so
// it needs no lock of its own.
std::vector<XnaInstalledAvatarAsset>& InstalledAvatarAssets() {
  static std::vector<XnaInstalledAvatarAsset> assets;
  return assets;
}

void AddAvatarAssetPackage(avatar::Catalog* catalog,
                           const std::filesystem::path& path) {
  const auto header = vfs::XContentContainerDevice::ReadContainerHeader(path);
  if (!header || !header->content_header.is_magic_valid() ||
      header->content_metadata.content_type != XContentType::kAvatarItem) {
    return;
  }
  const auto& asset_data =
      header->content_metadata.metadata_v2.avatar_asset_data;
  std::array<uint8_t, 16> asset_id;
  std::memcpy(asset_id.data(), asset_data.asset_id, asset_id.size());
  const std::u16string display =
      header->content_metadata.display_name(XLanguage::kEnglish);
  const std::string name = xe::to_utf8(display);
  std::vector<uint8_t> blob;
  if (!ReadPackageFile(path, "asset_v2.bin", &blob)) {
    XELOGW("[xna] avatar: {} ('{}') has no asset_v2.bin",
           xe::path_to_utf8(path), name);
    return;
  }
  XnaInstalledAvatarAsset installed;
  installed.asset_id = asset_id;
  // The last four bytes of the asset id ARE the awarding title id - that is
  // how the editor builds the enumerator's title argument, so taking it from
  // anywhere else would answer a different question.
  installed.title_id = (uint32_t(asset_id[12]) << 24) |
                       (uint32_t(asset_id[13]) << 16) |
                       (uint32_t(asset_id[14]) << 8) | uint32_t(asset_id[15]);
  installed.sub_category = asset_data.sub_category;
  installed.colorizable = asset_data.colorizable;
  installed.skeleton_version_mask = asset_data.skeleton_version_mask;
  installed.name = display;
  installed.path = path;
  InstalledAvatarAssets().push_back(std::move(installed));
  if (catalog->AddAsset(asset_id, name, std::move(blob))) {
    XELOGI("[xna] avatar: added '{}' from {}", name, xe::path_to_utf8(path));
  } else {
    XELOGW("[xna] avatar: '{}' in {} is not a usable avatar asset", name,
           xe::path_to_utf8(path));
  }
}

// The unpacked form: <asset id in 32 hex digits>/asset_v2.bin, with icon.png
// beside it. There is no container header to read, so the folder name is the
// only statement of identity - which is exactly what the packaged form puts in
// its metadata, so nothing is lost but the display name.
void AddAvatarAssetFolder(avatar::Catalog* catalog,
                          const std::filesystem::path& path) {
  const std::string folder = xe::path_to_utf8(path.filename());
  if (folder.size() != 32) {
    return;
  }
  std::array<uint8_t, 16> asset_id = {};
  for (size_t i = 0; i < asset_id.size(); ++i) {
    const auto digit = [&](size_t at) -> int {
      const char c = folder[at];
      if (c >= '0' && c <= '9') {
        return c - '0';
      }
      if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
      }
      if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
      }
      return -1;
    };
    const int hi = digit(i * 2);
    const int lo = digit(i * 2 + 1);
    if (hi < 0 || lo < 0) {
      return;
    }
    asset_id[i] = uint8_t((hi << 4) | lo);
  }
  std::vector<uint8_t> blob;
  {
    std::ifstream file(path / "asset_v2.bin", std::ios::binary);
    if (!file) {
      return;
    }
    blob.assign(std::istreambuf_iterator<char>(file),
                std::istreambuf_iterator<char>());
  }
  if (blob.empty()) {
    return;
  }
  XnaInstalledAvatarAsset installed;
  installed.asset_id = asset_id;
  installed.title_id = (uint32_t(asset_id[12]) << 24) |
                       (uint32_t(asset_id[13]) << 16) |
                       (uint32_t(asset_id[14]) << 8) | uint32_t(asset_id[15]);
  installed.name = xe::to_utf16(folder);
  installed.path = path;
  InstalledAvatarAssets().push_back(std::move(installed));
  if (catalog->AddAsset(asset_id, folder, std::move(blob))) {
    XELOGI("[xna] avatar: added unpacked {}", xe::path_to_utf8(path));
  } else {
    XELOGW("[xna] avatar: unpacked {} is not a usable avatar asset",
           xe::path_to_utf8(path));
  }
}

void AddInstalledAvatarAssets(avatar::Catalog* catalog,
                              const std::filesystem::path& content_root) {
  constexpr auto options =
      std::filesystem::directory_options::skip_permission_denied;
  const auto add_files = [&](const std::filesystem::path& folder) {
    std::error_code ec;
    for (const auto& file :
         std::filesystem::directory_iterator(folder, options, ec)) {
      std::error_code file_ec;
      if (file.is_regular_file(file_ec)) {
        AddAvatarAssetPackage(catalog, file.path());
      } else if (file.is_directory(file_ec)) {
        // An item installed by unpacking rather than by keeping the package:
        // the folder is named with the asset id and holds the same files the
        // container would have. Only the regular-file form was handled, so
        // the one avatar item on this machine was invisible to every export
        // that asks what the user owns.
        AddAvatarAssetFolder(catalog, file.path());
      }
    }
  };
  std::error_code ec;
  for (const auto& owner :
       std::filesystem::directory_iterator(content_root, options, ec)) {
    std::error_code owner_ec;
    if (!owner.is_directory(owner_ec)) {
      continue;
    }
    for (const auto& title :
         std::filesystem::directory_iterator(owner.path(), options, owner_ec)) {
      std::error_code title_ec;
      if (title.is_directory(title_ec)) {
        add_files(title.path() / "00009000");
      }
    }
    std::error_code profile_ec;
    for (const auto& profile : std::filesystem::directory_iterator(
             owner.path() / "FFFE07D1" / "00010000", options, profile_ec)) {
      std::error_code entry_ec;
      if (profile.is_directory(entry_ec)) {
        add_files(profile.path() / "AvatarAssets");
      }
    }
  }
}

}  // namespace

avatar::Catalog* XnaAvatarCatalog() {
  auto* state = kernel_state();
  auto* emulator = state ? state->emulator() : nullptr;
  if (!emulator) {
    return nullptr;
  }
  avatar::Catalog* catalog =
      avatar::SharedCatalog(emulator->content_root(), ReadPackageFile);
  if (catalog) {
    static std::once_flag assets_loaded;
    std::call_once(assets_loaded, [&]() {
      AddInstalledAvatarAssets(catalog, emulator->content_root());
    });
  }
  return catalog;
}

const std::vector<XnaInstalledAvatarAsset>& XnaInstalledAvatarAssets() {
  // Going through the catalogue is what makes the scan run; the list is empty
  // until it has.
  XnaAvatarCatalog();
  return InstalledAvatarAssets();
}

const XnaInstalledAvatarAsset* XnaFindInstalledAvatarAsset(
    const uint8_t* asset_id) {
  if (!asset_id) {
    return nullptr;
  }
  for (const auto& asset : XnaInstalledAvatarAssets()) {
    if (std::memcmp(asset.asset_id.data(), asset_id, asset.asset_id.size()) ==
        0) {
      return &asset;
    }
  }
  return nullptr;
}

bool XnaReadInstalledAvatarAssetFile(const XnaInstalledAvatarAsset& asset,
                                     std::string_view file_name,
                                     std::vector<uint8_t>* out) {
  std::error_code ec;
  if (std::filesystem::is_directory(asset.path, ec)) {
    std::ifstream file(asset.path / xe::to_path(file_name), std::ios::binary);
    if (!file) {
      return false;
    }
    out->assign(std::istreambuf_iterator<char>(file),
                std::istreambuf_iterator<char>());
    return !out->empty();
  }
  return ReadPackageFile(asset.path, file_name, out);
}

std::filesystem::path XnaAvatarProfilePath(uint64_t xuid) {
  auto* state = kernel_state();
  if (!state || !state->xam_state() || !xuid) {
    return {};
  }
  auto* profiles = state->xam_state()->profile_manager();
  if (!profiles) {
    return {};
  }
  const xam::UserProfile* profile = profiles->GetProfileAny(xuid);
  const uint64_t offline_xuid = profile ? profile->xuid() : xuid;
  return profiles->GetProfileContentPath(offline_xuid, kAvatarTitleId) /
         "NexiaAvatar.nxav";
}

namespace {

bool LoadProfileFile(uint64_t xuid, avatar::Description* out) {
  const std::filesystem::path path = XnaAvatarProfilePath(xuid);
  if (path.empty()) {
    return false;
  }
  std::ifstream file(path, std::ios::binary);
  if (!file) {
    return false;
  }
  std::vector<uint8_t> bytes(avatar::kDescriptionBytes);
  file.read(reinterpret_cast<char*>(bytes.data()), bytes.size());
  if (size_t(file.gcount()) != bytes.size()) {
    return false;
  }
  return avatar::ParseDescription(bytes.data(), bytes.size(), out);
}

bool LoadProfileSetting(uint64_t xuid, std::vector<uint8_t>* out) {
  auto* state = kernel_state();
  if (!state || !state->xam_state()) {
    return false;
  }
  auto* tracker = state->xam_state()->user_tracker();
  auto* profiles = state->xam_state()->profile_manager();
  if (!tracker || !profiles) {
    return false;
  }
  const xam::UserProfile* profile = profiles->GetProfileAny(xuid);
  xam::UserProfile* user =
      state->xam_state()->GetUserProfile(profile ? profile->xuid() : xuid);
  if (!user) {
    return false;
  }
  const auto setting = tracker->GetSetting(
      user, kDashboardID,
      static_cast<uint32_t>(
          xam::UserSettingId::XPROFILE_GAMERCARD_AVATAR_INFO_1));
  if (!setting || setting->get_type() != xam::X_USER_DATA_TYPE::BINARY) {
    return false;
  }
  const std::span<const uint8_t> bytes = setting->get_extended_data();
  out->assign(bytes.begin(), bytes.end());
  return !out->empty();
}

}  // namespace

bool XnaAvatarLoadProfile(uint64_t xuid, avatar::Description* out) {
  avatar::Description saved;
  const bool have_file = LoadProfileFile(xuid, &saved);
  std::vector<uint8_t> stored;
  if (LoadProfileSetting(xuid, &stored) &&
      avatar::ParseAnyDescription(XnaAvatarCatalog(), stored.data(),
                                  stored.size(), out)) {
    if (have_file && avatar::HasManifestLayout(stored.data(), stored.size())) {
      for (uint32_t slot = 0; slot < avatar::kClothingSlotCount; ++slot) {
        if (out->items[slot] == saved.items[slot]) {
          out->custom[slot] = saved.custom[slot];
        }
      }
    }
    return true;
  }
  if (have_file) {
    *out = saved;
  }
  return have_file;
}

bool XnaAvatarSaveProfile(uint64_t xuid,
                          const avatar::Description& description) {
  if (!XnaAvatarWriteProfileFile(xuid, description)) {
    return false;
  }
  XnaAvatarWriteProfileSetting(xuid, description);
  return true;
}

void XnaAvatarWriteProfileSetting(uint64_t xuid,
                                  const avatar::Description& description) {
  auto* state = kernel_state();
  if (!state || !state->xam_state()) {
    return;
  }
  auto* tracker = state->xam_state()->user_tracker();
  auto* profiles = state->xam_state()->profile_manager();
  if (!tracker || !profiles) {
    return;
  }
  const xam::UserProfile* profile = profiles->GetProfileAny(xuid);
  if (!profile) {
    return;
  }
  const auto bytes = avatar::SerializeManifest(XnaAvatarCatalog(), description,
                                               profile->xuid());
  const std::vector<uint8_t> data(bytes.begin(), bytes.end());
  const xam::UserSetting setting(
      xam::UserSettingId::XPROFILE_GAMERCARD_AVATAR_INFO_1, data);
  tracker->UpsertSetting(profile->xuid(), kDashboardID, &setting);
  XELOGI("[xna] avatar: {:016X} written to the dashboard profile",
         profile->xuid());
}

void XnaAvatarSyncProfileSetting(uint64_t xuid) {
  auto* state = kernel_state();
  if (!state || !state->xam_state()) {
    return;
  }
  auto* tracker = state->xam_state()->user_tracker();
  xam::UserProfile* user = state->xam_state()->GetUserProfile(xuid);
  if (!tracker || !user) {
    return;
  }
  avatar::Description saved;
  bool have = LoadProfileFile(xuid, &saved);
  const auto setting = tracker->GetSetting(
      user, kDashboardID,
      static_cast<uint32_t>(
          xam::UserSettingId::XPROFILE_GAMERCARD_AVATAR_INFO_1));
  if (setting && setting->get_type() == xam::X_USER_DATA_TYPE::BINARY) {
    const std::span<const uint8_t> bytes = setting->get_extended_data();
    if (avatar::HasManifestLayout(bytes.data(), bytes.size())) {
      return;
    }
    avatar::Description stored;
    if (avatar::ParseDescription(bytes.data(), bytes.size(), &stored)) {
      saved = stored;
      have = true;
    }
  }
  if (!have) {
    return;
  }
  XELOGI("[xna] avatar: {:016X} dashboard setting rewritten as a manifest",
         xuid);
  XnaAvatarWriteProfileSetting(xuid, saved);
}

bool XnaAvatarWriteProfileFile(uint64_t xuid,
                               const avatar::Description& description) {
  const std::filesystem::path path = XnaAvatarProfilePath(xuid);
  if (path.empty()) {
    return false;
  }
  std::error_code error;
  std::filesystem::create_directories(path.parent_path(), error);
  std::ofstream file(path, std::ios::binary | std::ios::trunc);
  if (!file) {
    XELOGW("[xna] avatar: could not write {}", xe::path_to_utf8(path));
    return false;
  }
  const auto bytes = avatar::SerializeDescription(description);
  file.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  XELOGI("[xna] avatar: saved {:016X} to {}", xuid, xe::path_to_utf8(path));
  return bool(file);
}

XnaAvatarDescriptionBytes XnaAvatarDescriptionForXuid(uint64_t xuid) {
  avatar::Description description;
  if (xuid && XnaAvatarLoadProfile(xuid, &description)) {
    XELOGI("[xna] avatar: {:016X} uses {}", xuid,
           xe::path_to_utf8(XnaAvatarProfilePath(xuid)));
    return Serialize(description);
  }
  avatar::Catalog* catalog = XnaAvatarCatalog();
  if (!catalog) {
    XELOGW("[xna] avatar: {:016X} has no catalog, empty description", xuid);
    return Serialize(description);
  }
  XELOGI("[xna] avatar: {:016X} has no saved avatar at '{}', random", xuid,
         xe::path_to_utf8(XnaAvatarProfilePath(xuid)));
  std::mt19937 generator(uint32_t(xuid ^ (xuid >> 32)));
  return Serialize(avatar::RandomDescription(*catalog, generator, -1));
}

XnaAvatarDescriptionBytes XnaAvatarDescriptionForGamer(uint32_t gamer) {
  const uint64_t xuid = SlotXuid(gamer);
  if (xuid) {
    return XnaAvatarDescriptionForXuid(xuid);
  }
  avatar::Catalog* catalog = XnaAvatarCatalog();
  if (!catalog) {
    return Serialize(avatar::Description());
  }
  std::mt19937 generator(gamer + 1);
  return Serialize(avatar::RandomDescription(*catalog, generator, -1));
}

XnaAvatarDescriptionBytes XnaAvatarRandomDescription(int32_t wire_body) {
  const int32_t body = wire_body == int32_t(kWireMale)     ? 1
                       : wire_body == int32_t(kWireFemale) ? 0
                                                           : -1;
  avatar::Catalog* catalog = XnaAvatarCatalog();
  std::lock_guard<std::mutex> lock(random_mutex);
  if (!catalog) {
    avatar::Description description;
    description.body =
        uint8_t(body >= 0 ? body : int32_t(random_generator() & 1));
    description.height = uint8_t(random_generator() & 0xFF);
    return Serialize(description);
  }
  return Serialize(avatar::RandomDescription(*catalog, random_generator, body));
}

XnaAvatarManifestBytes XnaAvatarManifestForXuid(uint64_t xuid) {
  std::vector<uint8_t> stored;
  if (xuid && LoadProfileSetting(xuid, &stored) &&
      avatar::HasManifestLayout(stored.data(), stored.size())) {
    XnaAvatarManifestBytes manifest = {};
    std::memcpy(manifest.data(), stored.data(), manifest.size());
    return manifest;
  }
  const auto bytes = XnaAvatarDescriptionForXuid(xuid);
  avatar::Catalog* catalog = XnaAvatarCatalog();
  return avatar::SerializeManifest(
      catalog,
      avatar::DescriptionFromBytes(catalog, bytes.data(), bytes.size()), xuid);
}

XnaAvatarManifestBytes XnaAvatarRandomManifest(int32_t wire_body) {
  const auto bytes = XnaAvatarRandomDescription(wire_body);
  avatar::Catalog* catalog = XnaAvatarCatalog();
  return avatar::SerializeManifest(
      catalog,
      avatar::DescriptionFromBytes(catalog, bytes.data(), bytes.size()), 0);
}

}  // namespace xna
}  // namespace kernel
}  // namespace xe
