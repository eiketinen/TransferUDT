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

NetworkManager::ChunkSendResult NetworkManager::_sendChunkInternal(
    PooledUDTConnection &connection_wrapper, TargetContext &target,
    const ChunkMetadata &chunk, const std::vector<char> &data,
    uint64_t chunkOffset, uint64_t totalFileSize) {
  auto &connection = connection_wrapper;

  const auto &endpoint = target.endpoint;
  const std::string serverAddress =
      endpoint.host + ":" + std::to_string(endpoint.port);

  if (chunk.getTransferId().size() !=
      ChunkPacketParser::kTransferIdHexLength) {
    Logger::getInstance().error(
        "NetworkManager::_sendChunkInternal",
        "Chunk " + std::to_string(chunk.getChunkNumber()) +
            " has no valid transfer identity; refusing to send it.");
    return ChunkSendResult::Failure;
  }

  if (target.adaptiveChunks && target.adaptiveChunks->isEnabled()) {
    Logger::getInstance().info(
        "NetworkManager::_sendChunkInternal",
        "Adaptive chunk recommendation for " + serverAddress +
            " before chunk " + std::to_string(chunk.getChunkNumber()) +
            ": current_chunk_bytes=" + std::to_string(data.size()) +
            " recommended_next_chunk_bytes=" +
            std::to_string(target.adaptiveChunks->suggestedChunkSize(
                totalFileSize > chunkOffset ? totalFileSize - chunkOffset
                                            : 0)));
  }

  // Serializa a mensagem
  std::vector<char> serializedMessage = serializeChunkMessage(
      chunk.getFilename(), directoryForChunk(chunk), serverAddress,
      chunk.getTransferId(), chunk.getChunkNumber(), chunk.getTotalChunk(),
      chunkOffset, totalFileSize, chunk.getHash(), data);

  if (securityEnabled) {
    try {
      const std::string secureKey =
          secureKeyForConnection(connection, securityPreSharedKey);
      if (!connection->hasSecureSessionId()) {
        throw std::runtime_error("Secure session was not established.");
      }
      serializedMessage = SecurePacket::EncryptPacket(
          serializedMessage, secureKey, connection->getSecureSessionId(),
          connection->takeNextSecureOutboundSequence());
    } catch (const std::exception &e) {
      Logger::getInstance().error(
          "NetworkManager::_sendChunkInternal",
          "Failed to encrypt chunk " +
              std::to_string(chunk.getChunkNumber()) + ": " + e.what());
      if (target.adaptiveChunks) {
        target.adaptiveChunks->recordFailure();
      }
      return ChunkSendResult::Failure;
    }
  }

  const auto sendStart = std::chrono::steady_clock::now();

  // Envia a mensagem
  if (!connection->sendAll(serializedMessage.data(),
                           static_cast<int>(serializedMessage.size()))) {
    Logger::getInstance().error(
        "NetworkManager::_sendChunkInternal",
        "sendAll failed for chunk " + std::to_string(chunk.getChunkNumber()) +
            ": " + std::string(UDT::getlasterror().getErrorMessage()));
    if (target.adaptiveChunks) {
      target.adaptiveChunks->recordFailure();
    }
    return ChunkSendResult::Failure; // Falhou no envio
  }

  // Recebe a resposta
  std::string serverResponse;
  if (!receiveControlMessage(connection, serverResponse)) {
    Logger::getInstance().error(
        "NetworkManager::_sendChunkInternal",
        "receive control message failed for chunk " +
            std::to_string(chunk.getChunkNumber()) + ": " +
            std::string(UDT::getlasterror().getErrorMessage()));
    if (target.adaptiveChunks) {
      target.adaptiveChunks->recordFailure();
    }
    return ChunkSendResult::Failure; // Falhou na recepÃƒÂ§ÃƒÂ£o
  }

  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - sendStart);

  // Processa a resposta
  if (serverResponse == RESPONSE_SUCCESS) {
    if (target.adaptiveChunks) {
      target.adaptiveChunks->recordSuccess(data.size(), elapsed);
      const auto snapshot = target.adaptiveChunks->snapshot();
      if (snapshot.enabled) {
        Logger::getInstance().info(
            "NetworkManager::_sendChunkInternal",
            "Adaptive chunk telemetry for " + serverAddress +
                " chunk=" + std::to_string(chunk.getChunkNumber()) +
                " bytes=" + std::to_string(data.size()) +
                " ack_ms=" + std::to_string(elapsed.count()) +
                " ewma_ack_ms=" + std::to_string(snapshot.ewmaAckMillis) +
                " ewma_throughput_Bps=" +
                std::to_string(snapshot.ewmaThroughputBytesPerSecond) +
                " recommended_next_chunk_bytes=" +
                std::to_string(snapshot.suggestedChunkSizeBytes));
      }
    }
    return ChunkSendResult::Success;
  } else if (serverResponse == RESPONSE_SUCCESS_FILE_COMPLETE) {
    if (target.adaptiveChunks) {
      target.adaptiveChunks->recordSuccess(data.size(), elapsed);
    }
    if (!sendControlMessage(connection, "CLOSE_NOW")) {
      Logger::getInstance().warning(
          "NetworkManager::_sendChunkInternal",
          "Failed to send CLOSE_NOW after SUCCESS_FILE_COMPLETE for chunk " +
              std::to_string(chunk.getChunkNumber()));
    }
    return ChunkSendResult::Success;
  } else if (serverResponse == RESPONSE_FILE_ALREADY_EXISTS) {
    if (target.adaptiveChunks) {
      target.adaptiveChunks->recordSuccess(data.size(), elapsed);
    }
    if (!sendControlMessage(connection, "CLOSE_NOW")) {
      Logger::getInstance().warning(
          "NetworkManager::_sendChunkInternal",
          "Failed to send CLOSE_NOW after FILE_ALREADY_EXISTS for chunk " +
              std::to_string(chunk.getChunkNumber()));
    }
    return ChunkSendResult::AlreadyExists;
  } else if (serverResponse == RESPONSE_RETRY_FILE) {
    if (!sendControlMessage(connection, "CLOSE_NOW")) {
      Logger::getInstance().warning(
          "NetworkManager::_sendChunkInternal",
          "Failed to send CLOSE_NOW after RETRY_FILE for chunk " +
              std::to_string(chunk.getChunkNumber()));
    }
    try {
      database.resetFileChunksForRetry(chunk.getFilePath());
    } catch (const std::exception &e) {
      Logger::getInstance().critical(
          "NetworkManager::_sendChunkInternal",
          "Server requested a full retry, but local chunk reset failed for '" +
              transferudt::pathToUtf8(chunk.getFilePath()) + "': " + e.what());
      return ChunkSendResult::Failure;
    }
    Logger::getInstance().warning(
        "NetworkManager::_sendChunkInternal",
        "Server requested authenticated full-file retry for '" +
            transferudt::pathToUtf8(chunk.getFilePath()) + "'.");
    return ChunkSendResult::RetryFile;
  } else if (serverResponse.rfind("FAILED:", 0) == 0) {
    // Existing servers deliberately return a generic authenticated refusal.
    // Do not consume permanent retry budgets for storage/policy refusals.
    deferTarget(target);
    return ChunkSendResult::Deferred;
  } else {
    Logger::getInstance().error("NetworkManager::_sendChunkInternal",
                                "Server responded with failure for chunk " +
                                    std::to_string(chunk.getChunkNumber()) +
                                    ". Response: " + serverResponse);
    if (target.adaptiveChunks) {
      target.adaptiveChunks->recordFailure();
    }
    return ChunkSendResult::Failure;
  }
}
uint64_t NetworkManager::getRecommendedChunkSize(uint64_t remainingBytes) const {
  uint64_t recommendation = 0;
  for (const auto &target : targets) {
    if (!target.adaptiveChunks || !target.adaptiveChunks->isEnabled()) {
      continue;
    }
    const uint64_t targetRecommendation =
        target.adaptiveChunks->suggestedChunkSize(remainingBytes);
    if (targetRecommendation == 0) {
      continue;
    }
    if (recommendation == 0 || targetRecommendation < recommendation) {
      recommendation = targetRecommendation;
    }
  }
  return recommendation;
}

bool NetworkManager::sendControlMessage(PooledUDTConnection &connection,
                                        const std::string &message) {
  if (!securityEnabled) {
    return connection->sendString(message);
  }

  try {
    const std::string secureKey =
        secureKeyForConnection(connection, securityPreSharedKey);
    if (!connection->hasSecureSessionId()) {
      throw std::runtime_error("Secure session was not established.");
    }
    std::vector<char> encrypted = SecurePacket::EncryptControlMessage(
        message, secureKey, connection->getSecureSessionId(),
        connection->takeNextSecureOutboundSequence());
    return connection->sendAll(encrypted.data(),
                               static_cast<int>(encrypted.size()));
  } catch (const std::exception &e) {
    Logger::getInstance().error("NetworkManager::sendControlMessage",
                                "Failed to encrypt control message: " +
                                    std::string(e.what()));
    connection.invalidate();
    return false;
  }
}

bool NetworkManager::receiveControlMessage(PooledUDTConnection &connection,
                                           std::string &message) {
  if (!securityEnabled) {
    return connection->recvString(message);
  }

  uint32_t totalLengthNetwork = 0;
  if (!connection->recvAll(reinterpret_cast<char *>(&totalLengthNetwork),
                           sizeof(totalLengthNetwork))) {
    connection.invalidate();
    return false;
  }

  const uint32_t totalLength = ntohl(totalLengthNetwork);
  if (totalLength == 0 || totalLength > maxSecureControlContentLength()) {
    Logger::getInstance().warning("NetworkManager::receiveControlMessage",
                                  "Invalid secure control message length.");
    connection.invalidate();
    return false;
  }

  std::vector<char> buffer(sizeof(uint32_t) + totalLength);
  std::memcpy(buffer.data(), &totalLengthNetwork, sizeof(totalLengthNetwork));
  if (!connection->recvAll(buffer.data() + sizeof(uint32_t), totalLength)) {
    connection.invalidate();
    return false;
  }

  if (!connection->hasSecureSessionId()) {
    Logger::getInstance().warning("NetworkManager::receiveControlMessage",
                                  "Secure session was not established.");
    connection.invalidate();
    return false;
  }

  try {
    const std::string secureKey =
        secureKeyForConnection(connection, securityPreSharedKey);
    SecurePacket::SessionMetadata metadata;
    message = SecurePacket::DecryptControlMessage(
        buffer, secureKey, connection->getSecureSessionId(), &metadata);
    if (!connection->acceptSecureInboundSequence(metadata.sequenceNumber)) {
      Logger::getInstance().warning("NetworkManager::receiveControlMessage",
                                    "Replayed or out-of-order secure control packet rejected.");
      connection.invalidate();
      return false;
    }
    return true;
  } catch (const std::exception &e) {
    Logger::getInstance().warning("NetworkManager::receiveControlMessage",
                                  "Failed to decrypt secure control message: " +
                                      std::string(e.what()));
    connection.invalidate();
    return false;
  }
}
