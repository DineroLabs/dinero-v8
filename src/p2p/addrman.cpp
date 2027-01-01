#include "p2p/addrman.h"
#include "network/endpoint_format.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#endif
#include <cstdio>
#include <algorithm>
#include <fstream>
#include <sstream>
#include <ctime>
#include <random>
#include <unordered_set>

namespace dinero {
namespace p2p {

// Architecture V3: Global removed - use AddressManagerService instead
// std::unique_ptr<AddressManager> g_addrman;

// NetworkAddress implementation
namespace {

using Clock = std::chrono::system_clock;
constexpr auto kProofLifetime = std::chrono::hours(7 * 24);
constexpr uint32_t kMaxAttempts = 256;
constexpr const char* kHistoryHeader = "# DINERO_LOCAL_PEER_HISTORY_V1";

bool ValidIdentity(const std::string& identity) {
    return identity.size() == 40 &&
           identity.find_first_not_of("0123456789abcdef") == std::string::npos &&
           identity.find_first_not_of('0') != std::string::npos;
}

bool ParseV6(const std::string& ip, in6_addr* out) {
    return ip.find(':') != std::string::npos && inet_pton(AF_INET6, ip.c_str(), out) == 1;
}

bool IsV4Mapped(const in6_addr& a) {
    for (int i = 0; i < 10; ++i) if (a.s6_addr[i] != 0) return false;
    return a.s6_addr[10] == 0xff && a.s6_addr[11] == 0xff;
}

std::string MappedV4String(const in6_addr& a) {
    char buf[INET_ADDRSTRLEN] = {0};
    inet_ntop(AF_INET, a.s6_addr + 12, buf, sizeof(buf));
    return buf;
}

// Not reachable on the public internet: unspecified, loopback, link-local
// fe80::/10, unique-local fc00::/7, documentation 2001:db8::/32.
bool IsNonRoutableV6(const in6_addr& a) {
    bool all_zero = true;
    for (int i = 0; i < 15; ++i) if (a.s6_addr[i] != 0) all_zero = false;
    if (all_zero && (a.s6_addr[15] == 0 || a.s6_addr[15] == 1)) return true;
    if (a.s6_addr[0] == 0xfe && (a.s6_addr[1] & 0xc0) == 0x80) return true;
    if ((a.s6_addr[0] & 0xfe) == 0xfc) return true;
    return a.s6_addr[0] == 0x20 && a.s6_addr[1] == 0x01 && a.s6_addr[2] == 0x0d &&
           a.s6_addr[3] == 0xb8;
}

}  // namespace

std::string AddrManNetGroup(const std::string& ip) {
    in6_addr a{};
    if (ParseV6(ip, &a)) {
        if (IsV4Mapped(a)) return AddrManNetGroup(MappedV4String(a));
        char buf[16];
        std::snprintf(buf, sizeof(buf), "v6:%02x%02x%02x%02x", a.s6_addr[0], a.s6_addr[1],
                      a.s6_addr[2], a.s6_addr[3]);
        return buf;
    }
    auto dot1 = ip.find('.');
    if (dot1 == std::string::npos) return ip;
    auto dot2 = ip.find('.', dot1 + 1);
    if (dot2 == std::string::npos) return ip;
    return ip.substr(0, dot2);  // "192.168" from "192.168.1.100"
}

std::string NetworkAddress::toString() const {
    return dinero::network::FormatEndpoint(ip, port);
}

bool NetworkAddress::isValid() const {
    if (ip.empty() || port == 0) return false;
    in6_addr v6{};
    if (ip.find(':') != std::string::npos) return ParseV6(ip, &v6);
    
    // Basic IP validation (IPv4 for now)
    std::istringstream iss(ip);
    std::string segment;
    int count = 0;
    
    while (std::getline(iss, segment, '.')) {
        if (++count > 4) return false;
        try {
            int val = std::stoi(segment);
            if (val < 0 || val > 255) return false;
        } catch (...) {
            return false;
        }
    }
    
    return count == 4;
}

bool NetworkAddress::isRoutable() const {
    if (!isValid()) return false;
    in6_addr v6{};
    if (ParseV6(ip, &v6)) {
        if (IsV4Mapped(v6)) {
            NetworkAddress v4 = *this;
            v4.ip = MappedV4String(v6);
            return v4.isRoutable();
        }
        return !IsNonRoutableV6(v6);
    }
    
    // Check for non-routable addresses
    if (ip.substr(0, 3) == "10." ||
        ip.substr(0, 8) == "192.168." ||
        ip.substr(0, 7) == "172.16." ||
        ip == "127.0.0.1" ||
        ip == "0.0.0.0") {
        return false;
    }
    
    return true;
}

bool NetworkAddress::isLocal() const {
    return ip == "127.0.0.1" || ip == "::1" || ip.substr(0, 3) == "10." || ip.substr(0, 8) == "192.168.";
}

bool NetworkAddress::operator==(const NetworkAddress& other) const {
    return ip == other.ip && port == other.port;
}

bool NetworkAddress::operator<(const NetworkAddress& other) const {
    if (ip != other.ip) return ip < other.ip;
    return port < other.port;
}

// AddressEntry implementation
void AddressEntry::updateSuccessRate() {
    if (attempts == 0) {
        success_rate = 0.0;
    } else {
        success_rate = static_cast<double>(successes) / attempts;
    }
}

double AddressEntry::proofPreference(Clock::time_point now) const {
    // One non-stacking routing preference, fading to neutral over a week.
    if (last_proof_height == 0 || last_proof > now || now - last_proof >= kProofLifetime) {
        return 1.0;
    }
    const auto age = std::chrono::duration<double>(now - last_proof);
    return 1.0 + 0.25 * (1.0 - age / kProofLifetime);
}

bool AddressEntry::shouldRetry() const {
    if (is_banned || is_terrible) return false;
    
    auto now = std::chrono::system_clock::now();
    auto retry_delay = getRetryDelay();
    
    return (now - last_try) >= retry_delay;
}

std::chrono::seconds AddressEntry::getRetryDelay() const {
    // Exponential backoff based on failures
    // Historical failures influence weight, not the next session's retry timer.
    const uint32_t failures = consecutive_failures;
    if (failures == 0) return std::chrono::seconds(60);  // 1 minute for successful addresses
    
    // Exponential backoff: 2^failures minutes, capped at 24 hours
    uint32_t delay_minutes = std::min(static_cast<uint32_t>(1 << std::min(failures, 10u)), 24u * 60u);
    return std::chrono::seconds(delay_minutes * 60);
}

// AddressManager implementation
AddressManager::AddressManager() 
    : max_new_addresses_(DEFAULT_MAX_NEW)
    , max_tried_addresses_(DEFAULT_MAX_TRIED)
    , default_ban_duration_(DEFAULT_BAN_DURATION)
    , terrible_threshold_(DEFAULT_TERRIBLE_THRESHOLD)
    , rng_(std::random_device{}()) {
}

AddressManager::~AddressManager() = default;

void AddressManager::addAddresses(const std::vector<NetworkAddress>& addresses, const std::string& source_peer) {
    std::lock_guard<std::mutex> lock(mutex_);

    for (const auto& addr : addresses) {
        if (!isValidAddress(addr)) {
            continue;
        }
        const std::string key = getAddressKey(addr);

        // Re-advertisement of a known address: refresh last_seen and,
        // when the source carried real service info, update the stored
        // flags — this is how a peer's NODE_RELAY bit reaches addrman.
        // SET (not OR) so a service a peer drops is reflected; services
        // == 0 is treated as "unknown" (legacy `addr` has no services
        // field) and left alone so it can't wipe known flags.
        if (isDuplicate(addr)) {
            AddressEntry* existing = nullptr;
            if (auto it = new_addresses_.find(key); it != new_addresses_.end()) {
                existing = &it->second;
            } else if (auto it2 = tried_addresses_.find(key);
                       it2 != tried_addresses_.end()) {
                existing = &it2->second;
            }
            if (existing) {
                existing->last_seen = std::chrono::system_clock::now();
                existing->ref_count++;
                if (addr.services != 0) {
                    existing->addr.services = addr.services;
                }
            }
            continue;
        }

        // Eclipse prevention: limit addresses per /16 subnet
        std::string subnet = extractSubnet16(addr.ip);
        if (countInSubnet16(new_addresses_, subnet) >= MAX_PER_SUBNET16_NEW) {
            continue;  // Skip — /16 subnet saturated in new pool
        }

        AddressEntry entry;
        entry.addr = addr;
        entry.first_seen = std::chrono::system_clock::now();
        entry.last_seen = entry.first_seen;
        entry.ref_count = 1;

        new_addresses_[key] = entry;
        total_added_++;

        // Evict oldest if we exceed capacity
        if (new_addresses_.size() > max_new_addresses_) {
            evictOldest(AddressPool::NEW);
        }
    }
}

void AddressManager::addAddress(const NetworkAddress& addr, const std::string& source_peer) {
    addAddresses({addr}, source_peer);
}

std::vector<NetworkAddress> AddressManager::getAddresses(size_t count) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<NetworkAddress> result;
    std::unordered_set<std::string> used_subnets;  // Eclipse prevention: subnet diversity

    // Try to get addresses from both pools
    const size_t tried_count = new_addresses_.empty() ? count : (count + 1) / 2;
    const size_t new_count = count;  // Fill any unused tried slots from new peers.

    // Get from tried pool first (more reliable)
    // Allow up to 3x attempts to find diverse subnets
    for (size_t attempts = 0; attempts < tried_count * 3 && result.size() < tried_count && !tried_addresses_.empty(); ++attempts) {
        try {
            NetworkAddress addr = selectFromTried();
            if (addr.isValid()) {
                std::string subnet = extractSubnet16(addr.ip);
                if (used_subnets.count(subnet) == 0) {
                    used_subnets.insert(subnet);
                    result.push_back(addr);
                }
            }
        } catch (...) {
            break;
        }
    }

    // Fill remaining from new pool
    for (size_t attempts = 0; attempts < new_count * 3 && result.size() < count && !new_addresses_.empty(); ++attempts) {
        try {
            NetworkAddress addr = selectFromNew();
            if (addr.isValid()) {
                std::string subnet = extractSubnet16(addr.ip);
                if (used_subnets.count(subnet) == 0) {
                    used_subnets.insert(subnet);
                    result.push_back(addr);
                }
            }
        } catch (...) {
            break;
        }
    }

    return result;
}

std::vector<NetworkAddress> AddressManager::getNewAddressesForFeeler(size_t count) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<NetworkAddress> result;
    std::unordered_set<std::string> used_subnets;

    // Draw only from NEW. Bound retries so a pool containing only banned,
    // terrible, or backoff-limited entries cannot spin indefinitely.
    for (size_t attempts = 0;
         attempts < count * 8 && result.size() < count && !new_addresses_.empty();
         ++attempts) {
        NetworkAddress addr;
        try {
            addr = selectFromNew();
        } catch (...) {
            break;
        }
        const AddressEntry* entry = findAddress(addr);
        if (!entry || !entry->shouldRetry() || !addr.isRoutable()) {
            continue;
        }
        const std::string subnet = extractSubnet16(addr.ip);
        if (used_subnets.insert(subnet).second) {
            result.push_back(addr);
        }
    }
    return result;
}

std::vector<NetworkAddress> AddressManager::getAddressesByService(
    uint64_t service_bit, size_t count) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<NetworkAddress> result;
    std::unordered_set<std::string> used_subnets;  // /16 spread

    auto scan = [&](const std::unordered_map<std::string, AddressEntry>& pool) {
        for (const auto& kv : pool) {
            if (result.size() >= count) return;
            const AddressEntry& entry = kv.second;
            if (entry.is_terrible || entry.is_banned) continue;
            if ((entry.addr.services & service_bit) == 0) continue;
            if (!entry.addr.isRoutable()) continue;
            const std::string subnet = extractSubnet16(entry.addr.ip);
            if (used_subnets.count(subnet) != 0) continue;
            used_subnets.insert(subnet);
            result.push_back(entry.addr);
        }
    };
    scan(tried_addresses_);  // prefer previously-connected peers
    scan(new_addresses_);
    return result;
}

std::optional<uint64_t> AddressManager::getServices(const std::string& ip, uint16_t port) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::string key = dinero::network::FormatEndpoint(ip, port);
    for (const auto* pool : {&tried_addresses_, &new_addresses_}) {
        auto it = pool->find(key);
        if (it != pool->end()) return it->second.addr.services;
    }
    return std::nullopt;
}

size_t AddressManager::countAddressesByService(uint64_t service_bit) const {
    std::lock_guard<std::mutex> lock(mutex_);
    size_t count = 0;

    auto scan = [&](const std::unordered_map<std::string, AddressEntry>& pool) {
        for (const auto& kv : pool) {
            const AddressEntry& entry = kv.second;
            if (entry.is_terrible || entry.is_banned) continue;
            if ((entry.addr.services & service_bit) == 0) continue;
            if (!entry.addr.isRoutable()) continue;
            ++count;
        }
    };

    scan(tried_addresses_);
    scan(new_addresses_);
    return count;
}

std::vector<NetworkAddress> AddressManager::getAdvertisableAddresses(size_t count) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<NetworkAddress> result;
    
    // Collect good addresses from tried pool
    std::vector<std::pair<double, NetworkAddress>> candidates;
    
    for (const auto& [key, entry] : tried_addresses_) {
        if (!entry.is_terrible && !entry.is_banned && entry.addr.isRoutable()) {
            double priority = calculatePriority(entry);
            candidates.emplace_back(priority, entry.addr);
        }
    }
    
    // Sort by priority and take top candidates
    std::sort(candidates.begin(), candidates.end(), std::greater<>());
    
    size_t take_count = std::min(count, candidates.size());
    for (size_t i = 0; i < take_count; ++i) {
        result.push_back(candidates[i].second);
    }
    
    return result;
}

void AddressManager::markAttempt(const NetworkAddress& addr, bool success,
                                 const std::string& proven_identity) {
    std::lock_guard<std::mutex> lock(mutex_);
    
    AddressEntry* entry = findAddress(addr);
    if (!entry) return;
    
    // Bound the influence of old sessions and prevent counter overflow.
    if (entry->attempts >= kMaxAttempts) {
        entry->attempts /= 2;
        entry->successes /= 2;
    }
    entry->attempts++;
    entry->last_try = std::chrono::system_clock::now();
    total_attempts_++;
    
    if (success) {
        entry->successes++;
        entry->last_success = entry->last_try;
        total_successes_++;
        entry->consecutive_failures = 0;
        if (entry->proven_identity != proven_identity) {
            entry->last_proof = {};
            entry->last_proof_height = 0;
            entry->proven_identity = ValidIdentity(proven_identity) ? proven_identity : "";
        }
    } else {
        entry->consecutive_failures = std::min(entry->consecutive_failures + 1, 10u);
    }

    entry->updateSuccessRate();
    
    // Mark as terrible if too many failures
    if (entry->attempts >= terrible_threshold_ && entry->success_rate < 0.1) {
        entry->is_terrible = true;
    }

    // Promotion copies the entry and can erase its original storage. Finish
    // recording the outcome first so the tried pool inherits the full history.
    if (success) {
        moveToTried(addr);
    }
}

void AddressManager::markGood(const NetworkAddress& addr, const std::string& proven_identity) {
    markAttempt(addr, true, proven_identity);
}

bool AddressManager::recordVerifiedProof(const NetworkAddress& addr,
                                         const std::string& identity, uint32_t height) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = tried_addresses_.find(getAddressKey(addr));
    if (it == tried_addresses_.end()) return false;
    auto& entry = it->second;
    if (identity.empty() || entry.proven_identity != identity ||
        entry.is_banned || entry.is_terrible || height <= entry.last_proof_height) {
        return false;
    }
    entry.last_proof = Clock::now();
    entry.last_proof_height = height;
    return true;
}

double AddressManager::proofPreference(const NetworkAddress& addr) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = tried_addresses_.find(getAddressKey(addr));
    if (it == tried_addresses_.end() || it->second.is_banned || it->second.is_terrible) {
        return 1.0;
    }
    return it->second.proofPreference(Clock::now());
}

void AddressManager::recordConnectedActivity(const std::string& endpoint,
                                              Clock::time_point last_message) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = tried_addresses_.find(endpoint);
    if (it == tried_addresses_.end() || last_message > Clock::now()) return;
    auto& entry = it->second;
    if (entry.is_banned || entry.is_terrible || last_message <= entry.last_success) return;
    // A long-lived session is still reachable. Do not count a message as
    // another successful dial or as another proof.
    entry.last_success = last_message;
    entry.last_seen = std::max(entry.last_seen, last_message);
}

void AddressManager::markTerrible(const NetworkAddress& addr) {
    std::lock_guard<std::mutex> lock(mutex_);
    
    AddressEntry* entry = findAddress(addr);
    if (entry) {
        entry->is_terrible = true;
    }
}

void AddressManager::banAddress(const NetworkAddress& addr, std::chrono::seconds duration) {
    std::lock_guard<std::mutex> lock(mutex_);
    
    std::string key = getAddressKey(addr);
    auto ban_until = std::chrono::system_clock::now() + duration;
    banned_addresses_[key] = ban_until;
    
    AddressEntry* entry = findAddress(addr);
    if (entry) {
        entry->is_banned = true;
        entry->ban_until = ban_until;
    }
}

bool AddressManager::isBanned(const NetworkAddress& addr) const {
    std::lock_guard<std::mutex> lock(mutex_);
    
    std::string key = getAddressKey(addr);
    auto it = banned_addresses_.find(key);
    if (it == banned_addresses_.end()) return false;
    
    auto now = std::chrono::system_clock::now();
    return now < it->second;
}

AddressManager::AddrmanStats AddressManager::getStats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    
    AddrmanStats stats;
    stats.total_addresses = new_addresses_.size() + tried_addresses_.size();
    stats.new_addresses = new_addresses_.size();
    stats.tried_addresses = tried_addresses_.size();
    
    size_t terrible_count = 0;
    size_t banned_count = 0;
    double total_success_rate = 0.0;
    size_t success_rate_count = 0;
    
    auto now = std::chrono::system_clock::now();
    
    for (const auto& [key, entry] : tried_addresses_) {
        if (entry.is_terrible) terrible_count++;
        if (entry.is_banned && now < entry.ban_until) banned_count++;
        if (entry.attempts > 0) {
            total_success_rate += entry.success_rate;
            success_rate_count++;
        }
    }
    
    for (const auto& [key, ban_time] : banned_addresses_) {
        if (now < ban_time) banned_count++;
    }
    
    stats.terrible_addresses = terrible_count;
    stats.banned_addresses = banned_count;
    stats.avg_success_rate = success_rate_count > 0 ? total_success_rate / success_rate_count : 0.0;
    
    return stats;
}

std::string AddressManager::localHistory() const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto now = Clock::now();
    std::ostringstream out;
    out << kHistoryHeader << '\n';
    for (const auto& [key, entry] : tried_addresses_) {
        if (entry.is_banned || entry.is_terrible || !entry.successes ||
            entry.last_success > now || now - entry.last_success > ADDRESS_EXPIRE_TIME) {
            continue;
        }
        out << key << ' ' << entry.attempts << ' ' << entry.successes << ' '
            << Clock::to_time_t(entry.last_success);
        if (entry.proofPreference(now) > 1.0) {
            out << ' ' << entry.proven_identity << ' ' << entry.last_proof_height
                << ' ' << Clock::to_time_t(entry.last_proof);
        } else {
            out << " - 0 0";
        }
        out << '\n';
    }
    return out.str();
}

void AddressManager::restoreLocalHistory(std::istream& input) {
    // Called at startup *after* peers.dat. A history record can never create
    // an address, mark it as a seed, provide services or override a current try.
    std::string line;
    if (!std::getline(input, line) || line != kHistoryHeader) return;
    const auto now = Clock::now();
    const int64_t latest = Clock::to_time_t(now);
    const int64_t oldest = Clock::to_time_t(now - ADDRESS_EXPIRE_TIME);
    const int64_t proof_cutoff = Clock::to_time_t(now - kProofLifetime);
    std::lock_guard<std::mutex> lock(mutex_);
    for (size_t i = 0; i < max_tried_addresses_ && std::getline(input, line); ++i) {
        if (line.size() > 192) continue;
        std::istringstream row(line);
        std::string key, identity, extra;
        int64_t attempts, successes, success_time, height, proof_time;
        if (!(row >> key >> attempts >> successes >> success_time >> identity >> height >> proof_time) ||
            (row >> extra) || attempts < 1 || attempts > kMaxAttempts ||
            successes < 1 || successes > attempts || success_time < oldest || success_time > latest ||
            height < 0 || height > UINT32_MAX || proof_time < 0 || proof_time > latest) {
            continue;
        }
        if (height == 0 ? (identity != "-" || proof_time != 0)
                        : (!ValidIdentity(identity) || proof_time == 0)) continue;
        const auto it = new_addresses_.find(key);
        if (it == new_addresses_.end() || it->second.attempts || it->second.is_banned ||
            it->second.is_terrible || !it->second.addr.isRoutable()) continue;

        // Promotion still applies the normal per-network limits. Do not keep
        // a reference into new_addresses_ across this call.
        const NetworkAddress addr = it->second.addr;
        moveToTried(addr);
        auto restored = tried_addresses_.find(key);
        if (restored == tried_addresses_.end()) continue;
        auto& entry = restored->second;
        entry.attempts = static_cast<uint32_t>(attempts);
        entry.successes = static_cast<uint32_t>(successes);
        entry.last_success = Clock::from_time_t(success_time);
        entry.last_seen = entry.last_success;
        entry.updateSuccessRate();
        if (height > 0 && proof_time > proof_cutoff) {
            entry.proven_identity = identity;
            entry.last_proof_height = static_cast<uint32_t>(height);
            entry.last_proof = Clock::from_time_t(proof_time);
        }
    }
}

void AddressManager::performMaintenance() {
    std::lock_guard<std::mutex> lock(mutex_);
    cleanupExpired();
    updateStatistics();
}

void AddressManager::clearBanned() {
    std::lock_guard<std::mutex> lock(mutex_);
    banned_addresses_.clear();
    
    for (auto& [key, entry] : new_addresses_) {
        entry.is_banned = false;
    }
    for (auto& [key, entry] : tried_addresses_) {
        entry.is_banned = false;
    }
}

void AddressManager::clearTerrible() {
    std::lock_guard<std::mutex> lock(mutex_);
    
    for (auto& [key, entry] : new_addresses_) {
        entry.is_terrible = false;
    }
    for (auto& [key, entry] : tried_addresses_) {
        entry.is_terrible = false;
    }
}

// Private methods
void AddressManager::moveToTried(const NetworkAddress& addr) {
    std::string key = getAddressKey(addr);
    auto it = new_addresses_.find(key);
    if (it == new_addresses_.end()) return;

    // Eclipse prevention: limit addresses per /16 subnet in tried pool
    std::string subnet = extractSubnet16(addr.ip);
    if (countInSubnet16(tried_addresses_, subnet) >= MAX_PER_SUBNET16_TRIED) {
        return;  // Keep in new pool — /16 subnet saturated in tried pool
    }

    AddressEntry entry = it->second;
    new_addresses_.erase(it);

    tried_addresses_[key] = entry;

    // Evict oldest if we exceed capacity
    if (tried_addresses_.size() > max_tried_addresses_) {
        evictOldest(AddressPool::TRIED);
    }
}

void AddressManager::evictOldest(AddressPool pool) {
    auto& pool_map = (pool == AddressPool::NEW) ? new_addresses_ : tried_addresses_;
    if (pool_map.empty()) return;
    
    // Find oldest entry
    auto oldest_it = pool_map.begin();
    for (auto it = pool_map.begin(); it != pool_map.end(); ++it) {
        if (it->second.first_seen < oldest_it->second.first_seen) {
            oldest_it = it;
        }
    }
    
    pool_map.erase(oldest_it);
}

NetworkAddress AddressManager::selectFromNew() {
    if (new_addresses_.empty()) return {};
    
    std::uniform_int_distribution<size_t> dist(0, new_addresses_.size() - 1);
    auto it = new_addresses_.begin();
    std::advance(it, dist(rng_));
    if (it->second.is_banned || it->second.is_terrible) return {};
    return it->second.addr;
}

NetworkAddress AddressManager::selectFromTried() {
    if (tried_addresses_.empty()) return {};
    
    // Weighted selection based on success rate
    std::vector<std::pair<double, NetworkAddress>> candidates;
    
    const auto now = Clock::now();
    for (const auto& [key, entry] : tried_addresses_) {
        if (entry.shouldRetry()) {
            // Only the local dial draw sees proof preference. Never gossip it.
            const double priority = calculatePriority(entry) * entry.proofPreference(now);
            candidates.emplace_back(priority, entry.addr);
        }
    }

    // An empty eligible set must not bypass bans or retry delays.
    if (candidates.empty()) return {};

    // Weighted random selection
    double total_weight = 0.0;
    for (const auto& [weight, addr] : candidates) {
        total_weight += weight;
    }
    
    std::uniform_real_distribution<double> weight_dist(0.0, total_weight);
    double target = weight_dist(rng_);
    
    double current_weight = 0.0;
    for (const auto& [weight, addr] : candidates) {
        current_weight += weight;
        if (current_weight >= target) {
            return addr;
        }
    }
    
    return candidates.back().second;
}

double AddressManager::calculatePriority(const AddressEntry& entry) const {
    double priority = 1.0;
    
    // Boost based on success rate
    priority *= (1.0 + entry.success_rate);
    
    // Boost recent successful connections
    auto now = std::chrono::system_clock::now();
    auto hours_since_success = std::chrono::duration_cast<std::chrono::hours>(now - entry.last_success).count();
    if (hours_since_success < 24) {
        priority *= 2.0;
    }
    
    // Penalize old addresses
    auto days_since_seen = std::chrono::duration_cast<std::chrono::hours>(now - entry.last_seen).count() / 24;
    if (days_since_seen > 7) {
        priority *= 0.5;
    }
    
    return priority;
}

bool AddressManager::isValidAddress(const NetworkAddress& addr) const {
    return addr.isValid() && addr.isRoutable();
}

bool AddressManager::isDuplicate(const NetworkAddress& addr) const {
    std::string key = getAddressKey(addr);
    return new_addresses_.find(key) != new_addresses_.end() ||
           tried_addresses_.find(key) != tried_addresses_.end();
}

void AddressManager::cleanupExpired() {
    auto now = std::chrono::system_clock::now();
    
    // Remove expired bans
    for (auto it = banned_addresses_.begin(); it != banned_addresses_.end();) {
        if (now >= it->second) {
            it = banned_addresses_.erase(it);
        } else {
            ++it;
        }
    }
    
    // Remove very old addresses
    auto expire_time = now - ADDRESS_EXPIRE_TIME;
    
    for (auto it = new_addresses_.begin(); it != new_addresses_.end();) {
        if (it->second.last_seen < expire_time) {
            it = new_addresses_.erase(it);
        } else {
            ++it;
        }
    }
}

void AddressManager::updateStatistics() {
    // Statistics are updated in real-time via atomic counters
}

std::string AddressManager::getAddressKey(const NetworkAddress& addr) const {
    return addr.toString();
}

AddressEntry* AddressManager::findAddress(const NetworkAddress& addr) {
    std::string key = getAddressKey(addr);
    
    auto it = new_addresses_.find(key);
    if (it != new_addresses_.end()) {
        return &it->second;
    }
    
    auto it2 = tried_addresses_.find(key);
    if (it2 != tried_addresses_.end()) {
        return &it2->second;
    }
    
    return nullptr;
}

const AddressEntry* AddressManager::findAddress(const NetworkAddress& addr) const {
    return const_cast<AddressManager*>(this)->findAddress(addr);
}

std::string AddressManager::extractSubnet16(const std::string& ip) {
    return AddrManNetGroup(ip);  // /16 for IPv4, /32 for IPv6
}

size_t AddressManager::countInSubnet16(
    const std::unordered_map<std::string, AddressEntry>& pool,
    const std::string& subnet) const {
    size_t count = 0;
    for (const auto& [key, entry] : pool) {
        if (extractSubnet16(entry.addr.ip) == subnet) {
            count++;
        }
    }
    return count;
}

// Architecture V3: Init/Shutdown removed - use AddressManagerService lifecycle methods
// Deprecated functions - use AddressManagerService::Init/Start/Stop instead

} // namespace p2p
} // namespace dinero
