#pragma once

#include "paymentfinality.h"

#include <QJsonObject>
#include <QString>

namespace dinero::qt {

// Label for the Transaction History "Type" column of a private-pool move.
// The wallet reports these as "shield" (public -> private) and "unshield"
// (private -> public); without a label they fell through to the grey
// unknown-type placeholder. Returns an empty string for any other type.
inline QString privacyMoveTypeLabel(const QString& type) {
  if (type == QLatin1String("shield")) return QStringLiteral("Shield");
  if (type == QLatin1String("unshield")) return QStringLiteral("Unshield");
  return QString();
}

// One row of wallet.listtransactions in words, for the history and for the
// recent payments on Overview.
struct PaymentText {
  QString kind;    // sent, received, mined, contract, or the wallet's own word
  QString type;    // what the user reads
  QString amount;  // with sign, eight decimals
  QString color;   // of the amount
  int confirmations = 0;
  int needed = 0;  // confirmations until it is final
  bool expired = false;
  bool settled() const { return !expired && confirmations > 0 && confirmations >= needed; }
  QString status() const {
    if (expired) return QStringLiteral("Expired, not sent");  // its coins are free again
    if (confirmations == 0) return QStringLiteral("Pending");
    return settled() ? QString::fromUtf8("✓ %1").arg(confirmations)
                     : QStringLiteral("%1 of %2").arg(confirmations).arg(needed);
  }
};

inline PaymentText describePayment(const QJsonObject& tx) {
  QString type = tx.value("type").toString();
  if (type.isEmpty()) type = tx.value("category").toString("unknown");
  type = type.toLower();
  const bool hidden = tx.value("amount_hidden").toBool(false);
  const QString shown = tx.value("display_amount").toString();
  const double amount = tx.value("amount").toDouble(0.0);
  const QString size = QString::number(qAbs(amount), 'f', 8);

  PaymentText text;
  text.kind = type;
  text.confirmations = tx.value("confirmations").toInt(0);
  text.expired = tx.value("status").toString() == QLatin1String("Expired");
  // v7: only transparent CTV covenants are recognized as "contract" txs.
  const bool covenant = tx.contains("covenant_script") || tx.contains("covenant");
  if (tx.value("covenant_profile").toString() == QLatin1String("ctv") ||
      (tx.value("visibility").toString() == QLatin1String("public") && covenant)) {
    text.kind = QStringLiteral("contract");
    text.type = amount < 0.0 ? QStringLiteral("Contract created") : QStringLiteral("Contract");
    text.amount = (amount < 0.0 ? "-" : "+") + size;
    text.color = QStringLiteral("#4dabf7");
  } else if (type == QLatin1String("sent") || type == QLatin1String("send")) {
    text.kind = QStringLiteral("sent");
    text.type = QStringLiteral("Sent");
    text.amount = "-" + size;
    text.color = QStringLiteral("#ff6b6b");
  } else if (type == QLatin1String("received") || type == QLatin1String("receive")) {
    text.kind = QStringLiteral("received");
    text.type = QStringLiteral("Received");
    text.amount = "+" + size;
    text.color = QStringLiteral("#51cf66");
  } else if (type == QLatin1String("mined") || type == QLatin1String("generate") || type == QLatin1String("immature") ||
             type == QLatin1String("mining") || type == QLatin1String("coinbase")) {
    text.kind = QStringLiteral("mined");
    text.type = QStringLiteral("Mined");
    text.amount = "+" + size;
    text.color = QStringLiteral("#339af0");
  } else {
    const QString move = privacyMoveTypeLabel(type);
    text.type = move.isEmpty() ? type : move;
    text.amount = hidden && !shown.isEmpty() ? shown : QString::number(amount, 'f', 8);
    text.color = move.isEmpty() ? QStringLiteral("#868e96") : QStringLiteral("#b197fc");
  }
  text.needed = text.kind == QLatin1String("mined") ? PaymentFinality::kRewardConfirmations
      : hidden || !tx.value("amount").isDouble() ? PaymentFinality::kMostConfirmations
      : PaymentFinality::confirmationsNeededForListed(amount);
  return text;
}

}  // namespace dinero::qt
