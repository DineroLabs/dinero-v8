#pragma once

#include <QDialog>
#include <QJsonObject>

class QLabel;
class QLineEdit;
class QPushButton;
class RpcClient;

// An older wallet, from before private accounts, cannot be given a private
// address. This dialog has the node make a new wallet from the same key
// (wallet.restore with from_open_wallet). The old wallet is not changed.
class OldWalletCopyDialog final : public QDialog {
  Q_OBJECT
public:
  OldWalletCopyDialog(RpcClient* rpc, const QString& oldWallet, const QStringList& wallets, QWidget* parent = nullptr);

  // After accept(): the node's reply, and the password that both wallets have.
  const QJsonObject& made() const { return made_; }
  QString password() const;
  // What the user is told then.
  static QString readyText(const QString& oldWallet, const QJsonObject& made);

  void reject() override;

protected:
  void showEvent(QShowEvent* event) override;

private:
  void say(const QString& status);
  void fitText();
  void make();
  void refused(const QString& error);
  void setBusy(bool busy);

  RpcClient* rpc_;
  QStringList wallets_;
  QLineEdit* name_;
  QLineEdit* password_;
  QLabel* status_;
  QPushButton* make_;
  QPushButton* cancel_;
  bool busy_ = false;
  QJsonObject made_;
};
