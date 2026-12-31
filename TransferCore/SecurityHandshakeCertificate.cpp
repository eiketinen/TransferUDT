#include "SecurityHandshakeInternal.h"

#include <stdexcept>

namespace SecurityHandshake {

using namespace SecurityHandshakeDetail;

std::string
BuildCertificateChallengeMessage(const CertificateChallenge &challenge) {
  validateCertificateChallenge(challenge);
  return std::string(kCertificateChallengePrefix) + challenge.serverNonceHex +
         " " + challenge.serverEphemeralPublicKeyHex + " " +
         challenge.serverCertificateHex;
}

bool TryParseCertificateChallengeMessage(const std::string &message,
                                         CertificateChallenge &challenge) {
  const std::string prefix(kCertificateChallengePrefix);
  if (message.rfind(prefix, 0) != 0) {
    return false;
  }
  const auto parts = splitSpaceSeparated(message.substr(prefix.size()));
  if (parts.size() != 3) {
    return false;
  }
  challenge = {parts[0], parts[1], parts[2]};
  try {
    validateCertificateChallenge(challenge);
    return true;
  } catch (const std::exception &) {
    return false;
  }
}

std::string BuildCertificateResponseMessage(
    const CertificateChallenge &challenge, const std::string &clientId,
    const std::string &clientNonceHex,
    const std::string &clientEphemeralPublicKeyHex,
    const std::string &clientCertificatePath,
    const std::string &clientPrivateKeyPath) {
  validateCertificateChallenge(challenge);
  CertificateResponse response{clientId, clientNonceHex,
                               clientEphemeralPublicKeyHex,
                               LoadCertificateBundleHex(clientCertificatePath),
                               "00"};
  validateCertificateResponse(response);
  if (!certificateMatchesPrivateKey(response.clientCertificateHex,
                                    clientPrivateKeyPath)) {
    throw std::runtime_error(
        "Client certificate does not match the configured private key.");
  }
  response.signatureHex = signMessageHex(
      buildCertificateClientTranscript(
          challenge, response.clientId, response.clientNonceHex,
          response.clientEphemeralPublicKeyHex,
          response.clientCertificateHex),
      clientPrivateKeyPath);
  return std::string(kCertificateResponsePrefix) + response.clientId + " " +
         response.clientNonceHex + " " +
         response.clientEphemeralPublicKeyHex + " " +
         response.clientCertificateHex + " " + response.signatureHex;
}

bool TryParseCertificateResponseMessage(const std::string &message,
                                        CertificateResponse &response) {
  const std::string prefix(kCertificateResponsePrefix);
  if (message.rfind(prefix, 0) != 0) {
    return false;
  }
  const auto parts = splitSpaceSeparated(message.substr(prefix.size()));
  if (parts.size() != 5) {
    return false;
  }
  response = {parts[0], parts[1], parts[2], parts[3], parts[4]};
  try {
    validateCertificateResponse(response);
    return true;
  } catch (const std::exception &) {
    return false;
  }
}

bool VerifyCertificateResponseMessage(const CertificateChallenge &challenge,
                                      const CertificateResponse &response,
                                      const std::string &caBundlePath,
                                      const std::string &crlPath) {
  try {
    validateCertificateChallenge(challenge);
    validateCertificateResponse(response);
    if (!validateCertificateBundle(response.clientCertificateHex, caBundlePath,
                                   response.clientId, false, crlPath)) {
      return false;
    }
    return verifyCertificateSignatureHex(
        buildCertificateClientTranscript(
            challenge, response.clientId, response.clientNonceHex,
            response.clientEphemeralPublicKeyHex,
            response.clientCertificateHex),
        response.signatureHex, response.clientCertificateHex);
  } catch (const std::exception &) {
    return false;
  }
}

std::string BuildCertificateOkMessage(
    const CertificateChallenge &challenge,
    const CertificateResponse &response,
    const std::string &serverPrivateKeyPath) {
  validateCertificateChallenge(challenge);
  validateCertificateResponse(response);
  if (!certificateMatchesPrivateKey(challenge.serverCertificateHex,
                                    serverPrivateKeyPath)) {
    throw std::runtime_error(
        "Server certificate does not match the configured private key.");
  }
  return std::string(kCertificateOkPrefix) +
         signMessageHex(buildCertificateServerTranscript(challenge, response),
                        serverPrivateKeyPath);
}

bool VerifyCertificateOkMessage(
    const CertificateChallenge &challenge,
    const CertificateResponse &response, const std::string &okMessage,
    const std::string &caBundlePath, const std::string &expectedServerIdentity,
    std::string *serverSignatureHex, const std::string &crlPath) {
  const std::string prefix(kCertificateOkPrefix);
  if (okMessage.rfind(prefix, 0) != 0) {
    return false;
  }
  try {
    validateCertificateChallenge(challenge);
    validateCertificateResponse(response);
    if (!validateCertificateBundle(challenge.serverCertificateHex, caBundlePath,
                                   expectedServerIdentity, true, crlPath)) {
      return false;
    }
    const std::string signatureHex = okMessage.substr(prefix.size());
    const bool valid = verifyCertificateSignatureHex(
        buildCertificateServerTranscript(challenge, response), signatureHex,
        challenge.serverCertificateHex);
    if (valid && serverSignatureHex != nullptr) {
      *serverSignatureHex = signatureHex;
    }
    return valid;
  } catch (const std::exception &) {
    return false;
  }
}

std::string DeriveCertificateSessionSecret(
    const std::string &ownEphemeralPrivateKeyHex,
    const std::string &peerEphemeralPublicKeyHex,
    const CertificateChallenge &challenge,
    const CertificateResponse &response,
    const std::string &serverSignatureHex) {
  validateCertificateChallenge(challenge);
  validateCertificateResponse(response);
  if (serverSignatureHex.empty() || serverSignatureHex.size() % 2 != 0 ||
      !isLowerHex(serverSignatureHex)) {
    throw std::invalid_argument(
        "Invalid certificate handshake server signature.");
  }
  const auto sharedSecret = deriveX25519SharedSecret(
      ownEphemeralPrivateKeyHex, peerEphemeralPublicKeyHex);
  return hkdfSessionSecretHex(
      sharedSecret,
      buildCertificateKdfTranscript(challenge, response, serverSignatureHex),
      "TransferUDT certificate handshake v1");
}

} // namespace SecurityHandshake
