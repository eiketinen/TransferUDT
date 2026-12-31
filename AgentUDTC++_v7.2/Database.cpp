#include "Database.h"
#include "WatchedPathMapper.h"
#include <set>
#include <cwctype>
#include <filesystem>
#include "../TransferCore/PathEncoding.h"
#include "../TransferCore/SQLiteMigration.h"
#include <mutex>

std::unique_ptr<Database> Database::instance = nullptr;
std::once_flag Database::initFlag;
namespace {
#ifdef TRANSFERUDT_TESTING
bool failMigrationAfterDdlForTesting = false;
#endif

void validateAgentSchema(sqlite3 *database) {
  using transferudt::sqlite::requireColumn;
  using transferudt::sqlite::requireIndexColumns;
  using transferudt::sqlite::requireTable;

  for (const auto *table : {"chunks", "processed_files",
                            "permanentlyFailedFiles", "error_logs"}) {
    requireTable(database, "Agent", table);
  }
  for (const auto *column :
       {"id", "filename", "chunk_number", "total_chunk", "hash",
        "file_path", "file_size", "chunk_size", "status", "retries",
        "transfer_id", "created_at", "chunk_offset"}) {
    requireColumn(database, "Agent", "chunks", column);
  }
  for (const auto *column : {"id", "filename", "file_path", "status",
                             "processed_at", "file_size",
                             "last_write_time_ns", "content_hash"}) {
    requireColumn(database, "Agent", "processed_files", column);
  }
  for (const auto *column : {"id", "file_path", "reason", "timestamp"}) {
    requireColumn(database, "Agent", "permanentlyFailedFiles", column);
  }
  for (const auto *column : {"id", "error_message", "error_code",
                             "severity", "stack_trace", "created_at"}) {
    requireColumn(database, "Agent", "error_logs", column);
  }
  requireIndexColumns(database, "Agent", "idx_chunks_file_chunk",
                      {"file_path", "chunk_number"}, true);
  requireIndexColumns(database, "Agent", "idx_chunks_status_retries",
                      {"status", "retries"}, false);
  requireIndexColumns(database, "Agent", "idx_processed_files_filename",
                      {"filename"}, false);
  requireIndexColumns(database, "Agent", "idx_failed_files_filename",
                      {"file_path"}, false);
}

void validateAgentLegacyFingerprint(sqlite3 *database) {
  transferudt::sqlite::requireTable(database, "Agent legacy", "chunks");
  transferudt::sqlite::requireTable(database, "Agent legacy",
                                    "processed_files");
  for (const auto *column : {"filename", "chunk_number", "hash",
                             "file_path"}) {
    transferudt::sqlite::requireColumn(database, "Agent legacy", "chunks",
                                       column);
  }
  for (const auto *column : {"filename", "file_path", "status"}) {
    transferudt::sqlite::requireColumn(database, "Agent legacy",
                                       "processed_files", column);
  }
}
} // namespace

#ifdef TRANSFERUDT_TESTING
std::unique_ptr<Database> Database::createForTesting(std::string dbPath) {
  return std::unique_ptr<Database>(new Database(std::move(dbPath)));
}

void Database::setMigrationFailureForTesting(bool enabled) {
  failMigrationAfterDdlForTesting = enabled;
}
#endif

/**
 * @brief TransactionGuard constructor: begins a transaction
 * @param conn Shared pointer to the SQLite connection
 */
TransactionGuard::TransactionGuard(std::shared_ptr<SQLiteConnection> conn,
                                   std::recursive_mutex &writerMutex)
    : m_conn(conn), m_writerLock(writerMutex), m_committed(false) {
  // Every TransactionGuard caller mutates state. Reserving the single WAL
  // writer up front lets SQLite's busy timeout serialize burst workers instead
  // of failing a deferred read transaction while it upgrades to a writer.
  SQLiteStatement stmt(m_conn->get(), "BEGIN IMMEDIATE TRANSACTION;");
  stmt.step();
}
/**
 * @brief TransactionGuard destructor: rolls back the transaction if not
 * committed
 */
TransactionGuard::~TransactionGuard() noexcept {
  if (!m_committed) {
    try {
      rollback();
    } catch (const std::exception &ex) {
      Logger::getInstance().error(
          "Database", "Rollback in TransactionGuard destructor failed: " +
                          std::string(ex.what()));
    } catch (...) {
      Logger::getInstance().error(
          "Database",
          "Rollback in TransactionGuard destructor failed with unknown error.");
    }
  }
}
/**
 * @brief Commits the active transaction
 */
void TransactionGuard::commit() {
  SQLiteStatement stmt(m_conn->get(), "COMMIT;");
  stmt.step();
  m_committed = true;
}
/**
 * @brief Rolls back the active transaction
 */
void TransactionGuard::rollback() {
  SQLiteStatement stmt(m_conn->get(), "ROLLBACK;");
  stmt.step();
  m_committed = true;
}
/**
 * @brief Constructs a DatabaseException and logs it
 * @param message Error message
 */
DatabaseException::DatabaseException(const std::string &message)
    : std::runtime_error(message), m_errorCode(0) {
  Logger::getInstance().error("DatabaseException", message);
}
/**
 * @brief Constructs a DatabaseException with error code and logs it
 * @param message Error message
 * @param errorCode Error code associated with the exception
 */
DatabaseException::DatabaseException(const std::string &message, int errorCode)
    : std::runtime_error(message), m_errorCode(errorCode) {
  Logger::getInstance().error("DatabaseException",
                              message +
                                  " Error code: " + std::to_string(errorCode));
}

/**
 * @brief Retrieves the error code
 * @return Integer representing the error code
 */
int DatabaseException::getErrorCode() const { return m_errorCode; }
/**
 * @brief Opens a connection to the SQLite database
 * @param dbPath Path to the SQLite database file
 * @throws DatabaseException if connection fails
 */
SQLiteConnection::SQLiteConnection(const std::string &dbPath) : m_db(nullptr) {
  if (sqlite3_open(dbPath.c_str(), &m_db) != SQLITE_OK) {
    std::string errorMsg = sqlite3_errmsg(m_db);
    sqlite3_close(m_db);
    m_db = nullptr;
    throw DatabaseException("Failed to open database: " + errorMsg);
  }

  sqlite3_busy_timeout(m_db, 5000);
  try {
    transferudt::sqlite::exec(m_db, "PRAGMA synchronous=FULL;");
  } catch (...) {
    sqlite3_close(m_db);
    m_db = nullptr;
    throw;
  }
}
/**
 * @brief Closes the SQLite database connection
 */
SQLiteConnection::~SQLiteConnection() {
  if (m_db) {
    sqlite3_close(m_db);
    m_db = nullptr;
  }
}
/**
 * @brief Returns the native SQLite database handle
 * @return sqlite3 pointer
 */
sqlite3 *SQLiteConnection::get() const { return m_db; }

/**
 * @brief Prepares an SQL statement for execution
 * @param db SQLite database handle
 * @param sql SQL statement to prepare
 * @throws DatabaseException if preparation fails
 */
SQLiteStatement::SQLiteStatement(sqlite3 *db, const std::string &sql)
    : m_stmt(nullptr) {
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &m_stmt, nullptr) != SQLITE_OK) {
    std::string errorMsg = sqlite3_errmsg(db);
    throw DatabaseException("Failed to prepare statement: " + errorMsg,
                            sqlite3_errcode(db));
  }
}
/**
 * @brief Finalizes the prepared statement
 */
SQLiteStatement::~SQLiteStatement() {
  if (m_stmt) {
    sqlite3_finalize(m_stmt);
    m_stmt = nullptr;
  }
}
/**
 * @brief Binds a text parameter to the prepared statement
 * @param index Index of the parameter (1-based)
 * @param text Text value to bind
 * @throws DatabaseException if binding fails
 */
void SQLiteStatement::bindText(int index, const std::string &text) {
  if (sqlite3_bind_text(m_stmt, index, text.c_str(), -1, SQLITE_TRANSIENT) !=
      SQLITE_OK) {
    throw DatabaseException("Failed to bind text parameter at index " +
                            std::to_string(index));
  }
}
/**
 * Binds a Unicode text parameter to the prepared statement.
 *
 * @param index Index of the parameter (1-based)
 * @param text  Unicode text value to bind
 *
 * @throws DatabaseException if binding fails
 */
void SQLiteStatement::bindText16(int index, const std::wstring &text) {
  if (sqlite3_bind_text16(m_stmt, index, text.c_str(), -1, SQLITE_TRANSIENT) !=
      SQLITE_OK) {
    throw DatabaseException("Failed to bind text parameter at index " +
                            std::to_string(index));
  }
}
/**
 * @brief Binds an integer parameter to the prepared statement
 * @param index Index of the parameter (1-based)
 * @param value Integer value to bind
 * @throws DatabaseException if binding fails
 */
void SQLiteStatement::bindInt(int index, int value) {
  if (sqlite3_bind_int(m_stmt, index, value) != SQLITE_OK) {
    throw DatabaseException("Failed to bind int parameter at index " +
                            std::to_string(index));
  }
}

void SQLiteStatement::bindInt64(int index, int64_t value) {
  if (sqlite3_bind_int64(m_stmt, index, value) != SQLITE_OK) {
    throw DatabaseException("Failed to bind int64 parameter at index " +
                            std::to_string(index));
  }
}
/**
 * @brief Executes the prepared statement
 * @return true if a row is returned, false if no more rows are available
 * @throws DatabaseException if execution fails
 */
bool SQLiteStatement::step() {
  int result = sqlite3_step(m_stmt);
  if (result == SQLITE_ROW || result == SQLITE_DONE) {
    return result == SQLITE_ROW;
  } else {
    throw DatabaseException("Statement execution failed", result);
  }
}
/**
 * @brief Retrieves a text value from the specified column
 * @param column Index of the column (0-based)
 * @return Text value from the column
 */
std::string SQLiteStatement::getText(int column) const {
  const char *text =
      reinterpret_cast<const char *>(sqlite3_column_text(m_stmt, column));
  return text ? std::string(text) : std::string();
}
/**
 * Retrieves a text value from the specified column as a wide string.
 *
 * @param column Index of the column (0-based)
 *
 * @return Text value from the column as a wide string
 */
std::wstring SQLiteStatement::getText16(int column) const {
  const wchar_t *text =
      reinterpret_cast<const wchar_t *>(sqlite3_column_text16(m_stmt, column));
  return text ? std::wstring(text) : std::wstring();
}
/**
 * @brief Retrieves an integer value from the specified column
 * @param column Index of the column (0-based)
 * @return Integer value from the column
 */
int SQLiteStatement::getInt(int column) const {
  return sqlite3_column_int(m_stmt, column);
}

int64_t SQLiteStatement::getInt64(int column) const {
  return sqlite3_column_int64(m_stmt, column);
}

/**
 * @brief Database constructor: initializes the database and creates necessary
 * tables
 * @param dbPath Path to the SQLite database file
 * @throws DatabaseException if initialization fails
 */
Database::Database(const std::string dbPath) : m_dbPath(dbPath) {
  static bool sqlite_configured = false;
  if (!sqlite_configured) {
    int sqlite_config_result = sqlite3_config(SQLITE_CONFIG_SERIALIZED);
    if (sqlite_config_result != SQLITE_OK) {
      Logger::getInstance().error(
          "Database::Database",
          "Failed to configure SQLite threading mode! Code: " +
              std::to_string(sqlite_config_result));
      throw DatabaseException("Failed to configure SQLite threading mode.");
    }
    sqlite_configured = true;
    Logger::getInstance().info(
        "Database::Database",
        "SQLite threading mode configured to SERIALIZED.");
  }

  std::filesystem::path dbFilePath(m_dbPath);
  if (!dbFilePath.parent_path().empty()) {
    std::filesystem::create_directories(dbFilePath.parent_path());
  }

  try {
    auto conn = getConnection();

    char *errMsg = nullptr;
    if (sqlite3_exec(conn->get(), "PRAGMA journal_mode=WAL;", nullptr, nullptr,
                     &errMsg) != SQLITE_OK) {
      std::string err = errMsg ? errMsg : "Unknown error";
      if (errMsg)
        sqlite3_free(errMsg);
      Logger::getInstance().error("Database::Database",
                                  "Failed to set WAL mode: " + err);
    }

    if (sqlite3_exec(conn->get(), "PRAGMA synchronous=FULL;", nullptr, nullptr,
                     &errMsg) != SQLITE_OK) {
      std::string err = errMsg ? errMsg : "Unknown error";
      if (errMsg)
        sqlite3_free(errMsg);
      Logger::getInstance().error("Database::Database",
                                  "Failed to set synchronous=FULL: " + err);
    }

    auto migration = transferudt::sqlite::prepareMigration(
        conn->get(), dbFilePath, "Agent", 1,
        transferudt::sqlite::kAgentApplicationId,
        validateAgentLegacyFingerprint);
    if (migration.backupPath) {
      Logger::getInstance().info(
          "Database::Database",
          "Created pre-migration backup: " + migration.backupPath->string());
    }

    if (migration.fromVersion == 1) {
      // A current schema must validate before any idempotent startup SQL can
      // accidentally repair or reinterpret a foreign/corrupt database.
      validateAgentSchema(conn->get());
    }

    std::string sql = R"(
            CREATE TABLE IF NOT EXISTS chunks (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                filename TEXT NOT NULL,
                chunk_number INTEGER NOT NULL,
                total_chunk INTEGER DEFAULT 0,
                hash TEXT NOT NULL,
                file_path TEXT NOT NULL,
                file_size INTEGER DEFAULT 0,
                chunk_size INTEGER DEFAULT 0,
                status TEXT CHECK(status IN ('pending', 'success', 'failed' ,'processed', 'abandoned')) DEFAULT 'pending',
                retries INTEGER DEFAULT 0,
                transfer_id TEXT NOT NULL DEFAULT '',
                created_at DATETIME DEFAULT CURRENT_TIMESTAMP
            );
        )";

    SQLiteStatement stmt(conn->get(), sql);
    stmt.step();

    transferudt::sqlite::addColumnIfMissing(
        conn->get(), "chunks", "chunk_offset", "INTEGER DEFAULT 0");
    transferudt::sqlite::addColumnIfMissing(
        conn->get(), "chunks", "transfer_id", "TEXT NOT NULL DEFAULT ''");

    SQLiteStatement stmtDropOldIndex(
        conn->get(), "DROP INDEX IF EXISTS idx_chunks_file_chunk;");
    stmtDropOldIndex.step();

    std::string sqlIndexFileChunk = R"(
            CREATE UNIQUE INDEX IF NOT EXISTS idx_chunks_file_chunk ON chunks (file_path, chunk_number);
        )";
    SQLiteStatement stmtIndexFileChunk(conn->get(), sqlIndexFileChunk);
    stmtIndexFileChunk.step();

    std::string sqlIndexStatusRetries = R"(
            CREATE INDEX IF NOT EXISTS idx_chunks_status_retries ON chunks (status, retries);
        )";
    SQLiteStatement stmtIndexStatusRetries(conn->get(), sqlIndexStatusRetries);
    stmtIndexStatusRetries.step();

    std::string sqlProcessedFiles = R"(
            CREATE TABLE IF NOT EXISTS processed_files (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            filename TEXT NOT NULL,
            file_path TEXT NOT NULL UNIQUE,
            status TEXT CHECK(status IN ('processing', 'processed', 'failed')) DEFAULT 'processing',
            processed_at DATETIME DEFAULT CURRENT_TIMESTAMP);
        )";

    SQLiteStatement stmtProcessedFiles(conn->get(), sqlProcessedFiles);
    stmtProcessedFiles.step();

    transferudt::sqlite::addColumnIfMissing(
        conn->get(), "processed_files", "file_size", "INTEGER DEFAULT 0");
    transferudt::sqlite::addColumnIfMissing(
        conn->get(), "processed_files", "last_write_time_ns",
        "INTEGER DEFAULT 0");
    transferudt::sqlite::addColumnIfMissing(
        conn->get(), "processed_files", "content_hash", "TEXT DEFAULT ''");

    // Also create an index to speed up lookups.
    std::string sqlProcessedFilesIndex = R"(
            CREATE INDEX IF NOT EXISTS idx_processed_files_filename ON processed_files (filename);
        )";
    SQLiteStatement stmtProcessedFilesIndex(conn->get(),
                                            sqlProcessedFilesIndex);
    stmtProcessedFilesIndex.step();

    std::string sqlFailedFiles = R"(
           CREATE TABLE IF NOT EXISTS permanentlyFailedFiles (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            file_path TEXT NOT NULL UNIQUE,
            reason TEXT,
            timestamp DATETIME DEFAULT CURRENT_TIMESTAMP
);
        )";

    SQLiteStatement stmtFailedFiles(conn->get(), sqlFailedFiles);
    stmtFailedFiles.step();

    // Also create an index to speed up lookups.
    std::string sqlFailedFilesIndex = R"(
            CREATE INDEX IF NOT EXISTS idx_failed_files_filename ON permanentlyFailedFiles (file_path);
        )";

    SQLiteStatement stmtFailedFilesIndex(conn->get(), sqlFailedFilesIndex);
    stmtFailedFilesIndex.step();

    std::string sqlErrors = R"(
            CREATE TABLE IF NOT EXISTS error_logs (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                error_message TEXT NOT NULL,
                error_code INTEGER DEFAULT 0,
                severity TEXT DEFAULT 'ERROR',
                stack_trace TEXT,
                created_at DATETIME DEFAULT CURRENT_TIMESTAMP
            );
        )";

    SQLiteStatement stmtErrors(conn->get(), sqlErrors);
    stmtErrors.step();

    SQLiteStatement stmtBackfillTransferIds(
        conn->get(),
        "UPDATE chunks SET transfer_id = COALESCE((SELECT content_hash FROM "
        "processed_files WHERE processed_files.file_path = chunks.file_path), "
        "'') WHERE transfer_id = ''; ");
    stmtBackfillTransferIds.step();

    // No process can still own these rows after startup. Retrying them through
    // the normal failed-file path rebuilds chunks that were not yet persisted
    // when the previous process stopped.
    SQLiteStatement stmtRecoverInterrupted(
        conn->get(),
        "UPDATE processed_files SET status = 'failed' WHERE status = "
        "'processing';");
    stmtRecoverInterrupted.step();

    transferudt::sqlite::setApplicationId(
        conn->get(), transferudt::sqlite::kAgentApplicationId);
    transferudt::sqlite::setUserVersion(conn->get(), 1);
#ifdef TRANSFERUDT_TESTING
    if (failMigrationAfterDdlForTesting) {
      throw transferudt::sqlite::MigrationError(
          "Injected Agent migration failure after DDL.");
    }
#endif
    transferudt::sqlite::validateAfterMigration(
        conn->get(), "Agent", 1, transferudt::sqlite::kAgentApplicationId);
    validateAgentSchema(conn->get());
    migration.commit();
    Logger::getInstance().info(
        "Database::Database",
        "Database initialized successfully with WAL mode.");
  } catch (const std::exception &e) {
    throw DatabaseException("Failed to initialize database: " +
                            std::string(e.what()));
  } catch (...) {
    throw DatabaseException("Failed to initialize database: Unknown error");
  }
}
/**
 * @brief Database destructor: cleans up the database instance
 */
Database::~Database() {}

/**
 * @brief Retrieves the singleton instance of the Database class
 * @return Reference to the Database instance
 * @throws DatabaseException if the instance is not initialized
 */
Database &Database::getInstance() {
  if (!instance)
    throw DatabaseException(
        "Database not initialized. Call initialize() first.");
  return *instance;
}
/**
 * @brief Initializes the singleton instance of the Database class
 * @param dbPath Path to the SQLite database file
 */
void Database::initialize(const std::string &dbPath) {
  if (instance) {
    if (!dbPath.empty() && dbPath != instance->m_dbPath) {
      Logger::getInstance().warning(
          "Database::initialize",
          "Database is already initialized with path '" + instance->m_dbPath +
              "'. Ignoring reinitialization request for '" + dbPath + "'.");
    }
    return;
  }

  if (dbPath.empty()) {
    throw DatabaseException(
        "Database path cannot be empty on first initialize().");
  }

  std::call_once(initFlag, [&]() { instance.reset(new Database(dbPath)); });
}
/**
 * @brief Sets the database path
 * @param path Path to the SQLite database file
 */
std::shared_ptr<SQLiteConnection> Database::getConnection() {
  thread_local static std::shared_ptr<SQLiteConnection> thread_conn = nullptr;
  thread_local static const Database *thread_conn_owner = nullptr;
  thread_local static std::string thread_conn_path;

  // Test and maintenance instances can be destroyed and later allocated at the
  // same address. Include the path in the cache identity so pointer reuse can
  // never retain a connection to a different database.
  if (!thread_conn || thread_conn_owner != this || thread_conn_path != m_dbPath) {
    try {
      thread_conn = std::make_shared<SQLiteConnection>(m_dbPath);
      thread_conn_owner = this;
      thread_conn_path = m_dbPath;
    } catch (const DatabaseException &e) {
      Logger::getInstance().critical(
          "Database::getConnection",
          "Failed to create thread-local DB connection: " +
              std::string(e.what()));
      throw DatabaseException("Failed to create thread-local DB connection: " +
                              std::string(e.what()));
    }
  }
  return thread_conn;
}
/**
 * @brief Inserts a chunk into the database
 * @param filename Name of the file
 * @param chunkNumber Number of the chunk
 * @param totalChunk Total number of chunks
 * @param hash Hash of the chunk
 * @param filePath Path to the file
 */

size_t Database::repairLegacyFilePaths(const std::vector<std::string>& watchedRoots) {
  std::lock_guard<std::recursive_mutex> lock(m_writeMutex);
  auto conn = getConnection();
  std::vector<fs::path> legacy;
  {
    SQLiteStatement rows(conn->get(),
        "SELECT file_path FROM chunks WHERE status IN ('pending','failed') "
        "UNION SELECT file_path FROM processed_files WHERE status = 'failed';");
    while (rows.step()) {
      fs::path path(rows.getText16(0));
      if (!path.empty() && !path.has_parent_path() && !path.has_root_path()) legacy.push_back(path);
    }
  }
  size_t repaired = 0;
  bool backedUp = false;
  for (const auto& oldPath : legacy) {
    std::set<std::wstring> candidates;
    fs::path resolved;
    for (const auto& root : watchedRoots) {
      const fs::path candidate = fs::absolute(transferudt::pathFromUtf8(root) / oldPath).lexically_normal();
      std::string directory;
      if (WatchedPathMapper::TryBuildRelativeDirectory(candidate, watchedRoots, directory)) {
        auto key = candidate.wstring();
        for (auto& ch : key) ch = static_cast<wchar_t>(std::towlower(ch));
        candidates.insert(key);
        resolved = candidate;
      }
    }
    if (candidates.size() != 1) continue;
    SQLiteStatement collision(conn->get(),
        "SELECT (SELECT COUNT(*) FROM chunks WHERE file_path = ? COLLATE NOCASE) + "
        "(SELECT COUNT(*) FROM processed_files WHERE file_path = ? COLLATE NOCASE) + "
        "(SELECT COUNT(*) FROM permanentlyFailedFiles WHERE file_path = ? COLLATE NOCASE);");
    for (int i = 1; i <= 3; ++i) collision.bindText16(i, resolved.wstring());
    if (!collision.step() || collision.getInt(0) != 0) continue;
    if (!backedUp) {
      const auto backup = transferudt::sqlite::createValidatedBackup(
          conn->get(), transferudt::pathFromUtf8(m_dbPath), "Agent-path-repair", 1, 1);
      Logger::getInstance().info("Database", "Validated pre-repair backup: " + backup.string());
      backedUp = true;
    }
    TransactionGuard transaction(conn, m_writeMutex);
    for (const char* table : {"chunks", "processed_files", "permanentlyFailedFiles"}) {
      SQLiteStatement update(conn->get(), std::string("UPDATE ") + table + " SET file_path = ? WHERE file_path = ?;");
      update.bindText16(1, resolved.wstring()); update.bindText16(2, oldPath.wstring()); update.step();
    }
    SQLiteStatement audit(conn->get(),
        "INSERT INTO error_logs (error_message,severity) VALUES (?,'INFO');");
    audit.bindText(1, "Legacy path repaired without deleting history: " + transferudt::pathToUtf8(oldPath) + " -> " + transferudt::pathToUtf8(resolved));
    audit.step();
    transaction.commit();
    ++repaired;
  }
  return repaired;
}
