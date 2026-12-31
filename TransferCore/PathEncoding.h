#pragma once

#include <filesystem>
#include <string>

namespace transferudt {

inline std::string pathToUtf8(const std::filesystem::path &path) {
#if defined(__cpp_lib_char8_t)
  const auto value = path.u8string();
  return std::string(reinterpret_cast<const char *>(value.data()), value.size());
#else
  return path.u8string();
#endif
}

inline std::string pathToGenericUtf8(const std::filesystem::path &path) {
#if defined(__cpp_lib_char8_t)
  const auto value = path.generic_u8string();
  return std::string(reinterpret_cast<const char *>(value.data()), value.size());
#else
  return path.generic_u8string();
#endif
}

inline std::filesystem::path pathFromUtf8(const std::string &value) {
#if defined(__cpp_lib_char8_t)
  return std::filesystem::path(
      std::u8string(reinterpret_cast<const char8_t *>(value.data()),
                    value.size()));
#else
  return std::filesystem::u8path(value);
#endif
}

} // namespace transferudt
