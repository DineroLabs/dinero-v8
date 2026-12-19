#pragma once
// A node that sets up a recovered wallet removes the records its chain does
// not contain. It keeps a list of them and a full copy of the wallet from
// before, both in the wallets folder, and reports them in getwalletinfo
// ("recovery_set_aside": count, payments, file, backup, tip_height). The
// Wallet page says so, in the words the owner approved (2026-12-12), until
// the user has seen it. Pure, so it is tested without a window
// (tests/test_wallet_layout.cpp).
#include <QByteArray>
#include <QCoreApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QLocale>
#include <QString>
#include <cmath>
#include <optional>

namespace WalletSetAside {

struct Notice {
    quint64 count = 0;
    quint64 payments = 0;
    QString file;
    QString backup;
    quint64 tip_height = 0;
};

// Only what the node said, whole and sensible; anything else is not shown.
// The files are names in the wallets folder, never paths.
inline std::optional<Notice> parse(const QJsonObject& walletinfo) {
    const QJsonValue v = walletinfo.value("recovery_set_aside");
    if (!v.isObject()) return std::nullopt;
    const QJsonObject o = v.toObject();
    const auto whole = [&](const char* key) -> std::optional<quint64> {
        const QJsonValue n = o.value(key);
        if (!n.isDouble()) return std::nullopt;
        const double d = n.toDouble();
        if (!(d >= 0.0) || d > 9007199254740991.0 || d != std::floor(d)) return std::nullopt;
        return static_cast<quint64>(d);
    };
    const auto name = [&](const char* key) -> std::optional<QString> {
        const QJsonValue s = o.value(key);
        if (!s.isString()) return std::nullopt;
        const QString text = s.toString();
        if (text.isEmpty() || text.contains('/') || text.contains('\\') || text == "." || text == "..")
            return std::nullopt;
        return text;
    };
    const auto count = whole("count"), payments = whole("payments"), tip = whole("tip_height");
    const auto file = name("file"), backup = name("backup");
    if (!count || !payments || !tip || !file || !backup || *count == 0 || *payments > *count) return std::nullopt;
    return Notice{*count, *payments, *file, *backup, *tip};
}

// Whether the list names a payment or a send that never confirmed: a payment
// row, or a history row whose category spends the wallet's coins. Lines that
// are not JSON objects (the header line among them) are skipped.
inline bool listHasPayments(const QByteArray& list) {
    for (const QByteArray& line : list.split('\n')) {
        const QJsonObject row = QJsonDocument::fromJson(line.trimmed()).object();
        const QString kind = row.value("kind").toString();
        if (kind == QLatin1String("payment")) return true;
        if (kind != QLatin1String("history")) continue;
        const QString category = row.value("category").toString();
        if (category == QLatin1String("send") || category == QLatin1String("shield") ||
            category == QLatin1String("unshield"))
            return true;
    }
    return false;
}

// The approved message; the second paragraph only when some of the removed
// records were payments.
inline QString text(const Notice& n, bool payments) {
    QString out = n.count == 1
        ? QCoreApplication::translate("WalletSetAside",
              "Setting up this wallet removed 1 record that this chain does not contain. It is listed in %1, and a "
              "full copy of the wallet from before is kept as %2, both in the wallets folder. Your keys are "
              "unchanged and your balance now matches this chain.")
              .arg(n.file, n.backup)
        : QCoreApplication::translate("WalletSetAside",
              "Setting up this wallet removed %1 records that this chain does not contain. They are listed in %2, "
              "and a full copy of the wallet from before is kept as %3, both in the wallets folder. Your keys are "
              "unchanged and your balance now matches this chain.")
              .arg(QLocale().toString(n.count), n.file, n.backup);
    if (payments) {
        out += QStringLiteral("\n\n") +
               (n.count == 1
                    ? QCoreApplication::translate("WalletSetAside",
                          "It was a payment that never confirmed. Before paying the same person again, check with "
                          "them: an old payment can still confirm later.")
                    : QCoreApplication::translate("WalletSetAside",
                          "Some of them were payments that never confirmed. Before paying the same person again, "
                          "check with them: an old payment can still confirm later."));
    }
    return out;
}

// The key under which "seen" is kept: one per wallet and list, so a later
// set-aside (another list) is shown again.
inline QString seenKey(const QString& wallet, const Notice& n) {
    return QStringLiteral("wallet/setAsideSeen/") + QString::fromLatin1(wallet.toUtf8().toHex()) + '/' +
           QString::fromLatin1(n.file.toUtf8().toHex());
}

}  // namespace WalletSetAside
