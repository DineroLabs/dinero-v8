// Copyright (c) 2026 The Dinero Developers. Distributed under the MIT license.
#pragma once

#include "daemon/node_identity.h"
#include "p2p/service_directory.h"
#include "wallet/swap/btc_http_curl.h"
#include "wallet/swap/discovered_towers.h"

#include <filesystem>
#include <stdexcept>

namespace dinero::swap::test {
// Two independent signed listings. The test-only transport maps the exact
// approved routes to the two local regtest intakes. No external HTTP or DNS.
// SwapBtcHttp separately checks numeric-IP TLS certificates and SPKI pins.
inline DiscoveredTowers LocalTowers(const std::string& dir, int firstPort, int secondPort) {
    using namespace dinero::p2p;
    daemon::NodeIdentity a, b;
    const auto directory = std::make_shared<ServiceDirectory>();
    const ServiceSpec first{ServiceKind::Tower, 443, 0, std::string(64, 'a')};
    const ServiceSpec second{ServiceKind::Tower, 443, 0, std::string(64, 'b')};
    const auto now = static_cast<uint32_t>(std::time(nullptr));
    if (!a.initialize(dir + "/first") || !b.initialize(dir + "/second") ||
        !directory->Accept(SignService(a, 5, first, "8.8.8.1", now), 5, now) ||
        !directory->Accept(SignService(b, 5, second, "8.8.8.2", now), 5, now))
        throw std::runtime_error("regtest tower discovery failed");
    const auto approvals = a.get_node_id() + ":" + first.key + "," + b.get_node_id() + ":" + second.key;
    return MakeDiscoveredTowers(directory, approvals, [=](const std::string& pin) {
        const bool primary = pin == "sha256//qqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqqo=";
        if (!primary && pin != "sha256//u7u7u7u7u7u7u7u7u7u7u7u7u7u7u7u7u7u7u7u7u7s=")
            throw std::runtime_error("unexpected tower pin");
        const std::string origin = primary ? "https://8.8.8.1:443" : "https://8.8.8.2:443";
        const auto local = "http://127.0.0.1:" + std::to_string(primary ? firstPort : secondPort);
        auto translate = [=](const std::string& url) {
            if (url.rfind(origin + "/v1/", 0) != 0) throw std::runtime_error("wrong tower route");
            return local + url.substr(origin.size());
        };
        const auto http = MakeBtcHttp();
        BtcHttp transport;
        transport.post = [=](const std::string& url, const std::string& body) {
            return http.post(translate(url), body);
        };
        transport.get = [=](const std::string& url) {
            // Hold responses until the shell has stopped one tower and its
            // intake. The wallet must then get a real ack from the survivor.
            if (!std::filesystem::exists(dir + "/tower-stopped")) return BtcHttpResponse{};
            return http.get(translate(url));
        };
        return transport;
    });
}
}  // namespace dinero::swap::test
