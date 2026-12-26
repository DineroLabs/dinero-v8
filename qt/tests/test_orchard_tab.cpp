// The Orchard preview screens, offline: no node. Replies are injected through
// RpcClient's signals under the exact tags the screen sent (requestSent).
#include <QtTest/QtTest>

#include <QApplication>
#include <QComboBox>
#include <QClipboard>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QRegularExpression>
#include <QTimer>
#include <QTableWidget>

#include "chromestyle.h"
#include "orchardwidget.h"
#include "rpcclient.h"
#include "rpc_reply_test_access.h"
#include <algorithm>
#include <memory>

namespace {
template <typename T>
T* Find(QWidget* w, const char* name) {
    auto* c = w->findChild<T*>(name);
    if (!c) qFatal("missing widget %s", name);
    return c;
}
QJsonValue J(const char* json) { return QJsonDocument::fromJson(json).object(); }

QJsonObject ReceivedPage(int account=0,int offset=0,int total=101,int revision=5) {
    QJsonArray rows;
    for(int i=offset;i<qMin(offset+100,total);++i)rows.append(QJsonObject{
        {"txid",QString(64,'a')},{"action_index",i},{"scope",i==100?"internal":"external"},
        {"amount_una",100000000},{"recipient_hex",QString(86,'b')},{"memo_hex",QString(1024,'0')},
        {"height",20},{"block_hash",QString(64,'d')}});
    return {{"account",account},{"account_revision",revision},{"account_sequence",3},{"captured_source_sequence",3},
        {"account_digest",QString(64,'c')},{"captured_source_digest",QString(64,'c')},
        {"checkpoint_height",20},{"checkpoint_hash",QString(64,'d')},{"account_caught_up_to_captured_source",true},
        {"history_complete",true},{"offset",offset},{"limit",100},{"total_count",total},
        {"next_offset",offset+rows.size()<total?QJsonValue(offset+rows.size()):QJsonValue(QJsonValue::Null)},
        {"received",rows}};
}

struct Sent { QString method; QJsonObject params; QString tag; };
}  // namespace

class OrchardTabTest : public QObject {
    Q_OBJECT
    OrchardWidget* tab_ = nullptr;
    QVector<Sent> sent_;

    Sent last(const QString& method) {
        for (int i = sent_.size() - 1; i >= 0; --i) if (sent_[i].method == method) return sent_[i];
        qFatal("no %s request sent", qPrintable(method));
        return {};
    }
    void envelopeError(const Sent& s,const QJsonObject& detail,const QString& message="refused") {
        std::unique_ptr<RpcClient> rpc(RpcReplyTestAccess::Make());
        int deliveries=0;
        connect(rpc.get(),&RpcClient::rpcErrorDetailed,this,[&](const QString& tag,int code,const QString& text,const QJsonValue& data){
            ++deliveries;
            QVERIFY(QMetaObject::invokeMethod(tab_,"onRpcErrorDetailed",Qt::DirectConnection,
                Q_ARG(QString,tag),Q_ARG(int,code),Q_ARG(QString,text),Q_ARG(QJsonValue,data)));
        });
        QSignalSpy results(rpc.get(),&RpcClient::rpcResult);
        const QJsonObject wire{{"error",QJsonObject{{"code",-32603},{"message",message},{"data",QJsonObject{{"orchard",detail}}}}}};
        QVERIFY(!RpcReplyTestAccess::Deliver(*rpc,s.tag,QJsonDocument(wire).toJson()));
        QCOMPARE(deliveries,1);QCOMPARE(results.size(),0);
    }
    // Requests to the wallet (reads and payments). Looking a transaction up
    // on the chain for the details panel is not one of them.
    // wallet.orchard.* requests sent since `from`.
    int walletReads(qsizetype from) const {
        int n=0;for(qsizetype i=from;i<sent_.size();++i)if(sent_[i].method.startsWith("wallet.orchard."))++n;return n;
    }
    qsizetype walletRequests() const {
        qsizetype n=0;for(const auto& r:sent_)if(r.method!="gettransaction")++n;return n;
    }
    void rawReply(const Sent& s,const QJsonValue& value) {
        QVERIFY(QMetaObject::invokeMethod(tab_,"onRpcResult",Qt::DirectConnection,Q_ARG(QString,s.tag),Q_ARG(QJsonValue,value)));
    }
    // Positive payment fixtures explicitly take identity from the request the
    // widget actually emitted. Negative payload tests use rawReply directly.
    QJsonObject paymentFixture(const Sent& s,QJsonObject value) {
        value["operation_id"]=s.params.value("request_id");value["account"]=s.params.value("account");
        if (s.method=="wallet.orchard.queuespend" || s.method=="wallet.orchard.queueshield") {
            value["account_revision"]=5;
            if(!value.contains("proof_queued"))value["proof_queued"]=value.value("durable_state").toString()=="reserved";
            if(!value.contains("existing_request"))value["existing_request"]=false;
            if(!value.contains("archived"))value["archived"]=false;
        } else {
            if(!value.contains("already_in_mempool"))value["already_in_mempool"]=false;
            if(!value.contains("submission_code"))value["submission_code"]=value.value("admitted").toBool()?"accepted":"rejected";
            if(!value.contains("submission_message"))value["submission_message"]="";
        }
        return value;
    }
    void reply(const Sent& s, const char* json) {
        auto value=J(json).toObject();
        if(value.contains("durable_state") && !value.contains("error"))value=paymentFixture(s,value);
        rawReply(s,value);
    }
    QJsonObject activationFixture() {
        return {{"network","regtest"},{"activation_state","active"},{"activation_height",10},{"branch_id",42},
            {"tip_height",20},{"tip_hash",QString(64,'d')},{"next_block_height",21},
            {"rule_active_at_tip",true},{"rule_active_for_next_block",true},{"wallet_backend_compiled",true},{"storage_mode","full"},
            {"node_supported",true},{"node_notice",""},{"storage_upgrade_refused",false},{"storage_upgrade_reason","none"}};
    }
    QJsonObject balanceFixture() {
        return {{"account",0},{"account_revision",5},{"account_sequence",3},{"captured_source_sequence",3},
            {"account_digest",QString(64,'c')},{"captured_source_digest",QString(64,'c')},
            {"checkpoint_height",20},{"checkpoint_hash",QString(64,'d')},
            {"confirmed_una",0},{"reserved_confirmed_una",0},{"unreserved_confirmed_una",0},{"account_caught_up_to_captured_source",true}};
    }
    QJsonObject storedSnapshot(const QString& method={}) {
        QJsonObject row{{"operation_id",QString(64,'b')},{"durable_state","signed"},{"txid",QString(64,'f')},{"chain_observation",QJsonValue(QJsonValue::Null)}};
        if(!method.isEmpty())row["completion_method"]=method;
        return {{"account",0},{"account_revision",5},{"account_sequence",3},{"captured_source_sequence",3},
            {"account_digest",QString(64,'c')},{"captured_source_digest",QString(64,'c')},{"operations",QJsonArray{row}}};
    }
    QJsonObject accountsFixture(const QList<int>& ids={0}) {
        QJsonArray rows;
        for(int id:ids)rows.append(QJsonObject{{"account",id},{"account_revision",5},{"account_sequence",3},
            {"account_digest",QString(64,'c')},{"checkpoint_height",20},{"checkpoint_hash",QString(64,'d')}});
        return {{"captured_source_sequence",3},{"captured_source_digest",QString(64,'c')},{"accounts",rows}};
    }
    void bind(const QString& wallet) {
        rawReply(last("getblockchaininfo"),QJsonObject{{"chain","regtest"}});
        const auto s=last("wallet.orchard.getwalletbinding");
        const QJsonValue value=QJsonObject{{"wallet_name",wallet},{"wallet_binding",QString(64,'a')}};
        QVERIFY(QMetaObject::invokeMethod(tab_,"onRpcResult",Qt::DirectConnection,Q_ARG(QString,s.tag),Q_ARG(QJsonValue,value)));
        rawReply(last("wallet.orchard.listaccounts"),accountsFixture());
        rawReply(last("orchard.getactivationstatus"),activationFixture());
    }
    // Wallet "alice" on regtest, unlocked, with an Orchard account at revision 5.
    void ready() {
        tab_->setChain("regtest");
        tab_->setWalletScope("alice");
        bind("alice");
        tab_->setWalletUnlocked(true);
        reply(last("wallet.orchard.listoperations"),
              R"({"account":0,"account_revision":5,"account_sequence":3,"captured_source_sequence":3,"account_digest":"cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc","captured_source_digest":"cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc","operations":[]})");
    }
    void fillSend() {
        Find<QComboBox>(tab_, "orchardMode")->setCurrentIndex(1);  // send privately
        Find<QLineEdit>(tab_, "orchardRecipient")->setText("rdinorch1qqqqrecipient");
        Find<QLineEdit>(tab_, "orchardAmount")->setText("1.5");
    }
    void confirmNextDialog() {
        QTimer::singleShot(100, [] {
            if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget()))
                for (auto* b : box->buttons()) if (box->buttonRole(b) == QMessageBox::AcceptRole) return b->click();
        });
    }

private:
    // --- After the switch to the Dinero pool ---------------------------------
    QJsonObject openActivation() {
        auto a=activationFixture();a["dinero_migration_active"]=true;a["dinero_withdrawal_active"]=true;return a;
    }
    QJsonObject activationBeforeSwitch(qint64 height) {
        auto a=activationFixture();a["dinero_migration_active"]=false;a["dinero_migration_height"]=height;return a;
    }
    // "alice" once the pool is open: 5 DIN, of which `old` una still need the update.
    void readyAfterSwitch(qint64 old=0) { ready();openPool(old); }
    void openPool(qint64 old=0) {
        QMetaObject::invokeMethod(tab_,"onPoll");
        auto accounts=accountsFixture();auto rows=accounts["accounts"].toArray();auto first=rows[0].toObject();
        first["first_receive_address"]="rdinsh1qqqqmine";rows[0]=first;accounts["accounts"]=rows;
        rawReply(last("orchard.getactivationstatus"),openActivation());
        rawReply(last("wallet.orchard.listaccounts"),accounts);
        rawReply(last("wallet.orchard.listoperations"),operationsAfterSwitch({}));
        rawReply(last("wallet.orchard.getbalance"),balanceAfterSwitch(old,0));
    }
    QJsonObject balanceAfterSwitch(qint64 old,qint64 moving) {
        auto b=balanceFixture();b["confirmed_una"]=500000000;b["reserved_confirmed_una"]=moving;
        b["unreserved_confirmed_una"]=500000000-moving;b["needs_update_una"]=old;b["updating_una"]=moving;
        return b;
    }
    QJsonObject operationsAfterSwitch(const QJsonArray& made,const QJsonArray& expired={},const QJsonArray& saved={}) {
        auto o=storedSnapshot();o["operations"]=saved;o["dinero_transactions"]=made;o["expired"]=expired;return o;
    }
    QJsonObject updateOffer(QChar quote,int left,qint64 fee,qint64 receiving,qint64 allFees,qint64 all) {
        return {{"active",true},{"quote",QString(64,quote)},{"updates",left},{"fee_una",fee},{"receiving_una",receiving},
            {"total_fee_una",allFees},{"total_receiving_una",all}};
    }
    int calls(const QString& method) const {
        int n=0;for(const auto& s:sent_)if(s.method==method)++n;return n;
    }
    QString dialog_;
    // Answers the next dialog and keeps what it said.
    void answerNextDialog(bool accept,int after=50) {
        dialog_.clear();
        QTimer::singleShot(after,this,[this,accept] {
            auto* box=qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
            if(!box)return;
            dialog_=box->text()+" "+box->informativeText();
            for(auto* b:box->buttons())if((box->buttonRole(b)==QMessageBox::AcceptRole)==accept)return b->click();
        });
    }

private Q_SLOTS:
    void init() {
        tab_ = new OrchardWidget(nullptr);  // passive transport: no sockets or IPC
        sent_.clear();
        connect(tab_, &OrchardWidget::requestSent, this,
                [this](const QString& m, const QJsonObject& p, const QString& t) { sent_.append({m, p, t}); });
        tab_->setChain("regtest");
        tab_->resize(1440, 1200);
        tab_->show();
    }
    void cleanup() { delete tab_; tab_ = nullptr; }

    void oneUpdatePressMovesEverything() {
        readyAfterSwitch(300000000);
        auto* button=Find<QPushButton>(tab_,"privateUpdate");auto* hint=Find<QLabel>(tab_,"privateUpdateHint");
        QVERIFY(button->isVisible() && button->isEnabled() && hint->text().contains("3.00000000"));
        QVERIFY(Find<QLabel>(tab_,"orchardBalance")->text().contains("5.00000000"));  // one balance
        button->click();button->click();
        QCOMPARE(calls("wallet.orchard.migrationinfo"),1);QVERIFY(!button->isEnabled());
        answerNextDialog(true);
        rawReply(last("wallet.orchard.migrationinfo"),updateOffer('1',2,40000,200000000,70000,299930000));
        QVERIFY2(dialog_.contains("3.00000000") && dialog_.contains("2.99930000") && dialog_.contains("0.00070000"),qPrintable(dialog_));
        QCOMPARE(last("wallet.orchard.migrate").params.value("quote").toString(),QString(64,'1'));
        QVERIFY(Find<QLabel>(tab_,"orchardStatus")->text().contains("1") && !Find<QPushButton>(tab_,"orchardReview")->isEnabled());
        // The second one follows without another question.
        answerNextDialog(false);
        rawReply(last("wallet.orchard.migrate"),QJsonObject{{"txid",QString(64,'e')},{"admitted",true}});
        QCOMPARE(calls("wallet.orchard.migrationinfo"),2);
        rawReply(last("wallet.orchard.migrationinfo"),updateOffer('2',1,30000,99930000,30000,99930000));
        QTest::qWait(80);QVERIFY2(dialog_.isEmpty(),qPrintable(dialog_));
        QCOMPARE(last("wallet.orchard.migrate").params.value("quote").toString(),QString(64,'2'));
        rawReply(last("wallet.orchard.migrate"),QJsonObject{{"txid",QString(64,'f')},{"admitted",true}});
        rawReply(last("wallet.orchard.migrationinfo"),
            QJsonObject{{"active",true},{"updates",0},{"total_fee_una",0},{"total_receiving_una",0}});
        QVERIFY(Find<QLabel>(tab_,"orchardStatus")->text().contains("updated"));
        QCOMPARE(calls("wallet.orchard.migrate"),2);
        rawReply(last("wallet.orchard.getbalance"),balanceAfterSwitch(0,300000000));
        QVERIFY(!button->isVisible() && hint->isVisible() && hint->text().contains("next block"));
        QMetaObject::invokeMethod(tab_,"onPoll");tab_->setTipHeight(21);
        rawReply(last("wallet.orchard.getbalance"),balanceAfterSwitch(0,0));
        QVERIFY(!button->isVisible() && !hint->isVisible());
    }
    void aPaymentThatMissedTheSwitchDoesNotHoldUpTheUpdate() {
        ready();fillSend();confirmNextDialog();Find<QPushButton>(tab_,"orchardReview")->click();
        reply(last("wallet.orchard.queuespend"),R"({"durable_state":"signed"})");
        reply(last("wallet.orchard.finishspend"),R"({"durable_state":"signed","txid":"ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff","admitted":true})");
        QCOMPARE(*tab_->paymentState(),OrchardFlow::State::Submitted);
        const auto id=last("wallet.orchard.queuespend").params.value("request_id").toString();
        tab_->setTipHeight(21);openPool(300000000);  // the page stayed open over the switch
        auto* button=Find<QPushButton>(tab_,"privateUpdate");
        QVERIFY(button->isVisible() && !button->isEnabled());
        QMetaObject::invokeMethod(tab_,"onPoll");tab_->setTipHeight(22);
        rawReply(last("wallet.orchard.listoperations"),operationsAfterSwitch({},{},{QJsonObject{{"operation_id",id},{"durable_state","signed"},
            {"txid",QString(64,'f')},{"missed_switch",true},{"chain_observation",QJsonValue(QJsonValue::Null)}}}));
        QVERIFY(button->isEnabled() && !Find<QPushButton>(tab_,"orchardRetry")->isVisible());
        QVERIFY(Find<QLabel>(tab_,"orchardPaymentDetail")->text().contains("still yours"));
        button->click();QCOMPARE(calls("wallet.orchard.migrationinfo"),1);
    }
    void coinsThatWaitOrAreTooSmallAreExplained() {
        readyAfterSwitch();
        auto* status=Find<QLabel>(tab_,"orchardStatus");auto* hint=Find<QLabel>(tab_,"privateUpdateHint");
        fillSend();Find<QLineEdit>(tab_,"orchardRecipient")->setText("rdinsh1qqqqrecipient");
        Find<QPushButton>(tab_,"orchardReview")->click();
        rawReply(last("wallet.orchard.dineropaymentinfo"),QJsonObject{{"active",true},{"largest_payment_una",0},{"waiting_una",400000000}});
        QVERIFY2(status->text().contains("after the next block"),qPrintable(status->text()));
        Find<QPushButton>(tab_,"orchardReview")->click();
        rawReply(last("wallet.orchard.dineropaymentinfo"),QJsonObject{{"active",true},{"largest_payment_una",0},{"waiting_una",0}});
        QVERIFY2(!status->text().contains("next block"),qPrintable(status->text()));
        QMetaObject::invokeMethod(tab_,"onPoll");tab_->setTipHeight(21);
        auto balance=balanceAfterSwitch(0,0);balance["too_small_una"]=1234;
        rawReply(last("wallet.orchard.getbalance"),balance);
        QVERIFY(hint->isVisible() && hint->text().contains("0.00001234") && !Find<QPushButton>(tab_,"privateUpdate")->isVisible());
        balance["too_small_una"]=600000000;QVERIFY(!OrchardContract::ParseBalance(balance));
    }
    void updateNeverSpendsMoreFeeThanReviewed() {
        readyAfterSwitch(300000000);
        Find<QPushButton>(tab_,"privateUpdate")->click();
        answerNextDialog(true);
        rawReply(last("wallet.orchard.migrationinfo"),updateOffer('1',2,40000,200000000,70000,299930000));
        rawReply(last("wallet.orchard.migrate"),QJsonObject{{"txid",QString(64,'e')},{"admitted",true}});
        answerNextDialog(false);
        rawReply(last("wallet.orchard.migrationinfo"),updateOffer('2',1,30001,99930000,30001,99930000));
        QVERIFY(dialog_.contains("0.00030001"));  // dearer than reviewed: asked again
        QCOMPARE(calls("wallet.orchard.migrate"),1);
        QVERIFY(Find<QPushButton>(tab_,"privateUpdate")->isEnabled());
        // Declining the first review sends nothing either.
        Find<QPushButton>(tab_,"privateUpdate")->click();answerNextDialog(false);
        rawReply(last("wallet.orchard.migrationinfo"),updateOffer('3',1,30000,99930000,30000,99930000));
        QVERIFY(!dialog_.isEmpty());QCOMPARE(calls("wallet.orchard.migrate"),1);
    }
    void updateWaitsForABusyNodeAndStopsForAnotherWallet() {
        readyAfterSwitch(300000000);
        Find<QPushButton>(tab_,"privateUpdate")->click();
        rawReply(last("wallet.orchard.migrationinfo"),QJsonObject{{"error","Wallet is still synchronizing"}});
        QCOMPARE(calls("wallet.orchard.migrationinfo"),1);QTest::qWait(2700);
        QCOMPARE(calls("wallet.orchard.migrationinfo"),2);
        // Any other refusal ends it and is shown.
        rawReply(last("wallet.orchard.migrationinfo"),QJsonObject{{"error","Disk full"}});
        QVERIFY(Find<QLabel>(tab_,"orchardStatus")->text().contains("Disk full"));
        QVERIFY(Find<QPushButton>(tab_,"privateUpdate")->isEnabled());
        // The wallet changes while the review is open: nothing is sent for either.
        Find<QPushButton>(tab_,"privateUpdate")->click();
        const auto asked=last("wallet.orchard.migrationinfo");
        QTimer::singleShot(30,this,[this]{tab_->setWalletScope("bob");});answerNextDialog(true,80);
        rawReply(asked,updateOffer('1',1,40000,200000000,40000,200000000));
        QVERIFY(!dialog_.isEmpty());QCOMPARE(calls("wallet.orchard.migrate"),0);
        QVERIFY(!Find<QPushButton>(tab_,"privateUpdate")->isVisible());
    }
    void sendingAfterTheSwitchReviewsTheNodesFee() {
        readyAfterSwitch(300000000);
        auto* review=Find<QPushButton>(tab_,"orchardReview");auto* hint=Find<QLabel>(tab_,"orchardFormHint");
        auto* to=Find<QLineEdit>(tab_,"orchardRecipient");auto* status=Find<QLabel>(tab_,"orchardStatus");
        fillSend();  // an address from before the switch
        QVERIFY(!review->isEnabled());QVERIFY2(hint->text().contains("new private address"),qPrintable(hint->text()));
        QVERIFY(!Find<QLineEdit>(tab_,"orchardFee")->isEnabled());
        to->setText("rdinsh1qqqqrecipient");Find<QLineEdit>(tab_,"orchardMemo")->setText("hi");
        QTest::qWait(450);QCOMPARE(calls("wallet.orchard.estimatefee"),0);
        QVERIFY2(review->isEnabled(),qPrintable(hint->text()));
        review->click();QVERIFY(!review->isEnabled());
        auto asked=last("wallet.orchard.dineropaymentinfo");
        QCOMPARE(asked.params.value("memo_hex").toString(),QString("6869"));
        // Not enough: says what is possible and what the update adds.
        rawReply(asked,QJsonObject{{"active",true},{"largest_payment_una",120000000}});
        QVERIFY(status->text().contains("1.20000000") && status->text().contains("Update your private coins"));
        QCOMPARE(calls("wallet.orchard.senddinero"),0);
        const QJsonObject offer{{"active",true},{"largest_payment_una",400000000},{"quote",QString(64,'7')},{"fee_una",12345},
            {"change_una",5},{"receiver","rdinsh1qqqqrecipient"},{"amount_una",150000000}};
        auto other=offer;other["receiver"]="rdinsh1qqqqsomebody";
        review->click();rawReply(last("wallet.orchard.dineropaymentinfo"),other);  // not what was asked for
        QCOMPARE(calls("wallet.orchard.senddinero"),0);
        review->click();answerNextDialog(true);rawReply(last("wallet.orchard.dineropaymentinfo"),offer);
        QVERIFY(dialog_.contains("1.50000000") && dialog_.contains("0.00012345") && dialog_.contains("rdinsh1qqqqrecipient"));
        const auto paid=last("wallet.orchard.senddinero");
        QCOMPARE(paid.params.value("quote").toString(),QString(64,'7'));QCOMPARE(paid.params.value("memo_hex").toString(),QString("6869"));
        // The answer is lost. Nothing new can start, and a retry repeats the very same call.
        rawReply(paid,QJsonObject{{"error","Connection reset"}});
        QCOMPARE(Find<QLabel>(tab_,"orchardPaymentState")->text(),QString("Needs retry"));
        QVERIFY(!review->isEnabled() && !Find<QPushButton>(tab_,"privateUpdate")->isEnabled());
        Find<QPushButton>(tab_,"orchardRetry")->click();
        QCOMPARE(calls("wallet.orchard.senddinero"),2);QCOMPARE(last("wallet.orchard.senddinero").params,paid.params);
        rawReply(last("wallet.orchard.senddinero"),QJsonObject{{"txid",QString(64,'9')},{"admitted",true}});
        QVERIFY(Find<QLabel>(tab_,"orchardPaymentState")->text().startsWith("Submitted"));
        QVERIFY(Find<QLineEdit>(tab_,"orchardAmount")->text().isEmpty());
        rawReply(last("wallet.orchard.listoperations"),operationsAfterSwitch({QJsonObject{{"txid",QString(64,'9')},
            {"kind","payment"},{"amount_una",150000000},{"fee_una",12345},{"height",21}}}));
        QCOMPARE(Find<QLabel>(tab_,"orchardPaymentState")->text(),QString("Confirmed"));
        // A quote that no longer holds is not a payment: review it again.
        Find<QComboBox>(tab_,"orchardMode")->setCurrentIndex(2);
        to->setText("rdin1qqqqpublic");Find<QLineEdit>(tab_,"orchardAmount")->setText("1.5");
        review->click();auto out=offer;out["receiver"]="rdin1qqqqpublic";
        answerNextDialog(true);rawReply(last("wallet.orchard.withdrawalinfo"),out);
        rawReply(last("wallet.orchard.withdraw"),QJsonObject{{"error","changed"},{"error_code","quote_changed"}});
        QCOMPARE(Find<QLabel>(tab_,"orchardPaymentState")->text(),QString("Not sent"));
        QVERIFY(!Find<QPushButton>(tab_,"orchardRetry")->isVisible() && review->isEnabled());
    }
    void thePageTellsAboutTheSwitchBeforehand() {
        ready();
        auto* intro=Find<QLabel>(tab_,"orchardIntro");
        const auto says=[&](const QJsonObject& status) {
            QMetaObject::invokeMethod(tab_,"onPoll");
            rawReply(last("orchard.getactivationstatus"),status);
            return intro->text();
        };
        // The node has no height for it: nothing to announce.
        QCOMPARE(says(activationFixture()),QString("Orchard rules are active."));
        const auto text=says(activationBeforeSwitch(20+3*1440));
        for(const auto* part:{"block 4340","in 4320 blocks","3 days","nothing to do now","Update my private coins"})
            QVERIFY2(text.contains(part),qPrintable(part+(" is missing in: "+text)));
        QVERIFY(!Find<QPushButton>(tab_,"privateUpdate")->isVisibleTo(tab_));
        QVERIFY(says(openActivation()).startsWith("Dinero's own shielded pool, built on the open-source Orchard and Halo 2"));
    }
    void theSwitchReplacesTheReceiveAddress() {
        ready();
        QMetaObject::invokeMethod(tab_,"onNewAddress");
        rawReply(last("wallet.orchard.getnewaddress"),QJsonObject{{"account",0},{"revision",5},{"address","rdinorch1qqqqold"}});
        auto* shown=Find<QLineEdit>(tab_,"orchardReceiveAddress");QCOMPARE(shown->text(),QString("rdinorch1qqqqold"));
        openPool();
        QCOMPARE(shown->text(),QString("rdinsh1qqqqmine"));QVERIFY(shown->isVisible());
        // A new address is still taken when it arrives.
        QMetaObject::invokeMethod(tab_,"onNewAddress");
        rawReply(last("wallet.orchard.getnewaddress"),QJsonObject{{"account",0},{"revision",5},{"address","rdinsh1qqqqnext"}});
        QCOMPARE(shown->text(),QString("rdinsh1qqqqnext"));
    }
    void operationsShowWhatMissedTheSwitch() {
        readyAfterSwitch();
        QMetaObject::invokeMethod(tab_,"onPoll");tab_->setTipHeight(21);
        const QJsonObject missed{{"operation_id",QString(64,'b')},{"durable_state","reserved"},{"missed_switch",true},
            {"chain_observation",QJsonValue(QJsonValue::Null)},{"completion_method","wallet.orchard.finishshield"}};
        const QJsonArray made{QJsonObject{{"txid",QString(64,'1')},{"kind","update"},{"amount_una",7},{"fee_una",3},{"height",20}},
            QJsonObject{{"txid",QString(64,'2')},{"kind","withdrawal"},{"amount_una",7},{"fee_una",3},{"height",QJsonValue(QJsonValue::Null)}}};
        const QJsonArray expired{QJsonObject{{"operation_id",QString(64,'c')},{"kind","spend"},{"txid",QJsonValue(QJsonValue::Null)}}};
        rawReply(last("wallet.orchard.listoperations"),operationsAfterSwitch(made,expired,{missed}));
        auto* table=Find<QTableWidget>(tab_,"orchardOperationsTable");QCOMPARE(table->rowCount(),4);
        QVERIFY(table->item(0,1)->text().contains("not sent"));
        QVERIFY(table->item(1,0)->text().contains("Update") && table->item(1,1)->text().contains("20"));
        QVERIFY(table->item(2,1)->text().contains("Waiting"));QVERIFY(table->item(3,1)->text().contains("nothing was sent"));
        table->selectRow(1);QVERIFY(Find<QLabel>(tab_,"orchardOperationDetail")->text().contains(QString(64,'1')));
        // It holds nothing up: public coins can still go in.
        Find<QLineEdit>(tab_,"orchardRecipient")->setText("rdinsh1qqqqmine");Find<QLineEdit>(tab_,"orchardAmount")->setText("1");
        QVERIFY2(Find<QPushButton>(tab_,"orchardReview")->isEnabled(),qPrintable(Find<QLabel>(tab_,"orchardFormHint")->text()));
        // A malformed list is not shown as a shorter one.
        for(const char* broken:{"expired","dinero_transactions"}) {
            auto bad=operationsAfterSwitch(made,expired);bad[broken]=QJsonArray{QJsonObject{{"kind","update"}}};
            QVERIFY(!OrchardContract::ParseOperations(bad));
        }
    }

    void transientOperationsErrorClearsAfterRecovery() {
        ready();
        QMetaObject::invokeMethod(tab_, "onPoll");
        rawReply(last("wallet.orchard.listoperations"),
                 QJsonObject{{"error", "Wallet recovery seed unavailable"}});
        auto* status = Find<QLabel>(tab_, "orchardStatus");
        QCOMPARE(status->text(), QString("Wallet recovery seed unavailable"));
        QVERIFY(status->isVisible());

        QMetaObject::invokeMethod(tab_, "onPoll");
        rawReply(last("wallet.orchard.listoperations"), storedSnapshot());
        QVERIFY(!status->isVisible());
    }


    void structuredEnvelopeKeepsProofProgressAndBindingRefusal() {
        ready();fillSend();confirmNextDialog();Find<QPushButton>(tab_,"orchardReview")->click();
        const auto queue=last("wallet.orchard.queuespend");
        reply(queue,R"({"durable_state":"reserved","proof_queued":true})");
        QMetaObject::invokeMethod(tab_,"onPoll");const auto finish=last("wallet.orchard.finishspend");
        envelopeError(finish,{{"error_code","proof_not_ready"},{"proof_state","running"},{"reservation_retained",true}});
        QCOMPARE(*tab_->paymentState(),OrchardFlow::State::Proving);
        envelopeError(finish,{{"error_code","wallet_binding_mismatch"}});
        QCOMPARE(Find<QLabel>(tab_,"orchardBalance")->text(),QString("Unknown"));
        QVERIFY(!Find<QPushButton>(tab_,"orchardReview")->isEnabled());
        const auto before=sent_.size();QMetaObject::invokeMethod(tab_,"onPoll");QCOMPARE(sent_.size(),before);
    }
    // The page read the wallet every three seconds on whichever tab was
    // showing. Hidden, it reads nothing; shown again, it catches up at once;
    // a payment on its way is followed all the same.
    void hiddenPageReadsNothingUnlessAPaymentIsOnItsWay() {
        ready();
        const auto orchardReads=[&](int from){
            int n=0;for(int i=from;i<sent_.size();++i)if(sent_[i].method.startsWith("wallet.orchard."))++n;return n;};
        tab_->hide();
        int mark=sent_.size();QMetaObject::invokeMethod(tab_,"onPoll");QMetaObject::invokeMethod(tab_,"onPoll");
        QCOMPARE(sent_.size(),mark);

        mark=sent_.size();tab_->show();
        QVERIFY2(orchardReads(mark)>0,"shown again: one refresh without waiting for the tick");

        // A queued payment: its proof is collected by the page's own "finish" call.
        fillSend();confirmNextDialog();Find<QPushButton>(tab_,"orchardReview")->click();
        reply(last("wallet.orchard.queuespend"),R"({"durable_state":"reserved","proof_queued":true})");
        tab_->hide();
        mark=sent_.size();QMetaObject::invokeMethod(tab_,"onPoll");
        bool finishing=false;
        for(int i=mark;i<sent_.size();++i)finishing=finishing||sent_[i].method=="wallet.orchard.finishspend";
        QVERIFY2(finishing,"a hidden page still finishes a payment that is on its way");
    }

    void structuredEnvelopeHistoryAndPreviousWalletRemainScoped() {
        ready();const auto old=last("wallet.orchard.listreceived");
        envelopeError(old,{{"error_code","history_incomplete"}});
        QVERIFY(Find<QLabel>(tab_,"orchardHistoryStatus")->text().contains("History incomplete"));
        tab_->setWalletScope("bob");bind("bob");const auto before=sent_.size();
        envelopeError(old,{{"error_code","wallet_binding_mismatch"}});
        QCOMPARE(sent_.size(),before);
        const auto fresh=last("wallet.orchard.listreceived");
        envelopeError(fresh,{{"error_code","stale_account_revision"}});
        QVERIFY(Find<QLabel>(tab_,"orchardHistoryStatus")->text().contains("History changed"));
    }
    void historyPagesKeepRevisionAndRejectLatePriorPage() {
        ready();const auto first=last("wallet.orchard.listreceived");QCOMPARE(first.params["wallet_binding"].toString(),QString(64,'a'));QVERIFY(!first.params.contains("request_id"));
        rawReply(first,ReceivedPage());auto* table=Find<QTableWidget>(tab_,"orchardHistoryTable");QCOMPARE(table->rowCount(),100);
        QCOMPARE(table->item(0,0)->text(),QString("Incoming"));QCOMPARE(table->item(0,1)->text(),QString("1.00000000"));
        auto* next=Find<QPushButton>(tab_,"orchardHistoryNext");QVERIFY(next->isEnabled());next->click();const auto second=last("wallet.orchard.listreceived");
        QCOMPARE(second.params["offset"].toInt(),100);QCOMPARE(second.params["expected_revision"].toInt(),5);QVERIFY(second.tag!=first.tag);
        rawReply(first,ReceivedPage());QVERIFY(!next->isEnabled());QVERIFY(table->isHidden());
        rawReply(second,ReceivedPage(0,100));QCOMPARE(table->rowCount(),1);QCOMPARE(table->item(0,0)->text(),QString("Change"));QVERIFY(!next->isEnabled());
        auto* previous=Find<QPushButton>(tab_,"orchardHistoryPrevious");QVERIFY(previous->isEnabled());previous->click();const auto back=last("wallet.orchard.listreceived");
        QCOMPARE(back.params["offset"].toInt(),0);QCOMPARE(back.params["expected_revision"].toInt(),5);
        rawReply(back,QJsonObject{{"error","changed"},{"error_code","stale_account_revision"}});
        QCOMPARE(table->rowCount(),0);QVERIFY(Find<QLabel>(tab_,"orchardHistoryStatus")->text().contains("History changed"));
        Find<QPushButton>(tab_,"orchardHistoryRefresh")->click();QVERIFY(!last("wallet.orchard.listreceived").params.contains("expected_revision"));
    }
    void historyWrongWalletAndAccountCannotPopulateTheView() {
        ready();const auto old=last("wallet.orchard.listreceived");tab_->setWalletScope("bob");bind("bob");const auto fresh=last("wallet.orchard.listreceived");
        auto* table=Find<QTableWidget>(tab_,"orchardHistoryTable");rawReply(old,ReceivedPage());QCOMPARE(table->rowCount(),0);
        rawReply(fresh,ReceivedPage(17));QCOMPARE(table->rowCount(),0);QVERIFY(Find<QLabel>(tab_,"orchardHistoryStatus")->text().contains("unavailable"));
        Find<QPushButton>(tab_,"orchardHistoryRefresh")->click();rawReply(last("wallet.orchard.listreceived"),ReceivedPage(0,0,0));
        QVERIFY(Find<QLabel>(tab_,"orchardHistoryStatus")->text().contains("No receipts at this checkpoint"));
    }
    void historyMalformedLateRowOrLegacyGapShowsNoPartialList() {
        ready();auto bad=ReceivedPage();auto rows=bad["received"].toArray();auto late=rows[99].toObject();late["amount_una"]="100000000";rows[99]=late;bad["received"]=rows;
        rawReply(last("wallet.orchard.listreceived"),bad);QCOMPARE(Find<QTableWidget>(tab_,"orchardHistoryTable")->rowCount(),0);
        QVERIFY(Find<QLabel>(tab_,"orchardHistoryStatus")->text().contains("unavailable"));
        Find<QPushButton>(tab_,"orchardHistoryRefresh")->click();rawReply(last("wallet.orchard.listreceived"),QJsonObject{{"error","missing history"},{"error_code","history_incomplete"}});
        QCOMPARE(Find<QTableWidget>(tab_,"orchardHistoryTable")->rowCount(),0);QVERIFY(Find<QLabel>(tab_,"orchardHistoryStatus")->text().contains("History incomplete"));
    }

    void accountDiscoveryPrecedesReadsAndSelectsActualIds() {
        tab_->setWalletScope("alice");tab_->setWalletUnlocked(true);
        rawReply(last("getblockchaininfo"),QJsonObject{{"chain","regtest"}});
        rawReply(last("wallet.orchard.getwalletbinding"),QJsonObject{{"wallet_name","alice"},{"wallet_binding",QString(64,'a')}});
        for(const auto& call:sent_)QVERIFY(call.method!="wallet.orchard.listoperations" && call.method!="wallet.orchard.getbalance");
        const auto catalog=last("wallet.orchard.listaccounts");QCOMPARE(catalog.params.size(),1); // binding only
        rawReply(catalog,accountsFixture({3,17}));
        auto* selector=Find<QComboBox>(tab_,"orchardAccountSelector");QCOMPARE(selector->count(),2);
        QCOMPARE(last("wallet.orchard.listoperations").params["account"].toInt(),3);
        const auto oldBalance=last("wallet.orchard.getbalance");const auto oldOps=last("wallet.orchard.listoperations");const auto generation=tab_->generation();
        selector->setCurrentIndex(1);QCOMPARE(tab_->generation(),generation+1);
        QCOMPARE(last("wallet.orchard.listoperations").params["account"].toInt(),17);
        auto b=balanceFixture();b["account"]=3;rawReply(oldBalance,b);rawReply(oldOps,storedSnapshot());
        QCOMPARE(Find<QLabel>(tab_,"orchardBalance")->text(),QString("Unknown"));
        QVERIFY(!Find<QPushButton>(tab_,"orchardReview")->isEnabled());
        b["account"]=17;rawReply(last("wallet.orchard.getbalance"),b);
        QCOMPARE(Find<QLabel>(tab_,"orchardBalance")->text(),QString("0.00000000 DIN confirmed"));
    }
    void originalOrchardAddressAppearsFromAccountDiscovery() {
        tab_->setWalletScope("Hotel");tab_->setWalletUnlocked(true);
        rawReply(last("getblockchaininfo"),QJsonObject{{"chain","regtest"}});
        rawReply(last("wallet.orchard.getwalletbinding"),QJsonObject{
            {"wallet_name","Hotel"},{"wallet_binding",QString(64,'a')}});
        auto catalog=accountsFixture();
        auto accounts=catalog["accounts"].toArray();
        auto account=accounts[0].toObject();
        account["first_receive_address"]="rdinorch1originalreceiver";
        accounts[0]=account;catalog["accounts"]=accounts;
        rawReply(last("wallet.orchard.listaccounts"),catalog);
        auto* address=Find<QLineEdit>(tab_,"orchardReceiveAddress");
        QCOMPARE(address->text(),QString("rdinorch1originalreceiver"));
        QVERIFY(address->isVisible());
        QCOMPARE(std::count_if(sent_.begin(),sent_.end(),[](const Sent& call) {
            return call.method=="wallet.orchard.getnewaddress";
        }),0);
    }
    void failedAccountDiscoveryNeverEnablesCreationOrUsesOldBalance() {
        ready();rawReply(last("wallet.orchard.listaccounts"),QJsonObject{{"error","catalog missing"}});
        QVERIFY(Find<QPushButton>(tab_,"orchardCreateAccount")->isVisible());
        QVERIFY(!Find<QPushButton>(tab_,"orchardCreateAccount")->isEnabled());
        QVERIFY(!Find<QPushButton>(tab_,"orchardNewAddress")->isEnabled());
        rawReply(last("wallet.orchard.getbalance"),balanceFixture());
        QCOMPARE(Find<QLabel>(tab_,"orchardBalance")->text(),QString("Unknown"));
        const auto count=sent_.size();QMetaObject::invokeMethod(tab_,"onCreateAccount");QCOMPARE(sent_.size(),count);
        const auto catalogCalls=[&] {
            return std::count_if(sent_.begin(),sent_.end(),[](const Sent& call) {
                return call.method=="wallet.orchard.listaccounts";
            });
        };
        const auto catalogCount=catalogCalls();
        QMetaObject::invokeMethod(tab_,"onPoll");
        QCOMPARE(catalogCalls(),catalogCount);
        tab_->setWalletUnlocked(false);tab_->setWalletUnlocked(true);
        QCOMPARE(catalogCalls(),catalogCount+1);
        rawReply(last("wallet.orchard.listaccounts"),accountsFixture({}));
        QVERIFY(Find<QPushButton>(tab_,"orchardCreateAccount")->isEnabled());
        QCOMPARE(Find<QComboBox>(tab_,"orchardAccountSelector")->count(),0);
    }
    void missingSnapshotHistoryKeepsSetupDiscoverableUntilVerified() {
        tab_->setWalletScope("golf");tab_->setWalletUnlocked(true);
        rawReply(last("getblockchaininfo"),QJsonObject{{"chain","regtest"}});
        rawReply(last("wallet.orchard.getwalletbinding"),QJsonObject{
            {"wallet_name","golf"},{"wallet_binding",QString(64,'a')}});
        rawReply(last("orchard.getactivationstatus"),activationFixture());
        auto* setup=Find<QPushButton>(tab_,"orchardCreateAccount");
        QVERIFY(setup->isVisible());QVERIFY(!setup->isEnabled());
        rawReply(last("wallet.orchard.listaccounts"),
            QJsonObject{{"error","Authenticated Orchard replay source unavailable"}});
        QVERIFY(setup->isVisible());QVERIFY(!setup->isEnabled());
        QVERIFY(Find<QLabel>(tab_,"orchardAccountStatus")->text().contains("Waiting for verified Orchard history"));
        QMetaObject::invokeMethod(tab_,"onPoll");
        tab_->setWalletUnlocked(false);tab_->setWalletUnlocked(true);
        rawReply(last("wallet.orchard.listaccounts"),accountsFixture({}));
        QVERIFY(setup->isVisible());QVERIFY(setup->isEnabled());
    }
    void activePaymentCannotBeRetargetedToAnotherAccount() {
        ready();rawReply(last("wallet.orchard.listaccounts"),accountsFixture({0,17}));fillSend();
        confirmNextDialog();Find<QPushButton>(tab_,"orchardReview")->click();
        const auto queued=last("wallet.orchard.queuespend");QCOMPARE(queued.params["account"].toInt(),0);
        auto* selector=Find<QComboBox>(tab_,"orchardAccountSelector");QVERIFY(!selector->isEnabled());
        const auto generation=tab_->generation();const auto count=sent_.size();selector->setCurrentIndex(1);
        QCOMPARE(selector->currentIndex(),0);QCOMPARE(tab_->generation(),generation);QCOMPARE(sent_.size(),count);
        reply(queued,R"({"durable_state":"reserved"})");
        QVERIFY(!selector->isEnabled());
    }
    void noWalletEffectsBeforeBindingAndStaleBindingStopsRequests() {
        tab_->setWalletScope("alice");tab_->setWalletUnlocked(true);
        QCOMPARE(sent_.size(),3); // binding, activation and generation-tagged network reads only
        QCOMPARE(sent_[0].method,QString("wallet.orchard.getwalletbinding"));
        QCOMPARE(sent_[1].method,QString("orchard.getactivationstatus"));
        QCOMPARE(sent_[2].method,QString("getblockchaininfo"));
        QVERIFY(!Find<QPushButton>(tab_,"orchardCreateAccount")->isEnabled());
        bind("alice");
        const auto read=last("wallet.orchard.listoperations");
        QCOMPARE(read.params.value("wallet_binding").toString(),QString(64,'a'));
        reply(read,R"({"error":"Changed","error_code":"wallet_binding_mismatch"})");
        const auto count=sent_.size();QMetaObject::invokeMethod(tab_,"onNewAddress");
        QCOMPARE(sent_.size(),count);
    }
    void walletSwitchDuringReviewDoesNotRetargetPayment() {
        ready();fillSend();
        QTimer::singleShot(100,[this] {
            tab_->setWalletScope("bob");bind("bob");
            if(auto* box=qobject_cast<QMessageBox*>(QApplication::activeModalWidget()))
                for(auto* b:box->buttons())if(box->buttonRole(b)==QMessageBox::AcceptRole){b->click();return;}
        });
        Find<QPushButton>(tab_,"orchardReview")->click();
        for(const auto& s:sent_)QVERIFY(s.method!="wallet.orchard.queuespend");
    }
    void rejectedPaymentRetainsIdentityAndBlocksAnotherPayment() {
        ready();fillSend();confirmNextDialog();Find<QPushButton>(tab_,"orchardReview")->click();
        const auto queue=last("wallet.orchard.queuespend");
        reply(queue,R"({"operation_id":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","durable_state":"signed"})");
        const auto finish=last("wallet.orchard.finishspend");
        reply(finish,R"({"operation_id":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","durable_state":"signed","txid":"ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff","admitted":false})");
        QVERIFY(!Find<QPushButton>(tab_,"orchardReview")->isEnabled());
        QVERIFY(Find<QPushButton>(tab_,"orchardRetry")->isVisible());
        Find<QPushButton>(tab_,"orchardRetry")->click();
        QCOMPARE(last("wallet.orchard.finishspend").params,finish.params);
    }
    void periodicReadsDoNotPileUpWhenRepliesArePending() {
        ready();const auto before=sent_.size();
        tab_->setTipHeight(21);  // a block arrived: read
        const auto first=sent_.size();QVERIFY(first>before);
        tab_->setTipHeight(22);  // another, with the replies still pending
        QCOMPARE(walletReads(first),0);
    }
    // Measured on a v8.2.5 desktop (2026-11-24): the page read the wallet four
    // times every three seconds, each read held the wallet's database lease on
    // the node, and the node's own delivery of new blocks waited behind them,
    // so the Orchard account fell further behind the chain while the page was
    // open. An account's data changes with a block: that is when it is read.
    void theWalletIsReadWhenABlockArrivesNotOnEveryTick() {
        ready();
        rawReply(last("wallet.orchard.getbalance"),balanceFixture());
        rawReply(last("wallet.orchard.listreceived"),ReceivedPage(0,0,0));
        rawReply(last("orchard.getactivationstatus"),activationFixture());
        tab_->setTipHeight(20);
        // Bring every reply in, so nothing is pending and nothing is refused.
        reply(last("wallet.orchard.listoperations"),
              R"({"account":0,"account_revision":5,"account_sequence":3,"captured_source_sequence":3,"account_digest":"cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc","captured_source_digest":"cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc","operations":[]})");
        rawReply(last("wallet.orchard.getbalance"),balanceFixture());
        rawReply(last("orchard.getactivationstatus"),activationFixture());

        // Twenty ticks of the page timer (a minute of the old polling) with no
        // new block: not one read.
        int mark=sent_.size();
        for(int i=0;i<20;++i)QMetaObject::invokeMethod(tab_,"onPoll");
        QCOMPARE(walletReads(mark),0);

        // A block: the account is read once.
        mark=sent_.size();tab_->setTipHeight(21);
        QStringList methods;for(int i=mark;i<sent_.size();++i)methods<<sent_[i].method;
        QVERIFY2(methods.contains("wallet.orchard.getbalance") && methods.contains("wallet.orchard.listoperations"),qPrintable(methods.join(",")));
        QCOMPARE(methods.count("wallet.orchard.getbalance"),1);
        // The same height reported again changes nothing.
        mark=sent_.size();tab_->setTipHeight(21);QMetaObject::invokeMethod(tab_,"onPoll");
        QCOMPARE(walletReads(mark),0);
    }
    // A payment that was submitted is confirmed by a block. It is not asked
    // about on every tick while it waits.
    void aSubmittedPaymentIsFollowedByBlocksNotByTicks() {
        ready();fillSend();confirmNextDialog();Find<QPushButton>(tab_,"orchardReview")->click();
        reply(last("wallet.orchard.queuespend"),R"({"durable_state":"signed"})");
        reply(last("wallet.orchard.finishspend"),R"({"durable_state":"signed","txid":"ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff","admitted":true})");
        QCOMPARE(*tab_->paymentState(),OrchardFlow::State::Submitted);
        tab_->setTipHeight(30);
        // The operations list answers (the payment is in it, unconfirmed), so no read is pending.
        const auto id=last("wallet.orchard.queuespend").params.value("request_id").toString();
        auto listed=storedSnapshot("wallet.orchard.finishspend");auto rows=listed["operations"].toArray();
        auto row=rows[0].toObject();row["operation_id"]=id;rows[0]=row;listed["operations"]=rows;
        rawReply(last("wallet.orchard.listoperations"),listed);
        QCOMPARE(*tab_->paymentState(),OrchardFlow::State::Submitted);
        int mark=sent_.size();
        for(int i=0;i<10;++i)QMetaObject::invokeMethod(tab_,"onPoll");
        QCOMPARE(walletReads(mark),0);
        // The next block is what brings the next read (the balance's reply is in; the others are still pending).
        auto balance=balanceFixture();balance["account_revision"]=6;balance["account_sequence"]=4;balance["captured_source_sequence"]=4;
        rawReply(last("wallet.orchard.getbalance"),balance);
        mark=sent_.size();tab_->setTipHeight(31);
        QVERIFY(walletReads(mark)>0);
    }
    void accountDiscoveryIsNotRepeatedOnEveryPollOrUnchangedUnlock() {
        ready();rawReply(last("wallet.orchard.listaccounts"),accountsFixture());
        const auto catalogCalls=[&] {
            return std::count_if(sent_.begin(),sent_.end(),[](const Sent& call) {
                return call.method=="wallet.orchard.listaccounts";
            });
        };
        const auto before=catalogCalls();
        tab_->setWalletUnlocked(true);
        QMetaObject::invokeMethod(tab_,"onPoll");
        QMetaObject::invokeMethod(tab_,"onPoll");
        QCOMPARE(catalogCalls(),before);
        tab_->setWalletUnlocked(false);tab_->setWalletUnlocked(true);
        QCOMPARE(catalogCalls(),before+1);
    }
    void malformedOperationsDoNotEstablishAnAccount() {
        tab_->setChain("regtest");tab_->setWalletScope("alice");bind("alice");tab_->setWalletUnlocked(true);
        const auto call=last("wallet.orchard.listoperations");
        reply(call,R"({"account":0,"account_revision":5,"account_sequence":3,"captured_source_sequence":3})");
        fillSend();QVERIFY(!Find<QPushButton>(tab_,"orchardReview")->isEnabled());
        QCOMPARE(Find<QTableWidget>(tab_,"orchardOperationsTable")->rowCount(),0);
    }
    void wrongAccountOperationsDoNotEstablishAnAccount() {
        tab_->setChain("regtest");tab_->setWalletScope("alice");bind("alice");tab_->setWalletUnlocked(true);
        const QJsonValue value=QJsonObject{{"account",1},{"account_revision",5},{"account_sequence",3},
            {"captured_source_sequence",3},{"account_digest",QString(64,'c')},
            {"captured_source_digest",QString(64,'c')},{"operations",QJsonArray{}}};
        const auto call=last("wallet.orchard.listoperations");
        QVERIFY(QMetaObject::invokeMethod(tab_,"onRpcResult",Qt::DirectConnection,Q_ARG(QString,call.tag),Q_ARG(QJsonValue,value)));
        fillSend();QVERIFY(!Find<QPushButton>(tab_,"orchardReview")->isEnabled());
    }
    void malformedFinishCannotMarkPaymentSubmitted() {
        ready();fillSend();confirmNextDialog();Find<QPushButton>(tab_,"orchardReview")->click();
        const auto queue=last("wallet.orchard.queuespend");reply(queue,R"({"durable_state":"signed"})");
        const auto finish=last("wallet.orchard.finishspend");
        auto value=paymentFixture(finish,QJsonObject{{"durable_state","signed"},{"txid",QString(64,'f')},{"admitted",true}});
        value["admitted"]="true";rawReply(finish,value);
        QCOMPARE(*tab_->paymentState(),OrchardFlow::State::NeedsRetry);
        QVERIFY(!Find<QLabel>(tab_,"orchardPaymentState")->text().startsWith("Submitted"));
    }
    void invalidActivationCannotEnablePayment() {
        ready();fillSend();QVERIFY(Find<QPushButton>(tab_,"orchardReview")->isEnabled());
        auto x=activationFixture();x["network"]="mainnet";rawReply(last("orchard.getactivationstatus"),x);
        QVERIFY(!Find<QPushButton>(tab_,"orchardReview")->isEnabled());
        rawReply(last("orchard.getactivationstatus"),activationFixture());QVERIFY(Find<QPushButton>(tab_,"orchardReview")->isEnabled());
        x=activationFixture();x.remove("tip_hash");rawReply(last("orchard.getactivationstatus"),x);
        QVERIFY(!Find<QPushButton>(tab_,"orchardReview")->isEnabled());
    }
    void refusedStorageUpgradeWarnsAndDisablesPayment() {
        ready();fillSend();QVERIFY(Find<QPushButton>(tab_,"orchardReview")->isEnabled());
        auto status=activationFixture();status["storage_upgrade_refused"]=true;
        status["storage_upgrade_reason"]="insufficient_disk";
        status["node_supported"]=false;
        status["node_notice"]="This full node cannot follow Orchard activation because its storage upgrade was refused. Free space and restart.";
        rawReply(last("orchard.getactivationstatus"),status);
        QVERIFY(!Find<QPushButton>(tab_,"orchardReview")->isEnabled());
        QVERIFY(Find<QLabel>(tab_,"orchardIntro")->text().contains("storage upgrade was refused"));
        QVERIFY(Find<QLabel>(tab_,"orchardIntro")->text().contains("Free space"));
    }
    // Mainnet pilot, 2026-11-24: the node now answers "ask again" to a read
    // that arrives while it delivers a block (instead of making the read wait
    // 14-23 s). That happens after most blocks, so it must not take the page
    // back to "Waiting for verified Orchard history", pause sending, or clear
    // the history: everything shown stays and the read is repeated shortly.
    void askAgainRefusalKeepsTheAccountOperationsAndBalanceOnScreen() {
        ready();
        auto x=balanceFixture();x["account_revision"]=6;x["confirmed_una"]=qint64(2500000000);x["unreserved_confirmed_una"]=qint64(2500000000);
        rawReply(last("wallet.orchard.getbalance"),x);
        auto* status=Find<QLabel>(tab_,"orchardAccountStatus");
        auto* selector=Find<QComboBox>(tab_,"orchardAccountSelector");
        auto* balance=Find<QLabel>(tab_,"orchardBalance");
        const QString statusBefore=status->text();const int accountsBefore=selector->count();
        QVERIFY(accountsBefore>0);QVERIFY(tab_->knownBalance().has_value());
        const QJsonObject busy{{"error","Authenticated Orchard replay source unavailable"}};
        rawReply(last("wallet.orchard.listaccounts"),busy);
        rawReply(last("wallet.orchard.listoperations"),busy);
        QCOMPARE(status->text(),statusBefore);
        QVERIFY(!status->text().contains("Waiting for verified Orchard history"));
        QCOMPARE(selector->count(),accountsBefore);
        // One refusal after a block is ordinary: the balance stays "confirmed".
        QCOMPARE(balance->text(),QString("25.00000000 DIN confirmed"));
        QMetaObject::invokeMethod(tab_,"onPoll");
        rawReply(last("wallet.orchard.getbalance"),busy);
        QCOMPARE(balance->text(),QString("25.00000000 DIN confirmed"));
        // ...and an answer after it leaves no trace of the refusal.
        QMetaObject::invokeMethod(tab_,"onPoll");
        rawReply(last("wallet.orchard.getbalance"),x);
        QCOMPARE(balance->text(),QString("25.00000000 DIN confirmed"));
        // Refusals that go on past the grace period are said: the figure is
        // kept, with the block it belongs to.
        tab_->setRefusalGraceMs(40);
        QMetaObject::invokeMethod(tab_,"onPoll");
        rawReply(last("wallet.orchard.getbalance"),busy);
        QCOMPARE(balance->text(),QString("25.00000000 DIN confirmed"));
        QTest::qWait(80);
        QMetaObject::invokeMethod(tab_,"onPoll");
        rawReply(last("wallet.orchard.getbalance"),busy);
        QCOMPARE(balance->text(),QString::fromUtf8("25.00000000 DIN at block 20 — updating"));
        // The next answer starts a new grace period.
        QMetaObject::invokeMethod(tab_,"onPoll");
        rawReply(last("wallet.orchard.getbalance"),x);
        QCOMPARE(balance->text(),QString("25.00000000 DIN confirmed"));
        QMetaObject::invokeMethod(tab_,"onPoll");
        rawReply(last("wallet.orchard.getbalance"),busy);
        QCOMPARE(balance->text(),QString("25.00000000 DIN confirmed"));
        QVERIFY(!Find<QLabel>(tab_,"orchardStatus")->text().contains("unavailable",Qt::CaseInsensitive));
        // Policy: only this refusal is "ask again"; other errors are not.
        QVERIFY(OrchardDisplay::askAgainRefusal("Authenticated Orchard replay source unavailable"));
        QVERIFY(!OrchardDisplay::askAgainRefusal("Wallet is locked"));
        // (A page that never had the accounts still says it is waiting:
        // missingSnapshotHistoryKeepsSetupDiscoverableUntilVerified.)
    }
    void wrongAccountAndStaleBalancesChangeNothing() {
        ready();const auto call=last("wallet.orchard.getbalance");auto x=balanceFixture();x["account"]=1;rawReply(call,x);
        QCOMPARE(Find<QLabel>(tab_,"orchardBalance")->text(),QString("Unknown"));
        x=balanceFixture();x["account_revision"]=4;rawReply(call,x);QCOMPARE(Find<QLabel>(tab_,"orchardBalance")->text(),QString("Unknown"));
        x=balanceFixture();x["account_revision"]=6;rawReply(call,x);QCOMPARE(Find<QLabel>(tab_,"orchardBalance")->text(),QString("0.00000000 DIN confirmed"));
        // An older reply arriving late neither replaces nor degrades the newer figure.
        rawReply(call,balanceFixture());QCOMPARE(Find<QLabel>(tab_,"orchardBalance")->text(),QString("0.00000000 DIN confirmed"));
    }
    // Owner, 2026-11-23: after a shield the page showed "25 DIN", then
    // "Unknown" while the wallet caught up with new blocks (a miner's wallet
    // is behind for a moment after every block). A balance that was read is
    // kept and shown with its block; only a balance never read is Unknown.
    void refusedReadKeepsTheLastBalanceWithItsBlock() {
        ready();
        QSignalSpy changed(tab_,&OrchardWidget::balanceChanged);
        auto x=balanceFixture();x["confirmed_una"]=qint64(2500000000);x["unreserved_confirmed_una"]=qint64(2500000000);
        rawReply(last("wallet.orchard.getbalance"),x);
        auto* label=Find<QLabel>(tab_,"orchardBalance");
        QCOMPARE(label->text(),QString("25.00000000 DIN confirmed"));
        QVERIFY(!changed.isEmpty());
        QCOMPARE(changed.last().at(0).toBool(),true);QCOMPARE(changed.last().at(1).toULongLong(),quint64(2500000000));
        QCOMPARE(changed.last().at(2).toBool(),true);QCOMPARE(changed.last().at(3).toULongLong(),quint64(20));

        // The node keeps refusing reads past the grace period.
        tab_->setRefusalGraceMs(0);
        QMetaObject::invokeMethod(tab_,"onPoll");
        rawReply(last("wallet.orchard.getbalance"),QJsonObject{{"error","Orchard replay source unavailable"}});
        QCOMPARE(label->text(),QString::fromUtf8("25.00000000 DIN at block 20 — updating"));
        QVERIFY(label->toolTip().contains("block 20"));
        QCOMPARE(changed.last().at(0).toBool(),true);QCOMPARE(changed.last().at(2).toBool(),false);

        // It answers again, one block later.
        QMetaObject::invokeMethod(tab_,"onPoll");
        x["checkpoint_height"]=21;rawReply(last("wallet.orchard.getbalance"),x);
        QCOMPARE(label->text(),QString("25.00000000 DIN confirmed"));

        // Another wallet: the previous wallet's money is never shown for it.
        tab_->setWalletScope("bob");
        QCOMPARE(label->text(),QString("Unknown"));
        QCOMPARE(changed.last().at(0).toBool(),false);
    }
    // The Wallet page shows the Orchard balance. While it is on screen the
    // balance is read for it although the Orchard page is hidden: that one
    // read, slowly, and nothing else.
    void walletPageGetsTheBalanceWhileThisPageIsHidden() {
        ready();rawReply(last("wallet.orchard.getbalance"),balanceFixture());tab_->hide();
        int mark=sent_.size();QMetaObject::invokeMethod(tab_,"onPoll");
        QCOMPARE(sent_.size(),mark);
        tab_->setBalanceWanted(true);
        QStringList methods;for(int i=mark;i<sent_.size();++i)methods<<sent_[i].method;
        QCOMPARE(methods,QStringList{"wallet.orchard.getbalance"});
        rawReply(last("wallet.orchard.getbalance"),balanceFixture());
        mark=sent_.size();QMetaObject::invokeMethod(tab_,"onPoll");QMetaObject::invokeMethod(tab_,"onPoll");
        QCOMPARE(sent_.size(),mark);  // not again within the slow interval
        tab_->setBalanceWanted(false);
        mark=sent_.size();QMetaObject::invokeMethod(tab_,"onPoll");QCOMPARE(sent_.size(),mark);
    }
    // Owner, 2026-11-23: "when I press Your operations I should be able to
    // see details". Selecting a row shows what the node saved and asks the
    // chain for the transaction.
    void selectingAnOperationShowsItsDetails() {
        ready();
        auto snapshot=storedSnapshot("wallet.orchard.finishshield");
        auto rows=snapshot["operations"].toArray();auto row=rows[0].toObject();
        row["chain_observation"]=QJsonObject{{"height",18},{"outcome","confirmed"},{"block_hash",QString(64,'e')},{"transaction_id",QString(64,'f')}};
        rows[0]=row;snapshot["operations"]=rows;
        rawReply(last("wallet.orchard.listoperations"),snapshot);
        auto* table=Find<QTableWidget>(tab_,"orchardOperationsTable");auto* detail=Find<QLabel>(tab_,"orchardOperationDetail");
        QCOMPARE(table->rowCount(),1);
        QVERIFY(detail->text().contains("Select an operation"));
        table->selectRow(0);
        QVERIFY2(detail->text().contains("Kind: Shield"),qPrintable(detail->text()));
        QVERIFY(detail->text().contains("State: Confirmed in block 18"));
        QVERIFY(detail->text().contains("Operation: "+QString(64,'b')));
        QVERIFY(detail->text().contains("Transaction: "+QString(64,'f')));
        QVERIFY(detail->text().contains("reading"));
        const auto asked=last("gettransaction");
        QCOMPARE(asked.params.value("txid").toString(),QString(64,'f'));

        rawReply(asked,QJsonObject{{"txid",QString(64,'f')},{"status","confirmed"},{"blockheight",18},{"blockhash",QString(64,'e')},
            {"confirmations",3},{"orchard_value_direction","into_orchard"},{"orchard_value_din","25.00000000"},{"fee_din","0.00010000"},
            {"total_input_value_din","100.00155000"},{"input_count",1},{"total_output_value_din","75.00145000"},{"output_count",1},{"size",9360}});
        const QString text=detail->text();
        QVERIFY2(text.contains("Moved into Orchard: 25.00000000 DIN"),qPrintable(text));
        QVERIFY(text.contains("Network fee: 0.00010000 DIN"));
        QVERIFY(text.contains("Confirmations: 3"));
        QVERIFY(text.contains("Block: 18 ("+QString(64,'e')+")"));
        QVERIFY(text.contains("Public coins spent: 100.00155000 DIN (1 coin)"));
        QVERIFY(text.contains("Public coins created: 75.00145000 DIN (1 coin, your change)"));
        QVERIFY2(detail->minimumHeight()>=detail->fontMetrics().lineSpacing()*int(text.count('\n')+1),"every detail line has room");
        // A settled transaction is not asked for again when the list refreshes.
        const int mark=sent_.size();
        QMetaObject::invokeMethod(tab_,"onPoll");rawReply(last("wallet.orchard.listoperations"),snapshot);
        for(int i=mark;i<sent_.size();++i)QVERIFY(sent_[i].method!="gettransaction");
        QVERIFY(detail->text().contains("Moved into Orchard"));
    }
    void operationDetailsSayWhenTheNodeCannotLookTheTransactionUp() {
        ready();rawReply(last("wallet.orchard.listoperations"),storedSnapshot("wallet.orchard.finishspend"));
        Find<QTableWidget>(tab_,"orchardOperationsTable")->selectRow(0);
        auto* detail=Find<QLabel>(tab_,"orchardOperationDetail");
        QVERIFY(detail->text().contains("Kind: Payment from Orchard"));
        QVERIFY(detail->text().contains("State: Signed and sent, not confirmed yet"));
        rawReply(last("gettransaction"),QJsonObject{{"txid",QString(64,'f')},{"error","Transaction not found in blockchain"},{"status","not_found"}});
        QVERIFY2(detail->text().contains("could not find the transaction"),qPrintable(detail->text()));
    }
    void displayWordingAcrossPages() {
        using namespace OrchardDisplay;
        // Wallet page.
        auto w=walletPrivate(true,std::nullopt,0.0,false);
        QCOMPARE(w.orchardText,QString::fromUtf8("Reading…"));QVERIFY(!w.orchardKnown);QCOMPARE(w.countedDin,0.0);QVERIFY(!w.showRetired);
        w=walletPrivate(true,KnownBalance{2500000000ULL,165213,true,true},0.0,false);
        QCOMPARE(w.orchardText,QString("25.00000000 DIN"));QCOMPARE(w.countedDin,25.0);QVERIFY(w.orchardKnown);
        w=walletPrivate(true,KnownBalance{2500000000ULL,165213,true,false},3.5,true);
        QCOMPARE(w.orchardText,QString("25.00000000 DIN (block 165213)"));QCOMPARE(w.countedDin,25.0);
        QVERIFY(w.showRetired);QCOMPARE(w.retiredText,QString("3.50000000 DIN (retired, locked)"));
        w=walletPrivate(false,std::nullopt,0.0,false);QCOMPARE(w.orchardText,QString::fromUtf8("—"));
        QCOMPARE(walletPrivate(true,KnownBalance{123456789012345ULL,1,true,true},0,false).orchardText,QString("1,234,567.89012345 DIN"));
        // History page.
        QCOMPARE(historyFooter(200,200,"All"),QString("Showing the newest 200 transactions. Older ones exist: use Show older."));
        QCOMPARE(historyFooter(1,200,"Shield"),QString("Showing all 1 shield transactions."));
    }
    void wrongAccountAddressDoesNotReplaceReceiveAddress() {
        ready();QMetaObject::invokeMethod(tab_,"onNewAddress");const auto call=last("wallet.orchard.getnewaddress");
        QJsonObject x{{"account",0},{"revision",6},{"address","rdinorch1fixture"}};rawReply(call,x);
        QCOMPARE(Find<QLineEdit>(tab_,"orchardReceiveAddress")->text(),QString("rdinorch1fixture"));
        x["account"]=1;x["revision"]=7;x["address"]="rdinorch1other";rawReply(call,x);
        QCOMPARE(Find<QLineEdit>(tab_,"orchardReceiveAddress")->text(),QString("rdinorch1fixture"));
        x["account"]=0;x["revision"]=5;rawReply(call,x);
        QCOMPARE(Find<QLineEdit>(tab_,"orchardReceiveAddress")->text(),QString("rdinorch1fixture"));
    }
    void connectionChangeRevokesBindingAndDropsPreviousReplies() {
        ready();fillSend();const auto oldBinding=last("wallet.orchard.getwalletbinding"),oldBalance=last("wallet.orchard.getbalance"),oldActivation=last("orchard.getactivationstatus"),oldChain=last("getblockchaininfo");
        const auto count=sent_.size();const auto generation=tab_->generation();
        QVERIFY(QMetaObject::invokeMethod(tab_,"onConnectionContextChanged",Qt::DirectConnection));
        QCOMPARE(tab_->generation(),generation+1);QCOMPARE(sent_.size(),count);
        rawReply(oldBinding,QJsonObject{{"wallet_name","alice"},{"wallet_binding",QString(64,'a')}});
        rawReply(oldBalance,balanceFixture());rawReply(oldActivation,activationFixture());rawReply(oldChain,QJsonObject{{"chain","regtest"}});
        tab_->setWalletUnlocked(true);QMetaObject::invokeMethod(tab_,"onPoll");QMetaObject::invokeMethod(tab_,"onNewAddress");
        QCOMPARE(sent_.size(),count);QCOMPARE(Find<QLabel>(tab_,"orchardBalance")->text(),QString("Unknown"));
        QVERIFY(!Find<QPushButton>(tab_,"orchardReview")->isEnabled());QVERIFY(!Find<QPushButton>(tab_,"orchardNewAddress")->isEnabled());
    }
    // Measured 2026-11-26: every client sends a fixed 0.0001 DIN fee, and a
    // private payment that needs three or more actions is larger than that
    // fee covers at the network minimum. The node (v8.2.7) refuses such a
    // payment before reserving anything and says what fee its size needs.
    // The page must not offer "Retry" (the same fee can never work), must say
    // the minimum in DIN, put it in the fee field for the user to see, and
    // let a new review send it under a NEW request id.
    void feeBelowMinimumShowsTheRequiredFeeAndStartsANewRequest() {
        ready();fillSend();confirmNextDialog();Find<QPushButton>(tab_,"orchardReview")->click();
        const Sent first=last("wallet.orchard.queuespend");
        QCOMPARE(first.params.value("fee_una").toVariant().toULongLong(),quint64(10000));
        const auto count=sent_.size();
        // As the HTTP transport delivers it: a JSON-RPC error whose
        // data.orchard carries the code and the two numbers.
        const QJsonObject refusal{{"error_code","fee_below_minimum"},{"required_fee_una",12466},{"virtual_size",12466}};
        const QJsonValue data=QJsonObject{{"orchard",refusal}};
        QVERIFY(QMetaObject::invokeMethod(tab_,"onRpcErrorDetailed",Qt::DirectConnection,
            Q_ARG(QString,first.tag),Q_ARG(int,-32000),
            Q_ARG(QString,QString("Network fee is below the minimum for this payment's size")),
            Q_ARG(QJsonValue,data)));
        QVERIFY(tab_->paymentState().has_value());
        QCOMPARE(*tab_->paymentState(),OrchardFlow::State::FeeTooLow);
        auto* state=Find<QLabel>(tab_,"orchardPaymentState");auto* detail=Find<QLabel>(tab_,"orchardPaymentDetail");
        QVERIFY(state->text().contains("Fee too low"));
        QVERIFY(detail->text().contains("0.00012466 DIN"));
        QVERIFY(detail->text().contains("Nothing was sent"));
        QVERIFY(!Find<QPushButton>(tab_,"orchardRetry")->isVisible());
        QCOMPARE(Find<QLineEdit>(tab_,"orchardFee")->text(),QString("0.00012466"));
        // Nothing is resent by itself: not on a poll, not on Retry.
        QMetaObject::invokeMethod(tab_,"onPoll");QMetaObject::invokeMethod(tab_,"onRetry");
        for(qsizetype i=count;i<sent_.size();++i)QVERIFY(!sent_[i].method.startsWith("wallet.orchard.queue"));
        // The user reviews again: the dialog shows the new fee, and the
        // request goes out with that fee under a new id.
        auto* review=Find<QPushButton>(tab_,"orchardReview");QVERIFY(review->isEnabled());
        confirmNextDialog();review->click();
        const Sent second=last("wallet.orchard.queuespend");
        QVERIFY(second.tag!=first.tag);
        QCOMPARE(second.params.value("fee_una").toVariant().toULongLong(),quint64(12466));
        QVERIFY(second.params.value("request_id").toString()!=first.params.value("request_id").toString());
        QCOMPARE(second.params.value("payments"),first.params.value("payments"));
    }
    // The same refusal arriving in-band (a result object with "error"), and a
    // refusal that names no usable fee: said plainly, nothing invented.
    void feeBelowMinimumInBandAndWithoutAUsableFigure() {
        ready();fillSend();confirmNextDialog();Find<QPushButton>(tab_,"orchardReview")->click();
        rawReply(last("wallet.orchard.queuespend"),QJsonObject{
            {"error","Network fee is below the minimum for this payment's size"},{"error_code","fee_below_minimum"},
            {"retryable",false},{"required_fee_una",12466},{"virtual_size",12466}});
        QCOMPARE(*tab_->paymentState(),OrchardFlow::State::FeeTooLow);
        QCOMPARE(Find<QLineEdit>(tab_,"orchardFee")->text(),QString("0.00012466"));

        confirmNextDialog();Find<QPushButton>(tab_,"orchardReview")->click();
        const QString typed=Find<QLineEdit>(tab_,"orchardFee")->text();
        for(const QJsonValue bad:{QJsonValue("12466"),QJsonValue(-5),QJsonValue(12466.5),QJsonValue(0),QJsonValue()}) {
            QJsonObject orchard{{"error_code","fee_below_minimum"}};
            if(!bad.isUndefined())orchard["required_fee_una"]=bad;
            const QJsonValue data=QJsonObject{{"orchard",orchard}};
            const QString tag=last("wallet.orchard.queuespend").tag;
            QVERIFY(QMetaObject::invokeMethod(tab_,"onRpcErrorDetailed",Qt::DirectConnection,
                Q_ARG(QString,tag),Q_ARG(int,-32000),
                Q_ARG(QString,QString("Network fee is below the minimum for this payment's size")),
                Q_ARG(QJsonValue,data)));
            QCOMPARE(*tab_->paymentState(),OrchardFlow::State::FeeTooLow);
            QVERIFY(Find<QLabel>(tab_,"orchardPaymentDetail")->text().contains("did not say"));
            QCOMPARE(Find<QLineEdit>(tab_,"orchardFee")->text(),typed);   // the field is not touched
            QVERIFY(!Find<QPushButton>(tab_,"orchardRetry")->isVisible());
            confirmNextDialog();Find<QPushButton>(tab_,"orchardReview")->click();
        }
    }
    // Mainnet desktop, 2026-11-26: a shield was left "Queued" for good (its
    // proof never finished across restarts). The page then refuses every new
    // payment ("check the saved payments before starting another") and had
    // no way to clear the row. A reserved, unsigned request can now be
    // cancelled on the node; nothing was sent for it.
    // The viewing key is asked for only after the user agrees to what it
    // reveals, is shown only from a reply that is this account's key, and
    // leaves the screen when the wallet is locked or changed.
    void theViewingKeyIsShownOnlyAfterAgreeingAndNeverOutlivesTheWallet() {
        ready();
        auto* button=Find<QPushButton>(tab_,"orchardViewingKeyButton");
        auto* field=Find<QLineEdit>(tab_,"orchardViewingKey");
        auto* copy=Find<QPushButton>(tab_,"orchardCopyViewingKey");
        auto* hide=Find<QPushButton>(tab_,"orchardHideViewingKey");
        auto* status=Find<QLabel>(tab_,"orchardStatus");
        const QString key="rdinview1"+QString(150,'q');
        const auto requests=[this]{int n=0;for(const auto& r:sent_)if(r.method=="wallet.orchard.exportviewingkey")++n;return n;};
        QVERIFY(button->isEnabled());QVERIFY(field->isHidden());QVERIFY(copy->isHidden());
        // Declining sends nothing.
        QTimer::singleShot(100,[]{if(auto* box=qobject_cast<QMessageBox*>(QApplication::activeModalWidget()))box->reject();});
        button->click();
        QCOMPARE(requests(),0);QVERIFY(field->isHidden());
        // Agreeing sends exactly the documented request.
        confirmNextDialog();button->click();
        QCOMPARE(requests(),1);
        Sent sent=last("wallet.orchard.exportviewingkey");
        QCOMPARE(sent.params.value("account").toInt(),0);
        QCOMPARE(sent.params.value("reveals_all_payments").toBool(),true);
        QVERIFY(sent.params.value("reveals_all_payments").isBool());
        QCOMPARE(sent.params.value("wallet_binding").toString(),QString(64,'a'));
        QCOMPARE(sent.params.size(),3);
        QVERIFY(!button->isEnabled());                         // one call at a time
        // Replies that are not this account's viewing key show nothing.
        const QList<QJsonObject> wrong{
            {{"account",1},{"can_spend",false},{"viewing_key",key}},                       // another account
            {{"account",0},{"can_spend",true},{"viewing_key",key}},                        // claims it can spend
            {{"account",0},{"viewing_key",key}},                                           // does not say
            {{"account",0},{"can_spend",false},{"viewing_key","rdinorch1"+QString(150,'q')}}, // an address
            {{"account",0},{"can_spend",false},{"viewing_key","dinview1"+QString(150,'q')}},  // another network
            {{"account",0},{"can_spend",false},{"viewing_key","rdinview1"+QString(150,'Q')}}, // not the text form
            {{"account",0},{"can_spend",false},{"viewing_key","rdinview1qq"}},             // too short
            {{"account",0},{"can_spend",false},{"viewing_key",key},{"dinero_viewing_key",key}}, // the old key twice
            {{"account",0},{"can_spend",false},{"viewing_key",key},{"dinero_viewing_key","rdinsh1"+QString(150,'q')}}}; // an address
        for(const auto& reply:wrong) {
            rawReply(sent,reply);
            QVERIFY2(field->isHidden(),QJsonDocument(reply).toJson().constData());QVERIFY(field->text().isEmpty());
            QVERIFY(status->text().contains("No viewing key is shown"));
            QVERIFY(button->isEnabled());
            confirmNextDialog();button->click();sent=last("wallet.orchard.exportviewingkey");
        }
        // The node's refusal is shown, and no key.
        rawReply(sent,QJsonObject{{"error","Wallet is locked"},{"error_code","wallet_locked"}});
        QVERIFY(field->isHidden());QVERIFY(!status->text().isEmpty());QVERIFY(button->isEnabled());
        // The real reply shows the key, with its warning, and it can be copied and hidden.
        confirmNextDialog();button->click();sent=last("wallet.orchard.exportviewingkey");
        rawReply(sent,QJsonObject{{"account",0},{"can_spend",false},{"viewing_key",key}});
        QVERIFY(!field->isHidden());QCOMPARE(field->text(),key);QVERIFY(field->isReadOnly());
        QVERIFY(status->text().contains("every payment"));QVERIFY(status->text().contains("cannot spend"));
        copy->click();QCOMPARE(QApplication::clipboard()->text(),key);
        hide->click();QVERIFY(field->isHidden());QVERIFY(field->text().isEmpty());QVERIFY(hide->isHidden());
        // A late copy of the reply after hiding shows nothing.
        rawReply(sent,QJsonObject{{"account",0},{"can_spend",false},{"viewing_key",key}});
        QVERIFY(field->isHidden());QVERIFY(field->text().isEmpty());
        // With a key for the payments after the switch, both are shown and copied.
        const QString both=key+" rdinshview1"+QString(150,'q');
        confirmNextDialog();button->click();sent=last("wallet.orchard.exportviewingkey");
        rawReply(sent,QJsonObject{{"account",0},{"can_spend",false},{"viewing_key",key},{"dinero_viewing_key",both.section(' ',1)}});
        QCOMPARE(field->text(),both);copy->click();QCOMPARE(QApplication::clipboard()->text(),both);
        // Locking the wallet removes a shown key, and a locked wallet cannot ask.
        confirmNextDialog();button->click();sent=last("wallet.orchard.exportviewingkey");
        rawReply(sent,QJsonObject{{"account",0},{"can_spend",false},{"viewing_key",key}});
        QVERIFY(!field->isHidden());
        tab_->setWalletUnlocked(false);
        QVERIFY(field->isHidden());QVERIFY(field->text().isEmpty());QVERIFY(!button->isEnabled());
        // Changing the wallet removes a shown key; the old wallet's reply is ignored.
        tab_->setWalletUnlocked(true);
        confirmNextDialog();button->click();sent=last("wallet.orchard.exportviewingkey");
        rawReply(sent,QJsonObject{{"account",0},{"can_spend",false},{"viewing_key",key}});
        QVERIFY(!field->isHidden());
        confirmNextDialog();button->click();const Sent pending=last("wallet.orchard.exportviewingkey");
        tab_->setWalletScope("bob");
        QVERIFY(field->isHidden());QVERIFY(field->text().isEmpty());
        rawReply(pending,QJsonObject{{"account",0},{"can_spend",false},{"viewing_key",key}});
        QVERIFY(field->isHidden());QVERIFY(field->text().isEmpty());
    }
    void aReservedRequestCanBeCancelledAndASignedOneCannot() {
        for(const auto& method:QStringList{"wallet.orchard.finishshield","wallet.orchard.finishspend"}) {
            ready();
            auto snapshot=storedSnapshot(method);
            auto rows=snapshot["operations"].toArray();auto row=rows[0].toObject();
            row["durable_state"]="reserved";row.remove("txid");rows[0]=row;snapshot["operations"]=rows;
            rawReply(last("wallet.orchard.listoperations"),snapshot);
            auto* table=Find<QTableWidget>(tab_,"orchardOperationsTable");
            auto* cancel=Find<QPushButton>(tab_,"orchardCancel");
            auto* review=Find<QPushButton>(tab_,"orchardReview");
            QVERIFY(!cancel->isEnabled());                     // nothing selected yet
            fillSend();QVERIFY(!review->isEnabled());           // the saved request blocks a new payment
            table->selectRow(0);QVERIFY(cancel->isEnabled());
            // Declining the confirmation sends nothing.
            auto count=sent_.size();
            QTimer::singleShot(100,[]{if(auto* box=qobject_cast<QMessageBox*>(QApplication::activeModalWidget()))box->reject();});
            cancel->click();
            for(qsizetype i=count;i<sent_.size();++i)QVERIFY(sent_[i].method!="wallet.orchard.cancelreserved");
            // Confirming sends exactly the request the node documents.
            confirmNextDialog();cancel->click();
            const Sent sent=last("wallet.orchard.cancelreserved");
            QCOMPARE(sent.params.value("account").toInt(),0);
            QCOMPARE(sent.params.value("operation_id").toString(),QString(64,'b'));
            QCOMPARE(sent.params.value("wallet_binding").toString(),QString(64,'a'));
            QCOMPARE(sent.params.size(),3);
            QVERIFY(!cancel->isEnabled());                     // one call at a time
            // The node confirms: the page says so and reads the list again.
            count=sent_.size();
            rawReply(sent,QJsonObject{{"account",0},{"operation_id",QString(64,'b')},{"account_revision",6},{"cancelled",true}});
            QVERIFY(Find<QLabel>(tab_,"orchardStatus")->text().contains("cancelled",Qt::CaseInsensitive));
            QVERIFY(Find<QLabel>(tab_,"orchardStatus")->text().contains("Nothing was sent"));
            bool reread=false;for(qsizetype i=count;i<sent_.size();++i)reread=reread||sent_[i].method=="wallet.orchard.listoperations";
            QVERIFY(reread);
            // The list comes back without it: a new payment can be reviewed.
            auto empty=storedSnapshot(method);empty["operations"]=QJsonArray{};empty["account_revision"]=6;
            rawReply(last("wallet.orchard.listoperations"),empty);
            QVERIFY(review->isEnabled());
            cleanup();init();
        }
        // A signed request is not offered for cancelling, and the node's
        // refusals are said in plain words without changing the list.
        ready();rawReply(last("wallet.orchard.listoperations"),storedSnapshot("wallet.orchard.finishspend"));
        auto* table=Find<QTableWidget>(tab_,"orchardOperationsTable");auto* cancel=Find<QPushButton>(tab_,"orchardCancel");
        table->selectRow(0);
        QVERIFY(!cancel->isEnabled());
        QVERIFY(cancel->toolTip().contains("signed"));
    }
    // A signed payment can be cancelled only when the node says it never left
    // this computer; never a shield, never when the node does not say, and
    // the user is told that a copy of the wallet elsewhere may have sent it.
    void aSignedPaymentIsOfferedForCancellingOnlyWhenTheNodeSaysItNeverLeft() {
        const auto snapshot=[&](const QString& method,const QJsonValue& left){
            auto s=storedSnapshot(method);auto rows=s["operations"].toArray();auto row=rows[0].toObject();
            if(!left.isUndefined())row["may_have_left"]=left;rows[0]=row;s["operations"]=rows;return s;
        };
        struct Case { QString method; QJsonValue left; bool offered; };
        for(const Case& c:QList<Case>{
                {"wallet.orchard.finishspend",QJsonValue(false),true},
                {"wallet.orchard.finishspend",QJsonValue(true),false},
                {"wallet.orchard.finishspend",QJsonValue(QJsonValue::Undefined),false},   // an older node does not say
                {"wallet.orchard.finishshield",QJsonValue(false),false}}) {
            ready();rawReply(last("wallet.orchard.listoperations"),snapshot(c.method,c.left));
            auto* table=Find<QTableWidget>(tab_,"orchardOperationsTable");auto* cancel=Find<QPushButton>(tab_,"orchardCancel");
            QCOMPARE(table->rowCount(),1);table->selectRow(0);
            QCOMPARE(cancel->isEnabled(),c.offered);
            cleanup();init();
        }
        // A value that is not yes or no is not a list the page accepts.
        ready();const auto before=Find<QTableWidget>(tab_,"orchardOperationsTable")->rowCount();
        rawReply(last("wallet.orchard.listoperations"),snapshot("wallet.orchard.finishspend",QJsonValue("no")));
        QCOMPARE(Find<QTableWidget>(tab_,"orchardOperationsTable")->rowCount(),before);
        cleanup();init();

        ready();rawReply(last("wallet.orchard.listoperations"),snapshot("wallet.orchard.finishspend",QJsonValue(false)));
        auto* table=Find<QTableWidget>(tab_,"orchardOperationsTable");auto* cancel=Find<QPushButton>(tab_,"orchardCancel");
        table->selectRow(0);QVERIFY(cancel->isEnabled());
        QVERIFY(cancel->toolTip().contains("never sent"));
        // The warning says what the node cannot know; declining sends nothing.
        QString warning;
        QTimer::singleShot(100,[&warning]{if(auto* box=qobject_cast<QMessageBox*>(QApplication::activeModalWidget())){
            warning=box->informativeText();box->reject();}});
        auto count=sent_.size();cancel->click();
        QVERIFY(warning.contains("another device"));QVERIFY(warning.contains("can still go through"));
        for(qsizetype i=count;i<sent_.size();++i)QVERIFY(!sent_[i].method.startsWith("wallet.orchard.cancel"));
        // Agreeing sends the request for signed payments, with the acceptance.
        confirmNextDialog();cancel->click();
        Sent sent=last("wallet.orchard.cancelsigned");
        QCOMPARE(sent.params.value("account").toInt(),0);
        QCOMPARE(sent.params.value("operation_id").toString(),QString(64,'b'));
        QCOMPARE(sent.params.value("may_still_confirm").toBool(),true);QVERIFY(sent.params.value("may_still_confirm").isBool());
        QCOMPARE(sent.params.value("wallet_binding").toString(),QString(64,'a'));
        QCOMPARE(sent.params.size(),4);
        for(qsizetype i=count;i<sent_.size();++i)QVERIFY(sent_[i].method!="wallet.orchard.cancelreserved");
        // The node refuses because it was sent after all: said plainly, list read again.
        count=sent_.size();
        rawReply(sent,QJsonObject{{"error","may have left"},{"error_code","operation_may_have_left"},{"retryable",false}});
        QVERIFY(Find<QLabel>(tab_,"orchardStatus")->text().contains("cannot be cancelled"));
        QVERIFY(Find<QLabel>(tab_,"orchardStatus")->text().contains("Nothing was changed"));
        bool reread=false;for(qsizetype i=count;i<sent_.size();++i)reread=reread||sent_[i].method=="wallet.orchard.listoperations";
        QVERIFY(reread);
        rawReply(last("wallet.orchard.listoperations"),snapshot("wallet.orchard.finishspend",QJsonValue(false)));
        // The node confirms: the page says this computer did not send it.
        table->selectRow(0);QVERIFY(cancel->isEnabled());
        confirmNextDialog();cancel->click();sent=last("wallet.orchard.cancelsigned");
        rawReply(sent,QJsonObject{{"account",0},{"operation_id",QString(64,'b')},{"account_revision",6},{"cancelled",true}});
        QVERIFY(Find<QLabel>(tab_,"orchardStatus")->text().contains("Payment cancelled"));
        QVERIFY(Find<QLabel>(tab_,"orchardStatus")->text().contains("did not send it"));
    }
    void cancelRefusalsAndMismatchedRepliesChangeNothing() {
        const auto reserved=[&]{
            auto snapshot=storedSnapshot("wallet.orchard.finishshield");
            auto rows=snapshot["operations"].toArray();auto row=rows[0].toObject();
            row["durable_state"]="reserved";row.remove("txid");rows[0]=row;snapshot["operations"]=rows;return snapshot;
        };
        const QList<QPair<QJsonObject,QString>> cases{
            {QJsonObject{{"error","Operation is signed"},{"error_code","operation_signed"},{"retryable",false}},"already signed"},
            {QJsonObject{{"error","No such operation"},{"error_code","operation_not_found"},{"retryable",false}},"no longer"},
            {QJsonObject{{"error","Wallet is locked"}},"Wallet is locked"},
            // A success that is not for this request, or does not say cancelled.
            {QJsonObject{{"account",0},{"operation_id",QString(64,'e')},{"account_revision",6},{"cancelled",true}},"not understood"},
            {QJsonObject{{"account",1},{"operation_id",QString(64,'b')},{"account_revision",6},{"cancelled",true}},"not understood"},
            {QJsonObject{{"account",0},{"operation_id",QString(64,'b')},{"account_revision",6},{"cancelled",false}},"not understood"},
            {QJsonObject{{"account",0},{"operation_id",QString(64,'b')},{"account_revision",6}},"not understood"}};
        for(const auto& c:cases) {
            ready();rawReply(last("wallet.orchard.listoperations"),reserved());
            Find<QTableWidget>(tab_,"orchardOperationsTable")->selectRow(0);
            confirmNextDialog();Find<QPushButton>(tab_,"orchardCancel")->click();
            rawReply(last("wallet.orchard.cancelreserved"),c.first);
            const QString said=Find<QLabel>(tab_,"orchardStatus")->text();
            QVERIFY2(said.contains(c.second,Qt::CaseInsensitive),qPrintable(said));
            QVERIFY(!said.contains("Nothing was sent"));
            QCOMPARE(Find<QTableWidget>(tab_,"orchardOperationsTable")->rowCount(),1);   // the row is still shown
            QVERIFY(Find<QPushButton>(tab_,"orchardCancel")->isEnabled() || c.second=="no longer"); // can be tried again
            cleanup();init();
        }
    }
    // The node also checks the fee when it is asked to FINISH a queued
    // request, before signing it (a shield's size is only known then). The
    // request then stays queued on the node: retrying it can never work, so
    // the page says the fee it needs and points at cancelling it. Nothing is
    // resent, and the saved request can be cancelled from the list.
    void feeBelowMinimumAtFinishIsFinalAndPointsAtCancelling() {
        ready();fillSend();confirmNextDialog();Find<QPushButton>(tab_,"orchardReview")->click();
        const Sent queue=last("wallet.orchard.queuespend");
        reply(queue,R"({"durable_state":"reserved","proof_queued":true})");
        QMetaObject::invokeMethod(tab_,"onPoll");
        const Sent finish=last("wallet.orchard.finishspend");
        const QJsonObject refusal{{"error_code","fee_below_minimum"},{"required_fee_una",12466},{"virtual_size",12466}};
        const QJsonValue data=QJsonObject{{"orchard",refusal}};
        QVERIFY(QMetaObject::invokeMethod(tab_,"onRpcErrorDetailed",Qt::DirectConnection,
            Q_ARG(QString,finish.tag),Q_ARG(int,-32000),
            Q_ARG(QString,QString("Network fee is below the minimum for this payment's size")),Q_ARG(QJsonValue,data)));
        QCOMPARE(*tab_->paymentState(),OrchardFlow::State::FeeTooLow);
        const QString said=Find<QLabel>(tab_,"orchardPaymentDetail")->text();
        QVERIFY2(said.contains("0.00012466 DIN"),qPrintable(said));
        QVERIFY2(said.contains("Cancel selected request"),qPrintable(said));
        QVERIFY2(said.contains("Nothing was signed or sent"),qPrintable(said));
        QVERIFY(!said.contains("review the payment again to send it"));   // not the queue-time wording: it is still saved
        QVERIFY(!Find<QPushButton>(tab_,"orchardRetry")->isVisible());
        QCOMPARE(Find<QLineEdit>(tab_,"orchardFee")->text(),QString("0.00012466"));
        // Nothing is resent, by a poll or by Retry.
        const auto count=sent_.size();
        QMetaObject::invokeMethod(tab_,"onPoll");QMetaObject::invokeMethod(tab_,"onRetry");
        for(qsizetype i=count;i<sent_.size();++i)QVERIFY(!sent_[i].method.startsWith("wallet.orchard.finish"));
        // The saved request is still on the node and can be cancelled here.
        auto snapshot=storedSnapshot("wallet.orchard.finishspend");
        auto rows=snapshot["operations"].toArray();auto row=rows[0].toObject();
        row["operation_id"]=queue.params.value("request_id");row["durable_state"]="reserved";row.remove("txid");
        rows[0]=row;snapshot["operations"]=rows;
        rawReply(last("wallet.orchard.listoperations"),snapshot);
        Find<QTableWidget>(tab_,"orchardOperationsTable")->selectRow(0);
        QVERIFY(Find<QPushButton>(tab_,"orchardCancel")->isEnabled());
    }
    // v8.2.8: the page learned the right fee only from a refusal. It now asks
    // the node for it once the recipient and amount have settled, puts it in
    // the fee field unless the user typed their own, and does not let a typed
    // fee below it through. A shield is never priced this way.
    void theFeeIsAskedForBeforeReviewAndUsedUnlessTheUserTypedOne() {
        ready();
        const auto asked=[&]{int n=0;for(const auto& r:sent_)if(r.method=="wallet.orchard.estimatefee")++n;return n;};
        QCOMPARE(asked(),0);
        fillSend();
        auto* fee=Find<QLineEdit>(tab_,"orchardFee");auto* review=Find<QPushButton>(tab_,"orchardReview");
        auto* hint=Find<QLabel>(tab_,"orchardFormHint");
        QCOMPARE(fee->text(),QString("0.0001"));
        QMetaObject::invokeMethod(tab_,"onEstimateDue");
        QCOMPARE(asked(),1);
        const Sent first=last("wallet.orchard.estimatefee");
        QCOMPARE(first.params.size(),4);     // account, payments, outputs and the wallet binding
        QCOMPARE(first.params.value("account").toInt(),0);
        QCOMPARE(first.params.value("wallet_binding").toString(),QString(64,'a'));
        QCOMPARE(first.params.value("outputs").toArray().size(),0);
        const auto pay=first.params.value("payments").toArray();
        QCOMPARE(pay.size(),1);
        QCOMPARE(pay[0].toObject().value("address").toString(),QString("rdinorch1qqqqrecipient"));
        QCOMPARE(pay[0].toObject().value("amount_una").toVariant().toULongLong(),quint64(150000000));
        const QJsonObject answer{{"account",0},{"account_revision",5},{"required_fee_una",12466},{"virtual_size",12466},{"actions",3}};
        rawReply(first,answer);
        QCOMPARE(fee->text(),QString("0.00012466"));
        QVERIFY(review->isEnabled());
        // The same payment is not asked about twice.
        QMetaObject::invokeMethod(tab_,"updateForm");
        QCOMPARE(asked(),1);
        // Review sends the estimated fee.
        confirmNextDialog();review->click();
        QCOMPARE(last("wallet.orchard.queuespend").params.value("fee_una").toVariant().toULongLong(),quint64(12466));
    }
    void aTypedFeeIsKeptButNotBelowWhatTheNodeAskedFor() {
        ready();fillSend();
        auto* fee=Find<QLineEdit>(tab_,"orchardFee");auto* review=Find<QPushButton>(tab_,"orchardReview");
        auto* hint=Find<QLabel>(tab_,"orchardFormHint");
        fee->selectAll();QTest::keyClicks(fee,"0.0005");          // typed by the user
        QMetaObject::invokeMethod(tab_,"onEstimateDue");
        const QJsonObject answer{{"account",0},{"account_revision",5},{"required_fee_una",12466},{"virtual_size",12466},{"actions",3}};
        rawReply(last("wallet.orchard.estimatefee"),answer);
        QCOMPARE(fee->text(),QString("0.0005"));                  // higher than needed: theirs to choose
        QVERIFY(review->isEnabled());
        fee->selectAll();QTest::keyClicks(fee,"0.0001");          // lower than needed
        QVERIFY(!review->isEnabled());
        QVERIFY2(hint->text().contains("0.00012466 DIN"),qPrintable(hint->text()));
        fee->selectAll();QTest::keyClicks(fee,"0.00012466");
        QVERIFY(review->isEnabled());
    }
    void feeEstimateRepliesForAnotherPaymentAndRefusalsAreHandled() {
        ready();fillSend();
        auto* fee=Find<QLineEdit>(tab_,"orchardFee");auto* review=Find<QPushButton>(tab_,"orchardReview");
        auto* hint=Find<QLabel>(tab_,"orchardFormHint");auto* amount=Find<QLineEdit>(tab_,"orchardAmount");
        QMetaObject::invokeMethod(tab_,"onEstimateDue");
        const Sent stale=last("wallet.orchard.estimatefee");
        // The amount changes before the answer arrives: that answer is for
        // another payment and must not touch the form.
        amount->setText("2.5");
        rawReply(stale,QJsonObject{{"account",0},{"account_revision",5},{"required_fee_una",99999},{"virtual_size",99999},{"actions",8}});
        QCOMPARE(fee->text(),QString("0.0001"));
        QVERIFY(review->isEnabled());
        // The node says the account cannot pay it plus the fee.
        QMetaObject::invokeMethod(tab_,"onEstimateDue");
        rawReply(last("wallet.orchard.estimatefee"),QJsonObject{{"error","Insufficient Orchard funds for this payment and its fee"},{"error_code","insufficient_funds"},{"retryable",false}});
        QVERIFY(!review->isEnabled());
        QVERIFY2(hint->text().contains("lower the amount"),qPrintable(hint->text()));
        // A smaller amount is a new payment: asked again, and usable.
        amount->setText("1.5");
        QVERIFY(review->isEnabled());
        // An answer for another account, a malformed one, a node with no fee
        // floor (it answers 0) and a node that does not know the request
        // leave the fee alone and block nothing.
        for(const QJsonValue reply:{QJsonValue(QJsonObject{{"account",7},{"required_fee_una",12466}}),
                                    QJsonValue(QJsonObject{{"account",0},{"required_fee_una",0},{"virtual_size",9309}}),
                                    QJsonValue(QJsonObject{{"account",0},{"required_fee_una","12466"}}),
                                    QJsonValue(QJsonObject{{"error","Method not found"}}),
                                    QJsonValue(QJsonObject{{"error","Authenticated Orchard replay source unavailable"}})}) {
            QMetaObject::invokeMethod(tab_,"onEstimateDue");
            rawReply(last("wallet.orchard.estimatefee"),reply);
            QCOMPARE(fee->text(),QString("0.0001"));
            QVERIFY(review->isEnabled());
        }
        // A shield is not priced this way.
        const auto before=sent_.size();
        Find<QComboBox>(tab_,"orchardMode")->setCurrentIndex(0);
        QMetaObject::invokeMethod(tab_,"onEstimateDue");
        for(qsizetype i=before;i<sent_.size();++i)QVERIFY(sent_[i].method!="wallet.orchard.estimatefee");
    }
    // A shield whose fee is too low for the coins chosen for it is refused by
    // the node when it is queued (nothing reserved), exactly as a payment is.
    // The page shows the minimum, puts it in the fee field and sends it only
    // on a new review, under a new request id.
    void aShieldRefusedForItsFeeShowsTheMinimumAndStartsANewRequest() {
        ready();
        Find<QComboBox>(tab_,"orchardMode")->setCurrentIndex(0);
        Find<QLineEdit>(tab_,"orchardRecipient")->setText("rdinorch1qqqqrecipient");
        Find<QLineEdit>(tab_,"orchardAmount")->setText("1.5");
        auto* review=Find<QPushButton>(tab_,"orchardReview");
        QVERIFY(review->isEnabled());
        confirmNextDialog();review->click();
        const Sent first=last("wallet.orchard.queueshield");
        QCOMPARE(first.params.value("fee_una").toVariant().toULongLong(),quint64(10000));
        const auto count=sent_.size();
        const QJsonObject refusal{{"error_code","fee_below_minimum"},{"required_fee_una",9309},{"virtual_size",9309}};
        QVERIFY(QMetaObject::invokeMethod(tab_,"onRpcErrorDetailed",Qt::DirectConnection,
            Q_ARG(QString,first.tag),Q_ARG(int,-32000),
            Q_ARG(QString,QString("Network fee is below the minimum for this payment's size")),
            Q_ARG(QJsonValue,QJsonValue(QJsonObject{{"orchard",refusal}}))));
        QVERIFY(tab_->paymentState().has_value());
        QCOMPARE(*tab_->paymentState(),OrchardFlow::State::FeeTooLow);
        QVERIFY(Find<QLabel>(tab_,"orchardPaymentDetail")->text().contains("0.00009309 DIN"));
        QVERIFY(Find<QLabel>(tab_,"orchardPaymentDetail")->text().contains("Nothing was sent"));
        QVERIFY(!Find<QPushButton>(tab_,"orchardRetry")->isVisible());
        QCOMPARE(Find<QLineEdit>(tab_,"orchardFee")->text(),QString("0.00009309"));
        QMetaObject::invokeMethod(tab_,"onPoll");QMetaObject::invokeMethod(tab_,"onRetry");
        for(qsizetype i=count;i<sent_.size();++i)QVERIFY(!sent_[i].method.startsWith("wallet.orchard.queue"));
        QVERIFY(review->isEnabled());
        confirmNextDialog();review->click();
        const Sent second=last("wallet.orchard.queueshield");
        QVERIFY(second.tag!=first.tag);
        QCOMPARE(second.params.value("fee_una").toVariant().toULongLong(),quint64(9309));
        QVERIFY(second.params.value("request_id").toString()!=first.params.value("request_id").toString());
        QCOMPARE(second.params.value("payments"),first.params.value("payments"));
    }
    // A request saved by a much older version cannot be finished. The node
    // cancels it and says so; the page shows that as the end of it, with no
    // Retry, and reads the saved requests and the balance again.
    void aRetiredSavedRequestIsShownAsCancelledWithNoRetry() {
        ready();rawReply(last("wallet.orchard.listoperations"),[&]{
            auto s=storedSnapshot("wallet.orchard.finishspend");auto rows=s["operations"].toArray();auto row=rows[0].toObject();
            row["durable_state"]="reserved";row.remove("txid");rows[0]=row;s["operations"]=rows;return s;}());
        auto* table=Find<QTableWidget>(tab_,"orchardOperationsTable");table->selectRow(0);
        auto* resume=Find<QPushButton>(tab_,"orchardResume");QVERIFY(resume->isEnabled());
        confirmNextDialog();resume->click();
        const Sent finish=last("wallet.orchard.finishspend");
        const auto count=sent_.size();
        rawReply(finish,QJsonObject{{"error","retired"},{"error_code","saved_plan_retired"},{"retryable",false},{"cancelled",true}});
        QVERIFY(tab_->paymentState().has_value());
        QCOMPARE(*tab_->paymentState(),OrchardFlow::State::Archived);
        const auto detail=Find<QLabel>(tab_,"orchardPaymentDetail")->text();
        QVERIFY2(detail.contains("older version"),qPrintable(detail));
        QVERIFY(detail.contains("nothing was sent"));QVERIFY(detail.contains("Start the payment again"));
        QVERIFY(!Find<QPushButton>(tab_,"orchardRetry")->isVisible());
        QMetaObject::invokeMethod(tab_,"onRetry");QMetaObject::invokeMethod(tab_,"onPoll");
        for(qsizetype i=count;i<sent_.size();++i)QVERIFY(!sent_[i].method.startsWith("wallet.orchard.finish"));
    }
    void connectionChangeCannotRetargetPendingPayment() {
        ready();fillSend();confirmNextDialog();Find<QPushButton>(tab_,"orchardReview")->click();const auto queue=last("wallet.orchard.queuespend");
        const auto count=sent_.size();QMetaObject::invokeMethod(tab_,"onConnectionContextChanged",Qt::DirectConnection);
        reply(queue,R"({"durable_state":"signed"})");QMetaObject::invokeMethod(tab_,"onRetry");QMetaObject::invokeMethod(tab_,"onPoll");
        QCOMPARE(sent_.size(),count);QVERIFY(tab_->paymentState().has_value());
        QVERIFY(Find<QLabel>(tab_,"orchardPaymentState")->text().contains("Connection changed"));
        QVERIFY(!Find<QPushButton>(tab_,"orchardRetry")->isVisible());
    }
    void reopenedWalletWaitsForDiscoveryAndResumesOnlyById() {
        for(const auto& method:QStringList{"wallet.orchard.finishshield","wallet.orchard.finishspend"}) {
            ready();fillSend();tab_->setWalletScope("alice");bind("alice");tab_->setWalletUnlocked(true);
            QVERIFY(!Find<QPushButton>(tab_,"orchardReview")->isEnabled());
            const auto read=last("wallet.orchard.listoperations");const auto count=walletRequests();
            rawReply(read,storedSnapshot(method));QCOMPARE(walletRequests(),count); // discovery itself never submits
            QVERIFY(!Find<QPushButton>(tab_,"orchardReview")->isEnabled());
            Find<QTableWidget>(tab_,"orchardOperationsTable")->selectRow(0);
            auto* resume=Find<QPushButton>(tab_,"orchardResume");QVERIFY(resume->isEnabled());
            confirmNextDialog();resume->click();const auto finish=last(method);
            QCOMPARE(walletRequests(),count+1);QCOMPARE(finish.params.size(),3);
            QCOMPARE(finish.params.value("account").toInteger(),qint64(0));QCOMPARE(finish.params.value("request_id").toString(),QString(64,'b'));
            QCOMPARE(finish.params.value("wallet_binding").toString(),QString(64,'a'));
            QVERIFY(!finish.params.contains("payments"));QVERIFY(!finish.params.contains("outputs"));QVERIFY(!finish.params.contains("fee_una"));
            QVERIFY(!resume->isEnabled());
        }
    }
    void legacyAndMalformedDiscoveryCannotEnableAnotherPayment() {
        ready();fillSend();const auto read=last("wallet.orchard.listoperations");const auto count=walletRequests();
        rawReply(read,storedSnapshot());Find<QTableWidget>(tab_,"orchardOperationsTable")->selectRow(0);
        QVERIFY(!Find<QPushButton>(tab_,"orchardReview")->isEnabled());QVERIFY(!Find<QPushButton>(tab_,"orchardResume")->isEnabled());
        rawReply(read,storedSnapshot("sendtoaddress"));
        QVERIFY(!Find<QPushButton>(tab_,"orchardReview")->isEnabled());QVERIFY(!Find<QPushButton>(tab_,"orchardResume")->isEnabled());
        QMetaObject::invokeMethod(tab_,"onResumeSelected",Qt::DirectConnection);QCOMPARE(walletRequests(),count);
    }
    void previousWalletDiscoveryCannotOfferResume() {
        ready();const auto old=last("wallet.orchard.listoperations");tab_->setWalletScope("bob");bind("bob");tab_->setWalletUnlocked(true);
        const auto count=sent_.size();rawReply(old,storedSnapshot("wallet.orchard.finishspend"));
        QMetaObject::invokeMethod(tab_,"onResumeSelected",Qt::DirectConnection);
        QCOMPARE(sent_.size(),count);QVERIFY(!Find<QPushButton>(tab_,"orchardResume")->isEnabled());QVERIFY(!tab_->paymentState());
    }
    void everyButtonHasHoverTextAndTheAppLook() {
        for (auto* b : tab_->findChildren<QPushButton*>()) {
            QVERIFY2(!b->toolTip().trimmed().isEmpty(), qPrintable("no hover text on " + b->text()));
            QVERIFY2(b->styleSheet().contains("border-radius: 7px"), qPrintable("not a chrome button: " + b->text()));
        }
    }

    void balanceIsUnknownNeverZero() {
        ready();
        auto* balance = Find<QLabel>(tab_, "orchardBalance");
        QCOMPARE(balance->text(), QString("Unknown"));
        reply(last("wallet.orchard.getbalance"), R"({"error":"Method not found"})");
        QCOMPARE(balance->text(), QString("Unknown"));
        rawReply(last("wallet.orchard.getbalance"),balanceFixture());
        QCOMPARE(balance->text(), QString("0.00000000 DIN confirmed"));  // only a reported zero shows as zero
    }

    void repliesForAPreviousWalletAreIgnored() {
        tab_->setChain("regtest");
        tab_->setWalletScope("alice");
        bind("alice");
        tab_->setWalletUnlocked(true);
        const Sent aliceOps = last("wallet.orchard.listoperations");
        tab_->setWalletScope("bob");
        bind("bob");
        // Bob's authenticated catalog already contains account 0. Its saved
        // operations are still unknown; Alice's late reply cannot satisfy them.
        const QString beforeHint = Find<QLabel>(tab_, "orchardFormHint")->text();
        QVERIFY2(beforeHint.contains("wait for saved-payment discovery"),
                 "Bob's account must await its own saved-payment discovery");
        QVERIFY(!Find<QPushButton>(tab_, "orchardReview")->isEnabled());
        const int requestsBeforeLateReply = sent_.size();
        reply(aliceOps, R"({"account":0,"account_revision":9,"account_sequence":1,"captured_source_sequence":1,"account_digest":"cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc","captured_source_digest":"cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc","operations":[]})");
        QCOMPARE(sent_.size(), requestsBeforeLateReply);
        fillSend();
        QCOMPARE(Find<QLabel>(tab_, "orchardFormHint")->text(), beforeHint);
        QVERIFY2(Find<QLabel>(tab_, "orchardFormHint")->text().contains("wait for saved-payment discovery"),
                 "alice's reply must not mark bob's account as ready");
        QVERIFY(!Find<QPushButton>(tab_, "orchardReview")->isEnabled());
    }

    void aPaymentMovesThroughDistinctStates() {
        ready();
        fillSend();
        QVERIFY(Find<QPushButton>(tab_, "orchardReview")->isEnabled());
        confirmNextDialog();
        Find<QPushButton>(tab_, "orchardReview")->click();
        const Sent queue = last("wallet.orchard.queuespend");
        QCOMPARE(queue.params["expected_revision"].toInt(), 5);
        QCOMPARE(queue.params["payments"].toArray()[0].toObject()["amount_una"].toVariant().toULongLong(), 150000000ULL);
        QVERIFY(!Find<QPushButton>(tab_, "orchardReview")->isEnabled());  // one payment at a time
        reply(queue, R"({"operation_id":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","durable_state":"reserved","proof_queued":true})");
        QCOMPARE(*tab_->paymentState(), OrchardFlow::State::Queued);
        QMetaObject::invokeMethod(tab_, "onPoll");
        reply(last("wallet.orchard.finishspend"), R"({"error":"Proof pending","error_code":"proof_not_ready","proof_state":"running","reservation_retained":true})");
        QCOMPARE(*tab_->paymentState(), OrchardFlow::State::Proving);
        QCOMPARE(Find<QLabel>(tab_, "orchardPaymentState")->text(), QString("Building proof"));
        QMetaObject::invokeMethod(tab_, "onPoll");
        reply(last("wallet.orchard.finishspend"),
              R"({"operation_id":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","durable_state":"signed","txid":"ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff","admitted":true})");
        QCOMPARE(*tab_->paymentState(), OrchardFlow::State::Submitted);
        QVERIFY(Find<QLabel>(tab_, "orchardPaymentState")->text().startsWith("Submitted"));
        QMetaObject::invokeMethod(tab_, "onPoll");
        auto confirmation=J(
              R"({"account":0,"account_revision":6,"account_sequence":4,"captured_source_sequence":4,"account_digest":"cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc","captured_source_digest":"cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc","operations":[
                 {"operation_id":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","durable_state":"signed","txid":"ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff","chain_observation":
                  {"outcome":"confirmed","height":77,"block_hash":"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb","transaction_id":"ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff"}}]})").toObject();
        auto observations=confirmation.value("operations").toArray();
        auto own=observations[0].toObject();own["operation_id"]=queue.params.value("request_id");
        observations[0]=own;confirmation["operations"]=observations;
        rawReply(last("wallet.orchard.listoperations"),confirmation);
        QCOMPARE(*tab_->paymentState(), OrchardFlow::State::Confirmed);
        QVERIFY(Find<QPushButton>(tab_, "orchardReview")->isEnabled());  // next payment allowed
    }

    void aRefusedSubmissionIsShownAsRejectedNotPaid() {
        ready();
        fillSend();
        confirmNextDialog();
        Find<QPushButton>(tab_, "orchardReview")->click();
        reply(last("wallet.orchard.queuespend"), R"({"operation_id":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","durable_state":"signed"})");
        reply(last("wallet.orchard.finishspend"),
              R"({"operation_id":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","durable_state":"signed","txid":"ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff","admitted":false,"already_in_mempool":false,
                 "submission_code":"insufficient-fee","submission_message":"fee too low"})");
        QCOMPARE(*tab_->paymentState(), OrchardFlow::State::Rejected);
        QCOMPARE(Find<QLabel>(tab_, "orchardPaymentState")->text(), QString("Rejected"));
    }

    void retrySendsTheIdenticalRequest() {
        ready();
        fillSend();
        confirmNextDialog();
        Find<QPushButton>(tab_, "orchardReview")->click();
        const Sent first = last("wallet.orchard.queuespend");
        reply(first,R"({"error":"Connection reset"})");  // reply may have been lost
        QCOMPARE(*tab_->paymentState(), OrchardFlow::State::NeedsRetry);
        auto* retry = Find<QPushButton>(tab_, "orchardRetry");
        QVERIFY(retry->isVisible());
        const int before = sent_.size();
        retry->click();
        QCOMPARE(sent_.size(), before + 1);
        const Sent again = last("wallet.orchard.queuespend");
        QCOMPARE(again.params, first.params);  // same id, recipients and fee: never a second payment
    }

    void shotsForReview() {
        const QString dir = qEnvironmentVariable("ORCHARD_TAB_SHOTS");
        if (dir.isEmpty()) QSKIP("set ORCHARD_TAB_SHOTS=<dir> to save pictures");
        tab_->setStyleSheet(appPageStyle());
        tab_->resize(1440, 1000);
        ready();
        auto history=ReceivedPage(0,0,2);auto notes=history["received"].toArray();auto change=notes[1].toObject();change["scope"]="internal";notes[1]=change;history["received"]=notes;
        rawReply(last("wallet.orchard.listreceived"),history);
        reply(last("wallet.orchard.getbalance"), R"({"error":"Method not found"})");
        QVERIFY(tab_->grab().save(dir + "/orchard-ready.png"));
        fillSend();
        confirmNextDialog();
        Find<QPushButton>(tab_, "orchardReview")->click();
        reply(last("wallet.orchard.queuespend"), R"({"operation_id":"a1b2c3d4e5f6a7b8","durable_state":"reserved"})");
        QMetaObject::invokeMethod(tab_, "onPoll");
        reply(last("wallet.orchard.finishspend"), R"({"error":"Proof pending","error_code":"proof_not_ready","proof_state":"running","reservation_retained":true})");
        QApplication::processEvents();
        QVERIFY(tab_->grab().save(dir + "/orchard-proving.png"));

        // A confirmed shield, selected: its details and the kept balance.
        tab_->setWalletScope("alice");bind("alice");tab_->setWalletUnlocked(true);
        auto balance=balanceFixture();balance["confirmed_una"]=qint64(2500000000);balance["unreserved_confirmed_una"]=qint64(2500000000);
        rawReply(last("wallet.orchard.getbalance"),balance);
        auto snapshot=storedSnapshot("wallet.orchard.finishshield");
        auto rows=snapshot["operations"].toArray();auto row=rows[0].toObject();
        row["chain_observation"]=QJsonObject{{"height",18},{"outcome","confirmed"},{"block_hash",QString(64,'e')},{"transaction_id",QString(64,'f')}};
        rows[0]=row;snapshot["operations"]=rows;
        rawReply(last("wallet.orchard.listoperations"),snapshot);
        Find<QTableWidget>(tab_,"orchardOperationsTable")->selectRow(0);
        rawReply(last("gettransaction"),QJsonObject{{"txid",QString(64,'f')},{"status","confirmed"},{"blockheight",18},{"blockhash",QString(64,'e')},
            {"confirmations",280},{"orchard_value_direction","into_orchard"},{"orchard_value_din","25.00000000"},{"fee_din","0.00010000"},
            {"total_input_value_din","100.00155000"},{"input_count",1},{"total_output_value_din","75.00145000"},{"output_count",1},{"size",9360}});
        QMetaObject::invokeMethod(tab_,"onPoll");
        rawReply(last("wallet.orchard.getbalance"),QJsonObject{{"error","Orchard replay source unavailable"}});
        tab_->resize(1440, 1250);
        QApplication::processEvents();
        QVERIFY(tab_->grab().save(dir + "/orchard-operation-detail.png"));
    }

    void noPrivateCovenantsAndNoInventedActivation() {
        ready();
        const QRegularExpression countdown("activat\\w*\\s+(at|in|on)\\s+\\d|countdown|block\\s+\\d+", QRegularExpression::CaseInsensitiveOption);
        for (auto* w : tab_->findChildren<QWidget*>()) {
            QString text;
            if (auto* l = qobject_cast<QLabel*>(w)) text = l->text();
            if (auto* b = qobject_cast<QPushButton*>(w)) text = b->text() + " " + b->toolTip();
            QVERIFY2(!text.contains("covenant", Qt::CaseInsensitive), qPrintable(text));
            QVERIFY2(!countdown.match(text).hasMatch(), qPrintable(text));
        }
    }
};

QTEST_MAIN(OrchardTabTest)
#include "test_orchard_tab.moc"
