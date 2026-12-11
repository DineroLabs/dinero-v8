#include "orchardwidget.h"
#include "rpcclient.h"
#include <QApplication>
#include <QComboBox>
#include <QLabel>
#include <QMessageBox>
#include <QLineEdit>
#include <QPushButton>
#include <QRegularExpression>
#include <QTimer>
#include <iostream>

// Exercise the actual widget, its modal review and its authenticated HTTP client.
int main(int argc, char **argv) {
    const bool withdrawal = argc == 7; // amount, fee, public receiver, private change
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

    auto *button = wallet.findChild<QPushButton *>(withdrawal ? "dineroWithdrawal" : "orchardPrivateMigration");
    auto *accounts = wallet.findChild<QComboBox *>("orchardAccountSelector");
    auto *status = wallet.findChild<QLabel *>("orchardStatus");
    if (!button || !accounts || !status)
        return 4;
    bool requested = false, confirmed = false;
    QTimer watch;
    QObject::connect(&watch, &QTimer::timeout, &app, [&] {
        if (auto *dialog = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
            if (dialog->parentWidget() != &wallet || !dialog->button(QMessageBox::Yes) ||
                !dialog->text().contains(argv[3]) || !dialog->text().contains(argv[4]) ||
                (withdrawal && (!dialog->text().contains(argv[5]) || !dialog->text().contains(argv[6]) ||
                                !dialog->text().contains("public")))) {
                std::cerr << "Unexpected dialog: " << dialog->windowTitle().toStdString() << " / "
                          << dialog->text().toStdString() << " expected " << argv[3] << " and "
                          << argv[4] << std::endl;
                dialog->reject();
                app.exit(5);
                return;
            }
            confirmed = true;
            dialog->button(QMessageBox::Yes)->click();
            return;
        }
        if (withdrawal && !requested && button->isVisible() && accounts->currentData().toInt() == 3) {
            wallet.findChild<QLineEdit *>("dineroWithdrawalAddress")->setText(argv[5]);
            wallet.findChild<QLineEdit *>("dineroWithdrawalAmount")->setText(argv[3]);
        }
        if (!requested && button->isVisible() && button->isEnabled() &&
            accounts->currentData().toInt() == 3) {
            requested = true;
            button->click();
        }
        const auto match = QRegularExpression(withdrawal ? "Withdrawal submitted. Transaction ([0-9a-f]{64})" : "Private migration submitted. Transaction ([0-9a-f]{64})")
                               .match(status->text());
        if (confirmed && match.hasMatch()) {
            std::cout << (withdrawal ? "WITHDREW " : "MIGRATED ") << match.captured(1).toStdString() << std::endl;
            app.quit();
        }
    });
    watch.start(50);
    QTimer::singleShot(120000, &app, [&] {
        std::cerr << "Widget timeout: " << status->text().toStdString() << std::endl;
        app.exit(6);
    });
    return app.exec();
}
