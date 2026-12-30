#include "dpiwidget.h"
#include "rpcclient.h"
#include "QrUtil.h"
#include "scrollsupport.h"
#include "chromestyle.h"
#include "paycollectpolicy.h"
#include "paymentfinality.h"

#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QGridLayout>
#include <QGroupBox>
#include <QMessageBox>
#include <QClipboard>
#include <QApplication>
#include <QDateTime>
#include <QJsonDocument>
#include <QJsonArray>
#include <QScrollArea>

namespace {
constexpr int kFormStretch = 3;
constexpr int kCardStretch = 2;
constexpr int kGutter = 12;
const QString kCreateText = QStringLiteral("Create invoice");
const QString kVerifyText = QStringLiteral("Check payment");
const QString kReviewText = QStringLiteral("Review invoice");
const QString kPayText = QStringLiteral("Pay this invoice");
const QString kEmptyValue = QString::fromUtf8("\xE2\x80\x94");  // shown until there is a value
using PayCollectPolicy::Tone;
QString toneText(Tone tone, bool bold = false) {
    return QString("color: %1;%2").arg(PayCollectPolicy::toneColor(tone), bold ? " font-weight: bold;" : "");
}
}  // namespace

DpiWidget::DpiWidget(RpcClient* rpc, QWidget* parent)
    : QWidget(parent)
    , rpc_(rpc)
{
    setupUI();

    countdownTimer_ = new QTimer(this);
    countdownTimer_->setInterval(1000);
    connect(countdownTimer_, &QTimer::timeout, this, &DpiWidget::onCountdownTick);

    tierPollTimer_ = new QTimer(this);
    tierPollTimer_->setInterval(3000);
    connect(tierPollTimer_, &QTimer::timeout, this, &DpiWidget::onTierPollTick);

    connect(rpc_, &RpcClient::rpcResult, this, &DpiWidget::onRpcResult);
    connect(rpc_, &RpcClient::rpcError, this, &DpiWidget::onRpcError);
}

void DpiWidget::setupUI() {
    auto* mainLayout = new QVBoxLayout(this);
    mainLayout->setContentsMargins(0, 0, 0, 0);

    tabs_ = new QTabWidget;
    setupCollectTab();
    setupPayTab();
    mainLayout->addWidget(tabs_);
    connect(collectAmountEdit_, &QLineEdit::textChanged, this, &DpiWidget::updateHints);
    updateHints();
}

void DpiWidget::clearWalletState() {
    if (countdownTimer_) countdownTimer_->stop();
    if (tierPollTimer_)  tierPollTimer_->stop();

    collectInvoiceBase64_.clear();
    payInvoiceBase64_.clear();
    invoiceExpiryTimestamp_ = 0;

    trackedPayTxid_.clear();
    trackedCollectTxid_.clear();
    payTier_ = 0;
    payConfirmations_ = 0;
    collectTier_ = 0;
    collectConfirmations_ = 0;

    if (collectAmountEdit_) collectAmountEdit_->clear();
    if (collectMemoEdit_)   collectMemoEdit_->clear();
    if (invoiceQrLabel_)    invoiceQrLabel_->clear();
    if (invoiceIdLabel_)    invoiceIdLabel_->setText(kEmptyValue);
    if (invoiceDestLabel_)  invoiceDestLabel_->setText(kEmptyValue);
    if (invoiceAmountLabel_) invoiceAmountLabel_->setText(kEmptyValue);
    if (invoiceExpiryLabel_) invoiceExpiryLabel_->setText(kEmptyValue);
    if (lifetime_) lifetime_->hide();
    if (invoiceTextEdit_)   invoiceTextEdit_->clear();
    if (packageInputEdit_)  packageInputEdit_->clear();
    if (verifyResultLabel_) verifyResultLabel_->clear();
    if (verifyDetailsEdit_) verifyDetailsEdit_->clear();

    if (payInvoiceInputEdit_) payInvoiceInputEdit_->clear();
    if (decodedAmountLabel_)  decodedAmountLabel_->setText(kEmptyValue);
    if (decodedDestLabel_)    decodedDestLabel_->setText(kEmptyValue);
    if (decodedMemoLabel_)    decodedMemoLabel_->setText(kEmptyValue);
    if (decodedExpiryLabel_)  decodedExpiryLabel_->setText(kEmptyValue);
    if (payStatusLabel_)      payStatusLabel_->clear();
    if (packageOutputEdit_)   packageOutputEdit_->clear();

    if (payTierBadge_)     payTierBadge_->clear();
    if (collectTierBadge_) collectTierBadge_->clear();

    if (detailsGroup_) detailsGroup_->setVisible(false);
    if (collectInvoicePlaceholder_) collectInvoicePlaceholder_->setVisible(true);
    if (verifyResultLabel_) verifyResultLabel_->setVisible(false);
    if (verifyDetailsEdit_) verifyDetailsEdit_->setVisible(false);
    if (payStatusLabel_) payStatusLabel_->setVisible(false);
    if (packageGroup_) packageGroup_->setVisible(false);
    payPlain_ = false;
    if (payPlainNote_) payPlainNote_->setVisible(false);
    updateHints();
}

// ============================================================================
// Collect tab — merchant creates invoices, verifies payments
// ============================================================================

void DpiWidget::setupCollectTab() {
    auto* scroll = new QScrollArea;
    scroll->setWidgetResizable(true);
    scroll->setFocusPolicy(Qt::NoFocus);
    auto* collectWidget = new QWidget;
    auto* layout = new QVBoxLayout(collectWidget);

    // Same 3:2 split and gutter as the Overview and Covenants tabs.
    auto* row = new QHBoxLayout;
    row->setSpacing(kGutter);

    // --- Request a payment ---
    auto* createGroup = new QGroupBox(tr("Request a payment"));
    createGroup->setObjectName("collectForm");
    createGroup->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    auto* createLayout = new QGridLayout(createGroup);

    createLayout->addWidget(new QLabel(tr("Amount (DIN):")), 0, 0);
    collectAmountEdit_ = new QLineEdit;
    collectAmountEdit_->setLayoutDirection(Qt::LeftToRight);
    collectAmountEdit_->setObjectName("collectAmount");
    collectAmountEdit_->setPlaceholderText("e.g. 50.0");
    createLayout->addWidget(collectAmountEdit_, 0, 1);

    createLayout->addWidget(new QLabel(tr("Memo:")), 1, 0);
    collectMemoEdit_ = new QLineEdit;
    collectMemoEdit_->setPlaceholderText(tr("e.g. Order #12345"));
    createLayout->addWidget(collectMemoEdit_, 1, 1);

    createLayout->addWidget(new QLabel(tr("Expires in:")), 2, 0);
    collectExpiryCombo_ = new QComboBox;
    collectExpiryCombo_->addItem("5 minutes", 300);
    collectExpiryCombo_->addItem("15 minutes", 900);
    collectExpiryCombo_->addItem("1 hour", 3600);
    collectExpiryCombo_->addItem("24 hours", 86400);
    collectExpiryCombo_->setCurrentIndex(1);
    createLayout->addWidget(collectExpiryCombo_, 2, 1);

    createInvoiceBtn_ = new QPushButton(kCreateText);
    createInvoiceBtn_->setObjectName("collectCreate");
    createInvoiceBtn_->setStyleSheet(chromeButtonStyle());
    connect(createInvoiceBtn_, &QPushButton::clicked, this, &DpiWidget::onCreateInvoice);
    createLayout->addWidget(createInvoiceBtn_, 3, 0, 1, 2);

    collectCreateHint_ = makeHint("collectCreateHint");
    createLayout->addWidget(collectCreateHint_, 4, 0, 1, 2);
    createLayout->setRowStretch(5, 1);
    row->addWidget(createGroup, kFormStretch);

    // --- Your invoice: placeholder until one is created ---
    auto* invoiceCard = new QGroupBox(tr("Your invoice"));
    invoiceCard->setObjectName("collectInvoiceCard");
    invoiceCard->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    auto* cardLayout = new QVBoxLayout(invoiceCard);

    collectInvoicePlaceholder_ = new QLabel(tr("Your invoice and its QR code will appear here.\n"
                                            "Share it with the payer from the Dinero phone app "
                                            "(DineroDPI) or another Dinero wallet."));
    collectInvoicePlaceholder_->setObjectName("collectInvoicePlaceholder");
    collectInvoicePlaceholder_->setWordWrap(true);
    collectInvoicePlaceholder_->setAlignment(Qt::AlignCenter);
    collectInvoicePlaceholder_->setStyleSheet(
        "QLabel { color: #868e96; padding: 24px; border: 1px dashed #3d434d; border-radius: 8px; }");
    cardLayout->addWidget(collectInvoicePlaceholder_);

    detailsGroup_ = new QWidget;
    auto* detailsLayout = new QVBoxLayout(detailsGroup_);
    detailsLayout->setContentsMargins(0, 0, 0, 0);

    invoiceQrLabel_ = new QLabel;
    invoiceQrLabel_->setAlignment(Qt::AlignCenter);
    invoiceQrLabel_->setFixedSize(256, 256);
    detailsLayout->addWidget(invoiceQrLabel_, 0, Qt::AlignHCenter);

    auto* infoGrid = new QGridLayout;
    infoGrid->setColumnStretch(1, 1);
    infoGrid->addWidget(new QLabel(tr("Invoice ID:")), 0, 0);
    invoiceIdLabel_ = new QLabel(QString::fromUtf8("\xE2\x80\x94"));
    invoiceIdLabel_->setObjectName("collectInvoiceId");
    invoiceIdLabel_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    invoiceIdLabel_->setWordWrap(true);
    infoGrid->addWidget(invoiceIdLabel_, 0, 1);

    infoGrid->addWidget(new QLabel(tr("Pays to:")), 1, 0);
    invoiceDestLabel_ = new QLabel(QString::fromUtf8("\xE2\x80\x94"));
    invoiceDestLabel_->setObjectName("collectInvoiceDestination");
    invoiceDestLabel_->setWordWrap(true);
    invoiceDestLabel_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    infoGrid->addWidget(invoiceDestLabel_, 1, 1);

    infoGrid->addWidget(new QLabel(tr("Amount:")), 2, 0);
    invoiceAmountLabel_ = new QLabel(QString::fromUtf8("\xE2\x80\x94"));
    invoiceAmountLabel_->setObjectName("collectInvoiceAmount");
    infoGrid->addWidget(invoiceAmountLabel_, 2, 1);

    infoGrid->addWidget(new QLabel(tr("Expires:")), 3, 0);
    invoiceExpiryLabel_ = new QLabel(QString::fromUtf8("\xE2\x80\x94"));
    invoiceExpiryLabel_->setObjectName("collectInvoiceExpiry");
    infoGrid->addWidget(invoiceExpiryLabel_, 3, 1);
    lifetime_ = new QProgressBar;
    lifetime_->setObjectName("collectLifetime");
    lifetime_->setAccessibleName(tr("Invoice time remaining in seconds"));
    lifetime_->setFixedHeight(7);
    lifetime_->setTextVisible(false);
    lifetime_->setStyleSheet("QProgressBar { border:0; background:#373f4b; border-radius:3px; }"
                            "QProgressBar::chunk { background:#e6a567; border-radius:3px; }");
    lifetime_->hide();
    infoGrid->addWidget(lifetime_, 4, 0, 1, 2);
    detailsLayout->addLayout(infoGrid);

    invoiceTextEdit_ = new QTextEdit;
    invoiceTextEdit_->setLayoutDirection(Qt::LeftToRight);
    invoiceTextEdit_->setReadOnly(true);
    invoiceTextEdit_->setMaximumHeight(50);
    detailsLayout->addWidget(invoiceTextEdit_);

    copyInvoiceBtn_ = new QPushButton(tr("Copy invoice"));
    copyInvoiceBtn_->setStyleSheet(chromeButtonStyle());
    copyInvoiceBtn_->setEnabled(false);
    connect(copyInvoiceBtn_, &QPushButton::clicked, this, &DpiWidget::onCopyInvoice);
    detailsLayout->addWidget(copyInvoiceBtn_);

    detailsGroup_->setVisible(false);  // hidden until an invoice is created
    cardLayout->addWidget(detailsGroup_);
    cardLayout->addStretch(1);
    row->addWidget(invoiceCard, kCardStretch);
    layout->addLayout(row);

    // --- Confirm you were paid ---
    auto* verifyGroup = new QGroupBox(tr("Confirm you were paid"));
    verifyGroup->setObjectName("collectVerifyGroup");
    auto* verifyLayout = new QVBoxLayout(verifyGroup);

    auto* pastePrompt = new QLabel(tr("Paste the payment package the payer sent you:"));
    pastePrompt->setObjectName("collectPastePrompt");
    pastePrompt->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    verifyLayout->addWidget(pastePrompt);
    packageInputEdit_ = new QTextEdit;
    packageInputEdit_->setLayoutDirection(Qt::LeftToRight);
    packageInputEdit_->setMaximumHeight(60);
    packageInputEdit_->setPlaceholderText(tr("Paste payment package here..."));
    connect(packageInputEdit_, &QTextEdit::textChanged, this, &DpiWidget::updateHints);
    verifyLayout->addWidget(packageInputEdit_);

    verifyPackageBtn_ = new QPushButton(kVerifyText);
    verifyPackageBtn_->setObjectName("collectVerify");
    verifyPackageBtn_->setStyleSheet(chromeButtonStyle());
    connect(verifyPackageBtn_, &QPushButton::clicked, this, &DpiWidget::onVerifyPackage);
    verifyLayout->addWidget(verifyPackageBtn_);

    collectVerifyHint_ = makeHint("collectVerifyHint");
    verifyLayout->addWidget(collectVerifyHint_);

    verifyResultLabel_ = new QLabel;
    verifyResultLabel_->setObjectName("collectVerifyResult");
    verifyResultLabel_->setWordWrap(true);
    verifyResultLabel_->setTextFormat(Qt::RichText);
    verifyResultLabel_->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    verifyResultLabel_->setVisible(false);  // until there is a result
    verifyLayout->addWidget(verifyResultLabel_);

    verifyDetailsEdit_ = new QTextEdit;
    verifyDetailsEdit_->setObjectName("collectVerifyDetails");
    verifyDetailsEdit_->setReadOnly(true);
    verifyDetailsEdit_->setMaximumHeight(170);
    verifyDetailsEdit_->setVisible(false);
    verifyLayout->addWidget(verifyDetailsEdit_);

    collectTierBadge_ = new QLabel;
    collectTierBadge_->setTextFormat(Qt::RichText);
    collectTierBadge_->setWordWrap(true);
    collectTierBadge_->setVisible(false);
    verifyLayout->addWidget(collectTierBadge_);

    layout->addWidget(verifyGroup);
    layout->addStretch(1);  // spare height goes below the content, not into the boxes

    scroll->setWidget(collectWidget);
    ScrollSupport::enableForScrollArea(scroll, collectWidget);
    tabs_->addTab(scroll, "Collect");
}

// ============================================================================
// Pay tab — sender decodes invoice and pays
// ============================================================================

void DpiWidget::setupPayTab() {
    auto* scroll = new QScrollArea;
    scroll->setWidgetResizable(true);
    scroll->setFocusPolicy(Qt::NoFocus);
    auto* payWidget = new QWidget;
    auto* layout = new QVBoxLayout(payWidget);

    auto* row = new QHBoxLayout;
    row->setSpacing(kGutter);

    // --- Invoice Input ---
    auto* inputGroup = new QGroupBox(tr("Pay an invoice"));
    inputGroup->setObjectName("payForm");
    inputGroup->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    auto* inputLayout = new QVBoxLayout(inputGroup);

    auto* payPrompt = new QLabel(tr("Paste an invoice, a dinero: payment link or a Dinero address, "
                                 "for example from the Dinero phone app (DineroDPI):"));
    payPrompt->setWordWrap(true);
    payPrompt->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    inputLayout->addWidget(payPrompt);
    payInvoiceInputEdit_ = new QTextEdit;
    payInvoiceInputEdit_->setLayoutDirection(Qt::LeftToRight);
    payInvoiceInputEdit_->setObjectName("payInvoiceInput");
    payInvoiceInputEdit_->setMaximumHeight(60);
    payInvoiceInputEdit_->setPlaceholderText(tr("Paste invoice, payment link or address here..."));
    inputLayout->addWidget(payInvoiceInputEdit_);

    decodeInvoiceBtn_ = new QPushButton(kReviewText);
    decodeInvoiceBtn_->setObjectName("payReview");
    decodeInvoiceBtn_->setStyleSheet(chromeButtonStyle());
    connect(decodeInvoiceBtn_, &QPushButton::clicked, this, &DpiWidget::onDecodeInvoice);
    inputLayout->addWidget(decodeInvoiceBtn_);

    payReviewHint_ = makeHint("payReviewHint");
    inputLayout->addWidget(payReviewHint_);
    inputLayout->addStretch(1);
    row->addWidget(inputGroup, kFormStretch);

    // --- Decoded Details ---
    auto* decodedGroup = new QGroupBox(tr("Invoice details"));
    decodedGroup->setObjectName("payDetails");
    decodedGroup->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    auto* decodedLayout = new QVBoxLayout(decodedGroup);
    auto* decodedGrid = new QGridLayout;
    decodedGrid->setColumnStretch(1, 1);

    decodedGrid->addWidget(new QLabel(tr("Amount:")), 0, 0);
    decodedAmountLabel_ = new QLabel(QString::fromUtf8("\xE2\x80\x94"));
    decodedAmountLabel_->setObjectName("payDecodedAmount");
    decodedGrid->addWidget(decodedAmountLabel_, 0, 1);

    decodedGrid->addWidget(new QLabel(tr("Pays to:")), 1, 0);
    decodedDestLabel_ = new QLabel(QString::fromUtf8("\xE2\x80\x94"));
    decodedDestLabel_->setObjectName("payDecodedDestination");
    decodedDestLabel_->setWordWrap(true);
    decodedDestLabel_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    decodedGrid->addWidget(decodedDestLabel_, 1, 1);

    decodedGrid->addWidget(new QLabel(tr("Memo:")), 2, 0);
    decodedMemoLabel_ = new QLabel(QString::fromUtf8("\xE2\x80\x94"));
    decodedMemoLabel_->setObjectName("payDecodedMemo");
    decodedGrid->addWidget(decodedMemoLabel_, 2, 1);

    decodedGrid->addWidget(new QLabel(tr("Expires:")), 3, 0);
    decodedExpiryLabel_ = new QLabel(QString::fromUtf8("\xE2\x80\x94"));
    decodedExpiryLabel_->setObjectName("payDecodedExpiry");
    decodedGrid->addWidget(decodedExpiryLabel_, 3, 1);
    decodedLayout->addLayout(decodedGrid);

    payInvoiceBtn_ = new QPushButton(kPayText);
    payInvoiceBtn_->setObjectName("payConfirm");
    payInvoiceBtn_->setStyleSheet(chromeButtonStyle());
    payInvoiceBtn_->setEnabled(false);
    connect(payInvoiceBtn_, &QPushButton::clicked, this, &DpiWidget::onPayClicked);
    decodedLayout->addWidget(payInvoiceBtn_);

    payPlainNote_ = new QLabel(tr("Plain payment: no payment package is produced, so the recipient "
                               "confirms it in their own wallet."));
    payPlainNote_->setObjectName("payPlainNote");
    payPlainNote_->setWordWrap(true);
    payPlainNote_->setStyleSheet(PayCollectPolicy::pillStyle(Tone::Info));
    payPlainNote_->setVisible(false);
    decodedLayout->addWidget(payPlainNote_);

    payStatusLabel_ = new QLabel;
    payStatusLabel_->setWordWrap(true);
    payStatusLabel_->setVisible(false);
    decodedLayout->addWidget(payStatusLabel_);

    payTierBadge_ = new QLabel;
    payTierBadge_->setTextFormat(Qt::RichText);
    payTierBadge_->setWordWrap(true);
    payTierBadge_->setVisible(false);
    decodedLayout->addWidget(payTierBadge_);
    decodedLayout->addStretch(1);
    row->addWidget(decodedGroup, kCardStretch);
    layout->addLayout(row);

    // --- Package Output (after paying) ---
    packageGroup_ = new QGroupBox(tr("Payment package"));
    packageGroup_->setObjectName("payPackageGroup");
    auto* packageLayout = new QVBoxLayout(packageGroup_);

    auto* sendPrompt = new QLabel(tr("Send this to the person you paid, so they can confirm the payment:"));
    sendPrompt->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    packageLayout->addWidget(sendPrompt);
    packageOutputEdit_ = new QTextEdit;
    packageOutputEdit_->setLayoutDirection(Qt::LeftToRight);
    packageOutputEdit_->setReadOnly(true);
    packageOutputEdit_->setMaximumHeight(60);
    packageLayout->addWidget(packageOutputEdit_);

    copyPackageBtn_ = new QPushButton(tr("Copy package"));
    copyPackageBtn_->setStyleSheet(chromeButtonStyle());
    copyPackageBtn_->setEnabled(false);
    connect(copyPackageBtn_, &QPushButton::clicked, this, &DpiWidget::onCopyPackage);
    packageLayout->addWidget(copyPackageBtn_);

    packageGroup_->setVisible(false);  // until a payment produced a package
    layout->addWidget(packageGroup_);
    connect(payInvoiceInputEdit_, &QTextEdit::textChanged, this, [this]() {
        payInvoiceBase64_.clear();
        payPlain_ = false;
        payPlainNote_->setVisible(false);
        payInvoiceBtn_->setText(kPayText);
        payInvoiceBtn_->setEnabled(false);
        packageOutputEdit_->clear();
        copyPackageBtn_->setEnabled(false);
        packageGroup_->setVisible(false);
        payStatusLabel_->clear();
        payStatusLabel_->setVisible(false);
        updateHints();
    });
    layout->addStretch(1);

    scroll->setWidget(payWidget);
    ScrollSupport::enableForScrollArea(scroll, payWidget);
    tabs_->addTab(scroll, "Pay");
}

QLabel* DpiWidget::makeHint(const char* objectName) {
    auto* hint = new QLabel;
    hint->setObjectName(objectName);
    hint->setWordWrap(true);
    hint->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    hint->setStyleSheet(PayCollectPolicy::pillStyle(PayCollectPolicy::Tone::Warn));
    return hint;
}

// Say what is missing instead of leaving a button that fails with a dialog.
void DpiWidget::updateHints() {
    auto show = [](QPushButton* button, QLabel* hint, const QString& blocker, bool busy) {
        if (!button || !hint) return;
        if (!busy) button->setEnabled(blocker.isEmpty());
        hint->setText(blocker.isEmpty() ? QString() : "To continue: " + blocker);
        hint->setVisible(!blocker.isEmpty());
    };
    show(createInvoiceBtn_, collectCreateHint_,
         PayCollectPolicy::amountBlocker(collectAmountEdit_ ? collectAmountEdit_->text() : QString()),
         createInvoiceBtn_ && createInvoiceBtn_->text() != kCreateText);

    QString verifyBlocker;
    if (collectInvoiceBase64_.isEmpty()) verifyBlocker = "Create an invoice first";
    else if (packageInputEdit_ && packageInputEdit_->toPlainText().trimmed().isEmpty())
        verifyBlocker = "Paste the payment package";
    show(verifyPackageBtn_, collectVerifyHint_, verifyBlocker,
         verifyPackageBtn_ && verifyPackageBtn_->text() != kVerifyText);

    const auto target = PayCollectPolicy::classifyPayInput(
        payInvoiceInputEdit_ ? payInvoiceInputEdit_->toPlainText() : QString(),
        QDateTime::currentSecsSinceEpoch());
    QString reviewBlocker;
    if (target.kind == PayCollectPolicy::PayTarget::Kind::Empty)
        reviewBlocker = "Paste an invoice, payment link or address to review it";
    else if (target.kind == PayCollectPolicy::PayTarget::Kind::Invalid)
        reviewBlocker = target.error;
    show(decodeInvoiceBtn_, payReviewHint_, reviewBlocker,
         decodeInvoiceBtn_ && decodeInvoiceBtn_->text() != kReviewText);
}

// ============================================================================
// Slot: Create Invoice
// ============================================================================

void DpiWidget::onCreateInvoice() {
    QString amountStr = collectAmountEdit_->text().trimmed();
    if (amountStr.isEmpty()) {
        QMessageBox::warning(this, tr("Input Required"), tr("Please enter an amount."));
        return;
    }

    double amount = amountStr.toDouble();
    if (amount <= 0) {
        QMessageBox::warning(this, tr("Invalid Amount"), tr("Amount must be greater than 0."));
        return;
    }

    QJsonObject params;
    params["amount"] = amount;
    params["memo"] = collectMemoEdit_->text().trimmed();
    params["expiry_seconds"] = collectExpiryCombo_->currentData().toInt();

    createInvoiceBtn_->setEnabled(false);
    createInvoiceBtn_->setText(tr("Creating..."));
    rpc_->callNamed("dpi.createinvoice", params);
}

// ============================================================================
// Slot: Copy Invoice
// ============================================================================

void DpiWidget::onCopyInvoice() {
    if (collectInvoiceBase64_.isEmpty()) return;
    QApplication::clipboard()->setText(collectInvoiceBase64_);
    copyInvoiceBtn_->setText(tr("Copied!"));
    QTimer::singleShot(1500, this, [this]() {
        copyInvoiceBtn_->setText(tr("Copy invoice"));
    });
}

// ============================================================================
// Slot: Verify Package
// ============================================================================

void DpiWidget::onVerifyPackage() {
    QString packageB64 = packageInputEdit_->toPlainText().trimmed();
    if (packageB64.isEmpty()) {
        QMessageBox::warning(this, tr("Input Required"), tr("Paste a payment package first."));
        return;
    }
    if (collectInvoiceBase64_.isEmpty()) {
        QMessageBox::warning(this, tr("No Invoice"), tr("Create an invoice first."));
        return;
    }

    QJsonObject params;
    params["package"] = packageB64;
    params["invoice"] = collectInvoiceBase64_;

    verifyPackageBtn_->setEnabled(false);
    verifyPackageBtn_->setText(tr("Verifying..."));
    rpc_->callNamed("dpi.verifypackage", params);
}

// ============================================================================
// Slot: Decode Invoice (Pay tab)
// ============================================================================

void DpiWidget::onDecodeInvoice() {
    QString invoiceB64 = payInvoiceInputEdit_->toPlainText().trimmed();
    if (invoiceB64.isEmpty()) {
        QMessageBox::warning(this, tr("Input Required"), tr("Paste an invoice first."));
        return;
    }

    // Payment links and bare addresses are reviewed here and paid from Send.
    using Kind = PayCollectPolicy::PayTarget::Kind;
    const auto target = PayCollectPolicy::classifyPayInput(invoiceB64, QDateTime::currentSecsSinceEpoch());
    if (target.kind == Kind::Invalid) {
        updateHints();
        return;
    }
    if (target.kind == Kind::Link || target.kind == Kind::Address) {
        payPlain_ = true;
        plainAddress_ = target.address;
        plainAmount_ = target.amount;
        decodedAmountLabel_->setText(target.amount.isEmpty() ? QString("Enter it in Send")
                                                             : target.amount + " DIN");
        decodedDestLabel_->setText(target.address);
        decodedMemoLabel_->setText(target.label.isEmpty() ? QString("(none)") : target.label);
        const QString expires = target.expiresAt > 0
            ? QDateTime::fromSecsSinceEpoch(target.expiresAt).toString("HH:mm") : QString();
        decodedExpiryLabel_->setText(expires.isEmpty() ? QString("No expiry") : "at " + expires);
        decodedExpiryLabel_->setStyleSheet(QString());
        if (target.kind == Kind::Link) {
            plainNote_ = "From Pay: payment link";
            if (!target.label.isEmpty()) plainNote_ += QString::fromUtf8(" for \xE2\x80\x9C%1\xE2\x80\x9D").arg(target.label);
            if (!expires.isEmpty()) plainNote_ += ", expires at " + expires;
            plainNote_ += target.amount.isEmpty() ? ". Enter the amount, check the fee, then send."
                                                  : ". Check the amount and fee, then send.";
        } else {
            plainNote_ = "From Pay: enter the amount, check the fee, then send.";
        }
        payInvoiceBtn_->setText(tr("Continue in Send"));
        payInvoiceBtn_->setEnabled(true);
        payPlainNote_->setVisible(true);
        return;
    }

    payInvoiceBase64_ = invoiceB64;

    QJsonObject params;
    params["invoice"] = invoiceB64;

    decodeInvoiceBtn_->setEnabled(false);
    decodeInvoiceBtn_->setText(tr("Decoding..."));
    rpc_->callNamed("dpi.decodeinvoice", params);
}

// ============================================================================
// Slot: Pay Invoice
// ============================================================================

void DpiWidget::onPayClicked() {
    if (payPlain_) {
        Q_EMIT payToAddressRequested(plainAddress_, plainAmount_, plainNote_);
        return;
    }
    onPayInvoice();
}

void DpiWidget::onPayInvoice() {
    if (payInvoiceBase64_.isEmpty()) return;

    QJsonObject params;
    params["invoice"] = payInvoiceBase64_;

    payInvoiceBtn_->setEnabled(false);
    payInvoiceBtn_->setText(tr("Paying..."));
    payStatusLabel_->setText(tr("Processing payment..."));
    payStatusLabel_->setStyleSheet(toneText(Tone::Neutral));
    payStatusLabel_->setVisible(true);
    rpc_->callNamed("dpi.payinvoice", params);
}

// ============================================================================
// Slot: Copy Package
// ============================================================================

void DpiWidget::onCopyPackage() {
    QString pkg = packageOutputEdit_->toPlainText().trimmed();
    if (pkg.isEmpty()) return;
    QApplication::clipboard()->setText(pkg);
    copyPackageBtn_->setText(tr("Copied!"));
    QTimer::singleShot(1500, this, [this]() {
        copyPackageBtn_->setText(tr("Copy package"));
    });
}

// ============================================================================
// RPC Result Handler
// ============================================================================

void DpiWidget::onRpcResult(const QString& method, const QJsonValue& result) {
    if (method == "dpi.createinvoice") {
        createInvoiceBtn_->setText(kCreateText);
        updateHints();

        if (!result.isObject()) return;
        auto obj = result.toObject();
        if (obj.contains("error") && !obj["error"].toString().isEmpty()) {
            QMessageBox::warning(this, tr("Invoice Error"), obj["error"].toString());
            return;
        }

        collectInvoiceBase64_ = obj["invoice"].toString();
        collectInvoicePlaceholder_->setVisible(false);
        detailsGroup_->setVisible(true);
        copyInvoiceBtn_->setEnabled(!collectInvoiceBase64_.isEmpty());
        updateHints();
        invoiceIdLabel_->setText(obj["invoice_id"].toString());
        invoiceDestLabel_->setText(obj["destination"].toString());
        invoiceAmountLabel_->setText(
            QString("%1 DIN").arg(obj["amount_din"].toDouble(), 0, 'f', 8));
        invoiceTextEdit_->setText(collectInvoiceBase64_);

        // Start countdown
        qint64 ts = static_cast<qint64>(obj["timestamp"].toDouble());
        int expiry = obj["expiry_seconds"].toInt();
        invoiceExpiryTimestamp_ = ts + expiry;
        lifetime_->setRange(0, qMax(1, expiry));
        lifetime_->setVisible(expiry > 0 && ts > 0);
        lifetime_->setToolTip(tr("Expires %1 (local time)").arg(
            QDateTime::fromSecsSinceEpoch(invoiceExpiryTimestamp_).toString("yyyy-MM-dd hh:mm:ss")));
        countdownTimer_->start();
        onCountdownTick();

        // The invoice QR encodes the raw base64, as in the mobile wallets.
        QImage qr = QrUtil::makeQr(collectInvoiceBase64_, 320, 4, /*ecLevel=*/3);
        if (!qr.isNull()) {
            invoiceQrLabel_->setPixmap(
                QPixmap::fromImage(qr).scaled(invoiceQrLabel_->size(),
                    Qt::KeepAspectRatio, Qt::SmoothTransformation));
        }
    }
    else if (method == "dpi.decodeinvoice") {
        decodeInvoiceBtn_->setText(kReviewText);
        updateHints();

        if (!result.isObject()) return;
        auto obj = result.toObject();
        if (obj.contains("error") && !obj["error"].toString().isEmpty()) {
            QMessageBox::warning(this, tr("Decode Error"), obj["error"].toString());
            payInvoiceBase64_.clear();
            payInvoiceBtn_->setEnabled(false);
            return;
        }

        decodedAmountLabel_->setText(
            QString("%1 DIN").arg(obj["amount_din"].toDouble(), 0, 'f', 8));
        decodedDestLabel_->setText(obj["destination_address"].toString());
        decodedMemoLabel_->setText(
            obj["memo"].toString().isEmpty() ? "(none)" : obj["memo"].toString());

        bool expired = obj["expired"].toBool();
        if (expired) {
            decodedExpiryLabel_->setText(tr("Expired"));
            decodedExpiryLabel_->setStyleSheet(toneText(Tone::Bad, true));
            payInvoiceBase64_.clear();
            payInvoiceBtn_->setEnabled(false);
        } else {
            int expiry = obj["expiry"].toInt();
            decodedExpiryLabel_->setText(QString("%1 seconds").arg(expiry));
            decodedExpiryLabel_->setStyleSheet("");
            payInvoiceBtn_->setEnabled(true);
        }
    }
    else if (method == "dpi.payinvoice") {
        payInvoiceBtn_->setEnabled(true);
        payInvoiceBtn_->setText(kPayText);

        if (!result.isObject()) return;
        auto obj = result.toObject();
        payStatusLabel_->setVisible(true);
        if (obj.contains("error") && !obj["error"].toString().isEmpty()) {
            payStatusLabel_->setText("Payment failed: " + obj["error"].toString());
            payStatusLabel_->setStyleSheet(toneText(Tone::Bad));
            return;
        }

        QString txid = obj["txid"].toString();
        QString packageB64 = obj["package"].toString();
        packageOutputEdit_->setText(packageB64);
        copyPackageBtn_->setEnabled(!packageB64.isEmpty());
        packageGroup_->setVisible(!packageB64.isEmpty());
        payStatusLabel_->setText(QString("Payment sent. TxID: %1").arg(txid));
        payStatusLabel_->setStyleSheet(toneText(Tone::Good, true));

        // Start tier tracking for this payment
        startTierTracking(txid);
        trackedPayTxid_ = txid;
        payTier_ = 1;
        payConfirmations_ = 0;
        updateTierBadge(payTierBadge_, payTier_, payConfirmations_);
        payTierBadge_->setVisible(true);
    }
    else if (method == "dpi.verifypackage") {
        verifyPackageBtn_->setText(kVerifyText);
        updateHints();

        if (!result.isObject()) return;
        auto obj = result.toObject();
        verifyResultLabel_->setVisible(true);
        if (obj.contains("error") && !obj["error"].toString().isEmpty()) {
            verifyResultLabel_->setText("Error: " + obj["error"].toString().toHtmlEscaped());
            verifyResultLabel_->setStyleSheet(toneText(Tone::Bad));
            return;
        }
        verifyResultLabel_->setStyleSheet(QString());

        QString tier = obj["tier"].toString();
        double risk = obj["risk_score"].toDouble();
        QJsonObject checks = obj["checks"].toObject();

        const auto verdict = PayCollectPolicy::verifyResult(tier);
        verifyResultLabel_->setToolTip(verdict.tooltip);

        // UTXO proof presence indicator
        bool hasProofs = obj.contains("utreexo_proofs") &&
                         obj["utreexo_proofs"].isObject();
        const PayCollectPolicy::Badge proofBadge = hasProofs
            ? PayCollectPolicy::Badge{"UTXO proofs checked", Tone::Good, {}}
            : PayCollectPolicy::Badge{"No UTXO proofs", Tone::Neutral, {}};
        verifyResultLabel_->setText(
            PayCollectPolicy::badgeHtml(verdict) + "&nbsp;&nbsp;" + PayCollectPolicy::badgeHtml(proofBadge) +
            QString("&nbsp;&nbsp;Risk score %1").arg(risk, 0, 'f', 2));

        // Verification checks
        auto checkLine = [](bool ok, const QString& label) -> QString {
            return QString::fromUtf8("%1 %2\n").arg(ok ? QString::fromUtf8("\xE2\x9C\x93") : QString::fromUtf8("\xE2\x9C\x97"), label);
        };
        QString details;
        details += checkLine(checks["invoice_bound"].toBool(), "Invoice bound");
        details += checkLine(checks["output_match"].toBool(), "Output match");
        details += checkLine(checks["amount_match"].toBool(), "Amount match");
        details += checkLine(checks["attestation_valid"].toBool(), "Attestation valid");
        details += checkLine(checks["seen_in_mempool"].toBool(), "Seen in mempool");
        details += checkLine(!checks["conflicts_found"].toBool(), "No conflicts");
        details += checkLine(!checks["expired"].toBool(), "Not expired");
        details += checkLine(checks["utreexo_proofs_valid"].toBool(), "Utreexo UTXO proofs");

        // UTXO proof status summary
        if (hasProofs) {
            auto proofs = obj["utreexo_proofs"].toObject();
            bool hasAnchor = proofs.contains("anchor");
            int inputCount = proofs["inputs"].toArray().size();
            details += QString("\nUTXO Proofs: %1 input(s) verified%2\n")
                .arg(inputCount)
                .arg(hasAnchor ? " (anchored)" : "");
        } else {
            details += "\nUTXO Proofs: not available (bridge not running)\n";
        }
        verifyDetailsEdit_->setText(details);
        verifyDetailsEdit_->setVisible(true);

        // Start tier tracking if we have a txid
        QString collectTxid = obj["txid"].toString();
        if (!collectTxid.isEmpty() && tier == "T1") {
            trackedCollectTxid_ = collectTxid;
            collectTier_ = 1;
            collectConfirmations_ = 0;
            startTierTracking(collectTxid);
            updateTierBadge(collectTierBadge_, collectTier_, collectConfirmations_);
            collectTierBadge_->setVisible(true);
        }
    }
    else if (method == "wallet.listtransactions") {
        // Tier progression polling response
        if (!result.isObject() && !result.isArray()) return;
        QJsonArray txList;
        if (result.isArray()) {
            txList = result.toArray();
        } else if (result.isObject()) {
            auto obj = result.toObject();
            if (obj.contains("transactions"))
                txList = obj["transactions"].toArray();
            else if (obj.contains("result"))
                txList = obj["result"].toArray();
        }

        // Build txid -> confirmations map, and how many each payment needs
        QHash<QString, int> confMap, neededMap;
        for (const auto& val : txList) {
            auto tx = val.toObject();
            QString txid = tx["txid"].toString();
            int conf = tx["confirmations"].toInt(0);
            if (!txid.isEmpty()) {
                confMap[txid] = conf;
                const auto amount = tx["amount"];
                const int needed = amount.isDouble() && !tx["amount_hidden"].toBool()
                    ? PaymentFinality::confirmationsNeededForListed(amount.toDouble()) : PaymentFinality::kMostConfirmations;
                neededMap[txid] = qMax(neededMap.value(txid), needed);
            }
        }

        // Update pay tier (T1=verified+mempool, T2=in a block, T3=final for its
        // amount). Back to T1 when that block was replaced.
        if (!trackedPayTxid_.isEmpty() && confMap.contains(trackedPayTxid_)) {
            int conf = confMap[trackedPayTxid_];
            payConfirmations_ = conf;
            const int needed = neededMap[trackedPayTxid_];
            payTier_ = PayCollectPolicy::paymentTier(conf, needed);
            updateTierBadge(payTierBadge_, payTier_, payConfirmations_, needed);
        } else if (!trackedPayTxid_.isEmpty() && payTier_ < 1) {
            // Not in wallet list yet — might still be propagating
        }

        // Update collect tier (same semantics)
        if (!trackedCollectTxid_.isEmpty() && confMap.contains(trackedCollectTxid_)) {
            int conf = confMap[trackedCollectTxid_];
            collectConfirmations_ = conf;
            const int needed = neededMap[trackedCollectTxid_];
            collectTier_ = PayCollectPolicy::paymentTier(conf, needed);
            updateTierBadge(collectTierBadge_, collectTier_, collectConfirmations_, needed);
        }
    }
}

// ============================================================================
// RPC Error Handler
// ============================================================================

void DpiWidget::onRpcError(const QString& method, int code, const QString& message) {
    QString err = QString("%1 (code %2)").arg(message).arg(code);

    if (method == "dpi.createinvoice") {
        createInvoiceBtn_->setText(kCreateText);
        updateHints();
        QMessageBox::warning(this, tr("Invoice Error"), err);
    }
    else if (method == "dpi.decodeinvoice") {
        decodeInvoiceBtn_->setText(kReviewText);
        updateHints();
        payInvoiceBase64_.clear();
        QMessageBox::warning(this, tr("Decode Error"), err);
    }
    else if (method == "dpi.payinvoice") {
        payInvoiceBtn_->setEnabled(true);
        payInvoiceBtn_->setText(kPayText);
        payStatusLabel_->setText("Error: " + err);
        payStatusLabel_->setStyleSheet(toneText(Tone::Bad));
        payStatusLabel_->setVisible(true);
    }
    else if (method == "dpi.verifypackage") {
        verifyPackageBtn_->setText(kVerifyText);
        updateHints();
        verifyResultLabel_->setText("Error: " + err.toHtmlEscaped());
        verifyResultLabel_->setStyleSheet(toneText(Tone::Bad));
        verifyResultLabel_->setVisible(true);
    }
}

// ============================================================================
// Tier Tracking
// ============================================================================

void DpiWidget::startTierTracking(const QString& txid) {
    Q_UNUSED(txid)
    if (!tierPollTimer_->isActive()) {
        tierPollTimer_->start();
    }
}

void DpiWidget::updateTierBadge(QLabel* badge, int tier, int confirmations, int needed) {
    const auto status = PayCollectPolicy::paymentStatus(tier, confirmations, needed);
    badge->setText(PayCollectPolicy::badgeHtml(status));
    badge->setToolTip(status.tooltip);
}

void DpiWidget::onTierPollTick() {
    // Poll wallet.listtransactions for confirmation updates
    const bool anyActive =
        (!trackedPayTxid_.isEmpty() && payConfirmations_ < PaymentFinality::kWatchedBlocks) ||
        (!trackedCollectTxid_.isEmpty() && collectConfirmations_ < PaymentFinality::kWatchedBlocks);

    if (!anyActive) {
        tierPollTimer_->stop();
        return;
    }

    // Request wallet.listtransactions — the result comes back via onRpcResult
    QJsonObject params;
    rpc_->callNamed("wallet.listtransactions", params);
}

// ============================================================================
// Countdown Timer
// ============================================================================

void DpiWidget::onCountdownTick() {
    if (invoiceExpiryTimestamp_ == 0) return;

    qint64 remaining = invoiceExpiryTimestamp_ - QDateTime::currentSecsSinceEpoch();
    lifetime_->setValue(int(qBound(qint64(0), remaining, qint64(lifetime_->maximum()))));
    if (remaining <= 0) {
        invoiceExpiryLabel_->setText(tr("Expired"));
        invoiceExpiryLabel_->setStyleSheet(toneText(Tone::Bad, true));
        countdownTimer_->stop();
    } else {
        int min = static_cast<int>(remaining / 60);
        int sec = static_cast<int>(remaining % 60);
        invoiceExpiryLabel_->setText(
            QString("%1:%2 remaining").arg(min, 2, 10, QChar('0')).arg(sec, 2, 10, QChar('0')));
        invoiceExpiryLabel_->setStyleSheet(toneText(Tone::Good));
    }
}
