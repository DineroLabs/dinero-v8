#pragma once

// Lasting status of a wallet restored from its recovery phrase: whether its
// history and its P2MR addresses have been found. wallet.restore records it
// in the restored wallet's settings; wallet.getwalletinfo reports it, so the
// app can show it after the restore call itself has stopped being waited on.
//
// Pure functions only: the stored text, how a restore's result becomes a
// stored state, and how a stored state is reported.

#include <algorithm>
#include <cstdint>
#include <optional>
#include <set>
#include <string>

namespace dinero::wallet {

inline constexpr const char* kRestoreRecoverySetting = "wallet_restore_recovery_v1";

// Routes: "rescan" (the restore rescans the chain itself) or "native_v3" (a
// full-archive v3 node recovers history after the first unlock).
// Stored states: "in_progress", "complete", "incomplete".
// The P2MR master is unavailable while the wallet has none: P2MR addresses
// cannot be recovered then, whatever the route. The stored flag records what
// the restore found; what is reported and decided reads the wallet's master
// at that moment, since a master can be issued after the restore.
struct RestoreRecoveryRecord {
    std::string route;
    std::string state;
    std::string detail;
    bool p2mr_unavailable{false};
};

inline constexpr const char* kRestoreP2mrUnavailable =
    "this wallet has no P2MR master, so its P2MR addresses cannot be recovered from the phrase";

// "v1|route|state|p2mr|detail"; the detail is last and may contain '|'.
inline std::string EncodeRestoreRecovery(const RestoreRecoveryRecord& record) {
    return "v1|" + record.route + "|" + record.state + "|" + (record.p2mr_unavailable ? "0" : "1") +
           "|" + record.detail;
}

inline std::optional<RestoreRecoveryRecord> DecodeRestoreRecovery(const std::string& text) {
    if (text.rfind("v1|", 0) != 0) return std::nullopt;
    RestoreRecoveryRecord record;
    std::string fields[3];
    size_t at = 3;
    for (auto& field : fields) {
        const auto bar = text.find('|', at);
        if (bar == std::string::npos) return std::nullopt;
        field = text.substr(at, bar - at);
        at = bar + 1;
    }
    record.route = fields[0];
    record.state = fields[1];
    if (fields[2] != "0" && fields[2] != "1") return std::nullopt;
    record.p2mr_unavailable = fields[2] == "0";
    record.detail = text.substr(at);
    if (record.route != "rescan" && record.route != "native_v3") return std::nullopt;
    if (record.state != "in_progress" && record.state != "complete" && record.state != "incomplete")
        return std::nullopt;
    return record;
}

// The stored state once the restore's own rescan route has finished.
// p2mr_error: the restore's P2MR address recovery error, if any.
// rescan_failed / rescan_error: the restore's chain rescan outcome.
inline RestoreRecoveryRecord FinishRescanRestore(bool p2mr_unavailable,
                                                 const std::optional<std::string>& p2mr_error,
                                                 bool rescan_failed, const std::string& rescan_error) {
    RestoreRecoveryRecord record{"rescan", "complete", "", p2mr_unavailable};
    std::string detail;
    if (p2mr_unavailable) detail = kRestoreP2mrUnavailable;
    else if (p2mr_error) detail = "P2MR addresses were not recovered: " + *p2mr_error;
    if (rescan_failed) {
        if (!detail.empty()) detail += "; ";
        detail += "the chain rescan failed" + (rescan_error.empty() ? std::string() : ": " + rescan_error);
    }
    if (!detail.empty()) {
        record.state = "incomplete";
        record.detail = detail;
    }
    return record;
}

// What wallet.getwalletinfo reports. p2mr_unavailable: the wallet has no P2MR
// master now. States: "waiting_for_unlock",
// "in_progress", "interrupted" (a rescan route recorded in progress, but no
// restore of this wallet is running: the node stopped during it), "complete",
// "incomplete".
struct RestoreRecoveryView {
    std::string state;
    std::string detail;
};

inline RestoreRecoveryView ViewRestoreRecovery(const RestoreRecoveryRecord& record, bool restore_running,
                                               bool v3_history_complete, bool wallet_locked,
                                               bool p2mr_unavailable) {
    if (record.route == "native_v3") {
        if (v3_history_complete)
            return p2mr_unavailable ? RestoreRecoveryView{"incomplete", kRestoreP2mrUnavailable}
                                           : RestoreRecoveryView{"complete", ""};
        if (wallet_locked) return {"waiting_for_unlock", record.detail};
        return {"in_progress", record.detail};
    }
    if (record.state == "in_progress")
        return restore_running ? RestoreRecoveryView{"in_progress", ""}
                               : RestoreRecoveryView{"interrupted",
                                     "the restore stopped before its chain rescan finished"};
    return {record.state, record.detail};
}

// A full chain rescan of a wallet whose rescan-route restore did not finish
// completes it, once the wallet has a P2MR master (p2mr_available, read now)
// and its P2MR window covers the gap past every P2MR address with history.
inline bool RescanCompletesRestore(const RestoreRecoveryRecord& record, bool restore_running,
                                   bool full_rescan, bool p2mr_available, bool p2mr_window_covered) {
    return record.route == "rescan" && record.state != "complete" && !restore_running && full_rescan &&
           p2mr_available && p2mr_window_covered;
}

// P2MR addresses a restore looks for: account 0, external, leaf 0, from index
// 0 up, until kRestoreP2mrGap in a row past the last one with history are
// unused (a moving gap limit).
inline constexpr uint32_t kRestoreP2mrGap = 20;

// The same for the ordinary Taproot addresses, receive and change each. A
// restore itself shows 20 of them, and a payment that was not sent can skip
// one, so holes of 20 are normal.
inline constexpr uint32_t kRestoreTaprootGap = 100;

// The index of a stored P2MR address that is one of those, if it is.
inline std::optional<uint32_t> RestoreP2mrIndex(const std::string& derivation_path, uint32_t leaf_index) {
    static constexpr const char kPrefix[] = "m/88'/1448'/0'/0/";
    constexpr size_t kPrefixSize = sizeof(kPrefix) - 1;
    if (leaf_index != 0 || derivation_path.size() <= kPrefixSize || derivation_path.size() > kPrefixSize + 10 ||
        derivation_path.compare(0, kPrefixSize, kPrefix) != 0)
        return std::nullopt;
    uint64_t index = 0;
    for (size_t at = kPrefixSize; at < derivation_path.size(); ++at) {
        const char c = derivation_path[at];
        if (c < '0' || c > '9') return std::nullopt;
        index = index * 10 + uint64_t(c - '0');
    }
    if (index > UINT32_MAX) return std::nullopt;
    return uint32_t(index);
}

// How many of those indices, from 0, are all registered.
inline size_t RestoreP2mrWindow(const std::set<uint32_t>& registered) {
    size_t window = 0;
    for (const auto index : registered) {
        if (index != window) break;
        ++window;
    }
    return window;
}

// The window a restore needs: the gap past the highest index with history.
inline size_t RestoreP2mrWindowNeeded(std::optional<uint32_t> highest_used) {
    return highest_used ? size_t(*highest_used) + 1 + kRestoreP2mrGap : size_t(kRestoreP2mrGap);
}

// Each widening is followed by a full rescan, so the step doubles (20, 40,
// 80, ...): a history of N addresses costs about log2(N/20) rescans. The
// window registered next after `widenings` earlier ones: never short of
// `needed`. None once kRestoreP2mrMaxWidenings were made; the restore then
// stays incomplete, and a later full rescan continues from the window.
// `max_widenings` can only lower the limit (a regtest-only test setting).
inline constexpr int kRestoreP2mrMaxWidenings = 10;

inline std::optional<size_t> RestoreP2mrNextWindow(size_t window, size_t needed, int widenings,
                                                   int max_widenings = kRestoreP2mrMaxWidenings) {
    if (widenings < 0 || widenings >= std::min(max_widenings, kRestoreP2mrMaxWidenings)) return std::nullopt;
    const size_t step = size_t(kRestoreP2mrGap) << widenings;
    return needed > window + step ? needed : window + step;
}

}  // namespace dinero::wallet
