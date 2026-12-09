#pragma once
// Paths from wallet names. Names are UTF-8 (WalletManager::canonicalWalletName)
// and SQLite reads narrow paths as UTF-8, so a path built from a name, or
// turned back into a string for SQLite or the registry, must be UTF-8 too. A
// plain std::filesystem::path(std::string), or path::string(), uses the ANSI
// code page on Windows: there "Štednja" would name another file, and a name
// outside the code page could not be written at all. Elsewhere narrow strings
// are UTF-8 already and these change nothing.

#include <filesystem>
#include <string>

namespace dinero::wallet {

inline std::filesystem::path Utf8Path(const std::string& utf8) {
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(utf8.data()), utf8.size()));
}

inline std::string Utf8String(const std::filesystem::path& path) {
    const std::u8string utf8 = path.u8string();
    return std::string(reinterpret_cast<const char*>(utf8.data()), utf8.size());
}

}  // namespace dinero::wallet
