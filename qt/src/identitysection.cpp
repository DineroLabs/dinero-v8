// Copyright (c) 2026 The Dinero Developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "identitysection.h"
#include "nodeicon.h"

#include <QApplication>
#include <QClipboard>
#include <QDateTime>
#include <QFrame>
#include <QGridLayout>
#include <QLabel>
#include <QLocale>
#include <QPainter>
#include <QPushButton>
#include <QVBoxLayout>

namespace dinero::qt::dashboard {

namespace {
QString number(qint64 n) {
    return n < 0 ? QStringLiteral("—") : QLocale().toString(n);
}
QLabel* label(const QString& name, const QString& text = {}) {
    auto* w = new QLabel(text);
    w->setObjectName(name);
    w->setTextFormat(Qt::PlainText);
    w->setWordWrap(true);
    return w;
}

// A static radio glyph identifies self-announcements. It is deliberately
// independent of the node's inbound connectivity indicator.
class BroadcastGlyph final : public QWidget {
public:
    BroadcastGlyph() {
        setFixedSize(18, 18);
        setStyleSheet(QStringLiteral("background:transparent; border:none;"));
    }
protected:
    void paintEvent(QPaintEvent*) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.translate(9, 9);
        const QColor accent("#ffab55");
        p.setPen(QPen(accent, 1.5, Qt::SolidLine, Qt::RoundCap));
        p.setBrush(accent);
        p.drawEllipse(QPointF(0, 0), 1, 1);
        p.setBrush(Qt::NoBrush);
        for (const int radius : {4, 7}) {
            const QRectF ring(-radius, -radius, 2 * radius, 2 * radius);
            for (const int angle : {-42, 138}) p.drawArc(ring, angle * 16, 84 * 16);
        }
    }
};
}

// The arcs encode the live peer split. Never draw a percentage for an
// incomplete sample. Counts are also ordinary text for accessible clients.
class PeerRing final : public QWidget {
public:
    PeerRing() {
        setFixedSize(108, 108);
        setStyleSheet("background:transparent;");
        auto* layout = new QVBoxLayout(this);
        layout->setSpacing(0);
        layout->setAlignment(Qt::AlignCenter);
        count_ = label("nodePeerCount");
        auto* caption = label("nodeCaption", tr("PEERS"));
        for (auto* w : {count_, caption}) {
            w->setAlignment(Qt::AlignCenter);
            layout->addWidget(w);
        }
    }
    void setPeers(int total, int in, int out) {
        count_->setText(number(total));
        fraction_ = total > 0 && in >= 0 && out >= 0 && qint64(in) + out == total
            ? double(in) / total : -1;
        update();
    }
protected:
    void paintEvent(QPaintEvent*) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const QRectF ring = QRectF(rect()).adjusted(9, 9, -9, -9);
        p.setPen(QPen(QColor("#394450"), 7));
        p.drawEllipse(ring);
        if (fraction_ < 0) return;
        const int full = 360 * 16, in = qRound(full * fraction_);
        const int gap = qMin(60, qMin(in, full - in) / 3);
        p.setPen(QPen(QColor("#57d5ba"), 7, Qt::SolidLine, Qt::FlatCap));
        p.drawArc(ring, 90 * 16 - gap / 2, -in + gap);
        p.setPen(QPen(QColor("#ffab55"), 7, Qt::SolidLine, Qt::FlatCap));
        p.drawArc(ring, 90 * 16 - in - gap / 2, -(full - in) + gap);
    }
private:
    QLabel* count_;
    double fraction_{-1};
};

IdentitySection::IdentitySection(QWidget* parent) : QWidget(parent) {
    setObjectName("nodeIdentity");
    setStyleSheet(QStringLiteral(R"(
        QWidget#nodeIdentity QLabel {background:transparent; border:none;}
        QFrame#nodeHero {background:qlineargradient(x1:0,y1:0,x2:1,y2:1,stop:0 #242c35,stop:1 #19242a);
            border:1px solid #364550; border-radius:14px;}
        QFrame#nodeTile {background:#20262e; border:1px solid #333e49; border-radius:11px;}
        QLabel#nodeTitle {font-size:19px; font-weight:650; color:#f1f4fa;}
        QLabel#nodePeerCount {font-size:25px; font-weight:650; color:#edf2f8;}
        QLabel#nodeHeight, QLabel#punchValue {font-size:23px; font-weight:600; color:#eef2f7;}
        QLabel#nodeCaption {color:#aabacb; font-weight:600; font-size:11px; letter-spacing:1px;}
        QLabel#incoming {color:#57d5ba; font-weight:600;}
        QLabel#outgoing {color:#ffab55; font-weight:600;}
        QLabel#directBroadcasts, QLabel#relayBroadcasts, QLabel#signedBroadcasts {
            color:#eef2f7; font-weight:600; font-size:17px;}
        QLabel#lastBroadcast {color:#b1bfcd; font-size:12px;}
        QLabel#nodeFooter, QLabel#punchCaption, QLabel#peerEstimate, QLabel#pathCaption,
        QLabel#punchDetails, QLabel#connectivitySummary {color:#b1bfcd;}
        QLabel#nodeId {font-family:monospace; font-size:12px;}
    )"));
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(10);

    auto* hero = new QFrame;
    hero->setObjectName("nodeHero");
    auto* header = new QHBoxLayout(hero);
    header->setContentsMargins(19, 10, 13, 10);
    auto* text = new QVBoxLayout;
    text->setSpacing(7);
    auto* title = new QHBoxLayout;
    auto* symbol = label("nodeIcon");
    symbol->setPixmap(nodeIcon(QColor("#ffab55")).pixmap(24, 24));
    title->addWidget(symbol);
    title->addWidget(label("nodeTitle", tr("My node")));
    status_ = label("nodeStatus");
    title->addSpacing(5);
    title->addWidget(status_);
    title->addStretch();
    text->addLayout(title);
    reachabilityLabel_ = label("connectivitySummary");
    text->addWidget(reachabilityLabel_);
    auto* counts = new QHBoxLayout;
    incoming_ = label("incoming");
    outgoing_ = label("outgoing");
    counts->addWidget(incoming_);
    counts->addSpacing(10);
    counts->addWidget(outgoing_);
    counts->addStretch();
    text->addLayout(counts);
    footerLabel_ = label("nodeFooter");
    text->addWidget(footerLabel_);
    header->addLayout(text, 1);
    ring_ = new PeerRing;
    header->addWidget(ring_);
    root->addWidget(hero);

    auto* metrics = new QGridLayout;
    metrics->setSpacing(10);
    auto tile = [&](int col, const QString& title, QLabel* value, QLabel* caption) {
        auto* frame = new QFrame;
        frame->setObjectName("nodeTile");
        auto* layout = new QVBoxLayout(frame);
        layout->setContentsMargins(16, 12, 16, 12);
        layout->setSpacing(4);
        layout->addWidget(label("nodeCaption", title.toUpper()));
        layout->addWidget(value);
        layout->addWidget(caption);
        metrics->addWidget(frame, 0, col);
        metrics->setColumnStretch(col, 1);
    };
    height_ = label("nodeHeight");
    peerEstimate_ = label("peerEstimate");
    tile(0, tr("Block height"), height_, peerEstimate_);
    punch_ = label("punchValue");
    punchCaption_ = label("punchCaption");
    punch_->setToolTip(tr("Successful direct connections out of all exchanges since startup, including skipped exchanges. See Advanced details for the breakdown."));
    tile(1, tr("Hole punching"), punch_, punchCaption_);

    auto* broadcasts = new QFrame;
    broadcasts->setObjectName("nodeTile");
    auto* activity = new QGridLayout(broadcasts);
    activity->setContentsMargins(16, 10, 16, 10);
    activity->setHorizontalSpacing(12);
    activity->setVerticalSpacing(5);
    auto* row = new QHBoxLayout;
    row->setSpacing(7);
    row->addWidget(new BroadcastGlyph);
    row->addWidget(label("nodeCaption", tr("AUTOMATIC BROADCASTS")), 3);
    lastBroadcast_ = label("lastBroadcast");
    lastBroadcast_->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    row->addWidget(lastBroadcast_, 2);
    activity->addLayout(row, 0, 0, 1, 3);
    auto counter = [&](int col, const QString& name, const QString& title, const QString& tip) {
        auto* cell = new QHBoxLayout;
        cell->setSpacing(7);
        auto* value = label(name);
        value->setWordWrap(false);
        value->setAccessibleName(title);
        auto* caption = label("pathCaption", title);
        value->setToolTip(tip);
        caption->setToolTip(tip);
        cell->addWidget(value);
        cell->addWidget(caption, 1);
        activity->addLayout(cell, 1, col);
        activity->setColumnStretch(col, 1);
        return value;
    };
    directBroadcasts_ = counter(0, "directBroadcasts", tr("Direct"),
        tr("Messages advertising this node’s own addresses to peers."));
    relayBroadcasts_ = counter(1, "relayBroadcasts", tr("Relay hints"),
        tr("Messages announcing routes through this node’s registered relays."));
    signedBroadcasts_ = counter(2, "signedBroadcasts", tr("Signed hints"),
        tr("Signed announcements of this node’s relay routes. Forwarded hints are excluded."));
    broadcasts->setToolTip(tr("Outgoing messages per recipient since node startup. Delivery is not confirmed."));
    metrics->addWidget(broadcasts, 1, 0, 1, 2);

    auto* paths = new QFrame;
    paths->setObjectName("nodeTile");
    auto* routes = new QGridLayout(paths);
    routes->setContentsMargins(16, 13, 16, 14);
    routes->setHorizontalSpacing(12);
    routes->setVerticalSpacing(9);
    routes->addWidget(label("nodeCaption", tr("NETWORK PATHS")), 0, 0, 1, 4);
    auto path = [&](int row, int col, const QString& title, const QString& name) {
        auto* value = label(name);
        routes->addWidget(label("pathCaption", title), row, col);
        routes->addWidget(value, row, col + 1);
        routes->setColumnStretch(col + 1, 1);
        return value;
    };
    tcp_ = path(1, 0, tr("TCP"), "tcpPath");
    quic_ = path(1, 2, tr("QUIC"), "quicPath");
    mapping_ = path(2, 0, tr("Port mapping"), "portMapping");
    nat_ = path(2, 2, tr("NAT"), "natMapping");
    fallback_ = path(3, 0, tr("Relay fallback"), "relayFallback");
    tor_ = path(3, 2, tr("Tor service"), "onionPath");
    relayData_ = path(4, 0, tr("Relay data"), "relayData");
    relayData_->setToolTip(tr("Whether this build supports encrypted relay traffic on mainnet. Registration is shown separately."));
    stun_ = path(4, 2, tr("STUN"), "stunReplies");
    stun_->setToolTip(tr("Servers that answered the NAT check. Two replies help identify how the router maps connections."));
    metrics->addWidget(paths, 2, 0, 1, 2);
    root->addLayout(metrics);

    // The dashboard hosts this page in its advanced tab stack. Keep the
    // widgets owned when the identity view is used on its own.
    advancedDetails_ = new QWidget(this);
    advancedDetails_->setObjectName("advancedIdentityDetails");
    auto* details = new QVBoxLayout(advancedDetails_);
    details->setContentsMargins(12, 14, 12, 12);
    details->setSpacing(10);
    advancedDetails_->setStyleSheet("QLabel {background:transparent;} "
        "QLabel#nodeCaption {color:#aabacb; font-size:11px; font-weight:600; letter-spacing:1px;} "
        "QLabel#nodeId {font-family:monospace; font-size:12px;}");
    details->addWidget(label("nodeCaption", tr("NODE ID")));
    auto* idRow = new QHBoxLayout;
    nodeIdLabel_ = label("nodeId");
    nodeIdLabel_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    nodeIdCopyBtn_ = new QPushButton(tr("Copy ID"));
    nodeIdCopyBtn_->setToolTip(tr("Copy the full node ID"));
    connect(nodeIdCopyBtn_, &QPushButton::clicked, this, [this]() {
        if (!currentIdentity_.node_id_hex.isEmpty())
            QApplication::clipboard()->setText(currentIdentity_.node_id_hex);
    });
    idRow->addWidget(nodeIdLabel_, 1);
    idRow->addWidget(nodeIdCopyBtn_);
    details->addLayout(idRow);
    punchDetails_ = label("punchDetails");
    relayingLabel_ = label("relayServiceSummary");
    miningLabel_ = label("nodeMining");
    dpLabel_ = label("dynamicPeers");
    details->addWidget(label("nodeCaption", tr("HOLE PUNCHING")));
    details->addWidget(punchDetails_);
    details->addWidget(label("nodeCaption", tr("LOCAL SERVICES")));
    details->addWidget(relayingLabel_);
    details->addWidget(miningLabel_);
    details->addWidget(dpLabel_);
    details->addStretch();
    advancedDetails_->hide();
    onIdentityUpdated({});
    onDynamicP2POverviewUpdated({});
}

void IdentitySection::onIdentityUpdated(const NodeIdentity& id) {
    if (!daemonOnline_) return;
    currentIdentity_ = id;
    refreshConnectivityLabels();
}

void IdentitySection::onChainInfoUpdated(const ChainInfo& info) {
    if (!daemonOnline_) return;
    chain_ = info;
    refreshHeight();
}

void IdentitySection::refreshHeight() {
    const auto& info = chain_;
    const bool hasTip = info.height_reported && daemonOnline_ && currentIdentity_.network_reported;
    height_->setText(hasTip ? number(info.our_height) : QStringLiteral("—"));
    const auto diff = info.net_consensus_height - qMax(qint64(0), info.our_height);
    peerEstimate_->setText(!hasTip ? tr("Waiting for the node") :
        info.net_consensus_height <= 0 ? tr("Waiting for peer heights") :
        diff == 0 ? tr("Matches peer estimate") :
        diff > 0 ? tr("%1 behind peer estimate").arg(number(diff)) :
                   tr("%1 ahead of peer estimate").arg(number(-diff)));
}

void IdentitySection::onOnionServiceUpdated(const OnionServiceStatus& status) {
    onion_ = status;
    refreshConnectivityLabels();
}

void IdentitySection::onRelayServiceStatusUpdated(bool enabled) {
    relayServiceReady_ = enabled;
    refreshConnectivityLabels();
}

void IdentitySection::refreshConnectivityLabels() {
    const NodeIdentity id = daemonOnline_ ? currentIdentity_ : NodeIdentity{};
    const bool online = id.network_active != false && id.connections > 0;
    const bool paused = id.network_active == false;
    status_->setText(!daemonOnline_ ? tr("Offline") : paused ? tr("Network paused") :
        online ? tr("Connected") : id.connections == 0 ? tr("No peers") : tr("Checking…"));
    const QString color = online ? "#79e1bd" : !daemonOnline_ ? "#ff8f87" : "#f8bd7b";
    const QString style = "font-weight:600; color:" + color + ";";
    if (status_->styleSheet() != style) status_->setStyleSheet(style);
    reachabilityLabel_->setText(!daemonOnline_ ? tr("The Dinero service is not responding.") :
        connectivitySummaryLine(id, onion_.active));
    ring_->setPeers(id.connections, id.inbound_connections, id.outbound_connections);
    incoming_->setText(tr("●  %1 inbound").arg(number(id.inbound_connections)));
    outgoing_->setText(tr("●  %1 outbound").arg(number(id.outbound_connections)));
    footerLabel_->setText(footerLine(id));
    nodeIdLabel_->setText(formatNodeIdHex(id.node_id_hex));
    nodeIdCopyBtn_->setEnabled(!id.node_id_hex.isEmpty());
    refreshHeight();

    const auto& hp = id.punch;
    punch_->setText(!hp.valid() ? QStringLiteral("—") : !hp.attempts ? tr("No attempts") :
        tr("%1 of %2").arg(number(hp.succeeded), number(hp.attempts)));
    punchCaption_->setText(!hp.valid() ? tr("Not reported") : !hp.attempts ?
        tr("Since node startup") : tr("Succeeded since node startup"));
    QStringList outcomes;
    if (hp.ipv4Attempts >= 0 && hp.ipv4Succeeded >= 0)
        outcomes << tr("IPv4  %1/%2").arg(number(hp.ipv4Succeeded), number(hp.ipv4Attempts));
    if (hp.ipv6Attempts >= 0 && hp.ipv6Succeeded >= 0)
        outcomes << tr("IPv6  %1/%2").arg(number(hp.ipv6Succeeded), number(hp.ipv6Attempts));
    if (hp.timeout >= 0) outcomes << tr("%1 timed out").arg(number(hp.timeout));
    if (hp.refused >= 0) outcomes << tr("%1 refused").arg(number(hp.refused));
    if (hp.mismatch >= 0) outcomes << tr("%1 mismatched").arg(number(hp.mismatch));
    if (hp.skipped >= 0) outcomes << tr("%1 skipped").arg(number(hp.skipped));
    QString details = outcomes.isEmpty() ? tr("No breakdown reported") : outcomes.join("   ·   ");
    if (hp.skipped > 0) {
        const auto& reason = hp.lastSkipReason;
        if (reason == "endpoint_dependent")
            details += tr("\nLast skip — a router assigned different ports for different destinations.");
        else if (reason == "same_public_ipv4")
            details += tr("\nLast skip — both nodes shared a public IPv4 address.");
        else if (reason == "no_common_family")
            details += tr("\nLast skip — the nodes had no IP version in common.");
        else if (reason == "missing_candidate")
            details += tr("\nLast skip — one node had no usable address.");
    }
    punchDetails_->setText(details);

    const auto& b = id.broadcasts;
    const bool known = b.valid();
    directBroadcasts_->setText(number(known ? b.direct : -1));
    relayBroadcasts_->setText(number(known ? b.relay : -1));
    signedBroadcasts_->setText(number(known ? b.signedRelay : -1));
    QString when;
    QString timestamp;
    if (!daemonOnline_) when = tr("Offline");
    else if (!known) when = tr("Not reported");
    else if (!b.lastSentAt) when = paused ? tr("Network paused") : tr("None sent yet");
    else {
        const auto age = QDateTime::currentSecsSinceEpoch() - b.lastSentAt;
        const auto sent = QDateTime::fromSecsSinceEpoch(b.lastSentAt);
        timestamp = QLocale().toString(sent, QLocale::ShortFormat);
        if (age < 0 || age >= 86400) when = tr("Last sent %1").arg(timestamp);
        else if (age < 60) when = tr("Sent just now");
        else if (age < 3600) when = tr("Last sent %1 min ago").arg(number(age / 60));
        else when = tr("Last sent %1 h ago").arg(number(age / 3600));
    }
    lastBroadcast_->setText(when);
    lastBroadcast_->setToolTip(timestamp);

    const auto verified = [](NodeIdentity::Verification state) {
        if (state == NodeIdentity::Verified) return tr("Verified");
        if (state == NodeIdentity::Verifying) return tr("Checking");
        if (state == NodeIdentity::Unverified) return tr("Unverified");
        return QStringLiteral("—");
    };
    tcp_->setText(id.tcp == NodeIdentity::NotReported && id.tcp_listening.has_value() ?
        (*id.tcp_listening ? tr("Listening") : tr("Not listening")) : verified(id.tcp));
    QString quic = verified(id.quic);
    if (id.quic == NodeIdentity::NotReported && id.quic_listening.has_value())
        quic = *id.quic_listening ? tr("Listening") : tr("Not listening");
    if (id.quic_sessions == 1) quic += tr(" · 1 session");
    else if (id.quic_sessions >= 0) quic += tr(" · %1 sessions").arg(number(id.quic_sessions));
    quic_->setText(quic);
    mapping_->setText(id.mapping_active == true ?
        (id.mapping_protocol.isEmpty() ? tr("Active") : id.mapping_protocol) :
        id.mapping_requested == true ? tr("Requested") :
        id.mapping_requested == false ? tr("Off") : QStringLiteral("—"));
    nat_->setText(id.nat_mapping == "endpoint_independent" ? tr("Endpoint independent") :
        id.nat_mapping == "endpoint_dependent" ? tr("Endpoint dependent") :
        id.nat_mapping == "unknown" ? tr("Unknown") : QStringLiteral("—"));
    fallback_->setText(id.registered_relays > 0 ? tr("%1 registered").arg(number(id.registered_relays)) :
        id.relay_fallback_eligible ? tr("Eligible") :
        id.registered_relays == 0 ? tr("Not registered") : QStringLiteral("—"));
    relayData_->setText(!id.relay_data_ready.has_value() ? QStringLiteral("—") :
        *id.relay_data_ready ? tr("Supported") : tr("Unsupported"));
    stun_->setText(id.stun_replies < 0 ? QStringLiteral("—") :
        id.stun_replies == 1 ? tr("1 server replied") :
        id.stun_replies == 0 ? tr("No replies") : tr("%1 servers replied").arg(number(id.stun_replies)));
    tor_->setText(!id.network_reported || !onion_.available ? QStringLiteral("—") :
        onion_.active ? tr("Active") : onion_.requested ? tr("Requested") : tr("Off"));
    relayingLabel_->setText(relayingLine(id, relayServiceReady_));
    miningLabel_->setText(miningLine(id));
    miningLabel_->setToolTip(id.is_mining ? id.mining_destination : QString());
}

void IdentitySection::onDynamicP2POverviewUpdated(const DynamicP2POverview& overview) {
    dpLabel_->setText(dynamicP2PLine(overview));
}

void IdentitySection::onDaemonStateChanged(bool reachable) {
    daemonOnline_ = reachable;
    if (!reachable) {
        currentIdentity_ = {};
        chain_ = {};
        onion_ = {};
        relayServiceReady_ = false;
        onDynamicP2POverviewUpdated({});
    }
    refreshConnectivityLabels();
}

QString IdentitySection::formatNodeIdHex(const QString& raw) {
    if (raw.isEmpty()) return tr("Node ID not reported");
    QStringList groups;
    for (int i = 0; i < raw.size(); i += 4) groups << raw.mid(i, 4);
    return groups.join(' ');
}

QString IdentitySection::reachabilityLine(const NodeIdentity& id) {
    if (id.network_active == false) return tr("Peer networking is disabled.");
    if (id.direct_inbound_observed) return tr("Receiving direct connections");
    if (id.tcp == NodeIdentity::Verified || id.quic == NodeIdentity::Verified)
        return tr("Direct reachability verified");
    if (id.reachability == NodeIdentity::DIRECT) return tr("Direct address advertised");
    if (id.registered_relays > 0) return tr("Registered for relay fallback");
    if (id.outbound_connections > 0) return tr("Outbound peers connected");
    return id.network_reported ? tr("Waiting for a direct connection") : tr("Checking network paths…");
}

QString IdentitySection::connectivitySummaryLine(const NodeIdentity& id, bool torActive) {
    QStringList paths{reachabilityLine(id)};
    if (id.network_active != false && id.network_reported) {
        if (id.local_port) paths << tr("Port %1").arg(id.local_port);
        if (torActive) paths << tr("Tor active");
    }
    return paths.join("  ·  ");
}

QString IdentitySection::relayingLine(const NodeIdentity& id, bool enabled) {
    if (id.is_relay_active)
        return tr("Relay service active  ·  %1 registrations  ·  %2 in grace")
            .arg(id.registrants_count).arg(id.grace_count);
    if (enabled) return tr("Relay service enabled");
    return id.network_reported ? tr("Relay service inactive") : tr("Relay service  —");
}

QString IdentitySection::miningLine(const NodeIdentity& id) {
    if (!id.is_mining) return id.mining_reported ? tr("Mining off") : tr("Mining  —");
    return tr("Mining  ·  %1 MH/s").arg(id.shares_per_min, 0, 'f', 2);
}

QString IdentitySection::footerLine(const NodeIdentity& id) {
    QStringList fields;
    const QString prefix = QStringLiteral("/dinerod:");
    if (id.subversion.startsWith(prefix) && id.subversion.endsWith('/')) {
        const auto revision = id.subversion.mid(prefix.size(), id.subversion.size() - prefix.size() - 1);
        fields << (revision.isEmpty() ? tr("Dinero Core") : tr("Dinero Core  %1").arg(revision));
    } else if (!id.subversion.isEmpty()) {
        fields << id.subversion;
    }
    if (id.uptime.count() > 0) fields << tr("App uptime  %1 h %2 min")
        .arg(id.uptime.count() / 3600).arg(id.uptime.count() / 60 % 60);
    return fields.join("  ·  ");
}

QString IdentitySection::dynamicP2PLine(const DynamicP2POverview& o) {
    if (o.mode.isEmpty()) return tr("Dynamic P2P  —");
    if (!o.enabled) return tr("Dynamic P2P  ·  %1").arg(o.mode);
    return tr("Dynamic P2P  ·  %1  ·  %2 hot, %3 warm, %4 to demote")
        .arg(o.mode).arg(o.hot_peers).arg(o.warm_candidates).arg(o.demote_candidates);
}

}  // namespace dinero::qt::dashboard
