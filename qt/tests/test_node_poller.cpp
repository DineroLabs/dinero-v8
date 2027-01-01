// Copyright (c) 2026 The Dinero Developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "nodepoller.h"
#include "dashboardtypes.h"
#include "rpcclient.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTemporaryDir>
#include <QtTest/QtTest>

using dinero::qt::dashboard::NodePoller;
using dinero::qt::dashboard::NodeIdentity;
using dinero::qt::dashboard::ChainInfo;
using dinero::qt::dashboard::PeerRow;
using dinero::qt::dashboard::OnionServiceStatus;

class TestablePoller : public NodePoller {
public:
    TestablePoller() : NodePoller(nullptr) {}

    // Feed a canned response directly into the public onRpcResponse slot.
    void feed(const QString& method, const QJsonValue& result) {
        QMetaObject::invokeMethod(this, "onRpcResponse",
            Q_ARG(QString, method),
            Q_ARG(QJsonValue, result),
            Q_ARG(QString, QString()));
    }
};

class TestNodePoller : public QObject {
    Q_OBJECT

private Q_SLOTS:
    void parses_network_info_into_identity() {
        TestablePoller p;
        QSignalSpy spy(&p, &NodePoller::identityUpdated);

        QJsonObject ni;
        ni["subversion"]    = "/dinerod:b06ec828/";
        ni["version"]       = 80000;
        ni["localservices"] = "20000000";
        ni["localnodeid"]   = "fd4fc04df38bacbf72d4ecae451d1589570bcaba";
        ni["localrelay"]    = true;
        ni["direct_reachable"] = true;
        ni["connections_out"] = 4;
        ni["relay_fallback_eligible"] = true;
        ni["listen"]        = true;
        QJsonArray la;
        QJsonObject one;
        one["address"] = "162.200.227.214";
        one["port"]    = 20999;
        la.append(one);
        ni["localaddresses"] = la;

        p.feed("getnetworkinfo", ni);
        QCOMPARE(spy.count(), 1);
        const auto id = spy.at(0).at(0).value<NodeIdentity>();
        QCOMPARE(id.subversion, QString("/dinerod:b06ec828/"));
        QCOMPARE(id.version, 80000);
        QCOMPARE(id.local_addr, QString("162.200.227.214"));
        QCOMPARE(id.local_port, quint16(20999));
        QCOMPARE(int(id.reachability), int(NodeIdentity::DIRECT));
        QCOMPARE(id.outbound_connections, 4);
        QVERIFY(id.relay_fallback_eligible);
    }

    void replaces_optional_connections_and_punch_counters_on_every_sample() {
        TestablePoller p;
        QSignalSpy spy(&p, &NodePoller::identityUpdated);
        QSignalSpy contribution(&p, &NodePoller::contributionStatsUpdated);
        p.feed("getnetworkinfo", QJsonDocument::fromJson(R"({
          "networkactive":true,"connections":4,"connections_in":1,"connections_out":3,
          "direct_inbound_observed":false,"relay_fallback_eligible":true,
          "relay":{"registered":["relay1"],"directory":{"entries":7,"grace_pending":2},"hints":{"received_self":92}},
          "dynamic_p2p":{"peers":{"relay_peer_connections":4}},
          "broadcasts":{"direct_messages":41,"relay_messages":5,"signed_relay_messages":18,"last_sent_at":1776384000},
          "quic_transport":{"listening":true,"sessions":1,"relay_data_ready":false},
          "nat":{"mapping":"endpoint_dependent","servers":2},
          "port_mapping":{"requested":true,"active":false},
          "self_reachability":[{"transport":"tcp","state":"verified"},{"transport":"tcp","state":"unverified"},
            {"transport":"quic","state":"verifying"}],
          "hole_punch":{"attempts":8,"succeeded":3,"skipped":2,"last_skip_reason":"endpoint_dependent","failed":{"timeout":1,"refused":1,"mismatch":1},
            "by_family":{"ipv4":{"attempts":6,"succeeded":3}}}
        })").object());
        const auto id = spy.last().at(0).value<NodeIdentity>();
        QCOMPARE(id.connections, 4);
        QCOMPARE(id.inbound_connections, 1);
        QVERIFY(!id.direct_inbound_observed);
        QCOMPARE(id.registered_relays, 1);
        QCOMPARE(id.registrants_count, 7);
        QCOMPARE(id.grace_count, 2);
        QCOMPARE(id.tcp, NodeIdentity::Verified);
        QCOMPARE(id.quic, NodeIdentity::Verifying);
        QCOMPARE(id.quic_sessions, 1);
        QVERIFY(id.relay_data_ready == false);
        QCOMPARE(id.stun_replies, 2);
        QVERIFY(id.mapping_requested == true && id.mapping_active == false);
        QCOMPARE(id.nat_mapping, QString("endpoint_dependent"));
        QVERIFY(id.punch.valid());
        QCOMPARE(id.punch.ipv4Succeeded, 3);
        QCOMPARE(id.punch.ipv6Succeeded, -1);
        QCOMPARE(id.punch.timeout, 1);
        QCOMPARE(id.punch.mismatch, 1);
        QCOMPARE(id.punch.refused, 1);
        QCOMPARE(id.punch.skipped, 2);
        QCOMPARE(id.punch.lastSkipReason, QString("endpoint_dependent"));
        QVERIFY(id.broadcasts.valid());
        QCOMPARE(id.broadcasts.direct, 41);
        QCOMPARE(id.broadcasts.relay, 5);
        QCOMPARE(id.broadcasts.signedRelay, 18);
        QCOMPARE(id.broadcasts.lastSentAt, 1776384000);
        using dinero::qt::dashboard::ContributionStats;
        QCOMPARE(contribution.last().at(0).value<ContributionStats>().hints_sent, 23);
        p.feed("getnetworkinfo", QJsonObject{{"networkactive",true},{"relay_fallback_eligible",true}});
        const auto next = spy.last().at(0).value<NodeIdentity>();
        QVERIFY(!next.punch.valid());
        QVERIFY(next.punch.lastSkipReason.isEmpty());
        QVERIFY(!next.broadcasts.valid());
        QCOMPARE(contribution.last().at(0).value<ContributionStats>().hints_sent, -1);
        QCOMPARE(next.quic_sessions, -1);
        QVERIFY(!next.relay_data_ready.has_value());
        QCOMPARE(next.stun_replies, -1);
        QCOMPARE(next.registered_relays, -1);
        QCOMPARE(next.tcp, NodeIdentity::NotReported);
        QCOMPARE(next.reachability, NodeIdentity::UNKNOWN);
        QCOMPARE(next.grace_count, 0);
    }

    void our_height_is_not_a_peer_estimate() {
        TestablePoller p;
        QSignalSpy spy(&p, &NodePoller::chainInfoUpdated);
        p.feed("getblockchaininfo", QJsonObject{{"blocks",100}});
        QCOMPARE(spy.last().at(0).value<ChainInfo>().net_consensus_height, 0);
        p.feed("getpeerinfo", QJsonArray{QJsonObject{{"observed_sync_height",101}}});
        QCOMPARE(spy.last().at(0).value<ChainInfo>().net_consensus_height, 101);
        p.feed("getpeerinfo", QJsonArray{});
        QCOMPARE(spy.last().at(0).value<ChainInfo>().net_consensus_height, 0);
    }

    void parses_onion_service_without_exposing_authentication() {
        TestablePoller p;
        QSignalSpy spy(&p, &NodePoller::onionServiceUpdated);
        QJsonObject onion;
        onion["requested"] = true;
        onion["active"] = true;
        onion["address"] = "examplehiddenservice.onion";
        onion["authentication"] = "SAFECOOKIE /secret/cookie";
        onion["message"] = "restored persistent Tor v3 onion service";
        QJsonObject ni;
        ni["onion_service"] = onion;
        p.feed("getnetworkinfo", ni);

        QCOMPARE(spy.count(), 1);
        const auto status = spy.at(0).at(0).value<OnionServiceStatus>();
        QVERIFY(status.available);
        QVERIFY(status.requested);
        QVERIFY(status.active);
        QCOMPARE(status.address, QString("examplehiddenservice.onion"));
        QVERIFY(!status.message.contains(QStringLiteral("SAFECOOKIE")));
    }

    void missing_onion_service_is_reported_unavailable() {
        TestablePoller p;
        QSignalSpy spy(&p, &NodePoller::onionServiceUpdated);
        p.feed("getnetworkinfo", QJsonObject{});
        QCOMPARE(spy.count(), 1);
        QVERIFY(!spy.at(0).at(0).value<OnionServiceStatus>().available);
    }

    void parses_peers_height_consensus_via_mode() {
        TestablePoller p;
        QSignalSpy spy_chain(&p, &NodePoller::chainInfoUpdated);
        QSignalSpy spy_peers(&p, &NodePoller::peersUpdated);

        QJsonArray peers;
        auto mk = [](const QString& a, qint64 h, int q) {
            QJsonObject o;
            o["addr"]          = a;
            o["synced_blocks"] = double(h);
            o["quality_score"] = q;
            o["inbound"]       = false;
            return o;
        };
        // 203.0.113.7 is a non-fleet peer (TEST-NET-3, reserved) — verifies an
        // unknown host gets no fleet label, including the retired LA address
        // which is no longer a recognized fleet node.
        peers.append(mk("203.0.113.7:20999", 27402, 92));
        peers.append(mk("172.93.167.32:20999", 27402, 88));
        peers.append(mk("173.249.200.59:20999",  27402, 75));
        peers.append(mk("92.118.190.62:20999",  27401, 44));

        p.feed("getpeerinfo", peers);
        QVERIFY(spy_peers.count() >= 1);
        QVERIFY(spy_chain.count() >= 1);

        const auto rows = spy_peers.last().at(0).value<QVector<PeerRow>>();
        QCOMPARE(rows.size(), 4);
        QCOMPARE(rows[0].fleet_name, QString());
        QCOMPARE(rows[1].fleet_name, QString("NA"));
        QCOMPARE(rows[2].fleet_name, QString("SJ"));
        QCOMPARE(rows[3].fleet_name, QString("EU1"));
        QCOMPARE(rows[0].quality_score, 92);

        const auto ci = spy_chain.last().at(0).value<ChainInfo>();
        QCOMPARE(ci.net_consensus_height, qint64(27402));
        QCOMPARE(ci.max_peer_height,      qint64(27402));
    }

    void names_do_not_assign_fleet_membership_or_replace_the_endpoint() {
        TestablePoller poller;
        QSignalSpy rows(&poller, &NodePoller::peersUpdated);
        QSignalSpy maps(&poller, &NodePoller::topologyUpdated);
        const QString addr = "192.0.2.12:20999";
        const QString id(40, 'a');
        QJsonObject peer{{"addr", addr}, {"identity_proven", true}, {"node_id", id},
                         {"subver", "/dinerod:8.3.1 (Archive West)/"}};
        poller.feed("getpeerinfo", QJsonArray{peer});
        QVERIFY(!rows.isEmpty() && !maps.isEmpty());
        const auto peers = rows.last().at(0).value<QVector<PeerRow>>();
        QCOMPARE(peers.size(), 1);
        QCOMPARE(peers[0].public_name, QString("Archive West"));
        QCOMPARE(peers[0].named_node_id, id);
        QVERIFY(peers[0].fleet_name.isEmpty());
        const auto graph = maps.last().at(0).value<dinero::qt::dashboard::TopologySnapshot>();
        QCOMPARE(graph.nodes.size(), 2);
        QCOMPARE(graph.nodes[1].label, QString("Archive West · aaaa…aaaa"));
        QCOMPARE(graph.nodes[1].kind, QString("direct"));
        QCOMPARE(graph.nodes[1].endpoint, addr);
        QCOMPARE(graph.nodes[1].named_node_id, id);
        peer["identity_proven"] = false;
        poller.feed("getpeerinfo", QJsonArray{peer});
        const auto unproved = rows.last().at(0).value<QVector<PeerRow>>();
        QVERIFY(unproved[0].public_name.isEmpty());
    }

    void server_labels_belong_to_known_endpoints_only() {
        TestablePoller poller;
        QSignalSpy samples(&poller, &NodePoller::peersUpdated);
        QSignalSpy maps(&poller, &NodePoller::topologyUpdated);
        const auto peer = [](QString addr, QString name) {
            return QJsonObject{{"addr", addr}, {"identity_proven", true}, {"node_id", QString(40, 'c')},
                               {"subver", QString("/dinerod:8.3.1 (%1)/").arg(name)}};
        };
        const QString other = "192.0.2.40:20999";
        for (const auto name : {"SJ", "na", "Eu1", "S-J", "N A", "e_u_1", "SJ Server", "West-NA",
                                "EU1_backup", "This node", "Local Node", "Network Peer 1", "Private Peer"}) {
            poller.feed("getpeerinfo", QJsonArray{peer(other, name)});
            QVERIFY(!samples.isEmpty() && !maps.isEmpty());
            const auto row = samples.last()[0].value<QVector<PeerRow>>().at(0);
            QVERIFY2(row.public_name.isEmpty(), name);
            QVERIFY(row.named_node_id.isEmpty() && row.fleet_name.isEmpty());
            const auto graph = maps.last()[0].value<dinero::qt::dashboard::TopologySnapshot>();
            QCOMPARE(graph.nodes.at(1).label, other);
            QCOMPARE(graph.nodes.at(1).kind, QString("direct"));
        }
        poller.feed("getpeerinfo", QJsonArray{
            peer("173.249.200.59:20999", "NA"),
            peer("172.93.167.32:20999", "Other name"),
            peer("92.118.190.62:20999", "SJ"),
            peer(other, "Nashville")});
        const auto peers = samples.last()[0].value<QVector<PeerRow>>();
        const auto graph = maps.last()[0].value<dinero::qt::dashboard::TopologySnapshot>();
        const QStringList expected{"SJ", "NA", "EU1"};
        for (int i = 0; i < 3; ++i) {
            QCOMPARE(peers.at(i).fleet_name, expected.at(i));
            QVERIFY(peers.at(i).public_name.isEmpty());
            QCOMPARE(graph.nodes.at(i+1).label, expected.at(i));
            QCOMPARE(graph.nodes.at(i+1).kind, QString("fleet"));
        }
        QCOMPARE(peers.at(3).public_name, QString("Nashville"));
    }

    void polling_never_collapses_a_live_map_while_waiting_for_peers() {
        QTemporaryDir dir;
        QTcpServer endpoint;
        QVERIFY(dir.isValid() && endpoint.listen(QHostAddress::LocalHost));
        RpcClient rpc(nullptr, dir.path());
        rpc.setEndpoint(QUrl(QString("http://127.0.0.1:%1/").arg(endpoint.serverPort())));
        NodePoller poller(&rpc);
        QSignalSpy maps(&poller, &NodePoller::topologyUpdated);
        const auto paths = [&] {
            return maps.last().at(0).value<dinero::qt::dashboard::TopologySnapshot>().edges.size();
        };
        const QJsonArray peers{QJsonObject{{"addr", "192.0.2.1:20999"}}};
        Q_EMIT rpc.rpcResult("getpeerinfo", peers);
        QVERIFY(!maps.isEmpty());
        QCOMPARE(paths(), 1);

        // Begin a real poll. Supply the other replies before getpeerinfo.
        poller.start();
        poller.stop();
        Q_EMIT rpc.rpcResult("getnetworkinfo", QJsonObject{{"connections", 1}});
        QCOMPARE(paths(), 1);
        Q_EMIT rpc.rpcResult("relay_hints.list", QJsonObject{});
        QCOMPARE(paths(), 1);
        Q_EMIT rpc.rpcResult("getpeerinfo", QJsonArray{});
        QCOMPARE(paths(), 0);

        Q_EMIT rpc.rpcResult("getpeerinfo", peers);
        Q_EMIT rpc.rpcError("getpeerinfo", -1, "offline");
        QCOMPARE(paths(), 0);
        Q_EMIT rpc.rpcResult("getpeerinfo", peers);
        Q_EMIT rpc.rpcError("getnetworkinfo", -1, "offline");
        QCOMPARE(paths(), 0);
        Q_EMIT rpc.rpcResult("getpeerinfo", peers);
        rpc.setDatadir(dir.filePath("other"));
        QCOMPARE(paths(), 0);
    }

    void degraded_after_three_consecutive_failures() {
        TestablePoller p;
        QSignalSpy spy(&p, &NodePoller::daemonStateChanged);

        auto fail = [&] {
            QMetaObject::invokeMethod(&p, "onRpcResponse",
                Q_ARG(QString, "getnetworkinfo"),
                Q_ARG(QJsonValue, QJsonValue()),
                Q_ARG(QString, QString("connection refused")));
        };

        fail();
        p.feed("mining.status", QJsonObject{{"mining",true}});
        QCOMPARE(spy.count(), 0);
        fail();
        p.feed("wallet.getbalance", QJsonObject{{"confirmed",1}});
        QCOMPARE(spy.count(), 0);
        fail();
        QCOMPARE(spy.count(), 1);
        QCOMPARE(spy.last().at(0).toBool(), false);
        p.feed("getmempoolinfo", QJsonObject{{"size",3}});
        QCOMPARE(spy.count(), 1);
        p.feed("getnetworkinfo", QJsonObject{{"connections",3}});
        QCOMPARE(spy.count(), 2);
        QCOMPARE(spy.last().at(0).toBool(), true);
    }
};

QTEST_MAIN(TestNodePoller)
#include "test_node_poller.moc"
