// Copyright (c) 2026 The Dinero Developers. Distributed under the MIT license.
#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace dinero::daemon {
class NodeIdentity;
}

namespace dinero::p2p {
enum class ServiceKind : uint8_t { Pool = 1, Tower = 2 };

struct ServiceSpec {
    ServiceKind kind{};
    uint16_t port{};
    uint16_t fee_bps{};
    std::string key; // Noise static public key or SHA256 of the HTTPS SPKI, lowercase hex
};

struct ServiceListing {
    ServiceSpec service;
    std::string node; // proven signing identity, 20 bytes as lowercase hex
    std::string ip;   // a canonical numeric address
    uint32_t issued{}, expires{};
    std::string endpoint() const;
};

struct ServiceApproval {
    std::string node, key;
    static std::optional<ServiceApproval> Parse(const std::string &value);
};

// The wire signature binds all service fields and the network. These
// records are hints only. No metadata from another peer can grant consent.
constexpr uint32_t kServiceTTL = 900;
constexpr uint32_t kServiceClockAllowance = 600;
constexpr size_t kMaxServiceWire = 172;
bool PublicServiceIP(const std::string &ip);
bool ValidService(const ServiceSpec &spec);
std::vector<uint8_t> SignService(const daemon::NodeIdentity &identity, uint32_t magic,
                                 const ServiceSpec &spec, const std::string &ip, uint32_t now);
std::optional<ServiceListing> VerifyService(std::span<const uint8_t> wire, uint32_t magic, uint32_t now);

class ServiceDirectory {
  public:
    static constexpr size_t kMaxRecords = 256;
    ServiceDirectory() = default;
    explicit ServiceDirectory(size_t capacity) : capacity_(std::clamp<size_t>(capacity, 3, kMaxRecords)) {}
    // The source is the authenticated forwarding peer, never a field from the wire.
    bool Accept(std::span<const uint8_t> wire, uint32_t magic, uint32_t now, bool local = false,
                const std::string &source = {});
    std::vector<ServiceListing> List(uint32_t now) const;
    std::optional<ServiceListing> Resolve(ServiceKind kind, const ServiceApproval &approval,
                                          uint32_t now, bool *key_changed = nullptr) const;
    // A cursor belongs to exactly one transport session. No echo for duplicates.
    struct Update {
        uint64_t serial;
        std::vector<uint8_t> wire;
    };
    std::vector<Update> Updates(uint64_t after, uint32_t now) const;
    std::string Snapshot(uint32_t now, bool mainnet) const;

  private:
    struct Record {
        ServiceListing listing;
        Update update;
        std::string source;
        bool local;
    };
    const size_t capacity_ = kMaxRecords;
    std::map<std::pair<std::string, ServiceKind>, Record> entries_;
    mutable std::mutex mutex_;
    uint64_t serial_{};
};
} // namespace dinero::p2p
