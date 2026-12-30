/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/util/friends_db.h"

#include <chrono>

#include "third_party/sqlite/sqlite3.h"

#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/kernel/util/sqlite_recovery.h"

namespace xe {
namespace kernel {

namespace {

int64_t NowUtc() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

// Scoped prepared statement - sqlite leaks the statement if it is not
// finalized, and every early return below would otherwise need to remember.
class Stmt {
 public:
  Stmt(sqlite3* db, const char* sql) : db_(db) {
    if (sqlite3_prepare_v2(db, sql, -1, &stmt_, nullptr) != SQLITE_OK) {
      sqlite_recovery::LogError("FriendsDB", db, sql);
      stmt_ = nullptr;
    }
  }
  ~Stmt() { sqlite_recovery::Finalize("FriendsDB", db_, stmt_); }

  Stmt(const Stmt&) = delete;
  Stmt& operator=(const Stmt&) = delete;

  sqlite3_stmt* get() const { return stmt_; }
  operator bool() const { return stmt_ != nullptr; }

 private:
  sqlite3* db_ = nullptr;
  sqlite3_stmt* stmt_ = nullptr;
};

std::vector<uint8_t> ColumnBlob(sqlite3_stmt* stmt, int column) {
  const void* data = sqlite3_column_blob(stmt, column);
  const int size = sqlite3_column_bytes(stmt, column);
  if (!data || size <= 0) {
    return {};
  }
  const uint8_t* bytes = static_cast<const uint8_t*>(data);
  return std::vector<uint8_t>(bytes, bytes + size);
}

std::string ColumnText(sqlite3_stmt* stmt, int column) {
  const unsigned char* text = sqlite3_column_text(stmt, column);
  return text ? std::string(reinterpret_cast<const char*>(text))
              : std::string();
}

}  // namespace

FriendsDB::~FriendsDB() {
  std::lock_guard lock(mutex_);
  if (db_) {
    sqlite3_close(db_);
    db_ = nullptr;
  }
}

bool FriendsDB::Exec(const char* sql) {
  return sqlite_recovery::Exec("FriendsDB", db_, sql);
}

bool FriendsDB::Open(const std::filesystem::path& path) {
  std::lock_guard lock(mutex_);

  if (db_) {
    return true;
  }

  db_ = sqlite_recovery::Open("FriendsDB", path);
  if (!db_) {
    return false;
  }

  Exec("PRAGMA synchronous=NORMAL;");

  if (!Exec("CREATE TABLE IF NOT EXISTS friends ("
            "  owner_xuid     INTEGER NOT NULL,"
            "  friend_xuid    INTEGER NOT NULL,"
            "  gamertag       TEXT,"
            "  gamerpic_key   TEXT,"
            "  gamerpic       BLOB,"
            "  gamerpic_small BLOB,"
            "  updated_utc    INTEGER,"
            "  added_utc      INTEGER NOT NULL,"
            "  PRIMARY KEY (owner_xuid, friend_xuid)"
            ");")) {
    sqlite_recovery::CloseUntouched(db_);
    db_ = nullptr;
    return false;
  }

  Exec("CREATE INDEX IF NOT EXISTS idx_friends_owner ON friends(owner_xuid);");

  // Records that a profile's config list has already been taken in. Without
  // it the config would be re-imported on every launch, and a friend removed
  // here would come straight back - the config is no longer written, so it
  // stays stale by design.
  Exec(
      "CREATE TABLE IF NOT EXISTS config_import ("
      "  owner_xuid   INTEGER PRIMARY KEY,"
      "  imported_utc INTEGER NOT NULL"
      ");");

  // Every player the hub has ever named for us. Not keyed by owner: a XUID's
  // name and face are the same whoever is signed in, and this exists so the
  // lists still have something to show when the hub cannot be reached.
  Exec(
      "CREATE TABLE IF NOT EXISTS SeenPlayers ("
      "  xuid           INTEGER PRIMARY KEY,"
      "  gamertag       TEXT,"
      "  gamerpic_key   TEXT,"
      "  gamerpic       BLOB,"
      "  gamerpic_small BLOB,"
      "  last_seen_utc  INTEGER NOT NULL"
      ");");

  for (const char* column :
       {"rep REAL", "gamerscore INTEGER", "zone TEXT", "card_utc INTEGER"}) {
    const std::string sql =
        std::string("ALTER TABLE SeenPlayers ADD COLUMN ") + column + ";";
    sqlite3_exec(db_, sql.c_str(), nullptr, nullptr, nullptr);
  }

  Exec(
      "CREATE INDEX IF NOT EXISTS idx_seen_players_last_seen"
      " ON SeenPlayers(last_seen_utc DESC);");

  XELOGI("FriendsDB: opened {}", xe::path_to_utf8(path));
  return true;
}

bool FriendsDB::RecordSeenPlayer(uint64_t xuid, const std::string& gamertag) {
  std::lock_guard lock(mutex_);
  if (!db_ || !xuid) {
    return false;
  }

  // The picture is deliberately untouched - it cost a download, and a list
  // that only carries names must not wipe it. A blank gamertag does not
  // overwrite a good one either, for the same reason.
  Stmt stmt(db_,
            "INSERT INTO SeenPlayers (xuid, gamertag, last_seen_utc)"
            " VALUES (?, ?, ?)"
            " ON CONFLICT(xuid) DO UPDATE SET"
            "   gamertag = CASE WHEN excluded.gamertag IS NULL"
            "                     OR excluded.gamertag = ''"
            "                   THEN SeenPlayers.gamertag"
            "                   ELSE excluded.gamertag END,"
            "   last_seen_utc = excluded.last_seen_utc;");
  if (!stmt) {
    return false;
  }

  sqlite3_bind_int64(stmt.get(), 1, static_cast<sqlite3_int64>(xuid));
  sqlite3_bind_text(stmt.get(), 2, gamertag.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_int64(stmt.get(), 3, NowUtc());

  return sqlite3_step(stmt.get()) == SQLITE_DONE;
}

bool FriendsDB::SetSeenPlayerGamerpic(uint64_t xuid,
                                      const std::string& gamerpic_key,
                                      const std::vector<uint8_t>& tile,
                                      const std::vector<uint8_t>& small_tile) {
  std::lock_guard lock(mutex_);
  if (!db_ || !xuid) {
    return false;
  }

  Stmt stmt(db_,
            "INSERT INTO SeenPlayers"
            " (xuid, gamerpic_key, gamerpic, gamerpic_small, last_seen_utc)"
            " VALUES (?, ?, ?, ?, ?)"
            " ON CONFLICT(xuid) DO UPDATE SET"
            "   gamerpic_key = excluded.gamerpic_key,"
            "   gamerpic = excluded.gamerpic,"
            "   gamerpic_small = excluded.gamerpic_small;");
  if (!stmt) {
    return false;
  }

  sqlite3_bind_int64(stmt.get(), 1, static_cast<sqlite3_int64>(xuid));
  sqlite3_bind_text(stmt.get(), 2, gamerpic_key.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_blob(stmt.get(), 3, tile.empty() ? nullptr : tile.data(),
                    static_cast<int>(tile.size()), SQLITE_TRANSIENT);
  sqlite3_bind_blob(stmt.get(), 4,
                    small_tile.empty() ? nullptr : small_tile.data(),
                    static_cast<int>(small_tile.size()), SQLITE_TRANSIENT);
  sqlite3_bind_int64(stmt.get(), 5, NowUtc());

  return sqlite3_step(stmt.get()) == SQLITE_DONE;
}

bool FriendsDB::SeenPlayerGamerpicKeyMatches(
    uint64_t xuid, const std::string& gamerpic_key) const {
  std::lock_guard lock(mutex_);
  if (!db_) {
    return false;
  }

  Stmt stmt(db_,
            "SELECT gamerpic_key, LENGTH(gamerpic) FROM SeenPlayers"
            " WHERE xuid = ?;");
  if (!stmt) {
    return false;
  }

  sqlite3_bind_int64(stmt.get(), 1, static_cast<sqlite3_int64>(xuid));

  if (sqlite3_step(stmt.get()) != SQLITE_ROW) {
    return false;
  }

  // A matching key with no tile behind it is not a hit - the picture still
  // has to be fetched.
  return ColumnText(stmt.get(), 0) == gamerpic_key &&
         sqlite3_column_int(stmt.get(), 1) > 0;
}

std::optional<SeenPlayerRecord> FriendsDB::GetSeenPlayer(uint64_t xuid) const {
  std::lock_guard lock(mutex_);
  if (!db_) {
    return std::nullopt;
  }

  Stmt stmt(db_,
            "SELECT xuid, gamertag, gamerpic_key, gamerpic, gamerpic_small,"
            "       last_seen_utc"
            " FROM SeenPlayers WHERE xuid = ?;");
  if (!stmt) {
    return std::nullopt;
  }

  sqlite3_bind_int64(stmt.get(), 1, static_cast<sqlite3_int64>(xuid));

  if (sqlite3_step(stmt.get()) != SQLITE_ROW) {
    return std::nullopt;
  }

  SeenPlayerRecord record;
  record.xuid = static_cast<uint64_t>(sqlite3_column_int64(stmt.get(), 0));
  record.gamertag = ColumnText(stmt.get(), 1);
  record.gamerpic_key = ColumnText(stmt.get(), 2);
  record.gamerpic = ColumnBlob(stmt.get(), 3);
  record.gamerpic_small = ColumnBlob(stmt.get(), 4);
  record.last_seen_utc = sqlite3_column_int64(stmt.get(), 5);

  return record;
}

std::vector<SeenPlayerRecord> FriendsDB::GetSeenPlayers(size_t limit) const {
  std::lock_guard lock(mutex_);

  std::vector<SeenPlayerRecord> records;

  if (!db_) {
    return records;
  }

  Stmt stmt(db_,
            "SELECT xuid, gamertag, gamerpic_key, gamerpic, gamerpic_small,"
            "       last_seen_utc"
            " FROM SeenPlayers ORDER BY last_seen_utc DESC"
            " LIMIT CASE WHEN ? > 0 THEN ? ELSE -1 END;");
  if (!stmt) {
    return records;
  }

  sqlite3_bind_int64(stmt.get(), 1, static_cast<sqlite3_int64>(limit));
  sqlite3_bind_int64(stmt.get(), 2, static_cast<sqlite3_int64>(limit));

  while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
    SeenPlayerRecord record;
    record.xuid = static_cast<uint64_t>(sqlite3_column_int64(stmt.get(), 0));
    record.gamertag = ColumnText(stmt.get(), 1);
    record.gamerpic_key = ColumnText(stmt.get(), 2);
    record.gamerpic = ColumnBlob(stmt.get(), 3);
    record.gamerpic_small = ColumnBlob(stmt.get(), 4);
    record.last_seen_utc = sqlite3_column_int64(stmt.get(), 5);

    records.push_back(std::move(record));
  }

  return records;
}

std::string FriendsDB::GetKnownGamertag(uint64_t owner_xuid,
                                        uint64_t xuid) const {
  std::lock_guard lock(mutex_);
  if (!db_) {
    return {};
  }

  Stmt stmt(db_,
            "SELECT COALESCE("
            "  NULLIF((SELECT gamertag FROM SeenPlayers WHERE xuid = ?2), ''),"
            "  (SELECT gamertag FROM friends"
            "    WHERE owner_xuid = ?1 AND friend_xuid = ?2));");
  if (!stmt) {
    return {};
  }

  sqlite3_bind_int64(stmt.get(), 1, static_cast<sqlite3_int64>(owner_xuid));
  sqlite3_bind_int64(stmt.get(), 2, static_cast<sqlite3_int64>(xuid));

  if (sqlite3_step(stmt.get()) != SQLITE_ROW) {
    return {};
  }
  return ColumnText(stmt.get(), 0);
}

bool FriendsDB::SetPlayerCard(uint64_t xuid, const PlayerCardRecord& card) {
  std::lock_guard lock(mutex_);
  if (!db_ || !xuid) {
    return false;
  }

  Stmt stmt(db_,
            "INSERT INTO SeenPlayers"
            " (xuid, gamertag, rep, gamerscore, zone, gamerpic, card_utc,"
            "  last_seen_utc)"
            " VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?7)"
            " ON CONFLICT(xuid) DO UPDATE SET"
            "   gamertag = COALESCE(NULLIF(excluded.gamertag, ''),"
            "                       SeenPlayers.gamertag),"
            "   rep = excluded.rep,"
            "   gamerscore = excluded.gamerscore,"
            "   zone = excluded.zone,"
            "   gamerpic = COALESCE(excluded.gamerpic, SeenPlayers.gamerpic),"
            "   card_utc = excluded.card_utc;");
  if (!stmt) {
    return false;
  }

  sqlite3_bind_int64(stmt.get(), 1, static_cast<sqlite3_int64>(xuid));
  sqlite3_bind_text(stmt.get(), 2, card.gamertag.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_double(stmt.get(), 3, card.rep);
  sqlite3_bind_int64(stmt.get(), 4, card.gamerscore);
  sqlite3_bind_text(stmt.get(), 5, card.zone.c_str(), -1, SQLITE_TRANSIENT);
  if (card.gamerpic.empty()) {
    sqlite3_bind_null(stmt.get(), 6);
  } else {
    sqlite3_bind_blob(stmt.get(), 6, card.gamerpic.data(),
                      static_cast<int>(card.gamerpic.size()), SQLITE_TRANSIENT);
  }
  sqlite3_bind_int64(stmt.get(), 7, NowUtc());

  return sqlite3_step(stmt.get()) == SQLITE_DONE;
}

std::optional<PlayerCardRecord> FriendsDB::GetPlayerCard(uint64_t xuid) const {
  std::lock_guard lock(mutex_);
  if (!db_) {
    return std::nullopt;
  }

  Stmt stmt(db_,
            "SELECT gamertag, rep, gamerscore, zone, gamerpic FROM SeenPlayers"
            " WHERE xuid = ?;");
  if (!stmt) {
    return std::nullopt;
  }

  sqlite3_bind_int64(stmt.get(), 1, static_cast<sqlite3_int64>(xuid));

  if (sqlite3_step(stmt.get()) != SQLITE_ROW) {
    return std::nullopt;
  }

  PlayerCardRecord card;
  card.gamertag = ColumnText(stmt.get(), 0);
  card.rep = static_cast<float>(sqlite3_column_double(stmt.get(), 1));
  card.gamerscore = static_cast<uint32_t>(sqlite3_column_int64(stmt.get(), 2));
  card.zone = ColumnText(stmt.get(), 3);
  card.gamerpic = ColumnBlob(stmt.get(), 4);
  return card;
}

std::vector<uint64_t> FriendsDB::GetFriendsWithOldCards(
    uint64_t owner_xuid, int64_t max_age_seconds) const {
  std::vector<uint64_t> xuids;

  std::lock_guard lock(mutex_);
  if (!db_) {
    return xuids;
  }

  Stmt stmt(db_,
            "SELECT f.friend_xuid FROM friends f"
            " LEFT JOIN SeenPlayers s ON s.xuid = f.friend_xuid"
            " WHERE f.owner_xuid = ?1 AND COALESCE(s.card_utc, 0) < ?2"
            " ORDER BY COALESCE(s.card_utc, 0), f.added_utc;");
  if (!stmt) {
    return xuids;
  }

  sqlite3_bind_int64(stmt.get(), 1, static_cast<sqlite3_int64>(owner_xuid));
  sqlite3_bind_int64(stmt.get(), 2, NowUtc() - max_age_seconds);

  while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
    xuids.push_back(static_cast<uint64_t>(sqlite3_column_int64(stmt.get(), 0)));
  }

  return xuids;
}

bool FriendsDB::AddFriend(uint64_t owner_xuid, uint64_t friend_xuid) {
  std::lock_guard lock(mutex_);
  if (!db_) {
    return false;
  }

  // Never clobbers an existing row - a re-add must not drop the cached
  // gamerpic we already paid a download for.
  Stmt stmt(db_,
            "INSERT OR IGNORE INTO friends"
            " (owner_xuid, friend_xuid, added_utc) VALUES (?, ?, ?);");
  if (!stmt) {
    return false;
  }

  sqlite3_bind_int64(stmt.get(), 1, static_cast<sqlite3_int64>(owner_xuid));
  sqlite3_bind_int64(stmt.get(), 2, static_cast<sqlite3_int64>(friend_xuid));
  sqlite3_bind_int64(stmt.get(), 3, NowUtc());

  return sqlite3_step(stmt.get()) == SQLITE_DONE;
}

bool FriendsDB::RemoveFriend(uint64_t owner_xuid, uint64_t friend_xuid) {
  std::lock_guard lock(mutex_);
  if (!db_) {
    return false;
  }

  Stmt stmt(db_,
            "DELETE FROM friends WHERE owner_xuid = ? AND friend_xuid = ?;");
  if (!stmt) {
    return false;
  }

  sqlite3_bind_int64(stmt.get(), 1, static_cast<sqlite3_int64>(owner_xuid));
  sqlite3_bind_int64(stmt.get(), 2, static_cast<sqlite3_int64>(friend_xuid));

  return sqlite3_step(stmt.get()) == SQLITE_DONE;
}

bool FriendsDB::HasFriend(uint64_t owner_xuid, uint64_t friend_xuid) const {
  std::lock_guard lock(mutex_);
  if (!db_) {
    return false;
  }

  Stmt stmt(db_,
            "SELECT 1 FROM friends WHERE owner_xuid = ? AND friend_xuid = ?;");
  if (!stmt) {
    return false;
  }

  sqlite3_bind_int64(stmt.get(), 1, static_cast<sqlite3_int64>(owner_xuid));
  sqlite3_bind_int64(stmt.get(), 2, static_cast<sqlite3_int64>(friend_xuid));

  return sqlite3_step(stmt.get()) == SQLITE_ROW;
}

std::set<uint64_t> FriendsDB::GetFriendXUIDs(uint64_t owner_xuid) const {
  std::set<uint64_t> xuids;

  std::lock_guard lock(mutex_);
  if (!db_) {
    return xuids;
  }

  Stmt stmt(db_,
            "SELECT friend_xuid FROM friends WHERE owner_xuid = ?"
            " ORDER BY added_utc;");
  if (!stmt) {
    return xuids;
  }

  sqlite3_bind_int64(stmt.get(), 1, static_cast<sqlite3_int64>(owner_xuid));

  while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
    xuids.insert(static_cast<uint64_t>(sqlite3_column_int64(stmt.get(), 0)));
  }

  return xuids;
}

std::optional<FriendRecord> FriendsDB::GetFriend(uint64_t owner_xuid,
                                                 uint64_t friend_xuid) const {
  std::lock_guard lock(mutex_);
  if (!db_) {
    return std::nullopt;
  }

  Stmt stmt(db_,
            "SELECT friend_xuid, gamertag, gamerpic_key, gamerpic,"
            " gamerpic_small FROM friends"
            " WHERE owner_xuid = ? AND friend_xuid = ?;");
  if (!stmt) {
    return std::nullopt;
  }

  sqlite3_bind_int64(stmt.get(), 1, static_cast<sqlite3_int64>(owner_xuid));
  sqlite3_bind_int64(stmt.get(), 2, static_cast<sqlite3_int64>(friend_xuid));

  if (sqlite3_step(stmt.get()) != SQLITE_ROW) {
    return std::nullopt;
  }

  FriendRecord record;
  record.friend_xuid =
      static_cast<uint64_t>(sqlite3_column_int64(stmt.get(), 0));
  record.gamertag = ColumnText(stmt.get(), 1);
  record.gamerpic_key = ColumnText(stmt.get(), 2);
  record.gamerpic = ColumnBlob(stmt.get(), 3);
  record.gamerpic_small = ColumnBlob(stmt.get(), 4);

  return record;
}

bool FriendsDB::SetGamertag(uint64_t owner_xuid, uint64_t friend_xuid,
                            const std::string& gamertag) {
  std::lock_guard lock(mutex_);
  if (!db_) {
    return false;
  }

  Stmt stmt(db_,
            "UPDATE friends SET gamertag = ?, updated_utc = ?"
            " WHERE owner_xuid = ? AND friend_xuid = ?;");
  if (!stmt) {
    return false;
  }

  sqlite3_bind_text(stmt.get(), 1, gamertag.c_str(),
                    static_cast<int>(gamertag.size()), SQLITE_TRANSIENT);
  sqlite3_bind_int64(stmt.get(), 2, NowUtc());
  sqlite3_bind_int64(stmt.get(), 3, static_cast<sqlite3_int64>(owner_xuid));
  sqlite3_bind_int64(stmt.get(), 4, static_cast<sqlite3_int64>(friend_xuid));

  return sqlite3_step(stmt.get()) == SQLITE_DONE;
}

bool FriendsDB::SetGamerpic(uint64_t owner_xuid, uint64_t friend_xuid,
                            const std::string& gamerpic_key,
                            const std::vector<uint8_t>& tile,
                            const std::vector<uint8_t>& small_tile) {
  std::lock_guard lock(mutex_);
  if (!db_) {
    return false;
  }

  Stmt stmt(db_,
            "UPDATE friends SET gamerpic_key = ?, gamerpic = ?,"
            " gamerpic_small = ?, updated_utc = ?"
            " WHERE owner_xuid = ? AND friend_xuid = ?;");
  if (!stmt) {
    return false;
  }

  sqlite3_bind_text(stmt.get(), 1, gamerpic_key.c_str(),
                    static_cast<int>(gamerpic_key.size()), SQLITE_TRANSIENT);
  if (tile.empty()) {
    sqlite3_bind_null(stmt.get(), 2);
  } else {
    sqlite3_bind_blob(stmt.get(), 2, tile.data(), static_cast<int>(tile.size()),
                      SQLITE_TRANSIENT);
  }
  if (small_tile.empty()) {
    sqlite3_bind_null(stmt.get(), 3);
  } else {
    sqlite3_bind_blob(stmt.get(), 3, small_tile.data(),
                      static_cast<int>(small_tile.size()), SQLITE_TRANSIENT);
  }
  sqlite3_bind_int64(stmt.get(), 4, NowUtc());
  sqlite3_bind_int64(stmt.get(), 5, static_cast<sqlite3_int64>(owner_xuid));
  sqlite3_bind_int64(stmt.get(), 6, static_cast<sqlite3_int64>(friend_xuid));

  return sqlite3_step(stmt.get()) == SQLITE_DONE;
}

bool FriendsDB::GamerpicKeyMatches(uint64_t owner_xuid, uint64_t friend_xuid,
                                   const std::string& gamerpic_key) const {
  // An empty key can never match - it means we have nothing cached, so the
  // caller should fetch.
  if (gamerpic_key.empty()) {
    return false;
  }

  std::lock_guard lock(mutex_);
  if (!db_) {
    return false;
  }

  Stmt stmt(db_,
            "SELECT 1 FROM friends WHERE owner_xuid = ? AND friend_xuid = ?"
            " AND gamerpic_key = ? AND gamerpic IS NOT NULL;");
  if (!stmt) {
    return false;
  }

  sqlite3_bind_int64(stmt.get(), 1, static_cast<sqlite3_int64>(owner_xuid));
  sqlite3_bind_int64(stmt.get(), 2, static_cast<sqlite3_int64>(friend_xuid));
  sqlite3_bind_text(stmt.get(), 3, gamerpic_key.c_str(),
                    static_cast<int>(gamerpic_key.size()), SQLITE_TRANSIENT);

  return sqlite3_step(stmt.get()) == SQLITE_ROW;
}

uint32_t FriendsDB::ImportXUIDs(uint64_t owner_xuid,
                                const std::set<uint64_t>& xuids) {
  std::lock_guard lock(mutex_);
  if (!db_) {
    return 0;
  }

  // One shot per profile. Re-running would resurrect friends removed since,
  // because removals no longer touch the config.
  {
    Stmt seen(db_, "SELECT 1 FROM config_import WHERE owner_xuid = ?;");
    if (seen) {
      sqlite3_bind_int64(seen.get(), 1, static_cast<sqlite3_int64>(owner_xuid));
      if (sqlite3_step(seen.get()) == SQLITE_ROW) {
        return 0;
      }
    }
  }

  Exec("BEGIN;");

  const int64_t now = NowUtc();
  uint32_t imported = 0;

  Stmt stmt(db_,
            "INSERT OR IGNORE INTO friends"
            " (owner_xuid, friend_xuid, added_utc) VALUES (?, ?, ?);");
  if (!stmt) {
    Exec("ROLLBACK;");
    return 0;
  }

  for (const uint64_t friend_xuid : xuids) {
    sqlite3_reset(stmt.get());
    sqlite3_bind_int64(stmt.get(), 1, static_cast<sqlite3_int64>(owner_xuid));
    sqlite3_bind_int64(stmt.get(), 2, static_cast<sqlite3_int64>(friend_xuid));
    sqlite3_bind_int64(stmt.get(), 3, now);

    if (sqlite3_step(stmt.get()) == SQLITE_DONE) {
      // Only counts rows the INSERT actually created - an XUID already in the
      // table is ignored, which is the "only those not in the sqlite" part.
      imported += static_cast<uint32_t>(sqlite3_changes(db_));
    } else {
      sqlite_recovery::LogError("FriendsDB", db_, "importing a friend");
    }
  }

  // Marked even when nothing was imported - an empty config list is still an
  // import that has happened, and must not be retried later against a config
  // that has since gone stale.
  {
    Stmt mark(db_,
              "INSERT OR REPLACE INTO config_import"
              " (owner_xuid, imported_utc) VALUES (?, ?);");
    if (mark) {
      sqlite3_bind_int64(mark.get(), 1, static_cast<sqlite3_int64>(owner_xuid));
      sqlite3_bind_int64(mark.get(), 2, now);
      sqlite3_step(mark.get());
    }
  }

  sqlite3_reset(stmt.get());
  if (!sqlite_recovery::Commit("FriendsDB", db_)) {
    return 0;
  }

  return imported;
}

}  // namespace kernel
}  // namespace xe
