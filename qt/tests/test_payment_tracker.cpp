#include <QtTest/QtTest>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>

#include "paymentfinality.h"
#include "rpcclient.h"
#include "transactiontracker.h"

// The watcher of sent payments, against a node that answers as dinerod does.

namespace {
const QString kTxid(64, QLatin1Char('a'));
using PaymentFinality::kDin;

class FakeNode : public QObject {
public:
    QTcpServer server;
    bool waiting = true;       // the payment is in the mempool
    int confirmations = 0;     // 0: not in a block
    const char* trouble = nullptr;  // why the node cannot say
    bool silent = false;       // the answer never comes
    bool slow = false;         // the answer waits in `late`
    QList<std::function<void()>> late;
    int asked = 0;             // questions about the payment

    FakeNode() {
        server.listen(QHostAddress::LocalHost);
        connect(&server, &QTcpServer::newConnection, this, [this]() {
            while (QTcpSocket* s = server.nextPendingConnection()) {
                auto received = std::make_shared<QByteArray>();
                connect(s, &QTcpSocket::readyRead, s, [this, s, received]() {
                    received->append(s->readAll());
                    const int split = received->indexOf("\r\n\r\n");
                    if (split < 0) return;
                    const auto request = QJsonDocument::fromJson(received->mid(split + 4)).object();
                    if (request.isEmpty()) return;  // not complete yet
                    received->clear();
                    reply(s, request.value("method").toString());
                });
            }
        });
    }
    QUrl url() const { return QUrl(QString("http://127.0.0.1:%1/").arg(server.serverPort())); }

private:
    void reply(QTcpSocket* s, const QString& method) {
        QJsonObject body{{"jsonrpc", "2.0"}, {"id", 1}};
        const auto refuse = [&body](const char* message) {
            body["error"] = QJsonObject{{"code", -32603}, {"message", message}};
        };
        if (method == "getblockcount") {
            body["result"] = 219126;
        } else if (method == "getrawmempool") {
            body["result"] = waiting ? QJsonArray{kTxid} : QJsonArray{};
        } else if (method == "getrawtransaction") {
            // What it is made of, wherever it is found: never how deep it is.
            ++asked;
            if (waiting || confirmations > 0)
                body["result"] = QJsonObject{{"txid", kTxid}, {"version", 2}, {"locktime", 0}, {"size", 194},
                                             {"vin", QJsonArray{}}, {"vout", QJsonArray{}}};
            else refuse("Transaction not found");
        } else if (method == "blockchain.gettransaction") {
            ++asked;
            if (silent) return;
            if (trouble) refuse(trouble);
            else if (confirmations > 0)
                body["result"] = QJsonObject{{"txid", kTxid}, {"status", "confirmed"}, {"confirmations", confirmations}};
            else refuse("Transaction not found in blockchain");
        } else {
            refuse("Method not found");
        }
        const QByteArray json = QJsonDocument(body).toJson(QJsonDocument::Compact);
        const auto send = [s = QPointer<QTcpSocket>(s), json] {
            if (s) s->write("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                            QByteArray::number(json.size()) + "\r\n\r\n" + json);
        };
        if (slow && method == "blockchain.gettransaction") late.push_back(send);
        else send();
    }
};

struct Watch {
    QTemporaryDir folder;
    FakeNode node;
    RpcClient rpc;
    TransactionTracker tracker{folder.path(), &rpc};
    QSignalSpy messages{&tracker, &TransactionTracker::terminalEvent};

    explicit Watch(qint64 amountUna) {
        rpc.setEndpoint(node.url());
        QObject::connect(&rpc, &RpcClient::rpcResult, &tracker, &TransactionTracker::onPollRpcResult);
        QObject::connect(&rpc, &RpcClient::rpcError, &tracker, &TransactionTracker::onPollRpcError);
        tracker.setWalletScope("alice");
        TrackedTransaction tx;
        tx.txid = kTxid;
        tx.amountUna = amountUna;
        tx.createdAt = QDateTime::currentDateTimeUtc();
        tracker.trackSend(tx);
    }
    // Ticks until the watcher gives up on an answer and asks again.
    bool askAgain() {
        for (int i = 0; i < 20; ++i) {
            const int before = node.asked;
            tick();
            if (QTest::qWaitFor([&] { return node.asked > before; }, 100)) return true;
        }
        return false;
    }
    void tick() { QMetaObject::invokeMethod(&tracker, "onPollTick", Qt::DirectConnection); }
    // One complete look at the node; false when the watcher did not ask about the payment.
    bool look() {
        const int before = node.asked;
        tick();
        const bool did = QTest::qWaitFor([&] { return node.asked > before; }, 1000);
        QTest::qWait(30);  // the answer
        return did;
    }
    const TrackedTransaction& payment() const { return tracker.transactions().front(); }
};
}  // namespace

class PaymentTrackerTest : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void theAmountSetsTheConfirmations() {
        using namespace PaymentFinality;
        QCOMPARE(confirmationsNeeded(1), 1);
        QCOMPARE(confirmationsNeeded(10 * kDin), 1);
        QCOMPARE(confirmationsNeeded(10 * kDin + 1), 2);
        QCOMPARE(confirmationsNeeded(50 * kDin), 2);
        QCOMPARE(confirmationsNeeded(50 * kDin + 1), 3);
        QCOMPARE(confirmationsNeeded(100 * kDin), 3);
        QCOMPARE(confirmationsNeeded(100 * kDin + 1), 4);
        QCOMPARE(confirmationsNeeded(1000 * kDin), 4);
        QCOMPARE(confirmationsNeeded(1000 * kDin + 1), 5);
        QCOMPARE(confirmationsNeeded(std::nullopt), 5);
        // As the wallet lists it: received exactly, sent negative and with its fee.
        QCOMPARE(confirmationsNeededForListed(10.0), 1);
        QCOMPARE(confirmationsNeededForListed(10.00000001), 2);
        QCOMPARE(confirmationsNeededForListed(-10.00000154), 1);
        QCOMPARE(confirmationsNeededForListed(-1000.00000154), 4);
        QCOMPARE(confirmationsNeededForListed(-10.0006), 1);  // 10 DIN put together from 1,000 coins
        QCOMPARE(confirmationsNeededForListed(-10.00500154), 2);
        QCOMPARE(confirmationsNeededForListed(-0.00001), 1);
    }

    void aConfirmedPaymentIsNotReportedAsDropped() {
        Watch w(60 * kDin);
        QVERIFY(w.look());
        QCOMPARE(w.payment().status, TxStatus::Mempool);
        w.node.waiting = false;
        w.node.confirmations = 1;
        for (int i = 0; i < 4; ++i) QVERIFY(w.look());
        QCOMPARE(w.payment().status, TxStatus::Confirmed);
        QCOMPARE(w.payment().confirmations, 1);
        QCOMPARE(w.messages.size(), 0);
    }

    void aFinalPaymentIsWatchedForTenBlocks_data() {
        QTest::addColumn<qint64>("amount");
        QTest::addColumn<int>("finalAt");
        QTest::newRow("10 DIN") << 10 * kDin << 1;
        QTest::newRow("60 DIN") << 60 * kDin << 3;
        QTest::newRow("unknown") << qint64(0) << 5;
    }
    void aFinalPaymentIsWatchedForTenBlocks() {
        QFETCH(qint64, amount);
        QFETCH(int, finalAt);
        Watch w(amount);
        QVERIFY(w.look());
        QCOMPARE(w.tracker.pendingCount(), 1);
        w.node.waiting = false;
        for (int depth = 1; depth <= 10; ++depth) {
            w.node.confirmations = depth;
            QVERIFY2(w.look(), qPrintable(QString("not watched at %1").arg(depth)));
            QCOMPARE(w.payment().confirmations, depth);
            QCOMPARE(w.payment().status, depth < finalAt ? TxStatus::Confirmed : TxStatus::Finalized);
            QCOMPARE(w.tracker.pendingCount(), depth < finalAt ? 1 : 0);
        }
        QVERIFY(!w.look());
        QCOMPARE(w.messages.size(), 0);
    }

    void aReplacedBlockTakesTheFinalPaymentBack() {
        Watch w(5 * kDin);
        QVERIFY(w.look());
        w.node.waiting = false;
        w.node.confirmations = 1;
        QVERIFY(w.look());
        QCOMPARE(w.payment().status, TxStatus::Finalized);
        w.node.confirmations = 0;
        w.node.waiting = true;
        QVERIFY(w.look());
        QCOMPARE(w.payment().status, TxStatus::Mempool);
        QCOMPARE(w.payment().confirmations, 0);
        QCOMPARE(w.tracker.pendingCount(), 1);
        w.node.waiting = false;
        w.node.confirmations = 1;
        QVERIFY(w.look());
        QCOMPARE(w.payment().status, TxStatus::Finalized);
        QCOMPARE(w.messages.size(), 0);
    }

    void aFinalPaymentThatIsUndoneForGoodIsReported() {
        Watch w(5 * kDin);
        QVERIFY(w.look());
        w.node.waiting = false;
        w.node.confirmations = 1;
        QVERIFY(w.look());
        QCOMPARE(w.payment().status, TxStatus::Finalized);
        w.node.confirmations = 0;
        QVERIFY(w.look());
        QVERIFY(w.look());
        QCOMPARE(w.payment().status, TxStatus::Evicted);
        QCOMPARE(w.messages.size(), 1);
    }

    void aPaymentThatIsGoneIsReportedOnce() {
        Watch w(60 * kDin);
        QVERIFY(w.look());
        w.node.waiting = false;
        QVERIFY(w.look());
        QCOMPARE(w.messages.size(), 0);  // it may just be on its way into a block
        QVERIFY(w.look());
        QCOMPARE(w.payment().status, TxStatus::Evicted);
        w.look();
        QCOMPARE(w.messages.size(), 1);
    }

    void aNodeThatCannotTellIsAskedAgain() {
        Watch w(60 * kDin);
        QVERIFY(w.look());
        w.node.waiting = false;
        for (const char* trouble : {"Transaction data unavailable", "Method not found"}) {
            w.node.trouble = trouble;
            for (int i = 0; i < 4; ++i) QVERIFY(w.look());
            QCOMPARE(w.messages.size(), 0);
        }
        w.node.trouble = nullptr;
        w.node.confirmations = 2;
        QVERIFY(w.look());
        QCOMPARE(w.payment().status, TxStatus::Confirmed);
        QCOMPARE(w.payment().confirmations, 2);
        QCOMPARE(w.messages.size(), 0);
    }

    void aLostAnswerDoesNotStopTheWatch() {
        Watch w(60 * kDin);
        QVERIFY(w.look());
        w.node.waiting = false;
        w.node.confirmations = 1;
        w.node.silent = true;
        QVERIFY(w.look());
        w.node.silent = false;
        QVERIFY(!w.look());  // it still waits for that answer
        QVERIFY(w.askAgain());
        QTRY_COMPARE(w.payment().status, TxStatus::Confirmed);
        QCOMPARE(w.messages.size(), 0);
    }

    void aLateAnswerIsNotTakenForTheNewOne() {
        Watch w(60 * kDin);
        QVERIFY(w.look());
        w.node.waiting = false;
        w.node.slow = true;
        QVERIFY(w.look());  // "not found", on its way for a long time
        w.node.confirmations = 1;
        QVERIFY(w.askAgain());
        QTRY_COMPARE(w.node.late.size(), 2);
        w.node.late[0]();
        QTest::qWait(100);
        QCOMPARE(w.messages.size(), 0);
        QCOMPARE(w.payment().status, TxStatus::Mempool);
        w.node.late[1]();
        QTRY_COMPARE(w.payment().status, TxStatus::Confirmed);
        QCOMPARE(w.payment().confirmations, 1);
        QCOMPARE(w.messages.size(), 0);
    }
};
QTEST_GUILESS_MAIN(PaymentTrackerTest)
#include "test_payment_tracker.moc"
