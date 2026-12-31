#pragma once

#include "NetworkManager.h"
#include "RadarConfig.h"
#include "WatchedPathMapper.h"
#include "../TransferCore/PathEncoding.h"
#include <chrono>
#include <filesystem>
#include <thread>

namespace network_manager_internal {
constexpr const char *RESPONSE_SUCCESS = "SUCCESS";
constexpr const char *RESPONSE_SUCCESS_FILE_COMPLETE = "SUCCESS_FILE_COMPLETE";
constexpr const char *RESPONSE_FILE_ALREADY_EXISTS = "FILE_ALREADY_EXISTS";
constexpr const char *RESPONSE_RETRY_FILE = "RETRY_FILE";

inline std::string endpointKey(const NetworkManager::Endpoint &endpoint) {
  return endpoint.host + ":" + std::to_string(endpoint.port);
}

inline std::string directoryForChunk(const ChunkMetadata &chunk) {
  const std::string declaredDirectory = chunk.getDirectory();
  if (!declaredDirectory.empty()) {
    return declaredDirectory;
  }

  std::string relativeDirectory;
  if (WatchedPathMapper::TryBuildRelativeDirectory(
          chunk.getFilePath(), RadarConfig::getInstance().getDataDirs(),
          relativeDirectory)) {
    return relativeDirectory;
  }

  return transferudt::pathToUtf8(
      chunk.getFilePath().parent_path().filename());
}

inline uint64_t maxSecureControlContentLength() {
  return SecurePacket::MaxSessionEncryptedContentLength(
      sizeof(uint32_t) + SecurePacket::kMaxControlMessageBytes);
}

inline bool waitInterruptible(const std::atomic<bool> &isRunning,
                       std::chrono::milliseconds delay) {
  if (delay <= std::chrono::milliseconds::zero()) {
    return isRunning.load();
  }

  constexpr auto slice = std::chrono::milliseconds(100);
  auto waited = std::chrono::milliseconds::zero();

  while (waited < delay) {
    if (!isRunning.load()) {
      return false;
    }

    const auto remaining = delay - waited;
    const auto currentSlice = (remaining < slice) ? remaining : slice;
    std::this_thread::sleep_for(currentSlice);
    waited += currentSlice;
  }

  return isRunning.load();
}

inline std::string secureKeyForConnection(PooledUDTConnection &connection,
                                   const std::string &fallbackKey) {
  const std::string &sessionKey = connection->getSecureSessionKey();
  return sessionKey.empty() ? fallbackKey : sessionKey;
}
} // namespace network_manager_internal
