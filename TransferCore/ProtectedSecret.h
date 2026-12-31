#pragma once

#include <filesystem>
#include <string>

namespace transferudt {

// Reads a TransferUDT DPAPI v1 envelope and returns the decrypted secret.
// The envelope is bound to the Windows user or machine selected when it was
// created and uses TransferUDT-specific optional entropy.
std::string
readDpapiProtectedSecretFile(const std::filesystem::path &protectedFile);

} // namespace transferudt
