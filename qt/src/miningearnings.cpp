// Copyright (c) 2026 The Dinero Developers
// Distributed under the MIT software license, see the accompanying file COPYING.
#include "mainwindow.h"
#include "rpcclient.h"
#include "connection_manager.h"

#include <QButtonGroup>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDialog>
#include <QFileDialog>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QSettings>
#include <QTableWidget>
#include <QVBoxLayout>

namespace {
constexpr auto kBlockSources = "mining/blockSources";
}

QString MainWindow::earningsAddress() const {
    return edtMiningAddress_ ? edtMiningAddress_->text().trimmed() : QString{};
}

QString MainWindow::earningsLabelKey(const QString& txid) const {
    // Do not put addresses, wallet names or transaction IDs in preference keys.
    const QStringList fields{rpc_->datadir(), detectedChain_, currentWalletName_, earningsAddress(), txid};
    const auto digest = QCryptographicHash::hash(fields.join(QChar::Null).toUtf8(), QCryptographicHash::Sha256);
    return QStringLiteral("mining/rewardLabels/") + QString::fromLatin1(digest.toHex());
}

void MainWindow::rememberMiningBlock(int height, const QString& hash, RewardOrigin origin) {
    if (!miningBlockSources_.remember(height, hash, origin)) return;
    QSettings().setValue(kBlockSources, miningBlockSources_.save());
    // The wallet result can race the worker's log.
    for (const auto& payout : std::as_const(miningPayouts_)) {
        if (payout.height == height) {
            refreshMiningEarnings();
            return;
        }
    }
}

bool MainWindow::importPoolBlocks(const QByteArray& bytes) {
    if (!miningBlockSources_.importPoolBlocks(bytes)) return false;
    QSettings().setValue(kBlockSources, miningBlockSources_.save());
    refreshMiningEarnings();
    return true;
}

void MainWindow::resetMiningEarnings() {
    miningHistoryReady_ = false;
    miningHistory_ = {};
    verifiedMiningBlocks_.clear();
    refreshMiningEarnings();
}

void MainWindow::refreshMiningEarnings() {
    // An old RPC reply can never complete a check for a new wallet, history
    // snapshot, or address. Only look up heights with recorded evidence.
    payoutCheckAlias_.clear();
    pendingPayoutChecks_.clear();
    miningPayouts_.clear();
    if (miningHistoryReady_ && !walletSwitchInFlight_ && rpc_) {
        miningPayouts_ = confirmedMiningPayouts(miningHistory_, earningsAddress());
        QSettings settings;
        for (int i = miningPayouts_.size() - 1; i >= 0; --i) {
            auto& p = miningPayouts_[i];
            const auto label = settings.value(earningsLabelKey(p.txid)).toString();
            if (label == "pool" || label == "solo") {
                p.origin = label == "pool" ? RewardOrigin::Pool : RewardOrigin::Solo;
                p.manual = true;
            } else if (miningBlockSources_.hasHeight(p.height)) {
                const auto block = verifiedMiningBlocks_.value(p.txid);
                p.origin = miningBlockSources_.lookup(p.height, block);
                if (block.isEmpty()) pendingPayoutChecks_.append(i);
            }
        }
    }
    publishMiningEarnings();
    checkNextPayout();
}

void MainWindow::checkNextPayout() {
    if (pendingPayoutChecks_.isEmpty() || !rpc_ || walletSwitchInFlight_ || shuttingDown_) return;
    const auto& payout = miningPayouts_.at(pendingPayoutChecks_.last());
    payoutBlockHash_.clear();
    payoutCheckAlias_ = QStringLiteral("mining.payout:%1").arg(++payoutCheckSerial_);
    rpc_->callAs("blockchain.getblockhash", {payout.height}, payoutCheckAlias_);
}

void MainWindow::handlePayoutCheck(const QString& method, const QJsonValue& result) {
    if (method != payoutCheckAlias_ || pendingPayoutChecks_.isEmpty() ||
        !rpc_ || walletSwitchInFlight_ || shuttingDown_) return;
    auto& payout = miningPayouts_[pendingPayoutChecks_.last()];
    if (payoutBlockHash_.isEmpty()) {
        const auto hash = result.toString().toLower();
        if (miningBlockSources_.lookup(payout.height, hash) != RewardOrigin::Unclassified) {
            payoutBlockHash_ = hash;
            payoutCheckAlias_ = QStringLiteral("mining.payout:%1").arg(++payoutCheckSerial_);
            rpc_->callAs("blockchain.getblock", {hash, 1}, payoutCheckAlias_);
            return;
        }
    } else {
        const auto block = result.toObject();
        const auto transactions = block.value("tx").toArray();
        if (block.value("height").toInt() == payout.height &&
            block.value("hash").toString().toLower() == payoutBlockHash_ &&
            !transactions.isEmpty() && transactions.first().toString().toLower() == payout.txid) {
            payout.origin = miningBlockSources_.lookup(payout.height, payoutBlockHash_);
            verifiedMiningBlocks_.insert(payout.txid, payoutBlockHash_);
        }
    }
    payoutCheckAlias_.clear();
    pendingPayoutChecks_.removeLast();
    // Batch table redraws when an imported journal contains many blocks.
    if (pendingPayoutChecks_.size() % 20 == 0) publishMiningEarnings();
    checkNextPayout();
}

void MainWindow::showMiningEarnings() {
    if (earningsAddress().isEmpty()) return;
    auto* dialog = new QDialog(this);
    dialog->setObjectName("miningEarningsDialog");
    dialog->setWindowTitle(tr("My mining rewards"));
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setStyleSheet(QStringLiteral(R"(
      QDialog#miningEarningsDialog { background: #171c22; }
      QLabel { background: transparent; color: #b8c7d5; border: none; }
      QPushButton { background: #28323c; border: 1px solid #3d4a57; border-radius: 6px;
                    color: #dae4ed; font-weight: 600; padding: 5px 12px; }
      QPushButton:disabled { color: #82909f; background: #20262e; border-color: #303b45; }
      QPushButton:hover:enabled, QPushButton:focus { border-color: #f3af68; }
      QTableWidget { background: #1c222a; alternate-background-color: #1f2730;
        border: 1px solid #34424e; color: #d7e1eb; selection-background-color: #364654;
        selection-color: #ffffff; border-radius: 7px; }
      QHeaderView::section { background: #252e38; color: #aebfce; padding: 6px; border: none; }
      QTableWidget::item { padding: 4px 6px; }
    )"));
    auto* layout = new QVBoxLayout(dialog);
    layout->setContentsMargins(18, 16, 18, 16);
    layout->setSpacing(12);
    auto* heading = new QHBoxLayout;
    auto* title = new QLabel(tr("My mining rewards"));
    title->setStyleSheet("font-size: 18px; font-weight: 700; color: #eef3f7;");
    heading->addWidget(title);
    heading->addStretch();
    auto* address = new QLabel;
    address->setTextFormat(Qt::PlainText);
    address->setLayoutDirection(Qt::LeftToRight);
    address->setTextInteractionFlags(Qt::TextSelectableByMouse);
    heading->addWidget(address);
    layout->addLayout(heading);

    auto* tabs = new QHBoxLayout;
    tabs->setSpacing(10);
    auto* group = new QButtonGroup(dialog);
    const QStringList names{tr("Pool"), tr("Solo"), tr("Unclassified")};
    const QStringList hues{"#75e0bf", "#ffb76d", "#b9c9db"};
    const QStringList fills{"#1c3432", "#372d25", "#2b3540"};
    QList<QLabel*> values;
    for (int i = 0; i < names.size(); ++i) {
        auto* tab = new QPushButton;
        tab->setCheckable(true);
        tab->setAutoDefault(false);
        tab->setCursor(Qt::PointingHandCursor);
        tab->setObjectName(QStringLiteral("rewardSource%1").arg(i));
        tab->setStyleSheet(QStringLiteral(
            "QPushButton { background: #202832; border: 1px solid #364451; border-radius: 9px; padding: 0; }"
            "QPushButton:hover, QPushButton:focus {border-color: %1;}"
            "QPushButton:checked {background: %2; border-color: %1;}").arg(hues[i], fills[i]));
        auto* stack = new QVBoxLayout(tab);
        stack->setContentsMargins(14, 10, 12, 10);
        stack->setSpacing(3);
        auto* name = new QLabel(names[i]);
        name->setAttribute(Qt::WA_TransparentForMouseEvents);
        name->setStyleSheet("font-weight: 600; font-size: 13px;");
        auto* value = new QLabel;
        value->setAttribute(Qt::WA_TransparentForMouseEvents);
        value->setStyleSheet(QStringLiteral("font-size: 21px; font-weight: 700; color: %1;").arg(hues[i]));
        stack->addWidget(name);
        stack->addWidget(value);
        values << value;
        tab->setMinimumHeight(74);
        tab->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
        group->addButton(tab, i);
        tabs->addWidget(tab, 1);
    }
    group->button(int(RewardOrigin::Pool))->setChecked(true);
    layout->addLayout(tabs);

    auto* summary = new QLabel;
    summary->setObjectName("earningsSummary");
    summary->setWordWrap(true);
    summary->setToolTip(tr("Each mining reward becomes available after 100 confirmations."));
    layout->addWidget(summary);
    auto* table = new QTableWidget(0, 6);
    table->setObjectName("miningPayouts");
    table->setHorizontalHeaderLabels({tr("Date"), tr("Height"), tr("Transaction"), tr("Type"),
                                     tr("Confirmations"), tr("Amount")});
    table->setAlternatingRowColors(true);
    table->setShowGrid(false);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setSelectionMode(QAbstractItemView::ExtendedSelection);
    table->verticalHeader()->hide();
    table->verticalHeader()->setDefaultSectionSize(33);
    table->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    table->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
    table->horizontalHeader()->setMinimumSectionSize(88);
    table->setMinimumHeight(146);
    layout->addWidget(table, 1);
    auto* help = new QLabel;
    help->setWordWrap(true);
    help->setStyleSheet("color: #a5b6c7; font-size: 12px;");
    layout->addWidget(help);
    auto* actions = new QHBoxLayout;
    actions->setSpacing(7);
    actions->addWidget(new QLabel(tr("Label as")));
    auto addButton = [&](const QString& caption, const QString& id) {
        auto* button = new QPushButton(caption);
        button->setObjectName(id);
        button->setAutoDefault(false);
        actions->addWidget(button);
        return button;
    };
    auto* pool = addButton(tr("Pool"), "labelPool");
    auto* solo = addButton(tr("Solo"), "labelSolo");
    auto* reset = addButton(tr("Clear label"), "clearRewardLabel");
    actions->addStretch();
    auto* importButton = addButton(tr("Import pool blocks…"), "importPoolBlocks");
    importButton->setToolTip(QStringLiteral("SV2   /api/blocks   ·   JSON / JSONL"));
    auto* close = addButton(tr("Close"), "closeEarnings");
    layout->addLayout(actions);
    connect(close, &QPushButton::clicked, dialog, &QDialog::accept);

    const auto selectionChanged = [=, this] {
        const auto rows = table->selectionModel()->selectedRows(2);
        bool editable = !rows.isEmpty() && pendingPayoutChecks_.isEmpty();
        bool manual = editable;
        for (const auto& row : rows) {
            editable &= row.data(Qt::UserRole + 1).toBool();
            manual &= row.data(Qt::UserRole + 2).toBool();
        }
        pool->setEnabled(editable && group->checkedId() != int(RewardOrigin::Pool));
        solo->setEnabled(editable && group->checkedId() != int(RewardOrigin::Solo));
        reset->setEnabled(manual);
    };
    connect(table, &QTableWidget::itemSelectionChanged, dialog, selectionChanged);
    const auto redraw = [=, this] {
        const auto addr = earningsAddress();
        address->setText(addr.size() <= 36 ? addr : addr.left(17) + "…" + addr.right(12));
        address->setToolTip(addr);
        const int active = group->checkedId();
        const auto now = QDateTime::currentSecsSinceEpoch();
        qint64 totals[3] = {}, day = 0, maturing = 0;
        table->setUpdatesEnabled(false);
        table->setRowCount(0);
        for (const auto& p : std::as_const(miningPayouts_)) {
            const int origin = int(p.origin);
            totals[origin] += p.una;
            if (origin != active) continue;
            if (p.time > 0 && now - p.time <= 86400) day += p.una;
            if (p.confirmations < kMiningRewardMaturity) maturing += p.una;
            const int row = table->rowCount();
            table->insertRow(row);
            auto set = [&](int col, const QString& v) {
                auto* item = new QTableWidgetItem(v);
                if (col == 5) item->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
                table->setItem(row, col, item);
                return item;
            };
            set(0, p.time > 0 ? QDateTime::fromSecsSinceEpoch(p.time).toString("yyyy-MM-dd  HH:mm") : "—");
            set(1, QString::number(p.height));
            auto* id = set(2, p.txid.left(10) + "…" + p.txid.right(8));
            id->setToolTip(p.txid);
            id->setData(Qt::UserRole, p.txid);
            id->setData(Qt::UserRole + 1, p.manual || p.origin == RewardOrigin::Unclassified);
            id->setData(Qt::UserRole + 2, p.manual);
            set(3, p.manual ? tr("Manual") : p.origin == RewardOrigin::Unclassified ? "—" : tr("Block"));
            set(4, QString::number(p.confirmations))->setForeground(
                p.confirmations < kMiningRewardMaturity ? QColor("#ffc47e") : QColor("#adbfcd"));
            set(5, formatDinAmount(p.una))->setForeground(QColor(hues[origin]));
        }
        table->setUpdatesEnabled(true);
        const bool ready = miningHistoryReady_ && !walletSwitchInFlight_ && !addr.isEmpty();
        const bool checking = !pendingPayoutChecks_.isEmpty();
        for (int i = 0; i < values.size(); ++i) {
            const QString amount = ready && !checking && totals[i] ? formatDinAmount(totals[i]) : "—";
            values[i]->setText(amount);
            group->button(i)->setAccessibleName(names[i] + "  " + amount);
        }
        if (!ready) summary->setText(tr("Awaiting wallet"));
        else if (checking) summary->setText(tr("Checking blocks…"));
        else if (!table->rowCount()) summary->setText(names[active] + "   ·   " + tr("Blocks:") + "  0");
        else {
            const auto count = QString::number(table->rowCount());
            summary->setText(names[active] + "   ·   " + tr("Blocks:") + "  " + count +
                "      /      24h   " + formatDinAmount(day) +
                "      /      " + tr("Maturing rewards") + "   " + formatDinAmount(maturing));
        }
        help->setText(tr("Only confirmed rewards for this address are shown. Import a trusted pool block list or label unclassified rewards.") +
            (miningHistory_.size() >= kMiningRewardsPage ? " " + tr("Limited to the latest %1 wallet rewards.").arg(kMiningRewardsPage) : QString{}));
        selectionChanged();
    };
    connect(group, &QButtonGroup::idClicked, dialog, redraw);
    connect(this, &MainWindow::miningEarningsChanged, dialog, redraw);
    const auto label = [=, this](const QString& source) {
        if (walletSwitchInFlight_ || !miningHistoryReady_ || !pendingPayoutChecks_.isEmpty()) return;
        QSettings settings;
        for (const auto& row : table->selectionModel()->selectedRows(2)) {
            if (!row.data(Qt::UserRole + 1).toBool()) continue;
            const auto key = earningsLabelKey(row.data(Qt::UserRole).toString());
            if (source.isEmpty()) settings.remove(key);
            else settings.setValue(key, source);
        }
        refreshMiningEarnings();
    };
    connect(pool, &QPushButton::clicked, dialog, [label]{ label("pool"); });
    connect(solo, &QPushButton::clicked, dialog, [label]{ label("solo"); });
    connect(reset, &QPushButton::clicked, dialog, [label]{ label({}); });
    connect(importButton, &QPushButton::clicked, dialog, [this, dialog] {
        const auto path = QFileDialog::getOpenFileName(dialog, tr("Import pool blocks…"), {},
                                                       "SV2 (*.json *.jsonl *.ndjson)");
        if (path.isEmpty()) return;
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly) || !importPoolBlocks(file.read(4 * 1024 * 1024 + 1)))
            QMessageBox::warning(dialog, tr("My mining rewards"), tr("No valid pool blocks found."));
    });
    redraw();
    dialog->resize(804, 474);
    dialog->open();
    if (connectionMgr_ && connectionMgr_->isConnected()) requestMiningRewards(true);
}
