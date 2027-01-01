#include <QtTest/QtTest>
#include <QGroupBox>
#include <QTableWidget>
#include <QJsonArray>
#include <QJsonDocument>
#include <QComboBox>
#include <QDateTime>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QSettings>
#include <QSet>
#include <QSignalBlocker>
#include <QTabBar>
#include <QTabWidget>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTimer>
#include <QWheelEvent>
#include <QFile>
#include <QFileInfo>
#include <algorithm>
#include <memory>
#include "desktopstyle.h"
#include "mainwindow.h"
#include "mynodedashboard.h"
#include "nodepoller.h"
#include <QToolButton>
#include "connection_manager.h"
#include "rpcclient.h"
#include "walletwizard.h"
#include "oldwalletcopy.h"
#include "walletrecoverypending.h"
#include "walletstartup.h"
#include "walletrecoverypolicy.h"
#if defined(DIN_ENABLE_ORCHARD_UI) && DIN_ENABLE_ORCHARD_UI
#include "orchardwidget.h"
#include "walletcatchup.h"
#include "walletsetaside.h"
#include "walletcreaterefusal.h"
#include "walletnameutils.h"
#include "walletrename.h"
#endif

// The Wallet tab must never start or clean up daemon processes.
void killStaleDinerodByPort() { qFatal("Unexpected daemon cleanup in wallet layout test"); }

class WalletLayoutTest : public QObject {
    Q_OBJECT
    QTemporaryDir dir_;
    QTcpServer endpoint_;

    template <class T>
    static T* named(QWidget& w, const char* name) { return w.findChild<T*>(QString::fromLatin1(name)); }

    std::unique_ptr<MainWindow> makeWindow(int width = 1440, int height = 1000) {
        // RpcClient discovers local settings during construction. Give it the
        // test folder before the first lookup, even on a developer's machine.
        auto window = std::make_unique<MainWindow>(dinero::qt::DaemonBootstrapOwner::ApplicationMain,
                                                   nullptr, dir_.path());
        if (auto* rpc = window->findChild<RpcClient*>()) {
            rpc->setEndpoint(QUrl(QString("http://127.0.0.1:%1/").arg(endpoint_.serverPort())));
        }
        window->resize(width, height);
        window->show();
        if (!QTest::qWaitForWindowExposed(window.get())) return nullptr;
        openTab(*window, "Wallet");
        return window;
    }
    static void openTab(MainWindow& window, const QString& name) {
        auto* tabs = window.findChild<QTabWidget*>();
        for (int i = 0; i < tabs->count(); ++i) {
            const QString stored = tabs->tabBar()->tabData(i).toString();
            if ((stored.isEmpty() ? tabs->tabText(i) : stored) == name) tabs->setCurrentIndex(i);
        }
        QCoreApplication::processEvents();
    }
    // The node's wallet.getbalance reply: 636,799.99999731 DIN total in the example
    // the owner saw, 7% of it quantum-safe, 100 DIN maturing, 2.5 DIN unconfirmed.
    static void feedBalance(MainWindow& window) {
        auto* rpc = window.findChild<RpcClient*>();
        Q_EMIT rpc->rpcResult("wallet.getbalance", QJsonObject{
            {"confirmed", 636799.99999731}, {"unconfirmed", 2.5}, {"immature", 100.0},
            {"pq_balance_din", 42900.0}, {"walletname", ""}});
        QCoreApplication::processEvents();
    }

    static bool bindTestWallet(MainWindow& window, const QString& name) {
        QTimer::singleShot(0, [] {
            for (QWidget* widget : QApplication::topLevelWidgets()) {
                if (auto* message = qobject_cast<QMessageBox*>(widget)) message->accept();
            }
        });
        return QMetaObject::invokeMethod(&window, "onWalletCreated", Qt::DirectConnection,
            Q_ARG(QString, name), Q_ARG(QString, QStringLiteral("test-fingerprint")),
            Q_ARG(bool, false));
    }

    static bool hasSelectedWallet(MainWindow& window, const QString& name) {
        for (const auto* selector : window.findChildren<QComboBox*>()) {
            if (selector->currentText() == name && selector->findText(name) >= 0) return true;
        }
        return false;
    }

    static bool hasLabelText(MainWindow& window, const QString& text) {
        for (const auto* label : window.findChildren<QLabel*>()) {
            if (label->text() == text) return true;
        }
        return false;
    }

private Q_SLOTS:
    // Vault withdrawal journals are kept per wallet. Names that differ only
    // in letters outside English must get different journals; English names
    // keep the key they always had.
    void vaultJournalKeysKeepNonEnglishWalletsApart() {
        QStringList keys;
        for (const QString& name : {QStringLiteral("Иван"), QStringLiteral("Петр"), QStringLiteral("山田"),
                                    QStringLiteral("田中"), QStringLiteral("Štednja"), QStringLiteral("Žtednja")})
            keys << vaultJournalKeyForWalletName(name);
        QCOMPARE(QSet<QString>(keys.begin(), keys.end()).size(), keys.size());
        QCOMPARE(vaultJournalKeyForWalletName(QStringLiteral("My Wallet")), QStringLiteral("wallet:My_Wallet"));
        QCOMPARE(vaultJournalKeyForWalletName(QString()), QStringLiteral("wallet:wallet"));
        // Long names that differ only at the end keep different journals.
        const QString longName = QString(QStringLiteral("Сбережения ")).repeated(5);
        const QString a = vaultJournalKeyForWalletName(longName + QStringLiteral("2026"));
        const QString b = vaultJournalKeyForWalletName(longName + QStringLiteral("2027"));
        QVERIFY(a != b);
        QVERIFY(a.size() <= 7 + 96 && b.size() <= 7 + 96);
    }

    // A node that can never credit a new wallet says so in its own words;
    // the wizard shows that sentence as it is, calmly, and offers no Retry
    // (waiting does not help). Mainnet 2026-11-24: 1,100 DIN mined to a
    // wallet a Windows node had created and could never show.
    void creationRefusalWordingFollowsTheNodesReason() {
        const QString why = "This node cannot show money in a new wallet: its data was started from an older snapshot. "
                            "No wallet was created.";
        const auto never = WalletCreateRefusal::shown("native_wallet_unservable", why, QString());
        QVERIFY(never.text.contains("No wallet was created"));
        QVERIFY(never.text.contains("older snapshot"));
        QVERIFY(never.text.contains("separate folder with current blockchain data"));
        QVERIFY(!never.text.contains("startup choice"));
        QVERIFY(WalletCreateRefusal::shown("native_wallet_unservable", {}, {}).oldSnapshotBlock);
        QVERIFY(!never.retry);
        QVERIFY(never.calm);
        QVERIFY(never.oldSnapshotBlock);
        QVERIFY(!never.text.contains("Error generating seed"));
        const auto later = WalletCreateRefusal::shown("snapshot_bootstrap_pending", "x", QString());
        QVERIFY(later.retry && later.calm);
        QVERIFY(later.text.contains("No wallet was created"));
        const auto orchard = WalletCreateRefusal::shown("orchard_history_pending", "x", QString());
        QVERIFY(orchard.retry && orchard.calm);
        const auto broke = WalletCreateRefusal::shown("", "disk full", "could not reopen");
        QVERIFY(!broke.retry && !broke.calm);
        QVERIFY(broke.text.contains("disk full") && broke.text.contains("could not reopen"));
        // A refusal code with no sentence must not leave an empty box.
        QVERIFY(!WalletCreateRefusal::shown("native_wallet_unservable", " ", QString()).text.trimmed().isEmpty());
        const auto transport = WalletCreateRefusal::shownFromTransportError(
            "This node cannot show money in a new wallet: its data was started from an older snapshot. "
            "No wallet was created.", QString());
        QCOMPARE(transport.text, never.text);
        QVERIFY(transport.calm && !transport.retry);
        QVERIFY(transport.oldSnapshotBlock);
        QVERIFY(!transport.text.contains("ensure daemon is running", Qt::CaseInsensitive));
    }
    void oldSnapshotRefusalDoesNotShowSeedOrProgress() {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        QFile cookie(directory.filePath(".cookie"));
        QVERIFY(cookie.open(QIODevice::WriteOnly));
        cookie.write("test:owned-fixture");
        cookie.close();
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        int walletRequests = 0;
        connect(&server, &QTcpServer::newConnection, &server, [&]() {
            while (auto* socket = server.nextPendingConnection()) {
                auto bytes = std::make_shared<QByteArray>();
                connect(socket, &QTcpSocket::readyRead, socket, [&, socket, bytes]() {
                    bytes->append(socket->readAll());
                    const int split = bytes->indexOf("\r\n\r\n");
                    if (split < 0) return;
                    int length = 0;
                    for (const auto& line : bytes->left(split).split('\n')) {
                        if (line.trimmed().toLower().startsWith("content-length:"))
                            length = line.mid(line.indexOf(':') + 1).trimmed().toInt();
                    }
                    if (bytes->size() < split + 4 + length) return;
                    const auto request = QJsonDocument::fromJson(bytes->mid(split + 4, length)).object();
                    const bool wallet = request.value("method").toString() == "wallet.createhd";
                    if (wallet) ++walletRequests;
                    const QByteArray body = request.value("method").toString() == "blockchain.getsnapshotbootstrapstatus"
                        ? R"({"result":{"orchard_history":{"activation_height":150000,"verified_height":150042,"target_height":150100,"requested":true,"ready":false}},"error":null})"
                        : wallet
                        ? R"({"result":null,"error":{"code":-32603,"message":"This node cannot show money in a new wallet: its data was started from an older snapshot. No wallet was created.","data":{"wallet_creation":{"error_code":"native_wallet_unservable","retryable":false}}}})"
                        : R"({"result":142767,"error":null})";
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\nContent-Length: "
                                  + QByteArray::number(body.size()) + "\r\n\r\n" + body);
                    socket->disconnectFromHost();
                });
                connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            }
        });
        ConnectionManager manager;
        manager.setCookiePath(cookie.fileName());
        manager.setDaemonUrl(QString("http://127.0.0.1:%1").arg(server.serverPort()));
        manager.setHealthCheckInterval(30000);
        manager.connectToDaemon();
        QTRY_COMPARE_WITH_TIMEOUT(manager.state(), ConnectionManager::Connected, 3000);
        WalletWizard wizard(&manager, nullptr);
        wizard.setStartId(WalletWizard::Page_CreateSeed);
        wizard.setField("walletName", "BlockedFixtureWallet");
        wizard.show();
        auto* page = qobject_cast<CreateSeedPage*>(wizard.page(WalletWizard::Page_CreateSeed));
        QVERIFY(page);
        QTRY_COMPARE_WITH_TIMEOUT(page->title(), QString("Wallet not created"), 3000);
        QVERIFY(page->subTitle().contains("existing wallet files remain in their original data folder"));
        QCOMPARE(walletRequests, 1);
        auto* progress = page->findChild<QProgressBar*>("orchardHistoryProgress");
        QVERIFY(progress);
        QVERIFY(!progress->isVisible());
        auto* retry = page->findChild<QTimer*>("walletCreationPendingRetry");
        QVERIFY(retry);
        QVERIFY(!retry->isActive());
        for (auto* button : page->findChildren<QPushButton*>()) {
            if (button->text().contains("Reveal Seed")) QVERIFY(!button->isVisible());
        }
        for (auto* group : page->findChildren<QGroupBox*>()) {
            if (group->objectName() == "walletSeedCompatibility") QVERIFY(!group->isVisible());
        }
        wizard.reject();
        manager.disconnectFromDaemon();
    }
    void wizardRetriesOnlyWhilePendingAndOpen() {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        QFile cookie(directory.filePath(".cookie"));
        QVERIFY(cookie.open(QIODevice::WriteOnly));
        cookie.write("test:owned-fixture");
        cookie.close();
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        int walletRequests = 0;
        bool deferredOptIn = true;
        connect(&server, &QTcpServer::newConnection, &server, [&]() {
            while (auto* socket = server.nextPendingConnection()) {
                auto bytes = std::make_shared<QByteArray>();
                connect(socket, &QTcpSocket::readyRead, socket, [&, socket, bytes]() {
                    bytes->append(socket->readAll());
                    const int split = bytes->indexOf("\r\n\r\n");
                    if (split < 0) return;
                    int length = 0;
                    for (const auto& line : bytes->left(split).split('\n')) {
                        if (line.trimmed().toLower().startsWith("content-length:"))
                            length = line.mid(line.indexOf(':') + 1).trimmed().toInt();
                    }
                    if (bytes->size() < split + 4 + length) return;
                    const auto request = QJsonDocument::fromJson(bytes->mid(split + 4, length)).object();
                    const bool wallet = request.value("method").toString() == "wallet.createhd";
                    if (wallet) {
                        ++walletRequests;
                        deferredOptIn = deferredOptIn && request.value("params").toObject()
                            .value("allow_deferred_orchard").toBool(false);
                    }
                    const QByteArray body = request.value("method").toString() == "blockchain.getsnapshotbootstrapstatus"
                        ? R"({"result":{"orchard_history":{"activation_height":150000,"verified_height":150042,"target_height":150100,"requested":true,"ready":false}},"error":null})"
                        : wallet && walletRequests < 3
                        ? R"({"result":null,"error":{"code":-32603,"message":"Orchard history is not ready; wallet was not created. Retry after history sync.","data":{"wallet_creation":{"error_code":"orchard_history_pending","retryable":true}}}})"
                        : wallet
                        ? R"({"result":{"success":true,"mnemonic":"abandon ability able about above absent absorb abstract absurd abuse access accident","wallet_name":"FreshGateWallet","first_address":"din1pfixture","first_p2mr_address":"din1rfixture","orchard_deferred":true,"addresses_ready":false},"error":null})"
                        : R"({"result":142767,"error":null})";
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\nContent-Length: "
                                  + QByteArray::number(body.size()) + "\r\n\r\n" + body);
                    socket->disconnectFromHost();
                });
                connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            }
        });
        ConnectionManager manager;
        manager.setCookiePath(cookie.fileName());
        manager.setDaemonUrl(QString("http://127.0.0.1:%1").arg(server.serverPort()));
        manager.setHealthCheckInterval(30000);
        manager.connectToDaemon();
        QTRY_COMPARE_WITH_TIMEOUT(manager.state(), ConnectionManager::Connected, 3000);
        WalletWizard wizard(&manager, nullptr);
        wizard.setStartId(WalletWizard::Page_CreateSeed);
        wizard.setField("walletName", "FreshGateWallet");
        wizard.show();
        auto* page = qobject_cast<CreateSeedPage*>(wizard.page(WalletWizard::Page_CreateSeed));
        QVERIFY(page);
        auto* retry = page->findChild<QTimer*>("walletCreationPendingRetry");
        QVERIFY(retry);
        auto* progress = page->findChild<QProgressBar*>("orchardHistoryProgress");
        QVERIFY(progress);
        QTRY_VERIFY_WITH_TIMEOUT(progress->isVisible(), 3000);
        QTRY_COMPARE_WITH_TIMEOUT(progress->maximum(), 100, 3000);
        QCOMPARE(progress->value(), 42);
        QTRY_VERIFY_WITH_TIMEOUT(retry->isActive(), 3000);
        QCOMPARE(walletRequests, 1);
        retry->setInterval(200);
        QTRY_VERIFY_WITH_TIMEOUT(walletRequests >= 3, 3000);
        QVERIFY(deferredOptIn);
        QTRY_VERIFY_WITH_TIMEOUT(page->property("orchardDeferred").toBool(), 3000);
        QCOMPARE(page->property("firstOrchardAddress").toString(), QString());
        QLabel* seedLabel = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT(([&] {
            for (auto* label : page->findChildren<QLabel*>()) {
                if (label->text() == "[Seed hidden. Click Reveal Seed]") {
                    seedLabel = label;
                    return true;
                }
            }
            return false;
        }()), 3000);
        QVERIFY(seedLabel);
        QVERIFY(!retry->isActive());
        QVERIFY(!seedLabel->text().contains("abandon"));
        QPushButton* reveal = nullptr;
        for (auto* button : page->findChildren<QPushButton*>()) {
            if (button->text().contains("Reveal Seed")) reveal = button;
        }
        QVERIFY(reveal);
        QVERIFY(reveal->isEnabled());
        reveal->click();
        QVERIFY(seedLabel->text().contains("abandon"));
        reveal->click();
        QCOMPARE(seedLabel->text(), QString("[Seed hidden. Click Reveal Seed]"));
        wizard.reject();
        QVERIFY(!retry->isActive());
        const int atClose = walletRequests;
        QTest::qWait(300);
        QCOMPARE(walletRequests, atClose);
        manager.disconnectFromDaemon();
    }
    void initTestCase() {
        QVERIFY(dir_.isValid());
        QVERIFY(endpoint_.listen(QHostAddress::LocalHost));
        // Keep the isolated RPC socket open. Tests deliver explicit RPC
        // replies; closing the test socket would trigger connection-loss
        // banners and obscure the wallet state under test during waits.
        connect(&endpoint_, &QTcpServer::newConnection, this, [this] {
            while (auto* socket = endpoint_.nextPendingConnection()) {
                connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            }
        });
        qputenv("DINERO_RPC_URL", QString("http://127.0.0.1:%1/").arg(endpoint_.serverPort()).toUtf8());
        QCoreApplication::setOrganizationName("DineroWalletLayoutTest");
        QCoreApplication::setApplicationName("IsolatedWalletLayout");
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir_.path());
        QSettings().setValue("updates/check_enabled", false);
    }

    void balanceReadsWithThousandsSeparators() {
        auto window = makeWindow();
        QVERIFY(window);
        feedBalance(*window);
        QCOMPARE(named<QLabel>(*window, "walletTotalBalance")->text(), QString("636,799.99999731 DIN"));
        QCOMPARE(named<QLabel>(*window, "lblTransparentTaprootBalance")->text(), QString("593,899.99999731 DIN"));
        QCOMPARE(named<QLabel>(*window, "lblTransparentP2mrBalance")->text(), QString("42,900.00000000 DIN"));
    }

    void walletWheelScrollsBackAtNormalMouseWheelRate() {
        auto window = makeWindow(1440, 600);
        QVERIFY(window);
        auto* area = qobject_cast<QScrollArea*>(window->findChild<QTabWidget*>()->currentWidget());
        auto* balance = named<QLabel>(*window, "walletTotalBalance");
        QVERIFY(area && balance);
        auto* bar = area->verticalScrollBar();
        QVERIFY(bar && bar->maximum() > 0);
        bar->setValue(bar->maximum());
        const int before = bar->value();
        const QPoint at = balance->rect().center();
        QWheelEvent wheel(at, balance->mapToGlobal(at), QPoint(), QPoint(0, 120),
                          Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
        QCoreApplication::sendEvent(balance, &wheel);
        const int expected = QApplication::wheelScrollLines() * std::max(1, bar->singleStep());
        QCOMPARE(before - bar->value(), expected);
    }

    void recoveryRefusalDoesNotReplaceKnownBalanceWithZero() {
        auto window = makeWindow();
        QVERIFY(window);
        feedBalance(*window);
        auto* rpc = window->findChild<RpcClient*>();
        QVERIFY(rpc);
        auto* total = named<QLabel>(*window, "walletTotalBalance");
        auto* transparent = named<QLabel>(*window, "lblTransparentTaprootBalance");
        auto* maturing = named<QLabel>(*window, "lblImmature");
        QVERIFY(total && transparent && maturing);
        const QString priorTotal = total->text();
        const QString priorTransparent = transparent->text();
        const QString priorMaturing = maturing->text();

        // Core returns financial-read refusals inside the RPC result object.
        // A missing amount must never be interpreted as a real zero balance.
        Q_EMIT rpc->rpcResult("wallet.getbalance", QJsonObject{
            {"error", "Balance query error: orchard_wallet_delivery_pending"}});
        Q_EMIT rpc->rpcResult("wallet.gettotalbalance", QJsonObject{
            {"error", "Balance query error: orchard_wallet_delivery_pending"}});
        QCoreApplication::processEvents();
        QCOMPARE(total->text(), priorTotal);
        QCOMPARE(transparent->text(), priorTransparent);
        QCOMPARE(maturing->text(), priorMaturing);

        // A complete numeric response with an actual zero is still accepted.
        Q_EMIT rpc->rpcResult("wallet.getbalance", QJsonObject{
            {"walletname", ""}, {"confirmed", 0.0},
            {"unconfirmed", 0.0}, {"immature", 0.0}});
        QCoreApplication::processEvents();
        QCOMPARE(total->text(), QString("0.00000000 DIN"));
    }

    void recoveryRefusalBeforeFirstBalanceIsUnavailable() {
        auto window = makeWindow();
        QVERIFY(window);
        auto* rpc = window->findChild<RpcClient*>();
        QVERIFY(rpc);
        Q_EMIT rpc->rpcResult("wallet.getbalance", QJsonObject{
            {"error", "Balance query error: orchard_wallet_delivery_pending"}});
        QCoreApplication::processEvents();
        QCOMPARE(named<QLabel>(*window, "walletTotalBalance")->text(), QString("Balance unavailable"));
    }

    void recoveringWalletWaitsForVerifiedHistoryAndFreshNamedBalance() {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        QFile marker(root.filePath(dinero::qt::kWalletRecoveryTargetMarker));
        QVERIFY(marker.open(QIODevice::WriteOnly));
        marker.write("wallet_recovery_target_version=1\nstate=complete\nsource=/old\n");
        marker.close();
        MainWindow window(dinero::qt::DaemonBootstrapOwner::ApplicationMain, nullptr, root.path());
        auto* rpc = window.findChild<RpcClient*>();
        QVERIFY(rpc);
        QCOMPARE(rpc->datadir(), root.path());
        QVERIFY(bindTestWallet(window, "Oscar"));
        auto* total = named<QLabel>(window, "walletTotalBalance");
        QVERIFY(total);
        const auto balance = [](const QString& name, double amount) {
            return QJsonObject{{"walletname", name}, {"confirmed", amount},
                               {"unconfirmed", 0.0}, {"immature", 0.0}};
        };
        const auto chain = [&](int height, int headers) {
            Q_EMIT rpc->rpcResult("blockchain.getinfo", QJsonObject{
                {"blocks", height}, {"headers", headers}});
        };
        const auto sync = [&](bool ready) {
            Q_EMIT rpc->rpcResult("recovery.sync", QJsonObject{
                {"active_height", 100}, {"initialblockdownload", false},
                {"block_download", QJsonObject{{"is_fully_synchronized", ready}}}});
        };
        chain(1, 100);
        Q_EMIT rpc->rpcResult("wallet.getbalance", balance("Oscar", 0));
        QCOMPARE(total->text(), QString("Checking wallet history…"));
        QVERIFY(!window.walletSendReady_ && !window.walletBalanceAccepted_);
        chain(100, 100);
        QVERIFY(window.recoveryStatusPending_);
        sync(false);
        QVERIFY(!window.recoveryBalancePending_);
        chain(100, 100);
        sync(true);
        QVERIFY(window.recoveryBalancePending_);
        Q_EMIT rpc->rpcResult("wallet.getbalance", balance("Oscar", 0));
        Q_EMIT rpc->rpcResult("recovery.balance", balance("Another", 77));
        QVERIFY(!window.walletBalanceAccepted_);
        chain(100, 100);
        sync(true);
        QJsonObject partial = balance("Oscar", 0);
        partial.insert("whole_wallet_ready", false);
        Q_EMIT rpc->rpcResult("recovery.balance", partial);
        QVERIFY(!window.walletBalanceAccepted_);
        chain(100, 100);
        sync(true);
        auto transparent = balance("Oscar", 42);
        transparent.insert("wallet_scope", "legacy_transparent_only");
        transparent.insert("balance_scope", "transparent_current_tip");
        transparent.insert("whole_wallet_ready", false);
        transparent.insert("send_ready", true);
        transparent.insert("send_scope", "transparent_recovered_v3");
        Q_EMIT rpc->rpcResult("recovery.balance", transparent);
        QVERIFY(window.walletTransparentV3SendReady_);
        QVERIFY(window.walletBalanceAccepted_ && window.walletSendReady_);
        QVERIFY(total->text().contains("42"));
        QVERIFY(!window.checkingRecoveredHistory_);
        window.clearWalletScopedUiState();
        QVERIFY(window.checkingRecoveredHistory_);
        QVERIFY(!window.walletBalanceAccepted_);
        QVERIFY(bindTestWallet(window, "Another"));
        Q_EMIT rpc->rpcResult("wallet.getbalance", balance("Another", 0));
        QVERIFY(!window.walletBalanceAccepted_);
        chain(100, 100);
        sync(true);
        Q_EMIT rpc->rpcResult("recovery.balance", balance("Another", 0));
        QVERIFY(window.walletBalanceAccepted_);
        QVERIFY(total->text().contains("0.00000000"));
    }

    void twoWalletSetsCanSwitchWithoutReopeningOriginal() {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const auto older = root.filePath("Dinero-recovered-1");
        const auto newer = root.filePath("Dinero-current-1");
        QVERIFY(QDir().mkdir(older) && QDir().mkdir(newer));
        QFile marker(QDir(older).filePath(dinero::qt::kWalletRecoveryTargetMarker));
        QVERIFY(marker.open(QIODevice::WriteOnly));
        marker.write("wallet_recovery_target_version=1\nstate=complete\nsource=/old\n");
        marker.close();
        QSettings prefs;
        prefs.setValue(dinero::qt::kActiveDirAfterLegacySnapshotKey, newer);
        prefs.setValue(dinero::qt::kRecoveredWalletDirKey, older);
        MainWindow window(dinero::qt::DaemonBootstrapOwner::ApplicationMain, nullptr, newer);
        auto* button = named<QPushButton>(window, "switchWalletSet");
        QVERIFY(button);
        QVERIFY(button->text().contains("older wallets"));
        button->click();
        QVERIFY(prefs.value(dinero::qt::kUsePreservedLegacyDirKey).toBool());
        QCOMPARE(window.findChild<RpcClient*>()->datadir(), newer);
        prefs.remove(dinero::qt::kUsePreservedLegacyDirKey);
        prefs.remove(dinero::qt::kActiveDirAfterLegacySnapshotKey);
        prefs.remove(dinero::qt::kRecoveredWalletDirKey);
    }

    void productionBalanceRpcErrorMarksVerifiedAmountStaleAndDisablesSend() {
        auto window = makeWindow();
        QVERIFY(window);
        auto* rpc = window->findChild<RpcClient*>();
        QVERIFY(rpc);
        QVERIFY(bindTestWallet(*window, "RecoveryTestWallet"));
        window->checkRescanStatus();
        Q_EMIT rpc->rpcResult("wallet.getinfo", QJsonObject{
            {"hd_enabled", true}, {"wallet_name", "RecoveryTestWallet"},
            {"unlocked", true}, {"scanning", false}});
        Q_EMIT rpc->rpcResult("wallet.getbalance", QJsonObject{
            {"walletname", "RecoveryTestWallet"}, {"confirmed", 12.0},
            {"unconfirmed", 0.0}, {"immature", 5.0}, {"send_ready", true}});
        QCoreApplication::processEvents();
        auto* total = named<QLabel>(*window, "walletTotalBalance");
        auto* maturing = named<QLabel>(*window, "lblImmature");
        auto* scope = named<QLabel>(*window, "walletBalanceScope");
        auto* send = named<QPushButton>(*window, "walletSendButton");
        QVERIFY(total && maturing && scope && send);
        QCOMPARE(total->text(), QString("12.00000000 DIN"));
        QCOMPARE(maturing->text(), QString("5.00000000 DIN"));
        QVERIFY(window->walletSendReady_);
        QVERIFY(send->isEnabled());

        // The live HTTP dispatcher promotes wallet_balance_not_current to
        // this top-level RPC error, rather than delivering an error-shaped
        // rpcResult object to the existing balance handler.
        Q_EMIT rpc->rpcError("wallet.getbalance", -32603,
            "Legacy transparent wallet is catching up to the selected chain");
        QCoreApplication::processEvents();
        QCOMPARE(total->text(), QString("12.00000000 DIN"));
        QCOMPARE(maturing->text(), QString("5.00000000 DIN"));
        QVERIFY(!scope->isHidden());
        QVERIFY(scope->text().contains("Last verified"));
        QVERIFY(scope->text().contains("UTC"));
        QVERIFY(scope->text().contains("waiting for current wallet balance"));
        QVERIFY(!window->walletSendReady_);
        QVERIFY(!send->isEnabled());

        // Other wallet-scoped polling must not rewrite a stale display.
        Q_EMIT rpc->rpcResult("wallet.shieldedbalance", QJsonObject{
            {"walletname", "RecoveryTestWallet"}, {"balance_una", 200000000.0},
            {"spend_enabled", true}});
        Q_EMIT rpc->rpcResult("wallet.gettotalbalance", QJsonObject{
            {"walletname", "RecoveryTestWallet"}, {"total_balance", 1000.0}});
        QCoreApplication::processEvents();
        QCOMPARE(total->text(), QString("12.00000000 DIN"));

        Q_EMIT rpc->rpcResult("wallet.getbalance", QJsonObject{
            {"walletname", "RecoveryTestWallet"}, {"confirmed", 13.0},
            {"unconfirmed", 0.0}, {"immature", 6.0}, {"send_ready", true}});
        QCoreApplication::processEvents();
        QVERIFY(scope->isHidden());
        QVERIFY(send->isEnabled());
        QCOMPARE(maturing->text(), QString("6.00000000 DIN"));

        QVERIFY(bindTestWallet(*window, "Other"));
        QCOMPARE(total->text(), QString("Loading..."));
        Q_EMIT rpc->rpcError("wallet.getbalance", -32603,
            "Legacy transparent wallet is catching up to the selected chain");
        QCoreApplication::processEvents();
        QCOMPARE(total->text(), QString("Balance unavailable"));
        QVERIFY(scope->isHidden());
        QVERIFY(!send->isEnabled());
    }

    void briefCatchUpPausesSendingWithoutLeavingAStaleGlobalWarning() {
        auto window = makeWindow();
        QVERIFY(window);
        auto* rpc = window->findChild<RpcClient*>();
        QVERIFY(rpc);
        QVERIFY(bindTestWallet(*window, "RecoveryTestWallet"));
        QSignalBlocker connectionSignals(window->connectionMgr_);
        auto* total = named<QLabel>(*window, "walletTotalBalance");
        auto* scope = named<QLabel>(*window, "walletBalanceScope");
        auto* error = named<QLabel>(*window, "walletGlobalError");
        auto* send = named<QPushButton>(*window, "walletSendButton");
        QVERIFY(total && scope && error && send);
        window->checkRescanStatus();
        Q_EMIT rpc->rpcResult("wallet.getinfo", QJsonObject{
            {"hd_enabled", true}, {"wallet_name", "RecoveryTestWallet"},
            {"unlocked", true}, {"scanning", false}});
        const QJsonObject balance{{"walletname", "RecoveryTestWallet"},
                                  {"confirmed", 12.0}, {"unconfirmed", 0.0},
                                  {"immature", 5.0}, {"send_ready", true}};
        Q_EMIT rpc->rpcResult("wallet.getbalance", balance);
        QVERIFY(send->isEnabled());

        Q_EMIT rpc->rpcError("wallet.getinfo", -32603,
            "Legacy transparent wallet is catching up to the selected chain");
        QVERIFY(!send->isEnabled());
        QVERIFY(window->walletBalanceUnavailable_);
        QCOMPARE(total->text(), QString("12.00000000 DIN"));
        QVERIFY(!scope->isHidden());
        QVERIFY2(error->isHidden() || !error->text().startsWith("Wallet balance unavailable;"),
                 "a one-block catch-up showed the global balance warning immediately");

        Q_EMIT rpc->rpcResult("wallet.getbalance", balance);
        QVERIFY(send->isEnabled());
        QVERIFY(!window->walletBalanceUnavailable_);
        QVERIFY(scope->isHidden());
        QTest::qWait(6100);
        QVERIFY2(error->isHidden() || !error->text().startsWith("Wallet balance unavailable;"),
                 "an old catch-up timer revived the warning after balance recovery");
    }

    void prolongedCatchUpShowsTheWarningAndKeepsSendingPaused() {
        auto window = makeWindow();
        QVERIFY(window);
        auto* rpc = window->findChild<RpcClient*>();
        QVERIFY(rpc);
        QVERIFY(bindTestWallet(*window, "RecoveryTestWallet"));
        QSignalBlocker connectionSignals(window->connectionMgr_);
        auto* error = named<QLabel>(*window, "walletGlobalError");
        auto* send = named<QPushButton>(*window, "walletSendButton");
        QVERIFY(error && send);
        window->checkRescanStatus();
        Q_EMIT rpc->rpcResult("wallet.getinfo", QJsonObject{
            {"hd_enabled", true}, {"wallet_name", "RecoveryTestWallet"},
            {"unlocked", true}, {"scanning", false}});
        Q_EMIT rpc->rpcResult("wallet.getbalance", QJsonObject{
            {"walletname", "RecoveryTestWallet"}, {"confirmed", 12.0},
            {"unconfirmed", 0.0}, {"immature", 5.0}, {"send_ready", true}});
        QVERIFY(send->isEnabled());
        QVERIFY(window->walletBalanceAccepted_);
        QVERIFY(!window->walletBalanceUnavailable_);
        const qint64 verifiedAt = window->walletBalanceVerifiedAtMs_;
        const QString wallet = window->currentWalletName_;
        Q_EMIT rpc->rpcError("wallet.getbalance", -32603,
            "Legacy transparent wallet is catching up to the selected chain");
        QVERIFY(!send->isEnabled());
        QVERIFY(window->walletBalanceUnavailable_);
        QTest::qWait(7000);
        QVERIFY2(error->isVisible() && error->text().startsWith("Wallet balance unavailable;"),
                 qPrintable(QString("global warning after grace: visible=%1 text='%2' balanceUnavailable=%3 accepted=%4 sameWallet=%5 sameTimestamp=%6")
                     .arg(error->isVisible()).arg(error->text())
                     .arg(window->walletBalanceUnavailable_).arg(window->walletBalanceAccepted_)
                     .arg(window->currentWalletName_ == wallet)
                     .arg(window->walletBalanceVerifiedAtMs_ == verifiedAt)));
        QVERIFY(!send->isEnabled());
    }

    // A recovery folder syncs from the first block for days. Each new block
    // makes the wallet catch up again, so the global warning must not come and
    // go with every block while the node itself is far behind.
    void catchUpWhileTheNodeIsStillSyncingReadsAsProgress() {
        auto window = makeWindow();
        QVERIFY(window);
        auto* rpc = window->findChild<RpcClient*>();
        QVERIFY(rpc);
        QVERIFY(bindTestWallet(*window, "RecoveryTestWallet"));
        QSignalBlocker connectionSignals(window->connectionMgr_);
        auto* total = named<QLabel>(*window, "walletTotalBalance");
        auto* scope = named<QLabel>(*window, "walletBalanceScope");
        auto* error = named<QLabel>(*window, "walletGlobalError");
        auto* send = named<QPushButton>(*window, "walletSendButton");
        QVERIFY(total && scope && error && send);
        window->checkRescanStatus();
        Q_EMIT rpc->rpcResult("blockchain.getinfo", QJsonObject{
            {"blocks", 150000}, {"headers", 185000}});
        Q_EMIT rpc->rpcResult("wallet.getinfo", QJsonObject{
            {"hd_enabled", true}, {"wallet_name", "RecoveryTestWallet"},
            {"unlocked", true}, {"scanning", false}});
        Q_EMIT rpc->rpcResult("wallet.getbalance", QJsonObject{
            {"walletname", "RecoveryTestWallet"}, {"confirmed", 12.0},
            {"unconfirmed", 0.0}, {"immature", 5.0}, {"send_ready", true}});
        QVERIFY(send->isEnabled());

        Q_EMIT rpc->rpcError("wallet.getbalance", -32603,
            "Legacy transparent wallet is catching up to the selected chain");
        QTest::qWait(7000);
        QVERIFY2(error->isHidden() || !error->text().startsWith("Wallet balance unavailable;"),
                 qPrintable("a node that is still syncing showed the balance warning: " + error->text()));
        QCOMPARE(total->text(), QString("12.00000000 DIN"));
        QVERIFY(!scope->isHidden());
        QVERIFY2(scope->text().contains("still syncing"), qPrintable(scope->text()));
        QVERIFY(!window->walletSendReady_);
        QVERIFY(!send->isEnabled());

        // The node reaches the tip but the wallet is still stale: that is no
        // longer progress, so the usual warning appears.
        Q_EMIT rpc->rpcResult("blockchain.getinfo", QJsonObject{
            {"blocks", 185000}, {"headers", 185000}});
        QCoreApplication::processEvents();
        QVERIFY2(!scope->text().contains("still syncing"), qPrintable(scope->text()));
        QTest::qWait(6500);
        QVERIFY2(error->isVisible() && error->text().startsWith("Wallet balance unavailable;"),
                 qPrintable("no warning once the node caught up: " + error->text()));
        QVERIFY2(!scope->text().contains("still syncing"), qPrintable(scope->text()));
        QVERIFY(!send->isEnabled());
    }

    // A wallet copy cut short (the app quit during it) is resumed by the next
    // "Recover existing wallets" from the same old folder, not left behind.
    void unfinishedWalletCopyIsResumedFromTheSameOldFolderOnly() {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        QSettings settings(root.filePath("settings.ini"), QSettings::IniFormat);
        const QString oldFolder = root.filePath("Dinero");
        const QString target = root.filePath("Dinero-recovered-1");
        QVERIFY(QDir().mkpath(oldFolder));
        QVERIFY(QDir().mkpath(target));
        const auto writeMarker = [&](const QString& source) {
            QFile marker(QDir(target).filePath(QString::fromLatin1(dinero::qt::kWalletRecoveryTargetMarker)));
            QVERIFY(marker.open(QIODevice::WriteOnly | QIODevice::Truncate));
            marker.write(QString("state=unfinished\nsource=%1\n").arg(source).toUtf8());
        };

        QVERIFY(!dinero::qt::ResumableWalletRecoveryTarget(settings, oldFolder));
        dinero::qt::RememberPendingWalletRecovery(settings, target);
        // Killed before dinerod wrote its marker: nothing to resume yet, but
        // the folder is still remembered for when the marker appears.
        QVERIFY(!dinero::qt::ResumableWalletRecoveryTarget(settings, oldFolder));

        writeMarker(oldFolder);
        QCOMPARE(dinero::qt::ResumableWalletRecoveryTarget(settings, oldFolder).value_or(QString()), target);
        QCOMPARE(dinero::qt::ResumableWalletRecoveryTarget(settings, oldFolder + "/").value_or(QString()), target);
#ifdef Q_OS_WIN
        // QFile::link creates a shell shortcut on Windows. A folder picker
        // supplies the destination directory, not the shortcut file itself.
        const QString shortcut = root.filePath("old-link.lnk");
        QVERIFY(QFile::link(oldFolder, shortcut));
        const QString alias = QFileInfo(shortcut).symLinkTarget();
        QVERIFY(QFileInfo(alias).isDir());
        QCOMPARE(dinero::qt::ResumableWalletRecoveryTarget(
                     settings, QDir::toNativeSeparators(root.filePath("Dinero/../Dinero"))).value_or(QString()),
                 target);
#else
        const QString alias = root.filePath("old-link");
        QVERIFY(QFile::link(oldFolder, alias));
#endif
        QCOMPARE(dinero::qt::ResumableWalletRecoveryTarget(settings, alias).value_or(QString()), target);

        // Another old folder never picks it up, and does not forget it.
        const QString otherOld = root.filePath("Other");
        QVERIFY(QDir().mkpath(otherOld));
        QVERIFY(!dinero::qt::ResumableWalletRecoveryTarget(settings, otherOld));
        QCOMPARE(dinero::qt::ResumableWalletRecoveryTarget(settings, oldFolder).value_or(QString()), target);

        dinero::qt::ForgetPendingWalletRecovery(settings);
        QVERIFY(!dinero::qt::ResumableWalletRecoveryTarget(settings, oldFolder));

        // A remembered folder that was deleted is forgotten.
        dinero::qt::RememberPendingWalletRecovery(settings, target);
        QVERIFY(QDir(target).removeRecursively());
        QVERIFY(!dinero::qt::ResumableWalletRecoveryTarget(settings, oldFolder));
        QVERIFY(!settings.contains(QString::fromLatin1(dinero::qt::kPendingWalletRecoveryKey)));
    }

    // A days-long sync shows how fast blocks arrive, measured over the last
    // few minutes, and no time estimate.
    void syncProgressShowsTheRecentBlockRate() {
        auto window = makeWindow();
        QVERIFY(window);
        auto* rpc = window->findChild<RpcClient*>();
        QVERIFY(rpc);
        QSignalBlocker connectionSignals(window->connectionMgr_);
        // Four minutes back, inside the five-minute window: a sample at exactly
        // five minutes falls out of it if the reply is handled a millisecond later.
        window->syncRate_.Add(QDateTime::currentMSecsSinceEpoch() - 4 * 60 * 1000, 149968);
        Q_EMIT rpc->rpcResult("blockchain.getinfo", QJsonObject{
            {"blocks", 150000}, {"headers", 185000}});
        QCoreApplication::processEvents();
        const QString text = window->lblSyncProgress_->text();
        QVERIFY2(text.contains("150000 / 185000"), qPrintable(text));
        QVERIFY2(text.contains("8.0 blocks/min"), qPrintable(text));
        QVERIFY2(!text.contains("remaining") && !text.contains("left"), qPrintable(text));

        Q_EMIT rpc->rpcResult("blockchain.getinfo", QJsonObject{
            {"blocks", 185000}, {"headers", 185000}});
        QCoreApplication::processEvents();
        QVERIFY2(!window->lblSyncProgress_->text().contains("blocks/min"),
                 qPrintable(window->lblSyncProgress_->text()));
    }

    // Only the catching-up answer is progress. Any other reason a balance is
    // unavailable keeps its warning, even while the node is still syncing.
    void otherBalanceFailuresWhileTheNodeSyncsStillWarn() {
        auto window = makeWindow();
        QVERIFY(window);
        auto* rpc = window->findChild<RpcClient*>();
        QVERIFY(rpc);
        QVERIFY(bindTestWallet(*window, "RecoveryTestWallet"));
        QSignalBlocker connectionSignals(window->connectionMgr_);
        auto* scope = named<QLabel>(*window, "walletBalanceScope");
        auto* error = named<QLabel>(*window, "walletGlobalError");
        QVERIFY(scope && error);
        window->checkRescanStatus();
        Q_EMIT rpc->rpcResult("blockchain.getinfo", QJsonObject{
            {"blocks", 150000}, {"headers", 185000}});
        Q_EMIT rpc->rpcResult("wallet.getinfo", QJsonObject{
            {"hd_enabled", true}, {"wallet_name", "RecoveryTestWallet"},
            {"unlocked", true}, {"scanning", false}});
        const QJsonObject balance{{"walletname", "RecoveryTestWallet"},
                                  {"confirmed", 12.0}, {"unconfirmed", 0.0},
                                  {"immature", 5.0}, {"send_ready", true}};
        Q_EMIT rpc->rpcResult("wallet.getbalance", balance);

        Q_EMIT rpc->rpcError("wallet.getbalance", -32603, "Wallet database is busy");
        QCoreApplication::processEvents();
        QVERIFY2(error->isVisible() && error->text().startsWith("Wallet balance unavailable;"),
                 qPrintable("another balance failure lost its warning: " + error->text()));
        QVERIFY2(!scope->text().contains("still syncing"), qPrintable(scope->text()));

        Q_EMIT rpc->rpcResult("wallet.getbalance", balance);
        Q_EMIT rpc->rpcError("wallet.getinfo", -32603,
            "Wallet setup stopped: this wallet records history that is not on this chain "
            "(3 entries, first at block 101). The wallet's keys are unchanged.");
        QCoreApplication::processEvents();
        QVERIFY2(!scope->text().contains("still syncing"),
                 qPrintable("a stopped wallet was described as syncing: " + scope->text()));
    }

    void addressAndHistoryCatchUpStayInTheirPanelsAndClearOnSuccess() {
        auto window = makeWindow();
        QVERIFY(window);
        auto* rpc = window->findChild<RpcClient*>();
        auto* error = named<QLabel>(*window, "walletGlobalError");
        auto* addresses = named<QLabel>(*window, "addressListStatus");
        auto* history = named<QLabel>(*window, "transactionListStatus");
        QVERIFY(rpc && error && addresses && history);
        const QString catchingUp = "Legacy transparent wallet is catching up to the selected chain";

        Q_EMIT rpc->rpcError("wallet.listaddresses", -32603, catchingUp);
        Q_EMIT rpc->rpcError("wallet.listtransactions", -32603, catchingUp);
        QVERIFY(!addresses->isHidden());
        QVERIFY(!history->isHidden());
        QVERIFY(addresses->text().contains("refresh automatically"));
        QVERIFY(history->text().contains("refresh automatically"));
        QVERIFY(error->isHidden() ||
                (!error->text().contains("wallet.listaddresses") &&
                 !error->text().contains("wallet.listtransactions")));

        Q_EMIT rpc->rpcResult("wallet.listaddresses", QJsonArray{});
        Q_EMIT rpc->rpcResult("wallet.listtransactions", QJsonArray{});
        QVERIFY(addresses->isHidden());
        QVERIFY(history->isHidden());
    }

    void lateOldWalletReplyCannotBeAcceptedAfterSwitch() {
        auto window = makeWindow();
        QVERIFY(window);
        auto* rpc = window->findChild<RpcClient*>();
        QVERIFY(rpc);
        QVERIFY(bindTestWallet(*window, "RecoveryTestWallet"));
        Q_EMIT rpc->rpcResult("wallet.getbalance", QJsonObject{
            {"walletname", "RecoveryTestWallet"}, {"confirmed", 12.0},
            {"unconfirmed", 0.0}, {"immature", 5.0}});
        QCoreApplication::processEvents();
        QCOMPARE(named<QLabel>(*window, "walletTotalBalance")->text(), QString("12.00000000 DIN"));
        QCOMPARE(named<QLabel>(*window, "lblImmature")->text(), QString("5.00000000 DIN"));

        QVERIFY(bindTestWallet(*window, "Other"));
        QCOMPARE(named<QLabel>(*window, "walletTotalBalance")->text(), QString("Loading..."));
        QCOMPARE(named<QLabel>(*window, "lblImmature")->text(), QString("Loading..."));
        Q_EMIT rpc->rpcResult("wallet.getbalance", QJsonObject{
            {"walletname", "RecoveryTestWallet"}, {"confirmed", 99.0},
            {"unconfirmed", 0.0}, {"immature", 0.0}});
        QCoreApplication::processEvents();
        QCOMPARE(named<QLabel>(*window, "walletTotalBalance")->text(), QString("Loading..."));
        Q_EMIT rpc->rpcResult("wallet.getbalance", QJsonObject{
            {"walletname", "Other"}, {"confirmed", 7.0},
            {"unconfirmed", 0.0}, {"immature", 0.0}});
        QCoreApplication::processEvents();
        QCOMPARE(named<QLabel>(*window, "walletTotalBalance")->text(), QString("7.00000000 DIN"));
        Q_EMIT rpc->rpcResult("wallet.shieldedbalance", QJsonObject{
            {"walletname", "Other"}, {"balance_una", 200000000.0},
            {"spend_enabled", true}});
        QCoreApplication::processEvents();
        QCOMPARE(named<QLabel>(*window, "walletTotalBalance")->text(), QString("9.00000000 DIN"));
        // A chain-level error without wallet identity may be an old reply.
        Q_EMIT rpc->rpcResult("wallet.shieldedbalance", QJsonObject{
            {"error", "shielded_not_active"}});
        QCoreApplication::processEvents();
        QCOMPARE(named<QLabel>(*window, "walletTotalBalance")->text(), QString("9.00000000 DIN"));
        Q_EMIT rpc->rpcResult("wallet.shieldedbalance", QJsonObject{
            {"walletname", "RecoveryTestWallet"}, {"balance_una", 18000000000.0},
            {"spend_enabled", true}});
        QCoreApplication::processEvents();
        QCOMPARE(named<QLabel>(*window, "walletTotalBalance")->text(), QString("9.00000000 DIN"));
    }

    void incompleteShieldedReplyCannotEraseKnownAmount() {
        auto window = makeWindow();
        QVERIFY(window);
        feedBalance(*window);
        auto* rpc = window->findChild<RpcClient*>();
        QVERIFY(rpc);
        Q_EMIT rpc->rpcResult("wallet.shieldedbalance", QJsonObject{
            {"walletname", ""}, {"balance_una", 18000000000.0},
            {"spend_enabled", true}});
        QCoreApplication::processEvents();
        auto* total = named<QLabel>(*window, "walletTotalBalance");
        QVERIFY(total);
        const QString priorTotal = total->text();
        QVERIFY(priorTotal.contains("636,979."));

        Q_EMIT rpc->rpcResult("wallet.shieldedbalance", QJsonObject{});
        QCoreApplication::processEvents();
        QCOMPARE(total->text(), priorTotal);
    }

    void pendingWalletInfoDoesNotUnloadOrLockSelectedWallet() {
        auto window = makeWindow();
        QVERIFY(window);
        auto* rpc = window->findChild<RpcClient*>();
        QVERIFY(rpc);
        QVERIFY(bindTestWallet(*window, "RecoveryTestWallet"));
        QVERIFY(hasSelectedWallet(*window, "RecoveryTestWallet"));
        // refresh attaches the normal wallet.getinfo rescan/status listener.
        QVERIFY(QMetaObject::invokeMethod(window.get(), "refresh", Qt::DirectConnection));
        Q_EMIT rpc->rpcResult("wallet.getinfo", QJsonObject{
            {"error", "wallet_balance_not_current"}, {"retryable", true},
            {"walletname", "RecoveryTestWallet"}});
        QCoreApplication::processEvents();
        QVERIFY(hasSelectedWallet(*window, "RecoveryTestWallet"));
        QVERIFY(!hasLabelText(*window, "No wallet loaded"));
    }

    void transparentOnlyBalanceCannotEnableSend() {
        auto window = makeWindow();
        QVERIFY(window);
        auto* rpc = window->findChild<RpcClient*>();
        QVERIFY(rpc);
        QVERIFY(bindTestWallet(*window, "RecoveryTestWallet"));
        window->checkRescanStatus();
        Q_EMIT rpc->rpcResult("wallet.getinfo", QJsonObject{
            {"hd_enabled", true}, {"wallet_name", "RecoveryTestWallet"},
            {"unlocked", true}, {"scanning", false}});
        QCoreApplication::processEvents();
        auto* send = named<QPushButton>(*window, "walletSendButton");
        QVERIFY(send);

        Q_EMIT rpc->rpcResult("wallet.getbalance", QJsonObject{
            {"walletname", "RecoveryTestWallet"}, {"confirmed", 12.0},
            {"unconfirmed", 0.0}, {"immature", 5.0},
            {"wallet_scope", "legacy_transparent_only"},
            {"send_ready", false},
            {"send_unavailable_reason", "Orchard wallet enrollment is required before sending"}});
        QCoreApplication::processEvents();
        QCOMPARE(named<QLabel>(*window, "walletTotalBalance")->text(), QString("12.00000000 DIN"));
        auto* scope = named<QLabel>(*window, "walletBalanceScope");
        QVERIFY(scope);
        QVERIFY(!scope->isHidden());
        QVERIFY(scope->text().contains("Sending paused"));
        QVERIFY(!send->isEnabled());
        QVERIFY(send->toolTip().contains("Orchard wallet enrollment"));

        // A later enrolled response can restore normal send controls without
        // changing the selected wallet or its displayed balance.
        Q_EMIT rpc->rpcResult("wallet.getbalance", QJsonObject{
            {"walletname", "RecoveryTestWallet"}, {"confirmed", 12.0},
            {"unconfirmed", 0.0}, {"immature", 5.0}, {"send_ready", true}});
        QCoreApplication::processEvents();
        QVERIFY(send->isEnabled());
        QVERIFY(scope->isHidden());
    }

    void recoveredV3ScopeEnablesOnlyPublicSend() {
        auto window = makeWindow();
        QVERIFY(window);
        auto* rpc = window->findChild<RpcClient*>();
        QVERIFY(rpc);
        QVERIFY(bindTestWallet(*window, "RecoveryTestWallet"));
        window->checkRescanStatus();
        Q_EMIT rpc->rpcResult("wallet.getinfo", QJsonObject{
            {"hd_enabled", true}, {"wallet_name", "RecoveryTestWallet"},
            {"unlocked", true}, {"scanning", false}});
        Q_EMIT rpc->rpcResult("wallet.getbalance", QJsonObject{
            {"walletname", "RecoveryTestWallet"}, {"confirmed", 12.0},
            {"unconfirmed", 0.0}, {"immature", 5.0},
            {"send_ready", true}, {"send_scope", "transparent_recovered_v3"}});
        QVERIFY(window->btnSend_->isEnabled());
        auto* scope = named<QLabel>(*window, "walletBalanceScope");
        QVERIFY(scope);
        QVERIFY(!scope->isHidden());
        QVERIFY(scope->text().contains("public coins only"));
        QVERIFY(!window->btnHardwareWalletSend_->isEnabled());
        QVERIFY(!window->btnConsolidate_->isEnabled());
        QVERIFY(!window->btnNewAddress_->isEnabled());
        QVERIFY(!window->btnDeriveAddress_->isEnabled());

        // The balance poll must not re-enable another send mode while the
        // recovered wallet has only the transparent payment capability.
        auto* mode = named<QComboBox>(*window, "sendMode");
        QVERIFY(mode);
        mode->setCurrentIndex(mode->findData("public_contract"));
        QVERIFY(!window->btnSend_->isEnabled());
        Q_EMIT rpc->rpcResult("wallet.getbalance", QJsonObject{
            {"walletname", "RecoveryTestWallet"}, {"confirmed", 12.0},
            {"unconfirmed", 0.0}, {"immature", 5.0},
            {"send_ready", true}, {"send_scope", "transparent_recovered_v3"}});
        QVERIFY(!window->btnSend_->isEnabled());

        mode->setCurrentIndex(mode->findData("public_transfer"));
        QVERIFY(window->btnSend_->isEnabled());
        Q_EMIT rpc->rpcError("wallet.getbalance", -32603,
            "Legacy transparent wallet is catching up to the selected chain");
        QVERIFY(!window->btnSend_->isEnabled());
    }

    // What the dialog asks of the node, and what it says for each answer.
    void oldWalletCopyAsksTheNodeOnce() {
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        QList<QJsonObject> asked;
        QList<QByteArray> answers{
            R"({"result":{"error":"Wrong password","error_code":"wallet_password_wrong"},"error":null})",
            R"({"result":null,"error":{"code":-32603,"message":"Wallet already exists: Savings 2. Restore under a new wallet name; existing wallets cannot be overwritten."}})",
            R"({"result":null,"error":{"code":-32603,"message":"disk full"}})",
            R"({"result":{"success":true,"wallet_name":"Savings 3","mnemonic_exportable":true},"error":null})"};
        connect(&server, &QTcpServer::newConnection, &server, [&] {
            while (auto* socket = server.nextPendingConnection()) {
                auto bytes = std::make_shared<QByteArray>();
                connect(socket, &QTcpSocket::readyRead, socket, [&, socket, bytes] {
                    bytes->append(socket->readAll());
                    const auto start = bytes->indexOf("\r\n\r\n");
                    const auto request = QJsonDocument::fromJson(bytes->mid(start + 4)).object();
                    if (start < 0 || request.isEmpty()) return;
                    asked << request;
                    const QByteArray body = answers.value(asked.size() - 1);
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\nContent-Length: "
                                  + QByteArray::number(body.size()) + "\r\n\r\n" + body);
                    socket->disconnectFromHost();
                });
                connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            }
        });
        RpcClient rpc(nullptr, dir_.path());
        rpc.setEndpoint(QUrl(QString("http://127.0.0.1:%1/").arg(server.serverPort())));
        OldWalletCopyDialog dialog(&rpc, "Savings", {"Savings"});
        dialog.show();
        auto* name = named<QLineEdit>(dialog, "oldWalletCopyName");
        auto* password = named<QLineEdit>(dialog, "oldWalletCopyPassword");
        auto* status = named<QLabel>(dialog, "oldWalletCopyStatus");
        auto* make = named<QPushButton>(dialog, "oldWalletCopyMake");
        QVERIFY(name && password && status && make);
        QCOMPARE(name->text(), QString("Savings 2"));
        QCOMPARE(password->echoMode(), QLineEdit::Password);

        // A name that is taken does not reach the node.
        name->setText("savings");
        make->click();
        QVERIFY(status->text().contains("already exists"));
        QVERIFY(make->isEnabled());
        QVERIFY(asked.isEmpty());

        name->setText("Savings 2");
        password->setText("first");
        make->click();
        QVERIFY(!make->isEnabled());
        dialog.reject();
        QVERIFY2(dialog.isVisible(), "the dialog waits for the node's answer");
        QTRY_VERIFY(make->isEnabled());
        QVERIFY(status->text().contains("password is wrong"));
        make->click();
        QTRY_VERIFY(make->isEnabled());
        QVERIFY(status->text().contains("already exists"));
        name->setText("Savings 3");
        password->setText("second");
        make->click();
        QTRY_VERIFY(make->isEnabled());
        QVERIFY(status->text().contains("disk full"));
        QVERIFY(dialog.isVisible());
        make->click();
        QTRY_COMPARE(dialog.result(), int(QDialog::Accepted));
        QVERIFY(!dialog.isVisible());
        QCOMPARE(dialog.password(), QString("second"));
        QCOMPARE(dialog.made().value("wallet_name").toString(), QString("Savings 3"));
        QCOMPARE(asked.size(), 4);
        QCOMPARE(asked.last().value("method").toString(), QString("wallet.restore"));
        QCOMPARE(asked.last().value("params").toObject(),
                 (QJsonObject{{"name", "Savings 3"}, {"from_open_wallet", true}, {"password", "second"}}));

        const auto words = OldWalletCopyDialog::readyText("Savings", dialog.made());
        QVERIFY(words.contains("Savings 3") && words.contains("use only the new wallet"));
        QVERIFY(words.contains("recovery words of the old wallet are good"));
        QVERIFY(!words.contains("DIN stay"));
        const auto rest = OldWalletCopyDialog::readyText("Savings", {{"wallet_name", "Savings 3"},
            {"mnemonic_exportable", false}, {"coins_not_copied", 1234.5}});
        QVERIFY(rest.contains("Backup Wallet Data"));
        QVERIFY(rest.contains("1,234.50000000 DIN stay in the old wallet"));
    }

    // Every line of it can be read, also the longest answer of the node.
    void oldWalletCopyShowsAllItsText() {
        DesktopStyle::install();
        RpcClient rpc(nullptr, dir_.path());
        OldWalletCopyDialog dialog(&rpc, "Savings", {"Savings"});
        const auto readable = [&] {
            QCoreApplication::sendPostedEvents();
            for (auto* label : dialog.findChildren<QLabel*>())
                if (label->height() < label->heightForWidth(label->width())) return false;
            for (auto* field : dialog.findChildren<QLineEdit*>())
                if (field->height() < field->sizeHint().height()) return false;
            return true;
        };
        dialog.show();
        QVERIFY(readable());
        const int before = dialog.height();
        named<QPushButton>(dialog, "oldWalletCopyMake")->click();
        Q_EMIT rpc.rpcError("wallet.copyopen", -1, QString("The node said why it could not be done. ").repeated(12));
        QVERIFY(readable());
        QVERIFY(dialog.height() > before);

        // The name is selected when it opens: readable by day as well.
        for (const char* theme : {"light", "graphite"}) {
            QSettings().setValue("desktop/theme", theme);
            DesktopStyle::refresh();
            OldWalletCopyDialog shown(&rpc, "Savings", {"Savings"});
            shown.show();
            const auto colours = named<QLineEdit>(shown, "oldWalletCopyName")->palette();
            QVERIFY2(qAbs(colours.color(QPalette::Highlight).lightness() -
                          colours.color(QPalette::HighlightedText).lightness()) > 100, theme);
        }
        QSettings().remove("desktop/theme");
        DesktopStyle::refresh();
    }

    // Only an older wallet offers it. Afterwards the app shows the new wallet,
    // unlocked with the password that was typed, and says what comes next.
    void oldWalletOffersANewOneWithAPrivateAddress() {
        auto window = makeWindow();
        QVERIFY(window);
        auto* rpc = window->findChild<RpcClient*>();
        QVERIFY(rpc);
        QVERIFY(bindTestWallet(*window, "OlderWallet"));
        auto* button = named<QPushButton>(*window, "walletCopyOld");
        QVERIFY(button);
        QVERIFY(button->isHidden());
        const auto balance = [&](const QString& scope, bool sendReady) {
            QJsonObject reply{{"walletname", "OlderWallet"}, {"confirmed", 12.0}, {"unconfirmed", 0.0},
                              {"immature", 0.0}, {"send_ready", sendReady}};
            if (!scope.isEmpty()) reply.insert("wallet_scope", scope);
            if (sendReady && !scope.isEmpty()) reply.insert("send_scope", "transparent_recovered_v3");
            Q_EMIT rpc->rpcResult("wallet.getbalance", reply);
        };
        balance({}, true);
        QVERIFY(button->isHidden());
        balance("legacy_transparent_only", false);  // a locked one
        QVERIFY(!button->isHidden());
        balance("legacy_transparent_only", true);
        QVERIFY(!button->isHidden());

        QString told;
        QTimer::singleShot(0, window.get(), [&] {
            auto* dialog = window->findChild<OldWalletCopyDialog*>();
            QVERIFY(dialog && dialog->isVisible());
            named<QLineEdit>(*dialog, "oldWalletCopyPassword")->setText("old-password");
            named<QPushButton>(*dialog, "oldWalletCopyMake")->click();
            QTimer::singleShot(0, window.get(), [&] {
                for (auto* widget : QApplication::topLevelWidgets()) {
                    auto* box = qobject_cast<QMessageBox*>(widget);
                    if (!box || !box->isVisible()) continue;
                    told = box->text();
                    box->accept();
                }
            });
            Q_EMIT rpc->rpcResult("wallet.copyopen", QJsonObject{{"success", true}, {"wallet_name", "OlderWallet 2"},
                {"fingerprint", "0a1b2c3d"}, {"mnemonic_exportable", true}, {"coins_not_copied", 0.0}});
        });
        button->click();
        QVERIFY(told.contains("OlderWallet 2"));
        QCOMPARE(window->currentWalletName_, QString("OlderWallet 2"));
        QVERIFY(hasSelectedWallet(*window, "OlderWallet 2"));
        QVERIFY2(button->isHidden(), "the new wallet needs no copy");
        QVERIFY(named<QLabel>(*window, "walletTotalBalance")->text() != "12.00000000 DIN");
        QVERIFY(!window->walletUnlocked_);
        Q_EMIT rpc->rpcResult("wallet.unlock", QJsonObject{{"success", true}});
        QVERIFY(window->walletUnlocked_);
        QVERIFY2(!QApplication::activeModalWidget(), "one message is enough");
    }

#if defined(DIN_ENABLE_ORCHARD_UI) && DIN_ENABLE_ORCHARD_UI
    void recoveredV3ScopeCanSetUpOrchardAccount() {
        auto window = makeWindow();
        QVERIFY(window);
        QVERIFY(bindTestWallet(*window, "RecoveryTestWallet"));
        auto* rpc = window->findChild<RpcClient*>();
        auto* orchard = window->orchardWidget_;
        QVERIFY(rpc && orchard);

        window->checkRescanStatus();
        Q_EMIT rpc->rpcResult("wallet.getinfo", QJsonObject{
            {"hd_enabled", true}, {"wallet_name", "RecoveryTestWallet"},
            {"unlocked", true}, {"scanning", false}});
        Q_EMIT rpc->rpcResult("wallet.getbalance", QJsonObject{
            {"walletname", "RecoveryTestWallet"}, {"confirmed", 12.0},
            {"unconfirmed", 0.0}, {"immature", 0.0},
            {"send_ready", true}, {"send_scope", "transparent_recovered_v3"}});

        QSignalSpy requests(orchard, &OrchardWidget::requestSent);
        orchard->setWalletScope("RecoveryTestWallet");
        orchard->setChain("regtest");
        auto reply = [&](const QString& method, const QJsonObject& value) {
            for (int i = requests.size() - 1; i >= 0; --i) {
                if (requests.at(i).at(0).toString() == method) {
                    return QMetaObject::invokeMethod(orchard, "onRpcResult", Qt::DirectConnection,
                        Q_ARG(QString, requests.at(i).at(2).toString()),
                        Q_ARG(QJsonValue, QJsonValue(value)));
                }
            }
            return false;
        };
        QVERIFY(reply("wallet.orchard.getwalletbinding", QJsonObject{
            {"wallet_name", "RecoveryTestWallet"}, {"wallet_binding", QString(64, 'a')}}));
        QVERIFY(reply("wallet.orchard.listaccounts", QJsonObject{
            {"captured_source_sequence", 3}, {"captured_source_digest", QString(64, 'c')},
            {"accounts", QJsonArray{}}}));
        QVERIFY(reply("orchard.getactivationstatus", QJsonObject{
            {"network", "regtest"}, {"activation_state", "active"},
            {"activation_height", 10}, {"branch_id", 42},
            {"tip_height", 20}, {"tip_hash", QString(64, 'd')},
            {"next_block_height", 21}, {"rule_active_at_tip", true},
            {"rule_active_for_next_block", true}, {"wallet_backend_compiled", true},
            {"storage_mode", "full"}, {"node_supported", true},
            {"node_notice", ""}, {"storage_upgrade_refused", false},
            {"storage_upgrade_reason", "none"}}));
        auto* setup = named<QPushButton>(*orchard, "orchardCreateAccount");
        QVERIFY(setup);
        QVERIFY2(setup->isEnabled(), "Unlocked v3 wallets must be able to set up Orchard account 0");
    }
#endif

    void maxSendsTheCoinsThatCanBeSent() {
        // The balance on the page also has private, maturing and locked coins, and the
        // fee depends on how many coins there are. So Max asks the node for its coins.
        auto window = makeWindow();
        QVERIFY(window);
        feedBalance(*window);
        openTab(*window, "Send");
        auto* rpc = window->findChild<RpcClient*>();
        auto* max = named<QPushButton>(*window, "sendMax");
        auto* amount = named<QLineEdit>(*window, "sendAmount");
        auto* status = named<QLabel>(*window, "sendStatus");
        QVERIFY(rpc && max && amount && status);
        const auto coin = [](qint64 una, const QString& kind = "5120", bool mature = true, bool locked = false) {
            // A wallet on the newer index reports its coins as not spendable, and pays with them.
            return QJsonObject{{"amount_una", una}, {"scriptPubKey", kind + QString(64, 'a')}, {"safe", true},
                {"is_mature", mature}, {"locked", locked}, {"spendable", false}};
        };
        const auto press = [&](const QJsonValue& reply) {
            max->setEnabled(true);
            QTest::mouseClick(max, Qt::LeftButton);
            Q_EMIT rpc->rpcResult("sendmax.coins", reply);
        };
        Q_EMIT rpc->rpcResult("wallet.estimatefee", QJsonObject{{"feerate", 1.2}, {"blocks", 6}});
        QJsonArray coins;
        for (int i = 0; i < 5; ++i) coins.append(coin(10000000000));
        press(coins);
        // Five coins and two outputs are 384 vB, and the node rounds 1.2 una/vB up to 2.
        QCOMPARE(amount->text(), QString("499.99999232"));
        // Neither maturing nor locked coins change that. A quantum-safe coin has a larger signature.
        coins.append(coin(10000000000, "5120", false));
        coins.append(coin(10000000000, "5120", true, true));
        press(coins);
        QCOMPARE(amount->text(), QString("499.99999232"));
        coins.append(coin(10000000000, "5320"));
        press(coins);
        QCOMPARE(amount->text(), QString("599.99996512"));
        // One payment takes at most 924 ordinary coins. The page says that some are left.
        const QString part = "One payment can take only part of your coins. Send the rest with another payment.";
        QVERIFY(status->text() != part);
        QJsonArray many;
        for (int i = 0; i < 930; ++i) many.append(coin(10000000000));
        press(many);
        QCOMPARE(amount->text(), QString("92399.99893542"));
        QCOMPARE(status->text(), part);
        press(coins);
        QCOMPARE(amount->text(), QString("599.99996512"));
        QVERIFY(status->text() != part);
        press(QJsonArray{coin(300)});
        QCOMPARE(amount->text(), QString("0.00000000"));
        press(QJsonArray{});
        QCOMPARE(amount->text(), QString("0.00000000"));
        // Without an answer the page says why and keeps what is there.
        amount->setText("7");
        press(QJsonObject{{"error", "The wallet is catching up"}});
        QCOMPARE(amount->text(), QString("7"));
        QCOMPARE(status->text(), QString("The wallet is catching up"));
        // An answer that arrives after a switch to another wallet is not used.
        max->setEnabled(true);
        QTest::mouseClick(max, Qt::LeftButton);
        QVERIFY(bindTestWallet(*window, "AnotherWallet"));
        amount->setText("7");
        Q_EMIT rpc->rpcResult("sendmax.coins", QJsonArray{coin(10000000000)});
        QCOMPARE(amount->text(), QString("7"));
    }

    void columnsAndNotYetSpendable() {
        auto window = makeWindow();
        QVERIFY(window);
        feedBalance(*window);
        auto* publicColumn = named<QWidget>(*window, "walletPublicColumn");
        auto* privateColumn = named<QWidget>(*window, "walletPrivateColumn");
        auto* pendingRow = named<QWidget>(*window, "walletNotYetSpendable");
        QVERIFY(publicColumn && privateColumn && pendingRow);
        // Public and private side by side, like the Overview's columns.
        const QPoint pub = publicColumn->mapTo(window.get(), QPoint(0, 0));
        const QPoint priv = privateColumn->mapTo(window.get(), QPoint(0, 0));
        QCOMPARE(pub.y(), priv.y());
        QVERIFY(priv.x() > pub.x() + publicColumn->width() - 1);
        // Maturing mining rewards and unconfirmed funds are not shielded money.
        auto* mining = named<QLabel>(*window, "lblImmature");
        auto* pending = named<QLabel>(*window, "lblUnconfirmed");
        QVERIFY(mining && pending);
        QVERIFY(!privateColumn->isAncestorOf(mining));
        QVERIFY(!privateColumn->isAncestorOf(pending));
        QVERIFY(pendingRow->isAncestorOf(mining) && pendingRow->isAncestorOf(pending));
        QCOMPARE(mining->text(), QString("100.00000000 DIN"));
        QCOMPARE(pending->text(), QString("+2.50000000 DIN"));
        // Amounts line up on the right edge of their column.
        QVERIFY(named<QLabel>(*window, "lblTransparentTaprootBalance")->alignment() & Qt::AlignRight);
        QVERIFY(named<QLabel>(*window, "lblShieldedBalance")->alignment() & Qt::AlignRight);
    }

    // Owner, 2026-11-23: after shielding 25 DIN the Wallet page said
    // "Private: 0.00000000" and the total dropped by 25. That line read the
    // retired pool; Orchard money was not on the page at all.
    void orchardMoneyIsShownAndCountedOnTheWalletPage() {
        auto window = makeWindow();
        QVERIFY(window);
        feedBalance(*window);  // 636,799.99999731 public
        auto* orchard = named<QLabel>(*window, "lblOrchardBalance");
        auto* total = named<QLabel>(*window, "walletTotalBalance");
        auto* retired = named<QLabel>(*window, "lblShieldedBalance");
        auto* retiredCaption = named<QLabel>(*window, "lblRetiredPoolCaption");
        QVERIFY(orchard && total && retired && retiredCaption);
        QVERIFY(named<QWidget>(*window, "walletPrivateColumn")->isAncestorOf(orchard));
        if (!window->findChild<OrchardWidget*>()) QSKIP("built without the Orchard page");
        // Not reported yet: said so, and not counted.
        QCOMPARE(orchard->text(), QString::fromUtf8("Reading…"));
        QCOMPARE(total->text(), QString("636,799.99999731 DIN"));
        // The retired pool is not listed for a wallet that holds nothing in it.
        QVERIFY(retired->isHidden() && retiredCaption->isHidden());

        QVERIFY(QMetaObject::invokeMethod(window.get(), "onOrchardBalanceChanged", Qt::DirectConnection,
            Q_ARG(bool, true), Q_ARG(quint64, quint64(2500000000)), Q_ARG(bool, true), Q_ARG(quint64, quint64(165213))));
        QCOMPARE(orchard->text(), QString("25.00000000 DIN"));
        QCOMPARE(total->text(), QString("636,824.99999731 DIN"));
        QVERIFY(orchard->alignment() & Qt::AlignRight);

        // The node is busy: the figure stays, with its block, and stays counted.
        QVERIFY(QMetaObject::invokeMethod(window.get(), "onOrchardBalanceChanged", Qt::DirectConnection,
            Q_ARG(bool, true), Q_ARG(quint64, quint64(2500000000)), Q_ARG(bool, false), Q_ARG(quint64, quint64(165213))));
        QCOMPARE(orchard->text(), QString("25.00000000 DIN (block 165213)"));
        QCOMPARE(total->text(), QString("636,824.99999731 DIN"));

        // Another wallet / nothing known: never the previous figure.
        QVERIFY(QMetaObject::invokeMethod(window.get(), "onOrchardBalanceChanged", Qt::DirectConnection,
            Q_ARG(bool, false), Q_ARG(quint64, quint64(0)), Q_ARG(bool, false), Q_ARG(quint64, quint64(0))));
        QCOMPARE(orchard->text(), QString::fromUtf8("Reading…"));
        QCOMPARE(total->text(), QString("636,799.99999731 DIN"));
    }

    // Owner, 2026-11-26, v8.2.6: after switching from a wallet holding 25 DIN
    // in Orchard to a legacy wallet whose balance was still catching up, the
    // Wallet page said "Balance unavailable" everywhere except the Orchard
    // line, which still showed the FIRST wallet's 25 DIN. The branch that
    // clears every amount on a switch did not know about the Orchard line.
    void theOrchardLineNeverShowsThePreviousWalletsMoney() {
        auto window = makeWindow();
        QVERIFY(window);
        feedBalance(*window);
        auto* rpc = window->findChild<RpcClient*>();
        auto* orchard = named<QLabel>(*window, "lblOrchardBalance");
        auto* total = named<QLabel>(*window, "walletTotalBalance");
        QVERIFY(rpc && orchard && total);
        if (!window->findChild<OrchardWidget*>()) QSKIP("built without the Orchard page");
        QVERIFY(QMetaObject::invokeMethod(window.get(), "onOrchardBalanceChanged", Qt::DirectConnection,
            Q_ARG(bool, true), Q_ARG(quint64, quint64(2500000000)), Q_ARG(bool, true), Q_ARG(quint64, quint64(165213))));
        QCOMPARE(orchard->text(), QString("25.00000000 DIN"));

        // Another wallet is selected: nothing of the first one stays on screen.
        QVERIFY(bindTestWallet(*window, "Other"));
        QCOMPARE(total->text(), QString("Loading..."));
        QVERIFY2(!orchard->text().contains("25"), qPrintable(orchard->text()));
        QCOMPARE(orchard->text(), QString("Loading..."));

        // Its balance is refused (a legacy wallet still catching up).
        Q_EMIT rpc->rpcError("wallet.getbalance", -32603,
            "Legacy transparent wallet is catching up to the selected chain");
        QCoreApplication::processEvents();
        QCOMPARE(total->text(), QString("Balance unavailable"));
        QVERIFY2(!orchard->text().contains("25"), qPrintable(orchard->text()));
        QCOMPARE(orchard->text(), QString("Balance unavailable"));
        // The Orchard page reporting "nothing known" for the new wallet does
        // not bring the old figure back either.
        QVERIFY(QMetaObject::invokeMethod(window.get(), "onOrchardBalanceChanged", Qt::DirectConnection,
            Q_ARG(bool, false), Q_ARG(quint64, quint64(0)), Q_ARG(bool, false), Q_ARG(quint64, quint64(0))));
        QCOMPARE(orchard->text(), QString("Balance unavailable"));
    }

    // The set-aside notice says only what the node reported, whole and
    // sensible, and names files, never paths. One record reads as one.
    void setAsideNoticeSaysOnlyWhatTheNodeReported() {
        using WalletSetAside::parse;
        const QJsonObject aside{{"count", 3}, {"payments", 1}, {"file", "wallet_w.db.recovery-set-aside-0123456789abcdef.jsonl"},
                                {"backup", "wallet_w.db.backup-before-set-aside-0123456789abcdef.sqlite"},
                                {"tip_height", 198000}};
        const auto with = [&](const char* key, const QJsonValue& v) {
            auto o = aside; o[key] = v; return QJsonObject{{"recovery_set_aside", o}};
        };
        const auto without = [&](const char* key) {
            auto o = aside; o.remove(key); return QJsonObject{{"recovery_set_aside", o}};
        };
        const auto notice = parse(QJsonObject{{"recovery_set_aside", aside}});
        QVERIFY(notice.has_value());
        QCOMPARE(notice->count, quint64(3));
        QCOMPARE(notice->payments, quint64(1));
        QVERIFY(!parse(QJsonObject{}));
        QVERIFY(!parse(QJsonObject{{"recovery_set_aside", "yes"}}));
        for (const char* key : {"count", "payments", "file", "backup", "tip_height"}) QVERIFY2(!parse(without(key)), key);
        QVERIFY(!parse(with("count", 0)));
        QVERIFY(!parse(with("count", 2.5)));
        QVERIFY(!parse(with("count", "3")));
        QVERIFY(!parse(with("payments", 4)));  // more payments than records
        QVERIFY(!parse(with("file", "../wallet_w.db.recovery-set-aside-0123456789abcdef.jsonl")));
        QVERIFY(!parse(with("backup", "C:\\wallets\\copy.sqlite")));
        QVERIFY(!parse(with("file", "")));

        auto one = *notice;
        one.count = 1;
        QVERIFY2(WalletSetAside::text(one, false).startsWith("Setting up this wallet removed 1 record that this chain "
                                                             "does not contain. It is listed in "),
                 qPrintable(WalletSetAside::text(one, false)));
        QVERIFY(!WalletSetAside::text(one, false).contains("never confirmed"));
        // One record that was a payment is spoken of as one, not as "some of them".
        QVERIFY2(WalletSetAside::text(one, true).endsWith(
                     "\n\nIt was a payment that never confirmed. Before paying the same person again, check with "
                     "them: an old payment can still confirm later."),
                 qPrintable(WalletSetAside::text(one, true)));
        QVERIFY2(WalletSetAside::text(*notice, true).endsWith(
                     "\n\nSome of them were payments that never confirmed. Before paying the same person again, "
                     "check with them: an old payment can still confirm later."),
                 qPrintable(WalletSetAside::text(*notice, true)));

        // Payments or sends in the list; receipts and coins alone are not.
        QVERIFY(!WalletSetAside::listHasPayments("{\"format\":1}\n{\"kind\":\"coin\"}\n{\"kind\":\"history\",\"category\":\"receive\"}\n"));
        QVERIFY(WalletSetAside::listHasPayments("{\"kind\":\"history\",\"category\":\"send\"}"));
        QVERIFY(WalletSetAside::listHasPayments("{\"kind\":\"history\",\"category\":\"shield\"}\n"));
        QVERIFY(WalletSetAside::listHasPayments("not json\n{\"kind\":\"payment\",\"txid\":\"ab\"}\n"));
    }

    // Owner, 2026-11-26, v8.2.6: a legacy wallet that had been closed for a
    // while showed only "Balance unavailable" for about an hour while the
    // node read the blocks it had missed. The node reports how far it is;
    // the page says it, and says nothing it was not told.
    void aWalletThatIsCatchingUpSaysHowFarItIs() {
        using WalletCatchUp::parse;
        const QJsonObject live{{"balance_available", false}, {"blocks_remaining", 10127}, {"error_code", "wallet_balance_not_current"},
            {"is_synced", false}, {"is_syncing", true}, {"last_scanned_height", 158138}, {"target_height", 168265},
            {"wallet_loaded", true}};
        const auto progress = parse(live);
        QVERIFY(progress.has_value());
        QCOMPARE(progress->scanned, quint64(158138));
        QCOMPARE(progress->target, quint64(168265));
        const QString text = WalletCatchUp::banner(*progress);
        QVERIFY2(text.contains("block 158,138 of 168,265"), qPrintable(text));
        QVERIFY2(text.contains("10,127 to go"), qPrintable(text));
        const QString balanceStatus = WalletCatchUp::balanceStatus(*progress);
        QCOMPARE(balanceStatus,
                 QString("Wallet scan: 158,138 / 168,265 (93.98%) · 10,127 blocks remaining · Balance appears when complete"));
        // Not said, or not sensible: no progress is shown.
        const auto without = [&](const char* key) { auto o = live; o.remove(key); return QJsonValue(o); };
        const auto with = [&](const char* key, const QJsonValue& v) { auto o = live; o[key] = v; return QJsonValue(o); };
        QVERIFY(!parse(with("is_syncing", false)));
        QVERIFY(!parse(without("is_syncing")));
        QVERIFY(!parse(with("is_syncing", "true")));
        QVERIFY(!parse(without("last_scanned_height")));
        QVERIFY(!parse(with("last_scanned_height", "158138")));
        QVERIFY(!parse(with("last_scanned_height", 158138.5)));
        QVERIFY(!parse(with("last_scanned_height", -1)));
        QVERIFY(!parse(with("last_scanned_height", 168266)));   // beyond the target
        QVERIFY(!parse(with("target_height", 0)));
        QVERIFY(!parse(with("wallet_loaded", false)));
        QVERIFY(!parse(QJsonValue(QString("syncing"))));

        // On the page: the banner carries it while the balance is refused,
        // the amounts still say "Balance unavailable", and it goes away with
        // the first accepted balance and on a wallet switch.
        auto window = makeWindow();
        QVERIFY(window);
        feedBalance(*window);
        auto* rpc = window->findChild<RpcClient*>();
        auto* total = named<QLabel>(*window, "walletTotalBalance");
        auto* scope = named<QLabel>(*window, "walletBalanceScope");
        auto* banner = named<QLabel>(*window, "walletGlobalError");
        QVERIFY(rpc && total && scope && banner);
        QVERIFY(bindTestWallet(*window, "Other"));
        Q_EMIT rpc->rpcError("wallet.getbalance", -32603, "Legacy transparent wallet is catching up to the selected chain");
        QCoreApplication::processEvents();
        QCOMPARE(total->text(), QString("Balance unavailable"));
        QVERIFY(!banner->text().contains("catching up"));
        Q_EMIT rpc->rpcResult("wallet.getsyncstate", live);
        QCoreApplication::processEvents();
        QVERIFY2(banner->text().contains("block 158,138 of 168,265"), qPrintable(banner->text()));
        QVERIFY(!banner->isHidden());
        QCOMPARE(total->text(), QString("Balance unavailable"));
        QCOMPARE(scope->text(), balanceStatus);
        QVERIFY(!scope->isHidden());
        // The node stops saying it: the page stops saying it.
        Q_EMIT rpc->rpcResult("wallet.getsyncstate", with("is_syncing", false));
        QCoreApplication::processEvents();
        QVERIFY2(!banner->text().contains("catching up"), qPrintable(banner->text()));
        QVERIFY(scope->isHidden());
        Q_EMIT rpc->rpcResult("wallet.getsyncstate", live);
        QCoreApplication::processEvents();
        QVERIFY(banner->text().contains("catching up"));
        // Another wallet: the first one's progress is never shown for it.
        QVERIFY(bindTestWallet(*window, "Third"));
        QVERIFY2(!banner->text().contains("158,138"), qPrintable(banner->text()));
    }

    // Owner, 2026-11-23: the shield row "showed once" and was gone. The page
    // asked for the newest 200 rows only, a miner adds a row a minute, and
    // there was no filter for shields and no way to older rows.
    void historyOffersShieldFiltersAndOlderRows() {
        auto window = makeWindow();
        QVERIFY(window);
        auto* rpc = window->findChild<RpcClient*>();
        auto* filter = named<QComboBox>(*window, "transactionTypeFilter");
        auto* older = named<QPushButton>(*window, "transactionsShowOlder");
        auto* footer = named<QLabel>(*window, "transactionListFooter");
        QVERIFY(rpc && filter && older && footer);
        QVERIFY(filter->findData("shield") >= 0);
        QVERIFY(filter->findData("unshield") >= 0);

        const auto rows = [](int n) {
            QJsonArray a;
            for (int i = 0; i < n; ++i)
                a.append(QJsonObject{{"txid", QString("%1").arg(i, 64, 16, QChar('0'))}, {"type", "generate"}, {"amount", 100.0},
                                     {"confirmations", i + 1}, {"time", 1795473738 - i * 60}, {"address", "din1ptest"}});
            return a;
        };
        // A full page: older rows may exist.
        Q_EMIT rpc->rpcResult("wallet.listtransactions", rows(200));
        QCoreApplication::processEvents();
        QVERIFY(!older->isHidden());
        QVERIFY2(footer->text().contains("newest 200"), qPrintable(footer->text()));

        older->click();
        QCOMPARE(footer->property("askedCount").toInt(), 600);
        // Fewer rows than asked for: that is everything.
        Q_EMIT rpc->rpcResult("wallet.listtransactions", rows(281));
        QCoreApplication::processEvents();
        QVERIFY(older->isHidden());
        QVERIFY2(footer->text().contains("all 281"), qPrintable(footer->text()));

        // The shield filter asks the node for shields, from the newest again.
        filter->setCurrentIndex(filter->findData("shield"));
        QCOMPARE(footer->property("askedType").toString(), QString("shield"));
        QCOMPARE(footer->property("askedCount").toInt(), 200);
        Q_EMIT rpc->rpcResult("wallet.listtransactions", QJsonArray{QJsonObject{
            {"txid", QString(64, 'a')}, {"type", "shield"}, {"amount", -25.0001}, {"confirmations", 280},
            {"time", 1795473738}, {"address", "dinorch1test"}}});
        QCoreApplication::processEvents();
        auto* table = named<QTableWidget>(*window, "tblTransactions");
        QVERIFY(table);
        QCOMPARE(table->rowCount(), 1);
        QVERIFY2(table->item(0, 2)->text().contains("Shield"), qPrintable(table->item(0, 2)->text()));
        QVERIFY2(footer->text().contains("all 1 shield"), qPrintable(footer->text()));
    }

    void quantumSafeShareIsANudgeNotAnAlarm() {
        auto window = makeWindow();
        QVERIFY(window);
        feedBalance(*window);  // 7% quantum-safe
        auto* bar = window->findChild<QProgressBar*>("walletPqBar");
        QVERIFY(bar);
        QCOMPARE(bar->value(), 7);
        QVERIFY2(!bar->styleSheet().contains("#c0392b"), "the low share is still painted alarm red");
        QVERIFY2(bar->styleSheet().contains("#f0b429"), qPrintable(bar->styleSheet()));
    }

    void seedExplainerIsOneLineUntilAsked() {
        auto window = makeWindow();
        QVERIFY(window);
        auto* details = named<QLabel>(*window, "walletSeedDetails");
        auto* about = named<QPushButton>(*window, "walletSeedAbout");
        QVERIFY(details && about);
        QVERIFY(!details->isVisible());
        QTest::mouseClick(about, Qt::LeftButton);
        QVERIFY(details->isVisible());
        bool backup = false;
        for (auto* b : window->findChildren<QPushButton*>())
            if (b->text().contains("Seed Backup") && b->isVisible()) backup = true;
        QVERIFY2(backup, "Seed Backup / Mobile Restore must stay one click away");
    }

    void publicMempoolEffectIsAdvisoryAndWalletScoped() {
        auto window = makeWindow();
        QVERIFY(window);
        auto* rpc = window->findChild<RpcClient*>();
        auto* pending = named<QLabel>(*window, "lblUnconfirmed");
        auto* total = named<QLabel>(*window, "walletTotalBalance");
        QVERIFY(pending && total && rpc);
        QVERIFY(bindTestWallet(*window, "Sierra"));
        auto reply = [&](const QString& owner, QJsonValue count, QJsonValue delta) {
            Q_EMIT rpc->rpcResult("wallet.getbalance", QJsonObject{
                {"walletname", owner}, {"confirmed", 42}, {"unconfirmed", 1.25}, {"immature", 0},
                {"pending_public_delta_una", delta}, {"pending_public_count", count}});
            QCoreApplication::processEvents();
            QCOMPARE(total->text(), QString("42.00000000 DIN"));
        };
        reply("Sierra", 1, 125000000);
        QCOMPARE(pending->text(), QString("+1.25000000 DIN"));
        reply("Tango", 1, 100000000);
        QCOMPARE(pending->text(), QString("+1.25000000 DIN"));
        reply("Sierra", 1, -125000154);
        QCOMPARE(pending->text(), QString("-1.25000154 DIN"));
        reply("Sierra", 2, 0);
        QCOMPARE(pending->text(), QString("Net zero"));
        reply("Sierra", 0, 0);
        QCOMPARE(pending->text(), QString("None"));
        reply("Sierra", QJsonValue::Null, QJsonValue::Null);
        QCOMPARE(pending->text(), QString("Not reported"));
        QCOMPARE(named<QLabel>(*window, "lblImmature")->text(), QString("None"));
    }

    void nodeAndOverviewUseSeparateReadableIcons() {
        auto window = makeWindow(1198, 850);
        QVERIFY(window);
        auto* node = named<QPushButton>(*window, "desktopNav_node");
        auto* pool = named<QPushButton>(*window, "desktopNav_Pool");
        QVERIFY(node && pool && !node->icon().isNull() && !pool->icon().isNull());
        QVERIFY(node->icon().pixmap(20).toImage() != pool->icon().pixmap(20).toImage());
        openTab(*window, "Overview");
        auto* card = named<QGroupBox>(*window, "overviewMempoolCard");
        auto* icon = named<QLabel>(*window, "overviewMempoolIcon");
        auto* heading = named<QLabel>(*window, "overviewMempoolHeading");
        QVERIFY(card && icon && heading);
        QCoreApplication::processEvents();
        QVERIFY(icon->isVisible() && heading->isVisible());
        QVERIFY(icon->width() <= 14);
        QVERIFY(icon->geometry().right() + 5 < heading->geometry().left());
        QVERIFY(heading->width() >= heading->sizeHint().width());
        {
            auto* rpc = window->findChild<RpcClient*>();
            const auto now = QDateTime::currentSecsSinceEpoch();
            Q_EMIT rpc->rpcResult("mempool.getinfo", QJsonObject{
                {"size",2},{"bytes",420},{"avg_fee_rate",1.0},{"oldest_tx_age_seconds",76}});
            Q_EMIT rpc->rpcResult("mempool.getrawmempool", QJsonObject{
                {"2b90d7…f41a",QJsonObject{{"time",now-14},{"size",180},{"fee",0.0000018}}},
                {"8fe1cc…5ae7",QJsonObject{{"time",now-76},{"size",240},{"fee",0.0000024}}}});
            QCoreApplication::processEvents();
            auto* table = named<QTableWidget>(*window, "overviewMempoolTable");
            QVERIFY(table && table->rowCount() == 2);
            QVERIFY(table->horizontalHeaderItem(1)->text().contains("DIN"));
            for (int i = 0; i < table->rowCount(); ++i)
                QVERIFY(table->columnWidth(1) >= table->fontMetrics().horizontalAdvance(table->item(i,1)->text()) + 8);
            if (qEnvironmentVariableIsSet("DINERO_QT_PREVIEW_DIR"))
                QVERIFY(card->grab().save(qEnvironmentVariable("DINERO_QT_PREVIEW_DIR") + "/Mempool.png"));
        }
        auto font = heading->font();
        font.setBold(true);
        heading->setFont(font);
        window->setLayoutDirection(Qt::RightToLeft);
        QCoreApplication::processEvents();
        QVERIFY(heading->geometry().right() + 5 < icon->geometry().left());
    }

    void myNodeShowsLivePathsAndPreservesControls() {
        using namespace dinero::qt::dashboard;
        auto window = makeWindow(1198, 850);
        QVERIFY(window);
        auto* button = named<QPushButton>(*window, "desktopNav_node");
        QVERIFY(button);
        button->click();
        QCoreApplication::processEvents();
        auto* panel = named<MyNodeDashboard>(*window, "desktopNode");
        QVERIFY(panel && panel->isVisible());
        auto* poller = panel->findChild<NodePoller*>();
        QVERIFY(poller && poller->isRunning());
        poller->stop();
        auto feed = [&](const QString& method, const QJsonValue& value) {
            QVERIFY(QMetaObject::invokeMethod(poller, "onRpcResponse", Qt::DirectConnection,
                Q_ARG(QString, method), Q_ARG(QJsonValue, value), Q_ARG(QString, QString())));
        };
        auto data = QJsonDocument::fromJson(R"({
          "networkactive":true,"version":80211,"subversion":"Dinero 8.2.11",
          "node_id_hex":"fd4fc04df38bacbf72d4ecae451d1589570bcaba",
          "connections":12,"connections_in":4,"connections_out":8,"listen_port":20999,
          "direct_reachable":true,"direct_inbound_observed":true,
          "quic_transport":{"listening":true,"sessions":3,"relay_data_ready":true},
          "self_reachability":[{"transport":"tcp","state":"verified"},{"transport":"quic","state":"verified"}],
          "relay":{"active":false,"registered":[]},"onion_service":{"active":false},
          "nat":{"mapping":"endpoint_independent","servers":2},"port_mapping":{"active":true,"protocol":"UPnP"},
          "hole_punch":{"attempts":5,"succeeded":3,"skipped":1,"last_skip_reason":"endpoint_dependent","failed":{"timeout":1,"refused":0,"mismatch":0},
            "by_family":{"ipv4":{"attempts":3,"succeeded":2},"ipv6":{"attempts":2,"succeeded":1}}}
        })").object();
        data.insert("broadcasts", QJsonObject{{"direct_messages",24},{"relay_messages",112},
            {"signed_relay_messages",38},{"last_sent_at",QDateTime::currentSecsSinceEpoch() - 125}});
        feed("getnetworkinfo", data);
        Q_EMIT window->findChild<RpcClient*>()->rpcResult("network.getrelayservice",
            QJsonObject{{"mode","automatic"},{"enabled",true},{"quota_month_bytes",0},{"quota_month_limit",21474836480LL}});
        feed("getblockchaininfo", QJsonObject{{"blocks",207603},{"difficulty",423.95}});
        feed("getmempoolinfo", QJsonObject{{"size",2},{"bytes",420},{"median_fee_rate",1.0}});
        feed("mining.status", QJsonObject{{"mining",false}});
        feed("getpeerinfo", QJsonArray{QJsonObject{{"observed_sync_height",207603}}});
        feed("dynamic_p2p.observe", QJsonDocument::fromJson(R"({"enabled":true,"mode":"observe",
            "governor":{"hot_peers":[1,2,3,4,5,6,7,8],"warm_candidates":[1,2,3,4]}})").object());
        auto* toggle = named<QToolButton>(*panel, "advancedToggle");
        auto* tabs = named<QTabWidget>(*panel, "nodeDiagnostics");
        auto* area = named<QScrollArea>(*panel, "nodeScroll");
        QVERIFY(area && toggle && tabs);
        toggle->setChecked(true);
        QCOMPARE(tabs->count(), 7);
        QCOMPARE(tabs->tabText(6), QString("Validation"));
        QCOMPARE(named<QLabel>(*panel, "nodePeerCount")->text(), QString("12"));
        QCOMPARE(named<QLabel>(*panel, "punchValue")->text(), QString("3 of 5"));
        QCOMPARE(named<QLabel>(*panel, "lastBroadcast")->text(), QString("Last sent 2 min ago"));
        QCOMPARE(named<QLabel>(*panel, "signedBroadcasts")->text(), QString("38"));
        QCOMPARE(named<QLabel>(*panel, "ownRelayHintsSent")->text(), QString("150"));
        QVERIFY(named<QLabel>(*panel, "peerEstimate")->text().contains("Matches"));
        QVERIFY(named<QLabel>(*panel, "quicPath")->text().contains("3 sessions"));
        QCOMPARE(named<QLabel>(*panel, "stunReplies")->text(), QString("2 servers replied"));
        QCOMPARE(named<QLabel>(*panel, "relayData")->text(), QString("Supported"));
        QVERIFY(named<QLabel>(*panel, "punchDetails")->text().contains("IPv6"));
        const auto folder = qEnvironmentVariable("DINERO_QT_PREVIEW_DIR");
        auto layout = [&] {
            QCoreApplication::processEvents();
            QCoreApplication::processEvents();
            QVERIFY2(area->widget()->width() <= area->viewport()->width(),
                qPrintable(QString("content %1, available %2").arg(area->widget()->width()).arg(area->viewport()->width())));
            QVERIFY(toggle->mapTo(area->viewport(), QPoint()).y() + toggle->height() <= area->viewport()->height());
        };
        layout();
        if (!folder.isEmpty()) QVERIFY(panel->grab().save(folder + "/My-node.png"));
        for (int i = 0; i < tabs->count(); ++i) {
            tabs->setCurrentIndex(i);
            layout();
            QVERIFY(tabs->currentWidget()->isVisible());
        }
        tabs->setCurrentIndex(1);
        layout();
        QVERIFY(named<QComboBox>(*panel, "torReachabilityControl")->isVisible());
        QVERIFY(named<QComboBox>(*panel, "relayServiceControl")->isVisible());
        if (!folder.isEmpty()) QVERIFY(tabs->grab().save(folder + "/Network.png"));
        auto* relay = named<QComboBox>(*panel, "relayServiceControl");
        relay->setCurrentIndex(relay->findData("custom"));
        layout();
        QVERIFY(tabs->currentWidget()->height() >= tabs->currentWidget()->minimumSizeHint().height());
        toggle->click();
        QVERIFY(!tabs->isVisible());
        panel->resize(520, 620);
        layout();
        if (!folder.isEmpty()) QVERIFY(panel->grab().save(folder + "/My-node-compact.png"));
        data.insert("connections", 4);
        data.insert("connections_in", 0);
        data.insert("connections_out", 4);
        data.insert("direct_reachable", false);
        data.insert("direct_inbound_observed", false);
        data.insert("self_reachability", QJsonArray{});
        data.insert("listen", true);
        data.insert("relay", QJsonObject{{"registered",QJsonArray{"relay1","relay2"}}});
        data.insert("dynamic_p2p", QJsonObject{{"peers",QJsonObject{{"relay_peer_connections",4}}}});
        data.insert("port_mapping", QJsonObject{{"requested",true},{"active",false}});
        data.insert("broadcasts", QJsonObject{{"direct_messages",0},{"relay_messages",112},
            {"signed_relay_messages",38},{"last_sent_at",QDateTime::currentSecsSinceEpoch()-125}});
        feed("getnetworkinfo", data);
        layout();
        QCOMPARE(named<QLabel>(*panel, "relayFallback")->text(), QString("2 registered"));
        if (!folder.isEmpty()) QVERIFY(panel->grab().save(folder + "/My-node-relayed.png"));
        feed("getnetworkinfo", QJsonObject{{"networkactive",true},{"connections",0}});
        QCOMPARE(named<QLabel>(*panel, "punchCaption")->text(), QString("Not reported"));
        QCOMPARE(named<QLabel>(*panel, "stunReplies")->text(), QString("—"));
        QCOMPARE(named<QLabel>(*panel, "relayData")->text(), QString("—"));
        QCOMPARE(named<QLabel>(*panel, "lastBroadcast")->text(), QString("Not reported"));
        QCOMPARE(named<QLabel>(*panel, "directBroadcasts")->text(), QString("—"));
        QCOMPARE(named<QLabel>(*panel, "ownRelayHintsSent")->text(), QString("—"));
        QCOMPARE(named<QLabel>(*panel, "nodeStatus")->text(), QString("No peers"));
        toggle->click();
        layout();
        panel->close();
    }

    void walletActionsFitAtEachWidth() {
        auto window = makeWindow(1198, 850);
        QVERIFY(window);
        QVERIFY(bindTestWallet(*window, "Sierra"));
        auto *rpc = window->findChild<RpcClient*>();
        Q_EMIT rpc->rpcResult("wallet.listwallets", QJsonArray{
            QJsonObject{{"name","Sierra"},{"fingerprint","01a488ab"}}, QJsonObject{{"name","Tango"}}});
        Q_EMIT rpc->rpcResult("wallet.getbalance", QJsonObject{
            {"walletname","Sierra"}, {"confirmed", 14825.75}, {"unconfirmed", 0.0},
            {"immature", 2800.0}, {"pq_balance_din", 4200.5}, {"send_ready", false},
            {"pending_public_delta_una", 125000000}, {"pending_public_count", 1},
            {"send_unavailable_reason", "Unlock this wallet to send payments."}});
        auto *setup = named<QGroupBox>(*window, "walletSetup");
        auto *area = qobject_cast<QScrollArea*>(window->findChild<QTabWidget*>()->currentWidget());
        QVERIFY(area && setup);
        auto checkFit = [&] {
            QCoreApplication::processEvents();
            QCoreApplication::processEvents();
            QList<QRect> occupied;
            for (auto *button : setup->findChildren<QPushButton*>()) {
                if (!button->isVisible()) continue;
                const QRect bounds(button->mapTo(setup, QPoint()), button->size());
                const QString report = QString("%1 needs %2, got %3 in %4x%5 at %6,%7")
                    .arg(button->text()).arg(button->sizeHint().width()).arg(button->width())
                    .arg(setup->width()).arg(setup->height()).arg(bounds.x()).arg(bounds.y());
                QVERIFY2(button->width() >= button->sizeHint().width(), qPrintable(report));
                QVERIFY2(button->height() >= button->sizeHint().height(), qPrintable(report));
                QVERIFY2(setup->rect().contains(bounds), qPrintable(report));
                const int x = button->mapTo(area->viewport(), QPoint()).x();
                QVERIFY2(x >= 0 && x + button->width() <= area->viewport()->width(), qPrintable(report));
                for (const auto& other : occupied)
                    QVERIFY2(!other.intersects(bounds), qPrintable(report));
                occupied.append(bounds);
            }
            QVERIFY(occupied.size() >= 4);
        };
        window->cmbWalletSelector_->setCurrentText("Sierra");
        window->walletUnlocked_ = false;
        window->updateWalletLockDisplay();
        window->updateWalletSwitcherState();
        window->btnEncryptWallet_->hide();
        QVERIFY(window->btnLoadWallet_->isHidden());
        QVERIFY(window->btnWalletLock_->isVisible());
        checkFit();
        if (qEnvironmentVariableIsSet("DINERO_QT_PREVIEW_DIR")) {
            const auto folder = qEnvironmentVariable("DINERO_QT_PREVIEW_DIR");
#if defined(DIN_ENABLE_ORCHARD_UI) && DIN_ENABLE_ORCHARD_UI
            if (window->findChild<OrchardWidget*>()) {
                QVERIFY(QMetaObject::invokeMethod(window.get(), "onOrchardBalanceChanged", Qt::DirectConnection,
                    Q_ARG(bool, true), Q_ARG(quint64, quint64(2500000000)), Q_ARG(bool, true), Q_ARG(quint64, quint64(207603))));
            }
#endif
            checkFit();
            auto* seed = named<QGroupBox>(*window, "walletSeedCompatibility");
            QVERIFY(seed);
            const int bottom = seed->mapTo(window.get(), QPoint(0,seed->height()+6)).y();
            QVERIFY(window->grab(QRect(0, 0, window->width(), bottom)).save(folder + "/Wallet.png"));
        }
        window->walletUnlocked_ = true;
        window->unlockSecondsRemaining_ = 367;
        window->updateWalletLockDisplay();
        window->updateWalletSwitcherState();
        QVERIFY(window->walletLockState_->text().contains("06:07"));
        window->btnEncryptWallet_->show();
        window->btnRescanWallet_->setText("Wallet erneut durchsuchen");
        for (int width : {1440, 1198, 900, 720, 1024}) {
            window->resize(width, 850);
            checkFit();
        }
        window->setLayoutDirection(Qt::RightToLeft);
        window->resize(780, 860);
        checkFit();
        window->cmbWalletSelector_->setCurrentText("Tango");
        window->updateWalletSwitcherState();
        QVERIFY(window->btnRenameWallet_->isEnabled());
        QCOMPARE(window->btnLoadWallet_->text(), QStringLiteral("Switch Wallet"));
        checkFit();
    }

    void noEmptyStripsOrStretchedBoxes() {
        auto window = makeWindow(1440, 2000);  // much taller than the content
        QVERIFY(window);
        feedBalance(*window);
        auto* assets = named<QLabel>(*window, "lblAssets");
        QVERIFY(assets);
        QVERIFY2(!assets->isVisible(), "an empty assets line still draws a dark strip");
        for (auto* box : window->findChildren<QGroupBox*>()) {
            if (!box->isVisible()) continue;
            const QString title = box->title();
            if (!title.contains("Balance") && !title.contains("Receive Address") && !title.contains("HD Wallet"))
                continue;
            QVERIFY2(box->height() <= box->sizeHint().height() + 4,
                     qPrintable(QString("%1 is %2 px tall, needs %3").arg(title).arg(box->height())
                                    .arg(box->sizeHint().height())));
        }
    }

    // Issue #939: a locked, not-yet-enrolled wallet on a full-archive v3 node
    // is reported with its own text. The window must show it as locked, ask
    // for an unlock, and never keep a stale "Unlocked" state.
    void unlockRequiredRefusalShowsLockedWallet() {
        auto window = makeWindow();
        QVERIFY(window);
        auto* rpc = window->findChild<RpcClient*>();
        QVERIFY(rpc);
        QVERIFY(bindTestWallet(*window, "Sierra"));
        window->walletUnlocked_ = true;
        window->updateWalletLockDisplay();
        window->lblErrorMessage_->setVisible(false);
        Q_EMIT rpc->rpcError("wallet.getinfo", -32603,
            "Wallet is locked: unlock it once so this node can finish setting it up. "
            "Addresses and balance appear when setup completes.");
        QCoreApplication::processEvents();
        QVERIFY(!window->walletUnlocked_);
        QVERIFY(window->walletRecoveryUnlockNeeded_);
        QCOMPARE(window->btnWalletLock_->text(), QString("Unlock Wallet"));
        QCOMPARE(window->walletLockState_->text(), QString("Locked"));
        // The user sees the unlock request, not a raw RPC failure.
        QVERIFY(window->lblErrorMessage_->text().contains("Unlock this wallet"));
        QVERIFY(!window->lblErrorMessage_->text().contains("code: -32603"));
    }

    // The Swap tab polls swap.list; a node with swaps off (the default) refuses
    // every time. That refusal belongs to the tab, not to the window's error bar.
    void swapTabRefusalsNeverReachTheErrorBar() {
        auto window = makeWindow();
        QVERIFY(window);
        auto* rpc = window->findChild<RpcClient*>();
        QVERIFY(rpc);
        window->lblErrorMessage_->clear();
        window->lblErrorMessage_->setVisible(false);
        Q_EMIT rpc->rpcError("swaptab.list", -32603,
            "swaps are disabled: start dinerod with swap.enable=1 and swap.btc_rpc=HOST:PORT");
        // (Checked at once: the window's own startup calls fail too in this
        // test and may fill the bar afterwards.)
        QVERIFY2(!window->lblErrorMessage_->text().contains("swap"), qPrintable(window->lblErrorMessage_->text()));
        // Any other failure is still shown.
        Q_EMIT rpc->rpcError("getpeerinfo", -32603, "boom");
        QVERIFY2(window->lblErrorMessage_->text().contains("getpeerinfo failed - boom"),
                 qPrintable(window->lblErrorMessage_->text()));
    }

    // Issue #939 interim: a wallet this v3 node cannot track yet must never
    // trigger the unlock prompt (unlocking cannot help) and must explain why.
    void nativeUnsupportedRefusalNeverAsksForUnlock() {
        auto window = makeWindow();
        QVERIFY(window);
        auto* rpc = window->findChild<RpcClient*>();
        QVERIFY(rpc);
        QVERIFY(bindTestWallet(*window, "Sierra"));
        window->walletUnlocked_ = false;
        Q_EMIT rpc->rpcError("wallet.getinfo", -32603,
            "This wallet was created or restored by Dinero 8.2 and this node's wallet index (v3) "
            "cannot track it yet. Your funds are safe on-chain: use its seed phrase in the phone app "
            "or on another node until the next update.");
        QCoreApplication::processEvents();
        QVERIFY(!window->walletRecoveryUnlockNeeded_);
        QCOMPARE(window->lblConnectionStatus_->text(), QString("Wallet not supported on this node yet"));
        QVERIFY(window->lblErrorMessage_->text().contains("cannot track it yet"));
        QVERIFY(!window->lblErrorMessage_->text().contains("Unlock this wallet"));
    }

    // A legacy wallet whose v3 setup stopped (history not on this chain, or
    // sends the node cannot finish) says so instead of "catching up", never
    // asks for an unlock, and its message clears once the same call succeeds.
    void walletSetupStoppedRefusalExplainsAndNeverAsksForUnlock() {
        auto window = makeWindow();
        QVERIFY(window);
        auto* rpc = window->findChild<RpcClient*>();
        QVERIFY(rpc);
        QVERIFY(bindTestWallet(*window, "Sierra"));
        const QStringList messages{
            "Wallet setup stopped: this wallet records history that is not on this chain "
            "(3 entries, first at block 120000). The wallet's keys are unchanged.",
            "Wallet setup stopped: this wallet has unconfirmed transactions this node cannot finish "
            "(1 entry). The wallet's keys are unchanged."};
        for (const auto& message : messages) {
            window->walletRecoveryUnlockNeeded_ = true;
            window->lblErrorMessage_->setVisible(false);
            Q_EMIT rpc->rpcError("wallet.getinfo", -32603, message);
            QCoreApplication::processEvents();
            QVERIFY(!window->walletRecoveryUnlockNeeded_);
            QCOMPARE(window->lblConnectionStatus_->text(), QString("Wallet setup stopped"));
            QVERIFY2(window->lblErrorMessage_->text().contains(message),
                     qPrintable(window->lblErrorMessage_->text()));
            QVERIFY(!window->lblErrorMessage_->text().contains("wallet.getinfo failed"));
            QCOMPARE(window->errorMessageMethod_, QString("wallet.getinfo"));
        }
    }

    // Issue #939: the setup wizard encrypts the new wallet itself. The main
    // window must retire its Encrypt action from that reply (and from an
    // "already encrypted" refusal), not leave it offered.
    void encryptActionRetiredOnceWalletIsEncrypted() {
        auto window = makeWindow();
        QVERIFY(window);
        auto* rpc = window->findChild<RpcClient*>();
        QVERIFY(rpc);
        QVERIFY(bindTestWallet(*window, "Sierra"));
        window->btnEncryptWallet_->setVisible(true);
        Q_EMIT rpc->rpcResult("wallet.encrypt", QJsonObject{{"success", true}});
        QCoreApplication::processEvents();
        QVERIFY(window->btnEncryptWallet_->isHidden());

        window->btnEncryptWallet_->setVisible(true);
        Q_EMIT rpc->rpcError("wallet.encrypt", -15, "Wallet is already encrypted");
        QCoreApplication::processEvents();
        QVERIFY(window->btnEncryptWallet_->isHidden());

        // An unencrypted wallet keeps the action.
        Q_EMIT rpc->rpcResult("wallet.getinfo", QJsonObject{
            {"hd_enabled", true}, {"wallet_name", "Sierra"}, {"encrypted", false}, {"unlocked", true}});
        QCoreApplication::processEvents();
        QVERIFY(!window->btnEncryptWallet_->isHidden());
    }

    // Issue #939: "Reload" of the active wallet made the daemon close and
    // reopen it LOCKED, discarding the unlock that v3 enrollment waits for.
    // The node renames only a wallet that is not open, so Rename is offered
    // for the selected wallet only when it is not the open one.
    void renameIsOfferedOnlyForAWalletThatIsNotOpen() {
        auto window = makeWindow();
        QVERIFY(window);
        QVERIFY(bindTestWallet(*window, "Sierra"));
        QVERIFY(window->btnRenameWallet_);
        if (window->cmbWalletSelector_->findText("Tango") < 0) window->cmbWalletSelector_->addItem("Tango");
        window->cmbWalletSelector_->setCurrentText("Sierra");
        window->updateWalletSwitcherState();
        QVERIFY(!window->btnRenameWallet_->isEnabled());
        window->cmbWalletSelector_->setCurrentText("Tango");
        window->updateWalletSwitcherState();
        QVERIFY(window->btnRenameWallet_->isEnabled());
    }

    // When the node reports a rename, the app's own records for the wallet
    // follow it to the new name and the selector shows the new name.
    void renamedWalletKeepsItsAppRecords() {
        auto window = makeWindow();
        QVERIFY(window);
        QVERIFY(bindTestWallet(*window, "Sierra"));
        if (window->cmbWalletSelector_->findText("Tango") < 0) window->cmbWalletSelector_->addItem("Tango");
        {
            QSettings settings;
            settings.setValue(QStringLiteral("shielded/addressBook/Tango/dshield/entries/1/addr"), QStringLiteral("dshield1abc"));
        }
        window->handleWalletRenamed(QJsonObject{{"success", true}, {"old_name", "Tango"}, {"name", "Темп"}});
        QSettings settings;
        QCOMPARE(settings.value(QStringLiteral("shielded/addressBook/") + shieldedSettingsWalletScope("Темп") +
                                QStringLiteral("/dshield/entries/1/addr")).toString(), QStringLiteral("dshield1abc"));
        QVERIFY(!settings.contains(QStringLiteral("shielded/addressBook/Tango/dshield/entries/1/addr")));
        QVERIFY(window->cmbWalletSelector_->findText("Темп") >= 0);
        QVERIFY(window->cmbWalletSelector_->findText("Tango") < 0);
    }

    // Each wallet shows its fingerprint, the identity that is the same on
    // every device for one recovery phrase; a wallet without one on record
    // says so instead of showing another wallet's.
    void eachWalletShowsItsFingerprint() {
        auto window = makeWindow();
        QVERIFY(window);
        QVERIFY(bindTestWallet(*window, "Sierra"));
        auto* rpc = window->findChild<RpcClient*>();
        QVERIFY(rpc);
        Q_EMIT rpc->rpcResult("wallet.listwallets", QJsonArray{
            QJsonObject{{"name", "Sierra"}, {"fingerprint", "01a488ab"}},
            QJsonObject{{"name", "Tango"}}});
        QCoreApplication::processEvents();
        QVERIFY(window->lblWalletFingerprint_);
        window->cmbWalletSelector_->setCurrentText("Sierra");
        window->updateWalletSwitcherState();
        QVERIFY2(window->lblWalletFingerprint_->text().contains("01a488ab"),
                 qPrintable(window->lblWalletFingerprint_->text()));
        const int sierra = window->cmbWalletSelector_->findText("Sierra");
        QVERIFY(window->cmbWalletSelector_->itemData(sierra, Qt::ToolTipRole).toString().contains("01a488ab"));
        window->cmbWalletSelector_->setCurrentText("Tango");
        window->updateWalletSwitcherState();
        QVERIFY(!window->lblWalletFingerprint_->text().contains("01a488ab"));
        // The open wallet's info fills in its fingerprint when the list had none.
        Q_EMIT rpc->rpcResult("wallet.getinfo", QJsonObject{
            {"hd_enabled", true}, {"wallet_name", "Sierra"}, {"fingerprint", "0badf00d"}, {"unlocked", true}});
        QCoreApplication::processEvents();
        window->cmbWalletSelector_->setCurrentText("Sierra");
        window->updateWalletSwitcherState();
        QVERIFY2(window->lblWalletFingerprint_->text().contains("0badf00d"),
                 qPrintable(window->lblWalletFingerprint_->text()));
        // A later list without a record for Sierra (e.g. it was deleted and a
        // new wallet took the name) does not keep showing the old one.
        Q_EMIT rpc->rpcResult("wallet.listwallets", QJsonArray{QJsonObject{{"name", "Sierra"}}, QJsonObject{{"name", "Tango"}}});
        QCoreApplication::processEvents();
        window->cmbWalletSelector_->setCurrentText("Sierra");
        window->updateWalletSwitcherState();
        QVERIFY2(!window->lblWalletFingerprint_->text().contains("0badf00d"),
                 qPrintable(window->lblWalletFingerprint_->text()));
    }

    void activeWalletIsNeverReopened() {
        auto window = makeWindow();
        QVERIFY(window);
        QVERIFY(bindTestWallet(*window, "Sierra"));
        QVERIFY(window->cmbWalletSelector_);
        window->cmbWalletSelector_->setCurrentText("Sierra");
        window->walletUnlocked_ = true;
        window->updateWalletSwitcherState();
        QCOMPARE(window->btnLoadWallet_->text(), QString("Refresh Wallet"));
        window->onLoadSelectedWallet();
        QCoreApplication::processEvents();
        QVERIFY(!window->walletSwitchInFlight_);
        QVERIFY(window->pendingWalletOpenName_.isEmpty());

        window->walletUnlocked_ = false;
        window->updateWalletSwitcherState();
        QCOMPARE(window->btnLoadWallet_->text(), QString("Unlock Wallet"));
    }
};
QTEST_MAIN(WalletLayoutTest)
#include "test_wallet_layout.moc"
