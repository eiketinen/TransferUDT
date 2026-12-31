#include "NetworkManager.h"
#include "ChunkPacketParser.h"
#include "RadarConfig.h"
#include "WatchedPathMapper.h"
#include "../TransferCore/PathEncoding.h"
#include <cmath>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <random>
#include <stdexcept>
#include <thread>


namespace fs = std::filesystem;

#include "NetworkManagerInternal.h"

using namespace network_manager_internal;

// Sends one chunk to a specific target with retries and circuit-breaker checks.
NetworkManager::ChunkSendResult NetworkManager::sendChunkToTarget(
    TargetContext &target, const ChunkMetadata &chunk,
    const std::vector<char> &data, uint64_t chunkOffset, uint64_t totalFileSize,
    const std::atomic<bool> *is_running) {
  const std::string serverLabel =
      target.endpoint.host + ":" + std::to_string(target.endpoint.port);
  if (is_running != nullptr && !is_running->load()) {
    return ChunkSendResult::Failure;
  }
  if (isTargetDeferred(target)) return ChunkSendResult::Deferred;
  if (!target.circuitBreaker->shouldAttempt()) {
    Logger::getInstance().warning(
        "NetworkManager::sendChunkToTarget",
        "Circuit breaker OPEN for " + serverLabel + ". Skipping chunk " +
            std::to_string(chunk.getChunkNumber()) + ".");
    // Choose the initial payload size before acquiring a connection.
    // Each attempt checks for shutdown again before touching the pool.
    if (target.adaptiveChunks) {
      target.adaptiveChunks->recordFailure();
    }
    return ChunkSendResult::Failure;
  }

  int currentRetry = 0;
  const std::string chunkFilename = chunk.getFilename();

  while (currentRetry < maxRetries) {
    if (is_running != nullptr && !is_running->load()) {
      return ChunkSendResult::Failure;
    }

    auto connectionWrapper = target.connectionPool->acquire();
    if (!connectionWrapper || !connectionWrapper->isValid()) {
      if (connectionWrapper) {
        connectionWrapper->invalidate();
      }
      currentRetry++;
      Logger::getInstance().warning(
          "NetworkManager::sendChunkToTarget",
          "Failed to acquire connection for " + serverLabel +
              " when sending chunk " + chunkFilename + ":" +
              std::to_string(chunk.getChunkNumber()) + " (attempt " +
              std::to_string(currentRetry) + "/" + std::to_string(maxRetries) +
              ").");
      if (target.adaptiveChunks) {
        target.adaptiveChunks->recordFailure();
      }
    } else {
      auto result =
          _sendChunkInternal(*connectionWrapper, target, chunk, data,
                             chunkOffset, totalFileSize);
      if (result == ChunkSendResult::Success) {
        target.circuitBreaker->reportSuccess();
        return ChunkSendResult::Success;
      }
      // The peer responded, so an existing file or a file-level retry counts
      // as a healthy connection. Let the caller decide what to do with the file.
      if (result == ChunkSendResult::AlreadyExists) {
        target.circuitBreaker->reportSuccess();
        connectionWrapper->invalidate();
        return ChunkSendResult::AlreadyExists;
      }
      if (result == ChunkSendResult::Deferred) {
        connectionWrapper->invalidate();
        return result;
      }
      if (result == ChunkSendResult::RetryFile) {
        target.circuitBreaker->reportSuccess();
        connectionWrapper->invalidate();
        return ChunkSendResult::RetryFile;
      }

      Logger::getInstance().warning(
          "NetworkManager::sendChunkToTarget",
          "Send failed for " + serverLabel + " chunk " + chunkFilename + ":" +
              std::to_string(chunk.getChunkNumber()) + " on attempt " +
              std::to_string(currentRetry + 1) + "/" +
              std::to_string(maxRetries) + ". Retrying.");
      connectionWrapper->invalidate();
      currentRetry++;
    }

    if (currentRetry < maxRetries) {
      const int fixedDelaySeconds = 2;
      Logger::getInstance().info(
          "NetworkManager::sendChunkToTarget",
          "Waiting " + std::to_string(fixedDelaySeconds) +
              "s before retrying chunk " + chunkFilename + ":" +
              std::to_string(chunk.getChunkNumber()) + " for " + serverLabel +
              ".");
      if (is_running != nullptr) {
        if (!waitInterruptible(*is_running,
                               std::chrono::seconds(fixedDelaySeconds))) {
          return ChunkSendResult::Failure;
        }
      } else {
        std::this_thread::sleep_for(std::chrono::seconds(fixedDelaySeconds));
      }
    }
  }

  target.circuitBreaker->reportFailure();
  Logger::getInstance().error("NetworkManager::sendChunkToTarget",
                              "Exhausted retries for chunk " + chunkFilename +
                                  ":" + std::to_string(chunk.getChunkNumber()) +
                                  " on " + serverLabel + ".");
  return ChunkSendResult::Failure;
}
// Retries delivery for pending chunks and persists retry counters in the DB.
NetworkManager::ChunkSendResult NetworkManager::sendPendingChunkToTarget(
    TargetContext &target, const ChunkMetadata &chunk,
    const std::vector<char> &data, int &retryAccumulator, uint64_t chunkOffset,
    uint64_t totalFileSize, const std::atomic<bool> &is_running) {
  const std::string serverLabel =
      target.endpoint.host + ":" + std::to_string(target.endpoint.port);
  if (!is_running.load()) {
    return ChunkSendResult::Failure;
  }
  if (isTargetDeferred(target)) return ChunkSendResult::Deferred;
  if (!target.circuitBreaker->shouldAttempt()) {
    Logger::getInstance().warning(
        "NetworkManager::sendPendingChunkToTarget",
        "Circuit breaker OPEN for " + serverLabel + ". Skipping chunk " +
            std::to_string(chunk.getChunkNumber()) + " from pending queue.");
    if (target.adaptiveChunks) {
      target.adaptiveChunks->recordFailure();
    }
    return ChunkSendResult::Failure;
  }

  int attemptsForTarget = 0;
  while (attemptsForTarget < maxRetries) {
    if (!is_running.load()) {
      return ChunkSendResult::Failure;
    }

    auto connectionWrapper = target.connectionPool->acquire();
    if (!connectionWrapper || !connectionWrapper->isValid()) {
      if (connectionWrapper) {
        connectionWrapper->invalidate();
      }

      attemptsForTarget++;
      retryAccumulator++;
      target.circuitBreaker->reportFailure();

      Logger::getInstance().warning(
          "NetworkManager::sendPendingChunkToTarget",
          "Failed to acquire connection for " + serverLabel +
              " when resending chunk " + chunk.getFilename() + ":" +
              std::to_string(chunk.getChunkNumber()) + " (attempt " +
              std::to_string(attemptsForTarget) + "/" +
              std::to_string(maxRetries) + ").");
      if (target.adaptiveChunks) {
        target.adaptiveChunks->recordFailure();
      }

      try {
        database.updateChunkRetries(chunk.getFilePath(), chunk.getChunkNumber(),
                                    retryAccumulator);
      } catch (const std::exception &db_ex) {
        Logger::getInstance().error(
            "NetworkManager::sendPendingChunkToTarget",
            "Failed to update retry count for chunk " +
                chunk.getFilename() + ":" +
                std::to_string(chunk.getChunkNumber()) +
                ". Error: " + std::string(db_ex.what()));
      }
    } else {
      auto sendResult =
          _sendChunkInternal(*connectionWrapper, target, chunk, data,
                             chunkOffset, totalFileSize);
      // Handle protocol outcomes before charging a failed chunk attempt.
      // A deferral leaves the saved retry counter available for the next pass.
      if (sendResult == ChunkSendResult::Success) {
        target.circuitBreaker->reportSuccess();
        return ChunkSendResult::Success;
      }
      if (sendResult == ChunkSendResult::AlreadyExists) {
        target.circuitBreaker->reportSuccess();
        connectionWrapper->invalidate();
        return ChunkSendResult::AlreadyExists;
      }
      if (sendResult == ChunkSendResult::Deferred) {
        connectionWrapper->invalidate();
        return sendResult;
      }
      if (sendResult == ChunkSendResult::RetryFile) {
        target.circuitBreaker->reportSuccess();
        connectionWrapper->invalidate();
        return ChunkSendResult::RetryFile;
      }

      Logger::getInstance().warning(
          "NetworkManager::sendPendingChunkToTarget",
          "Send attempt " + std::to_string(attemptsForTarget + 1) +
              " failed for " + serverLabel + " chunk " +
              chunk.getFilename() + ":" +
              std::to_string(chunk.getChunkNumber()) + ". Retrying.");
      connectionWrapper->invalidate();
      target.circuitBreaker->reportFailure();
      attemptsForTarget++;
      retryAccumulator++;

      try {
        database.updateChunkRetries(chunk.getFilePath(), chunk.getChunkNumber(),
                                    retryAccumulator);
      } catch (const std::exception &db_ex) {
        Logger::getInstance().error(
            "NetworkManager::sendPendingChunkToTarget",
            "Failed to update retry count for chunk " +
                chunk.getFilename() + ":" +
                std::to_string(chunk.getChunkNumber()) +
                ". Error: " + std::string(db_ex.what()));
      }
    }

    // Back off per target and add jitter to spread out reconnects.
    // The interruptible wait lets the agent stop during the delay.
    if (attemptsForTarget < maxRetries) {
      int delaySeconds = 2 * static_cast<int>(std::pow(2, attemptsForTarget));
      int jitterMilliseconds = 0;
      if (retryJitterMaxMillis > 0) {
        static thread_local std::mt19937 rng(std::random_device{}());
        std::uniform_int_distribution<int> dist(0, retryJitterMaxMillis);
        jitterMilliseconds = dist(rng);
      }
      auto totalDelay = std::chrono::seconds(delaySeconds) +
                        std::chrono::milliseconds(jitterMilliseconds);
      auto totalDelaySeconds =
          std::chrono::duration_cast<std::chrono::milliseconds>(totalDelay)
              .count() /
          1000.0;
      Logger::getInstance().info(
          "NetworkManager::sendPendingChunkToTarget",
          "Waiting " + std::to_string(totalDelaySeconds) +
              "s before retrying chunk " + chunk.getFilename() +
              ":" + std::to_string(chunk.getChunkNumber()) + " for " +
              serverLabel + ".");
      if (!waitInterruptible(
              is_running, std::chrono::duration_cast<std::chrono::milliseconds>(
                              totalDelay))) {
        return ChunkSendResult::Failure;
      }
    }
  }

  Logger::getInstance().error("NetworkManager::sendPendingChunkToTarget",
                              "Exhausted retries for pending chunk " +
                                  chunk.getFilename() + ":" +
                                  std::to_string(chunk.getChunkNumber()) +
                                  " on " + serverLabel + ".");
  return ChunkSendResult::Failure;
}

// Broadcasts one chunk to all targets and aggregates the final send outcome.
NetworkManager::ChunkSendResult
NetworkManager::sendChunk(const ChunkMetadata &chunk,
                          const std::vector<char> &data, uint64_t chunkOffset,
                          uint64_t totalFileSize,
                          const std::atomic<bool> *is_running) {
  if (targets.empty()) {
    Logger::getInstance().error("NetworkManager::sendChunk",
                                "No configured targets to send chunk " +
                                    std::to_string(chunk.getChunkNumber()) +
                                    ".");
    return ChunkSendResult::Failure;
  }

  bool anyFailure = false;
  bool anyRetryFile = false;
  bool allAlreadyExists = true;

  for (auto &target : targets) {
    if (is_running != nullptr && !is_running->load()) {
      return ChunkSendResult::Failure;
    }

    auto result = sendChunkToTarget(target, chunk, data, chunkOffset,
                                    totalFileSize, is_running);
    if (result == ChunkSendResult::Deferred) return result;
    if (result == ChunkSendResult::Failure) {
      anyFailure = true;
    }
    if (result == ChunkSendResult::RetryFile) {
      anyRetryFile = true;
    }
    if (result != ChunkSendResult::AlreadyExists) {
      allAlreadyExists = false;
    }
  }

  if (anyFailure) {
    return ChunkSendResult::Failure;
  }

  if (anyRetryFile) {
    return ChunkSendResult::RetryFile;
  }

  if (allAlreadyExists) {
    try {
      database.addProcessedFileAndCleanupChunks(chunk.getFilePath());
    } catch (const std::exception &db_ex) {
      Logger::getInstance().error("NetworkManager::sendChunk",
                                  "Failed to mark file as processed after all "
                                  "servers reported existing file: " +
                                      transferudt::pathToUtf8(chunk.getFilePath()) +
                                      ". Error: " + std::string(db_ex.what()));
    }
    return ChunkSendResult::AlreadyExists;
  }

  return ChunkSendResult::Success;
}

// Serializes one chunk message according to the wire protocol expected by the
// server.
std::vector<char> NetworkManager::serializeChunkMessage(
    const std::string &filename, const std::string &directoryPath,
    const std::string &serverAddress, const std::string &transferId,
    uint32_t chunkNumber,
    uint32_t totalChunks, uint64_t chunkOffset, uint64_t totalFileSize,
    const std::string &hash, const std::vector<char> &chunkData) {
  // Determine lengths for variable-size fields.
  uint32_t filenameLen = static_cast<uint32_t>(filename.size());
  uint32_t directoryPathLen = static_cast<uint32_t>(directoryPath.size());
  uint32_t serverAddressLen = static_cast<uint32_t>(serverAddress.size());
  uint32_t transferIdLen = static_cast<uint32_t>(transferId.size());
  uint32_t hashLen = static_cast<uint32_t>(hash.size());
  uint32_t dataLen = static_cast<uint32_t>(chunkData.size());

  // Compute full payload length (excluding outer length field itself).
  uint32_t contentLength =
      sizeof(uint32_t) + filenameLen + sizeof(uint32_t) + directoryPathLen +
      sizeof(uint32_t) + serverAddressLen +
      sizeof(uint32_t) + transferIdLen +                       // transferId
      sizeof(uint32_t) +                                       // chunkNumber
      sizeof(uint32_t) +                                       // totalChunks
      sizeof(uint64_t) +                                       // chunkOffset
      sizeof(uint64_t) +                                       // totalFileSize
      sizeof(uint32_t) + hashLen + sizeof(uint32_t) + dataLen;

  // Protocol starts with a 4-byte payload length header.
  uint32_t totalLengthField = contentLength;

  // Allocate buffer for the complete message.
  std::vector<char> buffer;
  buffer.resize(sizeof(uint32_t) + contentLength);
  size_t offset = 0;

  // Serialize totalLength field in network byte order.
  uint32_t totalLengthNetwork = htonl(totalLengthField);
  std::memcpy(buffer.data() + offset, &totalLengthNetwork,
              sizeof(totalLengthNetwork));
  offset += sizeof(totalLengthNetwork);

  // Serialize filename field.
  uint32_t filenameLenNetwork = htonl(filenameLen);
  std::memcpy(buffer.data() + offset, &filenameLenNetwork,
              sizeof(filenameLenNetwork));
  offset += sizeof(filenameLenNetwork);
  if (filenameLen > 0) {
    std::memcpy(buffer.data() + offset, filename.data(), filenameLen);
    offset += filenameLen;
  }

  // Serialize directoryPath field.
  uint32_t directoryPathLenNetwork = htonl(directoryPathLen);
  std::memcpy(buffer.data() + offset, &directoryPathLenNetwork,
              sizeof(directoryPathLenNetwork));
  offset += sizeof(directoryPathLenNetwork);
  if (directoryPathLen > 0) {
    std::memcpy(buffer.data() + offset, directoryPath.data(), directoryPathLen);
    offset += directoryPathLen;
  }

  // Serialize serverAddress field.
  uint32_t serverAddressLenNetwork = htonl(serverAddressLen);
  std::memcpy(buffer.data() + offset, &serverAddressLenNetwork,
              sizeof(serverAddressLenNetwork));
  offset += sizeof(serverAddressLenNetwork);
  if (serverAddressLen > 0) {
    std::memcpy(buffer.data() + offset, serverAddress.data(), serverAddressLen);
    offset += serverAddressLen;
  }

  // Serialize the stable content-derived transfer identity.
  uint32_t transferIdLenNetwork = htonl(transferIdLen);
  std::memcpy(buffer.data() + offset, &transferIdLenNetwork,
              sizeof(transferIdLenNetwork));
  offset += sizeof(transferIdLenNetwork);
  if (transferIdLen > 0) {
    std::memcpy(buffer.data() + offset, transferId.data(), transferIdLen);
    offset += transferIdLen;
  }

  // Serialize chunkNumber field.
  uint32_t chunkNumberNetwork = htonl(chunkNumber);
  std::memcpy(buffer.data() + offset, &chunkNumberNetwork,
              sizeof(chunkNumberNetwork));
  offset += sizeof(chunkNumberNetwork);

  // Serialize totalChunks field.
  uint32_t totalChunksNetwork = htonl(totalChunks);
  std::memcpy(buffer.data() + offset, &totalChunksNetwork,
              sizeof(totalChunksNetwork));
  offset += sizeof(totalChunksNetwork);

  // Serialize chunkOffset field as 2x uint32 in network byte order.
  uint32_t offsetHighNetwork = htonl(static_cast<uint32_t>(chunkOffset >> 32));
  uint32_t offsetLowNetwork =
      htonl(static_cast<uint32_t>(chunkOffset & 0xFFFFFFFFULL));
  std::memcpy(buffer.data() + offset, &offsetHighNetwork,
              sizeof(offsetHighNetwork));
  offset += sizeof(offsetHighNetwork);
  std::memcpy(buffer.data() + offset, &offsetLowNetwork,
              sizeof(offsetLowNetwork));
  offset += sizeof(offsetLowNetwork);

  // Serialize totalFileSize field as 2x uint32 in network byte order.
  uint32_t fileHighNetwork = htonl(static_cast<uint32_t>(totalFileSize >> 32));
  uint32_t fileLowNetwork =
      htonl(static_cast<uint32_t>(totalFileSize & 0xFFFFFFFFULL));
  std::memcpy(buffer.data() + offset, &fileHighNetwork,
              sizeof(fileHighNetwork));
  offset += sizeof(fileHighNetwork);
  std::memcpy(buffer.data() + offset, &fileLowNetwork,
              sizeof(fileLowNetwork));
  offset += sizeof(fileLowNetwork);

  // Serialize hash field.
  uint32_t hashLenNetwork = htonl(hashLen);
  std::memcpy(buffer.data() + offset, &hashLenNetwork, sizeof(hashLenNetwork));
  offset += sizeof(hashLenNetwork);
  if (hashLen > 0) {
    std::memcpy(buffer.data() + offset, hash.data(), hashLen);
    offset += hashLen;
  }

  // Serialize chunk payload field.
  uint32_t dataLenNetwork = htonl(dataLen);
  std::memcpy(buffer.data() + offset, &dataLenNetwork, sizeof(dataLenNetwork));
  offset += sizeof(dataLenNetwork);
  if (dataLen > 0) {
    std::memcpy(buffer.data() + offset, chunkData.data(), dataLen);
    offset += dataLen;
  }

  return buffer;
}

// A bounded cooldown uses existing configuration; no wire/schema change.
bool NetworkManager::isTargetDeferred(const TargetContext& target) const {
  std::lock_guard<std::mutex> lock(deliveryBackoffMutex);
  auto it = deferredTargets.find(endpointKey(target.endpoint));
  return it != deferredTargets.end() && std::chrono::steady_clock::now() < it->second;
}
bool NetworkManager::isDeliveryDeferred() const {
  for (const auto& target : targets) if (isTargetDeferred(target)) return true;
  return false;
}
void NetworkManager::deferTarget(const TargetContext& target) {
  {
    std::lock_guard<std::mutex> lock(deliveryBackoffMutex);
    deferredTargets[endpointKey(target.endpoint)] = std::chrono::steady_clock::now() +
        std::chrono::seconds((std::max)(1, resetTimeoutSeconds));
  }
  Logger::getInstance().warning("NetworkManager", "Server request rejected; delivery deferred for " +
      endpointKey(target.endpoint) + "; pending chunks and retry counters preserved. Check server storage quota and logs.");
}
