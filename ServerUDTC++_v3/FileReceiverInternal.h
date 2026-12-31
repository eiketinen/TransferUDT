#pragma once

#include "FileReceiver.h"

#include <string>

#ifdef _WIN32
std::wstring utf8_to_wstring(const std::string &str);
#endif
std::string path_to_utf8(const fs::path &path);
fs::path path_from_utf8(const std::string &value);
fs::path normalizePathForFs(const fs::path &inputPath);
std::string buildReconstructionKey(const std::string &clientAddress,
                                   const std::string &filename);
std::string buildVersionedFilename(const std::string &filename);
bool isLowerSha256(const std::string &value);
bool pathsEquivalentLexically(const fs::path &left, const fs::path &right);
bool flushFileDurably(const fs::path &path, std::string &error);
bool publishFileAtomically(const fs::path &stagingPath,
                           const fs::path &finalPath, std::string &error);
