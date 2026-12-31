#include "Database.h"
#include "../TransferCore/PathEncoding.h"

bool Database::isFileFullyProcessed(const fs::path &filename_path) {
  auto conn = getConnection();
  std::string sql_check_processed =
      "SELECT COUNT(*) FROM processed_files WHERE file_path = ? and status = "
      "'processed'";
  try {
    SQLiteStatement stmt(conn->get(), sql_check_processed);
    stmt.bindText16(1, filename_path.wstring());
    if (stmt.step() && stmt.getInt(0) > 0) {
      return true; // Encontrado na tabela de processados, entï¿½o estï¿½
                   // completo.
    }
  } catch (const std::exception &e) {
    logError("Failed to check processed_files table for " +
             transferudt::pathToUtf8(filename_path) + ": " +
                 std::string(e.what()));
  }

  // SQL: reads expected total chunk count and processed chunk count.
  std::string sql = R"(
        SELECT
            COALESCE(MAX(total_chunk), 0),
            COALESCE(SUM(CASE WHEN status = 'success' THEN 1 ELSE 0 END), 0)
        FROM chunks
        WHERE file_path = ?;
    )";

  std::string filenameStr = transferudt::pathToUtf8(filename_path);

  try {
    SQLiteStatement stmt(conn->get(), sql);
    stmt.bindText16(1, filename_path.wstring());

    if (stmt.step()) {
      int total_chunks = stmt.getInt(0);
      int success_chunks = stmt.getInt(1);

      // If total_chunks is 0, the file was never started.
      // Or it has no chunk records, so it is not fully processed.
      // If total_chunks > 0, verify that all chunks are marked success.
      if (total_chunks > 0 && total_chunks == success_chunks) {
        return true; // Sim, estï¿½ totalmente processado!
      }
    }
  } catch (const std::exception &e) {
    logError("Failed to check if file is fully processed (" + filenameStr +
             "): " + std::string(e.what()));
    return false;
  }
  return false;
}

bool Database::markFileAsProcessingIfChanged(const fs::path &filePath,
                                             int64_t fileSize,
                                             int64_t lastWriteTime,
                                             const std::string &contentHash) {
  auto conn = getConnection();
  auto local_tx = std::make_unique<TransactionGuard>(conn, m_writeMutex);

  try {
    std::string sql_select =
        "SELECT status, file_size, last_write_time_ns, content_hash "
        "FROM processed_files WHERE file_path = ? LIMIT 1;";
    SQLiteStatement stmt_select(conn->get(), sql_select);
    stmt_select.bindText16(1, filePath.wstring());

    if (stmt_select.step()) {
      const std::string status = stmt_select.getText(0);
      const int64_t storedSize = stmt_select.getInt64(1);
      const int64_t storedLastWrite = stmt_select.getInt64(2);
      const std::string storedHash = stmt_select.getText(3);
      const bool sameFingerprint = storedSize == fileSize &&
                                   storedLastWrite == lastWriteTime &&
                                   storedHash == contentHash;
      if ((status == "processed" || status == "processing") &&
          sameFingerprint) {
        if (local_tx) {
          local_tx->commit();
        }
        return false;
      }
    }

    std::string sql_insert =
        "INSERT OR IGNORE INTO processed_files "
        "(filename, file_path, status, file_size, last_write_time_ns, "
        "content_hash) VALUES (?, ?, 'processing', ?, ?, ?);";
    SQLiteStatement stmt_insert(conn->get(), sql_insert);
    stmt_insert.bindText16(1, filePath.filename().wstring());
    stmt_insert.bindText16(2, filePath.wstring());
    stmt_insert.bindInt64(3, fileSize);
    stmt_insert.bindInt64(4, lastWriteTime);
    stmt_insert.bindText(5, contentHash);
    stmt_insert.step();

    std::string sql_update =
        "UPDATE processed_files SET status = 'processing', file_size = ?, "
        "last_write_time_ns = ?, content_hash = ? WHERE file_path = ?;";
    SQLiteStatement stmt_update(conn->get(), sql_update);
    stmt_update.bindInt64(1, fileSize);
    stmt_update.bindInt64(2, lastWriteTime);
    stmt_update.bindText(3, contentHash);
    stmt_update.bindText16(4, filePath.wstring());
    stmt_update.step();

    if (local_tx) {
      local_tx->commit();
    }
    return true;
  } catch (const std::exception &e) {
    if (local_tx) {
      local_tx->rollback();
    }
    logError("Failed to mark changed file as processing for " +
             transferudt::pathToUtf8(filePath) + ": " +
                 std::string(e.what()));
    throw;
  }
}

/**
 * Checks if a file is currently being processed in the database.
 *
 * @param filename_path The path of the file to check.
 *
 * @return true if the file is being processed, false otherwise.
 *
 * @throws std::exception if there is an error checking the processed_files
 * table.
 */
bool Database::isFileProcessing(const fs::path &filename_path) {
  auto conn = getConnection();
  std::string sql_check_processed =
      "SELECT COUNT(*) FROM processed_files WHERE file_path = ? AND status = "
      "'processing';";
  try {
    SQLiteStatement stmt(conn->get(), sql_check_processed);
    stmt.bindText16(1, filename_path.wstring());
    if (stmt.step() && stmt.getInt(0) > 0) {
      return true; // Encontrado na tabela de processados com status =
                   // 'processing', entï¿½o estï¿½ sendo processado.
    }
  } catch (const std::exception &e) {
    logError("Failed to check processed_files table for " +
             transferudt::pathToUtf8(filename_path) + ": " +
                 std::string(e.what()));
  }

  return false;
}

/**
 * Marks chunks in the database as abandoned if their status is 'pending' or
 * 'failed' and their retry count is greater than or equal to the specified
 * maximum total retries.
 *
 * @param maxTotalRetries The maximum total retries for a chunk to be considered
 * abandoned.
 *
 * @return None
 *
 * @throws DatabaseException If an error occurs while marking chunks as
 * abandoned.
 */
void Database::markChunksAsAbandoned(int maxTotalRetries) {
  auto conn = getConnection();
  auto local_tx = std::make_unique<TransactionGuard>(conn, m_writeMutex);
  std::string sql = "UPDATE chunks SET status = 'abandoned' WHERE status IN "
                    "('pending', 'failed') AND retries >= ?;";

  try {
    SQLiteStatement stmt(conn->get(), sql);
    stmt.bindInt(1, maxTotalRetries);
    stmt.step();
    if (local_tx) {
      local_tx->commit();
    }
    Logger::getInstance().info("Database", "Marked chunks with retries >= " +
                                               std::to_string(maxTotalRetries) +
                                               " as abandoned.");
  } catch (const std::exception &e) {
    if (local_tx) {
      local_tx->rollback();
    }
    logError("Failed to mark chunks as abandoned: " + std::string(e.what()));
    throw DatabaseException("Failed to mark chunks as abandoned: " +
                            std::string(e.what()));
  }
}
/**
 * @brief Adds a processed file to the database and cleans up associated chunks
 * @param filename Name of the file
 * @param filesize Size of the file
 * @param filePath Path to the file
 */
void Database::addProcessedFileAndCleanupChunks(const fs::path &filePath,
                                                int64_t fileSize,
                                                int64_t lastWriteTime,
                                                const std::string &contentHash) {
  auto conn = getConnection();
  auto local_tx = std::make_unique<TransactionGuard>(conn, m_writeMutex);

  try {
    const bool hasFingerprint =
        fileSize >= 0 && lastWriteTime >= 0 && !contentHash.empty();

    // 1. Ensure a processed_files row exists for this file.
    std::string sql_insert =
        "INSERT OR IGNORE INTO processed_files "
        "(filename, file_path, status, file_size, last_write_time_ns, "
        "content_hash) VALUES (?, ?, 'processed', ?, ?, ?);";
    SQLiteStatement stmt_insert(conn->get(), sql_insert);
    stmt_insert.bindText16(1, filePath.filename().wstring());
    stmt_insert.bindText16(2, filePath.wstring());
    stmt_insert.bindInt64(3, hasFingerprint ? fileSize : 0);
    stmt_insert.bindInt64(4, hasFingerprint ? lastWriteTime : 0);
    stmt_insert.bindText(5, hasFingerprint ? contentHash : "");
    stmt_insert.step();

    // 2. Update status to processed if the row already existed with another
    // status.
    if (hasFingerprint) {
      std::string sql_update =
          "UPDATE processed_files SET status = 'processed', file_size = ?, "
          "last_write_time_ns = ?, content_hash = ?, "
          "processed_at = strftime('%Y-%m-%dT%H:%M:%fZ', 'now') "
          "WHERE file_path = ?;";
      SQLiteStatement stmt_update(conn->get(), sql_update);
      stmt_update.bindInt64(1, fileSize);
      stmt_update.bindInt64(2, lastWriteTime);
      stmt_update.bindText(3, contentHash);
      stmt_update.bindText16(4, filePath.wstring());
      stmt_update.step();
    } else {
      std::string sql_update =
          "UPDATE processed_files SET status = 'processed', "
          "processed_at = strftime('%Y-%m-%dT%H:%M:%fZ', 'now') "
          "WHERE file_path = ?;";
      SQLiteStatement stmt_update(conn->get(), sql_update);
      stmt_update.bindText16(1, filePath.wstring());
      stmt_update.step();
    }

    // 3. Remove all chunks associated with this file from chunks table.
    std::string sql_delete = "DELETE FROM chunks WHERE file_path = ?;";
    SQLiteStatement stmt_delete(conn->get(), sql_delete);
    stmt_delete.bindText16(1, filePath.wstring());
    stmt_delete.step();

    // 4. Commit transaction when every step succeeds.
    if (local_tx) {
      local_tx->commit();
    }
    Logger::getInstance().info(
        "Database", "Cleaned up chunks for successfully processed file: " +
                        transferudt::pathToUtf8(filePath));

  } catch (const std::exception &e) {
    if (local_tx) {
      local_tx->rollback();
    }
    logError("Failed during file processing cleanup for " +
             transferudt::pathToUtf8(filePath) + ": " +
                 std::string(e.what()));
    throw; // Re-lanï¿½a a exceï¿½ï¿½o para que o chamador saiba que algo deu
           // errado
  }
}
/**
 * Marks a file as processing in the database.
 *
 * @param filePath The path of the file to be marked as processing.
 *
 * @throws std::exception If an error occurs during the file processing.
 */
void Database::markFileAsProcessing(const fs::path &filePath) {
  auto conn = getConnection();
  auto local_tx = std::make_unique<TransactionGuard>(conn, m_writeMutex);

  try {
    // 1. Insert the record in the processed_files table.
    std::string sql_insert = "INSERT OR IGNORE INTO processed_files (filename, "
                             "file_path, status) VALUES (?, ?, ?);";
    SQLiteStatement stmt_insert(conn->get(), sql_insert);
    stmt_insert.bindText16(1, filePath.filename().wstring());
    stmt_insert.bindText16(2, filePath.wstring());
    stmt_insert.bindText(3, "processing");
    stmt_insert.step();

    std::string sql_update =
        "UPDATE processed_files SET status = 'processing' WHERE file_path = ?;";
    SQLiteStatement stmt_update(conn->get(), sql_update);
    stmt_update.bindText16(1, filePath.wstring());
    stmt_update.step();

    // 3. Commit transaction when every step succeeds.
    if (local_tx) {
      local_tx->commit();
    }
  } catch (const std::exception &e) {
    if (local_tx) {
      local_tx->rollback();
    }
    logError("Failed during file processing for " +
                 transferudt::pathToUtf8(filePath) + ": " +
             std::string(e.what()));
    throw; // Re-lanï¿½a a exceï¿½ï¿½o para que o chamador saiba que algo deu
           // errado
  }
}
/**
 * Marks a file as failed in the database.
 *
 * @param filePath The path of the file to mark as failed.
 *
 * @throws std::exception If an error occurs during the file processing.
 */
void Database::markFileAsFailed(const fs::path &filePath) {
  auto conn = getConnection();
  auto local_tx = std::make_unique<TransactionGuard>(conn, m_writeMutex);

  try {
    std::string sql_insert = "INSERT OR IGNORE INTO processed_files (filename, "
                             "file_path, status) VALUES (?, ?, 'failed');";
    SQLiteStatement stmt_insert(conn->get(), sql_insert);
    stmt_insert.bindText16(1, filePath.filename().wstring());
    stmt_insert.bindText16(2, filePath.wstring());
    stmt_insert.step();

    std::string sql_update =
        "UPDATE processed_files SET status = 'failed' WHERE file_path = ?;";
    SQLiteStatement stmt_update(conn->get(), sql_update);
    stmt_update.bindText16(1, filePath.wstring());
    stmt_update.step();

    // 3. Commit transaction when every step succeeds.
    if (local_tx) {
      local_tx->commit();
    }
  } catch (const std::exception &e) {
    if (local_tx) {
      local_tx->rollback();
    }
    logError("Failed during file processing for " +
                 transferudt::pathToUtf8(filePath) + ": " +
             std::string(e.what()));
    throw; // Re-lanï¿½a a exceï¿½ï¿½o para que o chamador saiba que algo deu
           // errado
  }
}
/**
 * Retrieves a list of files that have failed processing.
 *
 * @return A vector of file paths that have failed processing.
 *
 * @throws DatabaseException if there was an error retrieving the list of failed
 * files.
 */
std::vector<fs::path> Database::getFailedFiles() {
  std::vector<fs::path> files;
  auto conn = getConnection();

  // SQL groups by file name and checks whether total chunk count
  // matches chunk count with success status.
  std::string sql = R"(
        SELECT  file_path
        FROM processed_files
		WHERE status = 'failed' and file_path not in (select file_path from permanentlyFailedFiles);

    )";

  try {
    SQLiteStatement stmt(conn->get(), sql);
    while (stmt.step()) {
      files.push_back(stmt.getText16(0));
    }
  } catch (const std::exception &e) {
    logError("Failed to get a list of failed files: " + std::string(e.what()));
    // Return empty list if query fails.
  }
  return files;
}
/**
 * @brief Retrieves a list of files that have been fully sent (all chunks are
 * 'success')
 * @return Vector of file paths that are fully sent
 */
std::vector<fs::path> Database::getFullySentFiles() {
  std::vector<fs::path> files;
  auto conn = getConnection();

  // SQL groups by file name and checks whether total chunk count
  // matches chunk count with success status.
  std::string sql = R"(
        SELECT  file_path,
                COALESCE(MAX(total_chunk), 0),
                COALESCE(COUNT(*), 0)
        FROM chunks
        GROUP BY file_path
        HAVING SUM(CASE WHEN status != 'success' THEN 1 ELSE 0 END) = 0;
    )";

  try {
    SQLiteStatement stmt(conn->get(), sql);
    while (stmt.step()) {
      if (stmt.getInt(2) == stmt.getInt(1)) {
        files.push_back(stmt.getText16(0));
      }
    }
  } catch (const std::exception &e) {
    logError("Failed to get a list of fully sent files: " +
             std::string(e.what()));
    // Return empty list if query fails.
  }
  return files;
}
/**
 * Logs a permanently failed file in the database and updates the status of the
 * file and its associated chunks.
 *
 * @param filePath The path of the file that failed permanently.
 * @param reason The reason for the file failure.
 *
 * @throws DatabaseException If there was an error logging the permanently
 * failed file.
 */
void Database::logPermanentlyFailedFile(const fs::path &filePath,
                                        const std::string &reason) {

  auto conn = getConnection();
  auto local_tx = std::make_unique<TransactionGuard>(conn, m_writeMutex);

  try {

    std::string sql = "INSERT OR IGNORE INTO permanentlyFailedFiles "
                      "(file_path, reason) VALUES (?, ?);";
    SQLiteStatement stmt(conn->get(), sql);
    stmt.bindText16(1, filePath.wstring());
    stmt.bindText(2, reason);
    stmt.step();

    std::string sql_insert =
        "UPDATE processed_files SET status = 'failed' WHERE file_path = ?;";
    SQLiteStatement stmt_insert(conn->get(), sql_insert);
    stmt_insert.bindText16(1, filePath.wstring());
    stmt_insert.step();

    // Retain failed-transfer metadata and retry history for diagnosis/recovery.
    std::string sql_delete = "UPDATE chunks SET status = 'abandoned' WHERE file_path = ?;";
    SQLiteStatement stmt_delete(conn->get(), sql_delete);
    stmt_delete.bindText16(1, filePath.wstring());
    stmt_delete.step();

    if (local_tx) {
      local_tx->commit();
    }

    Logger::info("Database", "File '{}' registered as permanent failure.",
                 filePath.string());
  } catch (const DatabaseException &dbEx) {
    // If final DB logging also fails, fallback to file logger as last resort.
    if (local_tx) {
      local_tx->rollback();
    }
    logError("Failed to log permanently failed file: " + filePath.string() +
                 " reason: " + reason,
             0, "critical", dbEx.what());
    throw DatabaseException("Failed to log permanently failed file: " +
                                filePath.string() + " reason: " + reason,
                            dbEx.getErrorCode());
  }
}

/**
 * @brief Logs an error message to the database
 * @param errorMessage Error message to log
 * @param errorCode Error code associated with the error
 * @param severity Severity level of the error
 * @param stackTrace Stack trace of the error
 */
void Database::logError(const std::string &errorMessage, int errorCode,
                        const std::string &severity,
                        const std::string &stackTrace) {
  std::lock_guard<std::recursive_mutex> writerLock(m_writeMutex);
  auto conn = getConnection();

  try {
    std::string sql = "INSERT INTO error_logs (error_message, error_code, "
                      "severity, stack_trace) VALUES (?, ?, ?, ?);";
    SQLiteStatement stmt(conn->get(), sql);
    stmt.bindText(1, errorMessage);
    stmt.bindInt(2, errorCode);
    stmt.bindText(3, severity);
    stmt.bindText(4, stackTrace);
    stmt.step();
  } catch (const std::exception &e) {
    Logger::getInstance().error("Database::logError",
                                "Failed to log error to database: " +
                                    std::string(e.what()));
    Logger::getInstance().error(
        "Database::logError", "Original error: " + errorMessage +
                                  " (code: " + std::to_string(errorCode) + ")");
  }
}
