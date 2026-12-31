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

uintmax_t FileReceiver::calculateDirectorySize(const fs::path &path) const {
  std::error_code ec;
  const fs::path normalizedPath = normalizePathForFs(path);
  const bool exists = fs::exists(normalizedPath, ec);
  if (ec) {
    return (std::numeric_limits<uintmax_t>::max)();
  }
  if (!exists) {
    return 0;
  }
  const bool isDirectory = fs::is_directory(normalizedPath, ec);
  if (ec || !isDirectory) {
    return (std::numeric_limits<uintmax_t>::max)();
  }

  uintmax_t total = 0;
  constexpr auto options = fs::directory_options::skip_permission_denied;
  fs::recursive_directory_iterator it(normalizedPath, options, ec);
  const fs::recursive_directory_iterator end;
  while (it != end) {
    if (ec) {
      return (std::numeric_limits<uintmax_t>::max)();
    }

    const fs::file_status status = it->symlink_status(ec);
    if (ec) {
      return (std::numeric_limits<uintmax_t>::max)();
    }
    if (fs::is_symlink(status)) {
      return (std::numeric_limits<uintmax_t>::max)();
    }
    if (fs::is_regular_file(status)) {
      const uintmax_t fileSize = it->file_size(ec);
      if (ec ||
          total > (std::numeric_limits<uintmax_t>::max)() - fileSize) {
        return (std::numeric_limits<uintmax_t>::max)();
      }
      total += fileSize;
    }

    it.increment(ec);
  }

  return total;
}
bool FileReceiver::hasClientStorageBudget(const std::string &clientAddress,
                                          uintmax_t additionalBytes) const {
  const uintmax_t maxClientStorage =
      static_cast<uintmax_t>(config.getMaxClientStorageBytes());
  if (additionalBytes > maxClientStorage) {
    return false;
  }

  const fs::path clientRoot = reconstructedPath / clientAddress;
  const uintmax_t usedBytes = calculateDirectorySize(clientRoot);
  if (usedBytes == (std::numeric_limits<uintmax_t>::max)()) {
    Logger::getInstance().error(
        "FileReceiver::hasClientStorageBudget",
        "Failed to calculate storage usage for client '{}'", clientAddress);
    return false;
  }

  if (usedBytes > maxClientStorage - additionalBytes) {
    Logger::getInstance().warning("FileReceiver::hasClientStorageBudget",
        "Client storage quota rejected request: used_bytes={} additional_bytes={} limit_bytes={}. Existing files retained.",
        usedBytes, additionalBytes, maxClientStorage);
    return false;
  }
  return true;
}

bool FileReceiver::prepareOutputFileForChunk(
    const ChunkMetadata &chunk, size_t chunkDataSize,
    const fs::path &reconstructedFolder,
    const fs::path &normalizedReconstructedPath, uintmax_t targetFileSize) {
  const std::string filename = chunk.getFilename();
  if (targetFileSize > static_cast<uintmax_t>(config.getMaxFileSizeBytes())) {
    Logger::getInstance().warningC(
        "FileReceiver::prepareOutputFileForChunk", filename,
        "Rejecting file '{}' because declared size {} exceeds configured "
        "server.max_file_size_mb budget.",
        filename, targetFileSize);
    return false;
  }

  if (chunk.getTotalFileSize() > 0) {
    const uint64_t declaredSize = chunk.getTotalFileSize();
    const uint64_t chunkOffset = chunk.getChunkOffset();
    if (chunkOffset > declaredSize ||
        static_cast<uint64_t>(chunkDataSize) > declaredSize - chunkOffset) {
      Logger::getInstance().warningC(
          "FileReceiver::prepareOutputFileForChunk", filename,
          "Rejecting chunk {} for '{}' because offset/size exceeds declared "
          "file size.",
          chunk.getChunkNumber(), filename);
      return false;
    }
  }

  std::lock_guard<std::mutex> budgetLock(storageBudgetMutex);
  std::error_code existsEc;
  const bool isNewFile = !fs::exists(normalizedReconstructedPath, existsEc);
  if (existsEc) {
    Logger::getInstance().errorC(
        "FileReceiver::prepareOutputFileForChunk", filename,
        "Failed to check output file existence for '{}': {}", filename,
        existsEc.message());
    return false;
  }

  if (isNewFile && !hasClientStorageBudget(chunk.getClientAddress(),
                                           targetFileSize)) {
    Logger::getInstance().warningC(
        "FileReceiver::prepareOutputFileForChunk", filename,
        "Rejecting file '{}' because client '{}' would exceed configured "
        "server.max_client_storage_mb budget.",
        filename, chunk.getClientAddress());
    return false;
  }

  const uintmax_t requiredSpaceBytes =
      isNewFile ? targetFileSize : static_cast<uintmax_t>(chunkDataSize);
  if (!hasSufficientDiskSpace(reconstructedFolder, requiredSpaceBytes)) {
    Logger::getInstance().criticalC(
        "FileReceiver::prepareOutputFileForChunk", filename,
        "Insufficient disk space for file '{}': requires {} bytes.",
        normalizedReconstructedPath.string(), requiredSpaceBytes);
    return false;
  }

  if (!isNewFile) {
    return true;
  }

  std::ofstream ofs(normalizedReconstructedPath,
                    std::ios::binary | std::ios::out);
  if (!ofs.is_open()) {
    Logger::getInstance().errorC(
        "FileReceiver::prepareOutputFileForChunk", filename,
        "Failed to create output file '{}'.",
        normalizedReconstructedPath.string());
    return false;
  }
  ofs.close();

  std::error_code resizeEc;
  fs::resize_file(normalizedReconstructedPath, targetFileSize, resizeEc);
  if (resizeEc) {
    Logger::getInstance().errorC(
        "FileReceiver::prepareOutputFileForChunk", filename,
        "Failed to pre-allocate file '{}': {}",
        normalizedReconstructedPath.string(), resizeEc.message());
    std::error_code removeEc;
    fs::remove(normalizedReconstructedPath, removeEc);
    return false;
  }

  return true;
}
/**
 * Checks if the specified path has sufficient disk space available.
 *
 * @param path the path to check for available disk space
 * @param requiredSpaceBytes the minimum amount of disk space required
 *
 * @return true if the path has sufficient disk space, false otherwise
 *
 * @throws fs::filesystem_error if an error occurs while accessing disk space
 * information
 */
bool FileReceiver::hasSufficientDiskSpace(const fs::path &path,
                                          uintmax_t requiredSpaceBytes) {
  try {
    const int64_t testAvailableBytes =
        config.getTestAvailableDiskSpaceBytes();
    if (testAvailableBytes >= 0) {
      Logger::getInstance().info(
          "FileReceiver::hasSufficientDiskSpace",
          "Applying E2E available disk space override of {} bytes.",
          testAvailableBytes);
      return static_cast<uintmax_t>(testAvailableBytes) >= requiredSpaceBytes;
    }

    // Recupera as informações de espaço do diretório especificado.
    fs::space_info spaceInfo = fs::space(normalizePathForFs(path));
    // spaceInfo.available indica o número de bytes disponíveis para utilização.
    return spaceInfo.available >= requiredSpaceBytes;
  } catch (const fs::filesystem_error &ex) {
    Logger::getInstance().error("FileReceiver::hasSufficientDiskSpace",
                                "Error accessing disk space for path '{}': {}",
                                path.string(), ex.what());
    // Em caso de erro, é aconselhável retornar false.
    return false;
  }
}
