#include <QtTest/QtTest>
#include <QSettings>
#include <QTemporaryDir>
#include <QTcpServer>
#include <QTcpSocket>
#include <QJsonDocument>
#include <memory>
#include <QComboBox>
#include <QTabWidget>
#include <QPushButton>
#include <QLabel>
#include "mainwindow.h"
#include "rpcclient.h"
#include "shieldedwidget.h"

// Navigation must never start or clean up daemon processes.
void killStaleDinerodByPort() { qFatal("Unexpected daemon cleanup in navigation test"); }

class WalletNavigationTest : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void selectedWalletRemainsBoundWhenBalanceIsNotCurrent() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QTcpServer endpoint;
        QVERIFY(endpoint.listen(QHostAddress::LocalHost));
        qputenv("DINERO_RPC_URL", QString("http://127.0.0.1:%1/").arg(endpoint.serverPort()).toUtf8());
        QCoreApplication::setOrganizationName("DineroWalletSwitchTest");
        QCoreApplication::setApplicationName("IsolatedWalletSwitch");
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
        MainWindow window(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        auto* rpc = window.findChild<RpcClient*>();
        QVERIFY(rpc);
        rpc->setDatadir(dir.path());
        rpc->setEndpoint(QUrl(QString("http://127.0.0.1:%1/").arg(endpoint.serverPort())));

        QVERIFY(QMetaObject::invokeMethod(&window, "checkRescanStatus", Qt::DirectConnection));
        Q_EMIT rpc->rpcResult("wallet.getinfo", QJsonObject{{"wallet_name", "AFA"}, {"locked", false}});
        Q_EMIT rpc->rpcResult("wallet.listwallets", QJsonArray{QStringLiteral("AFA"), QStringLiteral("India")});
        auto* selector = window.findChild<QComboBox*>();
        for (auto* candidate : window.findChildren<QComboBox*>()) {
            if (candidate->findText("India") >= 0) selector = candidate;
        }
        QVERIFY(selector);
        selector->setCurrentText("India");
        auto* load = window.findChild<QPushButton*>("walletLoad");
        auto* balance = window.findChild<QLabel*>("walletTotalBalance");
        auto* send = window.findChild<QPushButton*>("walletSendButton");
        auto* lock = window.findChild<QPushButton*>("walletLock");
        auto* error = window.findChild<QLabel*>("walletGlobalError");
        QVERIFY(load && balance && send && lock && error);
        load->click();
        QCOMPARE(load->text(), QStringLiteral("Switching..."));
        QCOMPARE(balance->text(), QStringLiteral("Loading..."));
        Q_EMIT rpc->rpcResult("wallet.getinfo", QJsonObject{
            {"error", "Previous wallet status unavailable"}});
        QCOMPARE(load->text(), QStringLiteral("Switching..."));

        // wallet.open is authoritative about the selected name and lock state.
        // The follow-up wallet.getinfo cannot report a balance while India's
        // v2 history is behind the selected Orchard tip.
        Q_EMIT rpc->rpcResult("wallet.open", QJsonObject{{"success", true}, {"wallet_name", "India"}, {"locked", true}});
        Q_EMIT rpc->rpcResult("wallet.getinfo", QJsonObject{
            {"error", "Legacy transparent wallet is catching up to the selected chain"},
            {"error_code", "wallet_balance_not_current"},
            {"retryable", true}});

        QVERIFY2(load->text() != QStringLiteral("Switching..."), "wallet.getinfo refusal left the wallet switch stuck");
        // India is the active wallet now and it is locked: the button offers
        // the unlock (re-opening it would only start another locked session).
        QCOMPARE(load->text(), QStringLiteral("Unlock Wallet"));
        QVERIFY(selector->isEnabled());
        QVERIFY(balance->text().contains("unavailable", Qt::CaseInsensitive));
        QVERIFY(!send->isEnabled());
        QCOMPARE(lock->text(), QStringLiteral("Unlock Wallet"));
        QCOMPARE(window.findChild<QLabel*>("walletLockState")->text(), QStringLiteral("Locked"));
        QVERIFY(load->isHidden());
        QVERIFY(error->text().contains("Unlock this wallet to finish recovery"));
        Q_EMIT rpc->rpcError("wallet.getbalance", -32603,
            "Legacy transparent wallet is catching up to the selected chain");
        QVERIFY(error->text().contains("Unlock this wallet to finish recovery"));

        // A transport error after a *different* confirmed open must also
        // finish the switch without inheriting India's financial state.
        selector->setCurrentText("AFA");
        load->click();
        QCOMPARE(load->text(), QStringLiteral("Switching..."));
        Q_EMIT rpc->rpcResult("wallet.open", QJsonObject{{"success", true}, {"wallet_name", "AFA"}, {"locked", true}});
        Q_EMIT rpc->rpcError("wallet.getinfo", -1, "Connection interrupted");
        QCOMPARE(load->text(), QStringLiteral("Unlock Wallet"));
        QVERIFY(balance->text().contains("unavailable", Qt::CaseInsensitive));
        QVERIFY(!send->isEnabled());
        QVERIFY(error->text().startsWith("Wallet balance unavailable;"));

        Q_EMIT rpc->rpcError("wallet.getinfo", -32603,
            "Legacy transparent wallet is catching up to the selected chain");
        QVERIFY(error->text().startsWith("Wallet balance unavailable;"));
        Q_EMIT rpc->rpcError("wallet.getinfo", -32603, "Unexpected wallet metadata failure");
        QVERIFY(error->text().contains("Unexpected wallet metadata failure"));

        // The balance refusal can arrive before the getinfo refusal too.
        selector->setCurrentText("India");
        load->click();
        Q_EMIT rpc->rpcResult("wallet.open", QJsonObject{{"success", true}, {"wallet_name", "India"}, {"locked", true}});
        Q_EMIT rpc->rpcError("wallet.getbalance", -32603,
            "Legacy transparent wallet is catching up to the selected chain");
        Q_EMIT rpc->rpcResult("wallet.getinfo", QJsonObject{
            {"error", "Legacy transparent wallet is catching up to the selected chain"},
            {"error_code", "wallet_balance_not_current"},
            {"retryable", true}});
        QVERIFY(error->text().contains("Unlock this wallet to finish recovery"));
    }

    // A restore's lasting status (interrupted, waiting for unlock, incomplete)
    // is asked for whenever a wallet is bound: at startup, and on every open
    // from the selector, whether or not its wallet.getinfo answers.
    void restoreStatusIsAskedWhenAWalletIsBound() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QTcpServer endpoint;
        QVERIFY(endpoint.listen(QHostAddress::LocalHost));
        QStringList sent;
        QObject::connect(&endpoint, &QTcpServer::newConnection, &endpoint, [&]() {
            while (auto* socket = endpoint.nextPendingConnection()) {
                auto pending = std::make_shared<QByteArray>();
                QObject::connect(socket, &QTcpSocket::readyRead, socket, [&sent, socket, pending]() {
                    pending->append(socket->readAll());
                    const int split = pending->indexOf("\r\n\r\n");
                    if (split < 0) return;
                    int length = 0;
                    for (const auto& line : pending->left(split).split('\n'))
                        if (line.trimmed().toLower().startsWith("content-length:"))
                            length = line.mid(line.indexOf(':') + 1).trimmed().toInt();
                    if (pending->size() < split + 4 + length) return;
                    const QString method = QJsonDocument::fromJson(pending->mid(split + 4, length)).object()
                                               .value("method").toString();
                    sent << method;
                    // The test answers wallet.open itself; an empty reply
                    // would be a failed load (a modal warning).
                    if (method == "wallet.open" || method == "wallet.load") return;
                    // Answered with no result: no handler acts on it.
                    const QByteArray body = R"({"result":null,"error":null})";
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\n"
                                  "Content-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body);
                    socket->disconnectFromHost();
                });
                QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            }
        });
        qputenv("DINERO_RPC_URL", QString("http://127.0.0.1:%1/").arg(endpoint.serverPort()).toUtf8());
        QCoreApplication::setOrganizationName("DineroRestoreStatusTest");
        QCoreApplication::setApplicationName("IsolatedRestoreStatus");
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
        MainWindow window(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        auto* rpc = window.findChild<RpcClient*>();
        QVERIFY(rpc);
        rpc->setDatadir(dir.path());
        rpc->setEndpoint(QUrl(QString("http://127.0.0.1:%1/").arg(endpoint.serverPort())));
        const QString status = QStringLiteral("wallet.getrestorestatus");
        // Requests made so far reach the endpoint (pollers keep adding others;
        // none of them asks for the restore status).
        const auto settle = [&]() { QTest::qWait(1000); };

        // Startup (or a restart): the daemon already has a wallet open.
        settle();
        sent.clear();
        QVERIFY(QMetaObject::invokeMethod(&window, "checkRescanStatus", Qt::DirectConnection));
        QTRY_VERIFY2(sent.contains("wallet.getinfo"), "the endpoint sees no requests");
        Q_EMIT rpc->rpcResult("wallet.getinfo", QJsonObject{{"wallet_name", "AFA"}, {"locked", true}});
        Q_EMIT rpc->rpcResult("wallet.listwallets", QJsonArray{QStringLiteral("AFA"), QStringLiteral("India")});
        QTRY_VERIFY2(sent.contains(status), "no restore status asked for the wallet bound at startup");

        QComboBox* selector = nullptr;
        for (auto* candidate : window.findChildren<QComboBox*>())
            if (candidate->findText("India") >= 0) selector = candidate;
        auto* load = window.findChild<QPushButton*>("walletLoad");
        QVERIFY(selector && load);

        // Opened from the selector; its wallet.getinfo answers.
        settle();
        sent.clear();
        selector->setCurrentText("India");
        load->click();
        Q_EMIT rpc->rpcResult("wallet.open", QJsonObject{{"success", true}, {"wallet_name", "India"}, {"locked", true}});
        Q_EMIT rpc->rpcResult("wallet.getinfo", QJsonObject{{"wallet_name", "India"}, {"locked", true}});
        QTRY_VERIFY2(sent.contains(status), "no restore status asked for a wallet opened from the selector");

        // Opened from the selector while its wallet.getinfo refuses (a
        // restored wallet waiting for its unlock).
        settle();
        sent.clear();
        selector->setCurrentText("AFA");
        load->click();
        Q_EMIT rpc->rpcResult("wallet.open", QJsonObject{{"success", true}, {"wallet_name", "AFA"}, {"locked", true}});
        Q_EMIT rpc->rpcResult("wallet.getinfo", QJsonObject{
            {"error", "Legacy transparent wallet is catching up to the selected chain"},
            {"error_code", "wallet_balance_not_current"},
            {"retryable", true}});
        QCOMPARE(load->text(), QStringLiteral("Unlock Wallet"));
        QTRY_VERIFY2(sent.contains(status), "no restore status asked for a wallet whose wallet.getinfo refused");
    }
    void sharedCovenantComposerMovesWithoutDuplicatingState() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QTcpServer endpoint;
        QVERIFY(endpoint.listen(QHostAddress::LocalHost));
        qputenv("DINERO_RPC_URL", QString("http://127.0.0.1:%1/").arg(endpoint.serverPort()).toUtf8());
        QCoreApplication::setOrganizationName("DineroNavigationTest");
        QCoreApplication::setApplicationName("IsolatedWalletNavigation");
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
        MainWindow window(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        auto* rpc = window.findChild<RpcClient*>();
        QVERIFY(rpc);
        rpc->setDatadir(dir.path());
        rpc->setEndpoint(QUrl(QString("http://127.0.0.1:%1/").arg(endpoint.serverPort())));
        QComboBox* modes = nullptr;
        for (auto* combo : window.findChildren<QComboBox*>())
            if (combo->findData("public_transfer") >= 0 && combo->findData("public_contract") >= 0) modes = combo;
        QVERIFY(modes);
        QVERIFY(modes->findData("private_composer") >= 0);
        QTabWidget* tabs = nullptr;
        int send = -1, covenants = -1;
        for (auto* candidate : window.findChildren<QTabWidget*>()) {
            for (int i = 0; i < candidate->count(); ++i) {
                if (candidate->tabText(i) == "Covenants") { tabs = candidate; covenants = i; }
            }
        }
        QVERIFY(tabs);
        for (int i = 0; i < tabs->count(); ++i) if (tabs->tabText(i) == "Send") send = i;
        QVERIFY(send >= 0);
        tabs->setCurrentIndex(send);
        QVERIFY(tabs->widget(send)->isAncestorOf(modes));
        auto* recipient = window.findChild<QLineEdit*>("sendRecipient");
        QVERIFY(recipient);
        recipient->setText("payment draft");
        modes->setCurrentIndex(modes->findData("public_contract"));
        QCOMPARE(tabs->currentIndex(), covenants);
        QVERIFY(recipient->text().isEmpty());
        recipient->setText("covenant draft");
        QVERIFY(tabs->widget(covenants)->isAncestorOf(modes));
        tabs->setCurrentIndex(send);
        QCOMPARE(modes->currentData().toString(), QString("public_transfer"));
        QCOMPARE(recipient->text(), QString("payment draft"));
        QVERIFY(tabs->widget(send)->isAncestorOf(modes));
        tabs->setCurrentIndex(covenants);
        QCOMPARE(modes->currentData().toString(), QString("public_contract"));
        QCOMPARE(recipient->text(), QString("covenant draft"));
        modes->setCurrentIndex(modes->findData("private_contract"));
        QCOMPARE(tabs->currentIndex(), covenants);
        QVERIFY(recipient->isHidden());
        QVERIFY(window.findChild<QLineEdit*>("privateCovenantOwner"));
        tabs->setCurrentIndex(send);
        QCOMPARE(modes->currentData().toString(),QString("public_transfer"));
        QVERIFY(!recipient->isHidden());
        modes->setCurrentIndex(modes->findData("private_contract"));
        // A startup wallet reply must survive clearing the previous drafts.
        // Before the fix, clearing after binding silently disabled address lookup.
        QVERIFY(QMetaObject::invokeMethod(&window,"checkRescanStatus",Qt::DirectConnection));
        Q_EMIT rpc->rpcResult("wallet.getinfo",QJsonObject{{"wallet_name","alpha"},{"hd_enabled",true},{"locked",true}});
        auto* ownAddress=window.findChild<QPushButton*>("privateCovenantOwnAddress"); QVERIFY(ownAddress);
        auto* owner=window.findChild<QLineEdit*>("privateCovenantOwner"); QVERIFY(owner);
        auto* addressStatus=window.findChild<QLabel*>("privateCovenantOwnerStatus"); QVERIFY(addressStatus);
        ownAddress->click();
        Q_EMIT rpc->rpcResult("wallet.getshieldedaddress",QJsonObject{{"address","dins1cachedaddress"}});
        QCOMPARE(owner->text(),QString("dins1cachedaddress"));
        QVERIFY(QMetaObject::invokeMethod(&window,"checkRescanStatus",Qt::DirectConnection));
        Q_EMIT rpc->rpcResult("wallet.getinfo",QJsonObject{{"wallet_name","beta"},{"hd_enabled",true},{"locked",true}});
        QVERIFY(owner->text().isEmpty());
        ownAddress->click();
        Q_EMIT rpc->rpcResult("wallet.getshieldedaddress",QJsonObject{{"error","wallet_locked_receive_cache_miss"},{"error_message","Unlock once to derive your address"}});
        QVERIFY(owner->text().isEmpty());
        QVERIFY(addressStatus->text().contains("Unlock once"));
        ownAddress->click();
        Q_EMIT rpc->rpcError("wallet.getshieldedaddress",-1,"Connection failed");
        QVERIFY(addressStatus->text().contains("Connection failed"));
        const QString screenshot = qEnvironmentVariable("DINERO_QT_NAV_SCREENSHOT");
        if (!screenshot.isEmpty()) {
            window.show();
            QApplication::processEvents();
            QVERIFY(window.grab().save(screenshot));
        }
    }
};
QTEST_MAIN(WalletNavigationTest)
#include "test_wallet_navigation.moc"
