// Copyright (c) 2026 The Dinero Developers. Distributed under the MIT license.
#pragma once

#include <functional>
#include <stdexcept>
#include <string>
#include <utility>

namespace dinero::swap {
// An empty target starts delivery. An empty result means all requested
// recipients stored the package. Partial success returns a fingerprint
// for the missing one. No receipts must throw.
using TowerDelivery = std::function<std::string(const std::string& package, const std::string& retry_target)>;

inline TowerDelivery SingleDelivery(std::function<void(const std::string&)> sink) {
    if (!sink) return {};
    return [sink = std::move(sink)](const std::string& package, const std::string& target) {
        if (!target.empty()) throw std::runtime_error("the original second watchtower is unavailable");
        sink(package);
        return std::string{};
    };
}
} // namespace dinero::swap
