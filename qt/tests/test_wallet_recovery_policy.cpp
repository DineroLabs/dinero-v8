// Regression checks for the desktop wallet-recovery decisions
// (qt/src/walletrecoverypolicy.h). Checks exit non-zero rather than using
// assert(), which is a no-op under NDEBUG.

#include "walletrecoverypolicy.h"

#include <cstdio>
#include <string>

using namespace dinero::qt;

namespace {

int g_failures = 0;

void Check(const char* what, bool ok) {
    std::printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) ++g_failures;
}

const char* kReady =
    "adopt_wallets_status_version=1\n"
    "result=ready\n"
    "recovery_target=0\n"
    "target_has_chain=0\n"
    "required_free_bytes=236223201280\n"
    "target_free_bytes=300000000000\n"
    "hd_seed=1\n"
    "descriptor_files=0\n"
    "wallet_count=2\n"
    "wallet=1 locked=1 p2mr=0 notes=1 bytes=40960 name=Main wallet\n"
    "wallet=7 locked=0 p2mr=1 bytes=8192 name=Štednja za dom\n";

}  // namespace

int main() {
    std::printf("-- parse --\n");
    {
        const auto status = ParseAdoptWalletsStatus(kReady);
        Check("a ready status parses", status.has_value());
        if (status) {
            Check("result is ready", status->result == AdoptWalletsResult::Ready);
            Check("required bytes parsed", status->requiredFreeBytes == 236223201280ull);
            Check("free bytes parsed", status->targetFreeBytes == 300000000000ull);
            Check("two wallets", status->wallets.size() == 2);
            if (status->wallets.size() == 2) {
                Check("wallet name keeps its spaces", status->wallets[0].name == "Main wallet");
                Check("first wallet is locked", status->wallets[0].locked);
                Check("UTF-8 wallet name survives", status->wallets[1].name == "Štednja za dom");
                Check("p2mr flag parsed", status->wallets[1].p2mr && !status->wallets[0].p2mr);
                Check("wallet id parsed", status->wallets[1].id == "7");
                Check("a notes= field does not shift the fields after it",
                      status->wallets[0].bytes == 40960 && status->wallets[1].bytes == 8192);
            }
            Check("ready with room proceeds", NextRecoveryStep(*status) == RecoveryNextStep::Proceed);
        }
    }
    {
        std::string crlf;
        for (const char* p = kReady; *p; ++p) {
            if (*p == '\n') crlf += '\r';
            crlf += *p;
        }
        const auto status = ParseAdoptWalletsStatus(crlf);
        Check("Windows line endings parse", status.has_value());
        if (status && status->wallets.size() == 2)
            Check("no carriage return left in a wallet name", status->wallets[0].name == "Main wallet");
    }
    {
        const std::string logged = std::string("[INFO] opening registry\n") + kReady + "[INFO] done\n";
        Check("log lines around the report are ignored", ParseAdoptWalletsStatus(logged).has_value());
    }
    {
        // dinerod reports registry rows it passes over (a name that never had
        // a file) as empty_rows=N; they are not wallet= lines and not counted.
        std::string withEmpty(kReady);
        withEmpty.replace(withEmpty.find("wallet_count=2"), 14, "empty_rows=1\nwallet_count=2");
        const auto status = ParseAdoptWalletsStatus(withEmpty);
        Check("an empty_rows line is accepted and adds no wallet",
              status && status->wallets.size() == 2 && NextRecoveryStep(*status) == RecoveryNextStep::Proceed);
    }
    {
        // dinerod reports files of deleted wallets it leaves in the old folder
        // (not copied) as left_behind=N; the app must then say to keep it.
        std::string withLeft(kReady);
        withLeft.replace(withLeft.find("wallet_count=2"), 14, "left_behind=3\nwallet_count=2");
        const auto status = ParseAdoptWalletsStatus(withLeft);
        Check("left_behind is read", status && status->leftBehind == 3);
        Check("files left behind mean the old folder must be kept", status && OldFolderStillHoldsData(*status));
        Check("still proceeds with files left behind",
              status && NextRecoveryStep(*status) == RecoveryNextStep::Proceed);
        const auto plain = ParseAdoptWalletsStatus(kReady);
        Check("no left_behind line means nothing is left behind",
              plain && plain->leftBehind == 0 && !OldFolderStillHoldsData(*plain));
        std::string bad(kReady);
        bad.replace(bad.find("wallet_count=2"), 14, "left_behind=x\nwallet_count=2");
        Check("a malformed left_behind is refused", !ParseAdoptWalletsStatus(bad));
    }
    for (const auto* extra : {"result=ready", "wallet_count=2", "target_free_bytes=999999999999"}) {
        Check("duplicate control fields are refused", !ParseAdoptWalletsStatus(std::string(kReady) + extra));
    }
    for (const auto* field : {"target_free_bytes=", "required_free_bytes=", "recovery_target=", "target_has_chain="}) {
        std::string partial(kReady);
        const auto at = partial.find(field);
        partial.erase(at, partial.find('\n', at) + 1 - at);
        Check("incomplete preflight is refused", !ParseAdoptWalletsStatus(partial));
    }
    {
        std::string duplicate(kReady);
        duplicate.replace(duplicate.find("wallet=7"), 8, "wallet=1");
        Check("duplicate wallet IDs refused", !ParseAdoptWalletsStatus(duplicate));
    }
    Check("missing version line is refused",
          !ParseAdoptWalletsStatus(std::string(kReady).substr(std::string(kReady).find('\n') + 1)));
    {
        std::string other(kReady);
        other.replace(0, std::string(kAdoptWalletsStatusVersionLine).size(), "adopt_wallets_status_version=2");
        Check("a newer format version is refused", !ParseAdoptWalletsStatus(other));
    }
    {
        std::string unknown(kReady);
        unknown.replace(unknown.find("result=ready"), 12, "result=maybe");
        Check("an unknown result is refused", !ParseAdoptWalletsStatus(unknown));
    }
    {
        std::string count(kReady);
        count.replace(count.find("wallet_count=2"), 14, "wallet_count=3");
        Check("a wallet count that does not match the lines is refused", !ParseAdoptWalletsStatus(count));
    }
    {
        std::string number(kReady);
        number.replace(number.find("target_free_bytes=300000000000"), 30, "target_free_bytes=3e11");
        Check("a malformed number is refused", !ParseAdoptWalletsStatus(number));
    }
    {
        std::string noName(kReady);
        noName.replace(noName.find(" name=Main wallet"), 17, "");
        Check("a wallet line without a name is refused", !ParseAdoptWalletsStatus(noName));
    }
    Check("a refusal without a reason is refused",
          !ParseAdoptWalletsStatus("adopt_wallets_status_version=1\nresult=refused\nwallet_count=0\n"));

    std::printf("-- next step --\n");
    auto refused = [](const char* reason) {
        const std::string text = std::string("adopt_wallets_status_version=1\nresult=refused\nreason=") +
                                 reason + "\nwallet_count=0\n";
        const auto status = ParseAdoptWalletsStatus(text);
        return status ? NextRecoveryStep(*status) : RecoveryNextStep::Proceed;
    };
    Check("too little space asks for another folder",
          refused("target_insufficient_space") == RecoveryNextStep::ChooseAnotherFolder);
    Check("a target that already has wallets asks for another folder",
          refused("target_has_wallets") == RecoveryNextStep::ChooseAnotherFolder);
    Check("a target from another source asks for another folder",
          refused("target_other_source") == RecoveryNextStep::ChooseAnotherFolder);
    Check("an unwritable target asks for another folder",
          refused("target_not_writable") == RecoveryNextStep::ChooseAnotherFolder);
    Check("a snapshot target asks for another folder",
          refused("target_is_snapshot") == RecoveryNextStep::ChooseAnotherFolder);
    Check("an old folder in use stops", refused("source_in_use") == RecoveryNextStep::Stop);
    Check("a target in use stops", refused("target_in_use") == RecoveryNextStep::Stop);
    Check("an unlisted wallet file stops",
          refused("source_unregistered_wallet_file") == RecoveryNextStep::Stop);
    Check("a failed copy stops", refused("copy_failed") == RecoveryNextStep::Stop);
    Check("an unreadable wallet in the old folder stops",
          refused("source_wallet_unreadable") == RecoveryNextStep::Stop);
    Check("an old folder with swap files stops",
          refused("source_has_swaps") == RecoveryNextStep::Stop);
    Check("an old folder with a pool payout ledger stops",
          refused("source_has_pool_ledger") == RecoveryNextStep::Stop);
    Check("a new folder inside the old one asks for another folder",
          refused("target_inside_source") == RecoveryNextStep::ChooseAnotherFolder);
    Check("a new folder that contains the old one asks for another folder",
          refused("source_inside_target") == RecoveryNextStep::ChooseAnotherFolder);
    Check("an old folder with a root-level seed file stops",
          refused("source_has_legacy_seed_file") == RecoveryNextStep::Stop);
    Check("an unknown reason stops", refused("something_new") == RecoveryNextStep::Stop);
    {
        std::string tight(kReady);
        tight.replace(tight.find("target_free_bytes=300000000000"), 30, "target_free_bytes=100000000000");
        const auto status = ParseAdoptWalletsStatus(tight);
        Check("ready without room still asks for another folder",
              status && NextRecoveryStep(*status) == RecoveryNextStep::ChooseAnotherFolder);
    }
    {
        const auto status = ParseAdoptWalletsStatus(
            "adopt_wallets_status_version=1\nresult=already_adopted\nrecovery_target=1\n"
            "target_has_chain=0\nrequired_free_bytes=0\ntarget_free_bytes=0\nwallet_count=0\n");
        Check("an earlier finished copy is done",
              status && status->recoveryTarget && NextRecoveryStep(*status) == RecoveryNextStep::Done);
    }

    std::printf("-- marker --\n");
    {
        const auto marker = ParseRecoveryMarker(
            "wallet_recovery_target_version=1\nstate=complete\nsource=/data/Old Dinero\n");
        Check("a complete marker is complete", marker.state == RecoveryMarkerState::Complete);
        Check("marker source keeps its spaces", marker.source == "/data/Old Dinero");
        Check("a missing wallet count is unknown, not zero", !marker.wallets);
    }
    Check("the wallet count is read",
          ParseRecoveryMarker("state=complete\nwallets=0\n").wallets == 0u &&
          ParseRecoveryMarker("state=complete\nwallets=2\nwallet=1 wallets=0\n").wallets == 2u);
    for (const auto* bad : {"wallets=", "wallets=none", "wallets=-1", "wallets=0x", "wallets= 0"})
        Check("a bad wallet count is unknown, not zero",
              !ParseRecoveryMarker(std::string("state=complete\n") + bad + "\n").wallets);
    for (const auto* extra : {"state=complete", "source=other", "wallet_recovery_target_version=2", "wallets=0"}) {
        Check("ambiguous marker refused",
              ParseRecoveryMarker(std::string("state=complete\nsource=old\nwallets=0\n") + extra).state ==
                  RecoveryMarkerState::Unfinished);
    }
    Check("an unfinished marker is unfinished",
          ParseRecoveryMarker("state=unfinished\nsource=x\n").state == RecoveryMarkerState::Unfinished);
    Check("an empty marker is unfinished", ParseRecoveryMarker("").state == RecoveryMarkerState::Unfinished);
    Check("an unknown state is unfinished",
          ParseRecoveryMarker("state=done\n").state == RecoveryMarkerState::Unfinished);
    Check("a Windows marker is complete",
          ParseRecoveryMarker("state=complete\r\nsource=C:\\Dinero\r\n").state == RecoveryMarkerState::Complete);

    std::printf("-- daemon fatal line --\n");
    Check("the first fatal line is found",
          FirstDaemonFatalLine("[INFO] starting\n[FATAL] Wallet recovery folder: index unreadable; not starting\n"
                               "[FATAL] second\n") ==
              "Wallet recovery folder: index unreadable; not starting");
    Check("a Windows fatal line loses its carriage return",
          FirstDaemonFatalLine("[FATAL] Port in use\r\n") == "Port in use");
    Check("no fatal line gives nothing", FirstDaemonFatalLine("[INFO] ok\n[WARN] slow\n").empty());
    Check("a fatal word inside a line is not a fatal line",
          FirstDaemonFatalLine("[INFO] previous run ended with [FATAL] text\n").empty());

    std::printf("-- daemon fatal kind --\n");
    Check("a recovery folder short of disk space is named as such",
          ClassifyDaemonFatal("Wallet recovery folder: chain storage could not be prepared for private payments "
                              "(not enough free disk for the storage upgrade: need 9000 MiB, have 120 MiB); "
                              "not starting.") == DaemonFatalKind::RecoveryStorageNoSpace);
    Check("another storage refusal on a recovery folder is named as such",
          ClassifyDaemonFatal("Wallet recovery folder: chain storage could not be prepared for private payments "
                              "(unknown storage-upgrade journal state); not starting.") ==
              DaemonFatalKind::RecoveryStorageRefused);
    Check("disk wording outside the recovery storage line is not matched",
          ClassifyDaemonFatal("Snapshot load failed (not enough free disk for the storage upgrade)") ==
              DaemonFatalKind::Other);
    Check("an unrelated fatal line is other", ClassifyDaemonFatal("Port in use") == DaemonFatalKind::Other);
    Check("no fatal line is other", ClassifyDaemonFatal("") == DaemonFatalKind::Other);

    std::printf("-- sync rate --\n");
    {
        constexpr int64_t kMin = 60 * 1000;
        SyncRate rate;
        Check("no samples, no rate", !rate.BlocksPerMinute());
        rate.Add(0, 1000);
        rate.Add(30 * 1000, 1004);
        Check("under a minute of samples, no rate", !rate.BlocksPerMinute());
        rate.Add(5 * kMin, 1040);
        Check("40 blocks in 5 minutes is 8 a minute",
              rate.BlocksPerMinute() && *rate.BlocksPerMinute() == 8.0);
        rate.Add(10 * kMin, 1100);
        rate.Add(15 * kMin, 1150);
        Check("only the last 5 minutes count",
              rate.BlocksPerMinute() && *rate.BlocksPerMinute() == 10.0);
        rate.Add(16 * kMin, 900);
        Check("a lower height starts over", !rate.BlocksPerMinute());
        rate.Add(18 * kMin, 920);
        Check("the new run measures from its own start",
              rate.BlocksPerMinute() && *rate.BlocksPerMinute() == 10.0);
        rate.Add(17 * kMin, 1000);
        Check("a sample from the past starts over", !rate.BlocksPerMinute());
    }

    if (g_failures) {
        std::printf("FAILED: %d wallet recovery policy check(s)\n", g_failures);
        return 1;
    }
    std::printf("WALLET_RECOVERY_POLICY_PASSED\n");
    return 0;
}
