#pragma once

#include <optional>

#include <QSettings>
#include <QString>

// A wallet copy the app started but did not see finish (the app was quit or
// crashed during it). The app remembers the new folder before the copy
// starts and forgets it once that folder is opened, so a later "Recover
// existing wallets" from the same old folder resumes it instead of leaving
// it behind and starting a fresh one. dinerod's marker in the new folder,
// which records the old folder, decides; the setting only remembers where.
namespace dinero::qt {

inline constexpr char kPendingWalletRecoveryKey[] = "data/pending_wallet_recovery_target_v1";

void RememberPendingWalletRecovery(QSettings& settings, const QString& target);
void ForgetPendingWalletRecovery(QSettings& settings);

// The remembered folder, when its marker names oldFolder (however the path is
// spelled). Otherwise nothing. A remembered folder that no longer exists is
// forgotten; one copied from another old folder stays remembered for that one.
std::optional<QString> ResumableWalletRecoveryTarget(QSettings& settings, const QString& oldFolder);

}  // namespace dinero::qt
