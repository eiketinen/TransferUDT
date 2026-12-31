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

#ifdef _WIN32
#include <windows.h>
// Converte uma string UTF-8 para wstring (UTF-16), que o Windows usa
// nativamente
std::wstring utf8_to_wstring(const std::string &str) {
  if (str.empty()) {
    return L"";
  }
  int size_needed =
      MultiByteToWideChar(CP_UTF8, 0, &str[0], (int)str.size(), NULL, 0);
  std::wstring wstrTo(size_needed, 0);
  MultiByteToWideChar(CP_UTF8, 0, &str[0], (int)str.size(), &wstrTo[0],
                      size_needed);
  return wstrTo;
}

std::string path_to_utf8(const fs::path &path) {
  const std::wstring wide = path.wstring();
  if (wide.empty()) {
    return {};
  }
  const int sizeNeeded = WideCharToMultiByte(
      CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(), static_cast<int>(wide.size()),
      nullptr, 0, nullptr, nullptr);
  if (sizeNeeded <= 0) {
    return {};
  }
  std::string utf8(static_cast<size_t>(sizeNeeded), '\0');
  WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(),
                      static_cast<int>(wide.size()), utf8.data(), sizeNeeded,
                      nullptr, nullptr);
  return utf8;
}
#endif

// Cria um fs::path de forma portável a partir de uma string que você sabe ser
// UTF-8
fs::path path_from_utf8(const std::string &s) {
#ifdef _WIN32
  return fs::path(utf8_to_wstring(s));
#else
  // Em Linux/macOS, fs::path já espera UTF-8, então nenhuma conversão é
  // necessária.
  return fs::path(s);
#endif
}

fs::path normalizePathForFs(const fs::path &inputPath) {
#ifdef _WIN32
  if (inputPath.empty()) {
    return inputPath;
  }

  std::error_code ec;
  fs::path absolutePath = inputPath;
  if (!absolutePath.is_absolute()) {
    absolutePath = fs::absolute(absolutePath, ec);
    if (ec) {
      absolutePath = inputPath;
    }
  }

  absolutePath.make_preferred();
  std::wstring winPath = absolutePath.wstring();
  if (winPath.rfind(L"\\\\?\\", 0) == 0) {
    return fs::path(winPath);
  }

  if (winPath.rfind(L"\\\\", 0) == 0) {
    return fs::path(L"\\\\?\\UNC\\" + winPath.substr(2));
  }

  return fs::path(L"\\\\?\\" + winPath);
#else
  return inputPath;
#endif
}

std::string buildReconstructionKey(const std::string &clientAddress,
                                   const std::string &filename) {
  return clientAddress + "|" + filename;
}

std::string buildVersionedFilename(const std::string &filename) {
  static std::atomic<uint64_t> versionCounter{0};
  const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
  const auto counter = versionCounter.fetch_add(1, std::memory_order_relaxed);
  const std::string suffix =
      ".v" + std::to_string(nowMs) + "-" + std::to_string(counter);

  const auto slash = filename.find_last_of("/\\");
  const auto dot = filename.find_last_of('.');
  const bool hasExtension =
      dot != std::string::npos && (slash == std::string::npos || dot > slash) &&
      dot != (slash == std::string::npos ? 0 : slash + 1);
  if (!hasExtension) {
    return filename + suffix;
  }
  return filename.substr(0, dot) + suffix + filename.substr(dot);
}

#ifndef _WIN32
std::string path_to_utf8(const fs::path &path) { return path.string(); }
#endif

bool isLowerSha256(const std::string &value) {
  return value.size() == 64 &&
         std::all_of(value.begin(), value.end(), [](unsigned char ch) {
           return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
         });
}

bool pathsEquivalentLexically(const fs::path &left, const fs::path &right) {
  std::error_code leftError;
  std::error_code rightError;
  fs::path normalizedLeft = fs::absolute(left, leftError).lexically_normal();
  fs::path normalizedRight =
      fs::absolute(right, rightError).lexically_normal();
#ifdef _WIN32
  fs::path comparableLeft = leftError ? left : normalizedLeft;
  fs::path comparableRight = rightError ? right : normalizedRight;
  comparableLeft.make_preferred();
  comparableRight.make_preferred();
  const std::wstring leftText = comparableLeft.wstring();
  const std::wstring rightText = comparableRight.wstring();
  return _wcsicmp(leftText.c_str(), rightText.c_str()) == 0;
#else
  return (leftError ? left : normalizedLeft) ==
         (rightError ? right : normalizedRight);
#endif
}

bool flushFileDurably(const fs::path &path, std::string &error) {
#ifdef _WIN32
  const fs::path normalized = normalizePathForFs(path);
  HANDLE handle = CreateFileW(
      normalized.c_str(), GENERIC_WRITE,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    error = std::system_category().message(static_cast<int>(GetLastError()));
    return false;
  }
  const BOOL flushed = FlushFileBuffers(handle);
  const DWORD flushError = flushed ? ERROR_SUCCESS : GetLastError();
  CloseHandle(handle);
  if (!flushed) {
    error = std::system_category().message(static_cast<int>(flushError));
    return false;
  }
  return true;
#else
  (void)path;
  (void)error;
  return true;
#endif
}

bool publishFileAtomically(const fs::path &stagingPath,
                           const fs::path &finalPath, std::string &error) {
#ifdef _WIN32
  const fs::path normalizedStaging = normalizePathForFs(stagingPath);
  const fs::path normalizedFinal = normalizePathForFs(finalPath);
  if (!MoveFileExW(normalizedStaging.c_str(), normalizedFinal.c_str(),
                   MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    error = std::system_category().message(static_cast<int>(GetLastError()));
    return false;
  }
  return true;
#else
  std::error_code ec;
  fs::rename(stagingPath, finalPath, ec);
  if (ec) {
    error = ec.message();
    return false;
  }
  return true;
#endif
}

FileReceiver::FileReceiver(Database &db,
                           std::unique_ptr<IFileIntegrityVerifier> verifierArg,
                           ServerConfig &config, ThreadPool &pool)
    : database(db), verifier(std::move(verifierArg)), config(config),
      threadPool(pool), storagePath(config.getStoragePath()),
      reconstructedPath(config.getReconstructedPath()) {
  if (!verifier) {
    Logger::getInstance().critical("FileReceiver::FileReceiver",
                                   "File integrity verifier is null!");
    throw std::runtime_error("Verifier cannot be null");
  }
  Logger::getInstance().info(
      "FileReceiver::FileReceiver",
      "FileReceiver initialized. Storage: '{}', Reconstructed: '{}'",
      storagePath.string(), reconstructedPath.string());

  // Pre-populate remaining-chunk counters from the database so that
  // transfers interrupted by a server restart can resume correctly.
  loadPendingCounters();
}
/**
 * Ensures that a directory exists at the specified path, creating it if
 * necessary.
 *
 * @param dirPath The path to the directory to be ensured.
 *
 * @return True if the directory exists or was successfully created, false
 * otherwise.
 *
 * Concurrent creators are successful when the resulting path is a directory.
 */
bool FileReceiver::ensureDirectoryExists(const fs::path &dirPath) {
  try {
    const fs::path normalizedDirPath = normalizePathForFs(dirPath);
    if (!fs::exists(normalizedDirPath)) {
      if (fs::create_directories(normalizedDirPath)) {
        Logger::getInstance().debug("FileReceiver::ensureDirectoryExists",
                                    "Created directory: {}", dirPath.string());
      }
      // false also means another transfer created this shared directory.
      // Validate the postcondition instead of treating that race as failure.
    }

    if (!fs::is_directory(normalizedDirPath)) {
      Logger::getInstance().error("FileReceiver::ensureDirectoryExists",
                                  "Path exists but is not a directory: {}",
                                  dirPath.string());
      return false;
    }

    return true;
  } catch (const fs::filesystem_error &e) {
    Logger::getInstance().error(
        "FileReceiver::ensureDirectoryExists",
        "Filesystem error checking/creating directory {}: {}", dirPath.string(),
        e.what());
    return false;
  }
}
fs::path FileReceiver::getChunkFolder(const std::string &clientAddress,
                                      const std::string &filename) {
  // Create a subdirectory for the file's chunks
  fs::path chunkFolder = path_from_utf8(storagePath.string()) / clientAddress /
                         path_from_utf8(filename);
  return chunkFolder;
}
/**
 * Returns the file path for a chunk of a file.
 *
 * @param filename The name of the file.
 * @param chunkNumber The number of the chunk.
 *
 * @return The file path for the chunk.
 */
fs::path FileReceiver::getChunkFilePath(const std::string &clientAddress,
                                        const std::string &filename,
                                        int chunkNumber) {
  fs::path chunkFolder =
      storagePath / clientAddress / path_from_utf8(filename); // Corrigido
  std::string chunkFilename = filename + ".part" + std::to_string(chunkNumber);
  return chunkFolder / path_from_utf8(chunkFilename);
}
/**
 * Returns the reconstructed file path for a given client address and filename.
 *
 * @param clientAddress The address of the client.
 * @param filename The name of the file.
 *
 * @return The reconstructed file path.
 */
fs::path
FileReceiver::getReconstructedFilePath(const std::string &clientAddress,
                                       const std::string &filename) {
  fs::path reconstructedFolder = reconstructedPath / clientAddress;
  return reconstructedFolder / path_from_utf8(filename);
}

fs::path FileReceiver::getStagingFilePath(const std::string &clientAddress,
                                          const std::string &filename,
                                          const std::string &transferId) {
  const fs::path finalPath =
      getReconstructedFilePath(clientAddress, filename);
  const fs::path stagingDirectory =
      finalPath.parent_path() / path_from_utf8(".transferudt-partials");
  const std::string identity =
      isLowerSha256(transferId) ? transferId : "legacy";
  const fs::path stagingName =
      finalPath.filename().wstring() + L"." + utf8_to_wstring(identity) +
      L".partial";
  return stagingDirectory / stagingName;
}

/**
 * Receives and processes a single file chunk.
 * Verifies the chunk's hash, saves the chunk to disk, and updates the database.
 *
 * @param meta Metadata of the received chunk.
 * @param chunkData Raw byte data of the chunk.
 *
 * @return ReceiveResult describing whether the chunk was stored, the file
 * already existed, or processing failed.
 *
 * @throws DatabaseException If a database error occurs during chunk processing.
 * @throws std::exception If a generic error occurs during chunk processing.
 */
FileReceiver::ReceiveResult
FileReceiver::receiveChunk(const ChunkMetadata &chunk,
                           const std::vector<char> &chunkData) {
  ChunkMetadata effectiveChunk = chunk;
  std::string filename = effectiveChunk.getFilename();
  const std::string clDirKey =
      effectiveChunk.getClientAddress() + "/" + effectiveChunk.getDirectory();
  const std::string originalFilename = filename;
  const std::string originalReconKey =
      buildReconstructionKey(clDirKey, originalFilename);
  const bool isFirstChunk = effectiveChunk.getChunkNumber() == 0 &&
                            effectiveChunk.getChunkOffset() == 0;
  const auto samePathPolicy = config.getChangedFilesServerPolicy();
  std::string reconKey;
  fs::path reconstructedFilePath;
  fs::path stagingFilePath;
  fs::path previousPartialPath;
  bool replaceReconstructedFile = false;
  bool resetPartialTransfer = false;
  bool versionedSamePathTransfer = false;

  auto refreshEffectivePath = [&]() {
    reconKey = buildReconstructionKey(clDirKey, filename);
    reconstructedFilePath = getReconstructedFilePath(clDirKey, filename);
    stagingFilePath = getStagingFilePath(
        clDirKey, filename, effectiveChunk.getTransferId());
  };
  auto switchToVersionedFilename = [&]() {
    filename = buildVersionedFilename(originalFilename);
    effectiveChunk.setFilename(filename);
    refreshEffectivePath();
    versionedSamePathTransfer = true;
    {
      std::lock_guard<std::mutex> lock(versionedTransfersMutex);
      versionedTransferFilenames[originalReconKey] = filename;
    }
  };

  if (!isFirstChunk &&
      samePathPolicy == ServerConfig::ChangedFilesServerPolicy::Versioned) {
    std::lock_guard<std::mutex> lock(versionedTransfersMutex);
    const auto it = versionedTransferFilenames.find(originalReconKey);
    if (it != versionedTransferFilenames.end()) {
      filename = it->second;
      effectiveChunk.setFilename(filename);
      versionedSamePathTransfer = true;
    }
  }
  refreshEffectivePath();

  // Check whether reconstruction has already been completed for this file.
  // The consumer-visible path contains only atomically published files. Partial
  // bytes are written to a same-volume staging path. Completion is detected by:
  // 1) in-memory reconstruction state for this process;
  // 2) reconstructed_files persistence in the database;
  // 3) existing output file with zero chunk metadata in DB (external/prebuilt file).
  bool isReconstructedInDb = false;
  bool hasChunkRows = false;
  try {
    isReconstructedInDb = database.isFileReconstructed(clDirKey, filename);
    if (isReconstructedInDb) {
      const std::string completedTransferId =
          database.getReconstructedTransferId(clDirKey, filename);
      if (!effectiveChunk.getTransferId().empty() &&
          completedTransferId == effectiveChunk.getTransferId()) {
        Logger::getInstance().infoC(
            "FileReceiver::receiveChunk", filename,
            "Transfer '{}' for '{}' was already completed. Acknowledging "
            "idempotent retry.",
            effectiveChunk.getTransferId(), filename);
        return ReceiveResult::AlreadyCompleted;
      }
      if (isFirstChunk) {
        if (samePathPolicy == ServerConfig::ChangedFilesServerPolicy::Reject) {
          Logger::getInstance().warningC(
              "FileReceiver::receiveChunk", filename,
              "File '{}' is already reconstructed. Rejecting changed same-path "
              "content by server policy.",
              originalFilename);
          return ReceiveResult::AlreadyCompleted;
        }
        if (samePathPolicy ==
            ServerConfig::ChangedFilesServerPolicy::Versioned) {
          switchToVersionedFilename();
          Logger::getInstance().infoC(
              "FileReceiver::receiveChunk", filename,
              "File '{}' is already reconstructed. Versioning managed output "
              "as '{}'.",
              originalFilename, filename);
        } else {
          replaceReconstructedFile = true;
          Logger::getInstance().infoC(
              "FileReceiver::receiveChunk", filename,
              "File '{}' is already reconstructed, but a new first chunk arrived. "
              "Replacing managed output.",
              originalFilename);
        }
      } else {
        Logger::getInstance().warningC(
            "FileReceiver::receiveChunk", filename,
            "File '{}' is already marked as reconstructed. Skipping chunk {}.",
            effectiveChunk.getFilename(), effectiveChunk.getChunkNumber());
        return ReceiveResult::AlreadyCompleted;
      }
    }

    hasChunkRows = database.getChunkRowCount(clDirKey, filename) > 0;
    if (hasChunkRows) {
      const auto existingChunks = database.getChunksForFile(clDirKey, filename);
      if (!existingChunks.empty()) {
        previousPartialPath = existingChunks.front().getFilePath();
        if (!resetPartialTransfer) {
          stagingFilePath = previousPartialPath;
        }
      }
    }
    if (hasChunkRows && !effectiveChunk.getTransferId().empty()) {
      const std::string activeTransferId =
          database.getActiveTransferId(clDirKey, filename);
      if (activeTransferId != effectiveChunk.getTransferId()) {
        if (!isFirstChunk) {
          Logger::getInstance().warningC(
              "FileReceiver::receiveChunk", filename,
              "Rejected chunk {} for new transfer '{}' because the previous "
              "partial transfer '{}' must be replaced by chunk zero first.",
              effectiveChunk.getChunkNumber(), effectiveChunk.getTransferId(),
              activeTransferId);
          return ReceiveResult::Failed;
        }
        resetPartialTransfer = true;
        stagingFilePath = getStagingFilePath(
            clDirKey, filename, effectiveChunk.getTransferId());
        Logger::getInstance().infoC(
            "FileReceiver::receiveChunk", filename,
            "Replacing interrupted transfer '{}' with new transfer '{}' for "
            "'{}'.",
            activeTransferId, effectiveChunk.getTransferId(), filename);
      }
    }
    if (!hasChunkRows && !isFirstChunk) {
      Logger::getInstance().warningC(
          "FileReceiver::receiveChunk", filename,
          "Chunk {} for '{}' arrived without chunk-zero state. Requesting a "
          "full file retry.",
          effectiveChunk.getChunkNumber(), filename);
      return ReceiveResult::RestartRequired;
    }
    const bool fileExistsOnDisk =
        fs::exists(normalizePathForFs(reconstructedFilePath));
    Logger::getInstance().debugC(
        "FileReceiver::receiveChunk", filename,
        "Completion pre-check for '{}': reconstructed_in_db={}, "
        "has_chunk_rows={}, file_exists_on_disk={}.",
        effectiveChunk.getFilename(), isReconstructedInDb, hasChunkRows,
        fileExistsOnDisk);
    if (!replaceReconstructedFile && !hasChunkRows && fileExistsOnDisk) {
      if (isFirstChunk &&
          samePathPolicy == ServerConfig::ChangedFilesServerPolicy::Versioned) {
        switchToVersionedFilename();
        Logger::getInstance().infoC(
            "FileReceiver::receiveChunk", filename,
            "File '{}' already exists outside reconstructed metadata. "
            "Versioning incoming output as '{}'.",
            originalFilename, filename);
      } else {
        Logger::getInstance().warningC(
            "FileReceiver::receiveChunk", filename,
            "File '{}' already exists with no pending chunk metadata. "
            "Skipping chunk {}.",
            effectiveChunk.getFilename(), effectiveChunk.getChunkNumber());
        return ReceiveResult::AlreadyCompleted;
      }
    }
  } catch (const std::exception &e) {
    Logger::getInstance().errorC(
        "FileReceiver::receiveChunk", filename,
        "Failed to check completion state for '{}': {}",
        effectiveChunk.getFilename(), e.what());
    return ReceiveResult::Failed;
  }

  {
    std::lock_guard<std::mutex> lock(reconstructionMutex);
    auto it = reconstructionStatus.find(reconKey);
    if (it != reconstructionStatus.end() && it->second &&
        !replaceReconstructedFile) {
      Logger::getInstance().warningC("FileReceiver::receiveChunk", filename,
                                     "Finalization for file '{}' is already in "
                                     "progress. Deferring chunk {}.",
                                     effectiveChunk.getFilename(),
                                     effectiveChunk.getChunkNumber());
      return ReceiveResult::Stored;
    }
  }

  if (!verifier) {
    Logger::getInstance().criticalC(
        "FileReceiver::receiveChunk", filename,
        "Cannot receive chunk for '{}', verifier is not initialized.",
        effectiveChunk.getFilename());
    return ReceiveResult::Failed;
  }
  // 1. Verify Hash
  std::string calculatedHash = verifier->calculateChunkHash(chunkData);
  if (calculatedHash != effectiveChunk.getHash()) {
    Logger::getInstance().errorC(
        "FileReceiver::receiveChunk", filename,
        "Hash mismatch for chunk {} of file '{}'. Expected: {}, Calculated: "
        "{}. Discarding chunk.",
        effectiveChunk.getChunkNumber(), effectiveChunk.getFilename(),
        effectiveChunk.getHash(), calculatedHash);
    return ReceiveResult::Failed; // Indicate failure due to hash mismatch
  }

  // 2. Determine Path and Ensure Directory
  fs::path reconstructedFolder = stagingFilePath.parent_path();
  if (!ensureDirectoryExists(reconstructedFolder)) {
    Logger::getInstance().criticalC(
        "FileReceiver::receiveChunk", filename,
        "Failed to ensure directory exists for file: {}",
        stagingFilePath.string());
    return ReceiveResult::Failed;
  }

  const std::string clientDirectory =
      effectiveChunk.getClientAddress() + "/" + effectiveChunk.getDirectory();
  bool chunkKnownInDb = false;
  bool duplicateSuccessfulChunk = false;
  try {
    if (!resetPartialTransfer &&
        database.isChunkSuccessful(clientDirectory,
                                   effectiveChunk.getFilename(),
                                   effectiveChunk.getChunkNumber())) {
      Logger::getInstance().warningC(
          "FileReceiver::receiveChunk", filename,
          "Chunk {} for file '{}' was already stored successfully. Skipping "
          "duplicate without updating counters.",
          effectiveChunk.getChunkNumber(), effectiveChunk.getFilename());
      duplicateSuccessfulChunk = true;
    }

    chunkKnownInDb =
        !resetPartialTransfer &&
        database.getChunkStatus(clientDirectory, effectiveChunk.getFilename(),
                                effectiveChunk.getChunkNumber()) != 0;
    if (chunkKnownInDb) {
      Logger::getInstance().warningC(
          "FileReceiver::receiveChunk", filename,
          "Chunk {} for file '{}' already exists in DB but is not successful. "
          "Retrying disk write and status update.",
          effectiveChunk.getChunkNumber(), effectiveChunk.getFilename());
    }
  } catch (const DatabaseException &e) {
    Logger::getInstance().criticalC(
        "FileReceiver::receiveChunk", filename,
        "Database error processing chunk {} for file '{}': {}",
        effectiveChunk.getChunkNumber(), effectiveChunk.getFilename(), e.what());
    return ReceiveResult::Failed;
  } catch (const std::exception &e) {
    Logger::getInstance().criticalC(
        "FileReceiver::receiveChunk", filename,
        "Generic error processing chunk {} for file '{}': {}",
        effectiveChunk.getChunkNumber(), effectiveChunk.getFilename(), e.what());
    return ReceiveResult::Failed;
  }

  // 3. Write Chunk to the non-visible staging file.
  if (!duplicateSuccessfulChunk) try {
    std::string fileKey =
        buildReconstructionKey(clDirKey, effectiveChunk.getFilename());
    std::mutex &fileMutex = getFileMutex(fileKey);

    std::lock_guard<std::mutex> lock(fileMutex);

    const uintmax_t targetFileSize =
        effectiveChunk.getTotalFileSize() > 0
            ? static_cast<uintmax_t>(effectiveChunk.getTotalFileSize())
            : static_cast<uintmax_t>(chunkData.size());
    const fs::path normalizedStagingPath = normalizePathForFs(stagingFilePath);
    if (replaceReconstructedFile || resetPartialTransfer) {
      database.resetTransferState(clDirKey, filename,
                                  replaceReconstructedFile);

      {
        std::lock_guard<std::mutex> reconstructionLock(reconstructionMutex);
        reconstructionStatus.erase(reconKey);
      }

      const fs::path partialToRemove =
          resetPartialTransfer && !previousPartialPath.empty()
              ? previousPartialPath
              : stagingFilePath;
      std::error_code fsError;
      if (fs::exists(normalizePathForFs(partialToRemove), fsError)) {
        fs::remove(normalizePathForFs(partialToRemove), fsError);
      }
      if (fsError) {
        throw std::runtime_error(
            "Failed to reset partial transfer: " + fsError.message());
      }
    }

    if (!prepareOutputFileForChunk(effectiveChunk, chunkData.size(),
                                   reconstructedFolder,
                                   normalizedStagingPath,
                                   targetFileSize)) {
      throw std::runtime_error("File storage budget or disk space rejected chunk");
    }

    constexpr int kMaxWriteAttempts = 5;
    constexpr auto kRetryDelay = std::chrono::milliseconds(50);

    bool writeSucceeded = false;
    std::string lastError;

    for (int attempt = 1; attempt <= kMaxWriteAttempts; ++attempt) {
      std::ofstream ofs;

      ofs.open(normalizedStagingPath,
               std::ios::binary | std::ios::in | std::ios::out);
      if (!ofs.is_open()) {
        lastError = "Failed to open file for direct writing";
        if (attempt < kMaxWriteAttempts) {
          char errnoBuffer[128] = {};
          strerror_s(errnoBuffer, sizeof(errnoBuffer), errno);
          Logger::getInstance().warningC(
              "FileReceiver::receiveChunk", filename,
              "Open attempt {}/{} failed for '{}'. Retrying in {} ms. errno={} "
              "({})",
              attempt, kMaxWriteAttempts, stagingFilePath.string(),
              kRetryDelay.count(), errno, errnoBuffer);
          std::this_thread::sleep_for(kRetryDelay);
          continue;
        }

        Logger::getInstance().errorC(
            "FileReceiver::receiveChunk", filename,
            "Failed to open chunk file for writing after {} attempts: {}",
            kMaxWriteAttempts, stagingFilePath.string());
        throw std::runtime_error(lastError);
      }

      OfstreamRAII ofsGuard(ofs); // RAII wrapper
      ofs.seekp(effectiveChunk.getChunkOffset(), std::ios::beg);
      ofs.write(chunkData.data(), chunkData.size());
      if (!ofs.good()) {
        lastError = "Error writing data to file";
        if (attempt < kMaxWriteAttempts) {
          Logger::getInstance().warningC(
              "FileReceiver::receiveChunk", filename,
              "Write attempt {}/{} failed for '{}'. Retrying in {} ms.",
              attempt, kMaxWriteAttempts, stagingFilePath.string(),
              kRetryDelay.count());
          std::this_thread::sleep_for(kRetryDelay);
          continue;
        }

        Logger::getInstance().errorC(
            "FileReceiver::receiveChunk", filename,
            "Error writing data to file after {} attempts: {}",
            kMaxWriteAttempts, stagingFilePath.string());
        throw std::runtime_error(lastError);
      }

      ofs.close();
      if (ofs.fail() && !ofs.eof()) {
        lastError = "Error occurred during closing of file";
        if (attempt < kMaxWriteAttempts) {
          Logger::getInstance().warningC(
              "FileReceiver::receiveChunk", filename,
              "Close attempt {}/{} failed for '{}'. Retrying in {} ms.",
              attempt, kMaxWriteAttempts, stagingFilePath.string(),
              kRetryDelay.count());
          std::this_thread::sleep_for(kRetryDelay);
          continue;
        }

        Logger::getInstance().errorC(
            "FileReceiver::receiveChunk", filename,
            "Error occurred during closing of file after {} attempts: {}",
            kMaxWriteAttempts, stagingFilePath.string());
        throw std::runtime_error(lastError);
      }

      writeSucceeded = true;
      break;
    }

    if (!writeSucceeded) {
      throw std::runtime_error(lastError.empty() ? "Chunk write failed"
                                                 : lastError);
    }

  } catch (const std::exception &e) {
    Logger::getInstance().criticalC("FileReceiver::receiveChunk", filename,
                                    "Exception writing chunk to file {}: {}",
                                    stagingFilePath.string(), e.what());
    return ReceiveResult::Failed;
  }

  // 4. Update Database
  if (!duplicateSuccessfulChunk) try {
    if (!chunkKnownInDb) {
      chunkKnownInDb = database.getChunkStatus(clientDirectory,
                                               effectiveChunk.getFilename(),
                                               effectiveChunk.getChunkNumber()) != 0;
    }
    if (!chunkKnownInDb) {
      database.insertChunk(clientDirectory, effectiveChunk.getFilename(),
                           effectiveChunk.getChunkNumber(),
                           effectiveChunk.getTotalChunk(),
                           effectiveChunk.getHash(), stagingFilePath,
                           effectiveChunk.getTransferId(),
                           effectiveChunk.getChunkOffset(), chunkData.size(),
                           effectiveChunk.getTotalFileSize());
      Logger::getInstance().infoC(
          "FileReceiver::receiveChunk", filename,
          "Successfully saved chunk {} for file '{}' to DB.",
          effectiveChunk.getChunkNumber(), effectiveChunk.getFilename());
    }
    database.updateChunkStatus(clientDirectory, effectiveChunk.getFilename(),
                               effectiveChunk.getChunkNumber(), "success");
    Logger::getInstance().infoC(
        "FileReceiver::receiveChunk", filename,
        "Successfully saved chunk {} for file '{}' to DB and disk.",
        effectiveChunk.getChunkNumber(), effectiveChunk.getFilename());
  } catch (const DatabaseException &e) {
    Logger::getInstance().errorC(
        "FileReceiver::receiveChunk", filename,
        "Database error processing chunk {} for file '{}': {}",
        effectiveChunk.getChunkNumber(), effectiveChunk.getFilename(), e.what());
    // Attempt to clean up the DB
    return ReceiveResult::Failed;
  } catch (const std::exception &e) {
    Logger::getInstance().criticalC(
        "FileReceiver::receiveChunk", filename,
        "Generic error processing chunk {} for file '{}': {}",
        effectiveChunk.getChunkNumber(), effectiveChunk.getFilename(), e.what());
    return ReceiveResult::Failed;
  }

  // 5. Completion accounting. Fixed-size legacy transfers declare the total in
  // every chunk. Adaptive transfers declare total_chunk=0 until the final chunk.
  std::string clDir =
      effectiveChunk.getClientAddress() + "/" + effectiveChunk.getDirectory();
  std::string fileKey =
      buildReconstructionKey(clDir, effectiveChunk.getFilename());
  int declaredTotalChunks = effectiveChunk.getTotalChunk();

  if (declaredTotalChunks <= 0) {
    declaredTotalChunks =
        database.getTotalChunkCount(clDir, effectiveChunk.getFilename());
    if (declaredTotalChunks <= 0) {
      Logger::getInstance().infoC(
          "FileReceiver::receiveChunk", filename,
          "Stored adaptive non-final chunk {} for '{}'. Waiting for final "
          "chunk to declare total count.",
          effectiveChunk.getChunkNumber(), effectiveChunk.getFilename());
      return ReceiveResult::Stored;
    }
  }

  const int successfulCount = static_cast<int>(
      database.getChunksForFile(clDir, effectiveChunk.getFilename()).size());
  if (successfulCount < declaredTotalChunks) {
    std::lock_guard<std::mutex> lockCounters(remainingChunksMutex);
    remainingChunks[fileKey] = declaredTotalChunks - successfulCount;
    Logger::getInstance().infoC(
        "FileReceiver::receiveChunk", filename,
        "Stored chunk {} for '{}'. {}/{} chunks received.",
        effectiveChunk.getChunkNumber(), effectiveChunk.getFilename(),
        successfulCount, declaredTotalChunks);
    return ReceiveResult::Stored;
  }

  Logger::getInstance().infoC(
      "FileReceiver::receiveChunk", filename,
      "All {} chunks received for '{}'. Verifying before acknowledgement.",
      declaredTotalChunks, effectiveChunk.getFilename());

  const std::string key = fileKey;
  bool ownsFinalization = false;
  {
    std::lock_guard<std::mutex> lock(reconstructionMutex);
    if (reconstructionStatus.find(key) == reconstructionStatus.end() ||
        !reconstructionStatus[key]) {
      reconstructionStatus[key] = true;
      ownsFinalization = true;
    }
  }

  if (!ownsFinalization) {
    return ReceiveResult::Stored;
  }

  const FinalizationResult finalization =
      tryReconstructFile(clDir, effectiveChunk.getFilename());

  {
    std::lock_guard<std::mutex> lockCounters(remainingChunksMutex);
    remainingChunks.erase(fileKey);
  }
  if (versionedSamePathTransfer) {
    std::lock_guard<std::mutex> lock(versionedTransfersMutex);
    versionedTransferFilenames.erase(originalReconKey);
  }
  if (finalization == FinalizationResult::Published) {
    return ReceiveResult::JustCompleted;
  }
  if (finalization == FinalizationResult::RetryRequired) {
    return ReceiveResult::RestartRequired;
  }
  return ReceiveResult::Failed;
}

void FileReceiver::resetPartialTransfer(const std::string &clientAddress,
                                        const std::string &filename,
                                        const fs::path &stagingPath,
                                        const std::string &reason) {
  Logger::getInstance().errorC(
      "FileReceiver::resetPartialTransfer", filename,
      "Discarding partial transfer for '{}': {}. Agent must resend from "
      "chunk zero.",
      filename, reason);

  try {
    database.deleteChunksByFile(clientAddress, filename);
  } catch (const std::exception &e) {
    Logger::getInstance().errorC(
        "FileReceiver::resetPartialTransfer", filename,
        "Failed to remove partial DB state for '{}': {}", filename, e.what());
  }

  std::error_code removeError;
  if (!stagingPath.empty() &&
      fs::exists(normalizePathForFs(stagingPath), removeError)) {
    fs::remove(normalizePathForFs(stagingPath), removeError);
  }
  if (removeError) {
    Logger::getInstance().errorC(
        "FileReceiver::resetPartialTransfer", filename,
        "Failed to remove staging file for '{}': {}", filename,
        removeError.message());
  }
}

fs::path FileReceiver::migrateLegacyPartialFile(
    const Database::InProgressFileInfo &info) {
  if (info.filePath.empty()) {
    return getStagingFilePath(info.clientAddress, info.filename,
                              info.transferId);
  }

  const fs::path finalPath =
      getReconstructedFilePath(info.clientAddress, info.filename);
  if (!pathsEquivalentLexically(info.filePath, finalPath)) {
    return info.filePath;
  }

  const fs::path stagingPath =
      getStagingFilePath(info.clientAddress, info.filename, info.transferId);
  std::error_code existsError;
  if (!fs::exists(normalizePathForFs(finalPath), existsError) || existsError) {
    return info.filePath;
  }
  if (!ensureDirectoryExists(stagingPath.parent_path())) {
    return info.filePath;
  }

  std::string moveError;
  if (!publishFileAtomically(finalPath, stagingPath, moveError)) {
    Logger::getInstance().warningC(
        "FileReceiver::migrateLegacyPartialFile", info.filename,
        "Could not hide legacy partial '{}': {}. It will be validated in "
        "place before completion.",
        info.filename, moveError);
    return info.filePath;
  }

  try {
    database.updateChunkFilePath(info.clientAddress, info.filename,
                                 stagingPath);
  } catch (const std::exception &e) {
    std::string rollbackError;
    (void)publishFileAtomically(stagingPath, finalPath, rollbackError);
    Logger::getInstance().errorC(
        "FileReceiver::migrateLegacyPartialFile", info.filename,
        "Failed to migrate DB path for legacy partial '{}': {}", info.filename,
        e.what());
    return info.filePath;
  }

  Logger::getInstance().infoC(
      "FileReceiver::migrateLegacyPartialFile", info.filename,
      "Moved legacy in-progress output '{}' into hidden staging.",
      info.filename);
  return stagingPath;
}

/**
 * @brief Pre-populates the remainingChunks map from the database.
 *
 * Called once at construction time. Queries all in-progress file transfers
 * (files that have chunks in the DB but are not yet in reconstructed_files)
 * and initializes the remaining-chunk counter for each one.
 *
 * This makes the server resilient to restarts mid-transfer: when the server
 * comes back up, it knows exactly how many chunks are still needed for each
 * file that was being transferred.
 */
void FileReceiver::loadPendingCounters() {
  try {
    auto counters = database.getInProgressFileCounters();
    if (counters.empty()) {
      Logger::getInstance().info("FileReceiver::loadPendingCounters",
                                 "No in-progress transfers to recover.");
      return;
    }

    std::lock_guard<std::mutex> lock(remainingChunksMutex);
    for (const auto &info : counters) {
      (void)migrateLegacyPartialFile(info);
      std::string fileKey =
          buildReconstructionKey(info.clientAddress, info.filename);
      if (info.totalChunks <= 0) {
        Logger::getInstance().info(
            "FileReceiver::loadPendingCounters",
            "Recovered adaptive transfer '{}' with {} chunk(s) and unknown "
            "total. Waiting for final chunk before finalization.",
            fileKey, info.successfulCount);
        continue;
      }

      int remaining = info.totalChunks - info.successfulCount;
      if (remaining > 0) {
        remainingChunks[fileKey] = remaining;
        Logger::getInstance().info(
            "FileReceiver::loadPendingCounters",
            "Recovered counter for '{}': {}/{} chunks remaining.", fileKey,
            remaining, info.totalChunks);
      } else {
        // All chunks are in the DB as 'success' but the file was never
        // finalized (e.g. server crashed right before reconstruction).
        // Trigger reconstruction now.
        Logger::getInstance().info(
            "FileReceiver::loadPendingCounters",
            "File '{}' has all {}/{} chunks. Enqueuing finalization.", fileKey,
            info.successfulCount, info.totalChunks);
        try {
          std::lock_guard<std::mutex> rlock(reconstructionMutex);
          if (reconstructionStatus.find(fileKey) ==
                  reconstructionStatus.end() ||
              !reconstructionStatus[fileKey]) {
            reconstructionStatus[fileKey] = true;
            threadPool.addTask(
                [this, cAddress = info.clientAddress, fname = info.filename]() {
                  this->tryReconstructFile(cAddress, fname);
                });
          }
        } catch (const std::exception &ex) {
          Logger::getInstance().error(
              "FileReceiver::loadPendingCounters",
              "Failed to enqueue reconstruction for '{}': {}", fileKey,
              ex.what());
        }
      }
    }

    Logger::getInstance().info(
        "FileReceiver::loadPendingCounters",
        "Recovered {} in-progress transfer counter(s) from database.",
        counters.size());
  } catch (const std::exception &e) {
    Logger::getInstance().error(
        "FileReceiver::loadPendingCounters",
        "Failed to load pending counters from database: {}. "
        "In-progress transfers from before the restart will re-initialize "
        "their counters when the next chunk arrives.",
        e.what());
  }
}
