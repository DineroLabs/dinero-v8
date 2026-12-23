// Copyright (c) 2026 The Dinero Developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "identitysection.h"
#include "dashboardtypes.h"

#include <QDateTime>
#include <QLabel>
#include <QPushButton>
#include <QLayout>
#include <QWidget>
#include <QtTest/QtTest>

using dinero::qt::dashboard::IdentitySection;
using dinero::qt::dashboard::NodeIdentity;

class TestIdentitySection : public QObject {
    Q_OBJECT

private Q_SLOTS:
    void does_not_push_dashboard_controls_below_the_viewport() {
        IdentitySection s;
        QVERIFY(s.layout() != nullptr);
        s.resize(480, 660);
        s.show();
        QCoreApplication::processEvents();
        QVERIFY(s.layout()->heightForWidth(480) < 510);
        QCOMPARE(s.layout()->expandingDirections() & Qt::Vertical, Qt::Orientations{});
    }

    void technical_identity_details_are_hidden_by_default() {
        IdentitySection s;
        auto* details = s.diagnosticsPage();
        QVERIFY(details && details->isHidden());
        auto* copy = details->findChild<QPushButton*>();
        QVERIFY(copy && !copy->isEnabled());
    }

    void formats_node_id_in_4char_groups() {
        IdentitySection s;
        NodeIdentity id;
        id.node_id_hex = "fd4fc04df38bacbf72d4ecae451d1589570bcaba";
        s.onIdentityUpdated(id);

        const auto labels = s.findChildren<QLabel*>();
        bool found = false;
        for (auto* l : labels) {
            if (l->text().startsWith("fd4f")) {
                QCOMPARE(l->text(),
                    QString("fd4f c04d f38b acbf 72d4 ecae 451d 1589 570b caba"));
                found = true;
            }
        }
        QVERIFY(found);
    }

    void unified_summary_reports_direct_reachability() {
        IdentitySection s;
        NodeIdentity id;
        id.reachability = NodeIdentity::DIRECT;
        id.local_addr   = "162.200.227.214";
        id.local_port   = 20999;
        s.onIdentityUpdated(id);

        auto* summary = s.findChild<QLabel*>(
            QStringLiteral("connectivitySummary"));
        QVERIFY(summary != nullptr);
        QCOMPARE(summary->text(), QStringLiteral("Direct address advertised"));
    }

    void registration_does_not_imply_active_circuits() {
        NodeIdentity id;
        id.network_reported = true;
        QCOMPARE(IdentitySection::relayingLine(id), QString("Relay service inactive"));
        QCOMPARE(IdentitySection::relayingLine(id, true), QString("Relay service enabled"));
        id.is_relay_active = true;
        id.registrants_count = 2;
        id.grace_count = 1;
        const auto description = IdentitySection::relayingLine(id);
        QVERIFY(description.contains("2 registrations"));
        QVERIFY(description.contains("1 in grace"));
        QVERIFY(!description.contains("circuits"));
        QCOMPARE(IdentitySection::miningLine(id), QString("Mining  —"));
        id.mining_reported = true;
        QCOMPARE(IdentitySection::miningLine(id), QString("Mining off"));
    }

    void reported_broadcasts_are_distinct_from_absent_idle_paused_and_offline() {
        IdentitySection s;
        NodeIdentity id;
        id.subversion = "/dinerod:/";
        QCOMPARE(IdentitySection::footerLine(id), QString("Dinero Core"));
        id.subversion = "/dinerod:abc123/";
        QVERIFY(IdentitySection::footerLine(id).contains("abc123"));
        auto value = [&](const char* name) { return s.findChild<QLabel*>(name)->text(); };
        s.onIdentityUpdated(id);
        QCOMPARE(value("lastBroadcast"), QString("Not reported"));
        QCOMPARE(value("relayBroadcasts"), QString("—"));
        id.network_active = true;
        id.broadcasts = {0, 0, 0, 0};
        s.onIdentityUpdated(id);
        QCOMPARE(value("lastBroadcast"), QString("None sent yet"));
        QCOMPARE(value("directBroadcasts"), QString("0"));
        id.network_active = false;
        s.onIdentityUpdated(id);
        QCOMPARE(value("lastBroadcast"), QString("Network paused"));
        id.network_active = true;
        id.broadcasts = {0, 112, 50, QDateTime::currentSecsSinceEpoch() - 125};
        id.punch.skipped = 1;
        id.punch.lastSkipReason = "endpoint_dependent";
        s.onIdentityUpdated(id);
        QCOMPARE(value("lastBroadcast"), QString("Last sent 2 min ago"));
        QCOMPARE(value("relayBroadcasts"), QString("112"));
        QCOMPARE(value("signedBroadcasts"), QString("50"));
        QVERIFY(value("punchDetails").contains("different ports"));
        s.onDaemonStateChanged(false);
        QCOMPARE(value("lastBroadcast"), QString("Offline"));
        QCOMPARE(value("relayBroadcasts"), QString("—"));
        QVERIFY(!value("punchDetails").contains("different ports"));
        s.onDaemonStateChanged(true);
        QCOMPARE(value("lastBroadcast"), QString("Not reported"));
    }

    void daemon_degraded_clears_values_until_network_update() {
        IdentitySection s;
        NodeIdentity id;
        id.network_reported = true;
        id.connections = 6;
        id.punch.attempts = 6;
        id.punch.succeeded = 4;
        s.onIdentityUpdated(id);
        auto value = [&](const char* name) { return s.findChild<QLabel*>(name)->text(); };
        QCOMPARE(value("punchValue"), QString("4 of 6"));
        s.onDaemonStateChanged(false);
        id.is_mining = true;
        s.onIdentityUpdated(id);
        QCOMPARE(value("nodeStatus"), QString("Offline"));
        QCOMPARE(value("nodePeerCount"), QString("—"));
        QCOMPARE(value("punchValue"), QString("—"));
        s.onDaemonStateChanged(true);
        QCOMPARE(value("nodeStatus"), QString("Checking…"));
        QCOMPARE(value("nodePeerCount"), QString("—"));
        id.punch = {};
        id.punch.attempts = id.punch.succeeded = 0;
        s.onIdentityUpdated(id);
        QCOMPARE(value("nodeStatus"), QString("Connected"));
        QCOMPARE(value("punchValue"), QString("No attempts"));
    }

    void no_unobserved_routes_or_public_endpoint_in_summary() {
        IdentitySection s;
        NodeIdentity id;
        id.network_reported = true;
        id.outbound_connections = 4;
        id.local_addr = "192.0.2.1";
        id.relay_fallback_eligible = true;
        s.onIdentityUpdated(id);
        auto* relay = s.findChild<QLabel*>("relayFallback");
        QCOMPARE(relay->text(), QString("Eligible"));
        const auto text = IdentitySection::connectivitySummaryLine(id, true);
        QCOMPARE(text, QString("Outbound peers connected  ·  Tor active"));
        QVERIFY(!text.contains(id.local_addr));
        id.registered_relays = 2;
        s.onIdentityUpdated(id);
        QCOMPARE(relay->text(), QString("2 registered"));
        QCOMPARE(IdentitySection::reachabilityLine(id), QString("Registered for relay fallback"));
        id.direct_inbound_observed = true;
        QCOMPARE(IdentitySection::reachabilityLine(id), QString("Receiving direct connections"));
    }
};

QTEST_MAIN(TestIdentitySection)
#include "test_identity_section.moc"
