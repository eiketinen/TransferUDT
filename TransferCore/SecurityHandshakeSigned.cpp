#include "SecurityHandshakeInternal.h"

#include <stdexcept>

namespace SecurityHandshake {

using namespace SecurityHandshakeDetail;

std::string BuildSignedChallengeMessage(const SignedChallenge &challenge) {
  validateSignedChallenge(challenge);
  return std::string(kSignedChallengePrefix) + challenge.serverNonceHex + " " +
         challenge.serverEphemeralPublicKeyHex;
}

bool TryParseSignedChallengeMessage(const std::string &message,
                                    SignedChallenge &challenge) {
  const std::string prefix(kSignedChallengePrefix);
  if (message.rfind(prefix, 0) != 0) {
    return false;
  }
  const std::string payload = message.substr(prefix.size());
  const size_t separator = payload.find(' ');
  if (separator == std::string::npos) {
    return false;
  }
  challenge.serverNonceHex = payload.substr(0, separator);
  challenge.serverEphemeralPublicKeyHex = payload.substr(separator + 1);
  try {
    validateSignedChallenge(challenge);
    return true;
  } catch (const std::exception &) {
    return false;
  }
}

std::string BuildSignedResponseMessage(const SignedChallenge &challenge,
                                       const std::string &clientId,
                                       const std::string &clientNonceHex,
                                       const std::string &clientPublicKeyHex,
                                       const std::string &clientPrivateKeyPath) {
  validateSignedChallenge(challenge);
  SignedResponse response{clientId, clientNonceHex, clientPublicKeyHex, ""};
  validateSignedResponse({clientId, clientNonceHex, clientPublicKeyHex, "00"});
  const std::string transcript =
      buildClientTranscript(challenge, clientId, clientNonceHex,
                            clientPublicKeyHex);
  response.signatureHex = signMessageHex(transcript, clientPrivateKeyPath);
  return std::string(kSignedResponsePrefix) + response.clientId + " " +
         response.clientNonceHex + " " + response.clientEphemeralPublicKeyHex +
         " " + response.signatureHex;
}

bool TryParseSignedResponseMessage(const std::string &message,
                                   SignedResponse &response) {
  const std::string prefix(kSignedResponsePrefix);
  if (message.rfind(prefix, 0) != 0) {
    return false;
  }
  const std::string payload = message.substr(prefix.size());
  std::vector<std::string> parts;
  size_t start = 0;
  while (start <= payload.size()) {
    const size_t separator = payload.find(' ', start);
    if (separator == std::string::npos) {
      parts.push_back(payload.substr(start));
      break;
    }
    parts.push_back(payload.substr(start, separator - start));
    start = separator + 1;
  }
  if (parts.size() != 4) {
    return false;
  }
  response = {parts[0], parts[1], parts[2], parts[3]};
  try {
    validateSignedResponse(response);
    return true;
  } catch (const std::exception &) {
    return false;
  }
}

bool VerifySignedResponseMessage(const SignedChallenge &challenge,
                                 const SignedResponse &response,
                                 const std::string &clientPublicKeyPath) {
  validateSignedChallenge(challenge);
  validateSignedResponse(response);
  const std::string transcript =
      buildClientTranscript(challenge, response.clientId,
                            response.clientNonceHex,
                            response.clientEphemeralPublicKeyHex);
  return verifyMessageSignatureHex(transcript, response.signatureHex,
                                   clientPublicKeyPath);
}

std::string BuildSignedOkMessage(const SignedChallenge &challenge,
                                 const SignedResponse &response,
                                 const std::string &serverPrivateKeyPath) {
  validateSignedChallenge(challenge);
  validateSignedResponse(response);
  const std::string transcript = buildServerTranscript(challenge, response);
  const std::string signatureHex =
      signMessageHex(transcript, serverPrivateKeyPath);
  return std::string(kSignedOkPrefix) + signatureHex;
}

bool VerifySignedOkMessage(const SignedChallenge &challenge,
                           const SignedResponse &response,
                           const std::string &signedOkMessage,
                           const std::string &serverPublicKeyPath,
                           std::string *serverSignatureHex) {
  const std::string prefix(kSignedOkPrefix);
  if (signedOkMessage.rfind(prefix, 0) != 0) {
    return false;
  }
  const std::string signatureHex = signedOkMessage.substr(prefix.size());
  validateSignedChallenge(challenge);
  validateSignedResponse(response);
  const std::string transcript = buildServerTranscript(challenge, response);
  const bool valid =
      verifyMessageSignatureHex(transcript, signatureHex, serverPublicKeyPath);
  if (valid && serverSignatureHex != nullptr) {
    *serverSignatureHex = signatureHex;
  }
  return valid;
}

std::string SignMessageHex(const std::string &message,
                           const std::string &privateKeyPath) {
  return signMessageHex(message, privateKeyPath);
}

bool VerifyMessageSignatureHex(const std::string &message,
                               const std::string &signatureHex,
                               const std::string &publicKeyPath) {
  return verifyMessageSignatureHex(message, signatureHex, publicKeyPath);
}

std::string DeriveSignedSessionSecret(
    const std::string &ownEphemeralPrivateKeyHex,
    const std::string &peerEphemeralPublicKeyHex,
    const SignedChallenge &challenge, const SignedResponse &response,
    const std::string &serverSignatureHex) {
  validateSignedChallenge(challenge);
  validateSignedResponse(response);
  if (serverSignatureHex.empty() || serverSignatureHex.size() % 2 != 0 ||
      !isLowerHex(serverSignatureHex)) {
    throw std::invalid_argument("Invalid signed handshake server signature.");
  }
  const auto sharedSecret =
      deriveX25519SharedSecret(ownEphemeralPrivateKeyHex,
                               peerEphemeralPublicKeyHex);
  return hkdfSessionSecretHex(
      sharedSecret, buildKdfTranscript(challenge, response, serverSignatureHex),
      "TransferUDT signed handshake v1");
}


} // namespace SecurityHandshake
