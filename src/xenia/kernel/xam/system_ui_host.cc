/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/system_ui_host.h"

#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#include "third_party/fmt/include/fmt/xchar.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/memory.h"
#include "xenia/base/string.h"
#include "xenia/cpu/processor.h"
#include "xenia/emulator.h"
#include "xenia/hid/input.h"
#include "xenia/hid/input_system.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/title_id_utils.h"
#include "xenia/kernel/user_module.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/ui/gamercard_ui.h"
#include "xenia/kernel/xam/xam_private.h"
#include "xenia/kernel/xam/xam_state.h"
#include "xenia/kernel/xthread.h"
#include "xenia/xbox.h"

namespace xe {
namespace kernel {
namespace xam {

using namespace xe::hid;

namespace {

constexpr uint32_t kMessageLoad = 0x80000004;
constexpr uint32_t kMessageUnload = 0x80000005;
constexpr uint32_t kMessageAttach = 0x80000008;
constexpr uint32_t kMessageFrame = 0x8000000A;
constexpr uint32_t kCreateProfileModuleId = 14;

constexpr uint16_t kRegisterClass = 10018;
constexpr uint16_t kAddChild = 10155;
constexpr uint16_t kUnlink = 10156;
constexpr uint16_t kGetParent = 10157;
constexpr uint16_t kSetScale = 10169;
constexpr uint16_t kSetUserFocus = 10204;
constexpr uint16_t kGetUserFocus = 10205;
constexpr uint16_t kSetVisualPrefix = 10210;
constexpr uint16_t kLoadVisual = 10226;
constexpr uint16_t kSceneCreate = 10252;

constexpr uint32_t kKnownSceneCreate = 0x921E77A8;
constexpr uint32_t kKnownGetNavigation = 0x921E1950;
constexpr uint16_t kXamGetNavigation = 804;

constexpr uint32_t kStubBase = 0x9010CD40;
constexpr uint32_t kStubPassive = kStubBase;
constexpr uint32_t kStubCreate = kStubBase + 0x10;
constexpr uint32_t kStubNavigation = kStubBase + 0x50;

constexpr uint32_t kPoolSize = 0x1040;
constexpr uint32_t kScratchSize = 0x1000;
constexpr uint32_t kSurface = 1;

struct Link {
  uint16_t xam;
  uint16_t dash;
};

constexpr Link kLinks[] = {
    {800, 10352}, {802, 10034}, {805, 10028}, {806, 10029}, {807, 10032},
    {808, 10155}, {809, 10193}, {810, 10177}, {813, 10202}, {814, 10176},
    {816, 10160}, {817, 10157}, {818, 10205}, {821, 10192}, {822, 10165},
    {824, 10204}, {825, 10201}, {826, 10016}, {827, 10053}, {828, 10026},
    {831, 10036}, {834, 10051}, {836, 10054}, {837, 10246}, {838, 10025},
    {840, 10044}, {841, 10206}, {842, 10018}, {855, 10252}, {856, 10255},
    {857, 10253}, {858, 10254}, {859, 10260}, {863, 10033}, {866, 10019},
    {868, 10038}, {872, 10030}, {874, 10002}, {878, 10059}, {881, 10039},
    {882, 10184}, {889, 10079}, {890, 10080}, {891, 10094}, {892, 10048},
    {895, 10265}, {900, 10156}, {901, 10162}, {908, 10431}, {915, 10309},
    {919, 10453}, {921, 10199}, {922, 10090}, {924, 11576}, {925, 10424},
    {926, 10303}, {934, 10037}, {945, 10167}, {948, 10438}, {991, 10166},
};

struct X_SYSTEM_APP_LOAD {
  xe::be<uint32_t> flags;
  xe::be<uint32_t> data_ptr;
  xe::be<uint32_t> module_handle;
  xe::be<uint32_t> user_index;
};
static_assert_size(X_SYSTEM_APP_LOAD, 0x10);

struct X_CREATE_PROFILE_DATA {
  xe::be<uint32_t> user_index;
  xe::be<uint32_t> type;
  uint8_t unknown_08[8];
  char email[0x78];
};
static_assert_size(X_CREATE_PROFILE_DATA, 0x88);

struct X_XUI_CLASS {
  xe::be<uint32_t> size;
  xe::be<uint32_t> name_ptr;
  xe::be<uint32_t> base_name_ptr;
  xe::be<uint32_t> details_ptr;
  xe::be<uint32_t> object_proc;
  xe::be<uint32_t> create_instance;
  xe::be<uint32_t> destroy_instance;
  xe::be<uint32_t> properties_ptr;
  xe::be<uint32_t> property_count;
  xe::be<uint32_t> is_extension;
};
static_assert_size(X_XUI_CLASS, 0x28);

struct X_XUI_PROPERTY {
  xe::be<uint32_t> flags;
  xe::be<uint32_t> id;
  xe::be<uint32_t> offset;
  xe::be<uint32_t> extra;
  xe::be<uint32_t> name_ptr;
  xe::be<uint32_t> type;
  xe::be<uint32_t> default_ptr;
  xe::be<uint32_t> functions[5];
};
static_assert_size(X_XUI_PROPERTY, 0x30);

struct X_XUI_VALUE {
  xe::be<uint32_t> type;
  xe::be<uint32_t> value;
};

enum X_XUI_TYPE : uint32_t {
  kXuiBool = 1,
  kXuiUnsigned = 3,
  kXuiString = 5,
};

struct SceneProperty {
  const char16_t* name;
  uint32_t type;
};

constexpr SceneProperty kSceneProperties[] = {
    {u"OpenType", kXuiUnsigned}, {u"LegendA", kXuiString},
    {u"LegendB", kXuiString},    {u"LegendX", kXuiString},
    {u"LegendY", kXuiString},    {u"ShowGamerInfo", kXuiBool},
};

thread_local uint32_t host_depth = 0;

template <typename T>
T* Guest(uint32_t address) {
  return kernel_memory()->TranslateVirtual<T*>(address);
}

uint32_t GuestAllocate(uint32_t size) {
  const uint32_t address = kernel_memory()->SystemHeapAlloc(size);
  if (address) {
    std::memset(Guest<uint8_t>(address), 0, size);
  }
  return address;
}

object_ref<UserModule> LoadSystemModule(
    const std::string& name,
    const std::function<bool(UserModule*)>& before_binding) {
  if (kernel_state()->GetModule(name)) {
    return kernel_state()->LoadUserModule("GAME:\\" + name);
  }
  auto module = kernel_state()->LoadUserModule("GAME:\\" + name);
  if (!module) {
    XELOGE("system ui: {} is not in the Dashboard folder", name);
    return nullptr;
  }
  if (before_binding && !before_binding(module.get())) {
    return nullptr;
  }
  const X_STATUS status = kernel_state()->FinishLoadingUserModule(module);
  if (XFAILED(status)) {
    XELOGE("system ui: {} would not start, {:08X}", name, status);
    return nullptr;
  }
  kernel_state()->RetainLoaderModule(module);
  XELOGI("system ui: loaded {}, handle {:08X}", name, module->hmodule_ptr());
  return module;
}

bool WriteStubs(uint32_t pool) {
  const uint32_t code[] = {
      0x38600000,
      0x4E800020,
      0,
      0,

      0x3D600000 | (pool >> 16),
      0x616B0000 | (pool & 0xFFFF),
      0x814B0000,
      0x392A0040,
      0x55290532,
      0x912B0000,
      0x7D4B5214,
      0x394A0040,
      0x91440000,
      0x38600000,
      0x4E800020,
      0,
      0,
      0,
      0,
      0,

      0x28030000,
      0x40820008,
      0x4E800020,
      0x7CC73378,
      0x7CA62B78,
      0x7C852378,
      0x7C641B78,
      0x3D600000 | (kKnownGetNavigation >> 16),
      0x616B0000 | (kKnownGetNavigation & 0xFFFF),
      0x7D6903A6,
      0x4E800420,
  };
  auto* target = Guest<xe::be<uint32_t>>(kStubBase);
  for (size_t i = 0; i < std::size(code); ++i) {
    if (target[i] != 0) {
      XELOGE("system ui: createprofile.xex is not the expected version");
      return false;
    }
  }
  for (size_t i = 0; i < std::size(code); ++i) {
    target[i] = code[i];
  }
  return true;
}

}  // namespace

SystemUiHost& SystemUiHost::Get() {
  static SystemUiHost host;
  return host;
}

bool SystemUiHost::OnHostThread() const { return host_depth != 0; }

uint32_t SystemUiHost::Dash(uint16_t ordinal) const {
  auto dash = kernel_state()->GetExecutableModule();
  return dash ? dash->GetProcAddressByOrdinal(ordinal) : 0;
}

uint32_t SystemUiHost::Call(uint32_t address,
                            std::initializer_list<uint64_t> args) {
  std::vector<uint64_t> values(args);
  ++host_depth;
  const uint64_t result = kernel_state()->processor()->Execute(
      XThread::GetCurrentThread()->thread_state(), address, values.data(),
      values.size());
  --host_depth;
  return static_cast<uint32_t>(result);
}

uint32_t SystemUiHost::WriteString(std::u16string_view text) {
  const uint32_t address =
      GuestAllocate(static_cast<uint32_t>((text.size() + 1) * 2));
  auto* target = Guest<xe::be<uint16_t>>(address);
  for (size_t i = 0; i < text.size(); ++i) {
    target[i] = static_cast<uint16_t>(text[i]);
  }
  return address;
}

uint32_t SystemUiHost::ResolveImport(std::string_view library,
                                     uint16_t ordinal) const {
  if (!OnHostThread() || library.substr(0, 3) != "xam") {
    return 0;
  }
  if (ordinal == kXamGetNavigation) {
    return kStubNavigation;
  }
  for (const Link& link : kLinks) {
    if (link.xam == ordinal) {
      return Dash(link.dash);
    }
  }
  return 0;
}

void SystemUiHost::RegisterApp(uint32_t module_id, uint32_t handler) {
  if (module_id == kCreateProfileModuleId) {
    app_handler_ = handler;
  }
}

void SystemUiHost::RequestClose(std::function<void()> after_close) {
  close_requested_ = true;
  if (after_close) {
    after_close_ = std::move(after_close);
  }
}

bool SystemUiHost::RequestCreateProfile(uint32_t user_index, uint32_t type,
                                        std::string email,
                                        std::function<void()> fallback) {
  if (kernel_state()->title_id() != kDashboardID ||
      Dash(kSceneCreate) != kKnownSceneCreate) {
    return false;
  }
  if (!kernel_state()->GetModule("createprofile.xex")) {
    state_ = State::kIdle;
    app_handler_ = 0;
    scene_registered_ = false;
    skin_loaded_ = false;
    scratch_ = 0;
    instance_pool_ = 0;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  if (state_ != State::kIdle) {
    return false;
  }
  user_index_ = user_index < XUserMaxUserCount ? user_index : 0;
  type_ = type;
  email_ = std::move(email);
  fallback_ = std::move(fallback);
  after_close_ = nullptr;
  close_requested_ = false;
  state_ = State::kRequested;
  XELOGI("system ui: create profile asked for, user {}, type {}", user_index_,
         type_);
  return true;
}

bool SystemUiHost::LoadModules() {
  if (!scratch_) {
    scratch_ = GuestAllocate(kScratchSize);
    instance_pool_ = GuestAllocate(kPoolSize);
  }
  if (!scratch_ || !instance_pool_) {
    return false;
  }
  std::memset(Guest<uint8_t>(instance_pool_), 0, kPoolSize);

  ++host_depth;
  auto app = LoadSystemModule("createprofile.xex", [this](UserModule*) {
    return WriteStubs(instance_pool_);
  });
  auto keyboard = app ? LoadSystemModule("vk.xex", nullptr) : nullptr;
  --host_depth;
  if (!app || !keyboard) {
    return false;
  }
  module_handle_ = app->hmodule_ptr();
  if (!app_handler_) {
    XELOGE("system ui: createprofile.xex registered no handler");
    return false;
  }
  return true;
}

bool SystemUiHost::RegisterBaseScene() {
  if (scene_registered_) {
    return true;
  }
  constexpr uint32_t kCount =
      static_cast<uint32_t>(std::size(kSceneProperties));
  const uint32_t properties = GuestAllocate(kCount * sizeof(X_XUI_PROPERTY));
  const uint32_t defaults = GuestAllocate(kCount * sizeof(X_XUI_VALUE));
  const uint32_t empty = WriteString(u"");
  for (uint32_t i = 0; i < kCount; ++i) {
    auto* value = Guest<X_XUI_VALUE>(defaults) + i;
    value->type = kSceneProperties[i].type;
    value->value = kSceneProperties[i].type == kXuiString ? empty : 0;

    auto* property = Guest<X_XUI_PROPERTY>(properties) + i;
    property->id = i;
    property->offset = 0x0C + i * 4;
    property->name_ptr = WriteString(kSceneProperties[i].name);
    property->type = kSceneProperties[i].type;
    property->default_ptr =
        defaults + i * static_cast<uint32_t>(sizeof(X_XUI_VALUE));
  }

  const uint32_t definition = GuestAllocate(sizeof(X_XUI_CLASS));
  auto* scene = Guest<X_XUI_CLASS>(definition);
  scene->size = sizeof(X_XUI_CLASS);
  scene->name_ptr = WriteString(u"HUDScene");
  scene->base_name_ptr = WriteString(u"XuiScene");
  scene->object_proc = kStubPassive;
  scene->create_instance = kStubCreate;
  scene->destroy_instance = kStubPassive;
  scene->properties_ptr = properties;
  scene->property_count = kCount;

  const uint32_t result =
      Call(Dash(kRegisterClass), {definition, scratch_ + 0x800});
  XELOGI("system ui: HUDScene registered, {:08X}", result);
  scene_registered_ = !XFAILED(result);
  return scene_registered_;
}

void SystemUiHost::LoadSkin() {
  if (skin_loaded_) {
    return;
  }
  const auto path = xe::filesystem::GetDashboardFolder() / "UI" / "skin.xur";
  std::ifstream file(path, std::ios::binary);
  const std::vector<char> data((std::istreambuf_iterator<char>(file)),
                               std::istreambuf_iterator<char>());
  if (data.empty()) {
    XELOGE("system ui: no skin at {}", xe::path_to_utf8(path));
    return;
  }
  const uint32_t size = static_cast<uint32_t>(data.size());
  const uint32_t copy = GuestAllocate(size);
  if (!copy) {
    return;
  }
  std::memcpy(Guest<uint8_t>(copy), data.data(), data.size());
  const uint32_t locator =
      WriteString(fmt::format(u"memory://{:X},{:X}", copy, size));
  const uint32_t result =
      Call(Dash(kLoadVisual), {locator, WriteString(u"hud")});
  XELOGI("system ui: guide skin loaded, {:08X}", result);
  skin_loaded_ = !XFAILED(result);
}

uint32_t SystemUiHost::FindRoot() {
  previous_focus_ = 0;
  for (const uint32_t user : {user_index_, 0u, 1u, 2u, 3u, 0xFFu}) {
    previous_focus_ = Call(Dash(kGetUserFocus), {user});
    if (previous_focus_) {
      previous_focus_user_ = user;
      break;
    }
  }
  uint32_t root = previous_focus_;
  const uint32_t parent_ptr = scratch_ + 0x810;
  for (int depth = 0; root && depth < 64; ++depth) {
    *Guest<xe::be<uint32_t>>(parent_ptr) = 0;
    if (XFAILED(Call(Dash(kGetParent), {root, parent_ptr}))) {
      break;
    }
    const uint32_t parent = *Guest<xe::be<uint32_t>>(parent_ptr);
    if (!parent) {
      break;
    }
    root = parent;
  }
  return root;
}

bool SystemUiHost::Start() {
  for (const Link& link : kLinks) {
    if (!Dash(link.dash)) {
      XELOGE("system ui: the dashboard does not share function {}", link.dash);
      return false;
    }
  }
  if (!LoadModules()) {
    return false;
  }
  const uint32_t root = FindRoot();
  if (!root) {
    XELOGE("system ui: nothing on the dashboard has focus");
    return false;
  }
  if (!RegisterBaseScene()) {
    return false;
  }
  LoadSkin();

  const uint32_t data_ptr = scratch_ + 0x100;
  const uint32_t load_ptr = scratch_ + 0x200;
  auto* data = Guest<X_CREATE_PROFILE_DATA>(data_ptr);
  std::memset(data, 0, sizeof(*data));
  data->user_index = user_index_;
  data->type = type_;
  std::memcpy(data->email, email_.data(),
              std::min(email_.size(), sizeof(data->email) - 1));
  auto* load = Guest<X_SYSTEM_APP_LOAD>(load_ptr);
  load->flags = 0;
  load->data_ptr = data_ptr;
  load->module_handle = module_handle_;
  load->user_index = user_index_;

  uint32_t result = Call(app_handler_, {kMessageLoad, load_ptr, 0});
  XELOGI("system ui: load message, {:08X}", result);
  if (XFAILED(result)) {
    return false;
  }

  const uint32_t canvas_ptr = scratch_ + 0x820;
  *Guest<xe::be<uint32_t>>(canvas_ptr) = 0;
  result = Call(app_handler_, {kMessageAttach, kSurface, canvas_ptr});
  canvas_ = *Guest<xe::be<uint32_t>>(canvas_ptr);
  XELOGI("system ui: attach message, {:08X}, canvas {:08X}, root {:08X}",
         result, canvas_, root);
  if (XFAILED(result) || !canvas_) {
    Call(app_handler_, {kMessageUnload, 0, 0});
    return false;
  }

  auto* scale = Guest<xe::be<float>>(scratch_ + 0x830);
  scale[0] = 1280.0f / 852.0f;
  scale[1] = 720.0f / 480.0f;
  scale[2] = 1.0f;
  Call(Dash(kSetScale), {canvas_, scratch_ + 0x830});
  if (skin_loaded_) {
    Call(Dash(kSetVisualPrefix), {canvas_, WriteString(u"hud")});
  }
  result = Call(Dash(kAddChild), {root, canvas_});
  XELOGI("system ui: on screen, {:08X}", result);
  return !XFAILED(result);
}

void SystemUiHost::Stop() {
  if (canvas_) {
    Call(Dash(kUnlink), {canvas_});
    canvas_ = 0;
  }
  Call(app_handler_, {kMessageUnload, 0, 0});
  if (previous_focus_) {
    Call(Dash(kSetUserFocus), {previous_focus_, previous_focus_user_});
  }
  XELOGI("system ui: closed");
}

void SystemUiHost::Pump() {
  if (state_ == State::kIdle || OnHostThread() || !XThread::IsInThread()) {
    return;
  }
  auto* xam_state = kernel_state()->xam_state();
  if (state_ == State::kRequested) {
    if (xam_state->IsUIActive()) {
      return;
    }
    xam_state->is_xam_dialog_present_.store(true);
    kernel_state()->BroadcastNotification(kXNotificationSystemUI, true);
    if (Start()) {
      state_ = State::kRunning;
      return;
    }
    xam_state->is_xam_dialog_present_.store(false);
    kernel_state()->BroadcastNotification(kXNotificationSystemUI, false);
    state_ = State::kIdle;
    if (auto fallback = std::exchange(fallback_, nullptr)) {
      XELOGI("system ui: falling back to the built-in screen");
      fallback();
    }
    return;
  }

  if (!close_requested_) {
    Call(app_handler_, {kMessageFrame, 0, 0});
  }
  if (close_requested_) {
    Stop();
    xam_state->is_xam_dialog_present_.store(false);
    kernel_state()->BroadcastNotification(kXNotificationSystemUI, false);
    state_ = State::kIdle;
    if (auto after_close = std::exchange(after_close_, nullptr)) {
      after_close();
    }
  }
}

static void JoinLive(uint32_t user_index) {
  auto* xam_state = kernel_state()->xam_state();
  const auto* profile = xam_state->GetUserProfile(user_index);
  if (!profile) {
    return;
  }
  const uint64_t xuid = profile->xuid();
  auto* profile_manager = xam_state->profile_manager();
  const auto* account = profile_manager->GetAccount(xuid);
  if (!account || account->IsLiveEnabled()) {
    return;
  }
  profile_manager->ConvertToXboxLiveEnabledProfile(xuid);
}

static void EditProfile(uint32_t user_index) {
  const auto* profile = kernel_state()->xam_state()->GetUserProfile(user_index);
  if (!profile) {
    return;
  }
  const uint64_t xuid = profile->xuid();
  auto* emulator = kernel_state()->emulator();
  emulator->display_window()->app_context().CallInUIThread([emulator, xuid]() {
    new ui::GamercardUI(emulator->display_window(), emulator->imgui_drawer(),
                        emulator->kernel_state(), xuid);
  });
}

dword_result_t XamRegisterSysApp_entry(dword_t owner, dword_t app_id,
                                       dword_t handler, dword_t module_id) {
  SystemUiHost::Get().RegisterApp(module_id, handler);
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamRegisterSysApp, kUI, kSketchy);

dword_result_t XamUnregisterSysApp_entry(dword_t owner, dword_t app_id,
                                         dword_t module_id) {
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUnregisterSysApp, kUI, kStub);

dword_result_t XamEnableSystemAppInput_entry(dword_t user_index,
                                             dword_t enable) {
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamEnableSystemAppInput, kUI, kStub);

dword_result_t XamAppUnloadSelf_entry() {
  if (SystemUiHost::Get().OnHostThread()) {
    SystemUiHost::Get().RequestClose();
  }
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamAppUnloadSelf, kUI, kSketchy);

dword_result_t XamAppRequestLoad_entry(dword_t app_id) { return 1; }
DECLARE_XAM_EXPORT1(XamAppRequestLoad, kUI, kStub);

dword_result_t XamAppRequestLoadEx_entry(dword_t app_id, dword_t flags) {
  return 1;
}
DECLARE_XAM_EXPORT1(XamAppRequestLoadEx, kUI, kStub);

dword_result_t XamAppUnrequestLoad_entry(dword_t app_id) {
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamAppUnrequestLoad, kUI, kStub);

dword_result_t XamAppLoad_entry(lpstring_t name, dword_t app_id,
                                lpvoid_t data_ptr, dword_t data_size,
                                dword_t flags, lpdword_t handle_ptr) {
  XELOGI("XamAppLoad('{}')", name.value());
  auto& host = SystemUiHost::Get();
  if (host.OnHostThread() && name.value() == "gamerprofile.xex") {
    const uint32_t user_index = host.user_index();
    host.RequestClose([user_index]() { EditProfile(user_index); });
    return X_ERROR_SUCCESS;
  }
  return X_HRESULT_FROM_WIN32(X_ERROR_FILE_NOT_FOUND);
}
DECLARE_XAM_EXPORT1(XamAppLoad, kUI, kSketchy);

dword_result_t XamLocateTitle_entry(dword_t title_id, lpvoid_t location_ptr) {
  XELOGI("XamLocateTitle({:08X})", uint32_t(title_id));
  auto& host = SystemUiHost::Get();
  if (host.OnHostThread()) {
    const uint32_t user_index = host.user_index();
    host.RequestClose([user_index]() { JoinLive(user_index); });
  }
  return X_ERROR_FILE_NOT_FOUND;
}
DECLARE_XAM_EXPORT1(XamLocateTitle, kUI, kSketchy);

dword_result_t XamPackageManagerGetFileSize_entry(lpstring_t name,
                                                  lpdword_t size_ptr) {
  if (size_ptr) {
    *size_ptr = 0;
  }
  return X_ERROR_FILE_NOT_FOUND;
}
DECLARE_XAM_EXPORT1(XamPackageManagerGetFileSize, kUI, kStub);

dword_result_t XamShowAvatarMiniCreatorUI_entry(dword_t user_index,
                                                dword_t flags) {
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamShowAvatarMiniCreatorUI, kUI, kStub);

dword_result_t XamShowMessageBox_entry(dword_t owner, lpu16string_t title,
                                       lpu16string_t text, dword_t button_count,
                                       lpdword_t buttons_ptr,
                                       dword_t default_button,
                                       dword_t callback_ptr, dword_t flags) {
  XELOGI("XamShowMessageBox('{}', '{}')", xe::to_utf8(title.value()),
         xe::to_utf8(text.value()));
  return X_E_FAIL;
}
DECLARE_XAM_EXPORT1(XamShowMessageBox, kUI, kStub);

dword_result_t XamBuildDynamicResourceLocator_entry(
    dword_t title_id, dword_t module, lpu16string_t container,
    lpu16string_t resource, lpvoid_t buffer_ptr, dword_t buffer_count) {
  const std::u16string path =
      fmt::format(u"section://{:X},{}#{}", static_cast<uint32_t>(module),
                  container.value(), resource.value());
  xe::string_util::copy_and_swap_truncating(buffer_ptr.as<char16_t*>(), path,
                                            buffer_count);
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamBuildDynamicResourceLocator, kUI, kSketchy);

static X_RESULT GetSystemKeystroke(uint32_t user_index,
                                   pointer_t<X_INPUT_KEYSTROKE> keystroke) {
  if (!keystroke) {
    return X_ERROR_BAD_ARGUMENTS;
  }
  keystroke.Zero();
  auto* input_system = kernel_state()->emulator()->input_system();
  auto lock = input_system->lock();
  return input_system->GetKeystroke(
      user_index < XUserMaxUserCount ? user_index : 0,
      X_INPUT_FLAG::X_INPUT_FLAG_GAMEPAD, keystroke);
}

dword_result_t XamInputGetKeystrokeHud_entry(
    dword_t user_index, pointer_t<X_INPUT_KEYSTROKE> keystroke) {
  return GetSystemKeystroke(user_index, keystroke);
}
DECLARE_XAM_EXPORT1(XamInputGetKeystrokeHud, kInput, kImplemented);

dword_result_t XamInputGetKeystrokeHudEx_entry(
    lpdword_t user_index_ptr, dword_t flags,
    pointer_t<X_INPUT_KEYSTROKE> keystroke) {
  return GetSystemKeystroke(
      user_index_ptr ? static_cast<uint32_t>(*user_index_ptr) : 0, keystroke);
}
DECLARE_XAM_EXPORT1(XamInputGetKeystrokeHudEx, kInput, kSketchy);

dword_result_t XamInputGetKeyLocks_entry() { return 0xFFFF; }
DECLARE_XAM_EXPORT1(XamInputGetKeyLocks, kInput, kStub);

dword_result_t XamInputSetKeyLocks_entry(dword_t value, dword_t mask) {
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamInputSetKeyLocks, kInput, kStub);

dword_result_t XamInputToggleKeyLocks_entry(dword_t mask) {
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamInputToggleKeyLocks, kInput, kStub);

dword_result_t XamInputResetLayoutKeyboard_entry() { return X_ERROR_SUCCESS; }
DECLARE_XAM_EXPORT1(XamInputResetLayoutKeyboard, kInput, kStub);

dword_result_t XamInputSetKeyboardTranslationHud_entry(dword_t enable) {
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamInputSetKeyboardTranslationHud, kInput, kStub);

dword_result_t XuiRenderGetBackBufferSize_entry(dword_t surface,
                                                lpdword_t width_ptr,
                                                lpdword_t height_ptr) {
  if (width_ptr) {
    *width_ptr = 852;
  }
  if (height_ptr) {
    *height_ptr = 480;
  }
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XuiRenderGetBackBufferSize, kUI, kSketchy);

dword_result_t XGetOverlappedResult_entry(
    pointer_t<XAM_OVERLAPPED> overlapped_ptr, lpdword_t length_ptr,
    dword_t wait) {
  if (!overlapped_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }
  while (wait && overlapped_ptr->result == X_ERROR_IO_PENDING) {
    xe::threading::Sleep(std::chrono::milliseconds(1));
  }
  if (overlapped_ptr->result == X_ERROR_IO_PENDING) {
    return X_ERROR_IO_INCOMPLETE;
  }
  if (length_ptr) {
    *length_ptr = overlapped_ptr->length;
  }
  return static_cast<uint32_t>(overlapped_ptr->result);
}
DECLARE_XAM_EXPORT1(XGetOverlappedResult, kNone, kImplemented);

dword_result_t XMemCpy_entry(lpvoid_t target, lpvoid_t source, dword_t size) {
  std::memmove(target, source, size);
  return target.guest_address();
}
DECLARE_XAM_EXPORT1(XMemCpy, kMemory, kImplemented);

dword_result_t XMemSet_entry(lpvoid_t target, dword_t value, dword_t size) {
  std::memset(target, static_cast<int>(value & 0xFF), size);
  return target.guest_address();
}
DECLARE_XAM_EXPORT1(XMemSet, kMemory, kImplemented);

dword_result_t lstrcpynW_entry(lpvoid_t target, lpvoid_t source,
                               dword_t count) {
  if (!target || !source || !count) {
    return 0;
  }
  auto* to = target.as<xe::be<uint16_t>*>();
  const auto* from = source.as<const xe::be<uint16_t>*>();
  uint32_t i = 0;
  for (; i + 1 < count && from[i]; ++i) {
    to[i] = from[i];
  }
  to[i] = 0;
  return target.guest_address();
}
DECLARE_XAM_EXPORT1(lstrcpynW, kNone, kImplemented);

dword_result_t XamAllocSize_entry(lpvoid_t buffer) {
  uint32_t size = 0;
  if (auto* heap = kernel_memory()->LookupHeap(buffer.guest_address())) {
    heap->QuerySize(buffer.guest_address(), &size);
  }
  return size;
}
DECLARE_XAM_EXPORT1(XamAllocSize, kMemory, kSketchy);

dword_result_t XNetLogonGetExtendedStatus_entry(lpdword_t status_ptr,
                                                lpdword_t extended_ptr) {
  if (status_ptr) {
    *status_ptr = 0;
  }
  if (extended_ptr) {
    *extended_ptr = 0;
  }
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XNetLogonGetExtendedStatus, kNone, kStub);

dword_result_t XamGetLiveHiveValueDuringLogonAttemptExA_entry() {
  return X_E_FAIL;
}
DECLARE_XAM_EXPORT1(XamGetLiveHiveValueDuringLogonAttemptExA, kNone, kStub);

dword_result_t XdfCancelRequest_entry() { return X_ERROR_SUCCESS; }
DECLARE_XAM_EXPORT1(XdfCancelRequest, kNone, kStub);

}  // namespace xam
}  // namespace kernel
}  // namespace xe

DECLARE_XAM_EMPTY_REGISTER_EXPORTS(SystemUi);
