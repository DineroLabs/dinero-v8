// Copyright (c) 2026 The Dinero Developers. Distributed under the MIT license.
#pragma once

#include "wallet/swap/tower_http.h"
#include "wallet/swap/tower_delivery.h"
#include <ctime>
#include <memory>

namespace dinero::p2p {
class ServiceDirectory;
}

namespace dinero::swap {
// Approvals come from the operator, never from the directory. The HTTP
// factory must enforce the supplied SPKI pin in addition to certificate checks.
struct DiscoveredTowers {
    TowerDelivery deliver;
    std::function<bool(const std::string&, const std::string&)> armed;
};
DiscoveredTowers MakeDiscoveredTowers(
    std::shared_ptr<const p2p::ServiceDirectory> directory, const std::string &approvals,
    std::function<BtcHttp(const std::string &)> pinned_http,
    std::function<uint32_t()> clock = [] { return static_cast<uint32_t>(std::time(nullptr)); });
} // namespace dinero::swap
