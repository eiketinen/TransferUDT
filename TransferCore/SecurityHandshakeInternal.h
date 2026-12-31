#pragma once

#include "SecurityHandshake.h"

#include <string>
#include <vector>

namespace SecurityHandshakeDetail {
bool isLowerHex(const std::string &value);
bool constantTimeEquals(const std::string &left, const std::string &right);
std::vector<std::string> splitSpaceSeparated(const std::string &value);
bool validateCertificateBundle(const std::string &certificateHex,
                               const std::string &caBundlePath,
                               const std::string &expectedIdentity,
                               bool serverCertificate,
                               const std::string &crlPath);
bool certificateMatchesPrivateKey(const std::string &certificateHex,
                                  const std::string &privateKeyPath);
bool verifyCertificateSignatureHex(const std::string &message,
                                   const std::string &signatureHex,
                                   const std::string &certificateHex);
std::string signMessageHex(const std::string &message,
                           const std::string &privateKeyPath);
bool verifyMessageSignatureHex(const std::string &message,
                               const std::string &signatureHex,
                               const std::string &publicKeyPath);
std::string buildClientTranscript(
    const SecurityHandshake::SignedChallenge &challenge,
    const std::string &clientId, const std::string &clientNonceHex,
    const std::string &clientPublicKeyHex);
std::string buildServerTranscript(
    const SecurityHandshake::SignedChallenge &challenge,
    const SecurityHandshake::SignedResponse &response);
std::string buildKdfTranscript(
    const SecurityHandshake::SignedChallenge &challenge,
    const SecurityHandshake::SignedResponse &response,
    const std::string &serverSignatureHex);
std::string buildCertificateClientTranscript(
    const SecurityHandshake::CertificateChallenge &challenge,
    const std::string &clientId, const std::string &clientNonceHex,
    const std::string &clientEphemeralPublicKeyHex,
    const std::string &clientCertificateHex);
std::string buildCertificateServerTranscript(
    const SecurityHandshake::CertificateChallenge &challenge,
    const SecurityHandshake::CertificateResponse &response);
std::string buildCertificateKdfTranscript(
    const SecurityHandshake::CertificateChallenge &challenge,
    const SecurityHandshake::CertificateResponse &response,
    const std::string &serverSignatureHex);
void validateSignedChallenge(
    const SecurityHandshake::SignedChallenge &challenge);
void validateSignedResponse(
    const SecurityHandshake::SignedResponse &response);
void validateCertificateChallenge(
    const SecurityHandshake::CertificateChallenge &challenge);
void validateCertificateResponse(
    const SecurityHandshake::CertificateResponse &response);
std::vector<unsigned char> deriveX25519SharedSecret(
    const std::string &privateKeyHex, const std::string &publicKeyHex);
std::string hkdfSessionSecretHex(
    const std::vector<unsigned char> &sharedSecret,
    const std::string &transcript, const std::string &saltLabel);
} // namespace SecurityHandshakeDetail
