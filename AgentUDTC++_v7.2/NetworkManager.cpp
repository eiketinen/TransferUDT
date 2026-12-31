#include "NetworkManager.h"
#include "ChunkPacketParser.h"
#include "RadarConfig.h"
#include "WatchedPathMapper.h"
#include "../TransferCore/PathEncoding.h"
#include <cmath>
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

/**
 * Constructs a NetworkManager object, initializing the network settings and
 * connection pools for every configured endpoint.
 *
 * @param endpoints List of server endpoints (host:port) that must receive each
 * chunk.
 * @param db Reference to the database.
 * @param maxRetries Maximum number of retries for operations.
 * @param circuitBreakerThreshold Failure threshold for circuit breaker.
 * @param resetTimeoutSeconds Reset timeout for circuit breaker in seconds.
 * @param poolSize Maximum number of connections in each pool.
 * @param maxBandwidth Maximum bandwidth in bytes/sec (0 for unlimited).
 * @param segmentSize UDT segment size.
 * @param sendBuffer Send buffer size in bytes.
 * @param receiveBuffer Receive buffer size in bytes.
 * @param sendTimeout Send timeout in milliseconds.
 * @param receiveTimeout Receive timeout in milliseconds.
 */
NetworkManager::NetworkManager(
    const std::vector<Endpoint> &endpoints, Database &db, int maxRetries,
    int circuitBreakerThreshold, int resetTimeoutSeconds, size_t poolSize,
    int64_t maxBandwidth, int segmentSize, int64_t sendBuffer,
    int64_t receiveBuffer, int sendTimeout, int receiveTimeout,
    int retryJitterMaxMillis, bool requireGreeting,
    std::string expectedGreeting, int greetingTimeoutMs, bool keepAliveEnabled,
    int keepAliveIntervalSeconds, std::string keepAlivePayload,
    bool securityEnabled, std::string securityPreSharedKey,
    bool securityHandshakeEnabled, std::string securityClientId,
    std::string securityIdentityMode, std::string securityClientPrivateKeyPath,
    std::string securityServerPublicKeyPath,
    std::string securityClientCertificatePath,
    std::string securityCaBundlePath, std::string securityCrlPath,
    int securityCertificateExpiryWarningDays,
    std::string securityServerIdentity,
    bool adaptiveChunkEnabled, uint64_t adaptiveChunkMinBytes,
    uint64_t adaptiveChunkMaxBytes, uint64_t adaptiveChunkInitialBytes,
    int adaptiveChunkTargetAckMillis)
    : database(db), maxRetries(maxRetries),
      circuitBreakerThreshold(circuitBreakerThreshold),
      resetTimeoutSeconds(resetTimeoutSeconds), maxBandwidth(maxBandwidth),
      segmentSize(segmentSize), sendBuffer(sendBuffer),
      receiveBuffer(receiveBuffer), sendTimeout(sendTimeout),
      receiveTimeout(receiveTimeout),
      retryJitterMaxMillis(retryJitterMaxMillis),
      requireGreeting(requireGreeting),
      expectedGreeting(std::move(expectedGreeting)),
      greetingTimeoutMs(greetingTimeoutMs), keepAliveEnabled(keepAliveEnabled),
      keepAliveIntervalSeconds(keepAliveIntervalSeconds),
      keepAlivePayload(std::move(keepAlivePayload)),
      securityEnabled(securityEnabled),
      securityPreSharedKey(std::move(securityPreSharedKey)),
      securityHandshakeEnabled(securityHandshakeEnabled),
      securityClientId(std::move(securityClientId)),
      securityIdentityMode(std::move(securityIdentityMode)),
      securityClientPrivateKeyPath(std::move(securityClientPrivateKeyPath)),
      securityServerPublicKeyPath(std::move(securityServerPublicKeyPath)),
      securityClientCertificatePath(
          std::move(securityClientCertificatePath)),
      securityCaBundlePath(std::move(securityCaBundlePath)),
      securityCrlPath(std::move(securityCrlPath)),
      securityCertificateExpiryWarningDays(
          securityCertificateExpiryWarningDays),
      securityServerIdentity(std::move(securityServerIdentity)),
      adaptiveChunkSettings{adaptiveChunkEnabled, adaptiveChunkMinBytes,
                            adaptiveChunkMaxBytes, adaptiveChunkInitialBytes,
                            adaptiveChunkTargetAckMillis} {
  if (endpoints.empty()) {
    throw std::invalid_argument(
        "NetworkManager requires at least one endpoint.");
  }

  targets.reserve(endpoints.size());
  for (const auto &endpoint : endpoints) {
    auto circuitBreakerName = endpointKey(endpoint);
    auto circuitBreaker = std::make_unique<CircuitBreaker>(
        circuitBreakerName, circuitBreakerThreshold,
        std::chrono::seconds(resetTimeoutSeconds));

    auto connectionPool = std::make_unique<UDTConnectionPool>(
        poolSize, endpoint.host, endpoint.port, maxBandwidth, segmentSize,
        sendBuffer, receiveBuffer, sendTimeout, receiveTimeout, *circuitBreaker,
        requireGreeting, this->expectedGreeting, greetingTimeoutMs,
        keepAliveEnabled, keepAliveIntervalSeconds, this->keepAlivePayload,
        this->securityHandshakeEnabled, this->securityPreSharedKey,
        this->securityClientId, this->securityIdentityMode,
        this->securityClientPrivateKeyPath,
        this->securityServerPublicKeyPath,
        this->securityClientCertificatePath, this->securityCaBundlePath,
        this->securityCrlPath, this->securityCertificateExpiryWarningDays,
        this->securityServerIdentity, this->securityEnabled);

    auto adaptiveChunks =
        std::make_unique<AdaptiveChunkController>(adaptiveChunkSettings);

    if (adaptiveChunks->isEnabled()) {
      Logger::getInstance().info(
          "NetworkManager::NetworkManager",
          "Adaptive chunk telemetry enabled for " + circuitBreakerName +
              " initial=" +
              std::to_string(adaptiveChunks->suggestedChunkSize()) +
              " bytes target_ack_ms=" +
              std::to_string(adaptiveChunkSettings.targetAckMillis));
    }

    targets.push_back(TargetContext{endpoint, std::move(circuitBreaker),
                                    std::move(connectionPool),
                                    std::move(adaptiveChunks)});
  }
}
/**
 * Destructor for the NetworkManager class.
 *
 * Shuts down the connection pool if it exists.
 */
NetworkManager::~NetworkManager() {
  for (auto &target : targets) {
    if (target.connectionPool) {
      target.connectionPool->shutdown();
    }
  }
}

/**
 * Sends pending chunks to the server.
 *
 * This function retrieves pending chunks from the database, connects to the
 * server, and sends each chunk. It handles file operations, chunk positioning,
 * and error logging.
 *
 * @return true if all chunks were sent successfully, false otherwise
 *
 * @throws std::exception if an error occurs during the sending process
 */
bool NetworkManager::sendPendingFailedChunks(
    const std::atomic<bool> &is_running,
    std::unique_ptr<FileProcessor> &fileProcessor, int maxRetriesAbandon) {
  (void)fileProcessor;

  try {
    if (targets.empty()) {
      Logger::getInstance().error(
          "NetworkManager::sendPendingFailedChunks",
          "No configured targets available for pending resend.");
      return false;
    }

    if (isDeliveryDeferred()) return false;
    std::vector<ChunkMetadata> pendingChunks =
        database.getPendingChunks(maxRetriesAbandon);
    if (pendingChunks.empty()) {
      return true;
    }

    std::map<const fs::path, std::vector<ChunkMetadata>> chunksPerFile;
    for (const auto &chunk : pendingChunks) {
      chunksPerFile[chunk.getFilePath()].push_back(chunk);
    }

    for (const auto &[filePath, chunks] : chunksPerFile) {
      if (!is_running) {
        Logger::getInstance().info(
            "NetworkManager::sendPendingFailedChunks",
            "Shutdown signaled, aborting pending chunk processing loop.");
        return false;
      }

      std::string filepathStr = transferudt::pathToUtf8(filePath);
      std::string relativeDirectory;
      if (!WatchedPathMapper::TryBuildRelativeDirectory(
              filePath, RadarConfig::getInstance().getDataDirs(), relativeDirectory)) {
        // Old database keys cannot authorize a read outside the watched roots.
        // Quarantine without deleting metadata or consuming retry counters.
        for (const auto& retained : chunks)
          database.updateChunkStatus(filePath, retained.getChunkNumber(), "abandoned");
        database.logError("Source path unavailable or unsafe; chunk metadata retained for review: " + filepathStr, 0, "WARN");
        Logger::getInstance().warning("NetworkManager", "Source path quarantined for review; metadata and retry counters retained.");
        continue;
      }
      std::ifstream file(filePath, std::ios::binary);
      if (!file.is_open()) {
        Logger::getInstance().warning("NetworkManager::sendPendingFailedChunks",
                                      "Could not open file '" + filepathStr +
                                          "' for resend. Will retry later.");
        try {
          database.markFileAsFailed(filePath);
        } catch (const std::exception &db_ex) {
          Logger::getInstance().error(
              "NetworkManager::sendPendingFailedChunks",
              "Failed to mark file as failed for '" + filepathStr +
                  "'. Error: " + std::string(db_ex.what()));
        }

        for (const auto &missingChunk : chunks) {
          try {
            database.updateChunkRetries(missingChunk.getFilePath(),
                                        missingChunk.getChunkNumber(),
                                        missingChunk.getRetries() + 1);
            database.updateChunkStatus(missingChunk.getFilePath(),
                                       missingChunk.getChunkNumber(), "failed");
          } catch (const std::exception &db_ex) {
            Logger::getInstance().error(
                "NetworkManager::sendPendingFailedChunks",
                "Failed to update retry/status for missing file chunk " +
                    missingChunk.getFilename() + ":" +
                    std::to_string(missingChunk.getChunkNumber()) +
                    ". Error: " + std::string(db_ex.what()));
          }
        }
        continue;
      }

      Logger::getInstance().info("NetworkManager::sendPendingFailedChunks",
                                 "Processing file '" + filepathStr +
                                     "' for pending chunks.");

      auto markChunkAsFailedSafe = [&](const ChunkMetadata &failedChunk,
                                       const std::string &reason) {
        Logger::getInstance().error("NetworkManager::sendPendingFailedChunks",
                                    reason);
        try {
          database.updateChunkRetries(failedChunk.getFilePath(),
                                      failedChunk.getChunkNumber(),
                                      failedChunk.getRetries() + 1);
          database.updateChunkStatus(failedChunk.getFilePath(),
                                     failedChunk.getChunkNumber(), "failed");
        } catch (const std::exception &db_ex) {
          Logger::getInstance().error(
              "NetworkManager::sendPendingFailedChunks",
              "Failed to mark chunk as failed for " +
                  failedChunk.getFilename() + ":" +
                  std::to_string(failedChunk.getChunkNumber()) +
                  ". Error: " + std::string(db_ex.what()));
        }
      };

      IfstreamRAII fileGuard(file);
      file.seekg(0, std::ios::end);
      std::streamoff fileSize = file.tellg();
      if (fileSize < 0) {
        Logger::getInstance().error(
            "NetworkManager::sendPendingFailedChunks",
            "Could not determine file size for resend: '" + filepathStr +
                "'. Marking file as failed.");
        try {
          database.markFileAsFailed(filePath);
        } catch (const std::exception &db_ex) {
          Logger::getInstance().error(
              "NetworkManager::sendPendingFailedChunks",
              "Failed to mark file as failed for '" + filepathStr +
                  "'. Error: " + std::string(db_ex.what()));
        }

        for (const auto &missingChunk : chunks) {
          try {
            database.updateChunkRetries(missingChunk.getFilePath(),
                                        missingChunk.getChunkNumber(),
                                        missingChunk.getRetries() + 1);
            database.updateChunkStatus(missingChunk.getFilePath(),
                                       missingChunk.getChunkNumber(), "failed");
          } catch (const std::exception &db_ex) {
            Logger::getInstance().error(
                "NetworkManager::sendPendingFailedChunks",
                "Failed to update retry/status for file chunk " +
                    missingChunk.getFilename() + ":" +
                    std::to_string(missingChunk.getChunkNumber()) +
                    ". Error: " + std::string(db_ex.what()));
          }
        }
        continue;
      }

      file.clear();
      file.seekg(0, std::ios::beg);
      if (!file) {
        Logger::getInstance().error(
            "NetworkManager::sendPendingFailedChunks",
            "Could not seek to beginning for resend: '" + filepathStr +
                "'. Marking file as failed.");
        try {
          database.markFileAsFailed(filePath);
        } catch (const std::exception &db_ex) {
          Logger::getInstance().error(
              "NetworkManager::sendPendingFailedChunks",
              "Failed to mark file as failed for '" + filepathStr +
                  "'. Error: " + std::string(db_ex.what()));
        }

        for (const auto &missingChunk : chunks) {
          try {
            database.updateChunkRetries(missingChunk.getFilePath(),
                                        missingChunk.getChunkNumber(),
                                        missingChunk.getRetries() + 1);
            database.updateChunkStatus(missingChunk.getFilePath(),
                                       missingChunk.getChunkNumber(), "failed");
          } catch (const std::exception &db_ex) {
            Logger::getInstance().error(
                "NetworkManager::sendPendingFailedChunks",
                "Failed to update retry/status for file chunk " +
                    missingChunk.getFilename() + ":" +
                    std::to_string(missingChunk.getChunkNumber()) +
                    ". Error: " + std::string(db_ex.what()));
          }
        }
        continue;
      }

      const uint64_t fileSizeBytes = static_cast<uint64_t>(fileSize);

      for (const auto &chunk : chunks) {
        if (!is_running) {
          Logger::getInstance().info(
              "NetworkManager::sendPendingFailedChunks",
              "Shutdown signaled during chunk processing.");
          return false;
        }

        if (chunk.getChunkNumber() < 0 || chunk.getChunkSize() == 0) {
          markChunkAsFailedSafe(
              chunk, "Invalid pending chunk metadata for resend: " +
                         chunk.getFilename() + ":" +
                         std::to_string(chunk.getChunkNumber()) +
                         " (chunk_size=" +
                         std::to_string(chunk.getChunkSize()) + ").");
          continue;
        }

        const uint64_t chunkSize = static_cast<uint64_t>(chunk.getChunkSize());
        const uint64_t chunkNumber =
            static_cast<uint64_t>(chunk.getChunkNumber());
        uint64_t offset = chunk.getChunkOffset();
        if (offset == 0 && chunkNumber > 0) {
          if (chunkNumber >
              ((std::numeric_limits<uint64_t>::max)() / chunkSize)) {
            markChunkAsFailedSafe(
                chunk, "Chunk offset overflow detected for resend: " +
                           chunk.getFilename() + ":" +
                           std::to_string(chunk.getChunkNumber()) + ".");
            continue;
          }
          offset = chunkNumber * chunkSize;
        }
        if (offset >= fileSizeBytes) {
          markChunkAsFailedSafe(
              chunk, "Invalid offset " + std::to_string(offset) +
                         " for file '" + filepathStr + "' with size " +
                         std::to_string(fileSizeBytes) + ".");
          continue;
        }

        file.clear();
        file.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
        if (!file) {
          markChunkAsFailedSafe(
              chunk, "Error seeking file for chunk resend: '" + filepathStr +
                         "' (chunk " + std::to_string(chunk.getChunkNumber()) +
                         ").");
          break;
        }

        const uint64_t remainingBytes = fileSizeBytes - offset;
        const uint64_t actualChunkSize =
            (chunkSize < remainingBytes) ? chunkSize : remainingBytes;
        if (actualChunkSize == 0 ||
            actualChunkSize >
                static_cast<uint64_t>(
                    (std::numeric_limits<std::streamsize>::max)())) {
          markChunkAsFailedSafe(
              chunk, "Invalid chunk size for resend after bounds check: " +
                         std::to_string(actualChunkSize) + " bytes.");
          continue;
        }

        std::vector<char> buffer(static_cast<size_t>(actualChunkSize));
        file.read(buffer.data(), static_cast<std::streamsize>(actualChunkSize));
        std::streamsize bytesRead = file.gcount();
        if (bytesRead <= 0) {
          markChunkAsFailedSafe(chunk,
                                "Error reading chunk data for resend: " +
                                    std::to_string(chunk.getChunkNumber()));
          continue;
        }
        buffer.resize(static_cast<size_t>(bytesRead));

        bool chunkFailed = false;
        bool chunkAlreadyExistsEverywhere = true;
        int retryAccumulator = chunk.getRetries();

        for (auto &target : targets) {
          if (!is_running) {
            Logger::getInstance().info(
                "NetworkManager::sendPendingFailedChunks",
                "Shutdown signaled during target resend loop.");
            return false;
          }

          auto result =
              sendPendingChunkToTarget(target, chunk, buffer, retryAccumulator,
                                       offset, fileSizeBytes, is_running);
          if (!is_running.load()) {
            Logger::getInstance().info(
                "NetworkManager::sendPendingFailedChunks",
                "Shutdown signaled during pending retry delay.");
            return false;
          }
          if (result == ChunkSendResult::Deferred) return false;
          if (result == ChunkSendResult::RetryFile) {
            database.markFileAsFailed(chunk.getFilePath());
            return false; // Discard stale snapshot; next pass starts at chunk zero.
          }
          if (result == ChunkSendResult::Failure ||
              result == ChunkSendResult::RetryFile) {
            chunkFailed = true;
            break;
          }
          if (result != ChunkSendResult::AlreadyExists) {
            chunkAlreadyExistsEverywhere = false;
          }
        }

        if (chunkFailed) {
          try {
            database.updateChunkStatus(chunk.getFilePath(),
                                       chunk.getChunkNumber(), "failed");
          } catch (const std::exception &db_ex) {
            Logger::getInstance().error(
                "NetworkManager::sendPendingFailedChunks",
                "Failed to update status to failed for chunk " +
                    chunk.getFilename() + ": " +
                    std::string(db_ex.what()));
          }
          continue;
        }

        if (chunkAlreadyExistsEverywhere) {
          try {
            database.addProcessedFileAndCleanupChunks(chunk.getFilePath());
          } catch (const std::exception &db_ex) {
            Logger::getInstance().error(
                "NetworkManager::sendPendingFailedChunks",
                "Failed to clean up after existing file reported for '" +
                    filepathStr + "'. Error: " + std::string(db_ex.what()));
          }
          break;
        }

        try {
          database.updateChunkStatus(chunk.getFilePath(),
                                     chunk.getChunkNumber(), "success");
        } catch (const std::exception &db_ex) {
          Logger::getInstance().critical(
              "NetworkManager::sendPendingFailedChunks",
              "Failed to update status to success for chunk " +
                  chunk.getFilename() + ": " +
                  std::string(db_ex.what()));
        }
      }
    }
  } catch (const std::exception &e) {
    Logger::getInstance().critical("NetworkManager::sendPendingFailedChunks",
                                   "Error sending pending chunks: " +
                                       std::string(e.what()));
    database.logError("Error sending pending chunks", 0, "ERROR", e.what());
    return false;
  }
  return true;
}
/**
 * Sends a chunk of data over a UDT connection to the server and handles the
 * server response.
 *
 * This function serializes the chunk metadata and data, sends it to the server,
 * receives the server response, and returns true if the response indicates
 * success.
 *
 * @param connection_wrapper The UDT connection wrapper to use for sending the
 * chunk.
 * @param chunk The metadata of the chunk to be sent.
 * @param data The actual data of the chunk to be sent.
 *
 * @return ChunkSendResult indicating how the server handled the chunk.
 *
 * @throws std::exception if an error occurs during the sending process.
 */
