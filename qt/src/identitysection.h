// Copyright (c) 2026 The Dinero Developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#pragma once

#include "dashboardtypes.h"
#include <QWidget>

class QLabel;
class QPushButton;

namespace dinero::qt::dashboard {

class PeerRing;

// Current connection, independent chain estimate, and path diagnostics.
class IdentitySection : public QWidget {
    Q_OBJECT
public:
    explicit IdentitySection(QWidget* parent = nullptr);

    QWidget* diagnosticsPage() const { return advancedDetails_; }

public Q_SLOTS:
    void onChainInfoUpdated(const ChainInfo& info);
    void onIdentityUpdated(const NodeIdentity& id);
    void onDaemonStateChanged(bool reachable);
    void onDynamicP2POverviewUpdated(const DynamicP2POverview& overview);
    void onOnionServiceUpdated(const OnionServiceStatus& status);
    void onRelayServiceStatusUpdated(bool enabled);

public:
    // Static formatting helpers exposed for unit testing.
    static QString formatNodeIdHex(const QString& raw_hex);
    static QString reachabilityLine(const NodeIdentity& id);
    static QString connectivitySummaryLine(const NodeIdentity& id,
                                           bool torActive);
    static QString relayingLine(const NodeIdentity& id,
                                bool relayServiceReady = false);
    static QString miningLine(const NodeIdentity& id);
    static QString footerLine(const NodeIdentity& id);
    static QString dynamicP2PLine(const DynamicP2POverview& overview);

private:
    void refreshConnectivityLabels();
    void refreshHeight();

    NodeIdentity currentIdentity_;
    ChainInfo chain_;
    bool daemonOnline_{true};
    PeerRing* ring_{nullptr};
    QLabel *status_{nullptr}, *incoming_{nullptr}, *outgoing_{nullptr};
    QLabel *height_{nullptr}, *peerEstimate_{nullptr};
    QLabel *punch_{nullptr}, *punchCaption_{nullptr}, *punchDetails_{nullptr};
    QLabel *lastBroadcast_{nullptr}, *directBroadcasts_{nullptr};
    QLabel *relayBroadcasts_{nullptr}, *signedBroadcasts_{nullptr};
    QLabel *tcp_{nullptr}, *quic_{nullptr}, *mapping_{nullptr}, *fallback_{nullptr};
    QLabel *nat_{nullptr}, *tor_{nullptr};
    QLabel *stun_{nullptr}, *relayData_{nullptr};
    OnionServiceStatus onion_;
    bool          relayServiceReady_{false};
    QWidget*     advancedDetails_{nullptr};
    QLabel*      nodeIdLabel_{nullptr};
    QPushButton* nodeIdCopyBtn_{nullptr};
    QLabel*      reachabilityLabel_{nullptr};
    QLabel*      relayingLabel_{nullptr};
    QLabel*      miningLabel_{nullptr};
    QLabel*      dpLabel_{nullptr};
    QLabel*      footerLabel_{nullptr};
};

}  // namespace dinero::qt::dashboard
