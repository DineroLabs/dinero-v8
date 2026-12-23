#include "orchardwidget.h"

#include "chromestyle.h"
#include "paycollectpolicy.h"
#include "rpcclient.h"

#include <QJsonArray>
#include <QShowEvent>
#include <QApplication>
#include <QClipboard>
#include <QComboBox>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QSignalBlocker>
#include <QTableWidget>
#include <QTimer>
#include <QVBoxLayout>

using PayCollectPolicy::Tone;
namespace OC = OrchardContract;
namespace OF = OrchardFlow;

namespace {
constexpr int kFormStretch = 3, kCardStretch = 2, kGutter = 12;
constexpr int kPollMs = 3000;
constexpr int kAccountDiscoveryReadyMs = 60000;
// The page ticks every kPollMs, but it only reads the account when a block
// has arrived since the last read. Every wallet.orchard.* read takes the
// wallet's database lease on the node, and a page that read four times every
// three seconds kept the node's own delivery of new blocks waiting for it
// (measured on a v8.2.5 desktop: the account fell further behind the chain
// the longer the page polled). Without news of a block the data is read again
// only as a slow heartbeat, or sooner when the last read was refused.
constexpr int kHeartbeatMs = 60000;
// A refusal costs the node about a quarter of a second and usually clears
// within one block's delivery: ask again soon.
constexpr int kRefusedRetryMs = 2500;
// One refusal after a block is ordinary and changes nothing on screen. Only
// when no answer has come for this long is the balance shown as old.
constexpr int kRefusedShownMs = 10000;
constexpr int kAccountDiscoveryRetryMs = 15000;
const QString kDash = QString::fromUtf8("—");
const QString kUnknown = QStringLiteral("Unknown");

QPushButton* ChromeButton(const QString& text, const QString& tip, const char* name, QWidget* parent) {
    auto* b = new QPushButton(text, parent);
    b->setObjectName(name);
    b->setStyleSheet(chromeButtonStyle());
    b->setToolTip(tip);
    return b;
}
QLabel* Pill(Tone tone, const QString& text, const char* name, QWidget* parent) {
    auto* l = new QLabel(text, parent);
    l->setObjectName(name);
    l->setWordWrap(true);
    l->setStyleSheet(PayCollectPolicy::pillStyle(tone));
    l->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
    return l;
}
QLabel* Plain(const QString& text, QWidget* parent) {
    auto* l = new QLabel(text, parent);
    l->setStyleSheet("QLabel { background: transparent; }");
    return l;
}
QLabel* Muted(const QString& text, QWidget* parent) {
    auto* l = new QLabel(text, parent);
    l->setWordWrap(true);
    l->setStyleSheet("QLabel { color: #9fb3c8; background: transparent; }");
    return l;
}
void ShareRow(QHBoxLayout* row, QGroupBox* form, QGroupBox* card) {
    row->setSpacing(kGutter);
    form->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    card->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    row->addWidget(form, kFormStretch, Qt::AlignTop);
    row->addWidget(card, kCardStretch, Qt::AlignTop);
}
Tone ToneOf(OF::State s) {
    switch (s) {
        case OF::State::Confirmed: return Tone::Good;
        case OF::State::Submitted: return Tone::Info;
        case OF::State::Rejected: return Tone::Bad;
        case OF::State::NeedsRetry: return Tone::Warn;
        case OF::State::FeeTooLow: return Tone::Warn;
        case OF::State::Archived: return Tone::Neutral;
        default: return Tone::Neutral;
    }
}
QString FriendlyError(const QString& e) {
    if (e.contains("backend unavailable", Qt::CaseInsensitive) ||
        e.contains("Method not found", Qt::CaseInsensitive))
        return "Orchard isn't available on this node yet.";
    return e;
}
// Fee may be zero; amounts may not. Same exact parsing either way.
std::optional<quint64> ParseFee(const QString& text) {
    const QString t = text.trimmed();
    if (t == "0" || t == "0.0" || t == "0.00000000") return quint64(0);
    return OF::ParseDin(t);
}
}  // namespace

OrchardWidget::OrchardWidget(RpcClient* rpc, QWidget* parent) : QWidget(parent), rpc_(rpc), refusalGraceMs_(kRefusedShownMs) {
    setupUi();
    // A null client is a passive view: requests are observable, no I/O occurs.
    if (rpc_) {
        connect(rpc_, &RpcClient::rpcResult, this, &OrchardWidget::onRpcResult);
        connect(rpc_, &RpcClient::rpcErrorDetailed, this, &OrchardWidget::onRpcErrorDetailed);
        connect(rpc_, &RpcClient::connectionContextChanged, this, &OrchardWidget::onConnectionContextChanged);
    }
    poll_ = new QTimer(this);
    poll_->setInterval(kPollMs);
    connect(poll_, &QTimer::timeout, this, &OrchardWidget::onPoll);
    setChain(chain_);
}

void OrchardWidget::setupUi() {
    auto* root = new QVBoxLayout(this);
    root->setSpacing(kGutter);
    root->addWidget(Pill(Tone::Info,
                         tr("Orchard — checking activation status with the node…"),
                         "orchardIntro", this));

    // --- Row 1: account | balance ---
    auto* account = new QGroupBox(tr("Orchard account"), this);
    account->setObjectName("orchardAccount");
    auto* accountGrid = new QGridLayout(account);
    accountSelector_=new QComboBox(account);
    accountSelector_->setObjectName("orchardAccountSelector");
    accountSelector_->setToolTip(tr("Choose an existing account reported by this wallet. Account numbers need not be consecutive."));
    accountStatus_ = Plain(tr("Accounts unknown"), account);
    accountStatus_->setObjectName("orchardAccountStatus");
    createAccount_ = ChromeButton(tr("Set up Orchard account"),
                                  tr("Create the Orchard account in this wallet (account 0). Needs the wallet unlocked."),
                                  "orchardCreateAccount", account);
    accountGrid->addWidget(accountSelector_,0,0);
    accountGrid->addWidget(accountStatus_, 1, 0);
    accountGrid->addWidget(createAccount_, 2, 0, Qt::AlignLeft);
    connect(accountSelector_,&QComboBox::currentIndexChanged,this,&OrchardWidget::onAccountChanged);

    auto* balanceCard = new QGroupBox(tr("Orchard balance"), this);
    balanceCard->setObjectName("orchardBalanceCard");
    auto* balanceLayout = new QVBoxLayout(balanceCard);
    balance_ = Plain(kUnknown, balanceCard);
    balance_->setObjectName("orchardBalance");
    balance_->setToolTip(tr("Shown as Unknown until the node can report it; never assumed to be zero"));
    balanceLayout->addWidget(balance_);
    // Shown only on regtest while its Dinero pool is active, so these texts stay
    // English. Translate them before the pool is scheduled anywhere else.
    migrate_=ChromeButton(QStringLiteral("Review private migration"),QStringLiteral("Move existing Orchard notes to this wallet’s Dinero shielded account."),
                          "orchardPrivateMigration",balanceCard);
    balanceLayout->addWidget(migrate_);
    dineroAddress_ = Plain(QString(), balanceCard);
    dineroAddress_->setWordWrap(true);
    dineroAddress_->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
    balanceLayout->addWidget(dineroAddress_);
    migrate_->hide();
    connect(migrate_,&QPushButton::clicked,this,[this]{
        if(!migrationAvailable_ || migrationPending_ || !unlocked_ || !accountKnown())return;
        migrationPending_=true;updateForm();
        send("migrationInfo","wallet.orchard.migrationinfo",{{"account",qint64(account_)}});
    });
    withdrawalForm_ = new QWidget(balanceCard);
    auto* withdrawalLayout = new QVBoxLayout(withdrawalForm_);
    withdrawalLayout->setContentsMargins(0, 0, 0, 0);
    withdrawalAddress_ = new QLineEdit(withdrawalForm_);
    withdrawalAddress_->setObjectName("dineroWithdrawalAddress");
    withdrawalAddress_->setPlaceholderText(QStringLiteral("Transparent DIN address"));
    withdrawalAddress_->setMaxLength(90);
    withdrawalAmount_ = new QLineEdit(withdrawalForm_);
    withdrawalAmount_->setObjectName("dineroWithdrawalAmount");
    withdrawalAmount_->setPlaceholderText(QStringLiteral("Withdrawal amount in DIN"));
    withdraw_ = ChromeButton(QStringLiteral("Review transparent withdrawal"), QStringLiteral("Spend from this Dinero shielded account."),
                             "dineroWithdrawal", withdrawalForm_);
    withdrawalLayout->addWidget(withdrawalAddress_);
    withdrawalLayout->addWidget(withdrawalAmount_);
    withdrawalLayout->addWidget(withdraw_);
    balanceLayout->addWidget(withdrawalForm_);
    withdrawalForm_->hide();
    for (auto *field : {withdrawalAddress_, withdrawalAmount_})
        connect(field, &QLineEdit::textChanged, this, &OrchardWidget::updateForm);
    connect(withdraw_, &QPushButton::clicked, this, [this] {
        const auto amount = OF::ParseDin(withdrawalAmount_->text());
        if (!amount || !withdrawalAvailable_ || migrationPending_ || !unlocked_ || !accountKnown()) return;
        migrationPending_ = true;
        updateForm();
        send("withdrawInfo", "wallet.orchard.withdrawalinfo", {{"account", qint64(account_)},
             {"address", withdrawalAddress_->text().trimmed()}, {"amount_una", qint64(*amount)}});
    });
    auto* row1 = new QHBoxLayout;
    ShareRow(row1, account, balanceCard);
    root->addLayout(row1);

    // --- Row 2: pay form | current payment ---
    auto* pay = new QGroupBox(tr("Shield, send or unshield"), this);
    pay->setObjectName("orchardPayForm");
    auto* g = new QGridLayout(pay);
    g->setHorizontalSpacing(12);
    g->setVerticalSpacing(8);
    g->setColumnStretch(1, 1);
    mode_ = new QComboBox(pay);
    mode_->setObjectName("orchardMode");
    mode_->addItem(tr("Shield: public DIN into Orchard"), "shield");
    mode_->addItem(tr("Send privately to an Orchard address"), "send");
    mode_->addItem(tr("Unshield: Orchard to a public address"), "unshield");
    mode_->setToolTip(tr("What this payment does"));
    recipient_ = new QLineEdit(pay);
    recipient_->setLayoutDirection(Qt::LeftToRight);
    recipient_->setObjectName("orchardRecipient");
    recipient_->setToolTip(tr("Who receives it"));
    amount_ = new QLineEdit(pay);
    amount_->setLayoutDirection(Qt::LeftToRight);
    amount_->setObjectName("orchardAmount");
    amount_->setPlaceholderText("e.g. 1.5");
    amount_->setToolTip(tr("Amount in DIN (up to 8 decimals)"));
    fee_ = new QLineEdit("0.0001", pay);
    fee_->setLayoutDirection(Qt::LeftToRight);
    fee_->setObjectName("orchardFee");
    fee_->setToolTip(tr("Network fee in DIN"));
    memo_ = new QLineEdit(pay);
    memo_->setObjectName("orchardMemo");
    memo_->setPlaceholderText(tr("Optional private note to the recipient"));
    memo_->setToolTip(tr("Only the recipient can read it (up to 512 bytes)"));
    g->addWidget(Plain(tr("Payment:"), pay), 0, 0);
    g->addWidget(mode_, 0, 1);
    auto* route = Plain("", pay);
    route->setObjectName("orchardRoute");
    route->setWordWrap(true);
    route->setStyleSheet("QLabel { background:#20252c; color:#efb573; padding:8px; border-radius:6px; }");
    const auto describeRoute = [this, route] {
        const auto kind = mode_->currentData().toString();
        const auto text = kind == "shield" ? tr("Public → Orchard   ·   The public funding amount is visible.")
                        : kind == "unshield" ? tr("Orchard → Public   ·   The destination and amount will be public.")
                        : tr("Orchard → Orchard   ·   Check the private address and note before review.");
        route->setText(text);
        mode_->setAccessibleDescription(text);
    };
    connect(mode_, &QComboBox::currentIndexChanged, route, describeRoute);
    describeRoute();
    g->addWidget(route, 7, 0, 1, 2);
    g->addWidget(Plain(tr("To:"), pay), 1, 0);
    g->addWidget(recipient_, 1, 1);
    g->addWidget(Plain(tr("Amount (DIN):"), pay), 2, 0);
    g->addWidget(amount_, 2, 1);
    g->addWidget(Plain(tr("Fee (DIN):"), pay), 3, 0);
    g->addWidget(fee_, 3, 1);
    g->addWidget(Plain(tr("Note:"), pay), 4, 0);
    g->addWidget(memo_, 4, 1);
    formHint_ = Pill(Tone::Warn, "", "orchardFormHint", pay);
    g->addWidget(formHint_, 5, 0, 1, 2);
    review_ = ChromeButton(tr("Review"), tr("Check the payment before anything is sent"), "orchardReview", pay);
    g->addWidget(review_, 6, 0, 1, 2, Qt::AlignLeft);

    auto* current = new QGroupBox(tr("Current payment"), this);
    current->setObjectName("orchardCurrentPayment");
    auto* cl = new QVBoxLayout(current);
    paymentState_ = Pill(Tone::Neutral, tr("No payment in progress"), "orchardPaymentState", current);
    paymentDetail_ = Muted("", current);
    paymentDetail_->setObjectName("orchardPaymentDetail");
    paymentDetail_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    retry_ = ChromeButton(tr("Retry"), tr("Send the same request again. It can never create a second payment."),
                          "orchardRetry", current);
    retry_->setVisible(false);
    cl->addWidget(paymentState_);
    cl->addWidget(paymentDetail_);
    cl->addWidget(retry_, 0, Qt::AlignLeft);
    cl->addWidget(Muted(tr("A finished proof is not a payment: it counts only once it is submitted and then "
                        "confirmed in a block."), current));
    auto* row2 = new QHBoxLayout;
    ShareRow(row2, pay, current);
    root->addLayout(row2);

    // --- Receive ---
    auto* receive = new QGroupBox(tr("Receive privately"), this);
    receive->setObjectName("orchardReceive");
    auto* rl = new QHBoxLayout(receive);
    newAddress_ = ChromeButton(tr("New Orchard address"), tr("Create a fresh private receiving address"), "orchardNewAddress",
                               receive);
    receiveAddress_ = new QLineEdit(receive);
    receiveAddress_->setLayoutDirection(Qt::LeftToRight);
    receiveAddress_->setObjectName("orchardReceiveAddress");
    receiveAddress_->setReadOnly(true);
    receiveAddress_->setToolTip(tr("Share this address to be paid privately"));
    receiveAddress_->setVisible(false);
    copyAddress_ = ChromeButton(tr("Copy"), tr("Copy the address to the clipboard"), "orchardCopyAddress", receive);
    copyAddress_->setVisible(false);
    receiveAddress_->setMinimumWidth(420);
    rl->addWidget(newAddress_);
    rl->addWidget(receiveAddress_, 1);
    rl->addWidget(copyAddress_);
    rl->addStretch();
    root->addWidget(receive);

    // --- Viewing key (for an auditor or accountant) ---
    auto* viewing = new QGroupBox(tr("Let someone see this account's payments"), this);
    viewing->setObjectName("orchardViewing");
    auto* vl = new QHBoxLayout(viewing);
    viewingKeyButton_ = ChromeButton(tr("Show viewing key…"),
        tr("A key that lets someone see every payment of this account. It cannot spend."), "orchardViewingKeyButton", viewing);
    viewingKey_ = new QLineEdit(viewing);
    viewingKey_->setLayoutDirection(Qt::LeftToRight);
    viewingKey_->setObjectName("orchardViewingKey");
    viewingKey_->setReadOnly(true);
    viewingKey_->setMinimumWidth(420);
    viewingKey_->setVisible(false);
    copyViewingKey_ = ChromeButton(tr("Copy"), tr("Copy the viewing key to the clipboard"), "orchardCopyViewingKey", viewing);
    copyViewingKey_->setVisible(false);
    hideViewingKey_ = ChromeButton(tr("Hide"), tr("Remove the viewing key from the screen"), "orchardHideViewingKey", viewing);
    hideViewingKey_->setVisible(false);
    vl->addWidget(viewingKeyButton_);
    vl->addWidget(viewingKey_, 1);
    vl->addWidget(copyViewingKey_);
    vl->addWidget(hideViewingKey_);
    vl->addStretch();
    root->addWidget(viewing);

    status_ = new QLabel(this);
    status_->setObjectName("orchardStatus");
    status_->setWordWrap(true);
    status_->setVisible(false);
    root->addWidget(status_);

    // --- Your operations (payments you started; not incoming history) ---
    auto* ops = new QGroupBox(tr("Your operations"), this);
    ops->setObjectName("orchardOperations");
    auto* ol = new QVBoxLayout(ops);
    ol->addWidget(Muted(tr("Payments this wallet started. Incoming payments are not listed here."), ops));
    operationsEmpty_ = new QLabel(tr("No Orchard operations yet."), ops);
    operationsEmpty_->setObjectName("orchardOperationsEmpty");
    operationsEmpty_->setAlignment(Qt::AlignCenter);
    operationsEmpty_->setStyleSheet(
        "QLabel { color: #8b949e; padding: 24px; border: 1px dashed #3d434d; border-radius: 8px; background: transparent; }");
    operations_ = new QTableWidget(0, 3, ops);
    operations_->setObjectName("orchardOperationsTable");
    operations_->setHorizontalHeaderLabels({tr("Operation"), tr("State"), tr("Transaction")});
    operations_->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
    operations_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    operations_->setAlternatingRowColors(true);
    operations_->verticalHeader()->setVisible(false);
    operations_->setVisible(false);
    ol->addWidget(operationsEmpty_);
    ol->addWidget(operations_);
    operations_->setSelectionBehavior(QAbstractItemView::SelectRows);
    operations_->setSelectionMode(QAbstractItemView::SingleSelection);
    resume_=new QPushButton(tr("Resume selected"),ops);
    resume_->setObjectName("orchardResume");
    resume_->setStyleSheet(chromeButtonStyle());
    resume_->setToolTip(tr("Complete this node's saved request using its original recipients and fee. This may submit the payment."));
    ol->addWidget(resume_);
    connect(resume_,&QPushButton::clicked,this,&OrchardWidget::onResumeSelected);
    cancel_=new QPushButton(tr("Cancel selected request"),ops);
    cancel_->setObjectName("orchardCancel");
    cancel_->setStyleSheet(chromeButtonStyle());
    ol->addWidget(cancel_);
    connect(cancel_,&QPushButton::clicked,this,&OrchardWidget::onCancelSelected);
    connect(operations_,&QTableWidget::itemSelectionChanged,this,&OrchardWidget::updateForm);
    operationDetail_=new QLabel(tr("Select an operation above to see its details."),ops);
    operationDetail_->setObjectName("orchardOperationDetail");
    operationDetail_->setWordWrap(true);
    operationDetail_->setTextInteractionFlags(Qt::TextSelectableByMouse|Qt::TextSelectableByKeyboard);
    operationDetail_->setStyleSheet("QLabel { background: #181b20; color: #d6dde6; padding: 10px; border-radius: 6px; font-family: monospace; }");
    operationDetail_->setVisible(false);
    ol->addWidget(operationDetail_);
    connect(operations_,&QTableWidget::itemSelectionChanged,this,&OrchardWidget::showOperationDetail);
    root->addWidget(ops);

    auto* received=new QGroupBox(tr("Received notes"),this);
    auto* hl=new QVBoxLayout(received);
    hl->addWidget(Muted(tr("Confirmed receipts, including notes already spent. Change is listed separately from incoming payments."),received));
    historyStatus_=new QLabel(tr("History unknown"),received);historyStatus_->setObjectName("orchardHistoryStatus");historyStatus_->setWordWrap(true);hl->addWidget(historyStatus_);
    history_=new QTableWidget(0,4,received);history_->setObjectName("orchardHistoryTable");
    history_->setHorizontalHeaderLabels({tr("Type"),tr("DIN received"),tr("Block"),tr("Transaction")});
    history_->setStyleSheet("QTableWidget { background: #181b20; alternate-background-color: #242932; color: #d6dde6; selection-background-color: #3e4550; selection-color: #f2f5f8; }");
    history_->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);history_->verticalHeader()->setVisible(false);
    history_->setEditTriggers(QAbstractItemView::NoEditTriggers);history_->setAlternatingRowColors(true);history_->setMaximumHeight(210);history_->setVisible(false);hl->addWidget(history_);
    auto* hp=new QHBoxLayout();
    historyRefresh_=ChromeButton(tr("Refresh"),tr("Read the latest authenticated receipt history."),"orchardHistoryRefresh",received);
    historyPrevious_=ChromeButton(tr("Previous"),tr("Read the previous page from this account revision."),"orchardHistoryPrevious",received);
    historyNext_=ChromeButton(tr("Next"),tr("Read the next page from this account revision."),"orchardHistoryNext",received);
    hp->addWidget(historyRefresh_);hp->addStretch();hp->addWidget(historyPrevious_);hp->addWidget(historyNext_);hl->addLayout(hp);root->addWidget(received);
    connect(historyRefresh_,&QPushButton::clicked,this,[this]{requestHistory(0);});
    connect(historyPrevious_,&QPushButton::clicked,this,[this]{if(historySnapshot_ && historySnapshot_->offset)requestHistory(historySnapshot_->offset>=100?historySnapshot_->offset-100:0,historySnapshot_->revision);});
    connect(historyNext_,&QPushButton::clicked,this,[this]{if(historySnapshot_ && historySnapshot_->nextOffset)requestHistory(*historySnapshot_->nextOffset,historySnapshot_->revision);});
    root->addStretch(1);

    connect(createAccount_, &QPushButton::clicked, this, &OrchardWidget::onCreateAccount);
    connect(newAddress_, &QPushButton::clicked, this, &OrchardWidget::onNewAddress);
    connect(viewingKeyButton_, &QPushButton::clicked, this, &OrchardWidget::onExportViewingKey);
    connect(copyViewingKey_, &QPushButton::clicked, this,
            [this] { QApplication::clipboard()->setText(viewingKey_->text()); showStatus(tr("Viewing key copied"), false); });
    connect(hideViewingKey_, &QPushButton::clicked, this, [this] { hideViewingKey(); updateForm(); });
    connect(review_, &QPushButton::clicked, this, &OrchardWidget::onReview);
    connect(retry_, &QPushButton::clicked, this, &OrchardWidget::onRetry);
    connect(copyAddress_, &QPushButton::clicked, this,
            [this] { QApplication::clipboard()->setText(receiveAddress_->text()); showStatus(tr("Address copied"), false); });
    for (auto* e : {recipient_, amount_, fee_, memo_}) connect(e, &QLineEdit::textChanged, this, &OrchardWidget::updateForm);
    connect(fee_, &QLineEdit::textEdited, this, [this] { feeChosenByUser_ = true; });
    estimateTimer_ = new QTimer(this);
    estimateTimer_->setSingleShot(true);
    estimateTimer_->setInterval(400);
    connect(estimateTimer_, &QTimer::timeout, this, &OrchardWidget::onEstimateDue);
    connect(mode_, &QComboBox::currentIndexChanged, this, &OrchardWidget::updateForm);
}

void OrchardWidget::setWalletScope(const QString& walletName) {
    // A request already accepted under the previous binding may still finish
    // for that wallet. New requests must obtain the new selection's binding.
    const bool unfinished = payment_ && !OF::IsFinal(payment_->state()) && payment_->state() != OF::State::Draft;
    const QString previous = wallet_;
    ++generation_;  // replies for the previous wallet no longer match
    hideViewingKey();
    wallet_ = walletName;
    walletBinding_.clear();
    clearHistory("History unknown");
    accountsSnapshot_.reset();accountSelected_=false;accountsInFlight_=false;creatingAccount_=false;
    accountDiscoveryElapsed_.invalidate();
    {QSignalBlocker blocked(accountSelector_);accountSelector_->clear();}
    activationObserved_ = false;
    withdrawalAvailable_=migrationAvailable_=migrationPending_=false;
    withdrawalAddress_->clear();
    withdrawalAmount_->clear();
    dineroAddress_->clear();
    chain_.clear();
    revision_ = 0;
    balanceRevision_ = 0;
    payment_.reset();
    operationsSnapshot_.reset();
    callInFlight_ = false;
    operationsInFlight_=balanceInFlight_=activationInFlight_=false;
    poll_->stop();
    accountStatus_->setText(wallet_.isEmpty() ? tr("No wallet loaded") : tr("Checking…"));
    forgetBalance();
    receiveAddress_->clear();
    receiveAddress_->setVisible(false);
    copyAddress_->setVisible(false);
    operations_->setRowCount(0);
    operations_->setVisible(false);
    operationsEmpty_->setVisible(true);
    showPayment();
    updateForm();
    showStatus(unfinished ? "A payment started in wallet \"" + previous +
                                "\" may still complete there. Open that wallet again to check it."
                          : QString(),
               true);
    if (!wallet_.isEmpty()) {
        send("binding", OC::kWalletBinding, {{"wallet_name", wallet_}});
        activationInFlight_=true;send("activation", OC::kActivationStatus, {});
        send("chain", "getblockchaininfo", {});
        poll_->start();
    }
}

void OrchardWidget::onConnectionContextChanged() {
    // Preserve the old request in memory, but revoke its ability to send on
    // this connection. A new binding requires an explicit wallet selection.
    auto previousPayment=std::move(payment_);
    const auto selectedWallet=wallet_;
    setWalletScope(QString()); // increments reply generation; stops polling; clears balances/addresses
    wallet_=selectedWallet;payment_=std::move(previousPayment);unlocked_=false;
    showPayment();retry_->setVisible(false);
    if(payment_) {
        paymentState_->setText(tr("Connection changed — check the original node"));
        paymentDetail_->setText(tr("An earlier request may still complete on the previous node."));
    }
    accountStatus_->setText(tr("Connection changed — reopen the wallet"));
    updateForm();
    showStatus("RPC connection changed. Reopen the wallet and check earlier payments before paying again.",true);
}

void OrchardWidget::setWalletUnlocked(bool unlocked) {
    const bool newlyUnlocked=unlocked&&!unlocked_;
    unlocked_ = unlocked;
    if(!unlocked){hideViewingKey();dineroAddress_->clear();}   // a locked wallet shows no key
    if(newlyUnlocked)refreshAccounts();
    updateForm();
}

void OrchardWidget::setChain(const QString& chain) {
    if(chain_!=chain)activationObserved_=false;
    chain_ = chain;
    recipient_->setPlaceholderText(OF::OrchardHrp(chain_) + "1… or " + OF::TransparentHrp(chain_) + "1…");
    updateForm();
}

std::optional<OF::State> OrchardWidget::paymentState() const {
    if (!payment_) return std::nullopt;
    return payment_->state();
}

void OrchardWidget::send(const QString& shortName, const QString& method, const QJsonObject& params) {
    if (wallet_.isEmpty()) return;
    QJsonObject bound=params;
    if (method.startsWith("wallet.orchard.") && method!=OC::kWalletBinding) {
        if (!OC::ValidBinding(walletBinding_)) return;
        bound["wallet_binding"]=walletBinding_;
    }
    const auto requestId=shortName=="history" ? historyRequestTag_ : shortName=="cancel" ? cancelOperationId_ :
        shortName=="estimate" ? estimateToken_ :
        (shortName=="queue" || shortName=="finish") && payment_ ? payment_->requestId() : QString();
    const QString tag = OF::ReplyTag::Make(shortName, wallet_, generation_,requestId);
    const auto sendingGeneration=generation_;const auto sendingWallet=wallet_;const auto sendingBinding=walletBinding_;
    Q_EMIT requestSent(method, bound, tag);
    // A direct diagnostic observer can process a selection/context change.
    // Do not dispatch a captured request after that change.
    if(sendingGeneration!=generation_ || sendingWallet!=wallet_ || sendingBinding!=walletBinding_)return;
    if (rpc_) rpc_->callNamedAs(method, bound, tag);
}

bool OrchardWidget::accountKnown() const {
    if(!accountSelected_ || !accountsSnapshot_)return false;
    for(const auto& a:accountsSnapshot_->accounts)if(a.account==account_)return true;
    return false;
}
bool OrchardWidget::canChooseAccount() const {
    return !callInFlight_ && !creatingAccount_ && (!payment_ || OF::IsFinal(payment_->state()));
}
void OrchardWidget::clearAccountView() {
    withdrawalAddress_->clear();
    withdrawalAmount_->clear();
    dineroAddress_->clear();
    clearHistory("History unknown");
    revision_=balanceRevision_=0;operationsSnapshot_.reset();
    operationsInFlight_=balanceInFlight_=false;forgetBalance();
    receiveAddress_->clear();receiveAddress_->setVisible(false);copyAddress_->setVisible(false);
    operations_->setRowCount(0);operations_->setVisible(false);operationsEmpty_->setVisible(true);
    detailTxid_.clear();txDetails_.clear();txProblems_.clear();cancelOperationId_.clear();
    estimateKey_.clear();estimateToken_.clear();estimatedFeeUna_.reset();estimateInsufficient_=false;feeChosenByUser_=false;
    if(operationDetail_){operationDetail_->setVisible(false);operationDetail_->setText({});}
}
void OrchardWidget::refreshAccounts() {
    if(accountsInFlight_ || creatingAccount_ || wallet_.isEmpty() || !OC::ValidBinding(walletBinding_))return;
    accountsInFlight_=true;accountDiscoveryElapsed_.start();send("accounts",OC::kListAccounts,{});
}
void OrchardWidget::onAccountChanged(int index) {
    if(!accountsSnapshot_ || index<0 || index>=accountsSnapshot_->accounts.size())return;
    const auto& next=accountsSnapshot_->accounts[index];
    if(accountSelected_ && account_==next.account)return;
    if(!canChooseAccount()) {
        QSignalBlocker blocked(accountSelector_);int previous=-1;
        for(int i=0;i<accountsSnapshot_->accounts.size();++i)if(accountsSnapshot_->accounts[i].account==account_)previous=i;
        accountSelector_->setCurrentIndex(previous);return;
    }
    if(operationsErrorVisible_)showStatus({},false);
    ++generation_; // Late balances, errors and effects belong to the old account selection.
    hideViewingKey();
    account_=next.account;migrationPending_=false;accountSelected_=true;accountsInFlight_=false;activationInFlight_=false;
    payment_.reset();clearAccountView();revision_=next.revision;
    if(OF::LooksLikeOrchardAddress(next.firstReceiveAddress,chain_)) {
        receiveAddress_->setText(next.firstReceiveAddress);
        receiveAddress_->setVisible(true);copyAddress_->setVisible(true);
    }
    accountStatus_->setText(tr("Account %1 — checking saved payments").arg(account_));
    showPayment();refreshOperations();refreshBalance();refreshHistory();
    activationInFlight_=true;send("activation",OC::kActivationStatus,{});updateForm();
    markRead();
}
void OrchardWidget::refreshOperations() {
    if(operationsInFlight_ || !accountKnown() || !OC::ValidBinding(walletBinding_))return;
    operationsInFlight_=true;send("ops", OC::kListOperations, OC::AccountParams(account_));
}
void OrchardWidget::refreshBalance() {
    if(balanceInFlight_ || !accountKnown() || !OC::ValidBinding(walletBinding_))return;
    balanceInFlight_=true;send("balance", OC::kBalance, OC::AccountParams(account_));
}


void OrchardWidget::clearHistory(const QString& message) {
    historySnapshot_.reset();historyInFlight_=false;historyRequestTag_.clear();
    history_->setRowCount(0);history_->setVisible(false);historyStatus_->setText(message);
    historyPrevious_->setEnabled(false);historyNext_->setEnabled(false);
}
void OrchardWidget::requestHistory(quint64 offset,quint64 revision) {
    if(historyInFlight_ || !accountKnown() || !OC::ValidBinding(walletBinding_))return;
    if(offset && !revision)return;
    historyRequestedOffset_=offset;historyRequestedRevision_=revision;historyInFlight_=true;
    // Correlation exists only in the local transport tag, never a payment ID on the wire.
    historyRequestTag_=OC::NewRequestId();historyStatus_->setText(tr("Loading receipt history…"));
    history_->setVisible(false);historyPrevious_->setEnabled(false);historyNext_->setEnabled(false);historyRefresh_->setEnabled(false);
    send("history",OC::kListReceived,OC::ReceivedParams(account_,offset,revision));
}
void OrchardWidget::refreshHistory() {
    if(historyInFlight_ || !accountKnown())return;
    if(!historySnapshot_ || historySnapshot_->revision<revision_ || historySnapshot_->revision<balanceRevision_ ||
       (accountsSnapshot_ && historySnapshot_->sourceSequence<accountsSnapshot_->sourceSequence))requestHistory(0);
}
void OrchardWidget::showHistory() {
    if(!historySnapshot_)return;const auto& r=*historySnapshot_;
    history_->setRowCount(r.notes.size());
    for(int i=0;i<r.notes.size();++i) {
        const auto& n=r.notes[i];
        const QStringList cells{n.scope=="internal"?"Change":"Incoming",OF::FormatDin(n.amount),QString::number(n.height),n.txid.left(16)+QString::fromUtf8("…")};
        for(int col=0;col<cells.size();++col) {
            auto* item=new QTableWidgetItem(cells[col]);
            item->setToolTip("Transaction: "+n.txid+"\nRecipient (hex): "+n.recipientHex+"\nMemo (hex): "+n.memoHex);
            history_->setItem(i,col,item);
        }
    }
    history_->setVisible(!r.notes.isEmpty());
    const auto label=r.total?QString("Receipts %1–%2 of %3").arg(r.offset+1).arg(r.offset+quint64(r.notes.size())).arg(r.total):QString("No receipts at this checkpoint");
    historyStatus_->setText(label+QString(" — wallet block %1").arg(r.height)+(r.caughtUp?QString():QString(" — synchronizing")));
    historyPrevious_->setEnabled(r.offset>0);historyNext_->setEnabled(r.nextOffset.has_value());
}

void OrchardWidget::onCreateAccount() {
    if(!unlocked_ || !activationObserved_ || !OC::ValidBinding(walletBinding_) || creatingAccount_ ||
       !accountsSnapshot_ || !accountsSnapshot_->accounts.isEmpty() || !canChooseAccount())return;
    creatingAccount_=true;send("create",OC::kCreateAccount,OC::AccountParams(0));updateForm();
}
void OrchardWidget::hideViewingKey() {
    viewingKeyInFlight_ = false;
    viewingKey_->clear();
    viewingKey_->setVisible(false);
    copyViewingKey_->setVisible(false);
    hideViewingKey_->setVisible(false);
}
void OrchardWidget::onExportViewingKey() {
    if(!accountKnown() || !unlocked_ || !OC::ValidBinding(walletBinding_) || viewingKeyInFlight_)return;
    const auto generation=generation_;const auto binding=walletBinding_;
    QMessageBox box(this);box.setWindowTitle(tr("Show viewing key"));box.setIcon(QMessageBox::Warning);
    box.setText(tr("Show the viewing key of this private account?"));
    box.setInformativeText(tr("Anyone who has this key can see every payment this account has received and made, "
                           "and every one it receives or makes from now on. It cannot be taken back once shared. "
                           "The key cannot spend your money. Give it only to someone who should see all of that, "
                           "such as an accountant."));
    auto* go=box.addButton(tr("Show the key"),QMessageBox::AcceptRole);
    auto* keep=box.addButton(tr("Keep it private"),QMessageBox::RejectRole);box.setDefaultButton(keep);box.exec();
    if(box.clickedButton()!=go)return;
    // The dialog processes events: act only on the same wallet and account.
    if(generation!=generation_ || binding!=walletBinding_ || !accountKnown() || !unlocked_) {
        showStatus(tr("Wallet or account changed; ask for the viewing key again."),true);return;
    }
    viewingKeyInFlight_=true;
    send("viewkey", OC::kExportViewingKey, OC::ViewingKeyParams(account_));
    updateForm();
}
void OrchardWidget::onNewAddress() {
    if(!accountKnown() || !unlocked_ || !activationObserved_ || !OC::ValidBinding(walletBinding_))return;
    send("address", OC::kNewAddress, OC::AccountParams(account_));
}

bool OrchardWidget::discoveryReady() const {
    return accountKnown() && operationsSnapshot_ && operationsSnapshot_->account==account_ &&
        operationsSnapshot_->accountRevision>=revision_ && revision_!=0;
}
bool OrchardWidget::hasOtherPendingOperation() const {
    if(!discoveryReady())return true;
    for(const auto& op:operationsSnapshot_->operations)
        if(op.outcome!="confirmed" && (!payment_ || op.operationId!=payment_->requestId()))return true;
    return false;
}
const OC::Operation* OrchardWidget::selectedResumableOperation() const {
    if(!discoveryReady() || operationsSnapshot_->syncing() || !unlocked_ || !activationObserved_ ||
       !OC::ValidBinding(walletBinding_) || callInFlight_ ||
       (payment_ && !OF::IsFinal(payment_->state())))return nullptr;
    const auto row=operations_->currentRow();
    if(row<0 || row>=operationsSnapshot_->operations.size())return nullptr;
    const auto& op=operationsSnapshot_->operations[row];
    if(!op.outcome.isEmpty() || (op.completionMethod!=OC::kFinishShield && op.completionMethod!=OC::kFinishSpend))return nullptr;
    return &op;
}
// A reserved request can be cancelled whether or not the account is caught
// up: nothing was sent for it. Never while another call or a live payment of
// this page is in progress.
const OC::Operation* OrchardWidget::selectedCancellableOperation() const {
    if(!operationsSnapshot_ || !accountKnown() || !unlocked_ || !OC::ValidBinding(walletBinding_) || callInFlight_ ||
       !cancelOperationId_.isEmpty() || (payment_ && !OF::IsFinal(payment_->state()) &&
           payment_->state()!=OF::State::NeedsRetry))return nullptr;
    const auto row=operations_->currentRow();
    if(row<0 || row>=operationsSnapshot_->operations.size())return nullptr;
    const auto& op=operationsSnapshot_->operations[row];
    return (OC::Cancellable(op) || OC::CancellableSigned(op)) ? &op : nullptr;
}
void OrchardWidget::onCancelSelected() {
    const auto* selected=selectedCancellableOperation();if(!selected)return;
    const auto reviewed=*selected;const auto generation=generation_;const auto binding=walletBinding_;
    const bool signedPayment=OC::CancellableSigned(reviewed);
    QMessageBox box(this);box.setWindowTitle(signedPayment ? "Cancel signed payment" : "Cancel saved request");
    box.setIcon(signedPayment ? QMessageBox::Warning : QMessageBox::Question);
    box.setText((signedPayment ? "Cancel signed payment " : "Cancel request ")+reviewed.operationId.left(16)+QString::fromUtf8("…?"));
    box.setInformativeText(signedPayment
        ? "This payment was signed, but this computer never sent it. Cancelling removes it from this wallet and "
          "releases its money. If a copy of this wallet on another device sent it, it can still go through after you "
          "cancel it here."
        : "Nothing was sent for this request. Cancelling removes it from this wallet and releases "
          "what it had set aside. To make the payment after all, start it again as a new one.");
    auto* go=box.addButton("Cancel this request",QMessageBox::AcceptRole);
    auto* keep=box.addButton("Keep it",QMessageBox::RejectRole);box.setDefaultButton(keep);box.exec();
    if(box.clickedButton()!=go)return;
    // The dialog processes events: act only on the same wallet and the same row.
    selected=selectedCancellableOperation();
    if(generation!=generation_ || binding!=walletBinding_ || !selected || selected->operationId!=reviewed.operationId ||
       OC::CancellableSigned(*selected)!=signedPayment) {
        showStatus("Wallet or saved request changed; select it again.",true);return;
    }
    cancelOperationId_=reviewed.operationId;cancelWasSigned_=signedPayment;
    if(signedPayment)send("cancel", OC::kCancelSigned, OC::CancelSignedParams(account_, cancelOperationId_));
    else send("cancel", OC::kCancelReserved, OC::CancelParams(account_, cancelOperationId_));
    updateForm();
}
void OrchardWidget::onResumeSelected() {
    const auto* selected=selectedResumableOperation();if(!selected)return;
    const auto reviewed=*selected;const auto generation=generation_;const auto binding=walletBinding_;
    const auto revision=operationsSnapshot_->accountRevision;
    QMessageBox box(this);box.setWindowTitle(tr("Resume saved payment"));box.setIcon(QMessageBox::Question);
    box.setText("Resume request "+reviewed.operationId+"?");
    box.setInformativeText("The node will use this request's original stored recipients and fee. This may submit the payment. No new payment will be created.");
    auto* go=box.addButton("Resume saved payment",QMessageBox::AcceptRole);box.addButton(QMessageBox::Cancel);box.setDefaultButton(QMessageBox::Cancel);box.exec();
    if(box.clickedButton()!=go)return;
    selected=selectedResumableOperation();
    if(generation!=generation_ || binding!=walletBinding_ || !selected ||
       operationsSnapshot_->accountRevision!=revision || selected->operationId!=reviewed.operationId ||
       selected->completionMethod!=reviewed.completionMethod || selected->txid!=reviewed.txid ||
       selected->durableState!=reviewed.durableState) {
        showStatus("Wallet or saved operation changed; review it again.",true);return;
    }
    auto resumed=OF::OrchardPayment::Resume(account_,*selected,revision);if(!resumed)return;
    payment_=std::make_unique<OF::OrchardPayment>(std::move(*resumed));callInFlight_=true;
    showPayment();updateForm();send("finish",payment_->finishMethod(),payment_->finishParams());
}

// The payment being typed, as far as the fee depends on it: empty when there
// is nothing the node could price (a shield, an unfinished form, no account).
QString OrchardWidget::estimateIntentKey() const {
    const QString mode = mode_->currentData().toString();
    const QString to = recipient_->text().trimmed();
    const auto amount = OF::ParseDin(amount_->text());
    if (mode == "shield" || !amount || wallet_.isEmpty() || !OC::ValidBinding(walletBinding_) || !unlocked_ ||
        !activationObserved_ || !accountKnown() || revision_ == 0) return {};
    if (mode == "unshield" ? !OF::LooksLikeTransparentAddress(to, chain_) : !OF::LooksLikeOrchardAddress(to, chain_)) return {};
    // The note is not part of the key on purpose: every Orchard output carries
    // a memo of the same fixed size (512 bytes), so it cannot change the fee.
    return QString("%1|%2|%3|%4|%5").arg(generation_).arg(account_).arg(mode, to).arg(*amount);
}
void OrchardWidget::onEstimateDue() {
    const QString key = estimateIntentKey();
    if (key.isEmpty() || key != estimateKey_) return;
    OC::Request r;
    r.kind = OC::Request::Kind::Spend;
    r.account = account_;
    const OC::Recipient to{recipient_->text().trimmed(), *OF::ParseDin(amount_->text()), {}};
    if (mode_->currentData().toString() == "unshield") r.outputs = {to};
    else r.payments = {to};
    // A reply tag's request part must be 64 hex characters.
    estimateToken_ = QString("%1").arg(++estimateSerial_, 64, 16, QLatin1Char('0'));
    send("estimate", OC::kEstimateFee, OC::EstimateParams(r));
}
void OrchardWidget::updateForm() {
    withdrawalForm_->setVisible(withdrawalAvailable_ && chain_ == "regtest");
    const bool canWithdraw = withdrawalAvailable_ && !migrationPending_ && unlocked_ && accountKnown() && OC::ValidBinding(walletBinding_);
    withdraw_->setEnabled(canWithdraw && !withdrawalAddress_->text().trimmed().isEmpty() && OF::ParseDin(withdrawalAmount_->text()).value_or(0) > 0);
    withdrawalAddress_->setEnabled(!migrationPending_);
    withdrawalAmount_->setEnabled(!migrationPending_);
    migrate_->setVisible(migrationAvailable_ && chain_=="regtest");
    migrate_->setEnabled(migrationAvailable_ && !migrationPending_ && unlocked_ && accountKnown() && OC::ValidBinding(walletBinding_));
    const QString mode = mode_->currentData().toString();
    const QString to = recipient_->text().trimmed();
    // A different payment: what the node said about the previous one no
    // longer applies. Ask again once the fields have settled.
    if (const QString key = estimateIntentKey(); key != estimateKey_) {
        estimateKey_ = key;estimatedFeeUna_.reset();estimateInsufficient_ = false;estimateToken_.clear();
        if (estimateTimer_) { if (key.isEmpty()) estimateTimer_->stop(); else estimateTimer_->start(); }
    }
    QString blocker;
    if (wallet_.isEmpty()) blocker = tr("load a wallet");
    else if (walletBinding_.isEmpty()) blocker = tr("verify the selected wallet");
    else if (!activationObserved_) blocker = tr("wait for Orchard availability on this node");
    else if (!unlocked_) blocker = tr("unlock the wallet");
    else if (!accountKnown()) blocker = tr("discover and select an Orchard account");
    else if (revision_ == 0) blocker = tr("wait for the account state");
    else if (payment_ && !OF::IsFinal(payment_->state())) blocker = tr("wait for the current payment to finish");
    else if (!discoveryReady()) blocker = tr("wait for saved-payment discovery");
    else if (hasOtherPendingOperation()) blocker = tr("check the saved payments before starting another");
    else if (to.isEmpty()) blocker = tr("enter who receives it");
    else if (mode != "unshield" && !OF::LooksLikeOrchardAddress(to, chain_))
        blocker = tr("enter an Orchard address (%1…)").arg(OF::OrchardHrp(chain_) + "1");
    else if (mode == "unshield" && !OF::LooksLikeTransparentAddress(to, chain_))
        blocker = tr("enter a public address (%1…)").arg(OF::TransparentHrp(chain_) + "1");
    else if (!OF::ParseDin(amount_->text())) blocker = tr("enter an amount in DIN (up to 8 decimals)");
    else if (!ParseFee(fee_->text())) blocker = tr("enter the fee in DIN");
    else if (estimateInsufficient_) blocker = tr("lower the amount: this account cannot cover it plus the network fee");
    else if (estimatedFeeUna_ && *ParseFee(fee_->text()) < *estimatedFeeUna_)
        blocker = tr("raise the fee to at least %1 DIN (the network minimum for this payment)").arg(OF::FormatDin(*estimatedFeeUna_));
    else if (memo_->text().toUtf8().size() > OC::kMaxMemoBytes) blocker = tr("shorten the note (512 bytes at most)");
    else if (mode == "unshield" && !memo_->text().isEmpty()) blocker = tr("remove the note (public payments cannot carry one)");
    memo_->setEnabled(mode != "unshield");
    const bool emptyCatalog=accountsSnapshot_ && accountsSnapshot_->accounts.isEmpty();
    // Keep the setup action discoverable while the node is fetching the
    // authenticated history needed to read an empty catalog. It cannot be
    // clicked until discovery has actually succeeded.
    createAccount_->setVisible(!wallet_.isEmpty() && (!accountsSnapshot_ || emptyCatalog));
    createAccount_->setEnabled(emptyCatalog && !creatingAccount_ && canChooseAccount() && unlocked_ && activationObserved_ && OC::ValidBinding(walletBinding_));
    createAccount_->setToolTip(!accountsSnapshot_
        ? tr("Waiting for verified Orchard history before account setup.")
        : tr("Create the first private receiving account for this wallet."));
    accountSelector_->setEnabled(accountsSnapshot_ && canChooseAccount() && OC::ValidBinding(walletBinding_));
    newAddress_->setEnabled(accountKnown() && unlocked_ && activationObserved_ && OC::ValidBinding(walletBinding_) && revision_!=0);
    viewingKeyButton_->setEnabled(accountKnown() && unlocked_ && OC::ValidBinding(walletBinding_) && !viewingKeyInFlight_);
    review_->setEnabled(blocker.isEmpty());
    resume_->setEnabled(selectedResumableOperation()!=nullptr);
    cancel_->setEnabled(selectedCancellableOperation()!=nullptr);
    {
        const auto row=operations_->currentRow();
        const bool chosen=operationsSnapshot_ && row>=0 && row<operationsSnapshot_->operations.size();
        const auto* op=chosen?&operationsSnapshot_->operations[row]:nullptr;
        cancel_->setToolTip(!op ? "Select a saved request that was queued but never sent."
            : !op->outcome.isEmpty() ? "This request has already been seen on the chain."
            : OC::CancellableSigned(*op)
                ? (unlocked_ ? "Remove this signed payment. This computer never sent it; its money is released."
                             : "Unlock the wallet to cancel this payment.")
            : op->durableState=="signed" || !op->txid.isEmpty()
                ? "This request is already signed, so it cannot be cancelled here."
            : !unlocked_ ? "Unlock the wallet to cancel this request."
            : "Remove this queued request. Nothing was sent for it; what it set aside is released.");
    }
    historyRefresh_->setEnabled(!historyInFlight_ && accountKnown() && OC::ValidBinding(walletBinding_));
    formHint_->setText(blocker.isEmpty() ? tr("Ready. Review shows the payment before anything is sent.")
                                         : tr("To continue: %1").arg(blocker));
    formHint_->setStyleSheet(PayCollectPolicy::pillStyle(blocker.isEmpty() ? Tone::Good : Tone::Warn));
}

void OrchardWidget::onReview() {
    const QString mode = mode_->currentData().toString();
    const auto amount = OF::ParseDin(amount_->text());
    const auto fee = ParseFee(fee_->text());
    if (!amount || !fee || revision_ == 0 || !unlocked_ || !activationObserved_ ||
        !OC::ValidBinding(walletBinding_) || !discoveryReady() || hasOtherPendingOperation() || (payment_ && !OF::IsFinal(payment_->state()))) return;
    const auto reviewedGeneration=generation_;
    const auto reviewedBinding=walletBinding_;
    OC::Request r;
    r.kind = mode == "shield" ? OC::Request::Kind::Shield : OC::Request::Kind::Spend;
    r.account = account_;
    r.requestId = OC::NewRequestId();
    r.expectedRevision = revision_;
    r.feeUna = *fee;
    const OC::Recipient to{recipient_->text().trimmed(), *amount, memo_->text().toUtf8()};
    if (mode == "unshield") r.outputs = {to};
    else r.payments = {to};

    QMessageBox box(this);
    box.setWindowTitle(tr("Review payment"));
    box.setIcon(QMessageBox::Information);
    box.setText("<b>" + (mode == "shield" ? tr("Shield %1 DIN") : mode == "send" ? tr("Send %1 DIN privately")
                                                                                    : tr("Unshield %1 DIN"))
                            .arg(OF::FormatDin(*amount)) + "</b>");
    box.setInformativeText(
        QStringLiteral("<table style='border-spacing: 6px;'><tr><td><b>%1</b></td><td dir='ltr'>%2</td></tr>"
                       "<tr><td><b>%3</b></td><td dir='ltr'>%4 DIN</td></tr></table><br>%5")
            .arg(tr("To:").toHtmlEscaped(), to.address.toHtmlEscaped(), tr("Fee:").toHtmlEscaped(),
                 OF::FormatDin(*fee), tr("Building the private proof can take a while. The payment counts "
                                         "only once it is submitted and confirmed.").toHtmlEscaped()));
    QPushButton* go = box.addButton(tr("Send payment"), QMessageBox::AcceptRole);
    auto* cancel = box.addButton(QMessageBox::Cancel);
    cancel->setText(tr("Cancel"));
    box.setDefaultButton(cancel);
    box.exec();
    if (box.clickedButton() != go) return;
    // A modal dialog processes wallet-switch events. Approval is for the
    // captured selection only; never retarget its payment after the dialog.
    if (reviewedGeneration!=generation_ || reviewedBinding!=walletBinding_ ||
        !unlocked_ || !activationObserved_ || !discoveryReady() || hasOtherPendingOperation() ||
        (payment_ && !OF::IsFinal(payment_->state()))) {
        showStatus(tr("Wallet selection changed; review the payment again."),true);return;
    }
    startPayment(std::move(r));
}

void OrchardWidget::startPayment(OC::Request request) {
    payment_ = std::make_unique<OF::OrchardPayment>(std::move(request));
    callInFlight_ = false;
    advance();
}

// Exactly one call per payment at a time; each reply decides the next step.
void OrchardWidget::advance() {
    showPayment();
    updateForm();
    if (!payment_ || callInFlight_ || !accountKnown() || !unlocked_ || !activationObserved_ || !OC::ValidBinding(walletBinding_)) return;
    switch (payment_->state()) {
        case OF::State::Draft:
            if(!payment_->canQueue())return;
            callInFlight_ = true;
            send("queue", OC::QueueMethod(payment_->request()), OC::QueueParams(payment_->request()));
            break;
        case OF::State::Queued:
        case OF::State::Proving:
        case OF::State::Submitted:
            if (!poll_->isActive()) poll_->start();
            break;
        case OF::State::Signed:
            if(payment_->requiresExplicitRetry()) {
                if(!poll_->isActive())poll_->start();
                break;
            }
            callInFlight_ = true;
            send("finish", payment_->finishMethod(), payment_->finishParams());
            break;
        case OF::State::NeedsRetry:
        case OF::State::Rejected:
        case OF::State::Confirmed:
        case OF::State::Archived:
        case OF::State::FeeTooLow:
            // Keep observing checkpoint/reorg changes; do not auto-resubmit.
            if(OC::ValidBinding(walletBinding_) && !poll_->isActive())poll_->start();
            break;
    }
}

// A payment between "queued" and "confirmed" is driven from here (the proof
// is collected and the payment sent by the "finish" call), so it is followed
// whether or not anyone is looking at the page.
bool OrchardWidget::paymentNeedsFollowing() const {
    if(!payment_)return false;
    const auto s=payment_->state();
    return s==OF::State::Queued||s==OF::State::Proving||s==OF::State::Submitted||s==OF::State::Signed;
}

// The page is shown again: bring it up to date at once instead of waiting
// for the next tick.
void OrchardWidget::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    sinceRead_.invalidate();
    if(poll_&&poll_->isActive())onPoll();
}

void OrchardWidget::onPoll() {
    if(wallet_.isEmpty() || !OC::ValidBinding(walletBinding_))return;
    // Nothing is read for a page nobody is looking at, and a page that is
    // looked at reads when there is something new to read (see kHeartbeatMs).
    const bool following=paymentNeedsFollowing();
    if(!isVisible() && !following) {
        // The Wallet page shows this balance: read it for that page, and only
        // it, when a block has arrived.
        if(!balanceWanted_ || !readsDue())return;
        markRead();
        if(!accountsSnapshot_)refreshAccounts();
        refreshBalance();
        return;
    }
    // Account discovery keeps its own pace until the catalog is known.
    const int catalogInterval=accountsSnapshot_?kAccountDiscoveryReadyMs:kAccountDiscoveryRetryMs;
    if(!accountDiscoveryElapsed_.isValid() || accountDiscoveryElapsed_.elapsed()>=catalogInterval)
        refreshAccounts();
    if(readsDue()) {
        markRead();
        refreshOperations();refreshBalance();refreshHistory();
        if(!activationInFlight_){activationInFlight_=true;send("activation",OC::kActivationStatus,{});}
    } else if(!following)return;
    if (!payment_ || callInFlight_ || !accountKnown() || !unlocked_ || !activationObserved_ || payment_->requiresExplicitRetry()) return;
    const auto s = payment_->state();
    if (s == OF::State::Queued || s == OF::State::Proving) {
        callInFlight_ = true;
        send("finish", payment_->finishMethod(), payment_->finishParams());
    }
    // A submitted payment is confirmed by a block: the read on the next tip
    // (above) sees it. It is not asked about every tick.
}

void OrchardWidget::onRetry() {
    if (!payment_ || !payment_->canRetry() || callInFlight_ || !accountKnown() || !unlocked_ || !activationObserved_ || !OC::ValidBinding(walletBinding_)) return;
    payment_->adoptRevision(revision_);
    if(!payment_->authorizeRetry())return;
    callInFlight_ = true;
    // Same request id and parameters: the node returns the existing request.
    if (payment_->operationId().isEmpty() && payment_->canQueue())
        send("queue", OC::QueueMethod(payment_->request()), OC::QueueParams(payment_->request()));
    else
        send("finish", payment_->finishMethod(), payment_->finishParams());
}

void OrchardWidget::showPayment() {
    if (!payment_) {
        paymentState_->setText(tr("No payment in progress"));
        paymentState_->setStyleSheet(PayCollectPolicy::pillStyle(Tone::Neutral));
        paymentDetail_->clear();
        retry_->setVisible(false);
        return;
    }
    const auto s = payment_->state();
    paymentState_->setText(OF::Label(s));
    paymentState_->setStyleSheet(PayCollectPolicy::pillStyle(ToneOf(s)));
    QStringList lines;
    if (!payment_->detail().isEmpty()) lines << FriendlyError(payment_->detail());
    if (!payment_->txid().isEmpty()) lines << "Transaction: " + payment_->txid();
    paymentDetail_->setText(lines.join("\n"));
    retry_->setVisible(payment_->canRetry());
}

void OrchardWidget::onRpcResult(const QString& method, const QJsonValue& result) {
    const auto tag = OF::ReplyTag::Parse(method);
    if (!tag) return;
    if (tag->wallet != wallet_ || tag->generation != generation_) return;  // previous wallet: ignore
    if((tag->method=="queue" || tag->method=="finish") &&
        (!payment_ || tag->requestId!=payment_->requestId()))return;
    if(tag->method=="history" && (!historyInFlight_ || tag->requestId!=historyRequestTag_))return;
    if(tag->method=="txdetail" && tag->requestId!=detailTxid_)return;
    if(tag->method=="cancel" && (cancelOperationId_.isEmpty() || tag->requestId!=cancelOperationId_))return;
    if(tag->method=="estimate" && (estimateToken_.isEmpty() || tag->requestId!=estimateToken_))return;
    handle(tag->method, result);
}

void OrchardWidget::onRpcError(const QString& method, int code, const QString& message) {
    onRpcErrorDetailed(method, code, message, QJsonValue());
}

void OrchardWidget::onRpcErrorDetailed(const QString& method, int, const QString& message, const QJsonValue& data) {
    const auto tag = OF::ReplyTag::Parse(method);
    if (!tag || tag->wallet != wallet_ || tag->generation != generation_) return;
    if((tag->method=="queue" || tag->method=="finish") &&
        (!payment_ || tag->requestId!=payment_->requestId()))return;
    if(tag->method=="history" && (!historyInFlight_ || tag->requestId!=historyRequestTag_))return;
    if(tag->method=="txdetail" && tag->requestId!=detailTxid_)return;
    if(tag->method=="cancel" && (cancelOperationId_.isEmpty() || tag->requestId!=cancelOperationId_))return;
    if(tag->method=="estimate" && (estimateToken_.isEmpty() || tag->requestId!=estimateToken_))return;
    QJsonObject failure{{"error", message}};
    const auto detail = data.toObject().value("orchard").toObject();
    auto token = [](const QJsonValue& value, int limit) {
        if (!value.isString()) return false;
        const auto text=value.toString();
        if(text.isEmpty() || text.size()>limit)return false;
        for(const auto c:text)if(!((c>='a' && c<='z') || (c>='0' && c<='9') || c=='_'))return false;
        return true;
    };
    if(token(detail.value("error_code"),64)) {
        failure["error_code"]=detail.value("error_code");
        if(token(detail.value("proof_state"),32))failure["proof_state"]=detail.value("proof_state");
        if(detail.value("reservation_retained").isBool())failure["reservation_retained"]=detail.value("reservation_retained");
        // The fee a refused payment needs, and its size. Numbers only; the
        // payment decides whether the figure is usable.
        if(detail.value("error_code").toString()=="fee_below_minimum")
            for(const char* key:{"required_fee_una","virtual_size"})
                if(detail.value(key).isDouble())failure[key]=detail.value(key);
    }
    handle(tag->method, failure);
}

void OrchardWidget::handle(const QString& shortName, const QJsonValue& result) {
    if(shortName=="accounts")accountsInFlight_=false;
    if(shortName=="ops")operationsInFlight_=false;
    if(shortName=="balance")balanceInFlight_=false;
    if(shortName=="activation")activationInFlight_=false;
    const auto object=result.toObject();
    if (object.value("error_code").toString().startsWith("wallet_binding_")) {
        walletBinding_.clear();accountsSnapshot_.reset();migrationPending_=false;callInFlight_=false;poll_->stop();forgetBalance();
        clearHistory("History unavailable — wallet binding changed");
        showStatus("Wallet selection changed; reopen this wallet before retrying.",true);
        updateForm();return;
    }

    if (shortName == "withdrawInfo" || shortName == "withdraw") {
        migrationPending_ = false;
        updateForm();
        if (!unlocked_ || !accountKnown()) return;
        if (const auto error = OC::InBandError(result)) { showStatus(FriendlyError(*error), true); return; }
        if (shortName == "withdraw") {
            const auto txid = object.value("txid").toString();
            if (!OC::ValidBinding(txid) || !(object.value("admitted").toBool() || object.value("confirmed").toBool())) {
                showStatus(QStringLiteral("Withdrawal submission could not be verified."), true); return;
            }
            withdrawalAmount_->clear();
            showStatus(QStringLiteral("Withdrawal submitted. Transaction %1").arg(txid), false);
            refreshBalance();
            return;
        }
        const auto quote = object.value("quote").toString();
        if (!object.value("active").toBool() || quote.isEmpty()) {
            showStatus(QStringLiteral("No withdrawal quote is available for this amount and fee."), true); return;
        }
        const auto address = object.value("receiver").toString();
        const auto amount = OC::ReadUna(object.value("amount_una")), fee = OC::ReadUna(object.value("fee_una")),
                   change = OC::ReadUna(object.value("change_una"));
        if (!amount || !fee || !change || !OC::ValidBinding(quote) || address != withdrawalAddress_->text().trimmed() ||
            amount != OF::ParseDin(withdrawalAmount_->text())) { showStatus(QStringLiteral("Withdrawal details changed. Review again."), true); return; }
        const auto generation = generation_;
        const auto account = account_;
        const auto binding = walletBinding_;
        QMessageBox review(QMessageBox::Question, QStringLiteral("Confirm transparent withdrawal"),
            QStringLiteral("The public transaction pays %1 DIN to %2. The public fee is %3 DIN. %4 DIN returns as shielded change to account %5.")
                .arg(OF::FormatDin(*amount), address, OF::FormatDin(*fee), OF::FormatDin(*change)).arg(account),
            QMessageBox::Yes | QMessageBox::Cancel, this);
        review.setTextFormat(Qt::PlainText);
        review.setDefaultButton(QMessageBox::Cancel);
        if (review.exec() == QMessageBox::Yes && generation == generation_ && binding == walletBinding_ &&
            account == account_ && unlocked_ && withdrawalAvailable_ && address == withdrawalAddress_->text().trimmed() &&
            amount == OF::ParseDin(withdrawalAmount_->text())) {
            migrationPending_ = true;
            updateForm();
            send("withdraw", "wallet.orchard.withdraw", {{"account", qint64(account)}, {"address", address},
                 {"amount_una", qint64(*amount)}, {"quote", quote}});
        }
        return;
    }
    if(shortName=="migrationInfo" || shortName=="migrate") {
        migrationPending_=false;updateForm();
        if(!unlocked_ || !accountKnown())return;
        if(const auto error=OC::InBandError(result)){showStatus(FriendlyError(*error),true);return;}
        if(shortName=="migrate"){
            const auto txid=object.value("txid").toString();
            if(!OC::ValidBinding(txid) || !(object.value("admitted").toBool() || object.value("confirmed").toBool())){
                showStatus(QStringLiteral("Migration submission could not be verified."),true);return;
            }
            showStatus(QStringLiteral("Private migration submitted. Transaction %1").arg(txid),false);refreshBalance();return;
        }
        const auto native=OC::ReadUna(object.value("dinero_balance_una"));
        if(!native || !object.value("active").toBool()){showStatus(QStringLiteral("Migration is unavailable at this height."),true);return;}
        const auto address = object.value("address").toString();
        if(address.startsWith("rdinsh1") && address.size()<=90)
            dineroAddress_->setText(QStringLiteral("Dinero shielded balance %1 DIN\nReceive address %2").arg(OF::FormatDin(*native), address));
        const auto quote=object.value("quote").toString();
        if(quote.isEmpty()){showStatus(QStringLiteral("Dinero shielded balance %1 DIN. No eligible Orchard notes.").arg(OF::FormatDin(*native)),false);return;}
        const auto fee=OC::ReadUna(object.value("fee_una")),amount=OC::ReadUna(object.value("receiving_una"));
        if(!fee || !amount || !OC::ValidBinding(quote)){showStatus(QStringLiteral("Invalid migration offer."),true);return;}
        const auto generation=generation_;const auto account=account_;const auto binding=walletBinding_;
        const auto reviewed=QMessageBox::question(this,QStringLiteral("Private Orchard migration"),
            QStringLiteral("Receive %1 DIN in your Dinero shielded account %2. The public network fee is %3 DIN.")
                .arg(OF::FormatDin(*amount)).arg(account).arg(OF::FormatDin(*fee)),
            QMessageBox::Yes|QMessageBox::Cancel,QMessageBox::Cancel);
        if(reviewed==QMessageBox::Yes && generation==generation_ && account==account_ && binding==walletBinding_ && unlocked_){
            migrationPending_=true;updateForm();
            send("migrate","wallet.orchard.migrate",{{"account",qint64(account_)},{"quote",quote}});
        }
        return;
    }
    if(shortName=="estimate") {
        // Only for the payment that is still on the form (the reply guard
        // dropped anything older). A node that does not know the request, or
        // is busy, simply leaves the fee as it is.
        estimateToken_.clear();
        const auto fee=OF::RequiredFeeUna(result);
        const bool mine=object.value("account").isDouble() && object.value("account").toDouble()==double(account_);
        // A node with no fee floor (no mempool) answers 0. RequiredFeeUna
        // accepts 1 and above only, so that is no advice and changes nothing.
        if(!object.contains("error") && fee && mine) {
            estimatedFeeUna_=fee;estimateInsufficient_=false;
            if(!feeChosenByUser_)fee_->setText(OF::FormatDin(*fee));
        } else if(object.value("error_code").toString()=="insufficient_funds") {
            estimatedFeeUna_.reset();estimateInsufficient_=true;
        }
        updateForm();return;
    }
    if(shortName=="viewkey") {
        if(!viewingKeyInFlight_)return;   // hidden, or the wallet or account changed, since it was asked for
        viewingKeyInFlight_=false;
        if(const auto key=OC::ParseViewingKey(result,account_,chain_)) {
            viewingKey_->setText(*key);viewingKey_->setCursorPosition(0);
            viewingKey_->setVisible(true);copyViewingKey_->setVisible(true);hideViewingKey_->setVisible(true);
            showStatus("This key shows every payment of this account. It cannot spend.",false);
        } else {
            const auto error=OC::InBandError(result).value_or(QString());
            showStatus(error.isEmpty() ? QString("The node's answer was not understood. No viewing key is shown.")
                                       : FriendlyError(error),true);
        }
        updateForm();return;
    }
    if(shortName=="cancel") {
        const QString id=cancelOperationId_;cancelOperationId_.clear();
        if(OC::ParseCancelled(result,account_,id)) {
            // A payment of this page that was following that request is over.
            if(payment_ && payment_->requestId()==id){payment_.reset();callInFlight_=false;showPayment();}
            showStatus(cancelWasSigned_ ? "Payment cancelled. This computer did not send it."
                                        : "Request cancelled. Nothing was sent for it.",false);
            refreshOperations();refreshBalance();
        } else {
            const auto code=object.value("error_code").toString();
            const auto error=OC::InBandError(result).value_or(QString());
            if(code=="operation_signed")
                showStatus("That request is already signed, so it cannot be cancelled here. Nothing was changed.",true);
            else if(code=="operation_not_found") {
                showStatus("That request is no longer on the node. Reading the list again.",true);
                refreshOperations();
            } else if(code=="operation_may_have_left" || code=="operation_in_mempool" || code=="operation_observed") {
                showStatus("That payment has been sent, or may have been, so it cannot be cancelled. Nothing was changed.",true);
                refreshOperations();
            } else showStatus(error.isEmpty() ? QString("The node's answer was not understood. Nothing is assumed to have "
                                                        "been cancelled.") : FriendlyError(error),true);
        }
        updateForm();return;
    }
    if(shortName=="txdetail") {
        const QString txid=detailTxid_;detailTxid_.clear();
        if(txid.isEmpty())return;
        const QString problem=object.value("error").toString();
        if(problem.isEmpty() && object.value("txid").toString()==txid) {
            txDetails_.insert(txid,object);txProblems_.remove(txid);
        } else {
            // An older node cannot read a block that holds an Orchard transaction
            // and answers "not found" for it; say that instead of nothing.
            txProblems_.insert(txid,problem.contains("not found",Qt::CaseInsensitive)
                ? QString("this node could not find the transaction (nodes before v8.2.6 cannot look up Orchard transactions)")
                : problem.isEmpty() ? QString("the node's answer was not understood") : "not available: "+problem);
        }
        showOperationDetail();return;
    }
    if(shortName=="history") {
        historyInFlight_=false;historyRequestTag_.clear();
        auto page=OC::ParseReceived(result);
        if(!page || !accountKnown() || page->account!=account_ || page->offset!=historyRequestedOffset_ || page->limit!=100 ||
           (historyRequestedRevision_ && page->revision!=historyRequestedRevision_) || page->revision<revision_ || page->revision<balanceRevision_) {
            const auto code=object.value("error_code").toString();
            clearHistory(code=="history_incomplete"?"History incomplete — this wallet needs receipt replay":
                code=="stale_account_revision"?"History changed — refresh to read the latest checkpoint":"Receipt history unavailable");
            updateForm();return;
        }
        historySnapshot_=std::move(*page);showHistory();updateForm();return;
    }
    if(shortName=="chain") {
        const auto network=result.isObject() && !OC::InBandError(result)?OC::CanonicalNetwork(object.value("chain").toString()):QString();
        if(network.isEmpty()){activationObserved_=false;showStatus("Cannot verify this node's network.",true);updateForm();return;}
        setChain(network);
        if(!activationInFlight_){activationInFlight_=true;send("activation",OC::kActivationStatus,{});}
        return;
    }
    if (shortName=="binding") {
        const auto binding=OC::ParseBinding(result,wallet_);
        if (!binding) {showStatus("Cannot verify the selected wallet.",true);return;}
        walletBinding_=*binding;refreshAccounts();updateForm();return;
    }
    if(shortName=="accounts") {
        const auto catalog=OC::ParseAccounts(result);
        bool stale=false;
        if(catalog && accountSelected_)for(const auto& a:catalog->accounts)
            if(a.account==account_ && (a.revision<revision_ || a.revision<balanceRevision_))stale=true;
        if(!catalog && accountsSnapshot_ && OrchardDisplay::askAgainRefusal(OC::InBandError(result).value_or(QString()))) {
            // Busy for a moment, not lost: the accounts, operations and
            // history already shown stay. Only the balance is marked as old.
            noteAskAgain();return;
        }
        if(!catalog || stale) {
            accountsSnapshot_.reset();operationsSnapshot_.reset();balanceNoLongerCurrent();
            clearHistory("History unavailable — account discovery failed");
            const auto error=OC::InBandError(result).value_or(QString());
            accountStatus_->setText(error.contains("replay source unavailable",Qt::CaseInsensitive)
                ? "Waiting for verified Orchard history — setup will become available after sync"
                : "Account discovery unavailable");
            updateForm();return;
        }
        accountsSnapshot_=*catalog;int selected=-1;
        {QSignalBlocker blocked(accountSelector_);accountSelector_->clear();
         for(int i=0;i<catalog->accounts.size();++i) {
             const auto& a=catalog->accounts[i];accountSelector_->addItem(QString("Account %1").arg(a.account),QVariant::fromValue(a.account));
             if(accountSelected_ && a.account==account_)selected=i;
         }
         accountSelector_->setCurrentIndex(selected);
        }
        if(selected<0 && accountSelected_) {
            ++generation_;accountSelected_=false;clearAccountView();activationInFlight_=false;
            accountStatus_->setText(tr("Selected account is missing — reopen the wallet"));
            showStatus("The selected account is no longer reported. Earlier payments may still complete; check them before paying again.",true);
        } else if(selected>=0 && receiveAddress_->text().isEmpty() &&
                  OF::LooksLikeOrchardAddress(catalog->accounts[selected].firstReceiveAddress,chain_)) {
            // Account creation and first receiver issuance can be observed in
            // separate catalog reads. Fill the receiver on a later refresh
            // without replacing a newer address the user has requested.
            receiveAddress_->setText(catalog->accounts[selected].firstReceiveAddress);
            receiveAddress_->setVisible(true);copyAddress_->setVisible(true);
        } else if(!accountSelected_ && !catalog->accounts.isEmpty() && canChooseAccount()) {
            accountSelector_->setCurrentIndex(0); // The first real catalog entry, never a guessed account zero.
        } else if(catalog->accounts.isEmpty())accountStatus_->setText(tr("No accounts in the authenticated catalog"));
        updateForm();return;
    }
    if (shortName=="activation") {
        withdrawalAvailable_=chain_=="regtest" && object.value("dinero_withdrawal_active").toBool();
        migrationAvailable_=chain_=="regtest" && object.value("dinero_migration_active").toBool();
        const auto observed=OC::ParseActivation(result,chain_);
        const auto state=observed?observed->state:QString();
        activationObserved_=observed && observed->activeAtTip && observed->walletBackend && observed->nodeSupported;
        auto* intro=findChild<QLabel*>("orchardIntro");
        if (intro) intro->setText(activationObserved_ ? tr("Orchard rules are active.")
            : observed && !observed->nodeSupported ? observed->nodeNotice
            : state=="unscheduled" ? "Orchard activation is not scheduled on this node."
            : state=="scheduled" ? "Orchard is scheduled but not active on this node."
            : "Orchard availability is unknown or unavailable on this node.");
        updateForm();return;
    }
    if((shortName=="ops" || shortName=="balance") && !accountKnown())return;
    if (shortName == "create" || shortName == "address") {
        const bool creating=shortName=="create" && creatingAccount_;
        if(shortName=="create")creatingAccount_=false;
        const auto r = OC::ParseAccount(result,shortName=="create");
        if (!r || (creating ? r->account!=0 : !accountKnown() || r->account!=account_) || r->revision<revision_ || r->revision<balanceRevision_ ||
            !OF::LooksLikeOrchardAddress(r->address,chain_))
            return showStatus(FriendlyError(OC::InBandError(result).value_or("Unexpected account reply")), true);
        if(r->revision>balanceRevision_)balanceNoLongerCurrent();
        if(creating){account_=r->account;accountSelected_=true;accountsSnapshot_.reset();refreshAccounts();}
        revision_ = r->revision;
        accountStatus_->setText(r->requiresSync ? QString("Set up — synchronizing") : QString("Address issued"));
        receiveAddress_->setText(r->address);
        receiveAddress_->setVisible(true);
        copyAddress_->setVisible(true);
        updateForm();
    } else if (shortName == "queue" || shortName == "finish") {
        callInFlight_ = false;
        if (!payment_) return;
        const auto before=payment_->state();
        if (shortName == "queue") payment_->onQueueReply(result);
        else payment_->onFinishReply(result);
        // Refused for its fee, at queue time or when finishing: put the fee
        // the node asked for where the user will see and confirm it. It is
        // never sent without a new review.
        if(before!=OF::State::FeeTooLow && payment_->state()==OF::State::FeeTooLow && payment_->requiredFeeUna())
            fee_->setText(OF::FormatDin(*payment_->requiredFeeUna()));
        advance();
    } else if (shortName == "ops") {
        const auto r = OC::ParseOperations(result);
        if (!r && operationsSnapshot_ && OrchardDisplay::askAgainRefusal(OC::InBandError(result).value_or(QString()))) {
            noteAskAgain();return;  // busy for a moment: keep the operations shown
        }
        if (!r || r->account!=account_) {
            operationsSnapshot_.reset();
            const QString e = OC::InBandError(result).value_or("Unexpected reply");
            if (revision_ == 0) accountStatus_->setText(FriendlyError(e));
            else showStatus(FriendlyError(e), true, true);  // keep the known account state
            updateForm();
            return;
        }
        if(r->accountRevision<revision_)return;
        if(operationsErrorVisible_)showStatus({},false);
        if(r->accountRevision>balanceRevision_)balanceNoLongerCurrent();
        revision_ = r->accountRevision;
        operationsSnapshot_=*r;
        accountStatus_->setText(r->syncing() ? QString("Ready — synchronizing") : QString("Ready"));
        operations_->setRowCount(r->operations.size());
        for (int i = 0; i < r->operations.size(); ++i) {
            const auto& op = r->operations[i];
            const QString state = op.outcome == "confirmed" ? QString("Confirmed (block %1)").arg(op.height)
                                  : op.outcome == "conflicted" ? QString("Conflicted")
                                  : op.durableState == "signed" ? QString("Signed — not confirmed")
                                                                : QString("Queued");
            operations_->setItem(i, 0, new QTableWidgetItem(op.operationId.left(12) + QString::fromUtf8("…")));
            operations_->setItem(i, 1, new QTableWidgetItem(state));
            operations_->setItem(i, 2, new QTableWidgetItem(op.txid.isEmpty() ? kDash : op.txid.left(16) + QString::fromUtf8("…")));
        }
        operations_->setVisible(!r->operations.isEmpty());
        operationsEmpty_->setVisible(r->operations.isEmpty());
        operationDetail_->setVisible(!r->operations.isEmpty());
        showOperationDetail();
        if (payment_) {
            payment_->onOperations(*r);
            advance();
        }
        updateForm();
    } else if (shortName == "balance") {
        const auto b = OC::ParseBalance(result);
        // A reply for another account, or older than what is already known, says
        // nothing about this balance: it changes nothing.
        if(b && (b->account!=account_ || b->accountRevision<revision_ || b->accountRevision<balanceRevision_))return;
        if(b)balanceRevision_=b->accountRevision;
        if(!b && lastBalance_ && OrchardDisplay::askAgainRefusal(OC::InBandError(result).value_or(QString()))) {
            noteAskAgain();return;
        }
        if(b) {
            refusedSince_.invalidate();
            lastBalance_=OrchardDisplay::KnownBalance{b->confirmed,b->height,b->caughtUp,true};
            showBalance();
            balance_->setToolTip(QString("At the wallet checkpoint: %1 DIN reserved; %2 DIN unreserved. This is not a spendability guarantee.")
                .arg(OF::FormatDin(b->reserved),OF::FormatDin(b->unreserved)));
        } else balanceNoLongerCurrent();  // refused or incomplete: keep what was read, say it is old
    }
}

// The balance is shown from the last figure the node reported. A refused or
// late read marks it as old; it never turns it back into "Unknown".
void OrchardWidget::showBalance() {
    balance_->setText(OrchardDisplay::balanceText(lastBalance_));
    balance_->setToolTip(OrchardDisplay::balanceTip(lastBalance_));
    Q_EMIT balanceChanged(lastBalance_.has_value(),lastBalance_?lastBalance_->confirmedUna:0,
        lastBalance_&&lastBalance_->current,lastBalance_?lastBalance_->height:0);
}
// The node said "ask again" (it is delivering a block). The read is repeated
// soon; what is shown changes only if that goes on past the grace period.
void OrchardWidget::noteAskAgain() {
    readRefused_=true;
    if(!refusedSince_.isValid())refusedSince_.start();
    if(refusedSince_.elapsed()>=refusalGraceMs_)balanceNoLongerCurrent();
}
void OrchardWidget::balanceNoLongerCurrent() {
    if(lastBalance_)lastBalance_->current=false;
    showBalance();
}
void OrchardWidget::forgetBalance() {
    lastBalance_.reset();refusedSince_.invalidate();showBalance();
}
void OrchardWidget::setBalanceWanted(bool wanted) {
    if(balanceWanted_==wanted)return;
    balanceWanted_=wanted;
    if(wanted){sinceRead_.invalidate();if(poll_&&poll_->isActive())onPoll();}
}
void OrchardWidget::setTipHeight(quint64 height) {
    if(height==tipHeight_)return;
    tipHeight_=height;
    if(poll_&&poll_->isActive())onPoll();
}
bool OrchardWidget::readsDue() const {
    if(!sinceRead_.isValid() || tipHeight_!=readAtTip_)return true;
    // A refused or incomplete read is asked again without waiting for a block.
    const bool incomplete=accountKnown() && (readRefused_ || !operationsSnapshot_ || !lastBalance_ || !lastBalance_->current);
    return sinceRead_.elapsed()>=(incomplete?kRefusedRetryMs:kHeartbeatMs);
}
void OrchardWidget::markRead() {
    sinceRead_.start();readAtTip_=tipHeight_;readRefused_=false;
}

const OC::Operation* OrchardWidget::selectedOperation() const {
    if(!operationsSnapshot_)return nullptr;
    const int row=operations_->currentRow();
    if(row<0 || row>=operationsSnapshot_->operations.size() || !operations_->selectionModel() ||
       !operations_->selectionModel()->isRowSelected(row,QModelIndex()))return nullptr;
    return &operationsSnapshot_->operations[row];
}
// Everything known about the selected operation: what this node saved for it
// and, once it has a transaction, what the chain says about that transaction.
void OrchardWidget::showOperationDetail() {
    const auto* op=selectedOperation();
    if(!op) {
        operationDetail_->setText(tr("Select an operation above to see its details."));
        operationDetail_->setMinimumHeight(0);
        return;
    }
    std::optional<QJsonObject> tx;
    if(txDetails_.contains(op->txid))tx=txDetails_.value(op->txid);
    const auto lines=OrchardDisplay::operationDetail(*op,tx,txProblems_.value(op->txid));
    operationDetail_->setText(lines.join("\n"));
    // Every line stays readable: the panel is never squeezed below its text
    // (the page scrolls instead).
    operationDetail_->setMinimumHeight(operationDetail_->fontMetrics().lineSpacing()*int(lines.size())+24);
    // A confirmed transaction's details do not change; an unconfirmed one is
    // asked for again when its row is selected or its state changes.
    const bool settled=tx && tx->value("status").toString()=="confirmed" && op->outcome=="confirmed";
    if(op->txid.isEmpty() || settled || detailTxid_==op->txid || wallet_.isEmpty())return;
    detailTxid_=op->txid;
    const QString tag=OF::ReplyTag::Make("txdetail",wallet_,generation_,op->txid);
    Q_EMIT requestSent("gettransaction",QJsonObject{{"txid",op->txid}},tag);
    if(rpc_)rpc_->callAs("gettransaction",QJsonArray{op->txid},tag);
}

void OrchardWidget::showStatus(const QString& text, bool error, bool operationsError) {
    operationsErrorVisible_=operationsError;
    status_->setText(text);
    status_->setStyleSheet(PayCollectPolicy::pillStyle(error ? Tone::Bad : Tone::Good));
    status_->setVisible(!text.isEmpty());
}
