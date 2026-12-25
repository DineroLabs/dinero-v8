#include "orchardwidget.h"
#include "rpcclient.h"
#include <QAbstractButton>
#include <QApplication>
#include <QComboBox>
#include <QLabel>
#include <QMessageBox>
#include <QLineEdit>
#include <QPushButton>
#include <QJsonObject>
#include <QTimer>
#include <iostream>

// Exercise the actual widget, its modal review and its authenticated HTTP client:
// one press of the update button, or one payment to a public address.
int main(int argc, char **argv) {
    const bool withdrawal = argc == 6; // amount, fee, public receiver
    if (argc != 5 && !withdrawal)
        return 2;
    QApplication app(argc, argv);
    RpcClient rpc;
    rpc.setDatadir(QString::fromLocal8Bit(argv[1]));
    rpc.setEndpoint(QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(argv[2])));
    if (!rpc.loadCookie())
        return 3;
    OrchardWidget wallet(&rpc);
    wallet.show();
    wallet.setWalletScope(QStringLiteral("orchard-cycle"));
    wallet.setWalletUnlocked(true);

    auto *button = wallet.findChild<QPushButton *>(withdrawal ? "orchardReview" : "privateUpdate");
    auto *accounts = wallet.findChild<QComboBox *>("orchardAccountSelector");
    auto *status = wallet.findChild<QLabel *>("orchardStatus");
    auto *hint = wallet.findChild<QLabel *>("orchardFormHint");
    auto *payment = wallet.findChild<QLabel *>("orchardPaymentState");
    if (!button || !accounts || !status || !hint || !payment)
        return 4;
    bool requested = false, confirmed = false;
    QString txid;
    QObject::connect(&rpc, &RpcClient::rpcResult, &app, [&](const QString &tag, const QJsonValue &result) {
        if (tag.startsWith(withdrawal ? "orchardtab|pay|" : "orchardtab|update|"))
            txid = result.toObject().value("txid").toString();
    });
    QTimer watch;
    QObject::connect(&watch, &QTimer::timeout, &app, [&] {
        if (auto *dialog = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
            const auto text = dialog->text() + " " + dialog->informativeText();
            QAbstractButton *go = nullptr;
            for (auto *choice : dialog->buttons())
                if (dialog->buttonRole(choice) == QMessageBox::AcceptRole)
                    go = choice;
            if (dialog->parentWidget() != &wallet || !go || !text.contains(argv[3]) || !text.contains(argv[4]) ||
                (withdrawal && !text.contains(argv[5]))) {
                std::cerr << "Unexpected dialog: " << text.toStdString() << " expected " << argv[3] << " and "
                          << argv[4] << std::endl;
                dialog->reject();
                app.exit(5);
                return;
            }
            confirmed = true;
            go->click();
            return;
        }
        if (!requested && accounts->currentData().toInt() == 3) {
            if (withdrawal) {
                wallet.findChild<QComboBox *>("orchardMode")->setCurrentIndex(2);
                wallet.findChild<QLineEdit *>("orchardRecipient")->setText(argv[5]);
                wallet.findChild<QLineEdit *>("orchardAmount")->setText(argv[3]);
            }
            if (button->isVisible() && button->isEnabled()) {
                requested = true;
                button->click();
            }
        }
        const bool done = withdrawal ? payment->text().startsWith("Submitted")
                                     : status->text().startsWith("Your private coins are updated");
        if (confirmed && done && txid.size() == 64) {
            std::cout << (withdrawal ? "WITHDREW " : "MIGRATED ") << txid.toStdString() << std::endl;
            app.quit();
        }
    });
    watch.start(50);
    QTimer::singleShot(120000, &app, [&] {
        std::cerr << "Widget timeout: " << status->text().toStdString() << " / " << hint->text().toStdString()
                  << " / " << payment->text().toStdString() << std::endl;
        app.exit(6);
    });
    return app.exec();
}
