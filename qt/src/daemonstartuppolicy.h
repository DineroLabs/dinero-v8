#pragma once

namespace dinero::qt {

// dinero-qt has two startup layers. The application entry point performs the
// production daemon bootstrap before constructing MainWindow; standalone
// MainWindow users may instead ask the window to perform that bootstrap.
// Keeping the ownership explicit prevents both layers from racing to launch
// dinerod against the same datadir.
enum class DaemonBootstrapOwner {
    ApplicationMain,
    MainWindow,
};

// A verified full-archive v3 index has a complete local chain source.
// Bundled AssumeUTXO flags belong only to the legacy/fresh-install path;
// passing them to v3 startup changes the source profile and is refused.
// A wallet recovery folder (marked by dinerod's --adopt-wallets) rebuilds
// wallet history from the first block, so it must never receive a snapshot;
// dinerod refuses to start if it does.
enum class WalletIndexStartupMode {
    LegacyOrUnavailable,
    FullArchiveV3,
    RecoveryFromGenesis,
};

constexpr bool ShouldArmBundledSnapshot(WalletIndexStartupMode mode) noexcept {
    return mode == WalletIndexStartupMode::LegacyOrUnavailable;
}

// The recovery marker in the data folder is the source of truth, not app
// settings. Once that folder's v3 index is ready the verified v3 path applies,
// which already starts without a snapshot.
constexpr WalletIndexStartupMode WithRecoveryTarget(WalletIndexStartupMode detected,
                                                    bool recoveryTargetMarker) noexcept {
    return recoveryTargetMarker && detected == WalletIndexStartupMode::LegacyOrUnavailable
               ? WalletIndexStartupMode::RecoveryFromGenesis
               : detected;
}

// After a genesis mismatch the app may offer to back up the wallet and wipe
// chain data. A verified v3 folder and a wallet recovery folder are never
// offered that: the user is told to restore matching data instead.
constexpr bool ShouldOfferChainWipe(WalletIndexStartupMode mode) noexcept {
    return mode == WalletIndexStartupMode::LegacyOrUnavailable;
}

// The launcher retries a failed start a few times because a previous daemon
// may still hold the port. In a wallet recovery folder dinerod prepares the
// wallet index before opening any port, and a refusal there ("[FATAL] ...")
// is not shown to be safe to repeat, so it is reported at once instead.
constexpr bool ShouldRetryDaemonSpawn(bool recoveryFolder, bool daemonPrintedFatal) noexcept {
    return !(recoveryFolder && daemonPrintedFatal);
}

// The offline daemon status check has already verified that this is an
// upgradeable full-archive v2 index. Core keeps and verifies a rollback
// backup before replacing the index.
constexpr bool ShouldOfferWalletIndexV3Upgrade(bool eligibleV2) noexcept {
    return eligibleV2;
}

// A normal desktop launch needs no technical choices. An operator who
// points Qt at an arbitrary existing full node still controls its upgrade.
constexpr bool ShouldAskBeforeWalletIndexV3Upgrade(bool recoveryTarget, bool explicitDataDir) noexcept {
    return explicitDataDir && !recoveryTarget;
}

enum class WalletIndexUpgradeChoice { Update, NotNow };
constexpr bool ShouldLaunchDaemonAfterWalletIndexChoice(WalletIndexUpgradeChoice choice) noexcept {
    return choice == WalletIndexUpgradeChoice::Update;
}

inline constexpr DaemonBootstrapOwner kProductionDaemonBootstrapOwner =
    DaemonBootstrapOwner::ApplicationMain;

constexpr bool ShouldScheduleWindowDaemonStart(DaemonBootstrapOwner owner) noexcept {
    return owner == DaemonBootstrapOwner::MainWindow;
}

} // namespace dinero::qt
