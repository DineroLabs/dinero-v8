#include "shieldedwidget.h"
#include "rpcclient.h"
#include "shieldedtransferpolicy.h"

#include <QApplication>
#include <QClipboard>
#include <QFont>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QColor>
#include <QHeaderView>
#include <QJsonArray>
#include <QMap>
#include <QSettings>
#include <QStringList>
#include <QJsonObject>
#include <QLineEdit>
#include <QMessageBox>
#include <QScrollArea>
#include <QSpacerItem>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QTextEdit>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>

namespace {
QString MoneyDinFromUna(qint64 una) {
    const qint64 whole = una / 100000000;
    const qint64 fraction = una % 100000000;
    return QString("%1.%2 DIN").arg(whole).arg(fraction, 8, 10, QLatin1Char('0'));
}

void appendLog(QTextEdit* log, const QString& line) {
    if (!log) return;
    log->append(line);
}

bool isShieldedWidgetRpc(const QString& method) {
    return method == "wallet.shieldedbalance" ||
           method == "wallet.getshieldedaddress" ||
           method == "wallet.listshielded" ||
           method == "wallet.shield" ||
           method == "wallet.transfer" ||
           method == "wallet.unshield";
}
}  // namespace

ShieldedWidget::ShieldedWidget(RpcClient* rpc, QWidget* parent)
    : QWidget(parent), rpc_(rpc) {
    setupUI();
    // Apply the lockout immediately. setActiveBanner is otherwise only reached
    // after a wallet.shieldedbalance reply, which would leave the action
    // buttons live during startup — and permanently so if the daemon never
    // answers.
    setActiveBanner(false);
    loadAddressBook();
    if (rpc_) {
        connect(rpc_, &RpcClient::rpcResult, this, &ShieldedWidget::onRpcResult);
        connect(rpc_, &RpcClient::rpcError,  this, &ShieldedWidget::onRpcError);
    }
    // Auto-refresh on new tip — polls getblockcount every 5s; only
    // fires `refresh()` when tip advances. Cheap; no daemon-side
    // subscription mechanism for shielded yet.
    tipPollTimer_ = new QTimer(this);
    tipPollTimer_->setInterval(5000);
    connect(tipPollTimer_, &QTimer::timeout, this, &ShieldedWidget::onTipPoll);
    tipPollTimer_->start();
    refresh();
}

void ShieldedWidget::setupUI() {
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(12, 12, 12, 12);
    root->setSpacing(10);

    // ── Status banner ──
    statusBanner_ = new QLabel(tr("Checking shielded pool status…"));
    statusBanner_->setObjectName("shieldedStatusBanner");
    // The unavailable and locked states also contain full sentences. A
    // hidden page must not force the whole tab stack to their one-line width.
    statusBanner_->setWordWrap(true);
    statusBanner_->setStyleSheet(
        "QLabel { padding: 8px 12px; border-radius: 6px; background: #2f343c; "
        "color: #cfd3d8; font-weight: 600; }");
    root->addWidget(statusBanner_);

    // ── Balance + Receive (side-by-side) ──
    auto* topRow = new QHBoxLayout;

    auto* balanceBox = new QGroupBox(tr("Shielded Balance"));
    {
        auto* g = new QGridLayout(balanceBox);
        g->addWidget(new QLabel(tr("Balance:")),     0, 0);
        balanceDinLabel_ = new QLabel("—");
        balanceDinLabel_->setObjectName("shieldedBalanceDin");
        balanceDinLabel_->setStyleSheet("font-size: 18px; font-weight: 700;");
        g->addWidget(balanceDinLabel_, 0, 1);
        g->addWidget(new QLabel(tr("Balance (una):")), 1, 0);
        balanceUnaLabel_ = new QLabel("—");
        g->addWidget(balanceUnaLabel_, 1, 1);
        g->addWidget(new QLabel(tr("Confirmed notes:")), 2, 0);
        noteCountLabel_ = new QLabel("—");
        g->addWidget(noteCountLabel_, 2, 1);
        g->addWidget(new QLabel(tr("Pending notes:")), 3, 0);
        pendingNoteCountLabel_ = new QLabel("—");
        g->addWidget(pendingNoteCountLabel_, 3, 1);
        g->addWidget(new QLabel(tr("Tree size:")),   4, 0);
        treeSizeLabel_ = new QLabel("—");
        g->addWidget(treeSizeLabel_, 4, 1);

        auto* refreshBtn = new QPushButton(tr("Refresh"));
        connect(refreshBtn, &QPushButton::clicked, this, &ShieldedWidget::refresh);
        g->addWidget(refreshBtn, 5, 0, 1, 2);
    }
    topRow->addWidget(balanceBox, /*stretch=*/1);

    auto* receiveBox = new QGroupBox(tr("Receive Address"));
    {
        auto* v = new QVBoxLayout(receiveBox);
        addressLabel_ = new QLabel("—");
        addressLabel_->setWordWrap(true);
        addressLabel_->setStyleSheet(
            "QLabel { font-family: 'Menlo', monospace; font-size: 11px; "
            "padding: 6px; background: #1a1d22; border-radius: 4px; "
            "color: #98c379; selection-background-color: #4a5566; }");
        addressLabel_->setTextInteractionFlags(Qt::TextSelectableByMouse);
        v->addWidget(addressLabel_);

        auto* btnRow = new QHBoxLayout;
        copyAddressBtn_ = new QPushButton(tr("Copy"));
        connect(copyAddressBtn_, &QPushButton::clicked, this, &ShieldedWidget::onCopyAddressClicked);
        btnRow->addWidget(copyAddressBtn_);
        newAddressBtn_ = new QPushButton(tr("New (j+1)"));
        connect(newAddressBtn_, &QPushButton::clicked, this, &ShieldedWidget::onNewAddressClicked);
        btnRow->addWidget(newAddressBtn_);
        btnRow->addStretch();
        v->addLayout(btnRow);

        // Address book — recall any j we've issued in this session.
        v->addWidget(new QLabel(tr("Issued addresses:")));
        addressBookCombo_ = new QComboBox;
        addressBookCombo_->setMinimumContentsLength(40);
        connect(addressBookCombo_,
                static_cast<void (QComboBox::*)(int)>(&QComboBox::activated),
                this, &ShieldedWidget::onAddressBookActivated);
        v->addWidget(addressBookCombo_);
        v->addStretch();
    }
    topRow->addWidget(receiveBox, /*stretch=*/2);
    receiveBox_ = receiveBox;

    root->addLayout(topRow);

    // Keep all fund-moving controls on one surface. Production lockout hides
    // this surface completely; regtest retains the complete workflow.
    fundMovingSurface_ = new QWidget(this);
    auto* fundMovingLayout = new QVBoxLayout(fundMovingSurface_);
    fundMovingLayout->setContentsMargins(0, 0, 0, 0);
    fundMovingLayout->setSpacing(10);

    // ── Shield ──
    auto* shieldBox = new QGroupBox(tr("Shield (transparent → shielded)"));
    {
        auto* h = new QHBoxLayout(shieldBox);
        h->addWidget(new QLabel(tr("Amount (DIN):")));
        shieldAmountEdit_ = new QLineEdit;
        shieldAmountEdit_->setLayoutDirection(Qt::LeftToRight);
        shieldAmountEdit_->setPlaceholderText("1.0");
        h->addWidget(shieldAmountEdit_);
        h->addWidget(new QLabel(tr("Fee (una):")));
        shieldFeeEdit_ = new QLineEdit;
        shieldFeeEdit_->setLayoutDirection(Qt::LeftToRight);
        shieldFeeEdit_->setPlaceholderText(tr("Auto-sized"));
        shieldFeeEdit_->setMaximumWidth(120);
        h->addWidget(shieldFeeEdit_);
        shieldBtn_ = new QPushButton(tr("Shield"));
        shieldBtn_->setObjectName("shieldButton");
        connect(shieldBtn_, &QPushButton::clicked, this, &ShieldedWidget::onShieldClicked);
        h->addWidget(shieldBtn_);
        shieldResultLabel_ = new QLabel("");
        shieldResultLabel_->setObjectName("shieldResult");
        shieldResultLabel_->setStyleSheet("color: #888;");
        h->addWidget(shieldResultLabel_, /*stretch=*/2);
    }
    fundMovingLayout->addWidget(shieldBox);

    // ── Transfer (any-recipient) ──
    // Title/placeholder are made network-aware in applyActiveHrp() once the
    // receive address loads; the generic title here is the pre-load fallback.
    transferBox_ = new QGroupBox(tr("Send shielded"));
    QGroupBox* transferBox = transferBox_;
    {
        auto* g = new QGridLayout(transferBox);
        g->addWidget(new QLabel(tr("Recipient:")), 0, 0);
        transferAddressEdit_ = new QLineEdit;
        transferAddressEdit_->setLayoutDirection(Qt::LeftToRight);
        transferAddressEdit_->setPlaceholderText(tr("shielded address"));
        g->addWidget(transferAddressEdit_, 0, 1, 1, 4);

        g->addWidget(new QLabel(tr("Amount (DIN):")), 1, 0);
        transferAmountDinEdit_ = new QLineEdit;
        transferAmountDinEdit_->setLayoutDirection(Qt::LeftToRight);
        transferAmountDinEdit_->setPlaceholderText("0.7");
        connect(transferAmountDinEdit_, &QLineEdit::textEdited,
                this, &ShieldedWidget::onAmountDinChanged);
        g->addWidget(transferAmountDinEdit_, 1, 1);

        g->addWidget(new QLabel(tr("Amount (una):")), 1, 2);
        transferAmountUnaEdit_ = new QLineEdit;
        transferAmountUnaEdit_->setLayoutDirection(Qt::LeftToRight);
        transferAmountUnaEdit_->setPlaceholderText("70000000");
        connect(transferAmountUnaEdit_, &QLineEdit::textEdited,
                this, &ShieldedWidget::onAmountUnaChanged);
        g->addWidget(transferAmountUnaEdit_, 1, 3);

        g->addWidget(new QLabel(tr("Fee (una):")), 2, 0);
        transferFeeEdit_ = new QLineEdit;
        transferFeeEdit_->setLayoutDirection(Qt::LeftToRight);
        transferFeeEdit_->setPlaceholderText(tr("Auto-sized"));
        transferFeeEdit_->setMaximumWidth(120);
        g->addWidget(transferFeeEdit_, 2, 1);

        g->addWidget(new QLabel(tr("Memo (≤512B):")), 2, 2);
        transferMemoEdit_ = new QLineEdit;
        transferMemoEdit_->setPlaceholderText(tr("optional UTF-8 memo"));
        transferMemoEdit_->setMaxLength(512);
        g->addWidget(transferMemoEdit_, 2, 3);

        transferBtn_ = new QPushButton(tr("Send"));
        transferBtn_->setObjectName("shieldedTransferButton");
        connect(transferBtn_, &QPushButton::clicked, this, &ShieldedWidget::onTransferClicked);
        g->addWidget(transferBtn_, 2, 4);

        transferResultLabel_ = new QLabel("");
        transferResultLabel_->setObjectName("shieldedTransferResult");
        transferResultLabel_->setStyleSheet("color: #888;");
        transferResultLabel_->setWordWrap(true);
        g->addWidget(transferResultLabel_, 3, 0, 1, 5);
    }
    fundMovingLayout->addWidget(transferBox);

    // ── Unshield ──
    auto* unshieldBox = new QGroupBox(tr("Unshield note (shielded → transparent)"));
    {
        auto* v = new QVBoxLayout(unshieldBox);
        auto* h = new QHBoxLayout;
        h->addWidget(new QLabel(tr("Minimum note (DIN):")));
        unshieldAmountEdit_ = new QLineEdit;
        unshieldAmountEdit_->setLayoutDirection(Qt::LeftToRight);
        unshieldAmountEdit_->setPlaceholderText("0.5");
        unshieldAmountEdit_->setToolTip(tr(
            "The daemon selects the smallest confirmed shielded note at least this large. "
            "The full selected note minus fee is sent to a fresh wallet Taproot address."));
        h->addWidget(unshieldAmountEdit_);
        h->addWidget(new QLabel(tr("Fee (una):")));
        unshieldFeeEdit_ = new QLineEdit;
        unshieldFeeEdit_->setLayoutDirection(Qt::LeftToRight);
        unshieldFeeEdit_->setPlaceholderText(tr("Auto-sized"));
        unshieldFeeEdit_->setMaximumWidth(120);
        h->addWidget(unshieldFeeEdit_);
        unshieldBtn_ = new QPushButton(tr("Unshield"));
        unshieldBtn_->setObjectName("unshieldButton");
        connect(unshieldBtn_, &QPushButton::clicked, this, &ShieldedWidget::onUnshieldClicked);
        h->addWidget(unshieldBtn_);
        unshieldResultLabel_ = new QLabel("");
        unshieldResultLabel_->setObjectName("unshieldResult");
        unshieldResultLabel_->setStyleSheet("color: #888;");
        h->addWidget(unshieldResultLabel_, /*stretch=*/2);
        v->addLayout(h);
        unshieldAddressLabel_ = new QLabel(tr("To: fresh wallet Taproot address generated by daemon at submit time"));
        unshieldAddressLabel_->setStyleSheet("color: #8f98a3;");
        unshieldAddressLabel_->setTextInteractionFlags(Qt::TextSelectableByMouse);
        unshieldAddressLabel_->setWordWrap(true);
        v->addWidget(unshieldAddressLabel_);
    }
    fundMovingLayout->addWidget(unshieldBox);
    root->addWidget(fundMovingSurface_);

    // ── Notes table ──
    auto* notesBox = new QGroupBox(tr("Shielded Notes"));
    {
        auto* v = new QVBoxLayout(notesBox);
        notesTable_ = new QTableWidget(0, 4);
        notesTable_->setHorizontalHeaderLabels({"leaf_index", "value (DIN)", "state", "commitment"});
        notesTable_->horizontalHeader()->setStretchLastSection(true);
        notesTable_->verticalHeader()->setVisible(false);
        notesTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
        notesTable_->setSelectionBehavior(QAbstractItemView::SelectRows);
        notesTable_->setAlternatingRowColors(true);
        notesTable_->setStyleSheet(
            "QTableWidget { font-family: 'Menlo', monospace; font-size: 11px; "
            "background: #1a1d22; alternate-background-color: #20242b; "
            "color: #cfd3d8; gridline-color: #2f343c; }"
            "QHeaderView::section { background: #2f343c; padding: 4px; "
            "border: 0; color: #cfd3d8; font-weight: 600; }");
        notesTable_->setMaximumHeight(220);
        v->addWidget(notesTable_);
    }
    root->addWidget(notesBox);

    // ── Activity log ──
    auto* logBox = new QGroupBox(tr("Activity"));
    {
        auto* v = new QVBoxLayout(logBox);
        activityLog_ = new QTextEdit;
        activityLog_->setReadOnly(true);
        activityLog_->setStyleSheet(
            "QTextEdit { font-family: 'Menlo', monospace; font-size: 11px; "
            "background: #1a1d22; color: #cfd3d8; }");
        activityLog_->setMaximumHeight(140);
        v->addWidget(activityLog_);
    }
    root->addWidget(logBox);

    root->addStretch();
}

// Capabilities come from the daemon, never from an address prefix.
void ShieldedWidget::setActiveBanner(bool active, const QString& reason) {
    if (fundMovingSurface_) fundMovingSurface_->setVisible(!retired_);
    shieldedActive_ = active;
    shieldedUnavailableReason_ = reason;
    updateFundMovingUi();
}

void ShieldedWidget::setWalletUnlocked(bool unlocked) {
    walletUnlocked_ = unlocked;
    updateFundMovingUi();
}

void ShieldedWidget::updateFundMovingUi() {
    if (retired_) {
        statusBanner_->setText(legacyWalletStateUnavailable_
            ? QString("This shielded pool was retired at block %1. Its history is unavailable "
                      "for this wallet on this node; this does not report the Orchard balance.")
                  .arg(retiredAtHeight_)
            : QString("This shielded pool was retired at block %1, when Orchard private "
                      "payments started. The notes below are kept as your record; they can no longer be moved.")
                  .arg(retiredAtHeight_));
        statusBanner_->setStyleSheet(
            "QLabel { padding: 8px 12px; border-radius: 6px; background: #3a3424; "
            "color: #e0d2b8; font-weight: 600; }");
        for (auto* button : {shieldBtn_, transferBtn_, unshieldBtn_})
            if (button) button->setEnabled(false);
        return;
    }
    if (shieldedActive_ && walletUnlocked_) {
        statusBanner_->setText(tr("✅ Private payments enabled by the daemon"));
        statusBanner_->setStyleSheet(
            "QLabel { padding: 8px 12px; border-radius: 6px; background: #2d4a32; "
            "color: #b8e0bf; font-weight: 600; }");
    } else if (shieldedActive_) {
        statusBanner_->setText(tr("🔒 Wallet is locked — unlock wallet to continue with private payments."));
        statusBanner_->setStyleSheet(
            "QLabel { padding: 8px 12px; border-radius: 6px; background: #4a402d; "
            "color: #e0d2b8; font-weight: 600; }");
    } else {
        QString msg = "Private payments unavailable";
        if (!shieldedUnavailableReason_.isEmpty()) msg += "  —  " + shieldedUnavailableReason_;
        msg += "  —  receive addresses still derive locally; shield/unshield/send remain unavailable while the daemon refuses spending.";
        statusBanner_->setText(msg);
        statusBanner_->setStyleSheet(
            "QLabel { padding: 8px 12px; border-radius: 6px; background: #4a402d; "
            "color: #e0d2b8; font-weight: 600; }");
    }
    const bool canMoveFunds = shieldedActive_ && walletUnlocked_;
    const QString lockTip = walletUnlocked_ ? QString() : "Unlock wallet to continue";
    if (shieldBtn_) {
        shieldBtn_->setEnabled(canMoveFunds && !shieldSubmitting_);
        shieldBtn_->setToolTip(lockTip);
    }
    if (transferBtn_) {
        transferBtn_->setEnabled(canMoveFunds && !transferSubmitting_);
        transferBtn_->setToolTip(lockTip);
    }
    if (unshieldBtn_) {
        unshieldBtn_->setEnabled(canMoveFunds && !unshieldSubmitting_);
        unshieldBtn_->setToolTip(lockTip);
    }
}

void ShieldedWidget::refresh() {
    if (!rpc_) return;
    rpc_->call("orchard.getactivationstatus", {});
    if (walletScope_.isEmpty() || legacyWalletStateUnavailable_) return;
    rpc_->call("wallet.shieldedbalance", {});
    // A retired pool shows no receive address, so it never asks for one.
    if (!retired_) rpc_->callNamed("wallet.getshieldedaddress",
                    QJsonObject{{"account", 0}, {"j", static_cast<qint64>(currentJ_)}});
    rpc_->call("wallet.listshielded", {});
}

void ShieldedWidget::setWalletScope(const QString& walletName) {
    const QString nextScope = walletName.trimmed();
    if (walletScope_ == nextScope) return;

    setActiveBanner(false, "Waiting for wallet activation status");
    walletScope_ = nextScope;
    legacyWalletStateUnavailable_ = false;
    holdsNotes_ = false;
    transferSubmitting_ = false;
    shieldSubmitting_ = false;
    unshieldSubmitting_ = false;
    transferJournalStage_.clear();
    shieldJournalStage_.clear();
    unshieldJournalStage_.clear();
    addressBook_.clear();
    currentJ_ = 0;
    currentAddress_.clear();
    if (activityLog_) activityLog_->clear();

    if (addressBookCombo_) {
        addressBookCombo_->clear();
    }
    if (addressLabel_) {
        addressLabel_->setText(walletScope_.isEmpty() ? "(no wallet loaded)" : "—");
    }
    if (balanceDinLabel_) balanceDinLabel_->setText("—");
    if (balanceUnaLabel_) balanceUnaLabel_->setText("—");
    if (noteCountLabel_) noteCountLabel_->setText("—");
    if (pendingNoteCountLabel_) pendingNoteCountLabel_->setText("—");
    if (treeSizeLabel_) treeSizeLabel_->setText("—");
    if (notesTable_) notesTable_->setRowCount(0);
    if (shieldResultLabel_) shieldResultLabel_->clear();
    if (transferResultLabel_) transferResultLabel_->clear();
    if (transferBtn_) transferBtn_->setEnabled(shieldedActive_);
    if (unshieldResultLabel_) unshieldResultLabel_->clear();
    if (unshieldAddressLabel_) {
        unshieldAddressLabel_->setText(tr("To: fresh wallet Taproot address generated by daemon at submit time"));
    }

    loadAddressBook();
    loadTransferJournal();
    loadOperationJournals();
    applyRetiredMode();
}

void ShieldedWidget::onTipPoll() {
    if (!rpc_) return;
    // Cheap probe — getblockcount return triggers the rpcResult path
    // below where we compare against lastSeenTip_ and call refresh().
    rpc_->call("getblockcount", {});
}

void ShieldedWidget::onAddressBookActivated(int idx) {
    if (idx < 0 || idx >= addressBook_.size()) return;
    const auto& entry = addressBook_[idx];
    currentJ_ = entry.j;
    currentAddress_ = entry.address;
    addressLabel_->setText(QString("[account=0  j=%1]\n%2").arg(entry.j).arg(entry.address));
    applyActiveHrp();
}

void ShieldedWidget::onAmountDinChanged(const QString& text) {
    if (amountUpdating_) return;
    amountUpdating_ = true;
    bool ok = false;
    const double din = text.toDouble(&ok);
    if (ok && din >= 0) {
        const qint64 una = static_cast<qint64>(std::llround(din * 1e8));
        transferAmountUnaEdit_->setText(QString::number(una));
    } else if (text.isEmpty()) {
        transferAmountUnaEdit_->clear();
    }
    amountUpdating_ = false;
}

void ShieldedWidget::onAmountUnaChanged(const QString& text) {
    if (amountUpdating_) return;
    amountUpdating_ = true;
    bool ok = false;
    const qint64 una = text.toLongLong(&ok);
    if (ok && una >= 0) {
        transferAmountDinEdit_->setText(QString::number(static_cast<double>(una) / 1e8, 'f', 8));
    } else if (text.isEmpty()) {
        transferAmountDinEdit_->clear();
    }
    amountUpdating_ = false;
}

void ShieldedWidget::recordIssuedAddress(uint64_t j, const QString& addr) {
    // Dedupe by (hrp, j) so mainnet/testnet/regtest entries don't clash.
    const QString hrp = hrpFromAddress(addr);
    for (auto& e : addressBook_) {
        if (e.j == j && hrpFromAddress(e.address) == hrp) {
            e.address = addr;
            e.issuedAt = QDateTime::currentDateTime();
            saveAddressBook();
            return;
        }
    }
    addressBook_.append({j, addr, QDateTime::currentDateTime()});
    if (addressBookCombo_) {
        addressBookCombo_->addItem(QString("j=%1  %2  %3 [%4]")
                                       .arg(j)
                                       .arg(addr.left(16) + "…")
                                       .arg(QDateTime::currentDateTime().toString("HH:mm:ss"))
                                       .arg(hrp));
    }
    saveAddressBook();
}

QString ShieldedWidget::hrpFromAddress(const QString& addr) {
    if (addr.startsWith("rdins1")) return "rdins";
    if (addr.startsWith("tdins1")) return "tdins";
    if (addr.startsWith("dins1"))  return "dins";
    return "unknown";
}

void ShieldedWidget::applyActiveHrp() {
    const QString hrp = hrpFromAddress(currentAddress_);
    if (hrp == "unknown") return;  // address not loaded yet — keep generic labels
    if (transferBox_) {
        transferBox_->setTitle(QString("Send shielded (to %1 address)").arg(hrp));
    }
    if (transferAddressEdit_) {
        transferAddressEdit_->setPlaceholderText(hrp + QStringLiteral("1…"));
    }
}

void ShieldedWidget::loadAddressBook() {
    QSettings s;
    s.beginGroup("shielded/addressBook");
    s.beginGroup(settingsWalletScope());
    const QStringList groups = s.childGroups();
    uint64_t maxJ = 0;
    for (const QString& hrp : groups) {
        s.beginGroup(hrp);
        const int n = s.beginReadArray("entries");
        for (int i = 0; i < n; ++i) {
            s.setArrayIndex(i);
            AddressBookEntry e;
            e.j        = s.value("j").toULongLong();
            e.address  = s.value("address").toString();
            e.issuedAt = s.value("issuedAt").toDateTime();
            if (e.address.isEmpty()) continue;
            addressBook_.append(e);
            maxJ = std::max(maxJ, e.j);
            if (addressBookCombo_) {
                addressBookCombo_->addItem(
                    QString("j=%1  %2  %3 [%4]")
                        .arg(e.j)
                        .arg(e.address.left(16) + "…")
                        .arg(e.issuedAt.toString("yyyy-MM-dd HH:mm"))
                        .arg(hrp));
            }
        }
        s.endArray();
        s.endGroup();
    }
    currentJ_ = maxJ;
    s.endGroup();
    s.endGroup();
}

void ShieldedWidget::saveAddressBook() const {
    // Group by HRP and overwrite the addressBook subtree atomically.
    QMap<QString, QList<AddressBookEntry>> byHrp;
    for (const AddressBookEntry& e : addressBook_) {
        byHrp[hrpFromAddress(e.address)].append(e);
    }
    QSettings s;
    s.beginGroup("shielded/addressBook");
    s.beginGroup(settingsWalletScope());
    s.remove(QString());  // clear all sub-groups for a clean overwrite
    for (auto it = byHrp.begin(); it != byHrp.end(); ++it) {
        s.beginGroup(it.key());
        s.beginWriteArray("entries", it.value().size());
        for (int i = 0; i < it.value().size(); ++i) {
            s.setArrayIndex(i);
            const auto& e = it.value()[i];
            s.setValue("j",        static_cast<qulonglong>(e.j));
            s.setValue("address",  e.address);
            s.setValue("issuedAt", e.issuedAt);
        }
        s.endArray();
        s.endGroup();
    }
    s.endGroup();
    s.endGroup();
    s.sync();
}

QString ShieldedWidget::settingsWalletScope() const {
    QString scope = walletScope_.trimmed();
    if (scope.isEmpty()) return "no-wallet";
    scope.replace("/", "_");
    scope.replace("\\", "_");
    return scope;
}

void ShieldedWidget::updateNotesTable(const QJsonValue& result) {
    if (!notesTable_) return;
    if (!result.isObject()) {
        notesTable_->setRowCount(0);
        return;
    }
    const auto obj = result.toObject();
    const auto notes = obj.value("notes").toArray();
    notesTable_->setRowCount(notes.size());
    int row = 0;
    for (const auto& v : notes) {
        const auto n = v.toObject();
        const bool confirmed = n.value("confirmed").toBool();
        const bool spent     = n.value("spent").toBool();
        const qint64 leaf    = n.value("leaf_index").toVariant().toLongLong();
        const qint64 una     = n.value("value_una").toVariant().toLongLong();
        const QString cm     = n.value("commitment_hex").toString();
        QString state;
        if (spent) state = "spent";
        else if (confirmed) state = "confirmed";
        else state = "pending";

        notesTable_->setItem(row, 0,
            new QTableWidgetItem(confirmed ? QString::number(leaf) : QString("—")));
        notesTable_->setItem(row, 1, new QTableWidgetItem(MoneyDinFromUna(una)));
        if (n.value("private_covenant").toBool()) state += " (covenant; manage in Covenants)";
        auto* stateItem = new QTableWidgetItem(state);
        if (state == "spent")     stateItem->setForeground(QColor("#888"));
        else if (state == "pending") stateItem->setForeground(QColor("#e0d2b8"));
        else                      stateItem->setForeground(QColor("#b8e0bf"));
        notesTable_->setItem(row, 2, stateItem);
        notesTable_->setItem(row, 3, new QTableWidgetItem(cm));
        ++row;
    }
}

void ShieldedWidget::onNewAddressClicked() {
    if (!rpc_) return;
    ++currentJ_;
    rpc_->callNamed("wallet.getshieldedaddress",
                    QJsonObject{{"account", 0}, {"j", static_cast<qint64>(currentJ_)}});
}

void ShieldedWidget::onCopyAddressClicked() {
    if (currentAddress_.isEmpty()) return;
    QApplication::clipboard()->setText(currentAddress_);
    appendLog(activityLog_, "[copy] " + currentAddress_);
}

void ShieldedWidget::onShieldClicked() {
    // Defence in depth for the lockout above. Disabling the buttons is what a
    // user hits; this is what a future refactor hits if it wires another
    // trigger to this slot.
    if (!shieldedActive_) return;
    if (!walletUnlocked_) {
        shieldResultLabel_->setText(tr("Wallet is locked — unlock wallet to continue."));
        return;
    }
    if (shieldJournalStage_ == "submitting") {
        clearOperationJournal("shield");
        shieldSubmitting_ = false;
        shieldBtn_->setText(tr("Shield"));
        shieldResultLabel_->setText(tr(
            "Previous uncertain attempt cleared — review before submitting again."));
        updateFundMovingUi();
        return;
    }
    if (shieldJournalStage_ == "accepted") {
        clearOperationJournal("shield");
        shieldAmountEdit_->clear();
        shieldResultLabel_->setText(tr("ready for a new shield operation"));
        shieldBtn_->setText(tr("Shield"));
        return;
    }
    if (!rpc_ || !shieldedActive_ ||
        !ShieldedTransferPolicy::maySubmit(shieldJournalStage_, shieldSubmitting_)) return;
    qint64 amountUna = 0;
    if (!ShieldedTransferPolicy::parseDinToUna(shieldAmountEdit_->text(), &amountUna)) {
        shieldResultLabel_->setText(tr("invalid amount"));
        return;
    }
    qint64 fee = 0;
    bool ok = false;
    if (!shieldFeeEdit_->text().trimmed().isEmpty()) {
        fee = shieldFeeEdit_->text().toLongLong(&ok);
        if (!ok || fee <= 0) {
            shieldResultLabel_->setText(tr("invalid fee"));
            return;
        }
    }
    const QString feeReview = fee > 0 ? QString::number(fee) + " una" : "Auto-sized by local prover";
    const auto answer = QMessageBox::question(
        this, tr("Review Shield Operation"),
        QString("Move transparent funds into this wallet's shielded pool.\n\n"
                "Amount: %1\nNetwork fee: %2\n\n"
                "Proving and submission are one operation and cannot be undone.")
            .arg(MoneyDinFromUna(amountUna), feeReview),
        QMessageBox::Cancel | QMessageBox::Yes, QMessageBox::Cancel);
    if (answer != QMessageBox::Yes) return;
    if (!saveOperationJournal("shield", "authorized", amountUna, fee) ||
        !saveOperationJournal("shield", "submitting", amountUna, fee)) {
        shieldResultLabel_->setText(tr("could not persist authorization; nothing submitted"));
        return;
    }
    setShieldSubmitting(true);
    QJsonObject params{{"amount_una", amountUna}};
    if (fee > 0) params.insert("fee_una", fee);
    rpc_->callNamed("wallet.shield", params);
    shieldResultLabel_->setText(tr("proving and submitting…"));
}

void ShieldedWidget::onTransferClicked() {
    // Defence in depth for the lockout above. Disabling the buttons is what a
    // user hits; this is what a future refactor hits if it wires another
    // trigger to this slot.
    if (!shieldedActive_) return;
    if (!walletUnlocked_) {
        transferResultLabel_->setText(tr("Wallet is locked — unlock wallet to continue."));
        return;
    }
    if (transferJournalStage_ == "submitting") {
        clearTransferJournal();
        transferSubmitting_ = false;
        transferBtn_->setText(tr("Send"));
        transferResultLabel_->setText(tr(
            "Previous uncertain attempt cleared — review before submitting again."));
        updateFundMovingUi();
        return;
    }
    if (transferJournalStage_ == "accepted") {
        clearTransferJournal();
        transferAddressEdit_->clear();
        transferAmountUnaEdit_->clear();
        transferAmountDinEdit_->clear();
        transferMemoEdit_->clear();
        transferResultLabel_->setText(tr("ready for a new private payment"));
        transferBtn_->setText(tr("Send"));
        return;
    }
    if (!rpc_ || !shieldedActive_ ||
        !ShieldedTransferPolicy::maySubmit(transferJournalStage_, transferSubmitting_)) return;
    const QString addr = transferAddressEdit_->text().trimmed();
    if (addr.isEmpty()) {
        transferResultLabel_->setText(tr("enter recipient address"));
        return;
    }
    const QString expectedHrp = hrpFromAddress(currentAddress_);
    if (expectedHrp == "unknown" || hrpFromAddress(addr) != expectedHrp) {
        transferResultLabel_->setText(tr("recipient is not a valid address for the active network"));
        return;
    }
    bool ok = false;
    qint64 amountUna = transferAmountUnaEdit_->text().toLongLong(&ok);
    if (!ok || amountUna <= 0) {
        transferResultLabel_->setText(tr("invalid amount_una"));
        return;
    }
    qint64 fee = 0;
    if (!transferFeeEdit_->text().trimmed().isEmpty()) {
        fee = transferFeeEdit_->text().toLongLong(&ok);
        if (!ok || fee <= 0) {
            transferResultLabel_->setText(tr("invalid fee"));
            return;
        }
    }
    const QString memo = transferMemoEdit_->text();
    const QString feeReview = fee > 0 ? QString::number(fee) + " una" : "Auto-sized by local prover";
    const auto answer = QMessageBox::question(
        this, tr("Review Private Payment"),
        QString("Recipient:\n%1\n\nAmount: %2\nNetwork fee: %3\n\n"
                "The wallet may select multiple shielded notes. Proving and submission "
                "are one operation and cannot be undone.")
            .arg(addr, MoneyDinFromUna(amountUna), feeReview),
        QMessageBox::Cancel | QMessageBox::Yes, QMessageBox::Cancel);
    if (answer != QMessageBox::Yes) return;
    if (!saveTransferJournal("authorized", addr, amountUna, memo)) {
        transferResultLabel_->setText(tr("could not persist authorization; nothing submitted"));
        return;
    }
    if (!saveTransferJournal("submitting", addr, amountUna, memo)) {
        transferResultLabel_->setText(tr("could not persist submission state; nothing submitted"));
        return;
    }
    QJsonObject p{
        {"amount_una", amountUna},
        {"address",    addr},
    };
    if (fee > 0) p.insert("fee_una", fee);
    if (!memo.isEmpty()) p.insert("memo", memo);
    setTransferSubmitting(true);
    rpc_->callNamed("wallet.transfer", p);
    transferResultLabel_->setText(tr("proving and submitting…"));
}

void ShieldedWidget::onUnshieldClicked() {
    // Defence in depth for the lockout above. Disabling the buttons is what a
    // user hits; this is what a future refactor hits if it wires another
    // trigger to this slot.
    if (!shieldedActive_) return;
    if (!walletUnlocked_) {
        unshieldResultLabel_->setText(tr("Wallet is locked — unlock wallet to continue."));
        return;
    }
    if (unshieldJournalStage_ == "submitting") {
        clearOperationJournal("unshield");
        unshieldSubmitting_ = false;
        unshieldBtn_->setText(tr("Unshield"));
        unshieldResultLabel_->setText(tr(
            "Previous uncertain attempt cleared — review before submitting again."));
        updateFundMovingUi();
        return;
    }
    if (unshieldJournalStage_ == "accepted") {
        clearOperationJournal("unshield");
        unshieldAmountEdit_->clear();
        unshieldResultLabel_->setText(tr("ready for a new unshield operation"));
        unshieldBtn_->setText(tr("Unshield"));
        return;
    }
    if (!rpc_ || !shieldedActive_ ||
        !ShieldedTransferPolicy::maySubmit(unshieldJournalStage_, unshieldSubmitting_)) return;
    qint64 amountUna = 0;
    if (!ShieldedTransferPolicy::parseDinToUna(unshieldAmountEdit_->text(), &amountUna)) {
        unshieldResultLabel_->setText(tr("invalid amount"));
        return;
    }
    qint64 fee = 0;
    bool ok = false;
    if (!unshieldFeeEdit_->text().trimmed().isEmpty()) {
        fee = unshieldFeeEdit_->text().toLongLong(&ok);
        if (!ok || fee <= 0) {
            unshieldResultLabel_->setText(tr("invalid fee"));
            return;
        }
    }
    const QString feeReview = fee > 0 ? QString::number(fee) + " una" : "Auto-sized by local prover";
    const auto answer = QMessageBox::question(
        this, tr("Review Unshield Operation"),
        QString("Minimum note requested: %1\nNetwork fee: %2\n\n"
                "The daemon spends the smallest confirmed note at least this large. "
                "The entire selected note, minus the fee, returns to a new Taproot "
                "address in this wallet. This cannot be undone.")
            .arg(MoneyDinFromUna(amountUna), feeReview),
        QMessageBox::Cancel | QMessageBox::Yes, QMessageBox::Cancel);
    if (answer != QMessageBox::Yes) return;
    if (!saveOperationJournal("unshield", "authorized", amountUna, fee) ||
        !saveOperationJournal("unshield", "submitting", amountUna, fee)) {
        unshieldResultLabel_->setText(tr("could not persist authorization; nothing submitted"));
        return;
    }
    setUnshieldSubmitting(true);
    QJsonObject params{{"amount_una", amountUna}};
    if (fee > 0) params.insert("fee_una", fee);
    rpc_->callNamed("wallet.unshield", params);
    unshieldResultLabel_->setText(tr("proving and submitting…"));
}

void ShieldedWidget::updateBalanceLabels(const QJsonValue& result) {
    if (!result.isObject()) return;
    const QJsonObject obj = result.toObject();
    qint64 una = obj.value("balance_una").toVariant().toLongLong();
    qint64 tree = obj.value("tree_size").toVariant().toLongLong();
    qint64 confirmed = obj.value("note_count").toVariant().toLongLong();
    qint64 pending = obj.value("pending_note_count").toVariant().toLongLong();
    balanceUnaLabel_->setText(QString::number(una));
    balanceDinLabel_->setText(MoneyDinFromUna(una));
    if (obj.contains("covenant_balance_una")) {
        const bool spendEnabled = ShieldedTransferPolicy::daemonAllowsSpending(obj);
        balanceDinLabel_->setText(MoneyDinFromUna(obj.value("ordinary_balance_una").toInteger()) +
            (spendEnabled ? " available for ordinary payments\n" : " recorded, currently not spendable\n") +
            MoneyDinFromUna(obj.value("covenant_balance_una").toInteger()) +
            (spendEnabled ? " in covenants" : " recorded in covenants, currently not spendable"));
    }
    treeSizeLabel_->setText(QString::number(tree));
    noteCountLabel_->setText(QString::number(confirmed));
    if (pendingNoteCountLabel_) {
        pendingNoteCountLabel_->setText(QString::number(pending));
    }
    holdsNotes_ = una > 0 || confirmed > 0 || pending > 0;
    applyRetiredMode();
}

void ShieldedWidget::applyRetiredMode() {
    if (fundMovingSurface_) fundMovingSurface_->setVisible(!retired_);
    if (receiveBox_) receiveBox_->setVisible(!retired_);
    updateFundMovingUi();
    if (!retiredKnown_) return;
    const bool visible = !retired_ || holdsNotes_;
    const QString label = retired_
        ? QString("Retired pool (before H%1)").arg(retiredAtHeight_)
        : QString("Legacy pool");
    if (int(visible) == lastVisibility_ && label == lastLabel_) return;
    lastVisibility_ = int(visible);
    lastLabel_ = label;
    Q_EMIT retiredPoolVisibilityChanged(visible, label);
}

void ShieldedWidget::updateReceiveAddress(const QJsonValue& result) {
    if (!result.isObject()) return;
    const QJsonObject obj = result.toObject();
    currentAddress_ = obj.value("address").toString();
    const qint64 j = obj.value("j").toVariant().toLongLong();
    addressLabel_->setText(
        currentAddress_.isEmpty()
            ? QString("(unavailable)")
            : QString("[account=0  j=%1]\n%2").arg(j).arg(currentAddress_));
    if (!currentAddress_.isEmpty()) {
        recordIssuedAddress(static_cast<uint64_t>(j), currentAddress_);
    }
    applyActiveHrp();

}

void ShieldedWidget::onRpcResult(const QString& method, const QJsonValue& result) {
    if (rpcUnavailable_) {
        // Startup commonly races the embedded daemon. Replace that transient
        // placeholder once RPC is live; after a real disconnect, retain prior
        // activity and add a recovery marker instead.
        if (!rpcEverConnected_ && activityLog_) {
            activityLog_->clear();
        }
        appendLog(activityLog_, "[status] daemon RPC connected");
        rpcUnavailable_ = false;
    }
    rpcEverConnected_ = true;

    if (method == "wallet.getbalance" && result.isObject()) {
        const auto obj = result.toObject();
        if (!walletScope_.isEmpty() && obj.value("walletname").toString() == walletScope_) {
            const bool unavailable =
                obj.value("send_scope").toString() == "transparent_native_v3" ||
                obj.value("wallet_scope").toString() == "legacy_transparent_only" ||
                obj.value("send_unavailable_code").toString() == "wallet_native_send_unavailable_on_v3";
            if (unavailable && !legacyWalletStateUnavailable_) {
                legacyWalletStateUnavailable_ = true;
                appendLog(activityLog_, "[status] retired pool history is unavailable for this wallet on this node");
                applyRetiredMode();
            }
        }
        return;
    }

    if (method == "getblockcount") {
        // Auto-refresh path: refresh() if tip advanced.
        const qint64 tip = result.toVariant().toLongLong();
        if (lastSeenTip_ < 0) {
            lastSeenTip_ = tip;
        } else if (tip > lastSeenTip_) {
            lastSeenTip_ = tip;
            refresh();
        }
        return;
    }

    // Some daemon RPCs wrap server-side errors in `result.error` instead of
    // a JSON-RPC error envelope. Detect both shapes.
    QString innerError;
    if (result.isObject()) {
        const auto obj = result.toObject();
        if (obj.contains("error") && !obj.value("error").isNull()) {
            innerError = obj.value("error").toString();
        }
    }
    if (!innerError.isEmpty() &&
        (method == "wallet.transfer" || method == "wallet.shield" ||
         method == "wallet.unshield") &&
        ShieldedTransferPolicy::isWalletLockedError(innerError)) {
        rejectFundMovingRequestForLockedWallet(method);
        return;
    }

    if (method == "orchard.getactivationstatus") {
        if (innerError.isEmpty() && result.isObject()) {
            const auto obj = result.toObject();
            // Regtest keeps the full legacy workflow for developer tests.
            retired_ = obj.value("network").toString() != "regtest" &&
                obj.value("rule_active_for_next_block").toBool();
            retiredAtHeight_ = obj.value("activation_height").toVariant().toLongLong();
            retiredKnown_ = true;
            applyRetiredMode();
        }
        return;
    }

    if (method == "wallet.listshielded") {
        if (innerError.isEmpty()) updateNotesTable(result);
        return;
    }

    if (method == "wallet.shieldedbalance") {
        const auto status = result.toObject();
        const bool allowed = ShieldedTransferPolicy::daemonAllowsSpending(status);
        setActiveBanner(allowed, innerError.isEmpty()
            ? status.value("spend_disabled_reason").toString("Daemon has not enabled private payments")
            : innerError);
        if (innerError.isEmpty()) updateBalanceLabels(result);
        return;
    }
    if (method == "wallet.getshieldedaddress") {
        if (innerError.isEmpty()) updateReceiveAddress(result);
        else appendLog(activityLog_, "[error] getshieldedaddress: " + innerError);
        return;
    }
    if (method == "wallet.shield") {
        setShieldSubmitting(false);
        if (!innerError.isEmpty()) {
            const QSettings s;
            const QString base = "shielded/operationJournal/" + settingsWalletScope() + "/shield";
            saveOperationJournal("shield", "rejected",
                                 s.value(base + "/amountUna").toLongLong(),
                                 s.value(base + "/feeUna").toLongLong());
            shieldResultLabel_->setText("rejected: " + innerError);
            appendLog(activityLog_, "[shield] rejected: " + innerError);
        } else {
            QString txid = result.toObject().value("txid").toString();
            const QSettings s;
            const QString base = "shielded/operationJournal/" + settingsWalletScope() + "/shield";
            saveOperationJournal("shield", "accepted",
                                 s.value(base + "/amountUna").toLongLong(),
                                 s.value(base + "/feeUna").toLongLong(), txid);
            shieldBtn_->setText(tr("New Shield Operation"));
            shieldResultLabel_->setText("ok — txid " + txid.left(16) + "…");
            appendLog(activityLog_, "[shield] " + txid);
            refresh();
        }
        return;
    }
    if (method == "wallet.transfer") {
        setTransferSubmitting(false);
        if (!innerError.isEmpty()) {
            const QSettings s;
            const QString base = "shielded/transferJournal/" + settingsWalletScope();
            saveTransferJournal("rejected", s.value(base + "/address").toString(),
                                s.value(base + "/amountUna").toLongLong(),
                                s.value(base + "/memo").toString());
            transferResultLabel_->setText("rejected: " + innerError);
            appendLog(activityLog_, "[transfer] rejected: " + innerError);
        } else {
            const auto obj = result.toObject();
            const QString txid = obj.value("txid").toString();
            const QString wave = obj.value("wave").toString();
            const qint64 fee = obj.value("fee_una").toVariant().toLongLong();
            const QSettings s;
            const QString base = "shielded/transferJournal/" + settingsWalletScope();
            saveTransferJournal("accepted", s.value(base + "/address").toString(),
                                s.value(base + "/amountUna").toLongLong(),
                                s.value(base + "/memo").toString(), txid, fee);
            transferResultLabel_->setText(QString("ok (wave=%1) — txid %2…")
                                             .arg(wave).arg(txid.left(16)));
            appendLog(activityLog_, QString("[transfer/%1] %2").arg(wave).arg(txid));
            refresh();
        }
        return;
    }
    if (method == "wallet.unshield") {
        setUnshieldSubmitting(false);
        if (!innerError.isEmpty()) {
            const QSettings s;
            const QString base = "shielded/operationJournal/" + settingsWalletScope() + "/unshield";
            saveOperationJournal("unshield", "rejected",
                                 s.value(base + "/amountUna").toLongLong(),
                                 s.value(base + "/feeUna").toLongLong());
            unshieldResultLabel_->setText("rejected: " + innerError);
            appendLog(activityLog_, "[unshield] rejected: " + innerError);
        } else {
            const auto obj = result.toObject();
            const QString txid = obj.value("txid").toString();
            const QSettings s;
            const QString base = "shielded/operationJournal/" + settingsWalletScope() + "/unshield";
            saveOperationJournal("unshield", "accepted",
                                 s.value(base + "/amountUna").toLongLong(),
                                 s.value(base + "/feeUna").toLongLong(), txid);
            unshieldBtn_->setText(tr("New Unshield Operation"));
            const QString recipient = obj.value("recipient_address").toString();
            const qint64 recipientUna = obj.value("recipient_una").toVariant().toLongLong();
            const QString amountText = MoneyDinFromUna(recipientUna);
            unshieldResultLabel_->setText("ok - " + amountText + " - txid " + txid.left(16) + "...");
            if (unshieldAddressLabel_) {
                unshieldAddressLabel_->setText("To: " + recipient);
            }
            appendLog(activityLog_, "[unshield] " + amountText + " to " + recipient + " txid=" + txid);
            refresh();
        }
        return;
    }
}

void ShieldedWidget::onRpcError(const QString& method, int code, const QString& message) {
    // RpcClient is shared by the whole window. Never surface failures from
    // unrelated wallet panels in Shielded activity.
    if (!isShieldedWidgetRpc(method)) {
        return;
    }
    if (code == -32603 && message.contains("wallet index v3", Qt::CaseInsensitive) &&
        (method == "wallet.shieldedbalance" || method == "wallet.listshielded" ||
         method == "wallet.getshieldedaddress")) {
        if (!legacyWalletStateUnavailable_) {
            legacyWalletStateUnavailable_ = true;
            appendLog(activityLog_, "[status] retired pool history is unavailable for this wallet on this node");
            applyRetiredMode();
        }
        return;
    }
    if (message.contains("Connection refused", Qt::CaseInsensitive)) {
        if (!rpcUnavailable_) {
            if (!rpcEverConnected_ && activityLog_) {
                activityLog_->clear();
                appendLog(activityLog_, "[status] waiting for embedded daemon RPC...");
            } else {
                appendLog(activityLog_, "[status] daemon RPC temporarily unavailable");
            }
        }
        rpcUnavailable_ = true;
        return;
    }
    if (method == "wallet.shieldedbalance" && message.contains("shielded_not_active",
                                                              Qt::CaseInsensitive)) {
        setActiveBanner(false, "daemon: " + message);
        return;
    }
    if (method.startsWith("wallet.")) {
        appendLog(activityLog_,
                  QString("[rpc-error] %1: code=%2 %3").arg(method).arg(code).arg(message));
    }
    if ((method == "wallet.transfer" || method == "wallet.shield" ||
         method == "wallet.unshield") &&
        ShieldedTransferPolicy::isWalletLockedError(message)) {
        rejectFundMovingRequestForLockedWallet(method);
        return;
    }
    if (method == "wallet.transfer") {
        // Transport-level errors are ambiguous: the daemon may have accepted
        // the transaction before the response was lost. Keep `submitting`
        // durable and refuse an automatic or click-driven retry.
        setTransferSubmitting(true);
        transferResultLabel_->setText(tr(
            "outcome uncertain — refresh notes and transaction history before retrying"));
    }
    if (method == "wallet.shield") {
        setShieldSubmitting(true);
        shieldResultLabel_->setText(tr(
            "outcome uncertain — inspect transaction history before starting another shield"));
    }
    if (method == "wallet.unshield") {
        setUnshieldSubmitting(true);
        unshieldResultLabel_->setText(tr(
            "outcome uncertain — inspect notes and transaction history before retrying"));
    }
}

void ShieldedWidget::rejectFundMovingRequestForLockedWallet(const QString& method) {
    const QString guidance = "Wallet is locked — unlock wallet to continue.";
    const QSettings s;

    if (method == "wallet.transfer") {
        const QString base = "shielded/transferJournal/" + settingsWalletScope();
        setTransferSubmitting(false);
        saveTransferJournal("rejected", s.value(base + "/address").toString(),
                            s.value(base + "/amountUna").toLongLong(),
                            s.value(base + "/memo").toString(), {},
                            s.value(base + "/feeUna").toLongLong());
        transferBtn_->setText(tr("Review and Retry"));
        transferResultLabel_->setText(guidance);
    } else {
        const QString operation = method == "wallet.shield" ? "shield" : "unshield";
        const QString base = "shielded/operationJournal/" + settingsWalletScope() + "/" + operation;
        if (operation == "shield") setShieldSubmitting(false);
        else setUnshieldSubmitting(false);
        saveOperationJournal(operation, "rejected",
                             s.value(base + "/amountUna").toLongLong(),
                             s.value(base + "/feeUna").toLongLong());
        QPushButton* button = operation == "shield" ? shieldBtn_ : unshieldBtn_;
        QLabel* result = operation == "shield" ? shieldResultLabel_ : unshieldResultLabel_;
        button->setText(tr("Review and Retry"));
        result->setText(guidance);
    }

    walletUnlocked_ = false;
    updateFundMovingUi();
}

void ShieldedWidget::setTransferSubmitting(bool submitting) {
    transferSubmitting_ = submitting;
    if (transferBtn_) {
        transferBtn_->setEnabled(shieldedActive_ && walletUnlocked_ && !submitting);
        if (submitting) transferBtn_->setText(tr("Proving and submitting…"));
    }
}

bool ShieldedWidget::saveTransferJournal(const QString& stage, const QString& address,
                                         qint64 amountUna, const QString& memo,
                                         const QString& txid, qint64 feeUna) {
    QSettings s;
    const QString base = "shielded/transferJournal/" + settingsWalletScope();
    s.setValue(base + "/stage", stage);
    s.setValue(base + "/address", address);
    s.setValue(base + "/amountUna", amountUna);
    s.setValue(base + "/memo", memo);
    s.setValue(base + "/txid", txid);
    s.setValue(base + "/feeUna", feeUna);
    s.setValue(base + "/updatedAt", QDateTime::currentDateTimeUtc());
    s.sync();
    transferJournalStage_ = stage;
    if (transferBtn_) {
        if (stage == "rejected") transferBtn_->setText(tr("Review and Retry"));
        else if (stage == "accepted") transferBtn_->setText(tr("New Private Payment"));
    }
    return s.status() == QSettings::NoError && s.value(base + "/stage").toString() == stage;
}

void ShieldedWidget::clearTransferJournal() {
    QSettings s;
    s.remove("shielded/transferJournal/" + settingsWalletScope());
    s.sync();
    transferJournalStage_.clear();
}

void ShieldedWidget::loadTransferJournal() {
    QSettings s;
    const QString base = "shielded/transferJournal/" + settingsWalletScope();
    transferJournalStage_ = s.value(base + "/stage").toString();
    if (transferJournalStage_.isEmpty()) return;
    transferAddressEdit_->setText(s.value(base + "/address").toString());
    transferAmountUnaEdit_->setText(QString::number(s.value(base + "/amountUna").toLongLong()));
    transferMemoEdit_->setText(s.value(base + "/memo").toString());
    if (transferJournalStage_ == "submitting") {
        transferSubmitting_ = false;
        transferBtn_->setText(tr("Review Outcome"));
        transferResultLabel_->setText(tr(
            "Previous outcome is uncertain — inspect notes and transaction history, then click "
            "Review Outcome to clear this warning. Nothing will be sent by that click."));
    } else if (transferJournalStage_ == "rejected") {
        transferBtn_->setText(tr("Review and Retry"));
        transferResultLabel_->setText(tr("previous private payment was rejected; review before explicit retry"));
    } else if (transferJournalStage_ == "accepted") {
        transferBtn_->setText(tr("New Private Payment"));
        transferResultLabel_->setText("accepted — txid " + s.value(base + "/txid").toString());
    }
}

void ShieldedWidget::setShieldSubmitting(bool submitting) {
    shieldSubmitting_ = submitting;
    if (!shieldBtn_) return;
    shieldBtn_->setEnabled(shieldedActive_ && walletUnlocked_ && !submitting);
    if (submitting) shieldBtn_->setText(tr("Proving and submitting…"));
}

void ShieldedWidget::setUnshieldSubmitting(bool submitting) {
    unshieldSubmitting_ = submitting;
    if (!unshieldBtn_) return;
    unshieldBtn_->setEnabled(shieldedActive_ && walletUnlocked_ && !submitting);
    if (submitting) unshieldBtn_->setText(tr("Proving and submitting…"));
}

bool ShieldedWidget::saveOperationJournal(const QString& operation,
                                          const QString& stage,
                                          qint64 amountUna, qint64 feeUna,
                                          const QString& txid) {
    QSettings s;
    const QString base = "shielded/operationJournal/" + settingsWalletScope() + "/" + operation;
    s.setValue(base + "/stage", stage);
    s.setValue(base + "/amountUna", amountUna);
    s.setValue(base + "/feeUna", feeUna);
    s.setValue(base + "/txid", txid);
    s.setValue(base + "/updatedAt", QDateTime::currentDateTimeUtc());
    s.sync();
    if (operation == "shield") shieldJournalStage_ = stage;
    if (operation == "unshield") unshieldJournalStage_ = stage;
    return s.status() == QSettings::NoError && s.value(base + "/stage").toString() == stage;
}

void ShieldedWidget::clearOperationJournal(const QString& operation) {
    QSettings s;
    s.remove("shielded/operationJournal/" + settingsWalletScope() + "/" + operation);
    s.sync();
    if (operation == "shield") shieldJournalStage_.clear();
    if (operation == "unshield") unshieldJournalStage_.clear();
}

void ShieldedWidget::loadOperationJournals() {
    const QSettings s;
    const QString root = "shielded/operationJournal/" + settingsWalletScope() + "/";
    shieldJournalStage_ = s.value(root + "shield/stage").toString();
    unshieldJournalStage_ = s.value(root + "unshield/stage").toString();

    const auto restore = [&](const QString& operation, const QString& stage,
                             QLineEdit* amountEdit, QLineEdit* feeEdit, QPushButton* button,
                             QLabel* resultLabel) {
        if (stage.isEmpty()) return;
        const QString base = root + operation + "/";
        const qint64 amountUna = s.value(base + "amountUna").toLongLong();
        if (amountEdit && amountUna > 0) {
            amountEdit->setText(MoneyDinFromUna(amountUna).chopped(4));
        }
        const qint64 feeUna = s.value(base + "feeUna").toLongLong();
        if (feeEdit) feeEdit->setText(feeUna > 0 ? QString::number(feeUna) : QString());
        if (stage == "submitting") {
            if (button) button->setText(tr("Review Outcome"));
            if (resultLabel) resultLabel->setText(tr(
                "Previous outcome is uncertain — inspect notes and transaction history, then click "
                "Review Outcome to clear this warning. Nothing will be sent by that click."));
        } else if (stage == "rejected") {
            if (button) button->setText(tr("Review and Retry"));
            if (resultLabel) resultLabel->setText(tr("previous operation was rejected; review before retrying"));
        } else if (stage == "accepted") {
            if (button) button->setText(operation == "shield"
                                           ? "New Shield Operation"
                                           : "New Unshield Operation");
            if (resultLabel) resultLabel->setText(
                "accepted — txid " + s.value(base + "txid").toString());
        }
    };
    restore("shield", shieldJournalStage_, shieldAmountEdit_, shieldFeeEdit_,
            shieldBtn_, shieldResultLabel_);
    restore("unshield", unshieldJournalStage_, unshieldAmountEdit_, unshieldFeeEdit_,
            unshieldBtn_, unshieldResultLabel_);
    // A restarted client cannot prove the outcome, but it must not trap the
    // operator forever. The first explicit click only clears this durable
    // guard; a separate click and confirmation are required to submit again.
    shieldSubmitting_ = false;
    unshieldSubmitting_ = false;
}
