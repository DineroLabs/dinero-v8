// Copyright (c) 2026 Dinero Labs.

#include "poolpanel.h"

#include "poolcockpit.h"
#include "poolcontract.h"
#include "poolearnings.h"
#include "poolshare.h"
#include "rpcclient.h"

#include <QCheckBox>
#include <QComboBox>
#include <QFormLayout>
#include <QCryptographicHash>
#include <QDateTime>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocale>
#include <QMessageBox>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QSettings>
#include <QTimer>
#include <QUrl>
#include <QUuid>

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <QVBoxLayout>

namespace {

constexpr qint64 kUnaPerDin = 100000000;
/// `blockchain.getaddresshistory` caps at 200 entries. Asking for the cap
/// makes a truncated answer detectable: a reply holding exactly this many
/// entries may have older ones behind it.
constexpr int kEarningsHistoryPage = 200;
/// Paging guard. DineroSJ's fee address takes 41 pages; 200 pages covers
/// 40,000 receipts and stops a malformed reply from looping forever.
constexpr int kEarningsMaxPages = 200;
/// Marks which request a reply belongs to. One QNetworkAccessManager serves
/// both the status GET and the payout POST, and `finished` fires for both.
constexpr QNetworkRequest::Attribute kKindAttr = QNetworkRequest::User;
constexpr int kKindStatus = 0;
constexpr int kKindPayout = 1;
constexpr int kKindFee = 2;

std::optional<qint64> strictInt(const QJsonValue& v) {
    if (v.isDouble()) {
        const double number = v.toDouble();
        constexpr double kQint64UpperExclusive = 9223372036854775808.0;
        if (!std::isfinite(number) ||
            number < static_cast<double>(std::numeric_limits<qint64>::min()) ||
            number >= kQint64UpperExclusive) {
            return std::nullopt;
        }
        const qint64 integer = static_cast<qint64>(number);
        if (static_cast<double>(integer) == number) {
            return integer;
        }
    }
    if (v.isString()) {
        bool ok = false;
        const qint64 number = v.toString().toLongLong(&ok);
        if (ok) {
            return number;
        }
    }
    return std::nullopt;
}

QString valueOrUnavailable(const QJsonObject& object, const char* key) {
    const auto value = strictInt(object.value(QLatin1String(key)));
    return value ? poolcockpit::groupDigits(*value) : QStringLiteral("Unavailable");
}

QString durationOrUnavailable(const QJsonObject& object, const char* key) {
    const auto value = strictInt(object.value(QLatin1String(key)));
    return value ? poolcockpit::formatDuration(*value) : QStringLiteral("Unavailable");
}

const QString kNewPoolItem = QStringLiteral("New pool\u2026");

QString sparkline(const QList<qint64>& values) {
    if (values.isEmpty()) return QStringLiteral("—");
    static const QString bars = QString::fromUtf8("▁▂▃▄▅▆▇█");
    const auto [lo, hi] = std::minmax_element(values.begin(), values.end());
    QString out;
    for (const qint64 value : values) {
        const int index = *hi == *lo ? 3 : static_cast<int>((value - *lo) * 7 / (*hi - *lo));
        out += bars.at(std::clamp(index, 0, 7));
    }
    return out;
}

}  // namespace

QString PoolPanel::formatDin(qint64 una) {
    QLocale locale(QLocale::English);
    const qint64 whole = una / kUnaPerDin;
    const qint64 frac = una % kUnaPerDin;
    return QStringLiteral("%1.%2 DIN")
        .arg(locale.toString(whole), QStringLiteral("%1").arg(frac, 8, 10, QLatin1Char('0')));
}

PoolPanel::PoolPanel(RpcClient* rpc, QWidget* parent, std::unique_ptr<PoolTokenStore> token_store)
    : QWidget(parent), rpc_(rpc),
      token_store_(token_store ? std::move(token_store) : makeSystemPoolTokenStore()),
      net_(new QNetworkAccessManager(this)) {
    setupUi();
    setupConnections();
    restorePayoutJournal();
    restoreFeeJournal();
    refresh_timer_.start(REFRESH_INTERVAL_MS);
    // Reopen the pool used last time; it connects by itself when its token is remembered.
    const QString last = QSettings().value(QStringLiteral("pool/lastProfile")).toString();
    reloadProfiles(last);
    if (!last.isEmpty() && pool_profile_combo_->findText(last) >= 0) applyProfile(last, /*auto_connect=*/true);
}

PoolPanel::~PoolPanel() = default;

void PoolPanel::setupUi() {
    auto* root = new QVBoxLayout(this);
    root->setSpacing(10);
    root->setContentsMargins(12, 12, 12, 12);

    auto* title = new QLabel(tr("<h2>Pool</h2>"));
    root->addWidget(title);

    // ---- Join one ----------------------------------------------------
    // What most people come here for. Hosting is for the few who run a server.
    auto* join_group = new QGroupBox(tr("Mine with the pool"));
    join_group->setObjectName("poolJoin");
    auto* join_layout = new QVBoxLayout(join_group);
    auto* join_text = new QLabel(tr(
        "Miners in a pool look for blocks together and share every reward by the work each one did. "
        "You are paid small amounts often, straight from the block to your own address. "
        "The Dinero pool keeps a fee of 10%."));
    join_text->setWordWrap(true);
    join_layout->addWidget(join_text);
    auto* join_button = new QPushButton(tr("Set up pool mining"));
    join_button->setObjectName("poolJoinButton");
    join_button->setProperty("primaryAction", true);
    connect(join_button, &QPushButton::clicked, this, &PoolPanel::joinRequested);
    join_layout->addWidget(join_button, 0, Qt::AlignLeft);
    join_group->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
    root->addWidget(join_group);

    // ---- Why host one -----------------------------------------------
    // This section is for the majority of users, who do not run a pool
    // and have no idea it is an option.
    why_group_ = new QGroupBox(tr("Hosting a pool"));
    auto* why_layout = new QVBoxLayout(why_group_);
    auto* invitation = new QLabel(tr(
        "<span style='font-size:18px; font-weight:700;'>Bring the cockpit online.</span> "
        "Run your own pool, connect miners, and earn a transparent operator fee."));
    invitation->setWordWrap(true);
    invitation->setTextFormat(Qt::RichText);
    invitation->setStyleSheet("color: #d7e3ef;");
    why_layout->addWidget(invitation);
    auto* why = new QLabel(tr(
        "<p style='margin-top:0;'>A Dinero pool pays every contributing miner "
        "<b>directly in the block's coinbase</b>, split by share weight, the moment a "
        "block is found.</p>"
        "<ul style='margin-left:-18px;'>"
        "<li><b>You never hold your miners' coins.</b> No balances, no payout run, "
        "nothing to lose or be blamed for losing.</li>"
        "<li><b>Your fee is provable.</b> It is an output in the block \xE2\x80\x94 any miner "
        "can verify what you took, without trusting you.</li>"
        "<li><b>You stop depending on someone else's server</b>, and you choose which "
        "transactions go in your blocks.</li>"
        "<li><b>You can pool with people who never have to trust you</b> \xE2\x80\x94 sharing "
        "variance without anyone holding anyone's funds.</li>"
        "</ul>"
        "<p>Hosting a pool means running a full node too: the pool gets block templates "
        "from your node and submits found blocks through it. That is the point \xE2\x80\x94 every "
        "pool operator is a node operator.</p>"
        "<p style='color:#9fb3c8;'>Setup is one command on a Linux server. See "
        "<code>docs/RUN-A-POOL.md</code> in the dinero-sv2 repository.</p>"));
    why->setWordWrap(true);
    why->setTextFormat(Qt::RichText);
    why_layout->addWidget(why);
    why_group_->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
    root->addWidget(why_group_);

    // ---- Connect to your pool ---------------------------------------
    auto* conn_group = new QGroupBox(tr("Your pool"));
    auto* conn_layout = new QVBoxLayout(conn_group);
    conn_hint_ = new QLabel(tr(
        "Point this at your pool's read-only status endpoint. It is loopback-only on the "
        "pool host by design, so from another machine open an SSH tunnel first:"
        "<br/><code>ssh -N -L 4445:127.0.0.1:4445 you@your.host</code>"));
    conn_hint_->setWordWrap(true);
    conn_hint_->setTextFormat(Qt::RichText);
    conn_hint_->setStyleSheet("color: #9fb3c8;");
    conn_layout->addWidget(conn_hint_);

    // Left-aligned with expanding fields: QFormLayout otherwise centres the
    // rows and leaves the endpoint field too narrow to show its own default.
    auto* form = new QFormLayout();
    form->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    form->setFormAlignment(Qt::AlignLeft | Qt::AlignTop);
    form->setFieldGrowthPolicy(QFormLayout::ExpandingFieldsGrow);
    form->setHorizontalSpacing(10);
    auto* profileRow = new QHBoxLayout();
    pool_profile_combo_ = new QComboBox();
    pool_profile_combo_->setObjectName("poolProfile");
    pool_profile_combo_->setToolTip(tr("Pools you have connected to before"));
    profileRow->addWidget(pool_profile_combo_, 1);
    btn_forget_pool_ = new QPushButton(tr("Forget"));
    btn_forget_pool_->setObjectName("poolForget");
    btn_forget_pool_->setToolTip(tr("Remove this saved pool and its remembered token"));
    profileRow->addWidget(btn_forget_pool_, 0);
    form->addRow("Pool:", profileRow);

    pool_name_input_ = new QLineEdit();
    pool_name_input_->setObjectName("poolName");
    pool_name_input_->setPlaceholderText(tr("a name for this pool, e.g. SJ"));
    form->addRow("Name:", pool_name_input_);

    ops_url_input_ = new QLineEdit("http://127.0.0.1:4445");
    ops_url_input_->setLayoutDirection(Qt::LeftToRight);
    ops_url_input_->setObjectName("poolEndpoint");
    ops_url_input_->setPlaceholderText(tr("http://127.0.0.1:4445"));
    ops_url_input_->setMinimumWidth(320);
    form->addRow("Status endpoint:", ops_url_input_);

    auto* tokenRow = new QHBoxLayout();
    ops_token_input_ = new QLineEdit();
    ops_token_input_->setLayoutDirection(Qt::LeftToRight);
    ops_token_input_->setObjectName("poolToken");
    ops_token_input_->setEchoMode(QLineEdit::Password);
    ops_token_input_->setPlaceholderText(tr("contents of /etc/dinero-sv2/ops-token"));
    ops_token_input_->setMinimumWidth(320);
    tokenRow->addWidget(ops_token_input_, 1);
    btn_fetch_status_ = new QPushButton(tr("Connect"));
    btn_fetch_status_->setObjectName("poolConnect");
    btn_fetch_status_->setStyleSheet("font-weight: bold; padding: 6px 14px;");
    tokenRow->addWidget(btn_fetch_status_, 0);
    form->addRow("Ops token:", tokenRow);

    remember_token_check_ = new QCheckBox();
    remember_token_check_->setObjectName("poolRemember");
    if (token_store_->available()) {
        remember_token_check_->setText(tr("Remember the token on this Mac (stored in the Keychain)"));
        remember_token_check_->setToolTip(tr("The token goes to your login Keychain, never to the app's settings. "
                                          "The pool then reconnects by itself when the wallet starts."));
    } else {
        remember_token_check_->setText(tr("Remember the token (not available on this platform yet)"));
        remember_token_check_->setEnabled(false);
    }
    form->addRow(QString(), remember_token_check_);
    conn_layout->addLayout(form);

    lbl_status_message_ = new QLabel(tr("\xE2\x80\x93"));
    lbl_status_message_->setObjectName("poolStatusMessage");
    lbl_status_message_->setTextFormat(Qt::RichText);
    lbl_status_message_->setWordWrap(true);
    lbl_status_message_->setStyleSheet("color: #9fb3c8;");
    conn_layout->addWidget(lbl_status_message_);
    btn_about_ = new QPushButton(tr("About trustless pooled mining"));
    btn_about_->setFlat(true);
    btn_about_->setVisible(false);
    conn_layout->addWidget(btn_about_, 0, Qt::AlignLeft);
    conn_group->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
    root->addWidget(conn_group);

    // ---- Live status -------------------------------------------------
    status_group_ = new QGroupBox(tr("Live status"));
    auto* grid = new QGridLayout(status_group_);
    // Bare QLabels inherit a filled background from the page style, which
    // makes captions read as disabled text inputs.
    status_group_->setStyleSheet("QGroupBox > QLabel { background: transparent; }");
    // Default spacing leaves ~85px between rows of one-line values, which
    // spreads six readings over an unreadable amount of screen.
    // Hug the content. Left expanding, the group takes all the slack the
    // page has and the grid shares it out between rows, which pushes six
    // one-line readings ~87px apart.
    status_group_->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
    grid->setContentsMargins(12, 8, 12, 10);
    grid->setVerticalSpacing(4);
    grid->setHorizontalSpacing(8);
    // Value sits next to its caption; the slack goes to the gutter between
    // the two label/value pairs, not between a label and its own number.
    grid->setColumnStretch(0, 0);
    grid->setColumnStretch(1, 1);
    grid->setColumnStretch(2, 0);
    grid->setColumnStretch(3, 1);
    lbl_health_ = new QLabel(tr("OFFLINE"));
    lbl_health_->setStyleSheet("font-size:18px; font-weight:700; color:#ff6b6b;");
    lbl_health_detail_ = new QLabel(tr("Not connected"));
    grid->addWidget(lbl_health_, 0, 0);
    grid->addWidget(lbl_health_detail_, 0, 1, 1, 3);

    lbl_connected_miners_ = new QLabel(tr("\xE2\x80\x93"));
    lbl_fee_ = new QLabel(tr("\xE2\x80\x93"));
    lbl_window_ = new QLabel(tr("\xE2\x80\x93"));
    lbl_window_->setObjectName("poolWindow");
    lbl_producer_ = new QLabel(tr("\xE2\x80\x93"));
    lbl_shares_ = new QLabel(tr("\xE2\x80\x93"));
    lbl_shares_->setObjectName("poolShares");
    lbl_blocks_ = new QLabel(tr("\xE2\x80\x93"));
    lbl_daemon_ = new QLabel(tr("Unavailable"));
    lbl_stratum_ = new QLabel(tr("Unavailable"));
    grid->addWidget(new QLabel(tr("Connected sessions:")), 1, 0);
    grid->addWidget(lbl_connected_miners_, 1, 1);
    grid->addWidget(new QLabel(tr("Operator fee:")), 1, 2);
    grid->addWidget(lbl_fee_, 1, 3);
    // "This run" and the PPLNS window do not survive a restart equally,
    // and after one they disagree — which reads as a bug unless the panel
    // says why. The share/block counters live in the pool's in-memory
    // Ledger; the window is written to the PPLNS journal and is restored.
    const QString counters_tip = QStringLiteral(
        "Counted in memory since the pool process started, so a pool restart resets them to zero.\n"
        "The PPLNS window is journaled to disk and is NOT reset, which is why the two disagree "
        "after a restart.\n"
        "The blocks themselves are on the chain either way; only these counters reset.");
    const QString window_tip = QStringLiteral(
        "Shares still inside the payout window, and the time they span.\n"
        "Journaled to disk, so it survives a pool restart — unlike the counters beside it.");
    auto* window_caption = new QLabel(tr("PPLNS window:"));
    window_caption->setToolTip(window_tip);
    lbl_window_->setToolTip(window_tip);
    grid->addWidget(window_caption, 2, 0);
    grid->addWidget(lbl_window_, 2, 1);
    grid->addWidget(new QLabel(tr("Template producer:")), 2, 2);
    grid->addWidget(lbl_producer_, 2, 3);
    auto* shares_caption = new QLabel(tr("Shares (since pool restart):"));
    auto* blocks_caption = new QLabel(tr("Blocks found (since pool restart):"));
    for (QLabel* l : {shares_caption, blocks_caption, lbl_shares_, lbl_blocks_}) {
        l->setToolTip(counters_tip);
    }
    grid->addWidget(shares_caption, 3, 0);
    grid->addWidget(lbl_shares_, 3, 1);
    grid->addWidget(blocks_caption, 3, 2);
    grid->addWidget(lbl_blocks_, 3, 3);
    grid->addWidget(new QLabel(tr("Daemon:")), 4, 0);
    grid->addWidget(lbl_daemon_, 4, 1);
    grid->addWidget(new QLabel(tr("Stratum:")), 4, 2);
    grid->addWidget(lbl_stratum_, 4, 3);

    // The address the pool is ACTUALLY paying, straight from /status. An
    // operator should never have to trust the unit file to know this.
    lbl_payout_current_ = new QLabel(tr("\xE2\x80\x93"));
    lbl_payout_current_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    lbl_payout_current_->setStyleSheet("font-family: monospace;");
    grid->addWidget(new QLabel(tr("Fee paid to:")), 5, 0);
    grid->addWidget(lbl_payout_current_, 5, 1, 1, 3);

    auto* change_row = new QHBoxLayout();
    payout_input_ = new QLineEdit();
    payout_input_->setLayoutDirection(Qt::LeftToRight);
    payout_input_->setPlaceholderText(tr("din1p\xE2\x80\xA6 new fee address"));
    change_row->addWidget(payout_input_, 1);
    btn_change_payout_ = new QPushButton(tr("Change"));
    change_row->addWidget(btn_change_payout_, 0);
    grid->addWidget(new QLabel(tr("Change to:")), 6, 0);
    grid->addLayout(change_row, 6, 1, 1, 3);

    lbl_payout_message_ = new QLabel();
    lbl_payout_message_->setTextFormat(Qt::RichText);
    lbl_payout_message_->setWordWrap(true);
    lbl_payout_message_->setStyleSheet("color: #9fb3c8; font-size: 11px;");
    lbl_payout_message_->setVisible(false);
    grid->addWidget(lbl_payout_message_, 7, 0, 1, 4);

    auto* fee_row = new QHBoxLayout();
    fee_percent_input_ = new QDoubleSpinBox();
    fee_percent_input_->setRange(0.0, 100.0);
    fee_percent_input_->setDecimals(2);
    fee_percent_input_->setSingleStep(0.25);
    fee_percent_input_->setSuffix("%");
    fee_row->addWidget(fee_percent_input_);
    btn_change_fee_ = new QPushButton(tr("Change fee"));
    fee_row->addWidget(btn_change_fee_);
    fee_row->addStretch();
    grid->addWidget(new QLabel(tr("Set operator fee:")), 8, 0);
    grid->addLayout(fee_row, 8, 1, 1, 3);
    lbl_fee_message_ = new QLabel();
    lbl_fee_message_->setTextFormat(Qt::RichText);
    lbl_fee_message_->setWordWrap(true);
    lbl_fee_message_->setVisible(false);
    grid->addWidget(lbl_fee_message_, 9, 0, 1, 4);

    lbl_last_share_ = new QLabel(tr("Unavailable"));
    lbl_last_block_ = new QLabel(tr("Unavailable"));
    lbl_rejections_ = new QLabel(tr("None reported"));
    lbl_rejections_->setWordWrap(true);
    grid->addWidget(new QLabel(tr("Last accepted share:")), 10, 0);
    grid->addWidget(lbl_last_share_, 10, 1);
    grid->addWidget(new QLabel(tr("Last block result:")), 10, 2);
    grid->addWidget(lbl_last_block_, 10, 3);
    grid->addWidget(new QLabel(tr("Rejection reasons:")), 11, 0);
    grid->addWidget(lbl_rejections_, 11, 1, 1, 3);

    auto* history = new QGroupBox(tr("Share activity history (stored locally)"));
    auto* history_grid = new QGridLayout(history);
    share_quality_ = new QLabel(tr("Waiting for share counts"));
    share_quality_->setObjectName("poolShareQuality");
    share_quality_->setTextFormat(Qt::PlainText);
    share_quality_->setWordWrap(true);
    history_grid->addWidget(share_quality_, 3, 0, 1, 2);
    lbl_history_5m_ = new QLabel("—");
    lbl_history_1h_ = new QLabel("—");
    lbl_history_24h_ = new QLabel("—");
    lbl_history_5m_->setObjectName("poolHistory5m");
    lbl_history_1h_->setObjectName("poolHistory1h");
    lbl_history_24h_->setObjectName("poolHistory24h");
    history_grid->addWidget(new QLabel(tr("5 min")), 0, 0); history_grid->addWidget(lbl_history_5m_, 0, 1);
    history_grid->addWidget(new QLabel(tr("1 hour")), 1, 0); history_grid->addWidget(lbl_history_1h_, 1, 1);
    history_grid->addWidget(new QLabel(tr("24 hours")), 2, 0); history_grid->addWidget(lbl_history_24h_, 2, 1);
    grid->addWidget(history, 12, 0, 1, 4);

    // Two share columns, because they are two different numbers and the
    // difference is the operator's own fee. `bps` from /status is a share
    // of the CONTRIBUTOR POT, which exists only after the fee has been
    // taken off the block; reporting it alone under a heading like
    // "next-block share" overstates every contributor by exactly the fee.
    // The split column is kept so the table still agrees with a hand-run
    // `curl /status`.
    miners_table_ = new QTableWidget(0, 4);
    miners_table_->setObjectName("poolContributors");
    miners_table_->setHorizontalHeaderLabels(
        {"Contributor", "Share of contributor split", "Share of block", "Window weight"});
    miners_table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    miners_table_->verticalHeader()->setVisible(false);
    // The script is the long column; the numeric ones get fixed widths
    // so the header stops truncating to "tributor payout sc".
    miners_table_->horizontalHeader()->setStretchLastSection(false);
    miners_table_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    miners_table_->setColumnWidth(1, 180);
    miners_table_->setColumnWidth(2, 130);
    miners_table_->setColumnWidth(3, 150);
    miners_table_->verticalHeader()->setDefaultSectionSize(24);
    miners_table_->setMaximumHeight(24 * 5 + 28);
    auto* contributors = new QGroupBox(tr("PPLNS contributors (not connected sessions)"));
    auto* contributors_layout = new QVBoxLayout(contributors);
    contributors_layout->addWidget(miners_table_);
    grid->addWidget(contributors, 13, 0, 1, 4);
    // Hidden, not merely disabled. Most people looking at this tab do not
    // run a pool; showing them an empty status grid and an empty table is
    // noise that buries the one thing meant for them (the explainer above).
    status_group_->setVisible(false);
    root->addWidget(status_group_);

    // ---- Earnings, from the chain ------------------------------------
    auto* earn_group = new QGroupBox(tr("Fee earnings (verified on-chain)"));
    auto* earn_layout = new QVBoxLayout(earn_group);
    auto* earn_hint = new QLabel(tr(
        "Read from your node, not from the pool \xE2\x80\x94 so it is still right when the pool is "
        "down, and it cannot be overstated by a pool reporting on itself."
        "<br/><b>Lifetime</b> is available when the node confirms complete history on one chain. "
        "Otherwise receipts are marked observed, or the check asks you to retry. "
        "<b>Unspent</b> is what is still sitting there, so it falls when you move funds out."));
    earn_hint->setWordWrap(true);
    earn_hint->setTextFormat(Qt::RichText);
    earn_hint->setStyleSheet("color: #9fb3c8;");
    earn_layout->addWidget(earn_hint);

    auto* earn_row = new QHBoxLayout();
    earn_row->addWidget(new QLabel(tr("Fee address:")));
    fee_address_input_ = new QLineEdit();
    fee_address_input_->setLayoutDirection(Qt::LeftToRight);
    fee_address_input_->setObjectName("poolFeeAddress");
    fee_address_input_->setPlaceholderText(tr("the din1p... you passed as --payout-address"));
    earn_row->addWidget(fee_address_input_);
    btn_check_earnings_ = new QPushButton(tr("Check"));
    earn_row->addWidget(btn_check_earnings_);
    earn_layout->addLayout(earn_row);

    // Lifetime leads: it is the number that answers "what has this pool
    // earned me". Unspent sits under it as the balance it actually is.
    lbl_lifetime_ = new QLabel(tr("\xE2\x80\x93"));
    lbl_lifetime_->setObjectName("poolLifetime");
    lbl_lifetime_->setTextFormat(Qt::RichText);
    lbl_lifetime_->setWordWrap(true);
    lbl_lifetime_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    earn_layout->addWidget(lbl_lifetime_);

    lbl_earnings_ = new QLabel(tr("\xE2\x80\x93"));
    lbl_earnings_->setObjectName("poolUnspent");
    lbl_earnings_->setTextFormat(Qt::RichText);
    lbl_earnings_->setWordWrap(true);
    lbl_earnings_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    earn_layout->addWidget(lbl_earnings_);
    // Same reasoning as Live status: revealed once the user identifies as
    // an operator by hitting Connect.
    earn_group->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
    earn_group->setVisible(false);
    earnings_group_ = earn_group;
    root->addWidget(earn_group);

    root->addStretch();
}

void PoolPanel::setupConnections() {
    connect(btn_fetch_status_, &QPushButton::clicked, this, &PoolPanel::onConnectClicked);
    connect(pool_profile_combo_, QOverload<int>::of(&QComboBox::activated), this, &PoolPanel::onProfileActivated);
    connect(btn_forget_pool_, &QPushButton::clicked, this, &PoolPanel::onForgetPoolClicked);
    connect(btn_check_earnings_, &QPushButton::clicked, this, &PoolPanel::onCheckEarningsClicked);
    connect(btn_change_payout_, &QPushButton::clicked, this, &PoolPanel::onChangePayoutClicked);
    connect(btn_change_fee_, &QPushButton::clicked, this, &PoolPanel::onChangeFeeClicked);
    connect(btn_about_, &QPushButton::clicked, this, [this] {
        why_group_->setVisible(!why_group_->isVisible());
    });
    connect(payout_input_, &QLineEdit::returnPressed, this, &PoolPanel::onChangePayoutClicked);
    connect(net_, &QNetworkAccessManager::finished, this, &PoolPanel::onOpsReplyFinished);
    connect(&refresh_timer_, &QTimer::timeout, this, &PoolPanel::refresh);
    connect(rpc_, &RpcClient::rpcResult, this, &PoolPanel::onRpcResult);
    connect(rpc_, &RpcClient::rpcError, this, &PoolPanel::onRpcError);
    connect(rpc_, &RpcClient::connectionOk, this, &PoolPanel::onLocalNodeReady);
}

void PoolPanel::refresh() {
    // Only poll once the operator has successfully asked at least once;
    // otherwise a user who never runs a pool gets an error every 15s.
    if (ops_attempted_ && !status_in_flight_ &&
        !ops_token_input_->text().trimmed().isEmpty()) {
        onFetchStatusClicked();
    }
}

void PoolPanel::setStatusMessage(const QString& html) {
    lbl_status_message_->setText(html);
}

void PoolPanel::setOperatorAuthenticated(bool authenticated) {
    if (authenticated) {
        conn_hint_->setText(QString(
            "<b>Operator access authenticated.</b> Live status refreshes automatically every "
            "%1 seconds. Keep the SSH tunnel open while using this panel.")
                .arg(REFRESH_INTERVAL_MS / 1000));
        conn_hint_->setStyleSheet("color: #51cf66;");
        return;
    }

    conn_hint_->setText(tr(
        "Point this at your pool's read-only status endpoint. It is loopback-only on the "
        "pool host by design, so from another machine open an SSH tunnel first:"
        "<br/><code>ssh -N -L 4445:127.0.0.1:4445 you@your.host</code>"));
    conn_hint_->setStyleSheet("color: #9fb3c8;");
}

bool PoolPanel::validateOpsUrl(const QUrl& url, QLabel* error_target) const {
    const QString scheme = url.scheme().toLower();
    const QString host = url.host().toLower();
    QHostAddress address;
    const bool numeric_loopback = address.setAddress(host) && address.isLoopback();
    const bool loopback = host == QStringLiteral("localhost") || numeric_loopback;
    if (!url.isValid() || host.isEmpty() || !url.userInfo().isEmpty() ||
        (scheme != QStringLiteral("https") &&
         !(scheme == QStringLiteral("http") && loopback))) {
        error_target->setText(tr(
            "<span style='color:#ff6b6b;'>Use HTTPS, or plain HTTP only through a "
            "loopback/SSH-tunnel endpoint such as 127.0.0.1.</span>"));
        return false;
    }
    return true;
}

void PoolPanel::onConnectClicked() {
    profile_save_pending_ = true;
    onFetchStatusClicked();
}

QString PoolPanel::tokenAccount() const {
    QString endpoint = ops_url_input_->text().trimmed().toLower();
    while (endpoint.endsWith('/')) endpoint.chop(1);
    return endpoint;
}

void PoolPanel::reloadProfiles(const QString& select) {
    const QSignalBlocker block(pool_profile_combo_);
    pool_profile_combo_->clear();
    for (const QVariant& item : QSettings().value(QStringLiteral("pool/profiles")).toList())
        pool_profile_combo_->addItem(item.toMap().value("name").toString());
    pool_profile_combo_->addItem(kNewPoolItem);
    const int index = pool_profile_combo_->findText(select);
    pool_profile_combo_->setCurrentIndex(index >= 0 ? index : pool_profile_combo_->count() - 1);
    btn_forget_pool_->setEnabled(pool_profile_combo_->currentText() != kNewPoolItem);
}

void PoolPanel::applyProfile(const QString& name, bool auto_connect) {
    for (const QVariant& item : QSettings().value(QStringLiteral("pool/profiles")).toList()) {
        const QVariantMap profile = item.toMap();
        if (profile.value("name").toString() != name) continue;
        pool_name_input_->setText(name);
        ops_url_input_->setText(profile.value("endpoint").toString());
        const QString token = token_store_->load(tokenAccount());
        ops_token_input_->setText(token);
        remember_token_check_->setChecked(!token.isEmpty());
        restorePayoutJournal();
        restoreFeeJournal();
        if (auto_connect && !token.isEmpty()) {
            profile_save_pending_ = true;
            QTimer::singleShot(0, this, &PoolPanel::onFetchStatusClicked);
        }
        return;
    }
}

void PoolPanel::onProfileActivated(int index) {
    const QString name = pool_profile_combo_->itemText(index);
    btn_forget_pool_->setEnabled(name != kNewPoolItem);
    if (name == kNewPoolItem) {
        pool_name_input_->clear();
        ops_url_input_->setText(QStringLiteral("http://127.0.0.1:4445"));
        ops_token_input_->clear();
        remember_token_check_->setChecked(false);
        return;
    }
    applyProfile(name, /*auto_connect=*/true);
}

void PoolPanel::saveCurrentProfile() {
    QString name = pool_name_input_->text().trimmed();
    if (name.isEmpty()) {
        const QUrl url(ops_url_input_->text().trimmed());
        name = QString("Pool at %1:%2").arg(url.host()).arg(url.port(80));
        pool_name_input_->setText(name);
    }
    QVariantList profiles = QSettings().value(QStringLiteral("pool/profiles")).toList();
    QVariantMap entry{{"name", name}, {"endpoint", ops_url_input_->text().trimmed()}};
    bool replaced = false;
    for (QVariant& item : profiles) {
        if (item.toMap().value("name").toString() == name) { item = entry; replaced = true; }
    }
    if (!replaced) profiles.append(entry);
    QSettings settings;
    settings.setValue(QStringLiteral("pool/profiles"), profiles);
    settings.setValue(QStringLiteral("pool/lastProfile"), name);
    settings.sync();
    // The token only ever goes to the token store, and only when asked to.
    if (remember_token_check_->isChecked() && token_store_->available())
        token_store_->save(tokenAccount(), ops_token_input_->text().trimmed());
    else
        token_store_->remove(tokenAccount());
    reloadProfiles(name);
}

void PoolPanel::onForgetPoolClicked() {
    const QString name = pool_profile_combo_->currentText();
    if (name == kNewPoolItem) return;
    QVariantList profiles = QSettings().value(QStringLiteral("pool/profiles")).toList();
    for (int i = profiles.size() - 1; i >= 0; --i) {
        const QVariantMap profile = profiles.at(i).toMap();
        if (profile.value("name").toString() != name) continue;
        QString endpoint = profile.value("endpoint").toString().trimmed().toLower();
        while (endpoint.endsWith('/')) endpoint.chop(1);
        token_store_->remove(endpoint);
        profiles.removeAt(i);
    }
    QSettings settings;
    settings.setValue(QStringLiteral("pool/profiles"), profiles);
    if (settings.value(QStringLiteral("pool/lastProfile")).toString() == name)
        settings.remove(QStringLiteral("pool/lastProfile"));
    settings.sync();
    ops_token_input_->clear();
    pool_name_input_->clear();
    remember_token_check_->setChecked(false);
    reloadProfiles(QString());
}

void PoolPanel::onFetchStatusClicked() {
    if (status_in_flight_) {
        return;
    }
    const QString base = ops_url_input_->text().trimmed();
    const QString token = ops_token_input_->text().trimmed();
    if (base.isEmpty() || token.isEmpty()) {
        setOperatorAuthenticated(false);
        setStatusMessage("<span style='color:#f0b429;'>Endpoint and token are both required.</span>");
        return;
    }
    ops_attempted_ = true;
    // They run a pool. Reveal the operator surfaces even if this particular
    // fetch fails, so they can see the error in context and retry.
    if (earnings_group_) {
        earnings_group_->setVisible(true);
    }
    QUrl url(base + (base.endsWith('/') ? "status" : "/status"));
    if (!validateOpsUrl(url, lbl_status_message_)) {
        setOperatorAuthenticated(false);
        return;
    }
    restorePayoutJournal();
    restoreFeeJournal();
    QNetworkRequest req(url);
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    req.setRawHeader("Authorization", ("Bearer " + token).toUtf8());
    req.setTransferTimeout(8000);
    req.setAttribute(kKindAttr, kKindStatus);
    status_in_flight_ = true;
    btn_fetch_status_->setEnabled(false);
    net_->get(req);
}

void PoolPanel::setPayoutMessage(const QString& html) {
    lbl_payout_message_->setText(html);
    lbl_payout_message_->setVisible(!html.isEmpty());
}

void PoolPanel::onChangePayoutClicked() {
    if (payout_in_flight_) {
        return;
    }
    const QString addr = payout_input_->text().trimmed();
    if (addr.isEmpty()) {
        setPayoutMessage("<span style='color:#f0b429;'>Enter the address you want fees paid to.</span>");
        return;
    }
    if (addr == live_payout_address_) {
        setPayoutMessage("<span style='color:#9fb3c8;'>That is already the live address.</span>");
        return;
    }
    // Money-routing change: confirm explicitly, and name both addresses, so a
    // mis-paste is visible before it is sent rather than after.
    const auto choice = QMessageBox::question(
        this, tr("Change fee address"),
        QString("Pay your operator fee to a different address?\n\n"
                "From:  %1\nTo:      %2\n\n"
                "Takes effect on the pool's next block template. Your miners' "
                "payouts are unaffected.")
            .arg(live_payout_address_.isEmpty() ? QString("(unknown)") : live_payout_address_, addr),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if (choice != QMessageBox::Yes) {
        return;
    }

    const QString base = ops_url_input_->text().trimmed();
    const QString token = ops_token_input_->text().trimmed();
    if (base.isEmpty() || token.isEmpty()) {
        setPayoutMessage("<span style='color:#f0b429;'>Connect to the pool first.</span>");
        return;
    }
    QUrl url(base + (base.endsWith('/') ? "payout-address" : "/payout-address"));
    if (!validateOpsUrl(url, lbl_payout_message_)) {
        lbl_payout_message_->setVisible(true);
        return;
    }
    QNetworkRequest req(url);
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    req.setRawHeader("Authorization", ("Bearer " + token).toUtf8());
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    req.setAttribute(kKindAttr, kKindPayout);
    req.setTransferTimeout(8000);
    QJsonObject body;
    body["address"] = addr;
    if (!persistPayoutJournal(QStringLiteral("submitting"), live_payout_address_, addr)) {
        setPayoutMessage("<span style='color:#ff6b6b;'>Not sent: the local safety journal could not be saved.</span>");
        return;
    }
    setPayoutMessage("<span style='color:#9fb3c8;'>Asking the pool to verify that address\xE2\x80\xA6</span>");
    payout_in_flight_ = true;
    btn_change_payout_->setEnabled(false);
    net_->post(req, QJsonDocument(body).toJson(QJsonDocument::Compact));
}

void PoolPanel::onChangeFeeClicked() {
    if (fee_in_flight_) return;
    const qint64 requested = qRound64(fee_percent_input_->value() * 100.0);
    if (live_fee_bps_ < 0) {
        lbl_fee_message_->setText(tr("<span style='color:#f0b429;'>Connect to the pool before changing its fee.</span>"));
        lbl_fee_message_->setVisible(true);
        return;
    }
    if (requested == live_fee_bps_) {
        lbl_fee_message_->setText(tr("That is already the live operator fee."));
        lbl_fee_message_->setVisible(true);
        return;
    }
    const auto choice = QMessageBox::question(
        this, tr("Change operator fee"),
        QString("Change the fee applied to future shared-reward templates?\n\nFrom:  %1%\nTo:      %2%\n\nMiner payouts adjust on the next template. Already-issued templates are unchanged.")
            .arg(live_fee_bps_ / 100.0, 0, 'f', 2)
            .arg(requested / 100.0, 0, 'f', 2),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if (choice != QMessageBox::Yes) return;

    const QString base = ops_url_input_->text().trimmed();
    const QString token = ops_token_input_->text().trimmed();
    QUrl url(base + (base.endsWith('/') ? "fee-bps" : "/fee-bps"));
    if (base.isEmpty() || token.isEmpty() || !validateOpsUrl(url, lbl_fee_message_)) {
        lbl_fee_message_->setVisible(true);
        return;
    }
    if (!persistFeeJournal(QStringLiteral("submitting"), live_fee_bps_, requested)) {
        lbl_fee_message_->setText(tr("<span style='color:#ff6b6b;'>Not sent: the local fee-policy journal could not be saved.</span>"));
        lbl_fee_message_->setVisible(true);
        return;
    }
    QNetworkRequest req(url);
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    req.setRawHeader("Authorization", ("Bearer " + token).toUtf8());
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    req.setAttribute(kKindAttr, kKindFee);
    req.setTransferTimeout(8000);
    QJsonObject body;
    body["fee_bps"] = requested;
    fee_in_flight_ = true;
    btn_change_fee_->setEnabled(false);
    lbl_fee_message_->setText(tr("Review accepted locally; asking the pool to apply the fee policy…"));
    lbl_fee_message_->setVisible(true);
    net_->post(req, QJsonDocument(body).toJson(QJsonDocument::Compact));
}

void PoolPanel::handleFeeReply(QNetworkReply* reply, int http) {
    const QJsonDocument doc = QJsonDocument::fromJson(reply->readAll());
    const QJsonObject object = doc.isObject() ? doc.object() : QJsonObject{};
    if (http == 403) {
        persistFeeJournal(QStringLiteral("rejected"), fee_journal_from_, fee_journal_to_);
        lbl_fee_message_->setText(tr("<span style='color:#f0b429;'>Runtime fee changes are disabled on this pool. Re-run its installer with <code>--allow-fee-change</code>.</span>"));
    } else if (http == 401) {
        persistFeeJournal(QStringLiteral("rejected"), fee_journal_from_, fee_journal_to_);
        lbl_fee_message_->setText(tr("<span style='color:#ff6b6b;'>Rejected: wrong ops token.</span>"));
    } else if (http != 200) {
        persistFeeJournal(QStringLiteral("rejected"), fee_journal_from_, fee_journal_to_);
        lbl_fee_message_->setText(QString("<span style='color:#ff6b6b;'>Fee not changed: %1</span>")
            .arg(object.value("error").toString(QString("HTTP %1").arg(http)).toHtmlEscaped()));
    } else {
        const auto applied = strictInt(object.value("fee_bps"));
        if (!applied || *applied != fee_journal_to_) {
            persistFeeJournal(QStringLiteral("conflict"), fee_journal_from_, fee_journal_to_);
            lbl_fee_message_->setText(tr("<span style='color:#ff6b6b;'>Safety conflict: the pool did not confirm the exact fee you reviewed. Further changes are locked pending inspection.</span>"));
            btn_change_fee_->setEnabled(false);
        } else {
            live_fee_bps_ = *applied;
            persistFeeJournal(QStringLiteral("applied"), fee_journal_from_, *applied);
            lbl_fee_message_->setText(tr("<span style='color:#8fbf7f;'>Operator fee changed for the next template and persisted across restart.</span>"));
        }
    }
    lbl_fee_message_->setVisible(true);
    refresh();
}

void PoolPanel::handlePayoutReply(QNetworkReply* reply, int http) {
    const QJsonDocument doc = QJsonDocument::fromJson(reply->readAll());
    const QJsonObject obj = doc.isObject() ? doc.object() : QJsonObject{};

    if (http == 403) {
        persistPayoutJournal(QStringLiteral("rejected"), journal_from_, journal_to_);
        // Not a failure the operator can fix from here — tell them the exact
        // switch, since the whole point is that it is off unless asked for.
        setPayoutMessage(
            "<span style='color:#f0b429;'>This pool does not accept address changes.</span><br/>"
            "<span style='color:#9fb3c8;'>Re-run the installer with "
            "<code>--allow-payout-change</code>, or edit <code>--payout-address</code> in "
            "<code>/etc/systemd/system/dinero-sv2-pool.service</code> and restart. It is off by "
            "default because it lets whoever holds your ops token retarget your fee.</span>");
        return;
    }
    if (http == 401) {
        persistPayoutJournal(QStringLiteral("rejected"), journal_from_, journal_to_);
        setPayoutMessage("<span style='color:#ff6b6b;'>Rejected: wrong ops token.</span>");
        return;
    }
    if (http != 200) {
        persistPayoutJournal(QStringLiteral("rejected"), journal_from_, journal_to_);
        const QString why = obj.value("error").toString();
        setPayoutMessage(QString("<span style='color:#ff6b6b;'>Not changed: %1</span>")
                             .arg(why.isEmpty() ? QString("pool returned HTTP %1").arg(http)
                                                : why.toHtmlEscaped()));
        return;
    }
    const QString applied = obj.value("payout_address").toString();
    if (applied.isEmpty()) {
        persistPayoutJournal(QStringLiteral("uncertain"), journal_from_, journal_to_);
        setPayoutMessage("<span style='color:#f0b429;'>Pool accepted the request without confirming the address. Reconnecting to reconcile it.</span>");
        refresh();
        return;
    }
    if (!journal_to_.isEmpty() && applied != journal_to_) {
        persistPayoutJournal(QStringLiteral("conflict"), journal_from_, journal_to_);
        setPayoutMessage("<span style='color:#ff6b6b;'>Safety conflict: the pool confirmed a different address than the one you reviewed. No further change is allowed until the pool host is inspected.</span>");
        btn_change_payout_->setEnabled(false);
        refresh();
        return;
    }
    live_payout_address_ = applied;
    lbl_payout_current_->setText(applied.toHtmlEscaped());
    payout_input_->clear();
    setPayoutMessage("<span style='color:#8fbf7f;'>Fee address changed. It applies from the pool's "
                     "next block template, and survives a restart.</span>");
    persistPayoutJournal(QStringLiteral("applied"), journal_from_, applied);
    refresh();
}

void PoolPanel::onOpsReplyFinished(QNetworkReply* reply) {
    reply->deleteLater();
    const int http = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    const int kind = reply->request().attribute(kKindAttr, kKindStatus).toInt();
    if (kind == kKindPayout) {
        payout_in_flight_ = false;
        btn_change_payout_->setEnabled(true);
        if (reply->error() != QNetworkReply::NoError && http == 0) {
            persistPayoutJournal(QStringLiteral("uncertain"), journal_from_, journal_to_);
            setPayoutMessage(QString("<span style='color:#f0b429;'>Outcome uncertain: %1. The next status refresh will reconcile the live address.</span>")
                                 .arg(reply->errorString().toHtmlEscaped()));
            refresh();
            return;
        }
        handlePayoutReply(reply, http);
        return;
    }
    if (kind == kKindFee) {
        fee_in_flight_ = false;
        btn_change_fee_->setEnabled(true);
        if (reply->error() != QNetworkReply::NoError && http == 0) {
            persistFeeJournal(QStringLiteral("uncertain"), fee_journal_from_, fee_journal_to_);
            lbl_fee_message_->setText(tr("<span style='color:#f0b429;'>Fee-change outcome uncertain. Reconnecting to reconcile the live policy.</span>"));
            lbl_fee_message_->setVisible(true);
            btn_change_fee_->setEnabled(false);
            refresh();
            return;
        }
        handleFeeReply(reply, http);
        return;
    }
    status_in_flight_ = false;
    btn_fetch_status_->setEnabled(true);
    if (reply->error() != QNetworkReply::NoError && http == 0) {
        setOperatorAuthenticated(false);
        markStatusStale(reply->errorString());
        setStatusMessage(QString("<span style='color:#ff6b6b;'>Could not reach the pool: %1</span>"
                                 "<br/><span style='color:#9fb3c8; font-size:11px;'>If the pool is on "
                                 "another machine, remember the endpoint is loopback-only \xE2\x80\x94 open an "
                                 "SSH tunnel.</span>")
                             .arg(reply->errorString().toHtmlEscaped()));
        return;
    }
    if (http == 401) {
        setOperatorAuthenticated(false);
        markStatusStale(QStringLiteral("authentication rejected"));
        setStatusMessage("<span style='color:#ff6b6b;'>Rejected: wrong ops token.</span>");
        return;
    }
    if (http != 200) {
        setOperatorAuthenticated(false);
        markStatusStale(QStringLiteral("HTTP %1").arg(http));
        setStatusMessage(QString("<span style='color:#ff6b6b;'>Pool returned HTTP %1.</span>").arg(http));
        return;
    }
    const QJsonDocument doc = QJsonDocument::fromJson(reply->readAll());
    if (!doc.isObject()) {
        setOperatorAuthenticated(false);
        markStatusStale(QStringLiteral("invalid JSON"));
        setStatusMessage("<span style='color:#ff6b6b;'>Pool returned something that isn't JSON.</span>");
        return;
    }
    QString schema_error;
    if (!validateStatus(doc.object(), &schema_error)) {
        setOperatorAuthenticated(false);
        markStatusStale(schema_error);
        setStatusMessage(QString("<span style='color:#ff6b6b;'>Malformed pool status: %1</span>")
                             .arg(schema_error.toHtmlEscaped()));
        return;
    }
    applyStatus(doc.object());
}

bool PoolPanel::validateStatus(const QJsonObject& s, QString* error) const {
    // A floor, not an equality. The ops contract only ever adds fields,
    // so a pool newer than this panel is still readable — and rejecting
    // one would mean an operator upgrading their pool takes their own
    // Pool tab offline until a new wallet ships from a different repo.
    // The version says what the pool IS; `schema_min_compatible` says
    // what it is still readable BY, which is the only one of the two a
    // client can safely act on. A newer pool that declares nothing is
    // refused rather than assumed additive — a field can keep its name
    // and type while changing meaning, and no field check catches that.
    if (!poolcontract::isSupportedStatus(s)) {
        *error = poolcontract::unsupportedStatusReason(s);
        return false;
    }
    // Present means "at least v2, and the pool says this panel can read
    // it", so the v2 field requirements below apply — that is what the
    // compatibility declaration promises.
    const auto schema = strictInt(s.value("schema_version"));
    const QList<const char*> common = {"pool_version", "uptime_secs", "connected_miners", "fee_bps",
        "window_entries", "window_span_secs", "template_heartbeat_age_secs",
        "template_phase", "accepted_shares_total", "rejected_shares_total", "blocks_found_total", "miners"};
    for (const char* key : common) {
        if (!s.contains(QLatin1String(key))) {
            *error = QStringLiteral("missing required field %1").arg(QLatin1String(key));
            return false;
        }
    }
    for (const char* key : {"uptime_secs", "connected_miners", "fee_bps", "window_entries", "window_span_secs",
                            "template_heartbeat_age_secs", "accepted_shares_total",
                            "rejected_shares_total", "blocks_found_total"}) {
        if (!strictInt(s.value(QLatin1String(key)))) {
            *error = QStringLiteral("field %1 is not an integer").arg(QLatin1String(key));
            return false;
        }
    }
    if (!s.value("pool_version").isString() || !s.value("template_phase").isString() ||
        !s.value("miners").isArray()) {
        *error = QStringLiteral("pool_version/template_phase/miners have invalid types");
        return false;
    }
    for (const QJsonValue& value : s.value("miners").toArray()) {
        const QJsonObject miner = value.toObject();
        if (!value.isObject() || !miner.value("payout_script_hex").isString() ||
            !strictInt(miner.value("bps")) || !miner.value("window_weight").isString()) {
            *error = QStringLiteral("miners contains an invalid contributor entry");
            return false;
        }
    }
    if (schema) {
        for (const char* key : {"generated_at_unix", "daemon_blocks", "daemon_headers",
                                "template_height", "template_id", "last_template_at_unix"}) {
            if (!strictInt(s.value(QLatin1String(key)))) {
                *error = QStringLiteral("v2 field %1 is missing or invalid").arg(QLatin1String(key));
                return false;
            }
        }
        for (const char* key : {"daemon_connected", "daemon_endpoint", "stratum_bind",
                                "payout_address", "template_prev_hash", "last_share",
                                "last_block", "rejection_reasons"}) {
            if (!s.contains(QLatin1String(key))) {
                *error = QStringLiteral("v2 field %1 is missing").arg(QLatin1String(key));
                return false;
            }
        }
        if (!s.value("daemon_connected").isBool() || !s.value("daemon_endpoint").isString() ||
            !s.value("stratum_bind").isString() || !s.value("payout_address").isString() ||
            !s.value("template_prev_hash").isString() || !s.value("rejection_reasons").isObject() ||
            (!s.value("last_share").isNull() && !s.value("last_share").isObject()) ||
            (!s.value("last_block").isNull() && !s.value("last_block").isObject())) {
            *error = QStringLiteral("v2 health/event fields have invalid types");
            return false;
        }
        const QJsonObject last_share = s.value("last_share").toObject();
        if (!last_share.isEmpty() &&
            (!strictInt(last_share.value("accepted_at_unix")) || !last_share.value("kind").isString() ||
             !last_share.value("hash").isString())) {
            *error = QStringLiteral("v2 last_share has invalid fields");
            return false;
        }
        const QJsonObject last_block = s.value("last_block").toObject();
        if (!last_block.isEmpty() &&
            (!strictInt(last_block.value("observed_at_unix")) || !last_block.value("status").isString() ||
             !last_block.value("hash").isString() || !last_block.value("reason").isString())) {
            *error = QStringLiteral("v2 last_block has invalid fields");
            return false;
        }
        const QJsonObject rejection_reasons = s.value("rejection_reasons").toObject();
        for (auto it = rejection_reasons.begin(); it != rejection_reasons.end(); ++it) {
            if (!strictInt(it.value())) {
                *error = QStringLiteral("v2 rejection_reasons contains a non-integer count");
                return false;
            }
        }
    }
    return true;
}

void PoolPanel::markStatusStale(const QString& reason) {
    if (!has_valid_status_) {
        lbl_health_->setText(QStringLiteral("OFFLINE"));
        lbl_health_->setStyleSheet("font-size:18px; font-weight:700; color:#ff6b6b;");
        lbl_health_detail_->setText(reason.toHtmlEscaped());
        return;
    }
    status_group_->setVisible(true);
    lbl_health_->setText(QStringLiteral("STALE"));
    lbl_health_->setStyleSheet("font-size:18px; font-weight:700; color:#f0b429;");
    lbl_health_detail_->setText(QString("Last valid reading %1 · %2")
                                    .arg(last_valid_status_.toString(Qt::ISODate), reason.toHtmlEscaped()));
}

void PoolPanel::updateHealth(const QJsonObject& s, bool legacy) {
    if (legacy) {
        lbl_health_->setText(QStringLiteral("DEGRADED"));
        lbl_health_->setStyleSheet("font-size:18px; font-weight:700; color:#f0b429;");
        lbl_health_detail_->setText(QStringLiteral("Legacy status schema; daemon and Stratum health unavailable"));
        lbl_daemon_->setText(QStringLiteral("Unavailable on schema v1"));
        lbl_stratum_->setText(QStringLiteral("Unavailable on schema v1"));
        return;
    }
    const bool daemon = s.value("daemon_connected").toBool();
    const qint64 blocks = *strictInt(s.value("daemon_blocks"));
    const qint64 headers = *strictInt(s.value("daemon_headers"));
    const qint64 age = *strictInt(s.value("template_heartbeat_age_secs"));
    const qint64 generated = *strictInt(s.value("generated_at_unix"));
    const qint64 response_age = std::max<qint64>(0, QDateTime::currentSecsSinceEpoch() - generated);
    const bool healthy = daemon && age <= 120 && response_age <= 45 && blocks == headers;
    lbl_health_->setText(healthy ? QStringLiteral("HEALTHY") : QStringLiteral("DEGRADED"));
    lbl_health_->setStyleSheet(QString("font-size:18px; font-weight:700; color:%1;")
                                   .arg(healthy ? "#51cf66" : "#f0b429"));
    lbl_health_detail_->setText(QString("Response age %1 · template age %2")
                                    .arg(poolcockpit::formatDuration(response_age), poolcockpit::formatDuration(age)));
    lbl_daemon_->setText(QString("%1 · %2/%3")
                             .arg(daemon ? "connected" : "offline", poolcockpit::groupDigits(blocks),
                                  poolcockpit::groupDigits(headers)));
    lbl_stratum_->setText(s.value("stratum_bind").toString().toHtmlEscaped());
}

void PoolPanel::applyStatus(const QJsonObject& s) {
    status_group_->setVisible(true);
    setOperatorAuthenticated(true);
    has_valid_status_ = true;
    last_valid_status_ = QDateTime::currentDateTimeUtc();
    const bool legacy = !s.contains("schema_version");
    const qint64 fee_bps = *strictInt(s.value("fee_bps"));
    const qint64 age = *strictInt(s.value("template_heartbeat_age_secs"));
    const QString phase = s.value("template_phase").toString();
    updateHealth(s, legacy);

    lbl_connected_miners_->setText(valueOrUnavailable(s, "connected_miners"));
    // Older pools (< 0.1.3) do not report this. Say so rather than showing an
    // empty field that reads as "no fee address configured".
    const QString payout = s.value("payout_address").toString();
    live_payout_address_ = payout;
    lbl_payout_current_->setText(
        payout.isEmpty()
            ? QString("<span style='color:#9fb3c8;'>not reported by this pool version</span>")
            : payout.toHtmlEscaped());
    lbl_fee_->setText(QString("%1%").arg(fee_bps / 100.0, 0, 'f', 2));
    live_fee_bps_ = fee_bps;
    if (!fee_percent_input_->hasFocus()) fee_percent_input_->setValue(fee_bps / 100.0);
    lbl_window_->setText(QString("%1 shares over %2")
                             .arg(valueOrUnavailable(s, "window_entries"), durationOrUnavailable(s, "window_span_secs")));
    // A producer that has not checked in recently is the early warning
    // that the pool is about to be restarted by its own watchdog.
    const QString colour = age > 120 ? "#f0b429" : "#51cf66";
    lbl_producer_->setText(QString("<span style='color:%1;'>%2</span>"
                                   "<span style='color:#9fb3c8; font-size:11px;'> (%3 ago)</span>")
                               .arg(colour, phase.toHtmlEscaped(), poolcockpit::formatDuration(age)));
    const auto goodShares = strictInt(s.value("accepted_shares_total"));
    const auto badShares = strictInt(s.value("rejected_shares_total"));
    const double totalShares = double(goodShares.value_or(0)) + double(badShares.value_or(0));
    share_quality_->setText(!goodShares || !badShares || *goodShares < 0 || *badShares < 0
        ? tr("Acceptance rate unavailable") : totalShares == 0 ? tr("No shares reported")
        : tr("%1% accepted   ·   %2% rejected   ·   Last reported pool totals")
            .arg(100.0 * *goodShares / totalShares, 0, 'f', 2)
            .arg(100.0 * *badShares / totalShares, 0, 'f', 2));
    lbl_shares_->setText(QString("%1 accepted / %2 rejected")
                             .arg(valueOrUnavailable(s, "accepted_shares_total"),
                                  valueOrUnavailable(s, "rejected_shares_total")));
    lbl_blocks_->setText(valueOrUnavailable(s, "blocks_found_total"));

    if (!legacy) {
        const QJsonObject share = s.value("last_share").toObject();
        const auto share_time = strictInt(share.value("accepted_at_unix"));
        lbl_last_share_->setText(share.isEmpty() ? QStringLiteral("None yet")
            : QString("%1 · %2").arg(share.value("kind").toString().toHtmlEscaped(),
                                      share_time ? QDateTime::fromSecsSinceEpoch(*share_time).toUTC().toString(Qt::ISODate)
                                                 : QStringLiteral("time unavailable")));
        const QJsonObject block = s.value("last_block").toObject();
        lbl_last_block_->setText(block.isEmpty() ? QStringLiteral("None yet")
            : QString("%1 · %2").arg(block.value("status").toString().toHtmlEscaped(),
                                      block.value("hash").toString().left(16).toHtmlEscaped()));
        QStringList reasons;
        const QJsonObject rejection = s.value("rejection_reasons").toObject();
        for (auto it = rejection.begin(); it != rejection.end(); ++it) {
            const auto count = strictInt(it.value());
            reasons << QString("%1: %2").arg(it.key().toHtmlEscaped(), count ? poolcockpit::groupDigits(*count) : QStringLiteral("Unavailable"));
        }
        lbl_rejections_->setText(reasons.isEmpty() ? QStringLiteral("None reported") : reasons.join(QStringLiteral(" · ")));
    } else {
        lbl_last_share_->setText(QStringLiteral("Unavailable on schema v1"));
        lbl_last_block_->setText(QStringLiteral("Unavailable on schema v1"));
        lbl_rejections_->setText(QStringLiteral("Unavailable on schema v1"));
    }

    const QJsonArray miners = s.value("miners").toArray();
    miners_table_->setRowCount(miners.size());
    // Contributors are paid to scripts; show the address a person recognises,
    // with the raw script one hover away.
    const QString hrp = poolcockpit::hrpOf(payout);
    for (int i = 0; i < miners.size(); ++i) {
        const QJsonObject m = miners.at(i).toObject();
        const qint64 bps = strictInt(m.value("bps")).value_or(0);
        const QString script = m.value("payout_script_hex").toString();
        const QString address = poolcockpit::scriptToAddress(script, hrp);
        auto* who = new QTableWidgetItem(address.isEmpty() ? script : address);
        who->setToolTip("Payout script: " + script);
        miners_table_->setItem(i, 0, who);
        miners_table_->setItem(i, 1, new QTableWidgetItem(poolshare::splitShareText(bps)));
        // Uses the fee the pool is reporting on THIS refresh; an operator
        // who changes the fee sees this column move on the next poll.
        auto* block_share = new QTableWidgetItem(poolshare::blockShareText(bps, fee_bps));
        block_share->setToolTip(
            QString("%1 of the contributor split, which is the block reward less your %2% fee.")
                .arg(poolshare::splitShareText(bps))
                .arg(fee_bps / 100.0, 0, 'f', 2));
        miners_table_->setItem(i, 2, block_share);
        miners_table_->setItem(i, 3, new QTableWidgetItem(poolcockpit::groupDigitsText(m.value("window_weight").toString())));
    }
    // Size to the contributors actually present (capped), so the card does
    // not reserve a block of empty rows for miners that are not there.
    const int shown = std::max(1, std::min(static_cast<int>(miners.size()), 6));
    miners_table_->setFixedHeight(24 * shown + 28);
    reconcilePayoutJournal(payout);
    reconcileFeeJournal(fee_bps);
    recordHistory(s);
    renderHistory();
    why_group_->setVisible(false);
    btn_about_->setVisible(true);

    setStatusMessage(QString("<span style='color:#51cf66;'>Connected.</span>"
                             "<span style='color:#9fb3c8; font-size:11px;'> pool %1, up %2</span>")
                         .arg(s.value("pool_version").toString().toHtmlEscaped(),
                              durationOrUnavailable(s, "uptime_secs")));

    // The pool reports the address it pays its fee to, so earnings need no typing.
    // An address the operator typed themselves is left alone.
    if (!payout.isEmpty() && payout != autofilled_fee_address_) {
        const QString typed = fee_address_input_->text().trimmed();
        if (typed.isEmpty() || typed == autofilled_fee_address_) {
            fee_address_input_->setText(payout);
            autofilled_fee_address_ = payout;
            if (!earnings_in_flight_ && !lifetime_in_flight_) onCheckEarningsClicked();
        }
    }
    if (profile_save_pending_) {
        profile_save_pending_ = false;
        saveCurrentProfile();
    }
}

QString PoolPanel::endpointKey() const {
    const QByteArray normalized = ops_url_input_->text().trimmed().toLower().toUtf8();
    return QString::fromLatin1(QCryptographicHash::hash(normalized, QCryptographicHash::Sha256).toHex());
}

void PoolPanel::recordHistory(const QJsonObject& s) {
    const auto accepted = strictInt(s.value("accepted_shares_total"));
    const auto rejected = strictInt(s.value("rejected_shares_total"));
    const auto sessions = strictInt(s.value("connected_miners"));
    if (!accepted || !rejected || !sessions) return;
    QSettings settings;
    const QString key = QStringLiteral("pool/history/") + endpointKey();
    QVariantList samples = settings.value(key).toList();
    QVariantMap sample;
    sample["at"] = QDateTime::currentSecsSinceEpoch();
    sample["accepted"] = *accepted;
    sample["rejected"] = *rejected;
    sample["sessions"] = *sessions;
    samples.append(sample);
    const qint64 cutoff = QDateTime::currentSecsSinceEpoch() - 24 * 60 * 60;
    while (!samples.isEmpty() && samples.first().toMap().value("at").toLongLong() < cutoff) {
        samples.removeFirst();
    }
    while (samples.size() > 5760) samples.removeFirst();
    settings.setValue(key, samples);
    settings.sync();
}

void PoolPanel::renderHistory() {
    QSettings settings;
    const QVariantList samples = settings.value(QStringLiteral("pool/history/") + endpointKey()).toList();
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    // Samples are only taken while this panel is connected, so a window the
    // samples do not yet span is a partial count and must say so.
    const qint64 first_at = samples.isEmpty() ? -1 : samples.first().toMap().value("at").toLongLong();
    auto render = [&](qint64 seconds) {
        QList<qint64> values;
        qint64 first = -1;
        qint64 last = -1;
        for (const QVariant& item : samples) {
            const QVariantMap sample = item.toMap();
            if (sample.value("at").toLongLong() < now - seconds) continue;
            const qint64 accepted = sample.value("accepted").toLongLong();
            if (first < 0) first = accepted;
            if (last >= 0 && accepted < last) return tr("Counter reset during this period");
            last = accepted;
            values.append(accepted);
        }
        const qsizetype start = std::max<qsizetype>(0, values.size() - 32);
        const QString chart = sparkline(values.mid(start));
        const QString coverage = poolcockpit::historyCoverage(first_at, now, seconds);
        return QString("<span style='font-family:monospace;color:#51cf66;'>%1</span>  +%2 accepted%3")
            .arg(chart.toHtmlEscaped(), poolcockpit::groupDigits(first < 0 ? 0 : last - first),
                 coverage.isEmpty() ? QString()
                                    : QString(" so far <span style='color:#868e96;'>\xC2\xB7 %1</span>").arg(coverage));
    };
    lbl_history_5m_->setText(render(5 * 60));
    lbl_history_1h_->setText(render(60 * 60));
    lbl_history_24h_->setText(render(24 * 60 * 60));
}

bool PoolPanel::persistPayoutJournal(const QString& stage, const QString& from, const QString& to) {
    QSettings settings;
    const QString base = QStringLiteral("pool/payoutJournal/") + endpointKey() + QStringLiteral("/");
    settings.setValue(base + "stage", stage);
    settings.setValue(base + "from", from);
    settings.setValue(base + "to", to);
    settings.setValue(base + "updatedAt", QDateTime::currentDateTimeUtc().toString(Qt::ISODate));
    settings.sync();
    if (settings.status() != QSettings::NoError) return false;
    journal_stage_ = stage;
    journal_from_ = from;
    journal_to_ = to;
    return true;
}

void PoolPanel::restorePayoutJournal() {
    QSettings settings;
    const QString base = QStringLiteral("pool/payoutJournal/") + endpointKey() + QStringLiteral("/");
    journal_stage_ = settings.value(base + "stage").toString();
    journal_from_ = settings.value(base + "from").toString();
    journal_to_ = settings.value(base + "to").toString();
    btn_change_payout_->setEnabled(true);
    if (journal_stage_ == QStringLiteral("submitting") || journal_stage_ == QStringLiteral("uncertain")) {
        journal_stage_ = QStringLiteral("uncertain");
        setPayoutMessage("<span style='color:#f0b429;'>A previous fee-address change has an uncertain outcome. Connect to reconcile it before trying again.</span>");
        btn_change_payout_->setEnabled(false);
    }
}

void PoolPanel::reconcilePayoutJournal(const QString& observed) {
    if (journal_stage_ != QStringLiteral("submitting") && journal_stage_ != QStringLiteral("uncertain")) return;
    if (observed == journal_to_) {
        persistPayoutJournal(QStringLiteral("applied"), journal_from_, journal_to_);
        setPayoutMessage("<span style='color:#51cf66;'>Reconciled: the requested fee address is live.</span>");
        payout_input_->clear();
        btn_change_payout_->setEnabled(true);
    } else if (observed == journal_from_) {
        persistPayoutJournal(QStringLiteral("not-applied"), journal_from_, journal_to_);
        setPayoutMessage("<span style='color:#f0b429;'>Reconciled: the previous address is still live; the change was not applied.</span>");
        btn_change_payout_->setEnabled(true);
    } else if (!observed.isEmpty()) {
        persistPayoutJournal(QStringLiteral("conflict"), journal_from_, journal_to_);
        setPayoutMessage("<span style='color:#ff6b6b;'>Reconciliation conflict: the live fee address matches neither the old nor requested address. Review the pool host before changing it again.</span>");
        btn_change_payout_->setEnabled(false);
    }
}

bool PoolPanel::persistFeeJournal(const QString& stage, qint64 from, qint64 to) {
    QSettings settings;
    const QString base = QStringLiteral("pool/feeJournal/") + endpointKey() + QStringLiteral("/");
    settings.setValue(base + "stage", stage);
    settings.setValue(base + "from", from);
    settings.setValue(base + "to", to);
    settings.setValue(base + "updatedAt", QDateTime::currentDateTimeUtc().toString(Qt::ISODate));
    settings.sync();
    if (settings.status() != QSettings::NoError) return false;
    fee_journal_stage_ = stage;
    fee_journal_from_ = from;
    fee_journal_to_ = to;
    return true;
}

void PoolPanel::restoreFeeJournal() {
    QSettings settings;
    const QString base = QStringLiteral("pool/feeJournal/") + endpointKey() + QStringLiteral("/");
    fee_journal_stage_ = settings.value(base + "stage").toString();
    fee_journal_from_ = settings.value(base + "from", -1).toLongLong();
    fee_journal_to_ = settings.value(base + "to", -1).toLongLong();
    if (btn_change_fee_) btn_change_fee_->setEnabled(true);
    if (fee_journal_stage_ == QStringLiteral("submitting") || fee_journal_stage_ == QStringLiteral("uncertain")) {
        fee_journal_stage_ = QStringLiteral("uncertain");
        lbl_fee_message_->setText(tr("<span style='color:#f0b429;'>A previous fee change has an uncertain outcome. Connect to reconcile it.</span>"));
        lbl_fee_message_->setVisible(true);
        btn_change_fee_->setEnabled(false);
    }
}

void PoolPanel::reconcileFeeJournal(qint64 observed) {
    if (fee_journal_stage_ != QStringLiteral("submitting") && fee_journal_stage_ != QStringLiteral("uncertain")) return;
    if (observed == fee_journal_to_) {
        persistFeeJournal(QStringLiteral("applied"), fee_journal_from_, fee_journal_to_);
        lbl_fee_message_->setText(tr("<span style='color:#51cf66;'>Reconciled: the requested operator fee is live.</span>"));
        btn_change_fee_->setEnabled(true);
    } else if (observed == fee_journal_from_) {
        persistFeeJournal(QStringLiteral("not-applied"), fee_journal_from_, fee_journal_to_);
        lbl_fee_message_->setText(tr("<span style='color:#f0b429;'>Reconciled: the previous operator fee remains live.</span>"));
        btn_change_fee_->setEnabled(true);
    } else {
        persistFeeJournal(QStringLiteral("conflict"), fee_journal_from_, fee_journal_to_);
        lbl_fee_message_->setText(tr("<span style='color:#ff6b6b;'>Fee-policy reconciliation conflict. Inspect the pool before changing it again.</span>"));
        btn_change_fee_->setEnabled(false);
    }
    lbl_fee_message_->setVisible(true);
}

void PoolPanel::onCheckEarningsClicked() {
    if (earnings_in_flight_ || lifetime_in_flight_) {
        return;
    }
    const QString addr = fee_address_input_->text().trimmed();
    if (addr.isEmpty()) {
        lbl_earnings_->setText(tr("<span style='color:#f0b429;'>Enter your fee address.</span>"));
        return;
    }
    if (!rpc_->isConnected()) {
        earnings_waiting_for_node_ = true;
        const QString waiting = QStringLiteral("Waiting for your local node to connect. Fee earnings will load automatically.");
        lbl_lifetime_->setText(waiting);
        lbl_earnings_->setText(waiting);
        return;
    }
    earnings_waiting_for_node_ = false;
    // Two questions, two calls. The balance is a UTXO-set sum and comes
    // back immediately; the lifetime total makes the node walk its blocks
    // backwards, which is seconds rather than milliseconds on a synced
    // chain, so it gets its own progress text.
    earnings_address_ = addr;
    lifetime_acc_ = poolearnings::Received{};
    lifetime_pages_ = 0;
    lbl_lifetime_->setText(tr("reading the chain\xE2\x80\xA6 (this walks the block history and can take a few seconds)"));
    lbl_earnings_->setText(tr("checking the chain\xE2\x80\xA6"));
    earnings_in_flight_ = true;
    lifetime_in_flight_ = true;
    btn_check_earnings_->setEnabled(false);
    expected_balance_reply_ = QStringLiteral("pool.earnings.balance.") +
        QUuid::createUuid().toString(QUuid::WithoutBraces);
    rpc_->callAs("blockchain.getaddressbalance", QJsonArray{addr}, expected_balance_reply_);
    requestHistoryPage();
}

void PoolPanel::onLocalNodeReady() {
    if (!earnings_waiting_for_node_ || earnings_in_flight_ || lifetime_in_flight_) return;
    // The node can come online after the remembered pool profile connects.
    // The connection signal is emitted only for a successful local RPC reply.
    earnings_waiting_for_node_ = false;
    onCheckEarningsClicked();
}

void PoolPanel::requestHistoryPage(std::optional<int> from_height) {
    expected_history_reply_ = QStringLiteral("pool.earnings.history.") +
        QUuid::createUuid().toString(QUuid::WithoutBraces);
    const QJsonArray params = from_height
        ? poolearnings::historyRequest(earnings_address_, kEarningsHistoryPage,
                                       *from_height, lifetime_acc_)
        : poolearnings::historyRequest(earnings_address_, kEarningsHistoryPage);
    rpc_->callAs("blockchain.getaddresshistory", params, expected_history_reply_);
}

void PoolPanel::finishEarningsRequest() {
    if (!earnings_in_flight_ && !lifetime_in_flight_) {
        btn_check_earnings_->setEnabled(true);
    }
}

void PoolPanel::applyLifetime(const QJsonValue& result) {
    if (!result.isObject()) {
        lifetime_in_flight_ = false;
        lbl_lifetime_->setText(tr("<span style='color:#ff6b6b;'>Unexpected history reply from the node.</span>"));
        return;
    }
    const QJsonObject page = result.toObject();
    poolearnings::addPage(lifetime_acc_, page);
    ++lifetime_pages_;

    if (lifetime_acc_.unusable) {
        lifetime_in_flight_ = false;
        renderLifetime(/*final=*/true);
        return;
    }

    // One reply is a page, not the history. Keep asking until the node
    // returns a short page, or until the guard trips.
    const std::optional<int> next = poolearnings::nextPageStart(lifetime_acc_, page,
                                                               kEarningsHistoryPage);
    if (lifetime_acc_.unusable) {
        lifetime_in_flight_ = false;
        renderLifetime(/*final=*/true);
        return;
    }
    if (next && lifetime_pages_ < kEarningsMaxPages) {
        renderLifetime(/*final=*/false);
        requestHistoryPage(*next);
        return;
    }
    if (next) {
        poolearnings::markPageCapReached(lifetime_acc_);
    }
    lifetime_in_flight_ = false;
    renderLifetime(/*final=*/true);
}

void PoolPanel::renderLifetime(bool final_page) {
    const poolearnings::Received& r = lifetime_acc_;
    QString detail;
    if (!final_page) {
        detail = QString("reading the chain\xE2\x80\xA6 %1 block rewards so far").arg(r.count);
    } else if (!r.complete) {
        detail = QString("<span style='color:#f0b429;'>%1</span>").arg(r.caveat.toHtmlEscaped());
    } else {
        detail = QString("Every block reward ever paid to this address, across %1 %2.")
                     .arg(r.count)
                     .arg(r.count == 1 ? "payment" : "payments");
    }
    lbl_lifetime_->setText(
        poolearnings::renderLifetimeHtml(r, formatDin(r.total_una), detail, final_page));
}

void PoolPanel::onRpcResult(const QString& method, const QJsonValue& result) {
    if (!expected_history_reply_.isEmpty() && method == expected_history_reply_) {
        if (!lifetime_in_flight_) return;
        expected_history_reply_.clear();
        if (!poolearnings::isForAddress(result.toObject(), earnings_address_)) {
            poolearnings::invalidate(lifetime_acc_,
                QStringLiteral("The node returned history for another address. Please retry."));
            lifetime_in_flight_ = false;
            renderLifetime(/*final=*/true);
            finishEarningsRequest();
            return;
        }
        applyLifetime(result);
        finishEarningsRequest();
        return;
    }
    if (expected_balance_reply_.isEmpty() || method != expected_balance_reply_) {
        return;
    }
    if (!earnings_in_flight_) return;
    expected_balance_reply_.clear();
    earnings_in_flight_ = false;
    finishEarningsRequest();
    if (!poolearnings::isForAddress(result.toObject(), earnings_address_)) {
        lbl_earnings_->setText(tr("<span style='color:#ff6b6b;'>The node returned a balance for another address.</span>"));
        return;
    }
    if (!result.isObject()) {
        lbl_earnings_->setText(tr("<span style='color:#ff6b6b;'>Unexpected reply from the node.</span>"));
        return;
    }
    const QJsonObject obj = result.toObject();
    std::optional<qint64> balance;
    for (const char* key : {"balance_una", "balance"}) {
        if (obj.contains(QLatin1String(key))) {
            balance = strictInt(obj.value(QLatin1String(key)));
            if (balance) break;
        }
    }
    if (!balance) {
        lbl_earnings_->setText(tr("<span style='color:#ff6b6b;'>The node did not return a valid confirmed unspent balance.</span>"));
        return;
    }
    lbl_earnings_->setText(
        QString("<span style='font-size:15px; font-weight:600; color:#51cf66;'>%1</span>"
                "<span style='color:#9fb3c8; font-size:11px;'> unspent now</span>"
                "<br/><span style='color:#9fb3c8; font-size:11px;'>Confirmed outputs still sitting at this "
                "address. This balance falls when funds move out; the separate history line counts receipts.</span>")
            .arg(formatDin(*balance)));
}

void PoolPanel::onRpcError(const QString& method, int code, const QString& message) {
    const bool node_disconnected = code == -1 && !rpc_->isConnected();
    const QString rendered = QString("<span style='color:#ff6b6b;'>Node could not answer: %1 [%2]</span>")
                                 .arg(message.toHtmlEscaped())
                                 .arg(code);
    // Reported per line: the balance and the history fail independently,
    // and a node that can answer one but not the other should still show
    // the answer it has rather than blanking both.
    if (!expected_history_reply_.isEmpty() && method == expected_history_reply_) {
        if (!lifetime_in_flight_) {
            return;
        }
        expected_history_reply_.clear();
        lifetime_in_flight_ = false;
        if (node_disconnected) earnings_waiting_for_node_ = true;
        lbl_lifetime_->setText(node_disconnected
            ? QStringLiteral("Waiting for your local node to reconnect. Fee earnings will retry automatically.")
            : rendered);
        finishEarningsRequest();
        return;
    }
    if (expected_balance_reply_.isEmpty() || method != expected_balance_reply_ ||
        !earnings_in_flight_) {
        return;
    }
    expected_balance_reply_.clear();
    earnings_in_flight_ = false;
    finishEarningsRequest();
    if (node_disconnected) earnings_waiting_for_node_ = true;
    lbl_earnings_->setText(node_disconnected
        ? QStringLiteral("Waiting for your local node to reconnect. Fee earnings will retry automatically.")
        : rendered);
}
