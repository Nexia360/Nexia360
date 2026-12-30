/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_UTIL_SQLITE_RECOVERY_H_
#define XENIA_KERNEL_UTIL_SQLITE_RECOVERY_H_

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "third_party/fmt/include/fmt/format.h"
#include "third_party/sqlite/sqlite3.h"

#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/platform.h"

namespace xe {
namespace kernel {
namespace sqlite_recovery {

inline void LogError(const char* name, sqlite3* db, const char* action) {
  XELOGE("{}: {} (code {}, system error {}) during: {}", name,
         db ? sqlite3_errmsg(db) : "out of memory",
         db ? sqlite3_extended_errcode(db) : SQLITE_NOMEM,
         db ? sqlite3_system_errno(db) : 0, action);
}

inline bool Exec(const char* name, sqlite3* db, const char* sql) {
  if (sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK) {
    return true;
  }
  LogError(name, db, sql);
  return false;
}

inline bool Commit(const char* name, sqlite3* db) {
  if (Exec(name, db, "COMMIT;")) {
    return true;
  }
  if (!sqlite3_get_autocommit(db)) {
    Exec(name, db, "ROLLBACK;");
  }
  return false;
}

inline void Finalize(const char* name, sqlite3* db, sqlite3_stmt* stmt) {
  if (!stmt) {
    return;
  }
  if (sqlite3_reset(stmt) != SQLITE_OK) {
    LogError(name, db, sqlite3_sql(stmt));
  }
  sqlite3_finalize(stmt);
}

inline std::filesystem::path Companion(const std::filesystem::path& path,
                                       const char* suffix) {
  std::filesystem::path result = path;
  result += suffix;
  return result;
}

inline void Backup(const char* name, const std::filesystem::path& path) {
  std::error_code ec;
  const std::filesystem::path wal = Companion(path, "-wal");
  auto newest = std::filesystem::last_write_time(path, ec);
  if (ec) {
    XELOGE("{}: nothing to back up at {}: {}", name, xe::path_to_utf8(path),
           ec.message());
    return;
  }
  const auto wal_time = std::filesystem::last_write_time(wal, ec);
  if (!ec) {
    newest = std::max(newest, wal_time);
  }
  const auto stamp = std::chrono::duration_cast<std::chrono::milliseconds>(
                         newest.time_since_epoch())
                         .count();
  const std::filesystem::path folder =
      path.parent_path() / "db_backup" /
      fmt::format("{}-{}", xe::path_to_utf8(path.filename()), stamp);
  std::filesystem::create_directories(folder, ec);
  if (ec) {
    XELOGE("{}: could not create {}: {}", name, xe::path_to_utf8(folder),
           ec.message());
    return;
  }
  for (const std::filesystem::path& file : {path, wal}) {
    if (!std::filesystem::exists(file, ec)) {
      continue;
    }
    std::filesystem::copy_file(
        file, folder / file.filename(),
        std::filesystem::copy_options::overwrite_existing, ec);
    if (ec) {
      XELOGE("{}: could not back up {}: {}", name, xe::path_to_utf8(file),
             ec.message());
    } else {
      XELOGI("{}: backed up {} to {}", name, xe::path_to_utf8(file),
             xe::path_to_utf8(folder));
    }
  }
  constexpr size_t kBackupsKept = 5;
  const std::string prefix = xe::path_to_utf8(path.filename()) + "-";
  std::vector<std::pair<long long, std::filesystem::path>> backups;
  for (std::filesystem::directory_iterator it(folder.parent_path(), ec), end;
       !ec && it != end; it.increment(ec)) {
    const std::string entry_name = xe::path_to_utf8(it->path().filename());
    if (entry_name.size() <= prefix.size() ||
        entry_name.compare(0, prefix.size(), prefix) != 0) {
      continue;
    }
    const std::string digits = entry_name.substr(prefix.size());
    if (digits.find_first_not_of("-0123456789") != std::string::npos) {
      continue;
    }
    backups.emplace_back(std::strtoll(digits.c_str(), nullptr, 10), it->path());
  }
  if (backups.size() > kBackupsKept) {
    std::sort(backups.begin(), backups.end());
    for (size_t i = 0; i + kBackupsKept < backups.size(); ++i) {
      std::filesystem::remove_all(backups[i].second, ec);
    }
  }
}

inline void CloseUntouched(sqlite3* db) {
  if (!db) {
    return;
  }
  sqlite3_db_config(db, SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, 1, nullptr);
  sqlite3_close(db);
}

inline int TryOpen(const char* name, const std::filesystem::path& path,
                   sqlite3** db_out) {
  sqlite3* db = nullptr;
  *db_out = nullptr;
  int result = sqlite3_open(xe::path_to_utf8(path).c_str(), &db);
  if (result != SQLITE_OK) {
    LogError(name, db, "open");
    CloseUntouched(db);
    return result;
  }
  sqlite3_extended_result_codes(db, 1);
  result = sqlite3_exec(db, "SELECT COUNT(*) FROM sqlite_master;", nullptr,
                        nullptr, nullptr);
  if (result != SQLITE_OK) {
    LogError(name, db, "recovery");
    CloseUntouched(db);
    return result;
  }
  Exec(name, db, "PRAGMA journal_mode=WAL;");
  result = sqlite3_wal_checkpoint_v2(db, nullptr, SQLITE_CHECKPOINT_TRUNCATE,
                                     nullptr, nullptr);
  const int primary = result & 0xFF;
  if (primary == SQLITE_BUSY || primary == SQLITE_LOCKED) {
    XELOGI("{}: in use elsewhere, the journal stays for now", name);
    result = SQLITE_OK;
  } else if (result != SQLITE_OK) {
    LogError(name, db, "merging the journal");
  }
  *db_out = db;
  return result;
}

inline bool SetIndexAside(const char* name, const std::filesystem::path& path) {
#if XE_PLATFORM_WIN32
  const std::filesystem::path index = Companion(path, "-shm");
  std::error_code ec;
  if (!std::filesystem::exists(index, ec)) {
    return false;
  }
  std::filesystem::rename(index, Companion(path, "-shm.old"), ec);
  if (ec) {
    XELOGE("{}: could not set {} aside: {}", name, xe::path_to_utf8(index),
           ec.message());
    return false;
  }
  return true;
#else
  return false;
#endif
}

inline sqlite3* Open(const char* name, const std::filesystem::path& path) {
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);

  sqlite3* db = nullptr;
  int result = TryOpen(name, path, &db);
  if ((result & 0xFF) == SQLITE_IOERR) {
    CloseUntouched(db);
    db = nullptr;
    SetIndexAside(name, path);
    result = TryOpen(name, path, &db);
    if (result == SQLITE_OK) {
      XELOGI("{}: recovered {}", name, xe::path_to_utf8(path));
    }
  }
  const int primary = result & 0xFF;
  if (result != SQLITE_OK && primary != SQLITE_BUSY &&
      primary != SQLITE_LOCKED) {
    Backup(name, path);
  }
  return db;
}

}  // namespace sqlite_recovery
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_UTIL_SQLITE_RECOVERY_H_
