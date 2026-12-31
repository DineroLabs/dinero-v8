// Copyright (c) 2026 The Dinero Developers
// Distributed under the MIT software license, see the accompanying file COPYING.
#include <QtTest/QtTest>
#include <QTcpServer>
#include <QTemporaryDir>
#include <QSettings>
#include <QScopeGuard>
#include <QTranslator>
#include <QComboBox>
#include <QScrollArea>
#include <QDialogButtonBox>
#include <QScrollBar>
#include <QTextEdit>
#include <QPlainTextEdit>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenuBar>
#include <QPushButton>
#include <QTabWidget>
#include <QTabBar>
#include <QTimer>
#include <memory>
#include <QTableWidget>
#include "mainwindow.h"
#include "changeaddressmanager.h"
#include "rpcclient.h"
#include "desktopshell.h"
#include "i18n.h"
#include "miningcinema.h"
#include "desktopstyle.h"

void killStaleDinerodByPort(){qFatal("Unexpected daemon cleanup in desktop test");}

class DesktopShellTest : public QObject {
    Q_OBJECT
    QTemporaryDir folder;
    QTcpServer endpoint;
    std::unique_ptr<MainWindow> window;
    QString shots;
    template<typename T> T* item(const QString& name) {
        auto* w=window->findChild<T*>(name);
        if(!w)qFatal("Missing control %s",qPrintable(name));
        return w;
    }
    void click(const QString& name) {
        auto* b=item<QPushButton>(name);
        QVERIFY2(b->isEnabled(),qPrintable(name));
        b->click();
        QCoreApplication::processEvents();
    }
    void capture(const QString& name,QWidget* widget=nullptr){
        if(shots.isEmpty())return;
        QCoreApplication::processEvents();
        auto* w=widget?widget:window.get();
        QVERIFY(w->grab().save(shots+"/"+name+".png"));
    }
private Q_SLOTS:
    void initTestCase(){
        QVERIFY(folder.isValid());
        QVERIFY(endpoint.listen(QHostAddress::LocalHost));
        const auto url=QString("http://127.0.0.1:%1/").arg(endpoint.serverPort());
        qputenv("DINERO_RPC_URL",url.toUtf8());
        QCoreApplication::setOrganizationName("DineroDesktopTest");
        QCoreApplication::setApplicationName("IsolatedDesktop");
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat,QSettings::UserScope,folder.path());
        QSettings().setValue("updates/check_enabled",false);
        shots=qEnvironmentVariable("DINERO_DESKTOP_SHOTS");
        if(!shots.isEmpty())QVERIFY(QDir().mkpath(shots));
        window=std::make_unique<MainWindow>(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        window->rpc_->setDatadir(folder.path());
        window->rpc_->setEndpoint(QUrl(url));
        window->resize(1450,940);
        window->show();
        QTest::qWait(60);
    }
    void transparentDineroIcons(){
        for (const char* path : {":/wallet-icons/dinero-small.png", ":/wallet-icons/dinero.png",
                                 ":/wallet-icons/dinero-large.png"}) {
            const QImage icon(path);
            QVERIFY(!icon.isNull());
            QCOMPARE(icon.width(), icon.height());
            const auto center = [&](int x) {
                return icon.pixelColor(icon.width() * x / 1000, icon.height() / 2);
            };
            QCOMPARE(icon.pixelColor(0, 0).alpha(), 0);
            for (int x : {260, 400, 530, 740})
                QCOMPARE(center(x).rgb(), QColor("#ff993d").rgb());
            for (int x : {340, 460, 600})
                QCOMPARE(center(x).alpha(), 0);
        }
    }
    void headerNavigation(){
        auto* bar=item<QFrame>("desktopBar");
        auto* title=bar->findChild<QLabel*>("desktopTitle");
        auto* sidebar=item<QPushButton>("desktopSidebar");
        auto* picker=item<QComboBox>("desktopPagePicker");
        auto* rail=item<QScrollArea>("desktopNavigation");
        auto* notices=item<QPushButton>("desktopNotices");
        auto* privacy=item<QPushButton>("desktopPrivacy");
        QVERIFY(!bar->findChild<QLabel*>("desktopBrand"));
        QVERIFY(title && title->isVisible());
        QVERIFY(bar->height() <= 36);
        QVERIFY(sidebar->text().isEmpty() && !sidebar->icon().isNull());
        QCOMPARE(sidebar->accessibleName(), "Collapse navigation");
        QCOMPARE(sidebar->toolTip(), sidebar->accessibleName());
        click("desktopNav_Mining");
        QCOMPARE(title->text(), "Mining");
        const auto pageIcon = [title] {
            return title->grab(QRect(0, (title->height()-22)/2, 22, 22)).toImage();
        };
        const auto miningIcon = pageIcon();
        click("desktopNav_Wallet");
        QCOMPARE(title->text(), "Wallet");
        const auto walletIcon = pageIcon();
        QVERIFY(miningIcon != walletIcon);
        click("desktopNav_Receive");
        QVERIFY(pageIcon() != walletIcon && pageIcon() != miningIcon);
        click("desktopNav_Overview");
        const auto overviewIcon = pageIcon();
        click("desktopNav_Send");
        QCOMPARE(title->text(), "Send");
        QVERIFY(pageIcon() != overviewIcon);
        click("desktopNav_Mining");
        QCOMPARE(pageIcon(), miningIcon);
        const auto collapse=sidebar->icon().pixmap(24).toImage();
        click("desktopSidebar");
        QVERIFY(!rail->isVisible() && picker->isVisible() && !title->isVisible());
        QCOMPARE(picker->currentData().toString(), "Mining");
        QCOMPARE(picker->toolTip(), picker->currentText());
        QCOMPARE(picker->currentData(Qt::DecorationRole).value<QIcon>().cacheKey(),
                 window->mainTabs_->tabIcon(window->mainTabs_->currentIndex()).cacheKey());
        QCOMPARE(sidebar->accessibleName(), "Expand navigation");
        QVERIFY(sidebar->icon().pixmap(24).toImage()!=collapse);
        click("desktopSidebar");
        QVERIFY(rail->isVisible() && !picker->isVisible() && title->isVisible());
        QVERIFY(!privacy->icon().isNull());
        QVERIFY(!notices->icon().isNull());
        QVERIFY(notices->text().isEmpty());
        window->desktop_->notify("Test event");
        QCOMPARE(notices->text(), "1");
        QCOMPARE(notices->accessibleName(), "Notices (1)");
        QCOMPARE(notices->toolTip(), notices->accessibleName());
        click("desktopNotices");
        QVERIFY(notices->text().isEmpty());
        QCOMPARE(notices->accessibleName(), "Notices");
        QListWidget* history=nullptr;
        const auto dialogs=window->findChildren<QDialog*>();
        for(auto* dialog:dialogs)
            if(dialog->windowTitle()=="Notification history")history=dialog->findChild<QListWidget*>();
        QVERIFY(history && history->isVisible());
        QVERIFY(history->item(0) && history->item(0)->text().endsWith("Test event"));
        history->window()->close();
        auto* identity=item<QLabel>("desktopWalletIdentity");
        const auto wallet=window->currentWalletName_;
        window->currentWalletName_=QString(350, 'w') + " & November";
        window->desktop_->refreshed();
        QCoreApplication::processEvents();
        QCOMPARE(identity->text(),window->currentWalletName_);
        QCOMPARE(identity->toolTip(),window->currentWalletName_);
        QVERIFY(identity->geometry().right()<notices->geometry().left());
        QVERIFY(privacy->geometry().right()<bar->width());
        window->desktop_->walletChanged();
        QVERIFY(identity->text().isEmpty() && identity->toolTip().isEmpty());
        window->currentWalletName_=wallet;
        window->desktop_->refreshed();
        click("desktopNav_Overview");
    }
    void miningWordmark(){
        auto* brand=item<QLabel>("miningBrand");
        QCOMPARE(brand->text(), QStringLiteral("DINERO"));
        QCOMPARE(brand->accessibleName(), QStringLiteral("Dinero"));
        QVERIFY(!brand->isVisible());
        auto* theme=item<QComboBox>("desktopTheme");
        const int before=theme->currentIndex();
        for(const QString& mode : {QStringLiteral("graphite"), QStringLiteral("light")}){
            theme->setCurrentIndex(theme->findData(mode));
            QCoreApplication::processEvents();
            const QImage image=brand->grab().toImage();
            QVERIFY(!image.isNull());
            const QColor color("#ff993d");
            const auto background=image.pixelColor(0,image.height()/2);
            // A transparent pixel can still hold the orange RGB values at
            // fractional scale. Compare the visible, premultiplied colors.
            auto distance=[](QColor a,QColor b){
                const auto p=qPremultiply(a.rgba()), q=qPremultiply(b.rgba());
                return qAbs(qRed(p)-qRed(q)) + qAbs(qGreen(p)-qGreen(q)) +
                       qAbs(qBlue(p)-qBlue(q)) + qAbs(qAlpha(p)-qAlpha(q));
            };
            QVERIFY(distance(color,background)>150);
            // Sample across the 22 px mark, including the gap after the D stem.
            const auto ink=[&](qreal logicalX){
                const auto pixel=image.pixelColor(qFloor(logicalX*image.devicePixelRatio()),image.height()/2);
                return distance(pixel,color)<distance(pixel,background);
            };
            QVERIFY(ink(5.7));
            QVERIFY(!ink(7.5));
            QVERIFY(ink(8.9));
            QVERIFY(!ink(10.1));
            QVERIFY(ink(11.5));
            QVERIFY(!ink(13.6));
            QVERIFY(ink(16.3));
            capture("wordmark-"+mode,brand);
        }
        theme->setCurrentIndex(before);
    }
    void explorerIcon(){
        auto* picker=item<QComboBox>("desktopPagePicker");
        const auto explorer=item<QPushButton>("desktopNav_explorer")->icon().pixmap(32).toImage();
        const auto utxos=item<QPushButton>("desktopNav_UTXOs")->icon().pixmap(32).toImage();
        QVERIFY(!explorer.isNull());
        QVERIFY(!utxos.isNull());
        QVERIFY(explorer!=utxos);
        QCOMPARE(picker->itemIcon(picker->findData("explorer")).pixmap(32).toImage(),explorer);
        QCOMPARE(window->explorerWindow_->windowIcon().pixmap(32).toImage(),explorer);
    }
    void navigation(){
        auto* rail=item<QScrollArea>("desktopNavigation");
        auto* pick=item<QComboBox>("desktopPagePicker");
        QVERIFY(rail->isVisible());
        QVERIFY(!pick->isVisible());
        QVERIFY(!item<QLabel>("desktopAmount")->text().contains("0.00"));
        for(int i=0;i<window->mainTabs_->count();++i){
            if(!window->mainTabs_->isTabVisible(i))continue;
            auto* page=window->mainTabs_->widget(i);
            auto name=page->property("dineroMainTabKey").toString();
            if(name.isEmpty())name=window->mainTabs_->tabBar()->tabData(i).toString();
            if(name.isEmpty())name=window->mainTabs_->tabText(i);
            QVERIFY2(pick->findData(name)>=0,qPrintable(name));
            click("desktopNav_"+name);
            QCOMPARE(window->mainTabs_->currentIndex(),i);
            QCOMPARE(item<QLabel>("desktopTitle")->text(),pick->currentText());
            const auto icon=window->mainTabs_->tabIcon(i);
            QVERIFY2(!icon.isNull(),qPrintable(name));
            QCOMPARE(icon.cacheKey(),item<QPushButton>("desktopNav_"+name)->icon().cacheKey());
            QCOMPARE(icon.cacheKey(),pick->itemIcon(pick->currentIndex()).cacheKey());
            capture(name.replace('/','-'));
        }
        QVERIFY(pick->findData("Template")<0);
        click("desktopNav_Overview");
        click("desktopSend");
        QCOMPARE(pick->currentData().toString(),"Send");
        window->resize(980,700);
        QTRY_VERIFY(pick->isVisible()&&!rail->isVisible());
        Q_EMIT pick->activated(pick->findData("Receive"));
        QCOMPARE(pick->currentData().toString(),"Receive");
        QVERIFY(!item<QLabel>("desktopTitle")->isVisible());
        capture("compact");
        window->resize(1450,940);
    }
    void sidebarYieldsToWidePages(){
        auto* tabs=window->mainTabs_;
        auto* rail=item<QScrollArea>("desktopNavigation");
        auto* picker=item<QComboBox>("desktopPagePicker");
        const int prior=tabs->minimumWidth();
        const auto restore=qScopeGuard([&]{tabs->setMinimumWidth(prior);window->resize(1450,940);});
        // Simulate a page with wide font metrics on a small display. The page
        // fits at 1000 px on its own, but not alongside the navigation rail.
        tabs->setMinimumWidth(910);
        window->resize(1450,940);
        QCoreApplication::processEvents();
        QVERIFY(rail->isVisible());
        QVERIFY(window->minimumSizeHint().width()<=1000);
        window->resize(1000,900);
        QCoreApplication::processEvents();
        QCOMPARE(window->width(),1000);
        QVERIFY(picker->isVisible() && !rail->isVisible());
        QVERIFY(tabs->width()>=910);
        window->resize(1450,940);
        QCoreApplication::processEvents();
        QVERIFY(rail->isVisible() && !picker->isVisible());
    }
    void miningAndPrivacy(){
        click("desktopNav_Mining");
        auto* slot=item<QScrollArea>("miningScrollArea");
        auto* original=slot->widget();
        click("desktopDetach");
        auto* dialog=item<QDialog>("desktopMiningWindow");
        QVERIFY(dialog->isVisible());
        QVERIFY(dialog->isAncestorOf(original));
        click("desktopPrivacy");
        auto* curtain=dialog->findChild<QWidget*>("desktopPrivacyCover");
        QVERIFY(curtain&&curtain->isVisible());
        QCOMPARE(curtain->size(),dialog->size());
        QDialog later(window.get());
        later.show();
        QVERIFY(later.findChild<QWidget*>("desktopPrivacyCover"));
        capture("privacy");
        click("desktopReveal");
        QVERIFY(!window->desktop_->covered());
        later.close();
        dialog->close();
        QCOMPARE(slot->widget(),original);
        QVERIFY(!window->isMiningLocal());
        click("desktopNav_node");
        auto* panel=item<QWidget>("desktopNode");
        QVERIFY(panel->isWindow()&&panel->isVisible());
        capture("node",panel);
        panel->close();
        click("desktopNav_explorer");
        auto* lookups=item<QComboBox>("desktopLookups");
        window->edtBlockHash_->setText("invalid");
        window->onRefreshBlocks();
        QCOMPARE(lookups->count(),0);
        window->edtBlockHash_->setText("400");
        window->onRefreshBlocks();
        window->onRefreshBlocks();
        QCOMPARE(lookups->count(),1);
        capture("explorer",window->explorerWindow_);
        window->explorerWindow_->hide();
    }
    void immersiveMonitoring(){
        click("desktopNav_Mining");
        auto* mode=item<QComboBox>("miningDisplayMode");
        auto* cinema=window->miningCinema_;
        mode->setCurrentIndex(1);
        QTRY_VERIFY(cinema->isVisible());
        capture("mining-immersive-idle");
        const auto sample=[cinema] {
            MiningCinema::Readings data;
            data.running=true;
            data.source="SOLO  /  OFFLINE DEMO";
            data.height=123456;
            data.sessionSeconds=4528;
            data.hashesPerSecond=42850000;
            cinema->setReadings(data);
            cinema->present(1000);
        };
        // Exercise the animation timer using only the UI flag. There is
        // no running miner, wallet or RPC server in this fixture.
        window->isMining_=true;
        window->setMiningOutputCinematicEnabled(true);
        click("desktopDetach");
        auto* dialog=item<QDialog>("desktopMiningWindow");
        click("desktopNav_Overview");
        QVERIFY(window->miningCinematicTimer_->isActive());
        click("desktopPrivacy");
        QVERIFY(!window->miningCinematicTimer_->isActive());
        click("desktopReveal");
        QTRY_VERIFY(window->miningCinematicTimer_->isActive());
        click("desktopFullScreen");
        QTRY_VERIFY(dialog->isFullScreen());
        QVERIFY(cinema->isVisible());
        // Freeze the real clock before supplying explicit render times.
        window->isMining_=false;
        window->setMiningOutputCinematicEnabled(false);
        QCoreApplication::processEvents();
        sample();
        capture("mining-immersive",dialog);
        cinema->candidate(1000,123456);
        cinema->present(2200);
        capture("mining-discovery",dialog);
        // Sample the fully expanded mark in the real discovery frame. The D
        // spine, two currency strokes and right curve make four orange bands.
        const auto frame = cinema->grab().toImage();
        const auto orange = QColor("#ff993d").rgb();
        int mostBands = 0;
        for (int y = 0; y < frame.height(); ++y) {
            bool inside = false;
            int bands = 0;
            for (int x = frame.width()*3/8; x < frame.width()*5/8; ++x) {
                const bool painted = frame.pixel(x, y) == orange;
                if (painted && !inside) ++bands;
                inside = painted;
            }
            mostBands = qMax(mostBands, bands);
        }
        QCOMPARE(mostBands, 4);
        QVERIFY(cinema->celebrating());
        QVERIFY(!window->minerCtrl_->running());
        dialog->close();
        click("desktopNav_Mining");
        mode->setCurrentIndex(0);
        QVERIFY(window->txtMiningOutput_->isVisible());
    }
    void filtersAndWalletScope(){
        click("desktopNav_Transactions");
        auto* table=window->tblTransactions_;
        table->setSortingEnabled(false);
        table->setRowCount(2);
        table->setItem(0,0,new QTableWidgetItem("match"));
        table->setItem(1,0,new QTableWidgetItem("other"));
        auto* search=item<QLineEdit>("desktopSearchtblTransactions");
        search->setText("match");
        QTRY_VERIFY(table->isRowHidden(1));
        QVERIFY(!table->isRowHidden(0));
        click("desktopNav_Receive");
        auto* addresses=window->tblAddresses_;
        addresses->setRowCount(1);
        addresses->setItem(0,1,new QTableWidgetItem("din1pqqqsyqcyq5rqwzqfpg9scrgwpugpzysnzs23v9ccrydpk8qarc0jqg6t5y8"));
        addresses->setCurrentCell(0,1);
        click("desktopDetailsdesktopAddresses");
        auto* qr=item<QLabel>("desktopReceiveQR");
        QVERIFY(qr->isVisible());
        QVERIFY(!qr->pixmap().isNull()||!qr->text().isEmpty());
        capture("receive-detail",qr->window());
        window->desktop_->walletChanged();
        QVERIFY(!qr->isVisible());
        QVERIFY(search->text().isEmpty());
        QCOMPARE(item<QComboBox>("desktopLookups")->count(),0);
    }
    void appearance(){
        click("desktopNav_Settings");
        auto* search=item<QLineEdit>("desktopSettingsSearch");
        auto* theme=item<QComboBox>("desktopTheme");
        search->setText("appearance");
        QVERIFY(theme->isVisible());
        search->setText("no_matching_category_here");
        QVERIFY(!theme->isVisible());
        search->clear();
        theme->setCurrentIndex(theme->findData("light"));
        QVERIFY(DesktopStyle::light());
        click("desktopNav_Overview");
        capture("day");
        theme->setCurrentIndex(theme->findData("graphite"));
        QVERIFY(!DesktopStyle::light());
        window->desktop_->notify("Test event");
        QVERIFY(QSettings().value("desktop/notices").toStringList().first().endsWith("Test event"));
    }
    void anOlderWalletOnASnapshotNodeIsExplained(){
        auto* line=window->lblErrorMessage_;
        const auto balance=[&](bool incomplete){
            QJsonObject reply{{"walletname",window->currentWalletName_},{"confirmed",0.0},{"unconfirmed",0.0},
                              {"immature",0.0},{"total",0.0},{"spendable",0.0}};
            if(incomplete)reply["public_coins_incomplete"]=true;
            window->onRpcResult("wallet.getbalance",reply);
        };
        const auto shown=[&]{
            return !line->isHidden()&&line->text().endsWith("Public coins may be missing from this balance.")&&
                line->toolTip().contains("reads the whole chain from the first block");
        };
        line->clear();line->setVisible(false);
        balance(false);QVERIFY(line->isHidden());
        balance(true);QVERIFY(shown());
        balance(true);QVERIFY(shown());
        // Another wallet, or the whole chain is there now: the notice goes.
        balance(false);QVERIFY(line->isHidden());QVERIFY(line->text().isEmpty());QVERIFY(line->toolTip().isEmpty());
        // An error keeps the line until its own call succeeds.
        window->onRpcError("wallet.listtransactions",-1,"Test error");
        const auto error=line->text();QVERIFY(!line->isHidden());QVERIFY(error.contains("Test error"));
        balance(true);QCOMPARE(line->text(),error);
        window->onRpcResult("wallet.listtransactions",QJsonArray());
        QVERIFY(line->isHidden());
        balance(true);QVERIFY(shown());
        balance(false);QVERIFY(line->isHidden());
    }
    void aRefusedPaymentIsNoLongerInProgress(){
        // The wallet can be changed again, and the next payment can be made.
        auto* addresses=window->changeAddrMgr_;const auto before=addresses->walletIdentityKey();
        addresses->setWalletIdentityKey("refused:0");
        window->activeReservationId_=addresses->reserve().reservationId;window->sendSubmissionPending_=true;
        window->btnSend_->setText("Processing...");
        QVERIFY(!window->activeReservationId_.isEmpty());
        window->onRpcError("wallet.sendtoaddress",-32603,"Nothing was sent: Fee rate too low");
        QVERIFY(window->activeReservationId_.isEmpty());QVERIFY(!window->sendSubmissionPending_);
        QVERIFY(window->lblSendStatus_->text().contains("Nothing was sent: Fee rate too low"));
        QVERIFY(window->btnSend_->text()!="Processing...");
        addresses->setWalletIdentityKey(before);
        window->onRpcResult("wallet.sendtoaddress",QJsonObject{{"error",""}});
    }
    void diagnosticsAreLocal(){
        click("desktopNav_Settings");
        click("desktopDiagnostics");
        auto* cmd=item<QLineEdit>("desktopCommand");
        auto* view=item<QPlainTextEdit>("desktopDiagnosticsResult");
        QVERIFY(view->isReadOnly());
        cmd->setText("status");
        click("desktopRunDiagnostic");
        QVERIFY(view->toPlainText().contains("disconnected",Qt::CaseInsensitive));
        capture("diagnostics",view->window());
        cmd->setText("not-a-command example-data");
        click("desktopRunDiagnostic");
        QVERIFY(!view->toPlainText().contains("example-data"));
        QVERIFY(!cmd->property("recent").toStringList().join(" ").contains("example-data"));
        cmd->setText("clear");
        click("desktopRunDiagnostic");
        QVERIFY(view->toPlainText().isEmpty());
        QVERIFY(cmd->property("recent").toStringList().isEmpty());
        view->window()->close();
    }
    void reviewCancelAndStaleForm(){
        click("desktopNav_Send");
        window->currentWalletName_="Demo";
        window->walletSendReady_=true;
        window->walletUnlocked_=true;
        window->edtRecipient_->setText("din1pqqqsyqcyq5rqwzqfpg9scrgwpugpzysnzs23v9ccrydpk8qarc0jqg6t5y8");
        for(bool changed:{false,true}){
            window->edtAmount_->setText("1.12345678");
            bool seen=false;
            QTimer timer;
            timer.setSingleShot(true);
            connect(&timer,&QTimer::timeout,this,[&]{
                auto* box=qobject_cast<QDialog*>(QApplication::activeModalWidget());
                if(!box)return;
                if(box->objectName()!="desktopPaymentReview"){box->reject();return;}
                auto* full=box->findChild<QTextEdit*>("desktopReviewAddress");
                auto* actions=box->findChild<QDialogButtonBox*>();
                auto* title=box->findChild<QLabel*>("desktopTitle");
                seen=full&&actions&&title&&title->text().contains("1.12345678")&&
                     full->toPlainText()==window->edtRecipient_->text()&&full->isReadOnly()&&
                     full->horizontalScrollBar()->maximum()==0&&full->verticalScrollBar()->maximum()==0&&
                     actions->button(QDialogButtonBox::Cancel)->isDefault();
                capture("review",box);
                if(seen&&changed){
                    window->edtAmount_->setText("9");
                    for(auto* b:actions->buttons())if(actions->buttonRole(b)==QDialogButtonBox::AcceptRole){b->click();return;}
                }
                box->reject();
            });
            timer.start(10);
            window->onSendTransaction();
            QVERIFY(seen);
            QVERIFY(!window->sendSubmissionPending_);
            QVERIFY(window->activeReservationId_.isEmpty());
        }
    }
    void rightToLeftReview_data(){
        QTest::addColumn<QString>("code");
        for (const auto* code : {"ar", "fa", "ur"})
            QTest::newRow(code) << QString::fromLatin1(code);
    }
    void rightToLeftReview(){
        QFETCH(QString, code);
        namespace i18n = dinero::qt::i18n;
        QTranslator translator;
        QVERIFY(translator.load(i18n::CatalogResourcePath(code)));
        QVERIFY(QCoreApplication::installTranslator(&translator));
        const auto before = QApplication::layoutDirection();
        const auto restore = qScopeGuard([&] {
            QCoreApplication::removeTranslator(&translator);
            QApplication::setLayoutDirection(before);
        });
        QApplication::setLayoutDirection(i18n::TextDirection(code));
        // The menu titles are translated at construction, as on restart.
        // A height cap sends all three menus into overflow with taller fonts.
        MainWindow localized(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        localized.rpc_->setDatadir(folder.path());
        localized.rpc_->setEndpoint(QUrl(qEnvironmentVariable("DINERO_RPC_URL")));
        auto* bar = localized.menuBar();
        if (!bar->isNativeMenuBar()) {
            QFont font = bar->font();
            font.setPixelSize(22);
            bar->setFont(font);
            localized.resize(1000, 840);
            localized.show();
            QVERIFY(QTest::qWaitForWindowExposed(&localized));
            QVERIFY(bar->isRightToLeft());
            int count = 0;
            for (auto* action : bar->actions()) {
                if (!action->isVisible() || action->isSeparator()) continue;
                const auto bounds = bar->actionGeometry(action);
                QVERIFY2(bar->rect().contains(bounds), qPrintable(action->text()));
                QCOMPARE(bar->actionAt(bounds.center()), action);
                ++count;
            }
            QVERIFY(count >= 3);
        }
        const QString address = "din1pqqqsyqcyq5rqwzqfpg9scrgwpugpzysnzs23v9ccrydpk8qarc0jqg6t5y8";
        const auto fees = MainWindow::tr("Estimated fee  %1 DIN at %2 una/vB\nEstimated total  %3 DIN")
                              .arg("0.00001000", "5", "1.12346678");
        QVERIFY(fees.contains(QStringLiteral("\u20665 una/vB\u2069")));
        bool ready = false;
        QTimer::singleShot(10, this, [&] {
            auto* box = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            if (!box) return;
            auto* field = box->findChild<QTextEdit*>("desktopReviewAddress");
            auto* actions = box->findChild<QDialogButtonBox*>();
            auto* title = box->findChild<QLabel*>("desktopTitle");
            ready = box->isRightToLeft() && field && actions && title &&
                    title->text().contains(QStringLiteral("\u20661.12345678 DIN\u2069")) &&
                    field->isLeftToRight() && field->toPlainText() == address &&
                    field->horizontalScrollBar()->maximum() == 0 &&
                    field->verticalScrollBar()->maximum() == 0 &&
                    actions->button(QDialogButtonBox::Cancel)->isDefault();
            box->reject();
        });
        QVERIFY(!localized.desktop_->reviewPayment("Demo", address, "1.12345678", fees));
        QVERIFY(ready);

        // Status checks must be independent of the language of the visible text.
        window->updateContractsTable(QJsonObject{{"descriptors", QJsonArray{QJsonObject{{"profile", "demo"}}}}});
        auto* tracked = window->tblContracts_->item(0, 4);
        QVERIFY(tracked);
        QVERIFY(tracked->text() != "Tracked");
        QCOMPARE(tracked->data(Qt::UserRole).toString(), QStringLiteral("Tracked"));
        window->updateContractsTable(QJsonArray{QJsonObject{{"tx_version", 4}, {"confirmations", 2}}});
        auto* confirming = window->tblContracts_->item(0, 4);
        QVERIFY(confirming);
        QCOMPARE(confirming->text(), MainWindow::tr("Confirming (%1/%2)").arg(2).arg(5));
        QCOMPARE(confirming->data(Qt::UserRole).toString(), QStringLiteral("Confirming"));
    }
    void aLargerAmountWaitsForMoreBlocks(){
        const auto listed=[&](const QString& type,double amount,int confirmations){
            window->updateTransactionTable(QJsonArray{QJsonObject{{"txid","t"},{"type",type},{"amount",amount},{"confirmations",confirmations}}});
            for(int c=0;c<window->tblTransactions_->columnCount();++c)
                if(auto* cell=window->tblTransactions_->item(0,c); cell && (cell->text().startsWith("✓") || cell->text().contains(" of "))) return cell->text();
            return QString();
        };
        QCOMPARE(listed("received",10.0,1),QString("✓ 1"));
        QCOMPARE(listed("sent",-10.00000154,1),QString("✓ 1"));  // 10 DIN and the fee
        QCOMPARE(listed("received",10.5,1),QString("1 of 2"));
        QCOMPARE(listed("sent",-60.00000154,2),QString("2 of 3"));
        QCOMPARE(listed("received",60.0,3),QString("✓ 3"));
        QCOMPARE(listed("received",1000.0,3),QString("3 of 4"));
        QCOMPARE(listed("received",5000.0,4),QString("4 of 5"));
        QCOMPARE(listed("received",5000.0,5),QString("✓ 5"));
        QCOMPARE(listed("mined",100.0,5),QString("5 of 6"));  // rewards as before
        QCOMPARE(listed("mined",1.0,6),QString("✓ 6"));

        click("desktopNav_UTXOs");
        const auto coin=[&](double amount,bool reward,int confirmations){
            window->updateUTXOTable(QJsonArray{QJsonObject{{"txid","c"},{"vout",0},{"amount",amount},{"confirmations",confirmations},{"is_coinbase",reward}}});
            return window->tblUTXOs_->item(0,3)->text();
        };
        QCOMPARE(coin(10.0,false,0),QString("Pending"));
        QCOMPARE(coin(10.0,false,1),QString("✓ 1"));
        QCOMPARE(coin(60.0,false,2),QString("2 of 3"));
        QCOMPARE(coin(60.0,false,3),QString("✓ 3"));
        QCOMPARE(coin(10.0,true,5),QString("5 of 6"));

        const auto contract=[&](double amount,int confirmations){
            window->updateContractsTable(QJsonArray{QJsonObject{{"covenant","ctv"},{"amount",amount},{"confirmations",confirmations}}});
            return window->tblContracts_->item(0,4)->data(Qt::UserRole).toString();
        };
        QCOMPARE(contract(-10.00000154,1),QString("Active"));
        QCOMPARE(contract(-60.0,2),QString("Confirming"));
        QCOMPARE(contract(-60.0,3),QString("Active"));
    }
    void cleanupTestCase(){window.reset();}
};
QTEST_MAIN(DesktopShellTest)
#include "test_desktop_shell.moc"
