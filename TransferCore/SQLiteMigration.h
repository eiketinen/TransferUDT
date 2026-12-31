#pragma once

#include <sqlite3.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <iomanip>
#include <initializer_list>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace transferudt::sqlite {

namespace fs = std::filesystem;

// Stable SQLite file identities. The hexadecimal values encode TUAG, TUSR,
// TUDB and TUDR respectively and must never be reused for another component.
inline constexpr int kAgentApplicationId = 0x54554147;
inline constexpr int kServerApplicationId = 0x54555352;
inline constexpr int kDashboardApplicationId = 0x54554442;
inline constexpr int kDrillApplicationId = 0x54554452;

using ComponentFingerprintValidator = void (*)(sqlite3 *);

class MigrationError : public std::runtime_error {
public:
  explicit MigrationError(const std::string &message)
      : std::runtime_error(message) {}
};

inline void exec(sqlite3 *db, const std::string &sql) {
  char *errorMessage = nullptr;
  const int result =
      sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &errorMessage);
  if (result == SQLITE_OK) {
    return;
  }

  const std::string detail = errorMessage ? errorMessage : sqlite3_errmsg(db);
  if (errorMessage) {
    sqlite3_free(errorMessage);
  }
  throw MigrationError("SQLite command failed: " + detail);
}

class MigrationPreparation {
public:
  MigrationPreparation(sqlite3 *database, int from, int to,
                       std::optional<fs::path> backup)
      : fromVersion(from), toVersion(to), backupPath(std::move(backup)),
        db(database), active(true) {}

  MigrationPreparation(const MigrationPreparation &) = delete;
  MigrationPreparation &operator=(const MigrationPreparation &) = delete;

  MigrationPreparation(MigrationPreparation &&other) noexcept
      : fromVersion(other.fromVersion), toVersion(other.toVersion),
        backupPath(std::move(other.backupPath)), db(other.db),
        active(other.active) {
    other.db = nullptr;
    other.active = false;
  }

  ~MigrationPreparation() noexcept {
    if (active && db) {
      sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
    }
  }

  void commit() {
    if (!active) {
      throw MigrationError("SQLite migration transaction is not active.");
    }
    exec(db, "COMMIT;");
    active = false;
  }

  int fromVersion = 0;
  int toVersion = 0;
  std::optional<fs::path> backupPath;

private:
  sqlite3 *db = nullptr;
  bool active = false;
};

inline int queryInt(sqlite3 *db, const std::string &sql) {
  sqlite3_stmt *statement = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &statement, nullptr) !=
      SQLITE_OK) {
    throw MigrationError("SQLite query preparation failed: " +
                         std::string(sqlite3_errmsg(db)));
  }

  const int stepResult = sqlite3_step(statement);
  if (stepResult != SQLITE_ROW) {
    const std::string detail = sqlite3_errmsg(db);
    sqlite3_finalize(statement);
    throw MigrationError("SQLite query failed: " + detail);
  }
  const int value = sqlite3_column_int(statement, 0);
  sqlite3_finalize(statement);
  return value;
}

inline std::string queryText(sqlite3 *db, const std::string &sql) {
  sqlite3_stmt *statement = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &statement, nullptr) !=
      SQLITE_OK) {
    throw MigrationError("SQLite query preparation failed: " +
                         std::string(sqlite3_errmsg(db)));
  }

  const int stepResult = sqlite3_step(statement);
  if (stepResult != SQLITE_ROW) {
    const std::string detail = sqlite3_errmsg(db);
    sqlite3_finalize(statement);
    throw MigrationError("SQLite query failed: " + detail);
  }
  const auto *raw = sqlite3_column_text(statement, 0);
  const std::string value =
      raw ? reinterpret_cast<const char *>(raw) : std::string{};
  sqlite3_finalize(statement);
  return value;
}

inline int userVersion(sqlite3 *db) {
  return queryInt(db, "PRAGMA user_version;");
}

inline int applicationId(sqlite3 *db) {
  return queryInt(db, "PRAGMA application_id;");
}

inline void setApplicationId(sqlite3 *db, int value) {
  if (value <= 0) {
    throw MigrationError("SQLite application id must be positive.");
  }
  exec(db, "PRAGMA application_id = " + std::to_string(value) + ";");
}

inline void requireApplicationId(sqlite3 *db, const std::string &component,
                                 int expected) {
  const int actual = applicationId(db);
  if (actual != expected) {
    throw MigrationError(component + " database application_id is " +
                         std::to_string(actual) + ", expected " +
                         std::to_string(expected) + ".");
  }
}

inline void setUserVersion(sqlite3 *db, int version) {
  if (version < 0) {
    throw MigrationError("SQLite schema version cannot be negative.");
  }
  exec(db, "PRAGMA user_version = " + std::to_string(version) + ";");
}

inline std::string integrityCheck(sqlite3 *db) {
  return queryText(db, "PRAGMA integrity_check;");
}

inline void requireIntegrity(sqlite3 *db, const std::string &component) {
  const std::string result = integrityCheck(db);
  if (result != "ok") {
    throw MigrationError(component + " database failed integrity_check: " +
                         result);
  }
}

inline bool tableExists(sqlite3 *db, const std::string &tableName) {
  sqlite3_stmt *statement = nullptr;
  constexpr const char *sql =
      "SELECT COUNT(*) FROM sqlite_schema WHERE type='table' AND name=?;";
  if (sqlite3_prepare_v2(db, sql, -1, &statement, nullptr) != SQLITE_OK) {
    throw MigrationError("Could not inspect SQLite tables: " +
                         std::string(sqlite3_errmsg(db)));
  }
  sqlite3_bind_text(statement, 1, tableName.c_str(), -1, SQLITE_TRANSIENT);
  const int result = sqlite3_step(statement);
  if (result != SQLITE_ROW) {
    const std::string detail = sqlite3_errmsg(db);
    sqlite3_finalize(statement);
    throw MigrationError("Could not inspect SQLite tables: " + detail);
  }
  const bool exists = sqlite3_column_int(statement, 0) > 0;
  sqlite3_finalize(statement);
  return exists;
}

inline bool columnExists(sqlite3 *db, const std::string &tableName,
                         const std::string &columnName) {
  sqlite3_stmt *statement = nullptr;
  const std::string sql = "PRAGMA table_info(" + tableName + ");";
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &statement, nullptr) !=
      SQLITE_OK) {
    throw MigrationError("Could not inspect SQLite columns: " +
                         std::string(sqlite3_errmsg(db)));
  }

  bool found = false;
  while (sqlite3_step(statement) == SQLITE_ROW) {
    const auto *raw = sqlite3_column_text(statement, 1);
    if (raw && columnName == reinterpret_cast<const char *>(raw)) {
      found = true;
      break;
    }
  }
  sqlite3_finalize(statement);
  return found;
}

inline bool indexExists(sqlite3 *db, const std::string &indexName) {
  sqlite3_stmt *statement = nullptr;
  constexpr const char *sql =
      "SELECT COUNT(*) FROM sqlite_schema WHERE type='index' AND name=?;";
  if (sqlite3_prepare_v2(db, sql, -1, &statement, nullptr) != SQLITE_OK) {
    throw MigrationError("Could not inspect SQLite indexes: " +
                         std::string(sqlite3_errmsg(db)));
  }
  sqlite3_bind_text(statement, 1, indexName.c_str(), -1, SQLITE_TRANSIENT);
  const int result = sqlite3_step(statement);
  if (result != SQLITE_ROW) {
    const std::string detail = sqlite3_errmsg(db);
    sqlite3_finalize(statement);
    throw MigrationError("Could not inspect SQLite indexes: " + detail);
  }
  const bool exists = sqlite3_column_int(statement, 0) > 0;
  sqlite3_finalize(statement);
  return exists;
}

inline void requireTable(sqlite3 *db, const std::string &component,
                         const std::string &tableName) {
  if (!tableExists(db, tableName)) {
    throw MigrationError(component + " schema is missing table '" + tableName +
                         "'.");
  }
}

inline void requireColumn(sqlite3 *db, const std::string &component,
                          const std::string &tableName,
                          const std::string &columnName) {
  if (!columnExists(db, tableName, columnName)) {
    throw MigrationError(component + " schema is missing column '" + tableName +
                         "." + columnName + "'.");
  }
}

inline void requireIndex(sqlite3 *db, const std::string &component,
                         const std::string &indexName) {
  if (!indexExists(db, indexName)) {
    throw MigrationError(component + " schema is missing index '" + indexName +
                         "'.");
  }
}

inline void requireIndexColumns(
    sqlite3 *db, const std::string &component, const std::string &indexName,
    std::initializer_list<const char *> expectedColumns,
    bool expectedUnique) {
  requireIndex(db, component, indexName);

  sqlite3_stmt *columns = nullptr;
  constexpr const char *columnsSql =
      "SELECT name FROM pragma_index_info(?) ORDER BY seqno;";
  if (sqlite3_prepare_v2(db, columnsSql, -1, &columns, nullptr) != SQLITE_OK) {
    throw MigrationError("Could not inspect SQLite index columns: " +
                         std::string(sqlite3_errmsg(db)));
  }
  sqlite3_bind_text(columns, 1, indexName.c_str(), -1, SQLITE_TRANSIENT);
  std::vector<std::string> actualColumns;
  int stepResult = SQLITE_ROW;
  while ((stepResult = sqlite3_step(columns)) == SQLITE_ROW) {
    const auto *raw = sqlite3_column_text(columns, 0);
    actualColumns.emplace_back(
        raw ? reinterpret_cast<const char *>(raw) : std::string{});
  }
  if (stepResult != SQLITE_DONE) {
    const std::string detail = sqlite3_errmsg(db);
    sqlite3_finalize(columns);
    throw MigrationError("Could not inspect SQLite index columns: " + detail);
  }
  sqlite3_finalize(columns);

  std::vector<std::string> expected;
  expected.reserve(expectedColumns.size());
  for (const char *column : expectedColumns) {
    expected.emplace_back(column);
  }
  if (actualColumns != expected) {
    throw MigrationError(component + " schema index '" + indexName +
                         "' has unexpected columns or order.");
  }

  sqlite3_stmt *uniqueness = nullptr;
  constexpr const char *uniqueSql =
      "SELECT il.\"unique\" FROM sqlite_schema AS schema, "
      "pragma_index_list(schema.tbl_name) AS il "
      "WHERE schema.type='index' AND schema.name=? AND il.name=?;";
  if (sqlite3_prepare_v2(db, uniqueSql, -1, &uniqueness, nullptr) !=
      SQLITE_OK) {
    throw MigrationError("Could not inspect SQLite index uniqueness: " +
                         std::string(sqlite3_errmsg(db)));
  }
  sqlite3_bind_text(uniqueness, 1, indexName.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(uniqueness, 2, indexName.c_str(), -1, SQLITE_TRANSIENT);
  stepResult = sqlite3_step(uniqueness);
  if (stepResult != SQLITE_ROW) {
    const std::string detail = sqlite3_errmsg(db);
    sqlite3_finalize(uniqueness);
    throw MigrationError("Could not inspect SQLite index uniqueness: " +
                         detail);
  }
  const bool actualUnique = sqlite3_column_int(uniqueness, 0) != 0;
  sqlite3_finalize(uniqueness);
  if (actualUnique != expectedUnique) {
    throw MigrationError(component + " schema index '" + indexName +
                         "' has unexpected uniqueness.");
  }
}

inline void addColumnIfMissing(sqlite3 *db, const std::string &tableName,
                               const std::string &columnName,
                               const std::string &definition) {
  if (!tableExists(db, tableName)) {
    throw MigrationError("Cannot add column to missing table '" + tableName +
                         "'.");
  }
  if (!columnExists(db, tableName, columnName)) {
    exec(db, "ALTER TABLE " + tableName + " ADD COLUMN " + columnName + " " +
                 definition + ";");
  }
}

inline bool hasApplicationSchema(sqlite3 *db) {
  return queryInt(
             db,
             "SELECT COUNT(*) FROM sqlite_schema WHERE name NOT LIKE "
             "'sqlite_%';") > 0;
}

inline std::string utcTimestamp() {
  const auto now = std::chrono::system_clock::now();
  const std::time_t time = std::chrono::system_clock::to_time_t(now);
  const auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(
                                now.time_since_epoch()) %
                            1000;
  std::tm utc{};
#ifdef _WIN32
  gmtime_s(&utc, &time);
#else
  gmtime_r(&time, &utc);
#endif
  std::ostringstream stream;
  stream << std::put_time(&utc, "%Y%m%dT%H%M%S") << std::setw(3)
         << std::setfill('0') << milliseconds.count() << "Z";
  return stream.str();
}

inline std::string uniqueToken() {
  static std::atomic<unsigned long long> sequence{0};
  const auto ticks = std::chrono::high_resolution_clock::now()
                         .time_since_epoch()
                         .count();
  return std::to_string(ticks) + "." +
         std::to_string(sequence.fetch_add(1, std::memory_order_relaxed));
}

inline void removeDatabaseArtifacts(const fs::path &databasePath) noexcept {
  std::error_code ignored;
  fs::remove(databasePath, ignored);
  fs::remove(databasePath.string() + "-wal", ignored);
  fs::remove(databasePath.string() + "-shm", ignored);
  fs::remove(databasePath.string() + "-journal", ignored);
}

inline int openDatabase(const fs::path &path, sqlite3 **database,
                        int flags = SQLITE_OPEN_READWRITE |
                                    SQLITE_OPEN_CREATE) {
#ifdef _WIN32
  if (flags == (SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE)) {
    return sqlite3_open16(path.wstring().c_str(), database);
  }
  const auto utf8Path = path.u8string();
  return sqlite3_open_v2(
      reinterpret_cast<const char *>(utf8Path.c_str()), database, flags,
      nullptr);
#else
  return sqlite3_open_v2(path.string().c_str(), database, flags, nullptr);
#endif
}

inline fs::path createValidatedBackup(sqlite3 *,
                                      const fs::path &databasePath,
                                      const std::string &component,
                                      int fromVersion, int toVersion) {
  const fs::path backupDirectory = databasePath.parent_path() / "backups";
  std::error_code error;
  fs::create_directories(backupDirectory, error);
  if (error) {
    throw MigrationError("Could not create SQLite backup directory: " +
                         error.message());
  }

  const fs::path backupPath =
      backupDirectory /
       (databasePath.filename().string() + ".v" +
       std::to_string(fromVersion) + "-to-v" + std::to_string(toVersion) +
       "." + utcTimestamp() + "." + uniqueToken() + ".sqlite");
  const fs::path temporaryPath =
      backupPath.string() + ".tmp." + uniqueToken();
  sqlite3 *snapshotSource = nullptr;
  if (openDatabase(databasePath, &snapshotSource, SQLITE_OPEN_READONLY) !=
      SQLITE_OK) {
    const std::string detail =
        snapshotSource ? sqlite3_errmsg(snapshotSource) : "unknown error";
    if (snapshotSource) {
      sqlite3_close(snapshotSource);
    }
    removeDatabaseArtifacts(temporaryPath);
    throw MigrationError("Could not open SQLite backup source: " + detail);
  }
  sqlite3 *destination = nullptr;
  if (openDatabase(temporaryPath, &destination) != SQLITE_OK) {
    const std::string detail =
        destination ? sqlite3_errmsg(destination) : "unknown error";
    if (destination) {
      sqlite3_close(destination);
    }
    sqlite3_close(snapshotSource);
    removeDatabaseArtifacts(temporaryPath);
    throw MigrationError("Could not open SQLite backup destination: " +
                         detail);
  }

  sqlite3_backup *backup =
      sqlite3_backup_init(destination, "main", snapshotSource, "main");
  if (!backup) {
    const std::string detail = sqlite3_errmsg(destination);
    sqlite3_close(destination);
    sqlite3_close(snapshotSource);
    removeDatabaseArtifacts(temporaryPath);
    throw MigrationError("Could not initialize SQLite backup: " + detail);
  }
  const int stepResult = sqlite3_backup_step(backup, -1);
  const int finishResult = sqlite3_backup_finish(backup);
  sqlite3_close(snapshotSource);
  if (stepResult != SQLITE_DONE || finishResult != SQLITE_OK) {
    const std::string detail = sqlite3_errmsg(destination);
    sqlite3_close(destination);
    removeDatabaseArtifacts(temporaryPath);
    throw MigrationError("SQLite backup failed: " + detail);
  }
  sqlite3_close(destination);

  sqlite3 *validation = nullptr;
  if (openDatabase(temporaryPath, &validation, SQLITE_OPEN_READONLY) !=
      SQLITE_OK) {
    const std::string detail =
        validation ? sqlite3_errmsg(validation) : "unknown error";
    if (validation) {
      sqlite3_close(validation);
    }
    removeDatabaseArtifacts(temporaryPath);
    throw MigrationError("Could not validate SQLite backup: " + detail);
  }
  try {
    requireIntegrity(validation, component + " backup");
  } catch (...) {
    sqlite3_close(validation);
    removeDatabaseArtifacts(temporaryPath);
    throw;
  }
  sqlite3_close(validation);

  fs::rename(temporaryPath, backupPath, error);
  if (error) {
    const std::string publishDetail = error.message();
    removeDatabaseArtifacts(temporaryPath);
    throw MigrationError("Could not publish SQLite backup: " +
                         publishDetail);
  }
  return backupPath;
}

inline void restoreValidatedBackup(const fs::path &backupPath,
                                   const fs::path &databasePath,
                                   const std::string &component,
                                   int maximumVersion,
                                   int expectedApplicationId,
                                   ComponentFingerprintValidator fingerprint) {
  std::error_code directoryError;
  if (!databasePath.parent_path().empty()) {
    fs::create_directories(databasePath.parent_path(), directoryError);
    if (directoryError) {
      throw MigrationError("Could not create SQLite restore directory: " +
                           directoryError.message());
    }
  }
  sqlite3 *source = nullptr;
  // Open the backup read-only and reject incompatible versions and
  // application identifiers before creating a replacement database.
  if (openDatabase(backupPath, &source, SQLITE_OPEN_READONLY) != SQLITE_OK) {
    const std::string detail = source ? sqlite3_errmsg(source) : "unknown error";
    if (source) sqlite3_close(source);
    throw MigrationError("Could not open SQLite restore source: " + detail);
  }
  try {
    requireIntegrity(source, component + " restore source");
    const int sourceVersion = userVersion(source);
    if (sourceVersion < 0) {
      throw MigrationError(
          "SQLite restore source has a negative schema version.");
    }
    if (sourceVersion > maximumVersion) {
      throw MigrationError("SQLite restore source has a future schema version.");
    }
    const int sourceApplicationId = applicationId(source);
    if ((sourceVersion == 0 && sourceApplicationId != 0) ||
        (sourceVersion > 0 && sourceApplicationId != expectedApplicationId)) {
      throw MigrationError(
          "SQLite restore source belongs to another component.");
    }
    if (!fingerprint) {
      throw MigrationError("SQLite restore requires a component fingerprint validator.");
    }
    fingerprint(source);
  } catch (...) {
    sqlite3_close(source);
    throw;
  }

  const fs::path temporaryPath =
      databasePath.string() + ".restore." + uniqueToken() + ".tmp";
  std::error_code error;
  removeDatabaseArtifacts(temporaryPath);
  sqlite3 *destination = nullptr;
  if (openDatabase(temporaryPath, &destination) != SQLITE_OK) {
    const std::string detail =
        destination ? sqlite3_errmsg(destination) : "unknown error";
    if (destination) sqlite3_close(destination);
    sqlite3_close(source);
    removeDatabaseArtifacts(temporaryPath);
    throw MigrationError("Could not open SQLite restore destination: " + detail);
  }

  sqlite3_backup *restore =
      sqlite3_backup_init(destination, "main", source, "main");
  if (!restore) {
    const std::string detail = sqlite3_errmsg(destination);
    sqlite3_close(destination);
    sqlite3_close(source);
    removeDatabaseArtifacts(temporaryPath);
    throw MigrationError("Could not initialize SQLite restore: " + detail);
  }
  const int stepResult = sqlite3_backup_step(restore, -1);
  const int finishResult = sqlite3_backup_finish(restore);
  const std::string restoreDetail = sqlite3_errmsg(destination);
  sqlite3_close(destination);
  sqlite3_close(source);
  if (stepResult != SQLITE_DONE || finishResult != SQLITE_OK) {
    removeDatabaseArtifacts(temporaryPath);
    throw MigrationError("SQLite restore failed: " + restoreDetail);
  }

  sqlite3 *validation = nullptr;
  // Reopen the copy independently so validation sees the database that
  // would actually be installed, including the completed backup writes.
  if (openDatabase(temporaryPath, &validation, SQLITE_OPEN_READONLY) !=
      SQLITE_OK) {
    if (validation) sqlite3_close(validation);
    removeDatabaseArtifacts(temporaryPath);
    throw MigrationError("Could not validate restored SQLite database.");
  }
  try {
    requireIntegrity(validation, component + " restored database");
  } catch (...) {
    sqlite3_close(validation);
    removeDatabaseArtifacts(temporaryPath);
    throw;
  }
  sqlite3_close(validation);

  const std::vector<fs::path> destinationSidecars = {
      databasePath.string() + "-wal", databasePath.string() + "-shm",
      databasePath.string() + "-journal"};
  const bool destinationExists = fs::exists(databasePath, error);
  if (error) {
    removeDatabaseArtifacts(temporaryPath);
    throw MigrationError("Could not inspect SQLite restore destination.");
  }
  // A journal without its database may contain recoverable state.
  // Stop here to avoid pairing it with an unrelated restored database.
  if (!destinationExists) {
    for (const auto &sidecar : destinationSidecars) {
      error.clear();
      if (fs::exists(sidecar, error)) {
        removeDatabaseArtifacts(temporaryPath);
        throw MigrationError(
            "SQLite restore destination has an orphan sidecar: " +
            sidecar.string());
      }
      if (error) {
        removeDatabaseArtifacts(temporaryPath);
        throw MigrationError("Could not inspect SQLite restore sidecars.");
      }
    }
  } else {
    // Inspect a private clone so a hot rollback journal can be recovered for
    // validation without mutating or deleting the original sidecars that must
    // be preserved with the pre-restore database.
    const fs::path inspectionPath =
        databasePath.string() + ".identity-check." + uniqueToken() + ".tmp";
    try {
      fs::copy_file(databasePath, inspectionPath,
                    fs::copy_options::overwrite_existing);
      for (const auto &suffix : {"-wal", "-shm", "-journal"}) {
        const fs::path sourceSidecar = databasePath.string() + suffix;
        if (fs::exists(sourceSidecar)) {
          fs::copy_file(sourceSidecar, inspectionPath.string() + suffix,
                        fs::copy_options::overwrite_existing);
        }
      }
      sqlite3 *current = nullptr;
      if (openDatabase(inspectionPath, &current, SQLITE_OPEN_READWRITE) !=
          SQLITE_OK) {
        const std::string detail =
            current ? sqlite3_errmsg(current) : "unknown error";
        if (current) sqlite3_close(current);
        throw MigrationError(
            "Could not inspect SQLite restore destination identity: " +
            detail);
      }
      try {
        requireIntegrity(current, component + " restore destination");
        const int currentVersion = userVersion(current);
        const int currentId = applicationId(current);
        if (currentVersion < 0 || currentVersion > maximumVersion ||
            (currentVersion == 0 && currentId != 0) ||
            (currentVersion > 0 && currentId != expectedApplicationId)) {
          throw MigrationError(
              "SQLite restore destination belongs to another component.");
        }
        fingerprint(current);
      } catch (...) {
        sqlite3_close(current);
        throw;
      }
      sqlite3_close(current);
      removeDatabaseArtifacts(inspectionPath);
    } catch (...) {
      removeDatabaseArtifacts(inspectionPath);
      removeDatabaseArtifacts(temporaryPath);
      throw;
    }
  }

  std::vector<std::pair<fs::path, fs::path>> preservedFiles;
  // Preserve the database and its sidecars as one recovery set.
  // Track successful moves so a later failure can undo them in reverse order.
  if (destinationExists) {
    const fs::path preserved =
        databasePath.string() + ".pre-restore." + utcTimestamp();
    const std::vector<std::pair<fs::path, fs::path>> candidates = {
        {databasePath, preserved},
        {databasePath.string() + "-wal", preserved.string() + "-wal"},
        {databasePath.string() + "-shm", preserved.string() + "-shm"},
        {databasePath.string() + "-journal",
         preserved.string() + "-journal"}};
    for (const auto &[current, archived] : candidates) {
      error.clear();
      if (!fs::exists(current, error) || error) {
        continue;
      }
      fs::rename(current, archived, error);
      if (error) {
        const std::string preserveDetail = error.message();
        for (auto it = preservedFiles.rbegin();
             it != preservedFiles.rend(); ++it) {
          std::error_code rollbackError;
          fs::rename(it->second, it->first, rollbackError);
        }
        removeDatabaseArtifacts(temporaryPath);
        throw MigrationError(
            "Could not preserve SQLite database before restore: " +
            preserveDetail);
      }
      preservedFiles.emplace_back(current, archived);
    }
  }
  error.clear();
  fs::rename(temporaryPath, databasePath, error);
  // If the replacement cannot be installed, attempt to put the original
  // files back and preserve the first rollback error for diagnostics.
  if (error) {
    std::string rollbackDetail;
    for (auto it = preservedFiles.rbegin(); it != preservedFiles.rend(); ++it) {
      std::error_code rollbackError;
      fs::rename(it->second, it->first, rollbackError);
      if (rollbackError && rollbackDetail.empty()) {
        rollbackDetail = "; rollback also failed: " + rollbackError.message();
      }
    }
    removeDatabaseArtifacts(temporaryPath);
    throw MigrationError("Could not publish restored SQLite database: " +
                         error.message() + rollbackDetail);
  }
}

inline MigrationPreparation prepareMigration(sqlite3 *db,
                                             const fs::path &databasePath,
                                             const std::string &component,
                                             int currentVersion,
                                             int expectedApplicationId,
                                             ComponentFingerprintValidator fingerprint) {
  // Acquire the writer lock before inspecting or backing up. The returned
  // guard keeps it through DDL, identity/version publication and validation.
  exec(db, "BEGIN IMMEDIATE;");
  try {
    requireIntegrity(db, component);
    const int version = userVersion(db);
    if (version < 0) {
      throw MigrationError(component +
                           " database schema version cannot be negative.");
    }
    if (version > currentVersion) {
      throw MigrationError(component + " database schema version " +
                           std::to_string(version) +
                           " is newer than supported version " +
                           std::to_string(currentVersion) + ".");
    }

    const int id = applicationId(db);
    if (version == 0) {
      if (id != 0) {
        throw MigrationError(component +
                             " legacy database has an unexpected application_id.");
      }
    } else if (id != expectedApplicationId) {
      throw MigrationError(component + " database belongs to another component.");
    }

    std::optional<fs::path> backupPath;
    if (version < currentVersion && hasApplicationSchema(db)) {
      if (!fingerprint) {
        throw MigrationError(
            component + " migration requires a component fingerprint validator.");
      }
      fingerprint(db);
      backupPath = createValidatedBackup(db, databasePath, component, version,
                                         currentVersion);
    }
    return MigrationPreparation(db, version, currentVersion,
                                std::move(backupPath));
  } catch (...) {
    sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
    throw;
  }
}

inline void validateAfterMigration(sqlite3 *db,
                                   const std::string &component,
                                   int expectedVersion,
                                   int expectedApplicationId) {
  const int version = userVersion(db);
  if (version != expectedVersion) {
    throw MigrationError(component + " database migration ended at version " +
                         std::to_string(version) + ", expected " +
                         std::to_string(expectedVersion) + ".");
  }
  requireApplicationId(db, component, expectedApplicationId);
  requireIntegrity(db, component);
}

} // namespace transferudt::sqlite
