#include "oldwalletcopy.h"

#include <QCoreApplication>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QPushButton>
#include <QVBoxLayout>

#include "rpcclient.h"
#include "walletnameutils.h"

namespace {
const QString kReply = QStringLiteral("wallet.copyopen");
}

OldWalletCopyDialog::OldWalletCopyDialog(RpcClient* rpc, const QString& oldWallet, const QStringList& wallets,
                                         QWidget* parent)
    : QDialog(parent), rpc_(rpc), wallets_(wallets) {
  setObjectName(QStringLiteral("oldWalletCopy"));
  setWindowTitle(tr("New wallet with a private address"));
  setMinimumWidth(480);

  auto* layout = new QVBoxLayout(this);
  auto* what = new QLabel(tr("“%1” is an older wallet. It can hold public coins only. Dinero can make a new wallet "
                             "from the same key: it shows the same public coins and has a private address too.\n\n"
                             "Nothing is sent, and your old wallet stays as it is.").arg(oldWallet));
  what->setTextFormat(Qt::PlainText);
  what->setWordWrap(true);
  layout->addWidget(what);

  auto* form = new QFormLayout;
  name_ = new QLineEdit(uniqueRestoreName(oldWallet + QStringLiteral(" 2"), wallets));
  name_->setObjectName(QStringLiteral("oldWalletCopyName"));
  form->addRow(tr("Name of the new wallet"), name_);
  password_ = new QLineEdit;
  password_->setObjectName(QStringLiteral("oldWalletCopyPassword"));
  password_->setEchoMode(QLineEdit::Password);
  password_->setPlaceholderText(tr("Leave empty if it has no password"));
  form->addRow(tr("Password of the old wallet"), password_);
  layout->addLayout(form);

  status_ = new QLabel(tr("The new wallet gets the same password."));
  status_->setObjectName(QStringLiteral("oldWalletCopyStatus"));
  status_->setTextFormat(Qt::PlainText);
  status_->setWordWrap(true);
  layout->addWidget(status_);

  auto* buttons = new QDialogButtonBox;
  make_ = buttons->addButton(tr("Make new wallet"), QDialogButtonBox::AcceptRole);
  make_->setObjectName(QStringLiteral("oldWalletCopyMake"));
  make_->setDefault(true);
  cancel_ = buttons->addButton(tr("Cancel"), QDialogButtonBox::RejectRole);
  layout->addWidget(buttons);

  connect(make_, &QPushButton::clicked, this, &OldWalletCopyDialog::make);
  connect(cancel_, &QPushButton::clicked, this, &OldWalletCopyDialog::reject);
  connect(rpc_, &RpcClient::rpcResult, this, [this](const QString& method, const QJsonValue& result) {
    if (!busy_ || method != kReply) return;
    const auto reply = result.toObject();
    if (!reply.value(QStringLiteral("success")).toBool()) {
      refused(reply.value(QStringLiteral("error")).toString());
      return;
    }
    made_ = reply;
    busy_ = false;
    accept();
  });
  connect(rpc_, &RpcClient::rpcError, this, [this](const QString& method, int, const QString& message) {
    if (busy_ && method == kReply) refused(message);
  });
  name_->setFocus();
  name_->selectAll();
}

QString OldWalletCopyDialog::password() const { return password_->text(); }

void OldWalletCopyDialog::reject() {
  // The node finishes what it was asked; its answer decides what happens next.
  if (!busy_) QDialog::reject();
}

void OldWalletCopyDialog::showEvent(QShowEvent* event) {
  QDialog::showEvent(event);
  fitText();
}

void OldWalletCopyDialog::say(const QString& status) {
  status_->setText(status);
  fitText();
}

// The dialog gets its size before the application's style, and does not grow
// by itself when a longer text is set.
void OldWalletCopyDialog::fitText() {
  layout()->activate();
  resize(width(), qMax(height(), layout()->totalHeightForWidth(width())));
}

void OldWalletCopyDialog::setBusy(bool busy) {
  busy_ = busy;
  for (QWidget* widget : {static_cast<QWidget*>(name_), static_cast<QWidget*>(password_),
                          static_cast<QWidget*>(make_), static_cast<QWidget*>(cancel_)})
    widget->setEnabled(!busy);
}

void OldWalletCopyDialog::make() {
  if (busy_) return;
  QString name;
  QString problem = validateWalletNameInput(name_->text(), &name);
  if (problem.isEmpty() && uniqueRestoreName(name, wallets_) != name)
    problem = tr("A wallet with that name already exists. Choose another name.");
  if (!problem.isEmpty()) {
    say(problem);
    name_->setFocus();
    return;
  }
  setBusy(true);
  say(tr("Making the new wallet…"));
  rpc_->callNamedAs(QStringLiteral("wallet.restore"),
                    {{"name", name}, {"from_open_wallet", true}, {"password", password_->text()}}, kReply);
}

void OldWalletCopyDialog::refused(const QString& error) {
  setBusy(false);
  if (error.contains(QStringLiteral("Wrong password"))) {
    say(tr("The password is wrong. Nothing was changed."));
    password_->setFocus();
    password_->selectAll();
  } else if (classifyRestoreError(error) == RestoreErrorKind::NameExists) {
    say(tr("A wallet with that name already exists. Choose another name."));
    name_->setFocus();
    name_->selectAll();
  } else {
    say(tr("The new wallet was not made: %1").arg(error));
  }
}

QString OldWalletCopyDialog::readyText(const QString& oldWallet, const QJsonObject& made) {
  QStringList text;
  text << tr("“%1” is ready and open. Your node now reads the chain for it, which can take a while. After that it "
             "shows the same public coins as “%2”, and you can receive private coins in it.")
              .arg(made.value(QStringLiteral("wallet_name")).toString(), oldWallet);
  text << tr("From now on use only the new wallet: a payment from one of the two spends the coins of the other as "
             "well. Keep the old wallet, do not delete it.");
  text << (made.value(QStringLiteral("mnemonic_exportable")).toBool()
               ? tr("The recovery words of the old wallet are good for the new one too.")
               : tr("The old wallet has no recovery words, so the new one has none either. Make a backup of its "
                    "file (%1).").arg(QCoreApplication::translate("MainWindow", "Backup Wallet Data")));
  const double left = made.value(QStringLiteral("coins_not_copied")).toDouble();
  if (left > 0)
    text << tr("%1 DIN stay in the old wallet only: they belong to keys or contracts that were added to it.")
                .arg(QLocale(QLocale::English).toString(left, 'f', 8));
  return text.join(QStringLiteral("\n\n"));
}
