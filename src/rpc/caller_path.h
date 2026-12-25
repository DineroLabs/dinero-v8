// Copyright (c) 2026 The Dinero Developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// One set of rules for file paths that arrive inside an RPC request.
//
//  * The folder is resolved first, so links and ".." are judged by where they
//    really lead. Callers must use the returned path, not the request text.
//  * No hidden (dot) folder or file below the data directory or elsewhere. The
//    data directory's own location is exempt: the default one is ~/.dinero.
//  * A new file never replaces anything. A link at the target counts as
//    existing, even when it leads nowhere.
#pragma once

#include "daemon/daemon_context.h"
#include "daemon/services/config_service.h"
#include "rpc/rpc_registry.h"

#include <algorithm>
#include <cctype>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>

namespace dinero::rpc {

struct CallerPath {
    std::filesystem::path path;  // resolved; valid only when error is empty
    std::string error;
    explicit operator bool() const { return error.empty(); }
};

// Snapshot tools export to a hidden "<name>.dat" and rename it when complete.
enum class HiddenName { Refuse, AllowDat };

inline std::string RpcDataDir(const ExecutionContext& ctx) {
    return ctx.daemon && ctx.daemon->config ? ctx.daemon->config->DataDir() : std::string();
}

inline std::string LowerExtension(const std::filesystem::path& path) {
    std::string ext = path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return ext;
}

// Text from a request that is written into a line-based file stays on its line.
inline std::string SingleLine(std::string text) {
    std::replace_if(text.begin(), text.end(),
                    [](unsigned char c) { return c < 0x20 || c == 0x7f; }, ' ');
    return text;
}

inline std::filesystem::path ResolveFolder(const std::filesystem::path& folder, std::error_code& ec) {
    auto resolved = std::filesystem::absolute(folder, ec);
    if (!ec) resolved = std::filesystem::weakly_canonical(resolved, ec);
    return !ec && !resolved.has_filename() && resolved.has_relative_path() ? resolved.parent_path() : resolved;
}

// First component of `path` that is not part of `root`; path.begin() when
// `path` is not inside `root`.
inline std::filesystem::path::iterator BelowRoot(const std::filesystem::path& root,
                                                 const std::filesystem::path& path) {
    if (root.empty()) return path.begin();
    const auto split = std::mismatch(root.begin(), root.end(), path.begin(), path.end());
    return split.first == root.end() ? split.second : path.begin();
}

inline CallerPath ResolveCallerPath(const std::string& requested, const std::string& datadir,
                                    HiddenName hidden = HiddenName::Refuse) try {
    namespace fs = std::filesystem;
    CallerPath out;
    if (requested.empty() || SingleLine(requested) != requested) {
        out.error = "Invalid file path";
        return out;
    }
    std::error_code ec;
    const fs::path wanted = fs::absolute(fs::path(requested), ec);
    const fs::path name = wanted.filename();
    if (ec || name.empty() || name == "." || name == "..") {
        out.error = "Path must name a file: " + requested;
        return out;
    }
    out.path = ResolveFolder(wanted.parent_path(), ec) / name;
    if (ec) {
        out.error = "Cannot resolve folder of: " + requested;
        return out;
    }
    fs::path root;
    if (!datadir.empty()) {
        root = ResolveFolder(datadir, ec);
        if (ec) root.clear();
    }
    for (auto it = BelowRoot(root, out.path); it != out.path.end(); ++it) {
        if (it->string().rfind('.', 0) != 0) continue;
        if (hidden == HiddenName::AllowDat && std::next(it) == out.path.end() &&
            LowerExtension(out.path) == ".dat") continue;
        out.error = "Hidden files and folders are not allowed in a path: " + requested;
        return out;
    }
    return out;
} catch (const std::exception&) {  // text that is no valid path on this platform
    return {{}, "Invalid file path"};
}

inline CallerPath ResolveNewFile(const std::string& requested, const std::string& datadir,
                                 HiddenName hidden = HiddenName::Refuse) {
    CallerPath out = ResolveCallerPath(requested, datadir, hidden);
    if (!out) return out;
    std::error_code ec;
    if (std::filesystem::symlink_status(out.path, ec).type() != std::filesystem::file_type::not_found)
        out.error = "File already exists: " + requested;
    return out;
}

// As ResolveNewFile, but an ordinary file that already starts with `prefix`
// (an earlier export of the same kind) may be replaced.
inline CallerPath ResolveNewOrSameKind(const std::string& requested, const std::string& datadir,
                                       const std::string& prefix) {
    CallerPath out = ResolveCallerPath(requested, datadir);
    if (!out) return out;
    std::error_code ec;
    const auto type = std::filesystem::symlink_status(out.path, ec).type();
    if (type == std::filesystem::file_type::not_found) return out;
    std::string start(prefix.size(), '\0');
    if (type == std::filesystem::file_type::regular) {
        std::ifstream existing(out.path, std::ios::binary);
        if (existing.read(start.data(), static_cast<std::streamsize>(start.size())) && start == prefix) return out;
    }
    out.error = "File already exists: " + requested;
    return out;
}

inline CallerPath ResolveExistingFile(const std::string& requested, const std::string& datadir) {
    CallerPath out = ResolveCallerPath(requested, datadir);
    if (!out) return out;
    std::error_code ec;
    if (std::filesystem::symlink_status(out.path, ec).type() != std::filesystem::file_type::regular)
        out.error = "File not found: " + requested;
    return out;
}

}  // namespace dinero::rpc
