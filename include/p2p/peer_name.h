// Copyright (c) 2026 The Dinero Developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#pragma once

#include <string_view>

namespace dinero::p2p {

// This is public, self-reported display text. Never use it as a node identity.
inline bool ValidPeerName(std::string_view name) {
    constexpr std::string_view allowed =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789 _-";
    return !name.empty() && name.size() <= 24 && name.front() != ' ' && name.back() != ' ' &&
           name.find("  ") == std::string_view::npos &&
           name.find_first_not_of(allowed) == std::string_view::npos;
}

} // namespace dinero::p2p
