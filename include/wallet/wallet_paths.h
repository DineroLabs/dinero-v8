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
#include <system_error>

namespace dinero::wallet {

inline std::filesystem::path Utf8Path(const std::string& utf8) {
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(utf8.data()), utf8.size()));
}

inline std::string Utf8String(const std::filesystem::path& path) {
    const std::u8string utf8 = path.u8string();
    return std::string(reinterpret_cast<const char*>(utf8.data()), utf8.size());
}

// The status of a file named by a UTF-8 string (a store path the wallet keeps
// as a string), without following a link. A narrow string passed straight to
// std::filesystem would be read in the ANSI code page on Windows and could
// report an existing store as absent.
inline std::filesystem::file_status Utf8SymlinkStatus(const std::string& utf8, std::error_code& ec) {
    return std::filesystem::symlink_status(Utf8Path(utf8), ec);
}

}  // namespace dinero::wallet
