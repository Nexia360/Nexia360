/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xna/xna_dependencies.h"

#include <fstream>
#include <string>
#include <system_error>
#include <vector>

#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/platform.h"
#include "xenia/emulator.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/title_update_manager.h"
#include "xenia/kernel/xna/xna_host_payload.h"

#if XE_PLATFORM_WIN32
#include "xenia/base/platform_win.h"
#else
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#endif  // XE_PLATFORM_WIN32

namespace xe {
namespace kernel {
namespace xna {

namespace {

constexpr const char* kFontFolder = "fonts/";

// The XNA Indie Player. Every XBLIG runs under its title id, and its title
// update (tu32000100, installed from the dashboard) carries the runtime.
constexpr uint32_t kIndiePlayerTitleId = 0x584E07D2;

#if XE_PLATFORM_WIN32
// Runs a command and waits, with no console window. The updater already
// extracts its downloads with tar and falls back to PowerShell; the same pair
// is used here rather than linking a zip decoder for three files.
bool RunHidden(const std::wstring& command_line) {
  std::vector<wchar_t> mutable_command(command_line.begin(),
                                       command_line.end());
  mutable_command.push_back(L'\0');

  STARTUPINFOW startup = {};
  startup.cb = sizeof(startup);
  startup.dwFlags = STARTF_USESHOWWINDOW;
  startup.wShowWindow = SW_HIDE;
  PROCESS_INFORMATION process = {};
  if (!CreateProcessW(nullptr, mutable_command.data(), nullptr, nullptr, FALSE,
                      CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process)) {
    return false;
  }
  WaitForSingleObject(process.hProcess, INFINITE);
  DWORD exit_code = 1;
  GetExitCodeProcess(process.hProcess, &exit_code);
  CloseHandle(process.hProcess);
  CloseHandle(process.hThread);
  return exit_code == 0;
}
#else
// Runs a command and waits. Output discarded, no shell.
bool RunArgv(const std::vector<std::string>& argv) {
  std::vector<char*> raw;
  raw.reserve(argv.size() + 1);
  for (const auto& argument : argv) {
    raw.push_back(const_cast<char*>(argument.c_str()));
  }
  raw.push_back(nullptr);

  const pid_t pid = fork();
  if (pid < 0) {
    return false;
  }
  if (pid == 0) {
    int null_fd = open("/dev/null", O_RDWR);
    if (null_fd >= 0) {
      dup2(null_fd, STDIN_FILENO);
      dup2(null_fd, STDOUT_FILENO);
      dup2(null_fd, STDERR_FILENO);
      if (null_fd > STDERR_FILENO) {
        close(null_fd);
      }
    }
    execvp(raw[0], raw.data());
    _exit(127);
  }
  int status = 0;
  while (waitpid(pid, &status, 0) < 0) {
    if (errno != EINTR) {
      return false;
    }
  }
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}
#endif  // XE_PLATFORM_WIN32

bool PayloadBytes(const XnaHostPayloadFile& file, const uint8_t** out_data,
                  size_t* out_size) {
  if (file.data) {
    *out_data = file.data;
    *out_size = file.size;
    return true;
  }
#if XE_PLATFORM_WIN32
  if (file.resource_id) {
    HRSRC resource = FindResourceW(nullptr, MAKEINTRESOURCEW(file.resource_id),
                                   MAKEINTRESOURCEW(10));
    if (resource) {
      HGLOBAL loaded = LoadResource(nullptr, resource);
      const void* bytes = loaded ? LockResource(loaded) : nullptr;
      const DWORD size = SizeofResource(nullptr, resource);
      if (bytes && size == file.size) {
        *out_data = static_cast<const uint8_t*>(bytes);
        *out_size = size;
        return true;
      }
    }
  }
#endif  // XE_PLATFORM_WIN32
  return false;
}

}  // namespace

std::filesystem::path FindIndiePlayerRuntime() {
  KernelState* state = KernelState::shared();
  if (!state || !state->emulator()) {
    return {};
  }
  Emulator* emulator = state->emulator();
  std::error_code ec;
  auto runtime_in = [&ec](const std::filesystem::path& update) {
    const auto runtime = update / "Runtime" / "v4.0";
    return std::filesystem::is_directory(runtime, ec) ? runtime
                                                      : std::filesystem::path();
  };
  // The update the user picked first, as the launcher's own patch is.
  if (auto* updates = emulator->title_update_manager()) {
    const auto active = updates->GetActiveLibraryPath(kIndiePlayerTitleId);
    if (!active.empty()) {
      const auto runtime = runtime_in(active);
      if (!runtime.empty()) {
        return runtime;
      }
    }
  }
  const auto library = emulator->storage_root() / "Library" / "584E07D2";
  for (const auto& entry : std::filesystem::directory_iterator(library, ec)) {
    const auto runtime = runtime_in(entry.path() / "UPDATE");
    if (!runtime.empty()) {
      return runtime;
    }
  }
  return {};
}

bool ExtractZipArchive(const std::filesystem::path& archive,
                       const std::filesystem::path& destination) {
#if XE_PLATFORM_WIN32
  // bsdtar ships with Windows 10 1803 and later and reads zip files.
  // Quoted: a user's folder can contain spaces, and tar would see two
  // arguments instead of one.
  std::wstring tar = L"tar -xf \"" + archive.wstring() + L"\" -C \"" +
                     destination.wstring() + L"\"";
  if (RunHidden(tar)) {
    return true;
  }
  XELOGW("ExtractZipArchive: tar could not read {}, trying PowerShell",
         xe::path_to_utf8(archive));
  std::wstring powershell =
      L"powershell -NoProfile -NonInteractive -Command "
      L"\"Expand-Archive -LiteralPath '" +
      archive.wstring() + L"' -DestinationPath '" + destination.wstring() +
      L"' -Force\"";
  return RunHidden(powershell);
#else
  // GNU tar cannot read zip, and there is no PowerShell here.
  const std::string from = xe::path_to_utf8(archive);
  const std::string to = xe::path_to_utf8(destination);
  if (RunArgv({"unzip", "-o", "-q", from, "-d", to})) {
    return true;
  }
  if (RunArgv({"bsdtar", "-xf", from, "-C", to})) {
    return true;
  }
  if (RunArgv({"python3", "-m", "zipfile", "-e", from, to})) {
    return true;
  }
  XELOGE(
      "ExtractZipArchive: nothing on this system could read {} - install "
      "unzip, bsdtar or python3",
      from);
  return false;
#endif  // XE_PLATFORM_WIN32
}

bool WriteStandInFont(const std::string& name,
                      const std::filesystem::path& target) {
  const std::string wanted = kFontFolder + name;
  for (size_t i = 0; i < kXnaHostPayloadCount; ++i) {
    const auto& file = kXnaHostPayload[i];
    const uint8_t* data = nullptr;
    size_t size = 0;
    if (wanted != file.name || !PayloadBytes(file, &data, &size)) {
      continue;
    }
    std::error_code ec;
    auto staging = target;
    staging += ".new";
    {
      std::ofstream out(staging, std::ios::binary | std::ios::trunc);
      out.write(reinterpret_cast<const char*>(data),
                static_cast<std::streamsize>(size));
      out.close();
      if (!out) {
        std::filesystem::remove(staging, ec);
        return false;
      }
    }
    std::filesystem::rename(staging, target, ec);
    if (ec) {
      std::filesystem::remove(staging, ec);
      return false;
    }
    return true;
  }
  return false;
}

}  // namespace xna
}  // namespace kernel
}  // namespace xe
