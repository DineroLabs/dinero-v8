// Copyright (c) 2026 The Dinero Developers. Distributed under the MIT license.
#include "wallet/swap/discovered_towers.h"
#include "p2p/service_directory.h"
#include "wallet/swap/tower.h"

#include <openssl/evp.h>
#include <stdexcept>
#include <utility>
#include <vector>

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

TowerClient MakeDiscoveredTowers(std::shared_ptr<const p2p::ServiceDirectory> directory,
                                 const std::string &approvals,
                                 std::function<BtcHttp(const std::string &)> pinned_http,
                                 std::function<uint32_t()> clock,
                                 std::function<std::string()> mainnet_tower_ip) {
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
    std::vector<TowerRecipient> recipients;
    for (const auto &id : approved) {
        // Bind retry to the original node AND service key. Allow address changes.
        const auto target = TowerPackageHash("dinero-watchtower-v1:" + id.node + ":" + id.key);
        const auto http = pinned_http(CurlPin(id));
        auto url = [directory, id, clock, mainnet_tower_ip]() -> std::string {
            bool key_changed = false;
            const auto route = directory->Resolve(p2p::ServiceKind::Tower, id, clock(), &key_changed);
            if (route) return "https://" + route->endpoint();
            // Use the numeric certificate and the same pinned HTTP client on both routes.
            if (!key_changed && mainnet_tower_ip &&
                id.node == "706080cc098b9b657d33d29a1776bbae9f4480a6" &&
                id.key == "2496a5f4dd90e883d1c6f4cb731d2a83cf48cd5469818f322a64a441bdebd976") {
                const auto ip = mainnet_tower_ip();
                if (ip.find(':') == std::string::npos && p2p::PublicServiceIP(ip))
                    return "https://" + ip + ":443";
            }
            throw std::runtime_error("no current route to the approved watchtower");
        };
        recipients.push_back({
            target,
            [url, http](const std::string &text) { MakeHttpTowerSink(url(), http)(text); },
            [url, http](const std::string &swap, const std::string &hash) {
                return MakeHttpTowerAck(url(), http)(swap, hash);
            }});
    }
    return MakeTowerClient(std::move(recipients));
}
} // namespace dinero::swap
