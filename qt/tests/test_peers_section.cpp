// Copyright (c) 2026 The Dinero Developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "peerssection.h"
#include "dashboardtypes.h"

#include <QLabel>
#include <QScrollBar>
#include <QTreeWidget>
#include <QTreeWidgetItem>
#include <QtTest/QtTest>

using dinero::qt::dashboard::PeersSection;
using dinero::qt::dashboard::PeerRow;

class TestPeersSection : public QObject {
    Q_OBJECT

private Q_SLOTS:
    void stoplight_glyph_per_range() {
        QCOMPARE(PeersSection::stoplightGlyph(92, true), QString("●"));
        QCOMPARE(PeersSection::stoplightGlyph(70, true), QString("●"));
        QCOMPARE(PeersSection::stoplightGlyph(69, true), QString("◐"));
        QCOMPARE(PeersSection::stoplightGlyph(40, true), QString("◐"));
        QCOMPARE(PeersSection::stoplightGlyph(39, true), QString("⚠"));
        QCOMPARE(PeersSection::stoplightGlyph(0,  true), QString("⚠"));
        QCOMPARE(PeersSection::stoplightGlyph(-1, true), QString("○"));
        QCOMPARE(PeersSection::stoplightGlyph(80, false), QString("○"));
    }

    void header_count_reflects_peer_list_size() {
        PeersSection s;
        QVector<PeerRow> peers;
        peers.append(PeerRow{});
        peers.append(PeerRow{});
        peers.append(PeerRow{});
        s.onPeersUpdated(peers);
        const auto labels = s.findChildren<QLabel*>();
        bool found = false;
        for (auto* l : labels) {
            if (l->text() == "PEERS (3 connected)") found = true;
        }
        QVERIFY(found);
    }

    void rows_populate_with_addr_height_ping() {
        PeersSection s;
        PeerRow r;
        r.addr = "172.93.160.131:20999";
        r.fleet_name = "LA";
        r.height = 27402;
        r.ping_ms = 12;
        r.quality_score = 92;
        s.onPeersUpdated({r});

        auto* tree = s.findChild<QTreeWidget*>();
        QVERIFY(tree != nullptr);
        QCOMPARE(tree->topLevelItemCount(), 1);
        auto* item = tree->topLevelItem(0);
        QVERIFY(item->text(0).contains("92"));
        QVERIFY(item->text(0).contains("●"));
        QVERIFY(item->text(2).contains("172.93.160.131:20999"));
        QVERIFY(item->text(2).contains("LA"));
        QCOMPARE(item->text(3), QString("27402"));
        QCOMPARE(item->text(4), QString("12 ms"));
    }

    void every_connection_stays_available_during_refresh() {
        PeersSection s;
        s.resize(850, 360);
        s.show();
        QVector<PeerRow> peers;
        for (int i = 0; i < 125; ++i) {
            PeerRow peer;
            peer.addr = QString("192.0.2.%1:20999").arg(i + 1);
            peer.height = 200000;
            peer.checked_height = i == 0 ? -1 : 99999;
            peers.push_back(peer);
        }
        peers[108].checked_height = 100000;
        peers[108].public_name = "Archive West";
        peers[108].named_node_id = QString(40, 'a');
        peers[119].checked_height = 100000;
        peers[119].fleet_name = "SJ";
        s.onPeersUpdated(peers);
        auto* tree = s.findChild<QTreeWidget*>();
        QVERIFY(tree);
        QTRY_COMPARE(tree->topLevelItemCount(), 125);
        QVERIFY(tree->topLevelItem(0)->text(2).contains("SJ"));
        QVERIFY(tree->topLevelItem(1)->text(2).contains("Archive West · aaaa…aaaa"));
        QVERIFY(tree->topLevelItem(1)->toolTip(2).contains(peers[108].named_node_id));
        QCOMPARE(tree->topLevelItem(1)->data(0, Qt::UserRole + 1).toString(), peers[108].addr);
        QCOMPARE(tree->topLevelItem(124)->data(0, Qt::UserRole + 1).toString(), peers[0].addr);
        auto* bar = tree->verticalScrollBar();
        QTRY_VERIFY(bar->maximum() >= 40);
        bar->setValue(40);
        s.onPeersUpdated(peers);
        QCoreApplication::processEvents();
        QCOMPARE(bar->value(), 40);
    }

    void relay_virtual_peer_shows_via_annotation() {
        PeersSection s;
        PeerRow r;
        r.addr = "relay:abc:def";
        r.via_relay = true;
        r.relay_via_addr = "172.93.160.131:20999";
        r.is_inbound = true;
        s.onPeersUpdated({r});
        auto* tree = s.findChild<QTreeWidget*>();
        auto* item = tree->topLevelItem(0);
        QCOMPARE(item->text(1), QString("⇄"));
        QVERIFY(item->text(2).contains("(via 172.93.160.131:20999)"));
    }

    void far_behind_peer_is_clearly_marked_stale() {
        PeersSection s;
        s.setReferenceHeight(93945);
        PeerRow r;
        r.addr = "173.249.208.101:20999";
        r.height = 48365;
        s.onPeersUpdated({r});
        auto* item = s.findChild<QTreeWidget*>()->topLevelItem(0);
        QCOMPARE(item->text(3), QStringLiteral("48365 · stale"));
        QVERIFY(item->toolTip(3).contains(QStringLiteral("45580 blocks behind")));
        // Hearing of new blocks is not following them.
        r.height = 93945;
        r.checked_height = 93700;
        s.onPeersUpdated({r});
        QCOMPARE(s.findChild<QTreeWidget*>()->topLevelItem(0)->text(3), QStringLiteral("93700 · stale"));
    }
};

QTEST_MAIN(TestPeersSection)
#include "test_peers_section.moc"
