#pragma once

// Lasting status of a wallet restored from its recovery phrase: whether its
// history and its P2MR addresses have been found. wallet.restore records it
// in the restored wallet's settings; wallet.getwalletinfo reports it, so the
// app can show it after the restore call itself has stopped being waited on.
//
// Pure functions only: the stored text, how a restore's result becomes a
// stored state, and how a stored state is reported.

#include <optional>
#include <string>

namespace dinero::wallet {

inline constexpr const char* kRestoreRecoverySetting = "wallet_restore_recovery_v1";

// Routes: "rescan" (the restore rescans the chain itself) or "native_v3" (a
// full-archive v3 node recovers history after the first unlock).
// Stored states: "in_progress", "complete", "incomplete".
// The P2MR master is unavailable when the restore could not give the wallet
// one (P2MR keys sealed under another master are present): P2MR addresses
// cannot be recovered then, whatever the route.
struct RestoreRecoveryRecord {
    std::string route;
    std::string state;
    std::string detail;
    bool p2mr_unavailable{false};
};

inline constexpr const char* kRestoreP2mrUnavailable =
    "this wallet has no P2MR master of its own (P2MR keys sealed under another master are present), "
    "so its P2MR addresses cannot be recovered from the phrase";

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

// What wallet.getwalletinfo reports. States: "waiting_for_unlock",
// "in_progress", "interrupted" (a rescan route recorded in progress, but no
// restore of this wallet is running: the node stopped during it), "complete",
// "incomplete".
struct RestoreRecoveryView {
    std::string state;
    std::string detail;
};

inline RestoreRecoveryView ViewRestoreRecovery(const RestoreRecoveryRecord& record, bool restore_running,
                                               bool v3_history_complete, bool wallet_locked) {
    if (record.route == "native_v3") {
        if (v3_history_complete)
            return record.p2mr_unavailable ? RestoreRecoveryView{"incomplete", kRestoreP2mrUnavailable}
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
// completes it, once the wallet holds its P2MR look-ahead keys (at least
// p2mr_lookahead of them) and has a P2MR master of its own.
inline bool RescanCompletesRestore(const RestoreRecoveryRecord& record, bool restore_running,
                                   bool full_rescan, size_t p2mr_keys, size_t p2mr_lookahead) {
    return record.route == "rescan" && record.state != "complete" && !restore_running && full_rescan &&
           !record.p2mr_unavailable && p2mr_keys >= p2mr_lookahead;
}

}  // namespace dinero::wallet
