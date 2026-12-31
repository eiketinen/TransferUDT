#include "Database.h"
#include "../TransferCore/PathEncoding.h"

void Database::insertChunk(const fs::path &filename, int chunkNumber,
                           int totalChunk, int filesize, int chunksize,
                           const std::string &hash, const fs::path &filePath,
                           uint64_t chunkOffset,
                           const std::string &transferId) {
  auto conn = getConnection();
  auto local_tx = std::make_unique<TransactionGuard>(conn, m_writeMutex);

  std::string sql =
      "INSERT INTO chunks (filename, chunk_number, total_chunk, hash, "
      "file_path, file_size, chunk_size, chunk_offset, transfer_id) VALUES (?, "
      "?, ?, ?, ?, ?, ?, ?, ?);";

  try {
    SQLiteStatement stmt(conn->get(), sql);
    stmt.bindText16(1, filename.wstring());
    stmt.bindInt(2, chunkNumber);
    stmt.bindInt(3, totalChunk);
    stmt.bindText(4, hash);
    stmt.bindText16(5, filePath.wstring());
    stmt.bindInt(6, filesize);
    stmt.bindInt(7, chunksize);
    stmt.bindInt64(8, static_cast<int64_t>(chunkOffset));
    stmt.bindText(9, transferId);
    stmt.step();
    if (local_tx) {
      local_tx->commit();
    };
  } catch (const std::exception &e) {
    if (local_tx) {
      local_tx->rollback();
    }
    logError("Failed to insert chunk: " + std::string(e.what()));
    throw DatabaseException("Failed to insert chunk: " + std::string(e.what()));
  }
}
/**
 * Inserts a chunk into the database with the specified status.
 *
 * @param filename Name of the file
 * @param chunkNumber Number of the chunk
 * @param totalChunk Total number of chunks
 * @param filesize Size of the file
 * @param chunksize Size of the chunk
 * @param hash Hash of the chunk
 * @param filePath Path to the file
 * @param status Status of the chunk
 *
 * @throws DatabaseException If an error occurs while inserting the chunk into
 * the database
 */
void Database::insertChunk(const fs::path &filename, int chunkNumber,
                           int totalChunk, int filesize, int chunksize,
                           const std::string &hash, const fs::path &filePath,
                           const std::string &status, uint64_t chunkOffset,
                           const std::string &transferId) {
  auto conn = getConnection();
  auto local_tx = std::make_unique<TransactionGuard>(conn, m_writeMutex);

  std::string sql = "INSERT INTO chunks (filename, chunk_number, total_chunk, "
                    "hash, file_path, file_size, chunk_size, status, "
                    "chunk_offset, transfer_id) VALUES (?, ?, ?, ?, ?, ?, ?, "
                    "?, ?, ?);";

  try {
    SQLiteStatement stmt(conn->get(), sql);
    stmt.bindText16(1, filename.wstring());
    stmt.bindInt(2, chunkNumber);
    stmt.bindInt(3, totalChunk);
    stmt.bindText(4, hash);
    stmt.bindText16(5, filePath.wstring());
    stmt.bindInt(6, filesize);
    stmt.bindInt(7, chunksize);
    stmt.bindText(8, status);
    stmt.bindInt64(9, static_cast<int64_t>(chunkOffset));
    stmt.bindText(10, transferId);
    stmt.step();
    if (local_tx) {
      local_tx->commit();
    };
  } catch (const DatabaseException &db_ex) {
    if (local_tx) {
      local_tx->rollback();
    }
    logError("Failed to insert chunk: " + std::string(db_ex.what()),
             db_ex.getErrorCode());
    throw; // Relanï¿½a a exceï¿½ï¿½o original para que o FileProcessor possa
           // tratï¿½-la (com o rollback)
  } catch (const std::exception &e) {
    if (local_tx) {
      local_tx->rollback();
    }
    logError("Failed to insert chunk: " + std::string(e.what()));
    throw DatabaseException("Failed to insert chunk: " + std::string(e.what()));
  }
}
/**
 * @brief Retrieves pending chunks from the database
 * @return Vector of ChunkMetadata objects representing pending chunks
 */
std::vector<ChunkMetadata> Database::getPendingChunks(int beforeAbandoned) {
  std::vector<ChunkMetadata> chunks;
  auto conn = getConnection();
  std::string sql = "SELECT filename, chunk_number, total_chunk, chunk_size, "
                    "hash, file_path, retries, chunk_offset, transfer_id FROM chunks WHERE status in "
                    "('pending', 'failed') AND retries < ? ORDER BY id LIMIT 512;";

  try {
    SQLiteStatement stmt(conn->get(), sql);
    stmt.bindInt(1, beforeAbandoned);
    while (stmt.step()) {
      chunks.emplace_back(stmt.getText16(0), stmt.getInt(1), stmt.getInt(2),
                          stmt.getInt(3), stmt.getText(4), stmt.getText16(5),
                          stmt.getInt(6));
      chunks.back().setChunkOffset(static_cast<uint64_t>(stmt.getInt64(7)));
      chunks.back().setTransferId(stmt.getText(8));
    }
  } catch (const std::exception &e) {
    logError("Failed to get pending chunks: " + std::string(e.what()));
    throw DatabaseException("Failed to get pending chunks: " +
                            std::string(e.what()));
  }
  return chunks;
}

TransferMetricsSnapshot Database::getTransferMetrics() {
  auto conn = getConnection();
  const std::string sql = R"(
      SELECT
        (SELECT COUNT(DISTINCT file_path)
           FROM chunks
          WHERE status IN ('pending', 'failed')),
        (SELECT COUNT(*)
           FROM processed_files
          WHERE status = 'processed'),
        (SELECT COUNT(*)
           FROM processed_files
          WHERE status = 'failed'
            AND file_path NOT IN (SELECT file_path FROM permanentlyFailedFiles)),
        COALESCE(
          (SELECT strftime('%Y-%m-%dT%H:%M:%fZ', MAX(processed_at))
             FROM processed_files
            WHERE status = 'processed'),
          '');
  )";

  try {
    SQLiteStatement stmt(conn->get(), sql);
    if (stmt.step()) {
      return {stmt.getInt64(0), stmt.getInt64(1), stmt.getInt64(2),
              stmt.getText(3)};
    }
  } catch (const std::exception &e) {
    logError("Failed to get transfer metrics: " + std::string(e.what()));
    throw DatabaseException("Failed to get transfer metrics: " +
                            std::string(e.what()));
  }
  return {};
}
/**
 * @brief Updates the status of a chunk in the database
 * @param filename Name of the file
 * @param chunkNumber Number of the chunk
 * @param status New status of the chunk
 */
void Database::updateChunkStatus(const fs::path &filePath, int chunkNumber,
                                 const std::string &status) {
  auto conn = getConnection();
  auto local_tx = std::make_unique<TransactionGuard>(conn, m_writeMutex);
  std::string sql =
      "UPDATE chunks SET status = ? WHERE file_path = ? AND chunk_number = ?;";

  try {
    SQLiteStatement stmt(conn->get(), sql);
    stmt.bindText(1, status);
    stmt.bindText16(2, filePath.wstring());
    stmt.bindInt(3, chunkNumber);
    stmt.step();
    if (local_tx) {
      local_tx->commit();
    }
  } catch (const std::exception &e) {
    if (local_tx) {
      local_tx->rollback();
    }
    logError("Failed to update chunk status: " + std::string(e.what()));
    throw DatabaseException("Failed to update chunk status: " +
                            std::string(e.what()));
  }
}

void Database::resetFileChunksForRetry(const fs::path &filePath) {
  auto conn = getConnection();
  auto local_tx = std::make_unique<TransactionGuard>(conn, m_writeMutex);

  try {
    SQLiteStatement stmt(
        conn->get(),
        "UPDATE chunks SET status = 'failed', retries = 0 WHERE file_path = ?;");
    stmt.bindText16(1, filePath.wstring());
    stmt.step();
    if (local_tx) {
      local_tx->commit();
    }
    Logger::getInstance().warning(
        "Database", "Reset all chunks for authenticated full-file retry: " +
                        transferudt::pathToUtf8(filePath));
  } catch (const std::exception &e) {
    if (local_tx) {
      local_tx->rollback();
    }
    throw DatabaseException("Failed to reset file chunks for retry: " +
                            std::string(e.what()));
  }
}
/**
 * @brief Updates the retry count of a chunk in the database
 * @param filename Name of the file
 * @param chunkNumber Number of the chunk
 * @param retries New retry count
 */
void Database::updateChunkRetries(const fs::path &filePath, int chunkNumber,
                                  int retries) {
  auto conn = getConnection();
  auto local_tx = std::make_unique<TransactionGuard>(conn, m_writeMutex);
  std::string sql =
      "UPDATE chunks SET retries = ? WHERE file_path = ? AND chunk_number = ?;";

  try {
    SQLiteStatement stmt(conn->get(), sql);
    stmt.bindInt(1, retries);
    stmt.bindText16(2, filePath.wstring());
    stmt.bindInt(3, chunkNumber);
    stmt.step();
    if (local_tx) {
      local_tx->commit();
    }
  } catch (const std::exception &e) {
    if (local_tx) {
      local_tx->rollback();
    }
    logError("Failed to update chunk retries: " + std::string(e.what()));
    throw DatabaseException("Failed to update chunk retries: " +
                            std::string(e.what()));
  }
}
/**
 * @brief Retrieves the expected chunk count for a file
 * @param filename Name of the file
 * @return Expected chunk count
 */
int Database::getExpectedChunkCount(const fs::path &filePath) {
  auto conn = getConnection();
  std::string sql = "SELECT COUNT(*) FROM chunks WHERE file_path = ?;";
  try {
    SQLiteStatement stmt(conn->get(), sql);
    stmt.bindText16(1, filePath.wstring());
    if (stmt.step()) {
      return stmt.getInt(0);
    }
  } catch (const std::exception &e) {
    logError("Failed to get expected chunk count: " + std::string(e.what()));
    throw DatabaseException("Failed to get expected chunk count: " +
                            std::string(e.what()));
  }
  return 0;
}
/**
 * Deletes all chunks associated with a given file from the database.
 *
 * @param filename The name of the file for which chunks should be deleted.
 *
 * @return None
 *
 * @throws DatabaseException If an error occurs during the deletion process.
 */
void Database::deleteFileChunks(const fs::path &filePath) {
  auto conn = getConnection();
  auto local_tx = std::make_unique<TransactionGuard>(conn, m_writeMutex);
  std::string sql = "DELETE FROM chunks WHERE file_path = ?;";
  std::string filenameStr = transferudt::pathToUtf8(filePath);

  try {
    SQLiteStatement stmt(conn->get(), sql);
    stmt.bindText16(1, filePath.wstring());
    stmt.step(); // Executa o DELETE
    if (local_tx) {
      local_tx->commit();
    }
    Logger::getInstance().info(
        "Database", "Deleted existing chunks for filepath: " + filenameStr);
  } catch (const std::exception &e) {
    if (local_tx) {
      local_tx->rollback();
    }
    logError("Failed to delete chunks for " + filenameStr + ": " +
             std::string(e.what()));
    throw DatabaseException("Failed to delete chunks for " + filenameStr +
                            ": " + std::string(e.what()));
  }
}
/**
 * Checks if a file has been fully processed by verifying the number of
 * successful chunks in the database.
 *
 * @param filename The path to the file to check.
 *
 * @return true if the file is fully processed, false otherwise.
 *
 * @throws std::exception If an error occurs while accessing the database.
 */
