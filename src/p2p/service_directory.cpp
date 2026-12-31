// Copyright (c) 2026 The Dinero Developers. Distributed under the MIT license.
#include "p2p/service_directory.h"
#include "daemon/node_identity.h"
#include "dinero/core/crypto/dinero_crypto_minimal.h"
#include "network/endpoint_format.h"
#include "p2p/relay_hint_v2.h"

#include <algorithm>
#include <cstring>
#include <sstream>
#include <tuple>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#endif

namespace dinero::p2p {
namespace {
constexpr char domain[] = "dinero-service-v1";
constexpr size_t body_size = 1 + 4 + 1 + 4 + 4 + 33 + 1 + 16 + 2 + 2 + 32;
static_assert(body_size == 100);
constexpr char alphabet[] = "0123456789abcdef";
std::string Hex(std::span<const uint8_t> bytes) {
    std::string out;
    for (const auto byte : bytes) {
        out += alphabet[byte >> 4];
        out += alphabet[byte & 15];
    }
    return out;
}

bool ValidHex(const std::string &text, size_t size) {
    return text.size() == size && text.find_first_not_of(alphabet) == std::string::npos &&
           text.find_first_not_of('0') != std::string::npos;
}
void Put(std::vector<uint8_t> &v, uint32_t n, unsigned bytes) {
    for (unsigned i = 0; i < bytes; ++i)
        v.push_back(static_cast<uint8_t>(n >> (8 * i)));
}
uint32_t Read(std::span<const uint8_t> v, unsigned bytes) {
    uint32_t n = 0;
    for (unsigned i = 0; i < bytes; ++i)
        n |= uint32_t(v[i]) << (8 * i);
    return n;
}
std::vector<uint8_t> SigningBytes(std::span<const uint8_t> body) {
    std::vector<uint8_t> bytes(domain, domain + sizeof(domain) - 1);
    bytes.insert(bytes.end(), body.begin(), body.end());
    return bytes;
}
bool ParseAddress(const std::string &ip, std::array<uint8_t, 16> &buf, bool v6) {
    if (ip.find('\0') != std::string::npos ||
        inet_pton(v6 ? AF_INET6 : AF_INET, ip.c_str(), buf.data()) != 1)
        return false;
    const std::vector<uint8_t> raw(buf.begin(), buf.begin() + (v6 ? 16 : 4));
    if (!IsPublicRelayAddress(v6 ? NetworkType::IPV6 : NetworkType::IPV4, raw)) return false;
    // Limit IPv6 to global unicast, excluding transition and documentation prefixes.
    if (v6) {
        return (buf[0] & 0xe0) == 0x20 &&
               !(buf[0] == 0x20 &&
                 (buf[1] == 2 || (buf[1] == 1 && (buf[2] < 2 || (buf[2] == 0xd && buf[3] == 0xb8))))) &&
               !(buf[0] == 0x3f && (buf[1] & 0xf0) == 0xf0);
    }
    return !(buf[0] == 192 &&
             ((buf[1] == 0 && (buf[2] == 0 || buf[2] == 2)) || (buf[1] == 88 && buf[2] == 99))) &&
           !(buf[0] == 198 && (buf[1] == 18 || buf[1] == 19 || (buf[1] == 51 && buf[2] == 100))) &&
           !(buf[0] == 203 && buf[1] == 0 && buf[2] == 113);
}
} // namespace

std::string ServiceListing::endpoint() const {
    return network::FormatEndpoint(ip, service.port);
}
bool PublicServiceIP(const std::string &ip) {
    std::array<uint8_t, 16> bytes{};
    return ParseAddress(ip, bytes, ip.find(':') != std::string::npos);
}
bool ValidService(const ServiceSpec &spec) {
    return spec.port && ValidHex(spec.key, 64) &&
           ((spec.kind == ServiceKind::Pool && spec.fee_bps <= 10000) ||
            (spec.kind == ServiceKind::Tower && spec.fee_bps == 0));
}
std::optional<ServiceApproval> ServiceApproval::Parse(const std::string &value) {
    if (value.size() != 105 || value[40] != ':' || !ValidHex(value.substr(0, 40), 40) ||
        !ValidHex(value.substr(41), 64))
        return std::nullopt;
    return ServiceApproval{value.substr(0, 40), value.substr(41)};
}

std::vector<uint8_t> SignService(const daemon::NodeIdentity &id, uint32_t magic, const ServiceSpec &spec,
                                 const std::string &ip, uint32_t now) {
    const bool v6 = ip.find(':') != std::string::npos;
    std::array<uint8_t, 16> raw{};
    if (!ValidService(spec) || !ParseAddress(ip, raw, v6) || now > UINT32_MAX - kServiceTTL) return {};
    std::vector<uint8_t> wire{1};
    Put(wire, magic, 4);
    wire.push_back(static_cast<uint8_t>(spec.kind));
    Put(wire, now, 4);
    Put(wire, now + kServiceTTL, 4);
    const auto &pub = id.get_pubkey_bytes();
    wire.insert(wire.end(), pub.begin(), pub.end());
    wire.push_back(v6 ? 6 : 4);
    wire.insert(wire.end(), raw.begin(), raw.end());
    Put(wire, spec.port, 2);
    Put(wire, spec.fee_bps, 2);
    for (size_t i = 0; i < spec.key.size(); i += 2) {
        const auto hi = std::strchr(alphabet, spec.key[i]) - alphabet;
        const auto lo = std::strchr(alphabet, spec.key[i + 1]) - alphabet;
        wire.push_back(static_cast<uint8_t>(hi * 16 + lo));
    }
    auto data = SigningBytes(wire);
    const auto sig = id.sign_bytes(data.data(), data.size());
    if (sig.empty() || sig.size() > 72) return {};
    wire.insert(wire.end(), sig.begin(), sig.end());
    return wire;
}

std::optional<ServiceListing> VerifyService(std::span<const uint8_t> v, uint32_t magic, uint32_t now) {
    if (v.size() <= body_size || v.size() > kMaxServiceWire || v[0] != 1 ||
        Read(v.subspan(1), 4) != magic)
        return {};
    ServiceListing ad;
    ad.issued = Read(v.subspan(6), 4);
    ad.expires = Read(v.subspan(10), 4);
    if (ad.expires <= now || ad.issued > uint64_t(now) + kServiceClockAllowance ||
        uint64_t(ad.issued) + kServiceTTL != ad.expires)
        return {};
    ad.service = {static_cast<ServiceKind>(v[5]), static_cast<uint16_t>(Read(v.subspan(64), 2)),
                  static_cast<uint16_t>(Read(v.subspan(66), 2)), Hex(v.subspan(68, 32))};
    if (!ValidService(ad.service) || (v[47] != 4 && v[47] != 6)) return {};
    if (v[47] == 4 && !std::all_of(v.begin() + 52, v.begin() + 64, [](uint8_t b) { return b == 0; }))
        return {};
    char ip[INET6_ADDRSTRLEN]{};
    if (!inet_ntop(v[47] == 4 ? AF_INET : AF_INET6, v.data() + 48, ip, sizeof(ip)) ||
        !PublicServiceIP(ip))
        return {};
    ad.ip = ip;
    const auto data = SigningBytes(v.first(body_size));
    const auto *pub = v.data() + 14;
    if ((pub[0] != 2 && pub[0] != 3) ||
        !daemon::NodeIdentity::verify_bytes(data.data(), data.size(), v.data() + body_size,
                                            v.size() - body_size, pub))
        return {};
    std::array<uint8_t, 20> digest{};
    ::HASH160(pub, 33, digest.data());
    ad.node = Hex(digest);
    return ad;
}

bool ServiceDirectory::Accept(std::span<const uint8_t> wire, uint32_t magic, uint32_t now,
                              bool local, const std::string &source) {
    auto ad = VerifyService(wire, magic, now);
    if (!ad) return false;
    std::lock_guard lock(mutex_);
    std::erase_if(entries_, [now](const auto &item) { return item.second.listing.expires <= now; });
    const auto key = std::make_pair(ad->node, ad->service.kind);
    const auto old = entries_.find(key);
    if (old != entries_.end()) {
        if (old->second.listing.issued >= ad->issued || (old->second.local && !local)) return false;
    } else if (entries_.size() >= capacity_ - 2) {
        // Keep space for our two local roles. Rotate the oldest listing
        // from the largest source group, preferring our own group on ties.
        std::map<std::string, size_t> counts;
        size_t remote = 0;
        for (const auto &[_, record] : entries_) {
            if (record.local) continue;
            ++counts[record.source];
            ++remote;
        }
        if ((!local && remote >= capacity_ - 2) || entries_.size() >= capacity_) {
            auto victim = entries_.end();
            const auto priority = [&](const Record &record) {
                return std::tuple{counts.at(record.source), !local && record.source == source,
                                  serial_ - record.update.serial};
            };
            for (auto it = entries_.begin(); it != entries_.end(); ++it) {
                if (it->second.local) continue;
                if (victim == entries_.end() || priority(it->second) > priority(victim->second))
                    victim = it;
            }
            if (victim == entries_.end()) return false;
            entries_.erase(victim);
        }
    }
    entries_[key] = Record{*ad, {++serial_, {wire.begin(), wire.end()}}, source, local};
    return true;
}

std::vector<ServiceListing> ServiceDirectory::List(uint32_t now) const {
    std::lock_guard lock(mutex_);
    std::vector<ServiceListing> result;
    for (const auto &[key, record] : entries_) {
        if (record.listing.expires > now && record.listing.issued <= uint64_t(now) + kServiceClockAllowance)
            result.push_back(record.listing);
    }
    return result;
}

std::optional<ServiceListing>
ServiceDirectory::Resolve(ServiceKind kind, const ServiceApproval &approval, uint32_t now,
                          bool *key_changed) const {
    if (key_changed) *key_changed = false;
    std::lock_guard lock(mutex_);
    const auto it = entries_.find({approval.node, kind});
    if (it == entries_.end()) return {};
    const auto &ad = it->second.listing;
    if (ad.expires <= now || ad.issued > uint64_t(now) + kServiceClockAllowance) return {};
    if (ad.service.key != approval.key) {
        if (key_changed) *key_changed = true;
        return {};
    }
    return ad;
}

std::vector<ServiceDirectory::Update> ServiceDirectory::Updates(uint64_t after, uint32_t now) const {
    std::lock_guard lock(mutex_);
    std::vector<Update> result;
    for (const auto &[key, record] : entries_) {
        if (record.update.serial > after && record.listing.expires > now &&
            record.listing.issued <= uint64_t(now) + kServiceClockAllowance)
            result.push_back(record.update);
    }
    std::sort(result.begin(), result.end(),
              [](const auto &a, const auto &b) { return a.serial < b.serial; });
    return result;
}

// The only string values are protocol constants, validated lowercase hex
// and numeric socket addresses formatted locally. No arbitrary peer text.
std::string ServiceDirectory::Snapshot(uint32_t now, bool mainnet) const {
    std::ostringstream out;
    out << R"({"version":1,"network":")" << (mainnet ? "mainnet" : "test") << R"(","services":[)";
    bool first = true;
    for (const auto &ad : List(now)) {
        if (!first) out << ',';
        first = false;
        out << R"({"kind":")" << (ad.service.kind == ServiceKind::Pool ? "pool" : "tower")
            << R"(","node":")" << ad.node << R"(","endpoint":")" << ad.endpoint() << R"(","key":")"
            << ad.service.key << R"(","fee_bps":)" << ad.service.fee_bps << R"(,"issued":)" << ad.issued
            << R"(,"expires":)" << ad.expires << '}';
    }
    out << "]}\n";
    return out.str();
}
} // namespace dinero::p2p
