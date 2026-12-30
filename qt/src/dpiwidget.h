#pragma once

#include <QWidget>
#include <QProgressBar>
#include <QTabWidget>
#include <QTextEdit>
#include <QLineEdit>
#include <QPushButton>
#include <QLabel>
#include <QComboBox>
#include <QGroupBox>
#include <QTimer>
#include <QJsonObject>
#include <QJsonValue>

class RpcClient;

class DpiWidget : public QWidget {
    Q_OBJECT

public:
    explicit DpiWidget(RpcClient* rpc, QWidget* parent = nullptr);

Q_SIGNALS:
    // A dinero: link or bare address was reviewed in Pay; the payment itself
    // goes through the Send tab (fee choice, confirmation, wallet checks).
    void payToAddressRequested(const QString& address, const QString& amount, const QString& note);

public Q_SLOTS:
    // Drop wallet-bound state on wallet switch. Invoices encode the
    // active wallet's destination address; a tier-tracked txid was
    // produced by the previous wallet's UTXOs. Neither should bleed
    // into the next wallet's session.
    void clearWalletState();

private Q_SLOTS:
    void onCreateInvoice();
    void onCopyInvoice();
    void onVerifyPackage();
    void onDecodeInvoice();
    void onPayInvoice();
    void onPayClicked();
    void onCopyPackage();
    void onRpcResult(const QString& method, const QJsonValue& result);
    void onRpcError(const QString& method, int code, const QString& message);
    void onCountdownTick();
    void onTierPollTick();
    void updateHints();

private:
    void setupUI();
    void setupCollectTab();
    void setupPayTab();
    void startTierTracking(const QString& txid);
    void updateTierBadge(QLabel* badge, int tier, int confirmations, int needed = 0);  // needed: once in a block
    QLabel* makeHint(const char* objectName);

    RpcClient* rpc_;
    QTabWidget* tabs_;

    // Collect tab
    QLineEdit* collectAmountEdit_;
    QLineEdit* collectMemoEdit_;
    QComboBox* collectExpiryCombo_;
    QPushButton* createInvoiceBtn_;
    QLabel* invoiceQrLabel_;
    QLabel* invoiceIdLabel_;
    QLabel* invoiceDestLabel_;
    QLabel* invoiceAmountLabel_;
    QLabel* invoiceExpiryLabel_;
    QProgressBar* lifetime_ = nullptr;
    QTextEdit* invoiceTextEdit_;
    QPushButton* copyInvoiceBtn_;
    QWidget* detailsGroup_ = nullptr;           // invoice QR + details, shown once created
    QLabel* collectInvoicePlaceholder_ = nullptr;
    QLabel* collectCreateHint_ = nullptr;
    QLabel* collectVerifyHint_ = nullptr;
    QTextEdit* packageInputEdit_;
    QPushButton* verifyPackageBtn_;
    QLabel* verifyResultLabel_;
    QTextEdit* verifyDetailsEdit_;

    // Pay tab
    QTextEdit* payInvoiceInputEdit_;
    QPushButton* decodeInvoiceBtn_;
    QLabel* decodedAmountLabel_;
    QLabel* decodedDestLabel_;
    QLabel* decodedMemoLabel_;
    QLabel* decodedExpiryLabel_;
    QPushButton* payInvoiceBtn_;
    QLabel* payStatusLabel_;
    QTextEdit* packageOutputEdit_;
    QPushButton* copyPackageBtn_;
    QGroupBox* packageGroup_ = nullptr;
    QLabel* payPlainNote_ = nullptr;
    // Set when Review accepted a dinero: link or bare address instead of an invoice.
    bool payPlain_ = false;
    QString plainAddress_;
    QString plainAmount_;
    QString plainNote_;
    QLabel* payReviewHint_ = nullptr;

    // State
    QString collectInvoiceBase64_;
    QString payInvoiceBase64_;
    qint64 invoiceExpiryTimestamp_ = 0;
    QTimer* countdownTimer_;

    // Tier tracking
    QString trackedPayTxid_;
    QString trackedCollectTxid_;
    int payTier_ = 0;
    int payConfirmations_ = 0;
    int collectTier_ = 0;
    int collectConfirmations_ = 0;
    QTimer* tierPollTimer_;
    QLabel* payTierBadge_;
    QLabel* collectTierBadge_;
};
