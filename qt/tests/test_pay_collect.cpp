#include <QtTest/QtTest>
#include <QGroupBox>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QTabWidget>
#include <QTextEdit>
#include <QSignalSpy>
#include "dpiwidget.h"
#include "rpcclient.h"

// Constructing the widget must never start or clean up daemon processes.
void killStaleDinerodByPort() { qFatal("Unexpected daemon cleanup in pay/collect test"); }

namespace {
QStringList visibleWording(QWidget* root) {
    QStringList out;
    for (auto* g : root->findChildren<QGroupBox*>()) out << g->title();
    for (auto* l : root->findChildren<QLabel*>()) out << l->text();
    for (auto* b : root->findChildren<QPushButton*>()) out << b->text();
    for (auto* e : root->findChildren<QLineEdit*>()) out << e->placeholderText();
    for (auto* e : root->findChildren<QTextEdit*>()) out << e->placeholderText();
    return out;
}
QStringList materialColours(QWidget* root) {
    QStringList hits;
    const QStringList material = {"#4CAF50", "#FF9800", "#2196F3", "#f44336", "#999;", "#999 "};
    QList<QWidget*> all = root->findChildren<QWidget*>();
    all << root;
    for (auto* w : all) {
        QString text = w->styleSheet();
        if (auto* l = qobject_cast<QLabel*>(w)) text += l->text();
        for (const QString& c : material)
            if (text.contains(c, Qt::CaseInsensitive)) hits << w->metaObject()->className() + (": " + c);
    }
    return hits;
}
}  // namespace

class PayCollectTest : public QObject {
    Q_OBJECT
    template <class T>
    static T* named(QWidget& w, const char* name) { return w.findChild<T*>(QString::fromLatin1(name)); }

private Q_SLOTS:
    void noDpiJargon() {
        RpcClient rpc;
        DpiWidget widget(&rpc);
        for (const QString& text : visibleWording(&widget)) {
            QString withoutAppName = text;
            withoutAppName.remove("DineroDPI");
            QVERIFY2(!withoutAppName.contains("DPI"), qPrintable(text));
        }
    }

    void usesTheAppColours() {
        RpcClient rpc;
        DpiWidget widget(&rpc);
        QVERIFY2(materialColours(&widget).isEmpty(), qPrintable(materialColours(&widget).join(", ")));
        // Results and status badges too, not only the idle screen.
        Q_EMIT rpc.rpcResult("dpi.createinvoice", QJsonObject{
            {"invoice", "aW52"}, {"invoice_id", "id1"}, {"destination", "din1pdest"},
            {"amount_din", 50.0}, {"timestamp", double(QDateTime::currentSecsSinceEpoch())},
            {"expiry_seconds", 900}});
        Q_EMIT rpc.rpcResult("dpi.verifypackage", QJsonObject{
            {"tier", "T1"}, {"risk_score", 0.1}, {"txid", "tx1"},
            {"checks", QJsonObject{{"invoice_bound", true}, {"amount_match", true}}}});
        Q_EMIT rpc.rpcResult("dpi.decodeinvoice", QJsonObject{
            {"amount_din", 5.0}, {"destination_address", "din1px"}, {"expired", true}});
        Q_EMIT rpc.rpcResult("dpi.payinvoice", QJsonObject{{"txid", "tx2"}, {"package", "cGtn"}});
        QVERIFY2(materialColours(&widget).isEmpty(), qPrintable(materialColours(&widget).join(", ")));
        for (const QString& text : visibleWording(&widget))
            QVERIFY2(!text.contains(QRegularExpression("\\bT[0-3] —")), qPrintable(text));
    }

    void emptyResultsStayHidden() {
        RpcClient rpc;
        DpiWidget widget(&rpc);
        widget.resize(1440, 1000);
        widget.show();
        QVERIFY(QTest::qWaitForWindowExposed(&widget));
        auto* verifyResult = named<QWidget>(widget, "collectVerifyResult");
        auto* verifyDetails = named<QWidget>(widget, "collectVerifyDetails");
        auto* invoicePlaceholder = named<QLabel>(widget, "collectInvoicePlaceholder");
        auto* pasteLabel = named<QLabel>(widget, "collectPastePrompt");
        QVERIFY(verifyResult && verifyDetails && invoicePlaceholder && pasteLabel);
        QVERIFY(!verifyResult->isVisible());
        QVERIFY(!verifyDetails->isVisible());
        QVERIFY(invoicePlaceholder->isVisible());
        QVERIFY2(pasteLabel->height() <= 2 * pasteLabel->fontMetrics().height() + 16,
                 qPrintable(QString("prompt label is %1 px tall").arg(pasteLabel->height())));

        Q_EMIT rpc.rpcResult("dpi.verifypackage", QJsonObject{{"tier", "T0"}, {"checks", QJsonObject{}}});
        QVERIFY(verifyResult->isVisible());
        QVERIFY(verifyDetails->isVisible());

        auto* tabs = widget.findChild<QTabWidget*>();
        QVERIFY(tabs);
        tabs->setCurrentIndex(1);  // Pay
        auto* proof = named<QGroupBox>(widget, "payPackageGroup");
        QVERIFY(proof);
        QVERIFY(!proof->isVisible());
        Q_EMIT rpc.rpcResult("dpi.payinvoice", QJsonObject{{"txid", "tx2"}, {"package", "cGtn"}});
        QVERIFY(proof->isVisible());
    }

    void buttonsSayWhatIsMissing() {
        RpcClient rpc;
        DpiWidget widget(&rpc);
        widget.show();
        QVERIFY(QTest::qWaitForWindowExposed(&widget));
        auto* create = named<QPushButton>(widget, "collectCreate");
        auto* createHint = named<QLabel>(widget, "collectCreateHint");
        auto* amount = named<QLineEdit>(widget, "collectAmount");
        QVERIFY(create && createHint && amount);
        QVERIFY(!create->isEnabled());
        QVERIFY2(createHint->text().contains("Enter an amount"), qPrintable(createHint->text()));
        amount->setText("50");
        QVERIFY(create->isEnabled());
        QVERIFY(!createHint->isVisible());
        amount->setText("0");
        QVERIFY(!create->isEnabled());
        QVERIFY(createHint->text().contains("more than 0"));

        auto* verify = named<QPushButton>(widget, "collectVerify");
        auto* verifyHint = named<QLabel>(widget, "collectVerifyHint");
        QVERIFY(verify && verifyHint);
        QVERIFY(!verify->isEnabled());
        QVERIFY2(verifyHint->text().contains("Create an invoice first"), qPrintable(verifyHint->text()));

        auto* tabs = widget.findChild<QTabWidget*>();
        tabs->setCurrentIndex(1);
        auto* review = named<QPushButton>(widget, "payReview");
        auto* reviewHint = named<QLabel>(widget, "payReviewHint");
        auto* invoice = named<QTextEdit>(widget, "payInvoiceInput");
        QVERIFY(review && reviewHint && invoice);
        QVERIFY(!review->isEnabled());
        QVERIFY2(reviewHint->text().contains("Paste an invoice"), qPrintable(reviewHint->text()));
        invoice->setPlainText("aW52b2ljZQ==");
        QVERIFY(review->isEnabled());
        QVERIFY(!reviewHint->isVisible());
    }

    void formAndInvoiceShareARow() {
        RpcClient rpc;
        DpiWidget widget(&rpc);
        for (int width : {1100, 1440, 1920}) {
            widget.resize(width, 1000);
            widget.show();
            QVERIFY(QTest::qWaitForWindowExposed(&widget));
            QCoreApplication::processEvents();
            auto* form = named<QWidget>(widget, "collectForm");
            auto* card = named<QWidget>(widget, "collectInvoiceCard");
            QVERIFY(form && card);
            const QRect f(form->mapTo(&widget, QPoint(0, 0)), form->size());
            const QRect c(card->mapTo(&widget, QPoint(0, 0)), card->size());
            QVERIFY2(c.left() > f.right(), "invoice card must sit to the right of the form");
            QCOMPARE(c.top(), f.top());
            const double share = double(f.width()) / double(f.width() + c.width());
            QVERIFY2(share > 0.57 && share < 0.63,
                     qPrintable(QString("form takes %1 of the row at %2 px").arg(share).arg(width)));
        }
    }

    void spareHeightStaysBelowTheContent() {
        RpcClient rpc;
        DpiWidget widget(&rpc);
        widget.resize(1440, 1400);  // much taller than the content
        widget.show();
        QVERIFY(QTest::qWaitForWindowExposed(&widget));
        QCoreApplication::processEvents();
        auto* form = named<QWidget>(widget, "collectForm");
        auto* card = named<QWidget>(widget, "collectInvoiceCard");
        auto* verify = named<QWidget>(widget, "collectVerifyGroup");
        QVERIFY(form && card && verify);
        const int rowHint = qMax(form->sizeHint().height(), card->sizeHint().height());
        QVERIFY2(form->height() <= rowHint + 4,
                 qPrintable(QString("form is %1 px tall, needs %2").arg(form->height()).arg(rowHint)));
        QVERIFY2(verify->height() <= verify->sizeHint().height() + 4,
                 qPrintable(QString("payment check box is %1 px tall, needs %2")
                                .arg(verify->height()).arg(verify->sizeHint().height())));

        widget.findChild<QTabWidget*>()->setCurrentIndex(1);  // Pay
        QCoreApplication::processEvents();
        auto* payForm = named<QWidget>(widget, "payForm");
        auto* payDetails = named<QWidget>(widget, "payDetails");
        QVERIFY(payForm && payDetails);
        const int payHint = qMax(payForm->sizeHint().height(), payDetails->sizeHint().height());
        QVERIFY2(payForm->height() <= payHint + 4,
                 qPrintable(QString("pay form is %1 px tall, needs %2").arg(payForm->height()).arg(payHint)));
    }

    void emptyDetailsShowADash() {
        RpcClient rpc;
        DpiWidget widget(&rpc);
        widget.clearWalletState();  // what MainWindow does when a wallet loads
        const QString dash = QString::fromUtf8("\xE2\x80\x94");
        for (const char* name : {"payDecodedAmount", "payDecodedDestination", "payDecodedMemo", "payDecodedExpiry",
                                 "collectInvoiceId", "collectInvoiceDestination", "collectInvoiceAmount",
                                 "collectInvoiceExpiry"}) {
            auto* label = named<QLabel>(widget, name);
            QVERIFY2(label, name);
            QVERIFY2(label->text() == dash, qPrintable(QString("%1 shows '%2'").arg(name, label->text())));
        }
    }

    void linksAndAddressesContinueInSend() {
        const QString addr = "din1pqqqsyqcyq5rqwzqfpg9scrgwpugpzysnzs23v9ccrydpk8qarc0jqg6t5y8";
        const QString future = QString::number(QDateTime::currentSecsSinceEpoch() + 900);
        RpcClient rpc;
        DpiWidget widget(&rpc);
        widget.show();
        QVERIFY(QTest::qWaitForWindowExposed(&widget));
        widget.findChild<QTabWidget*>()->setCurrentIndex(1);
        auto* input = named<QTextEdit>(widget, "payInvoiceInput");
        auto* review = named<QPushButton>(widget, "payReview");
        auto* reviewHint = named<QLabel>(widget, "payReviewHint");
        auto* pay = named<QPushButton>(widget, "payConfirm");
        auto* note = named<QLabel>(widget, "payPlainNote");
        auto* dest = named<QLabel>(widget, "payDecodedDestination");
        auto* amount = named<QLabel>(widget, "payDecodedAmount");
        auto* memo = named<QLabel>(widget, "payDecodedMemo");
        QVERIFY(input && review && reviewHint && pay && note && dest && amount && memo);
        QSignalSpy handoff(&widget, &DpiWidget::payToAddressRequested);

        // A payment-request link from the phone app.
        input->setPlainText("dinero:" + addr + "?amount=1.5&rid=r-1&exp=" + future + "&desc=Coffee%20beans");
        QVERIFY(review->isEnabled());
        QTest::mouseClick(review, Qt::LeftButton);
        QCOMPARE(dest->text(), addr);
        QVERIFY2(amount->text().contains("1.5"), qPrintable(amount->text()));
        QCOMPARE(memo->text(), QString("Coffee beans"));
        QCOMPARE(pay->text(), QString("Continue in Send"));
        QVERIFY(pay->isEnabled());
        QVERIFY(note->isVisible());
        QTest::mouseClick(pay, Qt::LeftButton);
        QCOMPARE(handoff.count(), 1);
        QCOMPARE(handoff.at(0).at(0).toString(), addr);
        QCOMPARE(handoff.at(0).at(1).toString(), QString("1.5"));
        QVERIFY2(handoff.at(0).at(2).toString().contains("Coffee beans"), qPrintable(handoff.at(0).at(2).toString()));

        // A bare address: the amount is entered in Send.
        input->setPlainText(addr);
        QCOMPARE(pay->text(), QString("Pay this invoice"));
        QVERIFY(!pay->isEnabled());
        QVERIFY(!note->isVisible());
        QTest::mouseClick(review, Qt::LeftButton);
        QVERIFY2(amount->text().contains("Send"), qPrintable(amount->text()));
        QTest::mouseClick(pay, Qt::LeftButton);
        QCOMPARE(handoff.count(), 2);
        QCOMPARE(handoff.at(1).at(1).toString(), QString());

        // Expired links are refused before review, with the reason.
        input->setPlainText("dinero:" + addr + "?amount=1&exp=1000");
        QVERIFY(!review->isEnabled());
        QVERIFY2(reviewHint->text().contains("expired"), qPrintable(reviewHint->text()));

        // Invoices keep the invoice flow (decoded by the node, paid here).
        input->setPlainText("aW52b2ljZSBieXRlcw==");
        QTest::mouseClick(review, Qt::LeftButton);
        QCOMPARE(pay->text(), QString("Pay this invoice"));
        QCOMPARE(handoff.count(), 2);
    }

    void aLargerPaymentWaitsForMoreBlocks() {
        RpcClient rpc;
        DpiWidget widget(&rpc);
        const auto shows = [&widget](const QString& text) {
            for (auto* label : widget.findChildren<QLabel*>())
                if (label->text().contains(text)) return true;
            return false;
        };
        // What the wallet lists: 60 DIN and the fee sent, 10 DIN received.
        const auto blocks = [&rpc](int paid, int collected) {
            Q_EMIT rpc.rpcResult("wallet.listtransactions", QJsonArray{
                QJsonObject{{"txid", "paid"}, {"amount", -60.00000154}, {"confirmations", paid}},
                QJsonObject{{"txid", "collected"}, {"amount", 10.0}, {"confirmations", collected}}});
        };
        Q_EMIT rpc.rpcResult("dpi.payinvoice", QJsonObject{{"txid", "paid"}, {"package", "cGtn"}});
        Q_EMIT rpc.rpcResult("dpi.verifypackage", QJsonObject{{"tier", "T1"}, {"txid", "collected"}, {"checks", QJsonObject{}}});
        QVERIFY(shows("waiting for a block"));
        blocks(2, 0);
        QVERIFY(shows("Confirmed · 2 of 3 confirmations"));
        QVERIFY(shows("waiting for a block"));
        blocks(3, 1);
        QVERIFY(shows("Final · 3 confirmations"));
        QVERIFY(shows("Final · 1 confirmation"));
        QVERIFY(!shows("waiting for a block"));
        // The last block was replaced.
        blocks(2, 0);
        QVERIFY(shows("Confirmed · 2 of 3 confirmations"));
        QVERIFY(shows("waiting for a block"));
        QVERIFY(!shows("Final"));
    }
};
QTEST_MAIN(PayCollectTest)
#include "test_pay_collect.moc"
