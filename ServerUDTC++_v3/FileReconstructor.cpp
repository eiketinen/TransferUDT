#include "FileReceiver.h"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <limits>
#include <system_error>
#include <thread>
#include "FileReceiverInternal.h"

/**
 * Attempts to reconstruct a file from its chunks stored in the database.
 *
 * This function retrieves the chunks for the specified file, validates their
 * sequence and count, and then reconstructs the file by merging the chunks. It
 * also updates the file status in the database and cleans up the chunk
 * directory after successful reconstruction.
 *
 * @param filename The name of the file to be reconstructed.
 *
 * @return None
 *
 * @throws DatabaseException If a database error occurs during reconstruction
 * preparation or status update.
 * @throws std::exception If any other error occurs during reconstruction
 * attempt.
 */
FileReceiver::FinalizationResult
FileReceiver::tryReconstructFile(const std::string &clientAddress,
                                 const std::string &filename) {
  Logger::getInstance().infoC("FileReconstructor::tryReconstructFile", filename,
                              "Validating staged file before publication: {}",
                              filename);
  const std::string key = buildReconstructionKey(clientAddress, filename);
  auto finish = [&](FinalizationResult result) {
    std::lock_guard<std::mutex> lock(reconstructionMutex);
    reconstructionStatus.erase(key);
    return result;
  };

  std::lock_guard<std::mutex> fileLock(getFileMutex(key));
  std::vector<ChunkMetadata> chunks;
  try {
    chunks = database.getChunksForFile(clientAddress, filename);
  } catch (const std::exception &e) {
    Logger::getInstance().errorC(
        "FileReconstructor::tryReconstructFile", filename,
        "Failed to load chunk metadata for '{}': {}", filename, e.what());
    return finish(FinalizationResult::Failed);
  }

  if (chunks.empty()) {
    Logger::getInstance().warningC(
        "FileReconstructor::tryReconstructFile", filename,
        "No successful chunks found for '{}'.", filename);
    return finish(FinalizationResult::Failed);
  }

  int expectedTotal = 0;
  for (const auto &chunk : chunks) {
    expectedTotal = (std::max)(expectedTotal, chunk.getTotalChunk());
  }

  const fs::path stagingPath = chunks.front().getFilePath();
  const fs::path finalPath =
      getReconstructedFilePath(clientAddress, filename);
  const std::string transferId = chunks.front().getTransferId();

  auto requireRetry = [&](const std::string &reason) {
    resetPartialTransfer(clientAddress, filename, stagingPath, reason);
    return finish(FinalizationResult::RetryRequired);
  };

  // Check that the transfer has a complete set of chunks before touching
  // the staging file. A missing chunk requires another delivery.
  if (expectedTotal <= 0 || static_cast<int>(chunks.size()) != expectedTotal) {
    return requireRetry("chunk count does not match the declared total");
  }

  uint64_t expectedOffset = 0;
  uint64_t expectedFileSize = 0;
  bool hasPersistedRanges = true;
  for (size_t i = 0; i < chunks.size(); ++i) {
    const auto &chunk = chunks[i];
    if (chunk.getChunkNumber() != static_cast<int>(i)) {
      return requireRetry("chunk sequence is not contiguous");
    }
    if (chunk.getTransferId() != transferId) {
      return requireRetry("chunks contain inconsistent transfer identities");
    }
    if (!pathsEquivalentLexically(chunk.getFilePath(), stagingPath)) {
      return requireRetry("chunks point to inconsistent staging files");
    }

    const int chunkSizeValue = chunk.getChunkSize();
    if (chunkSizeValue <= 0) {
      hasPersistedRanges = false;
      continue;
    }
    const uint64_t chunkSize = static_cast<uint64_t>(chunkSizeValue);
    if (chunk.getChunkOffset() != expectedOffset ||
        chunkSize > (std::numeric_limits<uint64_t>::max)() - expectedOffset) {
      return requireRetry("chunk byte ranges overlap, contain gaps, or overflow");
    }
    expectedOffset += chunkSize;

    if (chunk.getTotalFileSize() > 0) {
      if (expectedFileSize == 0) {
        expectedFileSize = chunk.getTotalFileSize();
      } else if (expectedFileSize != chunk.getTotalFileSize()) {
        return requireRetry("chunks declare inconsistent total file sizes");
      }
    }
  }

  // When all byte ranges are available, their contiguous coverage must
  // end exactly at the declared file size. Older records can lack ranges.
  if (hasPersistedRanges) {
    if (expectedFileSize == 0) {
      expectedFileSize = expectedOffset;
    }
    if (expectedOffset != expectedFileSize) {
      return requireRetry("contiguous chunk ranges do not cover the full file");
    }
  }

  std::error_code stagingError;
  std::error_code finalError;
  const bool stagingExists =
      fs::exists(normalizePathForFs(stagingPath), stagingError);
  const bool finalExists = fs::exists(normalizePathForFs(finalPath), finalError);
  if (stagingError || finalError) {
    Logger::getInstance().errorC(
        "FileReconstructor::tryReconstructFile", filename,
        "Failed to inspect staged/final path for '{}'.", filename);
    return finish(FinalizationResult::Failed);
  }

  const bool stagingIsFinal = pathsEquivalentLexically(stagingPath, finalPath);
  fs::path candidatePath;
  if (stagingExists) {
    candidatePath = stagingPath;
  } else if (finalExists) {
    // Recovery for a crash after atomic publication but before the SQLite
    // completion transaction committed.
    candidatePath = finalPath;
  } else {
    return requireRetry("staged bytes are missing from disk");
  }

  std::error_code sizeError;
  const uintmax_t actualSize =
      fs::file_size(normalizePathForFs(candidatePath), sizeError);
  if (sizeError) {
    Logger::getInstance().errorC(
        "FileReconstructor::tryReconstructFile", filename,
        "Failed to read staged file size for '{}': {}", filename,
        sizeError.message());
    return finish(FinalizationResult::Failed);
  }
  if (expectedFileSize > 0 && actualSize != expectedFileSize) {
    return requireRetry("staged file size does not match authenticated metadata");
  }

  // For content-addressed transfers, a size match alone is insufficient.
  // Check the candidate before publishing it or accepting a recovered file.
  if (isLowerSha256(transferId)) {
    const std::string actualHash =
        verifier->calculateFileHash(path_to_utf8(normalizePathForFs(candidatePath)));
    if (actualHash != transferId) {
      return requireRetry("full-file SHA-256 does not match transfer_id");
    }
  } else {
    Logger::getInstance().warningC(
        "FileReconstructor::tryReconstructFile", filename,
        "Legacy internal transfer '{}' has no SHA-256 transfer identity; "
        "layout validation was applied without a full-file hash.",
        filename);
  }

  // Flush staged bytes before publishing the final name. A failed flush
  // must leave the transfer eligible for recovery.
  if (!pathsEquivalentLexically(candidatePath, finalPath)) {
    std::string flushError;
    if (!flushFileDurably(candidatePath, flushError)) {
      Logger::getInstance().errorC(
          "FileReconstructor::tryReconstructFile", filename,
          "Failed to durably flush staged file '{}': {}", filename,
          flushError);
      return finish(FinalizationResult::Failed);
    }

    std::string publishError;
    if (!publishFileAtomically(candidatePath, finalPath, publishError)) {
      Logger::getInstance().errorC(
          "FileReconstructor::tryReconstructFile", filename,
          "Atomic publication failed for '{}': {}", filename, publishError);
      return finish(FinalizationResult::Failed);
    }
  } else if (!stagingIsFinal) {
    Logger::getInstance().infoC(
        "FileReconstructor::tryReconstructFile", filename,
        "Recovered '{}' after publication completed before DB commit.",
        filename);
  }

  try {
    database.completeReconstructedFile(clientAddress, filename, finalPath,
                                       transferId);
  } catch (const std::exception &e) {
    Logger::getInstance().criticalC(
        "FileReconstructor::tryReconstructFile", filename,
        "Published '{}' but failed to commit completion metadata: {}. The "
        "next retry or restart will reconcile it.",
        filename, e.what());
    return finish(FinalizationResult::Failed);
  }

  Logger::getInstance().infoC(
      "FileReconstructor::tryReconstructFile", filename,
      "Verified and atomically published '{}' ({} bytes, transfer_id={}).",
      filename, actualSize, transferId);
  return finish(FinalizationResult::Published);
}
