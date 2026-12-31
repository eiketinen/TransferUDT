#include "ProtectedSecret.h"

#include "PathEncoding.h"

#include <Windows.h>
#include <wincrypt.h>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace transferudt {
namespace {

constexpr char kEnvelopeHeader[] = "TRANSFERUDT-DPAPI-V1";
constexpr char kEntropy[] = "TransferUDT.Security.PSK.v1";
constexpr size_t kMaximumEnvelopeBytes = 1024 * 1024;

std::string trim(std::string value) {
  const auto isSpace = [](unsigned char value) {
    return std::isspace(value) != 0;
  };
  value.erase(value.begin(),
              std::find_if_not(value.begin(), value.end(), isSpace));
  value.erase(std::find_if_not(value.rbegin(), value.rend(), isSpace).base(),
              value.end());
  return value;
}

std::vector<unsigned char> decodeBase64(const std::string &encoded) {
  DWORD decodedSize = 0;
  if (!CryptStringToBinaryA(encoded.c_str(),
                            static_cast<DWORD>(encoded.size()),
                            CRYPT_STRING_BASE64_ANY, nullptr, &decodedSize,
                            nullptr, nullptr) ||
      decodedSize == 0) {
    throw std::runtime_error("Protected secret contains invalid Base64 data.");
  }

  std::vector<unsigned char> decoded(decodedSize);
  if (!CryptStringToBinaryA(encoded.c_str(),
                            static_cast<DWORD>(encoded.size()),
                            CRYPT_STRING_BASE64_ANY, decoded.data(),
                            &decodedSize, nullptr, nullptr)) {
    throw std::runtime_error("Protected secret Base64 decoding failed.");
  }
  decoded.resize(decodedSize);
  return decoded;
}

} // namespace

std::string
readDpapiProtectedSecretFile(const std::filesystem::path &protectedFile) {
  std::ifstream input(protectedFile, std::ios::binary);
  if (!input.is_open()) {
    throw std::runtime_error("Unable to open protected secret file: " +
                             pathToUtf8(protectedFile));
  }

  input.seekg(0, std::ios::end);
  const auto length = input.tellg();
  if (length <= 0 ||
      static_cast<unsigned long long>(length) > kMaximumEnvelopeBytes) {
    throw std::runtime_error("Protected secret envelope has an invalid size: " +
                             pathToUtf8(protectedFile));
  }
  input.seekg(0, std::ios::beg);

  std::string envelope(static_cast<size_t>(length), '\0');
  input.read(envelope.data(), static_cast<std::streamsize>(envelope.size()));
  if (!input || input.gcount() !=
                    static_cast<std::streamsize>(envelope.size())) {
    throw std::runtime_error("Unable to read protected secret file: " +
                             pathToUtf8(protectedFile));
  }

  const auto lineBreak = envelope.find_first_of("\r\n");
  if (lineBreak == std::string::npos ||
      trim(envelope.substr(0, lineBreak)) != kEnvelopeHeader) {
    throw std::runtime_error("Unsupported protected secret envelope: " +
                             pathToUtf8(protectedFile));
  }

  const std::string encoded = trim(envelope.substr(lineBreak + 1));
  if (encoded.empty()) {
    throw std::runtime_error("Protected secret envelope has no payload: " +
                             pathToUtf8(protectedFile));
  }

  auto encrypted = decodeBase64(encoded);
  DATA_BLOB encryptedBlob{
      static_cast<DWORD>(encrypted.size()), encrypted.data()};
  DATA_BLOB entropyBlob{
      static_cast<DWORD>(sizeof(kEntropy) - 1),
      reinterpret_cast<BYTE *>(const_cast<char *>(kEntropy))};
  DATA_BLOB clearBlob{};

  if (!CryptUnprotectData(&encryptedBlob, nullptr, &entropyBlob, nullptr,
                          nullptr, CRYPTPROTECT_UI_FORBIDDEN, &clearBlob)) {
    const DWORD error = GetLastError();
    SecureZeroMemory(encrypted.data(), encrypted.size());
    throw std::runtime_error(
        "Windows DPAPI could not decrypt protected secret file '" +
        pathToUtf8(protectedFile) + "' (error " + std::to_string(error) +
        ").");
  }

  SecureZeroMemory(encrypted.data(), encrypted.size());
  if (clearBlob.cbData == 0 || clearBlob.pbData == nullptr) {
    if (clearBlob.pbData != nullptr) {
      LocalFree(clearBlob.pbData);
    }
    throw std::runtime_error("Windows DPAPI returned an empty secret for: " +
                             pathToUtf8(protectedFile));
  }

  std::string secret(reinterpret_cast<const char *>(clearBlob.pbData),
                     clearBlob.cbData);
  SecureZeroMemory(clearBlob.pbData, clearBlob.cbData);
  LocalFree(clearBlob.pbData);

  if (secret.find('\0') != std::string::npos) {
    SecureZeroMemory(secret.data(), secret.size());
    throw std::runtime_error("Protected secret contains an embedded NUL byte: " +
                             pathToUtf8(protectedFile));
  }
  return secret;
}

} // namespace transferudt
