#include <QHeaderView>
#include <QtTest/QtTest>
#include <QCheckBox>
#include <QGroupBox>
#include <QRadioButton>
#include <QVBoxLayout>
#include <QTabWidget>
#include <QImage>
#include <QPixmap>
#include <QPainter>
#include <QSettings>
#include <QTemporaryDir>
#include <QNetworkReply>
#include <QNetworkAccessManager>
#include <QTcpServer>
#include "chromestyle.h"
#include "desktopstyle.h"
#include "networkpulse.h"
#include "rewardsteps.h"
#include "mainwindow.h"
#include "rpcclient.h"
#include "connection_manager.h"
#include "inforow.h"
#include <QMap>
#include <QLabel>
#include <QProgressBar>
#include <QSignalSpy>
#include <QLineEdit>
#include <QTextEdit>
#include <QTableWidget>
#include <QScrollArea>
#include <QScrollBar>
#include <QComboBox>
#include <QToolTip>
#include <QPushButton>
#include <QHelpEvent>
#include <QTabBar>
#include <QJsonArray>
#include <QJsonObject>
#include <QNetworkProxy>
#include <QFile>
#include <QDir>

// The Overview tab must never start or clean up daemon processes.
void killStaleDinerodByPort() { qFatal("Unexpected daemon cleanup in overview layout test"); }

namespace {
// Twelve peers as a node lists them: four inbound, eight outbound.
QJsonArray somePeers(qint64 now) {
    QJsonArray list;
    const auto add = [&](const QString& addr, bool inbound, const QString& agent, int best, int checked) {
        const int n = int(list.size());
        list.append(QJsonObject{{"addr", addr}, {"inbound", inbound}, {"subver", agent}, {"startingheight", best > 0 ? 218000 : 0},
                                {"best_known_height", best}, {"synced_headers", best}, {"synced_blocks", best}, {"validated_height", checked},
                                {"conntime", double(now - 4000 * (n + 1))}, {"lastrecv", double(now - 3 * n)}});
    };
    for (int i = 1; i <= 7; ++i)
        add(QString("203.0.113.%1:20999").arg(i), false, i == 5 ? "/dinerod:a1b2c3d4/" : "/dinerod:05dc10ba2/", i == 5 ? 220040 : 220049, i == 5 ? 219900 : 220048);
    add("198.51.100.20:20999", false, "/dinerod:unknown/", 220049, 220049);
    add("2001:db8::7:51123", true, "/dinerod:8.3.1/", 220049, 220049);
    add("203.0.113.8:49152", true, "/DineroDPI:1.4.0/", 0, -1);
    add("198.51.100.77:50001", true, "/dinerod:05dc10ba2/", 220049, 220049);
    add("relay:ab12:7:0", true, "/dinerod:05dc10ba2/", 220049, 220047);
    return list;
}
}

class OverviewColumnsTest : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void cleanup() {
        QNetworkProxy::setApplicationProxy(QNetworkProxy::NoProxy);
    }
    void connectionHealthChecksUseTheSelectedRpcEndpoint() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QTcpServer endpoint, sink;
        QVERIFY(endpoint.listen(QHostAddress::LocalHost));
        QVERIFY(sink.listen(QHostAddress::LocalHost));
        const QUrl isolated(QString("http://127.0.0.1:%1/").arg(endpoint.serverPort()));
        qputenv("DINERO_RPC_URL", isolated.toString().toUtf8());
        // The sink is a process-local proxy. Any accidental request to the
        // default RPC port is trapped here instead of reaching a live node.
        QNetworkProxy::setApplicationProxy(QNetworkProxy(QNetworkProxy::HttpProxy,
            QStringLiteral("127.0.0.1"), sink.serverPort()));
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
        MainWindow window(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        auto* rpc = window.findChild<RpcClient*>();
        auto* health = window.findChild<ConnectionManager*>();
        QVERIFY(rpc && health);
        QCOMPARE(rpc->currentServer(), isolated.toString());
        QCOMPARE(QUrl(health->daemonUrl()), isolated);
    }
    void rightColumnPanelsShareOneEdgeAndWidth() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QTcpServer endpoint;
        QVERIFY(endpoint.listen(QHostAddress::LocalHost));
        qputenv("DINERO_RPC_URL", QString("http://127.0.0.1:%1/").arg(endpoint.serverPort()).toUtf8());
        QCoreApplication::setOrganizationName("DineroOverviewColumnsTest");
        QCoreApplication::setApplicationName("IsolatedOverviewColumns");
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
        QSettings().setValue("updates/check_enabled", false);

        MainWindow window(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        if (auto* rpc = window.findChild<RpcClient*>()) {
            rpc->setDatadir(dir.path());
            rpc->setEndpoint(QUrl(QString("http://127.0.0.1:%1/").arg(endpoint.serverPort())));
        }
        QVERIFY(!QPixmap(":/ui-icons/sync-ready.png").isNull());
        window.onBlockchainSyncUpdate(100, 100);
        QVERIFY(window.lblSyncProgress_->text().contains(":/ui-icons/sync-ready.png"));

        auto box = [&](const QString& title) -> QGroupBox* {
            for (auto* g : window.findChildren<QGroupBox*>())
                if (g->title().replace("&&", "&").compare(title, Qt::CaseInsensitive) == 0) return g;
            return nullptr;
        };
        QGroupBox* payments = box("Recent payments");
        QGroupBox* rewards = box("My mining rewards");
        QGroupBox* peers = window.findChild<QGroupBox*>("overviewPeersCard");
        QGroupBox* resources = box("Resources & mining");
        QGroupBox* info = window.findChild<QGroupBox*>("overviewCoinsCard");
        QGroupBox* mempool = window.findChild<QGroupBox*>("overviewMempoolCard");
        QGroupBox* node = box("Node operation");
        QVERIFY(payments && rewards && peers && resources && info && mempool && node);
        auto* live = window.findChild<NetworkPulse*>("desktopLive");
        auto* hero = window.findChild<QWidget*>("desktopHero");
        QVERIFY(live && hero);
        // The live row shows the newest blocks; the list of them is in the Explorer.
        QGroupBox* blocks = box("Latest Blocks");
        QVERIFY(blocks && blocks->window() == window.explorerWindow_);
        QVERIFY(blocks->isAncestorOf(window.tblRecentBlocks_));
        // What only a technician reads is in My node.
        QVERIFY(!box("v7 Consensus Health"));

        for (const QSize size : {QSize(1440, 1000), QSize(1100, 900), QSize(1920, 1200)}) {
            window.resize(size);
            window.show();
            QVERIFY(QTest::qWaitForWindowExposed(&window));
            QCoreApplication::processEvents();

            auto left = [&](QWidget* w) { return w->mapTo(&window, QPoint(0, 0)).x(); };
            auto top = [&](QWidget* w) { return w->mapTo(&window, QPoint(0, 0)).y(); };
            const QString at = QString(" at %1x%2").arg(size.width()).arg(size.height());
            // The user's own money comes first: payments and rewards side by
            // side, then peers and mining, then the coins.
            QVERIFY2(top(live) >= top(hero) + hero->height(), qPrintable("live row below the balance" + at));
            QVERIFY2(top(payments) >= top(live) + live->height(), qPrintable("payments below the live row" + at));
            for (auto* w : {peers, info}) {
                QVERIFY2(qAbs(left(w) - left(payments)) <= 1, qPrintable(w->title() + " left edge" + at));
                QVERIFY2(qAbs(w->width() - payments->width()) <= 1, qPrintable(w->title() + " width" + at));
            }
            for (auto* w : {resources, mempool}) {
                QVERIFY2(qAbs(left(w) - left(rewards)) <= 1, qPrintable(w->title() + " left edge" + at));
                QVERIFY2(qAbs(w->width() - rewards->width()) <= 1, qPrintable(w->title() + " width" + at));
            }
            QVERIFY2(left(rewards) > left(payments) + payments->width(), qPrintable("rewards beside payments" + at));
            for (const auto& [one, other] : {std::pair{payments, rewards}, std::pair{peers, resources}, std::pair{info, mempool}}) {
                QCOMPARE(top(one), top(other));
                QCOMPARE(one->height(), other->height());
            }
            QVERIFY2(top(peers) >= top(payments) + payments->height(), qPrintable("peers below payments" + at));
            QVERIFY2(top(resources) >= top(rewards) + rewards->height(), qPrintable("mining below rewards" + at));
            QVERIFY2(top(info) >= top(peers) + peers->height(), qPrintable("coins below peers" + at));
            QVERIFY2(top(mempool) >= top(resources) + resources->height(), qPrintable("mempool below mining" + at));
            QVERIFY2(top(node) >= top(info) + info->height(), qPrintable("node operation last" + at));
            // The peers summary ("3 peers · 3 outbound…") keeps its natural
            // height; extra row height goes to the peers table, not the labels.
            auto* peersCount = window.findChild<QLabel*>("overviewPeersCount");
            QVERIFY(peersCount);
            QVERIFY2(peersCount->height() <= peersCount->sizeHint().height() + 4,
                     qPrintable(QString("peers summary is %1 px tall").arg(peersCount->height()) + at));
            // Optional visual check: OVERVIEW_SNAPSHOT_DIR=/path saves one PNG per size.
            const QString snapshotDir = qEnvironmentVariable("OVERVIEW_SNAPSHOT_DIR");
            if (!snapshotDir.isEmpty())
                window.grab().save(QString("%1/overview-%2.png").arg(snapshotDir).arg(size.width()));
        }
    }
    void theLiveRowShowsTheNetwork() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QTcpServer endpoint;
        QVERIFY(endpoint.listen(QHostAddress::LocalHost));
        qputenv("DINERO_RPC_URL", QString("http://127.0.0.1:%1/").arg(endpoint.serverPort()).toUtf8());
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
        MainWindow window(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        auto* rpc = window.findChild<RpcClient*>();
        auto* live = window.findChild<NetworkPulse*>("desktopLive");
        QVERIFY(rpc && live);
        auto* ribbon = live->ribbon();
        const auto said = [&](const char* name) { return live->findChild<QLabel*>(name)->text(); };
        window.resize(1440, 1000);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        QVERIFY(live->isVisible());
        QCOMPARE(said("overviewLiveHeight"), QString("—"));
        QCOMPARE(said("overviewLiveStatus"), QString("Waiting for your node"));

        const auto chain = [&](int blocks, int headers) {
            Q_EMIT rpc->rpcResult("blockchain.getinfo", QJsonObject{{"blocks", blocks}, {"headers", headers}, {"chain", "main"}});
        };
        const auto now = QDateTime::currentSecsSinceEpoch();
        const auto fill = [&](int tip, qint64 newest) {
            for (int i = 0; i < 12; ++i)
                ribbon->setBlock({tip - i, newest - i * 55 - i % 3 * 20, 1 + i * 7 % 5, QString("hash%1").arg(tip - i)});
        };
        auto* bar = live->findChild<QProgressBar*>("overviewLiveProgress");
        QVERIFY(bar);
        const QString pictures = qEnvironmentVariable("OVERVIEW_SNAPSHOT_DIR");
        const auto picture = [&](const char* name) {
            QCoreApplication::processEvents();
            if (!pictures.isEmpty()) window.grab().save(QString("%1/live-%2.png").arg(pictures, name));
        };

        // Behind: how far, and no search for a next block.
        chain(151234, 220050);
        fill(151234, now - 9000000);
        QCOMPARE(said("overviewLiveHeight"), QString("151,234"));
        QCOMPARE(said("overviewLiveNetwork"), QString("220,050"));
        QCOMPARE(said("overviewLiveStatus"), QString("Syncing 68.7%, 68,816 blocks to go"));
        QVERIFY(!bar->isHidden());
        QCOMPARE(bar->value(), 687);
        picture("syncing");

        Q_EMIT rpc->rpcResult("getnetworkinfo", QJsonObject{{"connections", 12}, {"connections_in", 4}, {"connections_out", 8}, {"networkactive", true}});
        window.setOverviewNetworkHashrate(1.24e9, {});
        window.updateEconomics(QJsonObject{{"current_halving_epoch", 0}, {"halving_interval", 1314000}, {"next_block_reward_din", "100.00000000"}, {"block_time_seconds", 60},
                                           {"initial_reward_din", "100.00000000"}, {"tail_emission_una", 50000000}});
        live->setFact(NetworkPulse::Waiting, "3");
        Q_EMIT rpc->rpcResult("economics.getsupply", QJsonObject{{"total_issued_din", "22005000.00000000"}});
        chain(220049, 220049);
        QVERIFY(!ribbon->sliding());  // caught up in one step: nothing was just found
        fill(220049, now - 42);
        Q_EMIT rpc->rpcResult("getpeerinfo", somePeers(now));
        QCOMPARE(said("overviewLivePeerCount"), QString("12"));
        QCOMPARE(said("overviewLiveInbound"), QString("4 inbound"));
        QCOMPARE(said("overviewLiveOutbound"), QString("8 outbound"));
        QCOMPARE(said("overviewLiveFact2"), QString("100 DIN"));
        QVERIFY(said("overviewLiveFact0").contains("1.24"));
        QVERIFY(!said("overviewLiveFact3").contains("—"));
        chain(220049, 220049);
        QCOMPARE(said("overviewLiveStatus"), QString("Up to date"));
        QVERIFY(bar->isHidden());
        QVERIFY(ribbon->visibleBlocks() >= 4);
        picture("ready");

        // Its own height beside the one of the network. A node that stopped
        // knows no newer headers; its peers do.
        QCOMPARE(said("overviewLiveHeight"), QString("220,049"));
        QCOMPARE(said("overviewLiveNetwork"), QString("220,049"));
        chain(219975, 219975);
        Q_EMIT rpc->rpcResult("getpeerinfo", somePeers(now));
        QCOMPARE(said("overviewLiveHeight"), QString("219,975"));
        QCOMPARE(said("overviewLiveNetwork"), QString("220,048"));  // what most of them have checked
        QCOMPARE(said("overviewLiveStatus"), QString("Syncing 99.9%, 73 blocks to go"));
        picture("behind");
        chain(220049, 220049);
        fill(220049, now - 42);
        QCOMPARE(said("overviewLiveStatus"), QString("Up to date"));
        // One peer that names a height nobody else has changes nothing.
        auto boasting = somePeers(now);
        auto boast = boasting.at(0).toObject();
        boast["validated_height"] = 999999;
        boasting[0] = boast;
        Q_EMIT rpc->rpcResult("getpeerinfo", boasting);
        QCOMPARE(said("overviewLiveNetwork"), QString("220,049"));
        QCOMPARE(said("overviewLiveStatus"), QString("Up to date"));
        Q_EMIT rpc->rpcResult("getpeerinfo", somePeers(now));

        // The next block slides in from the open slot, once.
        const auto slot = ribbon->tile(220049);
        chain(220050, 220050);
        QVERIFY(ribbon->sliding());
        QVERIFY(ribbon->tile(220050).left() > slot.left());
        ribbon->setBlock({220050, now, 3, "hash220050"});
        QTRY_VERIFY(!ribbon->sliding());
        QCOMPARE(ribbon->tile(220050), slot);
        chain(220050, 220050);
        QVERIFY(!ribbon->sliding());

        // A reward of this wallet is on its block; another wallet does not show it.
        Q_EMIT rpc->rpcResult(window.miningRewardsReplyAlias(), QJsonArray{
            QJsonObject{{"type", "mined"}, {"category", "immature"}, {"amount", 100.0}, {"confirmations", 3}, {"time", double(now)}, {"height", 220048}}});
        QVERIFY(ribbon->describe(220048).contains("This block paid you 100 DIN"));
        QVERIFY(!ribbon->describe(220049).contains("paid you"));
        picture("reward");
        if (!pictures.isEmpty()) {
            // The whole page, longer than any window.
            window.setOverviewLocalHashrate(2.6e7, {});
            const auto paid = [&](const char* type, double amount, int confirmations) {
                return QJsonObject{{"type", type}, {"amount", amount}, {"confirmations", confirmations}, {"time", double(now - 7200)}};
            };
            Q_EMIT rpc->rpcResult(window.recentPaymentsReplyAlias(), QJsonArray{paid("received", 25, 1), paid("sent", -12.5, 40), paid("received", 300, 900)});
            QTest::qWait(300);
            live->parentWidget()->grab().save(pictures + "/live-page.png");
        }
        DesktopStyle::refresh();
        QSettings().setValue("desktop/theme", "light");
        DesktopStyle::refresh();
        picture("day");
        if (!pictures.isEmpty()) live->parentWidget()->grab().save(pictures + "/live-page-day.png");
        QSettings().remove("desktop/theme");
        DesktopStyle::refresh();
        window.resize(1100, 800);
        picture("narrow");
        if (!pictures.isEmpty()) live->parentWidget()->grab().save(pictures + "/live-page-narrow.png");
        QVERIFY(ribbon->visibleBlocks() >= 2);

        // One click opens the block.
        QSignalSpy opened(ribbon, &BlockRibbon::opened);
        ribbon->disconnect(&window);
        QTest::mouseClick(ribbon, Qt::LeftButton, {}, ribbon->tile(220050).center().toPoint());
        QCOMPARE(opened.size(), 1);
        QCOMPARE(opened.first().first().toString(), QString("hash220050"));

        // The list of recent blocks feeds the row.
        window.explorerRecentBlockRows_.insert("abcd", 0);
        window.tblRecentBlocks_->setRowCount(1);
        window.displayExplorerBlock(QJsonObject{{"hash", "abcd"}, {"height", 220050}, {"time", double(now - 5)}, {"tx", QJsonArray{"a", "b"}}}, false);
        QVERIFY(ribbon->describe(220050).contains("Transactions: 2"));

        // A shorter chain takes its blocks away; a tip that is hours old is not "up to date".
        chain(220048, 220048);
        QCOMPARE(ribbon->describe(220050), QString("Block 220,050"));
        ribbon->setBlock({220048, now - 3 * 3600, 1, "old"});
        chain(220048, 220048);
        QCOMPARE(said("overviewLiveStatus"), QString("Looking for newer blocks"));

        window.clearWalletScopedUiState();
        QVERIFY(!ribbon->describe(220048).contains("paid you"));
        // Nothing looks current once the node is gone.
        live->setOffline();
        QCOMPARE(said("overviewLiveHeight"), QString("—"));
        QCOMPARE(said("overviewLiveNetwork"), QString("—"));
        QCOMPARE(said("overviewLivePeerCount"), QString("—"));
        QCOMPARE(said("overviewLiveFact0"), QString("—"));
        QCOMPARE(ribbon->visibleBlocks(), 0);
        // Back at the same block: its details are asked for again.
        chain(220048, 220048);
        window.explorerRecentBlockRows_.clear();
        chain(220048, 220048);
        QVERIFY(window.explorerRecentBlockRows_.isEmpty());  // known, not asked twice
        window.onDaemonDisconnected();
        chain(220048, 220048);
        QVERIFY(window.explorerRecentBlockRows_.contains("220048"));
    }
    void peerNamesAreDisplayOnly() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QTcpServer endpoint;
        QVERIFY(endpoint.listen(QHostAddress::LocalHost));
        qputenv("DINERO_RPC_URL", QString("http://127.0.0.1:%1/").arg(endpoint.serverPort()).toUtf8());
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
        MainWindow window(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        auto* rpc = window.findChild<RpcClient*>();
        auto* list = window.tblPeersOverview_;
        auto* full = window.tblPeers_;
        QVERIFY(rpc && list && full);
        const QString addr = "192.168.23.14:20999";
        const QString id(40, 'b');
        QJsonObject peer{{"addr", addr}, {"subver", "/dinerod:05dc10ba2 (Archive West)/"},
                         {"node_id", id}, {"identity_proven", true}};
        const auto refresh = [&] { Q_EMIT rpc->rpcResult("getpeerinfo", QJsonArray{peer}); };
        refresh();
        for (auto* item : {list->item(0, 0), full->item(0, 1)}) {
            QVERIFY(item);
            QCOMPARE(item->text(), QString("Archive West · bbbb…bbbb"));
            QCOMPARE(item->data(Qt::UserRole).toString(), addr);
            QVERIFY(item->toolTip().contains("Private Peer"));
            QVERIFY(item->toolTip().contains(addr));
            QVERIFY(item->toolTip().contains(id));
        }
        QCOMPARE(list->item(0, 6)->text(), QString("Dinero Core 8.3.0"));
        QCOMPARE(full->item(0, 3)->text(), list->item(0, 6)->text());
        peer["identity_proven"] = false;
        refresh();
        QCOMPARE(list->item(0, 0)->text(), QString("Private Peer"));
        peer["identity_proven"] = true;
        for (const auto& bad : {"<b>text</b>", "bad/name", "x) (y", "a  b", " space",
                                "0123456789012345678901234", "line\nbreak"}) {
            peer["subver"] = QString("/dinerod:05dc10ba2 (%1)/").arg(bad);
            refresh();
            QCOMPARE(list->item(0, 0)->text(), QString("Private Peer"));
        }
        peer["addr"] = "203.0.113.7:20999";
        for (const auto name : {"SJ", "Na", "eu1", "S J", "NA-backup", "EU_1", "This node"}) {
            peer["subver"] = QString("/dinerod:05dc10ba2 (%1)/").arg(name);
            refresh();
            QCOMPARE(list->item(0, 0)->text(), QString("Network Peer 1"));
            QCOMPARE(full->item(0, 1)->text(), QString("Network Peer 1"));
            QCOMPARE(list->item(0, 6)->text(), QString("Dinero Core 8.3.0"));
            QCOMPARE(full->item(0, 3)->text(), QString("Dinero Core 8.3.0"));
        }
        peer["addr"] = "173.249.200.59:20999";
        peer["subver"] = "/dinerod:8.3.1 (Other name)/";
        refresh();
        QCOMPARE(list->item(0, 0)->text(), QString("SJ · US-West"));
        QCOMPARE(full->item(0, 1)->text(), QString("SJ · US-West"));
        peer["addr"] = "203.0.113.7:20999";
        peer["subver"] = "/dinerod:8.3.1 (Relay-2_West)/";
        refresh();
        QCOMPARE(list->item(0, 0)->text(), QString("Relay-2_West · bbbb…bbbb"));
        peer["node_id"] = QString(40, 'a');
        refresh();
        QCOMPARE(list->item(0, 0)->text(), QString("Relay-2_West · aaaa…aaaa"));
        QCOMPARE(full->item(0, 1)->text(), list->item(0, 0)->text());
        peer.remove("node_id");
        refresh();
        QCOMPARE(list->item(0, 0)->text(), QString("Network Peer 1"));
    }
    void currentPeersFirst() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QTcpServer endpoint;
        QVERIFY(endpoint.listen(QHostAddress::LocalHost));
        qputenv("DINERO_RPC_URL", QString("http://127.0.0.1:%1/").arg(endpoint.serverPort()).toUtf8());
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
        MainWindow window(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        auto* rpc = window.findChild<RpcClient*>();
        QVERIFY(rpc && window.tblPeersOverview_ && window.tblPeers_);
        const auto peer = [](const QString& addr, int checked) {
            return QJsonObject{{"addr", addr + ":20999"}, {"validated_height", checked},
                               {"best_known_height", 250001}, {"synced_headers", 250001}};
        };
        const QJsonArray peers{peer("203.0.113.1", -1), peer("203.0.113.2", 100000),
                               peer("172.93.167.32", 99999), peer("173.249.200.59", 100000),
                               peer("92.118.190.62", 100000), peer("203.0.113.4", 10)};
        Q_EMIT rpc->rpcResult("getpeerinfo", peers);
        for (auto* table : {window.tblPeersOverview_, window.tblPeers_}) {
            const int column = table == window.tblPeersOverview_ ? 0 : 1;
            const auto addr = [&](int row) { return table->item(row, column)->data(Qt::UserRole).toString(); };
            QCOMPARE(table->rowCount(), 6);
            QVERIFY(addr(0) == "173.249.200.59:20999" || addr(0) == "92.118.190.62:20999");
            QVERIFY(addr(1) == "173.249.200.59:20999" || addr(1) == "92.118.190.62:20999");
            QVERIFY(addr(0) != addr(1));
            QCOMPARE(addr(2), QString("203.0.113.2:20999"));
            QCOMPARE(addr(3), QString("172.93.167.32:20999"));
            QCOMPARE(addr(4), QString("203.0.113.4:20999"));
            QCOMPARE(addr(5), QString("203.0.113.1:20999"));
        }
    }
    void everyPeerIsInTheList() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QTcpServer endpoint;
        QVERIFY(endpoint.listen(QHostAddress::LocalHost));
        qputenv("DINERO_RPC_URL", QString("http://127.0.0.1:%1/").arg(endpoint.serverPort()).toUtf8());
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
        QSettings().setValue("dashboard/advanced_visible", false);
        MainWindow window(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        auto* rpc = window.findChild<RpcClient*>();
        auto* card = window.findChild<QGroupBox*>("overviewPeersCard");
        auto* live = window.findChild<NetworkPulse*>("desktopLive");
        QVERIFY(rpc && card && live);
        auto* list = card->findChild<QTableWidget*>("overviewPeersTable");
        auto* count = card->findChild<QLabel*>("overviewPeersCount");
        auto* range = card->findChild<QLabel*>("overviewPeersRange");
        QVERIFY(list && count && range);
        window.resize(1440, 1400);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        Q_EMIT rpc->rpcResult("blockchain.getinfo", QJsonObject{{"blocks", 220049}, {"headers", 220049}, {"chain", "main"}});

        const auto now = QDateTime::currentSecsSinceEpoch();
        const QString pictures = qEnvironmentVariable("OVERVIEW_SNAPSHOT_DIR");
        const auto show = [&](int wanted) {
            QJsonArray peers = somePeers(now);
            while (peers.size() < wanted) {
                auto more = peers.at(peers.size() % 12).toObject();
                more["addr"] = QString("192.0.2.%1:20999").arg(peers.size());
                peers.append(more);
            }
            int in = 0;
            for (const auto& peer : peers) in += peer.toObject().value("inbound").toBool();
            Q_EMIT rpc->rpcResult("getnetworkinfo", QJsonObject{{"connections", peers.size()}, {"connections_in", in}, {"connections_out", peers.size() - in},
                                                               {"networkactive", true}, {"inbound_observed", true}});
            Q_EMIT rpc->rpcResult("getpeerinfo", peers);
            QCoreApplication::processEvents();
            if (!pictures.isEmpty()) card->grab().save(pictures + QString("/peers-%1.png").arg(wanted));
        };
        const auto cell = [&](const QString& endpoint, int column) {
            for (int r = 0; r < list->rowCount(); ++r)
                if (list->item(r, 0)->data(Qt::UserRole).toString() == endpoint) return list->item(r, column)->text();
            return QString();
        };
        // All of them, not the first five.
        for (const int wanted : {12, 20, 125}) {
            show(wanted);
            QCOMPARE(list->rowCount(), wanted);
            QCOMPARE(count->text(), QString("%1 peers").arg(wanted));
            QTRY_COMPARE(range->text(), QString("1–6 of %1").arg(wanted));
            QCOMPARE(list->rowAt(0), 0);
            QCOMPARE(list->rowAt(list->viewport()->height() - 1), 5);
            for (int r = 0; r < wanted; ++r)
                for (int column = 0; column < 7; ++column) QVERIFY(list->item(r, column) && !list->item(r, column)->text().isEmpty());
        }
        QCOMPARE(cell("203.0.113.1:20999", 6), QString("Dinero Core 8.3.0"));
        QCOMPARE(cell("2001:db8::7:51123", 6), QString("Dinero Core 8.3.1"));
        QCOMPARE(cell("203.0.113.5:20999", 6), QString("Dinero Core a1b2c3d4"));
        QCOMPARE(cell("203.0.113.5:20999", 5), QString("219900"));  // checked, not announced
        QCOMPARE(cell("203.0.113.8:49152", 5), QString("—"));       // a phone names no height
        // The user's choice to sort by peer name persists on refresh.
        list->sortByColumn(0, Qt::AscendingOrder);
        show(125);
        for (int r = 0; r < 12; ++r) QCOMPARE(list->item(r, 0)->text(), QString("Network Peer %1").arg(r + 1));
        // The list does not jump while it is read.
        list->verticalScrollBar()->setValue(40);
        show(125);
        QCOMPARE(list->verticalScrollBar()->value(), 40);
        QTRY_COMPARE(range->text(), QString("41–46 of 125"));
        list->scrollToBottom();
        QTRY_COMPARE(range->text(), QString("120–125 of 125"));
        list->scrollToTop();
        const auto six = somePeers(now);
        QJsonArray few;
        for (int i = 0; i < 6; ++i) few.append(six.at(i));
        Q_EMIT rpc->rpcResult("getpeerinfo", few);
        QTRY_VERIFY(range->text().isEmpty());
        QCOMPARE(list->rowCount(), 6);
        QCOMPARE(count->text(), QString("6 peers"));
        Q_EMIT rpc->rpcResult("getpeerinfo", QJsonArray());
        QTRY_VERIFY(range->text().isEmpty());
        QCOMPARE(list->rowCount(), 0);
        show(12);
        // Every column has room for its words and wastes none. Where they do
        // not fit side by side the table scrolls, and no column is squeezed.
        const auto readable = [&](int columns) {
            QFont bold = list->horizontalHeader()->font();
            bold.setBold(true);
            for (int column = 0; column < columns; ++column) {
                int words = QFontMetrics(bold).horizontalAdvance(list->horizontalHeaderItem(column)->text()) + 8;
                for (int r = 0; r < list->rowCount(); ++r)
                    words = std::max(words, list->fontMetrics().horizontalAdvance(list->item(r, column)->text()));
                if (list->columnWidth(column) < words || list->columnWidth(column) > words + 40) return false;
            }
            return true;
        };
        window.resize(1920, 1400);
        QTRY_COMPARE(list->horizontalScrollBar()->maximum(), 0);
        QTRY_COMPARE(range->text(), QString("1–6 of 12"));
        QTRY_COMPARE(list->viewport()->height(), 6 * list->verticalHeader()->defaultSectionSize());
        QVERIFY(readable(6));
        QCOMPARE(list->horizontalHeader()->length(), list->viewport()->width());
        list->setMaximumWidth(360);
        QTRY_VERIFY(list->horizontalScrollBar()->maximum() > 0);
        QTRY_COMPARE(range->text(), QString("1–6 of 12"));
        QTRY_COMPARE(list->viewport()->height(), 6 * list->verticalHeader()->defaultSectionSize());
        QVERIFY(readable(7));
        list->horizontalScrollBar()->setValue(list->horizontalScrollBar()->maximum());
        QCoreApplication::processEvents();
        QVERIFY(list->visualItemRect(list->item(0, 6)).right() <= list->viewport()->width());
        list->setMaximumWidth(QWIDGETSIZE_MAX);
        window.resize(1440, 1400);
        QTRY_VERIFY(list->horizontalHeader()->length() >= list->viewport()->width());

        // A peer that is behind stands out, and can be read on a light table too.
        const auto behind = [&] {
            for (int r = 0; r < list->rowCount(); ++r)
                if (list->item(r, 5)->text() == "219900") return list->item(r, 5)->foreground().color();
            return QColor();
        };
        QCOMPARE(behind().name(), QString("#d9b36a"));
        QSettings().setValue("desktop/theme", "light");
        DesktopStyle::refresh();
        show(12);
        QVERIFY2(behind().isValid() && behind().lightness() < 100, qPrintable(behind().name()));
        QSettings().remove("desktop/theme");
        DesktopStyle::refresh();
        show(12);

        // The counts have room for their words.
        for (const char* name : {"overviewLiveInbound", "overviewLiveOutbound"}) {
            auto* words = live->findChild<QLabel*>(name);
            QTRY_VERIFY2(words->width() >= words->sizeHint().width(), qPrintable(words->text()));
        }
        // The number of peers and the button open the full list in My node,
        // also when its details were folded.
        auto* number = live->findChild<QPushButton*>("overviewLivePeers");
        auto* details = card->findChild<QPushButton*>("overviewPeerDetails");
        QVERIFY(details && number && number->accessibleName().contains("Show all peers"));
        for (auto* button : {number, details}) {
            QTest::mouseClick(button, Qt::LeftButton, {}, button->rect().center());
            auto* node = window.findChild<QWidget*>("desktopNode");
            QVERIFY(node && node->isVisible());
            auto* pages = node->findChild<QTabWidget*>("nodeDiagnostics");
            QVERIFY(pages->isVisible());
            QCOMPARE(pages->tabText(pages->currentIndex()), QString("Peers"));
            auto* scroll = node->findChild<QScrollArea*>("nodeScroll");
            QTest::qWait(50);
            if (!pictures.isEmpty()) node->grab().save(pictures + "/peers-node.png");
            // It is scrolled to, not somewhere below the edge of the window.
            const int from = pages->mapTo(scroll, QPoint()).y();
            QVERIFY2(from >= 0 && from + pages->height() <= scroll->height(), qPrintable(QString("%1 + %2 of %3").arg(from).arg(pages->height()).arg(scroll->height())));
            node->close();
            QTRY_VERIFY(!window.findChild<QWidget*>("desktopNode"));
        }

        window.onDaemonDisconnected();
        QCOMPARE(count->text(), QString("0 peers"));
        QCOMPARE(list->rowCount(), 0);
    }
    void theMiningCardSaysWhatTheSpeedMeans() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
        MainWindow window(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        const auto said = [&](const char* name) { return window.findChild<QLabel*>(name)->text(); };
        QCOMPARE(said("overviewMiningNote"), QString("This computer is not mining."));
        window.updateEconomics(QJsonObject{{"block_time_seconds", 60}});
        window.setOverviewNetworkHashrate(2e9, {});
        window.setOverviewLocalHashrate(2e7, {});
        QCOMPARE(said("overviewMiningSpeed"), QString("20.00"));
        QCOMPARE(said("overviewMiningUnit"), QString("MH/s"));
        // One block in a hundred, one block a minute.
        QCOMPARE(said("overviewMiningNote"), QString("1% of the network speed. On average one block in %1.").arg(window.chainTiming_.approxDuration(100)));
        window.activeMinerType_ = "sv2_pool";
        window.refreshMiningHeadline();
        QCOMPARE(said("overviewMiningNote"), QString("1% of the network speed."));  // a pool pays by share, not by block
        window.setOverviewLocalHashrate(0, {});
        QCOMPARE(said("overviewMiningNote"), QString("This computer is not mining."));
        QCOMPARE(said("overviewMiningSpeed"), QString("0"));
    }
    void recentPaymentsAreTheWalletsOwnPayments() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QTcpServer endpoint;
        QVERIFY(endpoint.listen(QHostAddress::LocalHost));
        qputenv("DINERO_RPC_URL", QString("http://127.0.0.1:%1/").arg(endpoint.serverPort()).toUtf8());
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
        MainWindow window(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        auto* rpc = window.findChild<RpcClient*>();
        auto* note = window.findChild<QLabel*>("overviewPaymentsNote");
        QVERIFY(rpc && note);
        const auto row = [&](int n) {
            QStringList words;
            for (int c = 0; c < 4; ++c) {
                const auto* cell = window.recentPaymentCells_.at(n * 4 + c);
                if (!cell->isHidden()) words << cell->text();
            }
            return words;
        };
        const auto pay = [](const QString& type, double amount, int confirmations) {
            return QJsonObject{{"type", type}, {"amount", amount}, {"confirmations", confirmations}, {"time", 1767225600}};
        };
        QVERIFY(row(0).isEmpty());

        const QString alias = window.recentPaymentsReplyAlias();
        QJsonArray list{pay("received", 5, 0), pay("sent", -60, 2), pay("mined", 100, 3), pay("received", 5, 1)};
        for (int i = 0; i < 4; ++i) list.append(pay("sent", -1, 500));
        Q_EMIT rpc->rpcResult(alias, list);
        QCOMPARE(row(0).mid(1), QStringList({"Received", "+5.00000000 DIN", "Pending"}));
        QCOMPARE(row(1).mid(1), QStringList({"Sent", "-60.00000000 DIN", "2 of 3 confirmations"}));
        QCOMPARE(row(2).mid(1), QStringList({"Received", "+5.00000000 DIN", "Confirmed"}));  // the reward is not a payment
        QCOMPARE(row(4).size(), 4);
        QCOMPARE(window.recentPaymentCells_.size(), 20);
        QVERIFY(row(0).first().startsWith("20"));
        const QString pictures = qEnvironmentVariable("OVERVIEW_SNAPSHOT_DIR");
        if (!pictures.isEmpty()) {
            window.resize(1440, 1000);
            window.show();
            QVERIFY(QTest::qWaitForWindowExposed(&window));
            QCoreApplication::processEvents();
            window.grab().save(pictures + "/overview-payments.png");
        }
        // The table of all payments is not touched by this reply.
        QCOMPARE(window.tblTransactions_->rowCount(), 0);

        // An error keeps what is shown; an empty wallet says so.
        Q_EMIT rpc->rpcError(alias, -32603, "Legacy transparent wallet is catching up to the selected chain");
        QCOMPARE(row(0).size(), 4);
        QVERIFY(!window.recentPaymentsFromAll_);
        Q_EMIT rpc->rpcResult(alias, QJsonArray{});
        QVERIFY(row(0).isEmpty());
        QCOMPARE(note->text(), QString("Nothing sent or received yet."));
        Q_EMIT rpc->rpcResult(alias, QJsonArray{pay("mined", 100, 3)});
        QVERIFY(row(0).isEmpty());
        QVERIFY(note->text().startsWith("Only mining rewards lately."));

        // A node of an older version does not know the filter: all rows are asked for.
        Q_EMIT rpc->rpcError(alias, -8, "Invalid type. Expected one of: all, mined, sent, received, shield, unshield");
        QVERIFY(window.recentPaymentsFromAll_);

        // Nothing of one wallet stays when another one is opened.
        Q_EMIT rpc->rpcResult(alias, list);
        QCOMPARE(row(0).size(), 4);
        window.clearWalletScopedUiState();
        QVERIFY(row(0).isEmpty());
        QVERIFY(window.recentPaymentsReplyAlias() != alias);
        Q_EMIT rpc->rpcResult(alias, list);
        QVERIFY(row(0).isEmpty());
    }
    void textAndBoxesCanBeSeenOnACard() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
        QWidget page;
        page.setStyleSheet(appPageStyle());
        QGroupBox card("Card", &page);
        QVBoxLayout column(&card);
        QLabel text(" ");
        QWidget holder;
        QVBoxLayout inside(&holder);
        QLabel nested(" ");
        QCheckBox box(" ");
        QRadioButton dot(" ");
        inside.addWidget(&nested);
        for (QWidget* w : std::initializer_list<QWidget*>{&text, &holder, &box, &dot}) column.addWidget(w);
        page.resize(300, 260);
        card.setGeometry(10, 10, 280, 240);
        page.show();
        QVERIFY(QTest::qWaitForWindowExposed(&page));
        const auto at = [&](const QWidget& w, QPoint p) { return page.grab().toImage().pixelColor(w.mapTo(&page, p) * page.devicePixelRatioF()); };
        const QColor shade = at(card, {5, 120});
        QCOMPARE(shade, QColor("#20242a"));
        QCOMPARE(at(text, {60, 3}), shade);
        QCOMPARE(at(holder, {2, 2}), shade);
        QCOMPARE(at(nested, {60, 3}), shade);
        QCOMPARE(at(box, {100, 3}), shade);
        // The outline of an empty box, and the fill of a ticked one.
        const auto brightest = [&](const QWidget& w) {
            int most = 0;
            for (int x = 0; x < 16; ++x) most = qMax(most, at(w, {x, w.height() / 2}).lightness());
            return most;
        };
        QVERIFY2(brightest(box) > shade.lightness() + 60, "an empty tick box cannot be seen");
        QVERIFY2(brightest(dot) > shade.lightness() + 60, "an empty round button cannot be seen");
        QVERIFY(!QPixmap(":/ui-icons/tick.png").isNull());
        box.setChecked(true);
        const QColor ticked = at(box, {2, box.height() / 2}), wanted("#c9701f");  // edges are smoothed on sharp screens
        QVERIFY2(qAbs(ticked.red() - wanted.red()) + qAbs(ticked.green() - wanted.green()) + qAbs(ticked.blue() - wanted.blue()) < 20, qPrintable(ticked.name()));
    }
    void joiningThePoolOnlyOpensTheMiningPage() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QTcpServer endpoint;
        QVERIFY(endpoint.listen(QHostAddress::LocalHost));
        qputenv("DINERO_RPC_URL", QString("http://127.0.0.1:%1/").arg(endpoint.serverPort()).toUtf8());
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
        MainWindow window(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        auto* tabs = window.findChild<QTabWidget*>("mainNavigationTabs");
        auto* join = window.findChild<QPushButton*>("poolJoinButton");
        QVERIFY(tabs && join && window.cmbMiningMode_ && window.miningSource_);
        const auto page = [&](const QString& name) {
            for (int i = 0; i < tabs->count(); ++i)
                if (tabs->widget(i)->property("dineroMainTabKey").toString() == name) return i;
            return -1;
        };
        const int pool = page("Pool"), mining = page("Mining");
        QVERIFY(pool >= 0 && mining >= 0);

        // A miner that is running keeps its settings.
        window.cmbMiningMode_->setCurrentIndex(window.cmbMiningMode_->findData("pool"));
        window.miningSource_->setCurrentIndex(0);
        window.isMining_ = true;
        tabs->setCurrentIndex(pool);
        join->click();
        QCOMPARE(tabs->currentIndex(), mining);
        QCOMPARE(window.miningSource_->currentIndex(), 0);
        QCOMPARE(window.cmbMiningMode_->currentData().toString(), QString("pool"));
        window.isMining_ = false;

        tabs->setCurrentIndex(pool);
        join->click();
        QCOMPARE(tabs->currentIndex(), mining);
        QCOMPARE(window.miningSource_->currentIndex(), 1);
        QCOMPARE(window.cmbMiningMode_->currentData().toString(), QString("sv2_pool"));
        QVERIFY(!window.isMining_);
    }
    void rewardsPanelShowsTheWalletsRewards() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QTcpServer endpoint;
        QVERIFY(endpoint.listen(QHostAddress::LocalHost));
        qputenv("DINERO_RPC_URL", QString("http://127.0.0.1:%1/").arg(endpoint.serverPort()).toUtf8());
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
        MainWindow window(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        auto* rpc = window.findChild<RpcClient*>();
        QVERIFY(rpc);
        auto* headline = window.findChild<QLabel*>("miningRewardsHeadline");
        auto* period = window.findChild<QLabel*>("miningRewardsPeriod");
        auto* maturing = window.findChild<QLabel*>("miningRewardsMaturing");
        QVERIFY(headline && period && maturing);

        const double now = double(QDateTime::currentSecsSinceEpoch());
        const QJsonArray rewards{
            QJsonObject{{"type", "mined"}, {"category", "immature"}, {"amount", 100.0}, {"confirmations", 5}, {"time", now - 600}},
            QJsonObject{{"type", "mined"}, {"category", "immature"}, {"amount", 100.0}, {"confirmations", 97}, {"time", now - 3600}},
        };
        const QString priorAlias = window.miningRewardsReplyAlias();
        Q_EMIT rpc->rpcResult(priorAlias, rewards);
        QCOMPARE(headline->text(), QString("2 blocks · 200 DIN"));
        QVERIFY2(maturing->text().startsWith("Maturing: 200 DIN · next unlock in 3 blocks"), qPrintable(maturing->text()));

        // A wallet history refusal is a valid RPC result object. It must
        // replace the prior reward numbers, not leave them looking current.
        Q_EMIT rpc->rpcResult(priorAlias,
                             QJsonObject{{"error", "Legacy transparent wallet migration pending"}});
        QCOMPARE(headline->text(), QString("Mining rewards unavailable"));
        QCOMPARE(period->text(), QString("Wallet history is not ready"));
        QVERIFY(maturing->text().isEmpty());

        // The Transactions tab must not be touched by this reply.
        Q_EMIT rpc->rpcError(priorAlias, -1, "No wallet loaded");
        QCOMPARE(headline->text(), QString("Mining rewards unavailable"));

        Q_EMIT rpc->rpcResult(priorAlias, rewards);
        QCOMPARE(headline->text(), QString("2 blocks · 200 DIN"));
        window.miningRewardsRequestedAtMs_ = 1234;
        window.miningRewardsRequestedHeight_ = 42;
        window.clearWalletScopedUiState();
        QCOMPARE(headline->text(), QString("Mining rewards unavailable"));
        QCOMPARE(window.miningRewardsRequestedAtMs_, qint64(0));
        QCOMPARE(window.miningRewardsRequestedHeight_, -1);
        const QString nextAlias = window.miningRewardsReplyAlias();
        QVERIFY(priorAlias != nextAlias);
        // An old in-flight response must not repaint the prior wallet after a switch.
        Q_EMIT rpc->rpcResult(priorAlias, rewards);
        QCOMPARE(headline->text(), QString("Mining rewards unavailable"));
        Q_EMIT rpc->rpcError(priorAlias, -1, "old wallet timeout");
        QCOMPARE(headline->text(), QString("Mining rewards unavailable"));
        Q_EMIT rpc->rpcResult(nextAlias, rewards);
        QCOMPARE(headline->text(), QString("2 blocks · 200 DIN"));
        QVERIFY(maturing->text().startsWith("Maturing: 200 DIN"));
    }
    void retryableRewardHistoryRefusalKeepsLastVerifiedWalletSnapshot() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QTcpServer endpoint;
        QVERIFY(endpoint.listen(QHostAddress::LocalHost));
        qputenv("DINERO_RPC_URL", QString("http://127.0.0.1:%1/").arg(endpoint.serverPort()).toUtf8());
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
        MainWindow window(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        auto* rpc = window.findChild<RpcClient*>();
        auto* headline = window.findChild<QLabel*>("miningRewardsHeadline");
        auto* period = window.findChild<QLabel*>("miningRewardsPeriod");
        auto* maturing = window.findChild<QLabel*>("miningRewardsMaturing");
        QVERIFY(rpc && headline && period && maturing && window.lblRewardsLastFound_);
        const QString alias = window.miningRewardsReplyAlias();
        const QString pending = "Legacy transparent wallet is catching up to the selected chain";

        // A fresh window has no verified reward amount to retain.
        Q_EMIT rpc->rpcError(alias, -32603, pending);
        QCOMPARE(headline->text(), QString("Mining rewards unavailable"));
        QCOMPARE(period->text(), QString("Waiting for current wallet history"));
        QVERIFY(maturing->text().isEmpty());

        const double now = double(QDateTime::currentSecsSinceEpoch());
        const QJsonArray rewards{
            QJsonObject{{"type", "mined"}, {"category", "immature"}, {"amount", 100.0},
                        {"confirmations", 97}, {"time", now - 180}},
        };
        Q_EMIT rpc->rpcResult(alias, rewards);
        const QString verifiedHeadline = headline->text();
        const QString verifiedMaturing = maturing->text();
        const QString verifiedLastFound = window.lblRewardsLastFound_->text();
        QCOMPARE(verifiedHeadline, QString("1 block · 100 DIN"));
        QVERIFY(!verifiedLastFound.isEmpty());

        // The live HTTP RPC promotes the retryable wallet refusal to an RPC
        // error. The old amounts remain visible only as an explicitly dated
        // last verification, including its maturity and last-found estimates.
        Q_EMIT rpc->rpcError(alias, -32603, pending);
        QCOMPARE(headline->text(), verifiedHeadline);
        QVERIFY(period->text().startsWith("Last 24 hours as of "));
        QVERIFY(period->text().contains("waiting for current wallet history"));
        QCOMPARE(maturing->text(), verifiedMaturing + " (at last verification)");
        QCOMPARE(window.lblRewardsLastFound_->text(), verifiedLastFound + " (at last verification)");
        Q_EMIT rpc->rpcError(alias, -32603, pending);
        QCOMPARE(maturing->text(), verifiedMaturing + " (at last verification)");

        // A fresh verified reply removes the stale annotation.
        Q_EMIT rpc->rpcResult(alias, rewards);
        QCOMPARE(period->text(), QString("found in the last 24 hours"));
        QCOMPARE(maturing->text(), verifiedMaturing);
        QCOMPARE(window.lblRewardsLastFound_->text(), verifiedLastFound);

        // A verified empty history is also a snapshot, with its own wording.
        Q_EMIT rpc->rpcResult(alias, QJsonArray{});
        QCOMPARE(headline->text(), QString("No mining rewards yet"));
        Q_EMIT rpc->rpcError(alias, -32603, pending);
        QCOMPARE(headline->text(), QString("No mining rewards yet"));
        QVERIFY(period->text().startsWith("Wallet history as of "));
        QVERIFY(maturing->text().isEmpty());

        // A wallet switch discards the old snapshot and rejects its late reply.
        window.clearWalletScopedUiState();
        const QString nextAlias = window.miningRewardsReplyAlias();
        QVERIFY(nextAlias != alias);
        Q_EMIT rpc->rpcError(alias, -32603, pending);
        Q_EMIT rpc->rpcResult(alias, rewards);
        QCOMPARE(headline->text(), QString("Mining rewards unavailable"));
        Q_EMIT rpc->rpcError(nextAlias, -32603, pending);
        QCOMPARE(headline->text(), QString("Mining rewards unavailable"));
        QCOMPARE(period->text(), QString("Waiting for current wallet history"));
    }
    void realDaemonMinedHistoryFeedsRewardsPanel() {
        if (qEnvironmentVariable("DINERO_QT_REWARDS_REGTEST") != "1")
            QSKIP("Requires the isolated mining-rewards regtest fixture");
        const QString datadir = qEnvironmentVariable("DINERO_QT_REWARDS_DATADIR");
        const QUrl endpoint(qEnvironmentVariable("DINERO_RPC_URL"));
        QCOMPARE(endpoint.scheme(), QString("http"));
        QCOMPARE(endpoint.host(), QString("127.0.0.1"));
        QVERIFY(endpoint.port() >= 32768 && endpoint.port() != 20998);
        QFile marker(QDir(datadir).filePath("owner.marker"));
        QVERIFY(marker.open(QIODevice::ReadOnly));
        QCOMPARE(marker.readAll(), QByteArray("qt-mining-rewards-regtest-v1\n"));
        QString sourceCookie = QDir(datadir).filePath(".cookie");
        if (!QFile::exists(sourceCookie)) sourceCookie = QDir(datadir).filePath("regtest/.cookie");
        QVERIFY(QFile::exists(sourceCookie));
#if defined(Q_OS_MAC)
        const QString fakeWalletDir = QDir::home().filePath("Library/Application Support/Dinero");
#elif defined(Q_OS_WIN)
        const QString fakeWalletDir = QDir::home().filePath("Dinero");
#else
        const QString fakeWalletDir = QDir::home().filePath(".dinero");
#endif
        QVERIFY(QDir().mkpath(fakeWalletDir));
        QVERIFY(QFile::copy(sourceCookie, QDir(fakeWalletDir).filePath(".cookie")));

        QTemporaryDir settings;
        QVERIFY(settings.isValid());
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settings.path());
        MainWindow window(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        auto* rpc = window.findChild<RpcClient*>();
        auto* health = window.findChild<ConnectionManager*>();
        auto* headline = window.findChild<QLabel*>("miningRewardsHeadline");
        auto* period = window.findChild<QLabel*>("miningRewardsPeriod");
        auto* maturing = window.findChild<QLabel*>("miningRewardsMaturing");
        QVERIFY(rpc && health && headline && period && maturing);
        QCOMPARE(rpc->currentServer(), endpoint.toString());
        QCOMPARE(QUrl(health->daemonUrl()), endpoint);
        QVERIFY(rpc->loadCookie());
        QTRY_VERIFY_WITH_TIMEOUT(health->isConnected(), 15000);
        window.checkRescanStatus();
        QTRY_COMPARE_WITH_TIMEOUT(window.currentWalletName_, QString("reward-first"), 15000);

        const QString firstAlias = window.miningRewardsReplyAlias();
        QSignalSpy replies(rpc, &RpcClient::rpcResult);
        window.requestMiningRewards(true);
        QTRY_VERIFY_WITH_TIMEOUT(headline->text().startsWith("2 blocks · "), 15000);
        QJsonArray firstRows;
        for (const auto& args : replies)
            if (args.at(0).toString() == firstAlias) firstRows = args.at(1).toJsonValue().toArray();
        QCOMPARE(firstRows.size(), 2);
        QVERIFY(maturing->text().startsWith("Maturing: "));
        QCOMPARE(period->text(), QString("found in the last 24 hours"));

        // Both regtest rewards pay one address. Simulate the two worker
        // records with real hashes and let Qt independently resolve both
        // heights and verify the coinbase transaction IDs through the daemon.
        const auto address = firstRows.first().toObject().value("address").toString();
        QVERIFY(!address.isEmpty());
        window.edtMiningAddress_->setText(address);
        QCOMPARE(window.miningPayouts_.size(), 2);
        for (int i = 0; i < 2; ++i) {
            const auto row = firstRows.at(i).toObject();
            QCOMPARE(row.value("address").toString(), address);
            const int height = row.value("height").toInt();
            QVERIFY(height > 0);
            const auto alias = QString("fixture.source.%1").arg(i);
            rpc->callAs("blockchain.getblockhash", {height}, alias);
            auto reportedHash = [&]() -> QString {
                for (const auto& args : replies)
                    if (args.at(0).toString() == alias) return args.at(1).toJsonValue().toString();
                return {};
            };
            QTRY_COMPARE_WITH_TIMEOUT(reportedHash().size(), 64, 15000);
            window.rememberMiningBlock(height, reportedHash(), i ? RewardOrigin::Solo : RewardOrigin::Pool);
        }
        QTRY_VERIFY_WITH_TIMEOUT(window.pendingPayoutChecks_.isEmpty(), 15000);
        QCOMPARE(window.miningPayouts_.size(), 2);
        QCOMPARE(window.miningPayouts_[0].origin, RewardOrigin::Pool);
        QCOMPARE(window.miningPayouts_[1].origin, RewardOrigin::Solo);

        // Switch through the real UI route. The request and response must now
        // belong to the second named wallet; a late first-wallet reply is stale.
        auto* selector = window.cmbWalletSelector_;
        QVERIFY(selector);
        QTRY_VERIFY_WITH_TIMEOUT(selector->findText("reward-second") >= 0, 15000);
        selector->setCurrentIndex(selector->findText("reward-second"));
        window.onLoadSelectedWallet();
        QTRY_COMPARE_WITH_TIMEOUT(window.currentWalletName_, QString("reward-second"), 15000);
        QTRY_VERIFY_WITH_TIMEOUT(!window.walletSwitchInFlight_, 15000);
        const QString secondAlias = window.miningRewardsReplyAlias();
        QVERIFY(firstAlias != secondAlias);
        Q_EMIT rpc->rpcResult(firstAlias, firstRows);
        QCOMPARE(headline->text(), QString("Mining rewards unavailable"));
        QVERIFY(window.miningPayouts_.isEmpty());
        replies.clear();
        window.requestMiningRewards(true);
        QTRY_VERIFY_WITH_TIMEOUT(headline->text().startsWith("1 block · "), 15000);
        QJsonArray secondRows;
        for (const auto& args : replies)
            if (args.at(0).toString() == secondAlias) secondRows = args.at(1).toJsonValue().toArray();
        QCOMPARE(secondRows.size(), 1);
        QVERIFY(firstRows.at(0).toObject().value("txid") !=
                secondRows.at(0).toObject().value("txid"));

        // The real daemon refuses history without an active wallet. Qt must
        // show unavailable, not the last successful reward from wallet two.
        rpc->callNamed("wallet.unload", QJsonObject{{"name", "reward-second"}});
        QTRY_VERIFY_WITH_TIMEOUT(window.currentWalletName_.isEmpty(), 15000);
        const QString refusalAlias = window.miningRewardsReplyAlias();
        QSignalSpy failures(rpc, &RpcClient::rpcError);
        replies.clear();
        window.requestMiningRewards(true);
        const auto refused = [&] {
            for (const auto& args : replies)
                if (args.at(0).toString() == refusalAlias && !args.at(1).toJsonValue().isArray()) return true;
            for (const auto& args : failures)
                if (args.at(0).toString() == refusalAlias) return true;
            return false;
        };
        QTRY_VERIFY_WITH_TIMEOUT(refused(), 15000);
        QCOMPARE(headline->text(), QString("Mining rewards unavailable"));
        QCOMPARE(period->text(), QString("Wallet history is not ready"));
    }
    void poolIconShowsACrowdOfFour() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
        MainWindow window(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        QTabWidget* tabs = nullptr;
        int pool = -1;
        for (auto* t : window.findChildren<QTabWidget*>())
            for (int i = 0; i < t->count(); ++i)
                if (t->tabToolTip(i) == "Pool" || t->tabText(i) == "Pool") { tabs = t; pool = i; }
        QVERIFY(tabs && pool >= 0);
        const QImage img = tabs->tabIcon(pool).pixmap(QSize(40, 40)).toImage()
                               .scaled(40, 40, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        const QString snapshotDir = qEnvironmentVariable("OVERVIEW_SNAPSHOT_DIR");
        if (!snapshotDir.isEmpty()) {
            QImage big(img.size() * 8, QImage::Format_ARGB32);
            big.fill(QColor("#181b20"));
            QPainter p(&big);
            p.drawImage(big.rect(), img);
            p.end();
            big.save(snapshotDir + "/pool-icon.png");
        }
        auto ink = [&](int x, int y) { return qAlpha(img.pixel(x, y)) > 60; };
        // Tops of four heads: two small at the back (outer), two larger in front.
        QVERIFY2(ink(8, 7), "back-left head");
        QVERIFY2(ink(32, 7), "back-right head");
        QVERIFY2(ink(15, 10), "front-left head");
        QVERIFY2(ink(25, 10), "front-right head");
        // The back figures' shoulders reach the icon edges (a crowd, not a pair).
        QVERIFY2(ink(2, 21), "back-left shoulders");
        QVERIFY2(ink(37, 21), "back-right shoulders");
        // Faces stay open (outlined heads, not blobs).
        QVERIFY2(!ink(15, 14), "front-left head is filled");
        QVERIFY2(!ink(25, 14), "front-right head is filled");
    }
    void swapIconShowsTwoOpposingArrows() {
#if defined(DIN_ENABLE_SWAP_UI) && DIN_ENABLE_SWAP_UI
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
        MainWindow window(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        QTabWidget* tabs = nullptr;
        int swap = -1, transactions = -1;
        for (auto* t : window.findChildren<QTabWidget*>())
            for (int i = 0; i < t->count(); ++i) {
                if (t->tabToolTip(i) == "Swap" || t->tabText(i) == "Swap") { tabs = t; swap = i; }
                if (t->tabToolTip(i) == "Transactions" || t->tabText(i) == "Transactions") transactions = i;
            }
        QVERIFY(tabs && swap >= 0 && transactions >= 0);
        auto image = [&](int i) {
            return tabs->tabIcon(i).pixmap(QSize(40, 40)).toImage()
                .scaled(40, 40, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        };
        const QImage img = image(swap);
        const QString snapshotDir = qEnvironmentVariable("OVERVIEW_SNAPSHOT_DIR");
        if (!snapshotDir.isEmpty()) {
            QImage big(img.size() * 8, QImage::Format_ARGB32);
            big.fill(QColor("#181b20"));
            QPainter p(&big);
            p.drawImage(big.rect(), img);
            p.end();
            big.save(snapshotDir + "/swap-icon.png");
        }
        auto ink = [&](int x, int y) { return qAlpha(img.pixel(x, y)) > 60; };
        QVERIFY2(ink(20, 13) && ink(20, 27), "two shafts");
        QVERIFY2(ink(29, 10) && ink(29, 16), "upper arrow points right");
        QVERIFY2(ink(11, 24) && ink(11, 30), "lower arrow points left");
        QVERIFY2(!ink(11, 10) && !ink(29, 30), "heads on opposite ends");
        QVERIFY2(image(transactions) != img, "Swap must not borrow the Transactions icon");
#else
        QSKIP("built without the Swap tab");
#endif
    }
    // The other coins a wallet can hold live on the Wallet page, as a section:
    // most users hold only DIN, and the main menu has no room to spare.
    // A wallet whose recovery words were never confirmed says so on the
    // Wallet page, with the way to see them; the node's answers switch it.
    void unconfirmedRecoveryWordsAreSaidOnTheWalletPage() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QTcpServer endpoint;
        QVERIFY(endpoint.listen(QHostAddress::LocalHost));
        qputenv("DINERO_RPC_URL", QString("http://127.0.0.1:%1/").arg(endpoint.serverPort()).toUtf8());
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
        MainWindow window(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        auto* rpc = window.findChild<RpcClient*>();
        auto* reminder = window.findChild<QFrame*>("walletRecoveryReminder");
        auto* show = window.findChild<QPushButton*>("walletShowRecoveryWords");
        QVERIFY(rpc && reminder && show);
        QCOMPARE(show->text(), QString("Show my recovery words"));
        QVERIFY2(reminder->isHidden(), "nothing is said before the node has answered");

        window.currentWalletName_ = "w";
        const QJsonObject unconfirmed{{"hd_enabled", true}, {"wallet_name", "w"}, {"mnemonic_backup_available", true},
                                      {"backup_required", true}, {"backup_acknowledged", false}};
        Q_EMIT rpc->rpcResult("wallet.getinfo", unconfirmed);
        QVERIFY2(!reminder->isHidden(), "an unconfirmed wallet is reminded");
        // A refusal while the wallet catches up says nothing about the backup: the reminder stays.
        Q_EMIT rpc->rpcResult("wallet.getinfo", QJsonObject{{"error", "wallet balance is not current"}});
        QVERIFY(!reminder->isHidden());
        QJsonObject confirmed = unconfirmed;
        confirmed["backup_required"] = false;
        confirmed["backup_acknowledged"] = true;
        Q_EMIT rpc->rpcResult("wallet.getinfo", confirmed);
        QVERIFY2(reminder->isHidden(), "confirmed: the reminder goes");

        // A wallet switch hides the previous warning at once. Neither a
        // late reply from the old wallet nor a result received during the
        // switch may attach that warning to the new selection.
        Q_EMIT rpc->rpcResult("wallet.getinfo", unconfirmed);
        QVERIFY(!reminder->isHidden());
        window.walletSwitchInFlight_ = true;
        window.pendingWalletOpenName_ = "buyer";
        window.clearWalletScopedUiState();
        QVERIFY(reminder->isHidden());
        Q_EMIT rpc->rpcResult("wallet.getinfo", unconfirmed);
        QVERIFY(reminder->isHidden());

        window.checkRescanStatus();
        QJsonObject buyer = unconfirmed;
        buyer["wallet_name"] = "buyer";
        Q_EMIT rpc->rpcResult("wallet.getinfo", buyer);
        QCOMPARE(window.currentWalletName_, QString("buyer"));
        QVERIFY(!window.walletSwitchInFlight_);
        QVERIFY(!reminder->isHidden());
        Q_EMIT rpc->rpcResult("wallet.getinfo", confirmed);
        QVERIFY2(!reminder->isHidden(), "a late old-wallet reply cannot hide the new wallet's reminder");
        buyer["backup_required"] = false;
        buyer["backup_acknowledged"] = true;
        Q_EMIT rpc->rpcResult("wallet.getinfo", buyer);
        QVERIFY(reminder->isHidden());
    }

    // Owner, 2026-12-12: when a recovered wallet's setup removed records its
    // chain does not contain, the Wallet page says so in the approved words,
    // naming the list and the copy, until the user has seen it once.
    void recordsSetAsideAtSetupAreSaidUntilSeen() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        quint16 closedPort = 0;
        {
            QTcpServer endpoint;
            QVERIFY(endpoint.listen(QHostAddress::LocalHost));
            closedPort = endpoint.serverPort();
        }
        qputenv("DINERO_RPC_URL", QString("http://127.0.0.1:%1/").arg(closedPort).toUtf8());
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
        MainWindow window(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        auto* rpc = window.findChild<RpcClient*>();
        auto* notice = window.findChild<QFrame*>("walletSetAsideNotice");
        auto* text = window.findChild<QLabel*>("walletSetAsideText");
        auto* seen = window.findChild<QPushButton*>("walletSetAsideSeen");
        QVERIFY(rpc && notice && text && seen);
        QVERIFY2(notice->isHidden(), "nothing is said before the node has answered");

        // The node's own folder: its list has no sends, and it counted no payments.
        QVERIFY(QDir(dir.path()).mkpath("node/wallets"));
        rpc->setDatadir(dir.filePath("node"));
        const QString list = "wallet_w.db.recovery-set-aside-0123456789abcdef.jsonl";
        const QString backup = "wallet_w.db.backup-before-set-aside-0123456789abcdef.sqlite";
        {
            QFile f(dir.filePath("node/wallets/" + list));
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("{\"format\":1}\n{\"kind\":\"coin\",\"reason\":\"not on this chain\"}\n"
                    "{\"kind\":\"history\",\"category\":\"receive\"}\n");
        }
        window.currentWalletName_ = "w";
        // The node reports it in getwalletinfo, not in wallet.getinfo (what the
        // page polls): the window asks for it itself. Every request here goes to
        // a closed port and fails at once; each one's method is recorded.
        QStringList asked;
        auto* network = rpc->findChild<QNetworkAccessManager*>();
        QVERIFY(network);
        connect(network, &QNetworkAccessManager::finished, &window,
                [&](QNetworkReply* reply) { asked << reply->property("rpcMethod").toString(); });
        window.checkRescanStatus();
        QTRY_VERIFY2_WITH_TIMEOUT(asked.contains("wallet.getwalletinfo"),
                                  qPrintable("the window asks the node for the notice; asked: " + asked.join(",")), 10000);
        const QJsonObject info{{"walletname", "w"},
                               {"recovery_set_aside", QJsonObject{{"count", 2}, {"payments", 0}, {"file", list},
                                                                  {"backup", backup}, {"tip_height", 198000}}}};
        Q_EMIT rpc->rpcResult("wallet.getwalletinfo", info);
        QVERIFY2(!notice->isHidden(), "the removed records are said");
        QCOMPARE(text->text(), QString("Setting up this wallet removed 2 records that this chain does not contain. "
                                       "They are listed in %1, and a full copy of the wallet from before is kept as "
                                       "%2, both in the wallets folder. Your keys are unchanged and your balance now "
                                       "matches this chain.").arg(list, backup));
        // The page's own wallet.getinfo poll, which never carries it, leaves it.
        Q_EMIT rpc->rpcResult("wallet.getinfo", QJsonObject{{"hd_enabled", true}, {"wallet_name", "w"}});
        QVERIFY2(!notice->isHidden(), "the wallet.getinfo poll does not hide it");

        // Payments the node counted add the caution.
        auto withPayments = info;
        auto aside = info.value("recovery_set_aside").toObject();
        aside["payments"] = 1;
        withPayments["recovery_set_aside"] = aside;
        Q_EMIT rpc->rpcResult("wallet.getwalletinfo", withPayments);
        QVERIFY2(text->text().endsWith("Some of them were payments that never confirmed. Before paying the same "
                                       "person again, check with them: an old payment can still confirm later."),
                 qPrintable(text->text()));

        // Seen once: not said again for this wallet and list, even after a restart.
        seen->click();
        QVERIFY(notice->isHidden());
        Q_EMIT rpc->rpcResult("wallet.getwalletinfo", info);
        QVERIFY2(notice->isHidden(), "seen: not said again");
        MainWindow again(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        auto* rpc2 = again.findChild<RpcClient*>();
        auto* notice2 = again.findChild<QFrame*>("walletSetAsideNotice");
        QVERIFY(rpc2 && notice2);
        again.currentWalletName_ = "w";
        Q_EMIT rpc2->rpcResult("wallet.getwalletinfo", info);
        QVERIFY2(notice2->isHidden(), "seen survives a restart");

        // Another wallet's reply, or a wallet switch, never shows it.
        again.currentWalletName_ = "other";
        auto otherInfo = info;
        otherInfo["walletname"] = "other";
        Q_EMIT rpc2->rpcResult("wallet.getwalletinfo", info);
        QVERIFY(notice2->isHidden());
        Q_EMIT rpc2->rpcResult("wallet.getwalletinfo", otherInfo);
        QVERIFY2(!notice2->isHidden(), "another wallet's own list is said");
        again.walletSwitchInFlight_ = true;
        again.pendingWalletOpenName_ = "w";
        again.clearWalletScopedUiState();
        QVERIFY(notice2->isHidden());
    }

    void otherCoinsAreASectionOfTheWalletPageNotAMenuEntry() {
#if defined(DIN_ENABLE_SWAP_UI) && DIN_ENABLE_SWAP_UI
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
        MainWindow window(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        QTabWidget* tabs = nullptr;
        int wallet = -1;
        for (auto* t : window.findChildren<QTabWidget*>())
            for (int i = 0; i < t->count(); ++i) {
                const QString name = t->tabToolTip(i).isEmpty() ? t->tabText(i) : t->tabToolTip(i);
                QVERIFY2(name != "Portfolio" && t->tabText(i) != "Portfolio", "no Portfolio entry in the main menu");
                if (name == "Wallet" || t->tabText(i) == "Wallet") { tabs = t; wallet = i; }
            }
        QVERIFY(tabs && wallet >= 0);
        auto* section = tabs->widget(wallet)->findChild<QGroupBox*>("portfolioCoins");
        QVERIFY2(section, "the Wallet page has no section for other coins");
        QCOMPARE(section->title(), QString("Other coins in this wallet"));
        // Exactly one such section in the whole window.
        QCOMPARE(window.findChildren<QGroupBox*>("portfolioCoins").size(), 1);
        // It lists the other coins, not DIN again (the page shows that balance above).
        auto* coins = section->findChild<QTableWidget*>("coinsTable");
        QVERIFY(coins);
        for (int row = 0; row < coins->rowCount(); ++row) {
            QVERIFY2(!coins->item(row, 0)->text().contains("Dinero"), "DIN is listed twice on the Wallet page");
        }
        QCOMPARE(coins->item(0, 0)->text(), QString("Bitcoin (BTC)"));
        const QString snapshotDir = qEnvironmentVariable("OVERVIEW_SNAPSHOT_DIR");
        if (!snapshotDir.isEmpty()) {
            window.resize(1440, 1500);
            window.show();
            tabs->setCurrentIndex(wallet);
            QVERIFY(QTest::qWaitForWindowExposed(&window));
            QTest::qWait(300);
            window.grab().save(snapshotDir + "/wallet-other-coins.png");
        }
#else
        QSKIP("built without the Swap tab");
#endif
    }
    void miningIconIsAPickaxe() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
        MainWindow window(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        QTabWidget* tabs = nullptr;
        int mining = -1;
        for (auto* t : window.findChildren<QTabWidget*>())
            for (int i = 0; i < t->count(); ++i)
                if (t->tabToolTip(i) == "Mining" || t->tabText(i) == "Mining") { tabs = t; mining = i; }
        QVERIFY(tabs && mining >= 0);
        const QImage img = tabs->tabIcon(mining).pixmap(QSize(40, 40)).toImage()
                               .scaled(40, 40, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        const QString snapshotDir = qEnvironmentVariable("OVERVIEW_SNAPSHOT_DIR");
        if (!snapshotDir.isEmpty()) {
            QImage big(img.size() * 8, QImage::Format_ARGB32);
            big.fill(QColor("#181b20"));
            QPainter p(&big);
            p.drawImage(big.rect(), img);
            p.end();
            big.save(snapshotDir + "/mining-icon.png");
        }
        auto ink = [&](int x, int y) { return qAlpha(img.pixel(x, y)) > 60; };
        // A curved pick head with two pointed tips, the handle meeting its middle.
        QVERIFY2(ink(16, 7), "upper-left tip of the pick head");
        QVERIFY2(ink(33, 24), "lower-right tip of the pick head");
        QVERIFY2(ink(28, 11), "curved top of the pick head");
        QVERIFY2(ink(12, 28), "handle");
        // Not a cross: nothing past the end of the handle.
        QVERIFY2(!ink(4, 35), "handle extends into a cross bar");
    }
    void miningThreadsStartAtTwo() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
        MainWindow window(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        auto* threads = window.findChild<QLineEdit*>("miningThreads");
        QVERIFY(threads);
        QCOMPARE(threads->text(), QString("2"));
    }
    void recentAlertsStayCompactUntilThereAreAlerts() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
        MainWindow window(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        window.resize(1440, 1000);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        auto* box = window.findChild<QGroupBox*>("overviewAlertsBox");
        auto* alerts = window.findChild<QTextEdit*>("overviewAlerts");
        QVERIFY(box && alerts);
        QCoreApplication::processEvents();
        QVERIFY2(box->height() <= 80, qPrintable(QString("empty alerts box is %1 px tall").arg(box->height())));
        QVERIFY(alerts->isHidden());

        for (int i = 0; i < 3; ++i) alerts->append(QString("Test alert %1").arg(i));
        QCoreApplication::processEvents();
        QVERIFY(!alerts->isHidden());
        QVERIFY2(alerts->height() >= 3 * alerts->fontMetrics().lineSpacing(),
                 qPrintable(QString("alerts list %1 px for 3 lines").arg(alerts->height())));
        // Showing the editor schedules a layout pass. Windows may report the
        // old expanded geometry once before the compact fixed height settles.
        QTRY_VERIFY2_WITH_TIMEOUT(box->height() <= 220,
                                  qPrintable(QString("alerts box grew to %1 px").arg(box->height())), 2000);
    }
    void networkInfoReadsAsAList() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
        MainWindow window(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        auto* rpc = window.findChild<RpcClient*>();
        QVERIFY(rpc);
        QGroupBox* info = nullptr;
        info = window.findChild<QGroupBox*>("overviewCoinsCard");
        QVERIFY(info);
        Q_EMIT rpc->rpcResult("blockchain.getinfo", QJsonObject{{"blocks", 121208}, {"headers", 121208}, {"chain", "main"}});
        Q_EMIT rpc->rpcResult("economics.getinfo", QJsonObject{{"current_halving_epoch", 0}, {"halving_interval", 1314000},
                                                                {"block_time_seconds", 120}, {"next_block_reward_din", "100.00000000"},
                                                                {"initial_reward_din", "100.00000000"}, {"tail_emission_una", 50000000},
                                                                {"current_supply_din", "12120900"}});
        QMap<QString, InfoRow*> rows;
        for (auto* r : info->findChildren<InfoRow*>()) if (!r->isHidden() || true) rows[r->nameText()] = r;
        QVERIFY2(rows.contains("Height"), "Height row");
        QCOMPARE(rows["Height"]->valueText(), QString("121,208"));
        QVERIFY2(rows.contains("Next halving"), "Next halving row");
        QCOMPARE(rows["Next halving"]->valueText(), QString("Block 1,314,001 · ~4.5 Years"));
        // The Mempool card already shows mempool size; no duplicate row here.
        for (auto* r : info->findChildren<InfoRow*>())
            QVERIFY2(r->nameText() != "Mempool" || r->isHidden(), "duplicate Mempool row is visible");
        // The live row above shows these.
        for (const auto* name : {"Height", "Headers", "Connections", "Next Reward"})
            QVERIFY2(rows.contains(name) && rows[name]->isHidden(), name);
        QVERIFY(!rows["Supply"]->isHidden() && !rows["Next halving"]->isHidden());
        // One step per halving down to the reward that stays; 9.2% of the first.
        QCOMPARE(window.rewardSteps_->steps(), QVector<double>({100, 50, 25, 12.5, 6.25, 3.125, 1.5625, 0.78125, 0.5}));
        QCOMPARE(qRound(1000 * window.rewardSteps_->filled(0)), 92);
        QCOMPARE(window.rewardSteps_->filled(1), 0.0);
        QCOMPARE(info->findChild<QLabel*>("overviewHalvingNote")->text(), QString("9.2% of the way. A block pays 100 DIN now and 50 DIN after it."));
    }
    void errorBarClearsWhenTheFailedCallSucceeds() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
        MainWindow window(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        auto* bar = window.findChild<QLabel*>("walletGlobalError");
        QVERIFY(bar);
        window.onRpcError("wallet.listunspent", -32603, "node busy");
        QVERIFY(!bar->isHidden());
        QVERIFY(bar->text().contains("wallet.listunspent"));
        // An unrelated success leaves it; the same call succeeding clears it.
        window.onRpcResult("getblockcount", QJsonValue(5));
        QVERIFY(!bar->isHidden());
        window.onRpcResult("wallet.listunspent", QJsonArray{});
        QVERIFY2(bar->isHidden(), "resolved error stayed on screen");
        QVERIFY(bar->text().isEmpty());
    }
    void utxoTabDistinguishesCatchUpFromImmatureRewards() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
        MainWindow window(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        auto* table = window.findChild<QTableWidget*>("tblUTXOs");
        QVERIFY(table);
        QTabWidget* tabs = nullptr;
        for (auto* candidate : window.findChildren<QTabWidget*>()) {
            for (int index = 0; index < candidate->count(); ++index) {
                if (candidate->tabText(index) == "UTXOs") {
                    tabs = candidate;
                    candidate->setCurrentIndex(index);
                    break;
                }
            }
        }
        QVERIFY(tabs);
        window.onRpcError("wallet.listunspent", -32603,
                          "Legacy transparent wallet is catching up to the selected chain");
        QVERIFY(table->item(0, 0));
        QVERIFY(table->item(0, 0)->text().contains("catching up"));
        window.onRpcResult("wallet.listunspent", QJsonArray{});
        QVERIFY(table->item(0, 0));
        QVERIFY(table->item(0, 0)->text().contains("100 confirmations"));
    }
    void backgroundPollErrorsStayOutOfTheErrorBar() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
        MainWindow window(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        auto* bar = window.findChild<QLabel*>("walletGlobalError");
        QVERIFY(bar);
        for (const char* method : {"orchardtab|accounts|6465|3", "wallet.getshieldedaddress",
                                   "wallet.listshielded", "wallet.shieldedbalance",
                                   "orchard.getactivationstatus"}) {
            window.onRpcError(method, -32603, "Legacy transparent wallet is catching up to the selected chain");
            QVERIFY2(bar->isHidden() || !bar->text().contains(method),
                     qPrintable(QString("%1 reached the global error bar").arg(method)));
        }
    }
    void mempoolColumnsAreNotCramped() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
        MainWindow window(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        window.resize(1440, 1000);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        auto* table = window.findChild<QTableWidget*>("overviewMempoolTable");
        QVERIFY(table);
        QCoreApplication::processEvents();
        for (int c = 1; c <= 3; ++c)
            QVERIFY2(table->columnWidth(c) >= 64,
                     qPrintable(QString("%1 column is %2 px").arg(table->horizontalHeaderItem(c)->text())
                                    .arg(table->columnWidth(c))));
        QVERIFY(table->columnWidth(0) > table->columnWidth(1));
    }
    void mainNavigationRowIsCentered() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QTcpServer endpoint;
        QVERIFY(endpoint.listen(QHostAddress::LocalHost));
        qputenv("DINERO_RPC_URL", QString("http://127.0.0.1:%1/").arg(endpoint.serverPort()).toUtf8());
        QCoreApplication::setOrganizationName("DineroOverviewColumnsTest");
        QCoreApplication::setApplicationName("IsolatedOverviewNavigation");
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
        QSettings().setValue("updates/check_enabled", false);
        QSettings().setValue("desktop/classicTabs", true);
        MainWindow window(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        if (auto* rpc = window.findChild<RpcClient*>()) {
            rpc->setDatadir(dir.path());
            rpc->setEndpoint(QUrl(QString("http://127.0.0.1:%1/").arg(endpoint.serverPort())));
        }
        auto* tabs = window.findChild<QTabWidget*>("mainNavigationTabs");
        QVERIFY(tabs);
        window.resize(1920, 1000);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        QCoreApplication::processEvents();

        QTabBar* bar = tabs->tabBar();
        const int leftSpace = bar->x();
        const int rightSpace = tabs->width() - (bar->x() + bar->width());
        QVERIFY2(leftSpace + rightSpace >= 80,
                 qPrintable(QString("main tabs have no spare width: %1 px").arg(tabs->width())));
        QVERIFY2(qAbs(leftSpace - rightSpace) <= 6,
                 qPrintable(QString("main navigation is off-center: left %1 px, right %2 px")
                                .arg(leftSpace).arg(rightSpace)));
    }
    void windowShrinksPastTheTabNames() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
        MainWindow window(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        QTabWidget* tabs = nullptr;
        for (auto* t : window.findChildren<QTabWidget*>())
            for (int i = 0; i < t->count(); ++i)
                if (t->tabToolTip(i) == "Overview" || t->tabText(i) == "Overview") tabs = t;
        QVERIFY(tabs);
        window.resize(1440, 900);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        QCoreApplication::processEvents();
        QVERIFY(!tabs->tabText(0).isEmpty());
        // With the names showing, the user drags the window narrower.
        window.resize(1000, 900);
        QCoreApplication::processEvents();
        QVERIFY2(window.width() <= 1000,
                 qPrintable(QString("window refused to shrink: stuck at %1 px (minimum %2 px)")
                                .arg(window.width()).arg(window.minimumSizeHint().width())));
        QVERIFY2(tabs->tabText(0).isEmpty(), "tabs did not switch to icons when the window shrank");
    }
    void subTabNamesAreNotCutOff() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
        MainWindow window(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        window.resize(1440, 900);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        QTabWidget* main = nullptr;
        for (auto* t : window.findChildren<QTabWidget*>())
            for (int i = 0; i < t->count(); ++i)
                if (t->tabToolTip(i) == "Overview" || t->tabText(i) == "Overview") main = t;
        QVERIFY(main);
        for (auto* t : window.findChildren<QTabWidget*>()) {
            if (t == main) continue;
            QWidget* page = t;
            while (page && page->parentWidget() != nullptr) {
                if (main->indexOf(page) >= 0) { main->setCurrentWidget(page); break; }
                page = page->parentWidget();
            }
            QCoreApplication::processEvents();
            if (!t->isVisible()) continue;
            QTabBar* bar = t->tabBar();
            // macOS sizes tabs without the stylesheet padding, leaving no slack; a label
            // that is allowed to elide then shows as "Colle…". Labels must never be cut.
            QCOMPARE(bar->elideMode(), Qt::ElideNone);
            for (int i = 0; i < t->count(); ++i) {
                // A deliberately hidden sub-tab (the retired shielded pool for a
                // wallet without old notes) has no width to check.
                if (!t->isTabVisible(i)) continue;
                QVERIFY2(bar->tabRect(i).width() >= bar->fontMetrics().horizontalAdvance(t->tabText(i)),
                         qPrintable(QString("sub-tab '%1' narrower than its name").arg(t->tabText(i))));
            }
        }
    }
    void tabNamesFitAtCommonWidths() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
        MainWindow window(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        QTabWidget* tabs = nullptr;
        for (auto* t : window.findChildren<QTabWidget*>())
            for (int i = 0; i < t->count(); ++i)
                if (t->tabToolTip(i) == "Overview" || t->tabText(i) == "Overview") tabs = t;
        QVERIFY(tabs);
        // A common laptop/desktop window: every tab keeps its name.
        window.resize(1440, 900);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        QCoreApplication::processEvents();
        if (const QString shots = qEnvironmentVariable("OVERVIEW_SNAPSHOT_DIR"); !shots.isEmpty()) {
            tabs->tabBar()->grab().save(shots + "/tab-bar-1440.png");
        }
        for (int i = 0; i < tabs->count(); ++i)
            QVERIFY2(!tabs->tabText(i).isEmpty(),
                     qPrintable(QString("1440 px: %1 lost its name (bar needs %2 px)")
                                    .arg(tabs->tabToolTip(i)).arg(tabs->tabBar()->sizeHint().width())));
    }
    void narrowWindowShowsIconOnlyTabs() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
        MainWindow window(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        QTabWidget* tabs = nullptr;
        for (auto* t : window.findChildren<QTabWidget*>())
            for (int i = 0; i < t->count(); ++i)
                if (t->tabToolTip(i) == "Overview" || t->tabText(i) == "Overview") tabs = t;
        QVERIFY(tabs);

        window.resize(800, 900);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        QCoreApplication::processEvents();
        for (int i = 0; i < tabs->count(); ++i) {
            QVERIFY2(tabs->tabText(i).isEmpty(), qPrintable("narrow: tab still has text " + tabs->tabText(i)));
            QVERIFY2(!tabs->tabToolTip(i).isEmpty(), "narrow: tab has no name on hover");
            QVERIFY(!tabs->tabIcon(i).isNull());
        }
        // Navigation by tab name still works in icon-only mode.
        QComboBox* modes = nullptr;
        for (auto* combo : window.findChildren<QComboBox*>())
            if (combo->findData("public_transfer") >= 0 && combo->findData("public_contract") >= 0) modes = combo;
        QVERIFY(modes);
        modes->setCurrentIndex(modes->findData("public_contract"));
        QCOMPARE(tabs->tabToolTip(tabs->currentIndex()), QString("Covenants"));

        window.resize(1920, 1000);
        QCoreApplication::processEvents();
        QCOMPARE(tabs->tabText(0), QString("Overview"));
        for (int i = 0; i < tabs->count(); ++i) QVERIFY2(!tabs->tabText(i).isEmpty(), "wide: names restored");
    }
    void sendAndReceiveIconsUseTrays() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
        MainWindow window(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        auto icon = [&](const QString& name) {
            for (auto* t : window.findChildren<QTabWidget*>())
                for (int i = 0; i < t->count(); ++i)
                    if (t->tabToolTip(i) == name || t->tabText(i) == name)
                        return t->tabIcon(i).pixmap(QSize(40, 40)).toImage()
                            .scaled(40, 40, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
            return QImage();
        };
        for (const QString& name : {QString("Send"), QString("Receive")}) {
            const QImage img = icon(name);
            QVERIFY2(!img.isNull(), qPrintable(name + " tab"));
            auto ink = [&](int x, int y) { return qAlpha(img.pixel(x, y)) > 60; };
            // An open tray at the bottom, and a vertical arrow above it.
            QVERIFY2(ink(7, 28) && ink(33, 28) && ink(20, 34), qPrintable(name + " tray"));
            QVERIFY2(ink(20, 15), qPrintable(name + " arrow shaft"));
            QVERIFY2(!ink(5, 20) && !ink(35, 20), qPrintable(name + " still a sideways arrow"));
            if (name == "Send") QVERIFY2(ink(14, 12) && ink(26, 12), "Send arrow points up");
            else QVERIFY2(ink(14, 18) && ink(26, 18), "Receive arrow points down");
        }
    }
    void hoveringATabShowsItsName() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
        MainWindow window(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        // Names show on hover even while another app (e.g. Terminal) is in front.
        QVERIFY(window.testAttribute(Qt::WA_AlwaysShowToolTips));
        window.resize(900, 900);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        QCoreApplication::processEvents();
        QTabWidget* tabs = nullptr;
        for (auto* t : window.findChildren<QTabWidget*>())
            for (int i = 0; i < t->count(); ++i) if (t->tabToolTip(i) == "Receive") tabs = t;
        QVERIFY(tabs);
        int receive = -1;
        for (int i = 0; i < tabs->count(); ++i) if (tabs->tabToolTip(i) == "Receive") receive = i;
        QTabBar* bar = tabs->tabBar();
        const QPoint at = bar->tabRect(receive).center();
        QHelpEvent help(QEvent::ToolTip, at, bar->mapToGlobal(at));
        QCoreApplication::sendEvent(bar, &help);
        QTRY_COMPARE_WITH_TIMEOUT(QToolTip::text(), QString("Receive"), 2000);
    }
    void openExplorerRestoresAMinimizedExplorer() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
        MainWindow window(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        window.resize(1440, 1000);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        QPushButton* open = nullptr;
        for (auto* b : window.findChildren<QPushButton*>()) if (b->property("rail").toBool() && b->toolTip() == "Explorer") open = b;
        QVERIFY(open);
        QWidget* explorer = nullptr;
        for (auto* w : window.findChildren<QWidget*>()) if (w->windowTitle() == "Dinero Chain Explorer") explorer = w;
        QVERIFY(explorer);
        QTest::mouseClick(open, Qt::LeftButton);
        QTRY_VERIFY_WITH_TIMEOUT(explorer->isVisible(), 2000);
        // The user minimizes the explorer to the Dock; Explorer must bring it back.
        explorer->setWindowState(explorer->windowState() | Qt::WindowMinimized);
        QTRY_VERIFY_WITH_TIMEOUT(explorer->isMinimized(), 2000);
        QTest::mouseClick(open, Qt::LeftButton);
        QTRY_VERIFY2_WITH_TIMEOUT(!explorer->isMinimized(), "Open Explorer left the explorer minimized", 2000);
        QVERIFY(explorer->isVisible());
    }
};
int main(int argc, char** argv) {
    // Keep every Overview test out of the user's real daemon discovery,
    // cookie and settings paths, even when run on a workstation with a node.
    QTemporaryDir home;
    if (!home.isValid()) return 1;
    qputenv("HOME", home.path().toUtf8());
    qputenv("USERPROFILE", home.path().toUtf8());
    qputenv("APPDATA", home.path().toUtf8());
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QApplication app(argc, argv);
    OverviewColumnsTest test;
    return QTest::qExec(&test, argc, argv);
}
#include "test_overview_columns.moc"
