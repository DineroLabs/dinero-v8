#include "daemonstartuppolicy.h"

using dinero::qt::DaemonBootstrapOwner;
using dinero::qt::ShouldScheduleWindowDaemonStart;
using dinero::qt::kProductionDaemonBootstrapOwner;
using dinero::qt::WalletIndexStartupMode;
using dinero::qt::ShouldArmBundledSnapshot;
using dinero::qt::ShouldOfferWalletIndexV3Upgrade;
using dinero::qt::WalletIndexUpgradeChoice;
using dinero::qt::ShouldLaunchDaemonAfterWalletIndexChoice;
using dinero::qt::WithRecoveryTarget;
using dinero::qt::ShouldOfferChainWipe;
using dinero::qt::ShouldAskBeforeWalletIndexV3Upgrade;
using dinero::qt::ShouldRetryDaemonSpawn;

static_assert(kProductionDaemonBootstrapOwner == DaemonBootstrapOwner::ApplicationMain,
              "production startup must retain a single daemon-bootstrap owner");
static_assert(!ShouldScheduleWindowDaemonStart(kProductionDaemonBootstrapOwner),
              "the production entry point already launched dinerod");
static_assert(ShouldScheduleWindowDaemonStart(DaemonBootstrapOwner::MainWindow),
              "standalone windows retain their self-contained fallback");
static_assert(ShouldArmBundledSnapshot(WalletIndexStartupMode::LegacyOrUnavailable),
              "fresh and legacy installs still need bundled snapshot recovery");
static_assert(!ShouldArmBundledSnapshot(WalletIndexStartupMode::FullArchiveV3),
              "a verified full-archive v3 source must not receive snapshot flags");
static_assert(!ShouldArmBundledSnapshot(WalletIndexStartupMode::RecoveryFromGenesis),
              "a wallet recovery folder rebuilds history from the first block");
static_assert(WithRecoveryTarget(WalletIndexStartupMode::LegacyOrUnavailable, true) ==
                  WalletIndexStartupMode::RecoveryFromGenesis,
              "a recovery marker in an empty or legacy-looking folder suppresses the snapshot");
static_assert(WithRecoveryTarget(WalletIndexStartupMode::FullArchiveV3, true) ==
                  WalletIndexStartupMode::FullArchiveV3,
              "a recovery folder whose v3 index is ready keeps the verified v3 path");
static_assert(WithRecoveryTarget(WalletIndexStartupMode::LegacyOrUnavailable, false) ==
                  WalletIndexStartupMode::LegacyOrUnavailable,
              "without a marker, fresh installs keep the bundled snapshot");
static_assert(ShouldOfferChainWipe(WalletIndexStartupMode::LegacyOrUnavailable),
              "a legacy folder on the wrong chain may still be wiped after a backup");
static_assert(!ShouldOfferChainWipe(WalletIndexStartupMode::FullArchiveV3),
              "a verified v3 folder is never wiped");
static_assert(!ShouldOfferChainWipe(WalletIndexStartupMode::RecoveryFromGenesis),
              "a wallet recovery folder is never wiped");
static_assert(!ShouldAskBeforeWalletIndexV3Upgrade(false, false) &&
              !ShouldAskBeforeWalletIndexV3Upgrade(true, false),
              "ordinary desktop upgrades never ask about wallet indexes");
static_assert(ShouldAskBeforeWalletIndexV3Upgrade(false, true),
              "explicit operator folders keep their confirmation");
static_assert(!ShouldAskBeforeWalletIndexV3Upgrade(true, true),
              "a wallet recovery folder is upgraded without a dialog whose Not now would quit");
static_assert(!ShouldRetryDaemonSpawn(true, true),
              "a recovery folder the daemon refused to prepare is not converted again in a loop");
static_assert(ShouldRetryDaemonSpawn(true, false),
              "a recovery folder still retries a start that failed without a stated reason");
static_assert(ShouldRetryDaemonSpawn(false, true),
              "ordinary folders keep the existing bounded retry");
static_assert(!ShouldOfferWalletIndexV3Upgrade(false),
              "an ineligible source must not be offered the offline upgrade");
static_assert(ShouldOfferWalletIndexV3Upgrade(true),
              "an eligible installed wallet must be offered the offline upgrade");
static_assert(!ShouldLaunchDaemonAfterWalletIndexChoice(WalletIndexUpgradeChoice::NotNow),
              "a declined full-archive v2 update must quit before daemon spawn");
static_assert(ShouldLaunchDaemonAfterWalletIndexChoice(WalletIndexUpgradeChoice::Update),
              "an accepted update proceeds to the verified upgrade");

int main() {
    return (!ShouldScheduleWindowDaemonStart(kProductionDaemonBootstrapOwner) &&
            ShouldScheduleWindowDaemonStart(DaemonBootstrapOwner::MainWindow) &&
            ShouldArmBundledSnapshot(WalletIndexStartupMode::LegacyOrUnavailable) &&
            !ShouldArmBundledSnapshot(WalletIndexStartupMode::FullArchiveV3) &&
            !ShouldArmBundledSnapshot(WalletIndexStartupMode::RecoveryFromGenesis) &&
            !ShouldOfferChainWipe(WalletIndexStartupMode::RecoveryFromGenesis) &&
            ShouldAskBeforeWalletIndexV3Upgrade(false, true) &&
            !ShouldAskBeforeWalletIndexV3Upgrade(true, true) &&
            !ShouldRetryDaemonSpawn(true, true) &&
            WithRecoveryTarget(WalletIndexStartupMode::LegacyOrUnavailable, true) ==
                WalletIndexStartupMode::RecoveryFromGenesis &&
            !ShouldOfferWalletIndexV3Upgrade(false) &&
            ShouldOfferWalletIndexV3Upgrade(true) &&
            !ShouldLaunchDaemonAfterWalletIndexChoice(WalletIndexUpgradeChoice::NotNow) &&
            ShouldLaunchDaemonAfterWalletIndexChoice(WalletIndexUpgradeChoice::Update))
               ? 0
               : 1;
}
