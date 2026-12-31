// Copyright (c) 2026 The Dinero Developers. Distributed under the MIT license.
#include "wallet/swap/discovered_towers.h"
#include "p2p/service_directory.h"
#include "wallet/swap/tower.h"

#include <openssl/evp.h>
#include <stdexcept>

namespace dinero::swap {
namespace {
// Parse has already checked the exact length and alphabet.
std::string CurlPin(const p2p::ServiceApproval &approval) {
    unsigned char digest[32]{}, encoded[45]{};
    for (size_t i = 0; i < 32; ++i)
        digest[i] = static_cast<unsigned char>(std::stoul(approval.key.substr(2 * i, 2), nullptr, 16));
    const int len = EVP_EncodeBlock(encoded, digest, sizeof(digest));
    if (len != 44) throw std::runtime_error("cannot encode tower pin");
    return "sha256//" + std::string(reinterpret_cast<char *>(encoded), len);
}
} // namespace

DiscoveredTowers MakeDiscoveredTowers(std::shared_ptr<const p2p::ServiceDirectory> directory,
                                      const std::string &approvals,
                                      std::function<BtcHttp(const std::string &)> pinned_http,
                                      std::function<uint32_t()> clock) {
    if (!directory || !pinned_http || !clock)
        throw std::invalid_argument("tower discovery is unavailable");
    const auto comma = approvals.find(',');
    auto a = p2p::ServiceApproval::Parse(approvals.substr(0, comma));
    if (!a) throw std::invalid_argument("expected p2p:<node ID>:<HTTPS SPKI SHA256 hex>");
    std::vector<p2p::ServiceApproval> approved{*a};
    if (comma != std::string::npos) {
        auto b = p2p::ServiceApproval::Parse(approvals.substr(comma + 1));
        if (!b || b->key == a->key || b->node == a->node)
            throw std::invalid_argument("choose up to two distinct tower identities and keys");
        approved.push_back(*b);
    }
    // Resolve again for each request, even if the last POST succeeded.
    // A local receipt never substitutes for a current armed response.
    std::vector<std::function<std::optional<TowerPair>()>> routes;
    std::vector<std::string> targets;
    for (const auto &id : approved) {
        // Bind retry to the original node AND service key. Allow address changes.
        targets.push_back(TowerPackageHash("dinero-watchtower-v1:" + id.node + ":" + id.key));
        const auto http = pinned_http(CurlPin(id));
        routes.push_back([directory, id, clock, http]() -> std::optional<TowerPair> {
            auto route = directory->Resolve(p2p::ServiceKind::Tower, id, clock());
            if (!route) return {};
            const auto url = "https://" + route->endpoint();
            return TowerPair{MakeHttpTowerSink(url, http), MakeHttpTowerAck(url, http)};
        });
    }
    DiscoveredTowers out;
    out.deliver = [routes, targets](const std::string &text, const std::string &retry) {
        bool stored = false;
        std::string missing;
        for (size_t i = 0; i < routes.size(); ++i) {
            if (!retry.empty() && retry != targets[i]) continue;
            try {
                if (auto route = routes[i]()) {
                    route->store(text);
                    stored = true;
                    continue;
                }
            } catch (const std::exception &) { /* try the other approved service */ }
            missing = targets[i];
        }
        if (!stored) throw std::runtime_error("no approved watchtower confirmed this package");
        return missing;
    };
    out.armed = [routes](const std::string &id, const std::string &hash) {
        for (const auto &lookup : routes) {
            try {
                if (auto route = lookup(); route && route->armed(id, hash)) return true;
            } catch (const std::exception &) { /* try the other approved service */
            }
        }
        return false;
    };
    return out;
}
} // namespace dinero::swap
