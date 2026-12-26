#include "walletrecoverypolicy.h"

#include <charconv>
#include <set>

namespace dinero::qt {
namespace {

std::string_view TrimLineEnd(std::string_view line) {
    // Only the Windows line ending: a wallet name or folder may end in a space.
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    return line;
}

bool StartsWith(std::string_view text, std::string_view prefix) {
    return text.substr(0, prefix.size()) == prefix;
}

bool ParseUnsigned(std::string_view text, std::uint64_t& out) {
    if (text.empty()) return false;
    const auto* end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, out);
    return parsed.ec == std::errc() && parsed.ptr == end;
}

bool ParseFlag(std::string_view text, bool& out) {
    if (text == "0") { out = false; return true; }
    if (text == "1") { out = true; return true; }
    return false;
}

// "wallet=<id> locked=0|1 p2mr=0|1 bytes=<n> name=<rest of line>"
std::optional<AdoptWalletEntry> ParseWalletLine(std::string_view rest) {
    const auto namePos = rest.find(" name=");
    if (namePos == std::string_view::npos) return std::nullopt;
    AdoptWalletEntry wallet;
    wallet.name = std::string(rest.substr(namePos + 6));
    if (wallet.name.empty()) return std::nullopt;

    std::string_view fields = rest.substr(0, namePos);
    bool haveLocked = false, haveP2mr = false, haveBytes = false;
    const auto idEnd = fields.find(' ');
    wallet.id = std::string(fields.substr(0, idEnd));
    if (wallet.id.empty()) return std::nullopt;
    fields = idEnd == std::string_view::npos ? std::string_view{} : fields.substr(idEnd + 1);
    while (!fields.empty()) {
        const auto end = fields.find(' ');
        const auto field = fields.substr(0, end);
        fields = end == std::string_view::npos ? std::string_view{} : fields.substr(end + 1);
        if (StartsWith(field, "locked=")) {
            if (haveLocked || !ParseFlag(field.substr(7), wallet.locked)) return std::nullopt;
            haveLocked = true;
        } else if (StartsWith(field, "p2mr=")) {
            if (haveP2mr || !ParseFlag(field.substr(5), wallet.p2mr)) return std::nullopt;
            haveP2mr = true;
        } else if (StartsWith(field, "bytes=")) {
            if (haveBytes || !ParseUnsigned(field.substr(6), wallet.bytes)) return std::nullopt;
            haveBytes = true;
        }
    }
    if (!haveLocked || !haveP2mr || !haveBytes) return std::nullopt;
    return wallet;
}

}  // namespace

std::optional<AdoptWalletsStatus> ParseAdoptWalletsStatus(std::string_view output) {
    AdoptWalletsStatus status;
    bool versioned = false;
    std::set<std::string_view> seen;
    std::set<std::string> walletIds;
    std::optional<std::uint64_t> walletCount;

    while (!output.empty()) {
        const auto end = output.find('\n');
        const auto line = TrimLineEnd(output.substr(0, end));
        output = end == std::string_view::npos ? std::string_view{} : output.substr(end + 1);

        if (StartsWith(line, "adopt_wallets_status_version=")) {
            if (line != kAdoptWalletsStatusVersionLine || versioned) return std::nullopt;
            versioned = true;
            continue;
        }
        // Everything before the version line is someone else's output.
        if (!versioned) continue;

        const auto separator = line.find('=');
        if (separator == std::string_view::npos) continue;
        const auto field = line.substr(0, separator);
        if ((field == "result" || field == "reason" || field == "recovery_target" ||
             field == "target_has_chain" || field == "required_free_bytes" ||
             field == "target_free_bytes" || field == "left_behind" || field == "wallet_count") &&
            !seen.insert(field).second) return std::nullopt;

        if (StartsWith(line, "result=")) {
            const auto value = line.substr(7);
            if (value == "ready") status.result = AdoptWalletsResult::Ready;
            else if (value == "adopted") status.result = AdoptWalletsResult::Adopted;
            else if (value == "already_adopted") status.result = AdoptWalletsResult::AlreadyAdopted;
            else if (value == "refused") status.result = AdoptWalletsResult::Refused;
            else return std::nullopt;
        } else if (StartsWith(line, "reason=")) {
            status.reason = std::string(line.substr(7));
        } else if (StartsWith(line, "detail=")) {
            status.detail = std::string(line.substr(7));
        } else if (StartsWith(line, "recovery_target=")) {
            if (!ParseFlag(line.substr(16), status.recoveryTarget)) return std::nullopt;
        } else if (StartsWith(line, "target_has_chain=")) {
            if (!ParseFlag(line.substr(17), status.targetHasChain)) return std::nullopt;
        } else if (StartsWith(line, "required_free_bytes=")) {
            if (!ParseUnsigned(line.substr(20), status.requiredFreeBytes)) return std::nullopt;
        } else if (StartsWith(line, "target_free_bytes=")) {
            if (!ParseUnsigned(line.substr(18), status.targetFreeBytes)) return std::nullopt;
        } else if (StartsWith(line, "left_behind=")) {
            if (!ParseUnsigned(line.substr(12), status.leftBehind)) return std::nullopt;
        } else if (StartsWith(line, "wallet_count=")) {
            std::uint64_t count = 0;
            if (!ParseUnsigned(line.substr(13), count)) return std::nullopt;
            walletCount = count;
        } else if (StartsWith(line, "wallet=")) {
            auto wallet = ParseWalletLine(line.substr(7));
            if (!wallet || !walletIds.insert(wallet->id).second) return std::nullopt;
            status.wallets.push_back(std::move(*wallet));
        }
    }

    if (!versioned || !seen.count("result") || !walletCount) return std::nullopt;
    // Automatic copies need an affirmative space check. A truncated status
    // must never turn two absent byte counts into a successful comparison.
    if (status.result != AdoptWalletsResult::Refused &&
        (!seen.count("recovery_target") || !seen.count("target_has_chain") ||
         !seen.count("required_free_bytes") || !seen.count("target_free_bytes"))) return std::nullopt;
    if (status.result == AdoptWalletsResult::Ready && status.requiredFreeBytes == 0) return std::nullopt;
    if (*walletCount != status.wallets.size()) return std::nullopt;
    if (status.result == AdoptWalletsResult::Refused && status.reason.empty()) return std::nullopt;
    if (status.result != AdoptWalletsResult::Refused && !status.reason.empty()) return std::nullopt;
    return status;
}

bool OldFolderStillHoldsData(const AdoptWalletsStatus& status) {
    return status.leftBehind > 0;
}

RecoveryNextStep NextRecoveryStep(const AdoptWalletsStatus& status) {
    switch (status.result) {
    case AdoptWalletsResult::Adopted:
    case AdoptWalletsResult::AlreadyAdopted:
        return RecoveryNextStep::Done;
    case AdoptWalletsResult::Ready:
        return status.targetFreeBytes >= status.requiredFreeBytes ? RecoveryNextStep::Proceed
                                                                  : RecoveryNextStep::ChooseAnotherFolder;
    case AdoptWalletsResult::Refused:
        break;
    }
    // A different target folder can fix these; anything about the old folder,
    // a running node, a failed copy, or a reason this app does not know stops.
    const std::string_view reason = status.reason;
    if (reason == "target_insufficient_space" || reason == "target_has_wallets" ||
        reason == "target_other_source" || reason == "target_not_writable" ||
        reason == "target_linked_path" || reason == "target_is_snapshot" ||
        reason == "target_inside_source" || reason == "source_inside_target")
        return RecoveryNextStep::ChooseAnotherFolder;
    return RecoveryNextStep::Stop;
}

RecoveryMarker ParseRecoveryMarker(std::string_view contents) {
    RecoveryMarker marker;
    bool versioned = false, haveState = false, haveSource = false, haveWallets = false;
    while (!contents.empty()) {
        const auto end = contents.find('\n');
        const auto line = TrimLineEnd(contents.substr(0, end));
        contents = end == std::string_view::npos ? std::string_view{} : contents.substr(end + 1);
        if (StartsWith(line, "wallet_recovery_target_version=")) {
            if (versioned || line != "wallet_recovery_target_version=1") return {};
            versioned = true;
        } else if (StartsWith(line, "state=")) {
            if (haveState) return {};
            haveState = true;
            marker.state = line.substr(6) == "complete" ? RecoveryMarkerState::Complete
                                                        : RecoveryMarkerState::Unfinished;
        } else if (StartsWith(line, "source=")) {
            if (haveSource) return {};
            haveSource = true;
            marker.source = std::string(line.substr(7));
        } else if (StartsWith(line, "wallets=")) {
            if (haveWallets) return {};
            haveWallets = true;
            std::uint64_t count = 0;
            if (ParseUnsigned(line.substr(8), count)) marker.wallets = count;
        }
    }
    return marker;
}

std::string FirstDaemonFatalLine(std::string_view log) {
    constexpr std::string_view kPrefix = "[FATAL] ";
    while (!log.empty()) {
        const auto end = log.find('\n');
        const auto line = TrimLineEnd(log.substr(0, end));
        log = end == std::string_view::npos ? std::string_view{} : log.substr(end + 1);
        if (StartsWith(line, kPrefix)) return std::string(line.substr(kPrefix.size()));
    }
    return {};
}

DaemonFatalKind ClassifyDaemonFatal(std::string_view fatal) {
    constexpr std::string_view kRecoveryStorage =
        "Wallet recovery folder: chain storage could not be prepared";
    if (!StartsWith(fatal, kRecoveryStorage)) return DaemonFatalKind::Other;
    return fatal.find("not enough free disk") != std::string_view::npos
        ? DaemonFatalKind::RecoveryStorageNoSpace
        : DaemonFatalKind::RecoveryStorageRefused;
}

void SyncRate::Add(int64_t nowMs, int64_t blocks) {
    // A clock step back or a lower height (a restart, a reorg) is a new run.
    if (!samples_.empty() && (nowMs < samples_.back().first || blocks < samples_.back().second))
        samples_.clear();
    samples_.emplace_back(nowMs, blocks);
    while (nowMs - samples_.front().first > kWindowMs) samples_.erase(samples_.begin());
}

std::optional<double> SyncRate::BlocksPerMinute() const {
    if (samples_.size() < 2) return std::nullopt;
    const int64_t spanMs = samples_.back().first - samples_.front().first;
    if (spanMs < 60 * 1000) return std::nullopt;
    return double(samples_.back().second - samples_.front().second) * 60000.0 / double(spanMs);
}

}  // namespace dinero::qt
