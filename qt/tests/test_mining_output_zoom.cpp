#include <QtTest/QtTest>
#include <QApplication>
#include <QPushButton>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QSettings>
#include <QTabWidget>
#include <QTabBar>
#include <QProcess>
#include <QScrollArea>
#include "poolmining.h"
#include <QTableWidget>
#include <QTcpServer>
#include <QTemporaryDir>
#include <QTextEdit>
#include <QTimer>
#include <QAction>
#include <QCheckBox>
#include <QComboBox>
#include <QFile>
#include <QGroupBox>
#include <cstdio>
#include <limits>
#include "mainwindow.h"
#include "desktopshell.h"
#include "miningcinema.h"
#include "i18n.h"
#include <QTranslator>
#include <QScopeGuard>
#include "responsiveuipolicy.h"
#include "rpcclient.h"

// The Mining tab must never start or clean up daemon processes.
void killStaleDinerodByPort() { qFatal("Unexpected daemon cleanup in mining output zoom test"); }

class MiningOutputZoomTest : public QObject {
    Q_OBJECT
    QTemporaryDir dir_;
    QTcpServer endpoint_;

    std::unique_ptr<MainWindow> makeWindow() {
        auto window = std::make_unique<MainWindow>(dinero::qt::DaemonBootstrapOwner::ApplicationMain);
        if (auto* rpc = window->findChild<RpcClient*>()) {
            rpc->setDatadir(dir_.path());
            rpc->setEndpoint(QUrl(QString("http://127.0.0.1:%1/").arg(endpoint_.serverPort())));
        }
        window->resize(1440, 1000);
        window->show();
        if (!QTest::qWaitForWindowExposed(window.get())) return nullptr;
        window->mainTabs_->setCurrentWidget(window->miningTabWidget_);
        QCoreApplication::processEvents();
        return window;
    }
    static QTextEdit* output(MainWindow& w) { return w.findChild<QTextEdit*>("miningOutput"); }
    static int fontPx(QTextEdit* out) {
        const QRegularExpression re("font-size:\\s*(\\d+)px");
        const auto m = re.match(out->styleSheet());
        return m.hasMatch() ? m.captured(1).toInt() : -1;
    }

private Q_SLOTS:
    void initTestCase() {
        QVERIFY(dir_.isValid());
        QVERIFY(endpoint_.listen(QHostAddress::LocalHost));
        qputenv("DINERO_RPC_URL", QString("http://127.0.0.1:%1/").arg(endpoint_.serverPort()).toUtf8());
        QCoreApplication::setOrganizationName("DineroMiningZoomTest");
        QCoreApplication::setApplicationName("IsolatedMiningZoom");
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir_.path());
        QSettings().setValue("updates/check_enabled", false);
    }
    void init() {
        QSettings().remove("mining");
        QSettings().setValue("desktop/reducedMotion", false);
    }
    void compactMiningToolbar() {
        QSettings().setValue("mining/immersive", true);
        auto window = makeWindow();
        QVERIFY(window);
        auto* bar = window->findChild<QWidget*>("miningToolbar");
        auto* mode = window->findChild<QComboBox*>("miningDisplayMode");
        auto* effects = window->findChild<QPushButton*>("miningEffects");
        auto* sensors = window->findChild<QLabel*>("desktopThermal");
        auto* rewards = window->findChild<QLabel*>("miningMaturity");
        QVERIFY(bar && mode && effects && sensors && rewards);
        window->updateOverviewCpuTelemetry({{"cpu_temp_c", 50.0}, {"battery_percent", 100}});
        window->updateOverviewGpuTelemetry({});
        window->lblRewardsMaturing_->setText("Maturing: 1,200 DIN · next unlock in 36 blocks (~36 min)");
        window->desktop_->refreshed();
        for (int width : {956, 740}) {
            bar->setFixedWidth(width);
            QCoreApplication::processEvents();
            // The old two-row header was 72 logical pixels at desktop width.
            QVERIFY(bar->height() <= 57);
            QVERIFY(sensors->isVisible() && rewards->isVisible());
            QVERIFY(sensors->text().contains("50.0"));
            QVERIFY(!sensors->text().contains("unavailable"));
            QCOMPARE(rewards->toolTip(), window->lblRewardsMaturing_->text());
            QCOMPARE(mode->height(), effects->height());
            QCOMPARE(mode->y(), effects->y());
            QVERIFY(mode->width() >= mode->fontMetrics().horizontalAdvance(mode->currentText()) + 28);
            QVERIFY(effects->width() >= effects->fontMetrics().horizontalAdvance(effects->text()) + 28);
            for (auto* name : {"desktopDetach", "desktopFullScreen"}) {
                auto* action = bar->findChild<QPushButton*>(name);
                QVERIFY(action && bar->rect().contains(action->geometry()));
                QVERIFY(!action->icon().isNull() && !action->accessibleName().isEmpty());
            }
        }
    }
    void compactRateLineTracksLocalMining() {
        QSettings().setValue("mining/immersive", true);
        auto window = makeWindow();
        QVERIFY(window);
        auto* plot = window->findChild<QWidget*>("miningRatePlot");
        QVERIFY(plot && plot->isVisible());
        auto* timer = plot->findChild<QTimer*>();
        QVERIFY(timer && timer->isActive());
        QCOMPARE(timer->interval(), 1000);
        timer->stop();
        auto tick = [&](double rate) {
            window->mining_stats_.current_hashrate = rate;
            QVERIFY(QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection));
        };
        const auto idle = plot->toolTip();
        const auto empty = plot->grab().toImage();
        tick(1e6);
        QCOMPARE(plot->toolTip(), idle);
        window->isMining_ = true;
        tick(8e6);
        for (int i = 0; i < 45; ++i) {
            tick(1e6);
            tick(2e6);
        }
        QVERIFY(plot->toolTip().contains("2.00 MH/s"));
        QVERIFY(plot->toolTip().contains("1.50 MH/s"));
        QCOMPARE(plot->accessibleDescription(), plot->toolTip());
        QVERIFY(plot->grab().toImage() != empty);
        tick(std::numeric_limits<double>::quiet_NaN());
        QCOMPARE(plot->toolTip(), idle);
        tick(3e6);
        tick(0.);
        QCOMPARE(plot->grab().toImage(), empty);
        tick(1e6);
        window->isMining_ = false;
        tick(1e6);
        QCOMPARE(plot->toolTip(), idle);
        QCOMPARE(plot->grab().toImage(), empty);
        QVERIFY(!window->minerCtrl_->running());
    }
    void miningPoolKeyChange() {
        const QString current = "bd234fae178f4622a3d252b7badfd20916a632d5fffe9c8a2540d842f68cdf7c";
        // A key saved for the Dinero pool before it changed gives way to the new one.
        for (const auto* old : {"3c879d90c9bb430493dfbf02cecbb93c3ae0d9d6c31d0757595e353fbe927417",
                                "bcaa90dba639e2d57baa4c6de8c88647a82f02669cb0395f0d9a44c0e4ec2931"}) {
            QSettings().setValue("mining/sv2_server_pubkey", old);
            auto window = makeWindow();
            QVERIFY(window);
            QCOMPARE(window->selectedPoolKey(), current);
            QVERIFY(!QSettings().contains("mining/sv2_server_pubkey"));
        }
        // Another pool's key stays.
        const QString other(64, 'b');
        QSettings().setValue("mining/sv2_endpoint", "pool.example:9999");
        QSettings().setValue("mining/sv2_server_pubkey", other);
        auto window = makeWindow();
        QVERIFY(window);
        QCOMPARE(window->selectedPoolKey(), other);
    }
    void miningPoolProfiles() {
        using namespace dinero::qt::pool;
        QVERIFY(validEndpoint("eu.pool.example:4444"));
        QVERIFY(validEndpoint("[::1]:65535"));
        QVERIFY(validEndpoint("127.0.0.1:3333"));
        QCOMPARE(stratumSocket("stratum+tcp://pool.example:3333/"), "pool.example:3333");
        QVERIFY(!validEndpoint(stratumSocket("https://pool.example:443/")));
        for (const auto* invalid : {"", "pool", "pool:0", "pool:65536", "bad..host:33", "x:12:3",
                                    "256.1.2.3:443", "user@pool:4", "pool:4/path", "-flag:2",
                                    "pool: 44", "https://pool.example:44", "pool:44\n", "[bad]:43"})
            QVERIFY2(!validEndpoint(invalid), invalid);
        QVERIFY(!validServerKey(QString(63, 'a')));
        QVERIFY(!validServerKey(QString(64, 'z')));
        QVERIFY(!validServerKey(QString(64, '0')));
        QVERIFY(validServerKey(QString(64, 'A')));
        QCOMPARE(availableBackends({{"compiled", QJsonArray{"cuda", "opencl"}},
                                    {"available", QJsonArray{"opencl", "extra", "opencl"}}}),
                 QStringList{"opencl"});
        QVERIFY(availableBackends({{"compiled", QJsonArray{"metal"}}}).isEmpty());

        QSettings().setValue("mining/sv2_backend", "metal");
        auto window = makeWindow();
        QVERIFY(window);
        auto& w = *window;
        const auto checkRow = [&] {
            QVERIFY(w.btnStartMining_->isVisible());
            QVERIFY(w.miningSource_->isVisible());
            QCOMPARE(w.miningSource_->geometry().center().y(), w.btnStartMining_->geometry().center().y());
            QVERIFY(w.btnStartMining_->geometry().right() < w.miningControlsGroup_->width());
        };
        QCOMPARE(w.currentMiningMode(), "solo");
        QCOMPARE(w.cmbMinerType_->currentData().toString(), "internal");
        QCOMPARE(w.edtMiningThreads_->text(), "2");
        w.miningTabWidget_->setFixedSize(738, 520);
        QCoreApplication::processEvents();
        QVERIFY(w.soloStats_->isVisible());
        QVERIFY(!w.cmbMiningMode_->isVisible());
        checkRow();
        w.miningSource_->setCurrentIndex(1);
        QCoreApplication::processEvents();
        checkRow();
        QCOMPARE(w.currentMiningMode(), "sv2_pool");
        auto* viewport = qobject_cast<QScrollArea*>(w.miningTabWidget_)->viewport();
        QVERIFY(w.btnStartMining_->mapTo(viewport, w.btnStartMining_->rect().bottomRight()).x() < viewport->width());
        for (auto* box : {w.cmbMiningMode_, w.cmbSv2RewardMode_})
            QVERIFY(box->width() >= box->fontMetrics().horizontalAdvance(box->currentText()) + 32);
        QVERIFY(w.btnStartMining_->isEnabled());
        QVERIFY(!w.soloStats_->isVisible());
        QVERIFY(w.cmbSv2Backend_->isVisible());
        QVERIFY(!w.edtSv2Endpoint_->isVisible());
        const auto endpoint = w.selectedPoolEndpoint();
        const auto key = w.selectedPoolKey();
        QVERIFY(validEndpoint(endpoint) && validServerKey(key));
        w.cmbMiningMode_->setCurrentIndex(w.cmbMiningMode_->findData("sv2_custom"));
        QVERIFY(w.edtSv2Endpoint_->isVisible() && w.edtSv2Pubkey_->isVisible());
        QVERIFY(w.selectedPoolEndpoint().isEmpty() && w.selectedPoolKey().isEmpty());
        w.edtSv2Endpoint_->setText("pool.example:9999");
        w.edtSv2Pubkey_->setText(QString(64, 'b'));
        w.cmbMiningMode_->setCurrentIndex(0);
        QCOMPARE(w.selectedPoolEndpoint(), endpoint);
        QCOMPARE(w.selectedPoolKey(), key);
        w.cmbMiningMode_->setCurrentIndex(w.cmbMiningMode_->findData("pool"));
        QCOMPARE(w.currentMiningMode(), "pool");
        checkRow();
        QVERIFY(w.edtStratumEndpoint_->isVisible() && !w.cmbSv2Backend_->isVisible());
        QVERIFY(w.edtMiningThreads_->isVisible());
        w.isMining_ = true;
        w.activeMinerType_ = "stratum_worker";
        w.parseMiningOutput("1.2 MH/s | Shares accepted: 16 | Shares rejected: 2");
        w.parseMiningOutput("1.3 MH/s | Shares accepted: 17 | Shares rejected: 2");
        QCOMPARE(w.mining_stats_.pool_shares_accepted, 17);
        QCOMPARE(w.mining_stats_.pool_shares_rejected, 2);
        QVERIFY(w.lblPoolReadout_->text().contains("17"));
        w.parseMiningOutput("Stratum connect failed: example");
        QVERIFY(w.poolNotice_->isVisible());
        w.parseMiningOutput("Authorized as example");
        QVERIFY(!w.poolNotice_->isVisible());
        w.isMining_ = false;
        w.activeMinerType_ = "none";
    }

#ifdef Q_OS_UNIX
    void poolWorkerOutput_data() {
        QTest::addColumn<bool>("savedGpu");
        QTest::newRow("gpu-override") << false;
        QTest::newRow("saved-gpu-worker") << true;
    }
    void poolWorkerOutput() {
        QFETCH(bool, savedGpu);
        // Exercise the real QProcess path without contacting a pool or running a miner.
        const auto cpu = dir_.filePath("dinero-sv2-miner");
        const auto gpu = dir_.filePath("dinero-sv2-gpu-miner");
        for (const auto& path : {cpu, gpu}) {
            QFile worker(path);
            QVERIFY(worker.open(QIODevice::WriteOnly));
            worker.write(R"SH(#!/bin/sh
if [ "$1" = "--print-backends" ]; then
  echo '{"available":["metal","cuda","opencl"]}'
  exit
fi
[ "$DINERO_QT_HASH_SAMPLES" = 1 ] || exit 1
echo '{"event":"channel_open","channel_id":1}'
echo '{"event":"job_height","height":345678}'
echo '{"event":"new_job","template_id":1}'
echo '{"event":"hashrate","mhs":12.34}'
echo '{"event":"share_accepted","accepted_count":3}'
printf '%s' '{"event":"share_accepted","accepted_'
sleep 0.05
echo 'count":24}'
echo '{"event":"share_rejected","sequence_number":1}'
echo '{"event":"window_status","window_bps":123,"window_shares":800}'
echo '{"event":"hash_sample","nonce":7,"hash":"abababababababababababababababababababababababababababababababab","fields":"nonce=0x00000007 hash=abab..."}'
exec sleep 30
)SH");
            worker.close();
            QVERIFY(worker.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        }
        const auto oldCpu = qgetenv("DINERO_SV2_MINER_PATH");
        const auto oldGpu = qgetenv("DINERO_SV2_GPU_MINER_PATH");
        const auto restore = qScopeGuard([&] {
            if (oldCpu.isNull()) qunsetenv("DINERO_SV2_MINER_PATH");
            else qputenv("DINERO_SV2_MINER_PATH", oldCpu);
            if (oldGpu.isNull()) qunsetenv("DINERO_SV2_GPU_MINER_PATH");
            else qputenv("DINERO_SV2_GPU_MINER_PATH", oldGpu);
        });
        qputenv("DINERO_SV2_MINER_PATH", cpu.toUtf8());
        if (savedGpu) {
            qunsetenv("DINERO_SV2_GPU_MINER_PATH");
            const auto app = QCoreApplication::applicationDirPath();
            if (QFileInfo(app + "/dinero-sv2-gpu-miner").isExecutable()
#ifdef Q_OS_MAC
                || QFileInfo(app + "/../Resources/dinero-sv2-gpu-miner").isExecutable()
#endif
            ) QSKIP("A bundled GPU worker takes precedence over a saved one.");
            QSettings().setValue("mining/sv2_gpu_miner_path", cpu);
        } else {
            qputenv("DINERO_SV2_GPU_MINER_PATH", gpu.toUtf8());
        }
        auto window = makeWindow();
        QVERIFY(window);
        auto& w = *window;
        auto* mode = w.findChild<QComboBox*>("miningDisplayMode");
        auto* log = w.findChild<QPushButton*>("miningLogToggle");
        auto* shares = w.findChild<QLabel*>("cinemaShares");
        auto* height = w.findChild<QLabel*>("cinemaHeight");
        QVERIFY(mode && log && shares && height);
        w.miningSource_->setCurrentIndex(1);
        if (savedGpu) {
            // A CPU executable saved under the GPU key must never be probed.
            QVERIFY(!w.poolBackendProbe_);
            QCOMPARE(w.cmbSv2Backend_->count(), 1);
            QSettings().setValue("mining/sv2_gpu_miner_path", gpu);
            w.miningSource_->setCurrentIndex(0);
            w.miningSource_->setCurrentIndex(1);
        }
        QTRY_COMPARE(w.cmbSv2Backend_->count(), 4);
        w.edtMiningAddress_->setText("din1pqqqsyqcyq5rqwzqfpg9scrgwpugpzysnzs23v9ccrydpk8qarc0shg7l3c");
        for (const QString backend : {"cpu", "metal", "cuda", "opencl"}) {
            const bool isGpu = backend != "cpu";
            w.cmbSv2Backend_->setCurrentIndex(w.cmbSv2Backend_->findData(backend));
            QCOMPARE(w.edtMiningThreads_->isVisible(), !isGpu);
            QCOMPARE(w.lblThreads_->isVisible(), !isGpu);
            QCOMPARE(w.edtMinerPath_->text(), isGpu ? gpu : cpu);
            if (backend == "cuda") {
                w.cmbMiningMode_->setCurrentIndex(1);
                w.edtSv2Endpoint_->setText("pool.example:4321");
                w.edtSv2Pubkey_->setText(QString(64, 'f'));
            }
            mode->setCurrentIndex(0);
            QVERIFY(w.btnStartMining_->isEnabled());
            w.btnStartMining_->click();
            QVERIFY(w.isMining_ && !w.minerCtrl_->running());
            QVERIFY(!w.miningSource_->isEnabled());
            QVERIFY(w.btnStartMining_->isVisible() && w.btnStartMining_->isEnabled());
            const auto args = w.miningProcess_->arguments();
            QCOMPARE(args.at(args.indexOf("--pool") + 1), w.selectedPoolEndpoint());
            QCOMPARE(args.at(args.indexOf("--server-pubkey") + 1), w.selectedPoolKey());
            QCOMPARE(args.contains("--threads"), !isGpu);
            QCOMPARE(args.contains("--backend"), isGpu);
            if (isGpu) QCOMPARE(args.at(args.indexOf("--backend") + 1), backend);
            else QCOMPARE(args.at(args.indexOf("--threads") + 1), "2");
            QTRY_COMPARE(w.mining_stats_.pool_shares_accepted, 27);
            QTRY_VERIFY(!w.miningHashSamples_.isEmpty());
            QTRY_VERIFY(w.miningHashOverlay_->isVisible());
            QCOMPARE(w.miningHashSamples_.last().nonce, 7u);
            QCOMPARE(w.mining_stats_.pool_shares_rejected, 1);
            QCOMPARE(w.currentHashrate(), 12340000.);
            QCOMPARE(w.poolRewardSummary(), "PPLNS  1.23%");
            QVERIFY(w.lblPoolReadout_->isVisible());
            for (const QString text : {"Connected", "Accepted shares  27", "Rejected shares  1",
                                       "345678", "12.34 MH/s", "Session"})
                QVERIFY2(w.lblPoolReadout_->text().contains(text), qPrintable(text));
            QVERIFY(!output(w)->toPlainText().contains("hash_sample"));
            mode->setCurrentIndex(1);
            QTRY_VERIFY(shares->isVisible() && !w.lblPoolReadout_->isVisible());
            QCOMPARE(shares->text(), "27");
            QCOMPARE(height->text(), "345678");
            QVERIFY(height->geometry().right() < shares->geometry().left());
            w.updateSv2Display("share_accepted", {});
            w.updateSv2Display("share_accepted", {{"accepted_count", 0}});
            w.updateSv2Display("share_accepted", {{"accepted_count", -10}});
            QCOMPARE(shares->text(), "28");
            QVERIFY(!w.miningCinema_->celebrating());
            log->click();
            QVERIFY(w.lblPoolReadout_->isVisible() && w.lblPoolReadout_->text().contains("28"));
            QVERIFY(output(w)->isVisible() && !w.miningHashOverlay_->isVisible());
            log->click();
            w.updateSv2Display("reconnect_wait", {{"seconds", 3}});
            QVERIFY(w.poolNotice_->isVisible());
            log->click();
            QVERIFY(w.lblPoolReadout_->text().contains("Reconnecting"));
            QVERIFY(!w.lblPoolReadout_->text().contains("12.34 MH/s"));
            log->click();
            QCOMPARE(height->text(), QStringLiteral("—"));
            QCOMPARE(shares->text(), "28");
            w.updateSv2Display("channel_open", {});
            QVERIFY(!w.poolNotice_->isVisible());
            w.updateSv2Display("new_job", {{"height", 345679}});
            QCOMPARE(height->text(), "345679");
            if (backend == "opencl") {
                w.updateSv2Display("session_end", {});
                w.findChild<QPushButton*>("selectSoloCpu")->click();
                QCOMPARE(w.currentMiningMode(), "solo");
                QCOMPARE(w.cmbMinerType_->currentData().toString(), "internal");
                QCOMPARE(w.edtMiningThreads_->text(), "2");
                QVERIFY(w.soloStats_->isVisible());
            } else {
                w.btnStartMining_->click();
            }
            QVERIFY(!w.isMining_ && !w.minerCtrl_->running());
            QVERIFY(w.miningSource_->isEnabled() && !w.poolNotice_->isVisible());
            QVERIFY(!shares->isVisible() && !w.lblPoolReadout_->isVisible());
        }
        window.reset();
        auto reopened = makeWindow();
        QVERIFY(reopened && !reopened->isMining_);
        QCOMPARE(reopened->currentMiningMode(), "solo");
        QCOMPARE(reopened->cmbMinerType_->currentData().toString(), "internal");
        QCOMPARE(reopened->edtMiningThreads_->text(), "2");
        QCOMPARE(reopened->selectedPoolEndpoint(), "pool.example:4321");
    }
#endif

    void poolPayoutUsesOnlyConfirmedAddressRewards() {
        auto w = makeWindow();
        QVERIFY(w);
        w->isMining_ = true;
        w->activeMinerType_ = "sv2_pool";
        w->edtMiningAddress_->setText("test-address");
        w->resetPoolSession();
        w->updateSv2Display("share_accepted", {{"accepted_count", 100}});
        QVERIFY(w->lblAddressRewards_->isHidden());
        auto reward = [](QString address, double amount, int confirmations, QString category) {
            return QJsonObject{{"type", "mined"}, {"category", category}, {"address", address},
                               {"amount", amount}, {"confirmations", confirmations},
                               {"time", double(QDateTime::currentSecsSinceEpoch()) - 60}};
        };
        QJsonArray history{reward("another-address", 123., 50, "generate"),
                           reward("test-address", 10., 0, "immature"),
                           reward("test-address", 12., 8, "orphan")};
        w->updateMiningRewards(history);
        QVERIFY(w->lblAddressRewards_->isHidden());
        auto pool1 = reward("test-address", 1.25, 99, "immature");
        auto pool2 = reward("test-address", 0.5, 100, "generate");
        auto solo = reward("test-address", 100., 101, "generate");
        auto other = reward("test-address", 2.2, 102, "generate");
        const QString a(64, 'a'), b(64, 'b'), c(64, 'c'), d(64, 'd');
        pool1["txid"] = a; pool1["height"] = 500;
        pool2["txid"] = b; pool2["height"] = 499;
        solo["txid"] = c; solo["height"] = 498;
        other["txid"] = d; other["height"] = 497;
        history.append(pool1);
        history.append(pool2);
        history.append(solo);
        history.append(other);
        w->updateMiningRewards(history);
        QVERIFY(w->lblAddressRewards_->isHidden());  // the active mode proves nothing
        w->updateSv2Display("job_height", {{"height",500}});
        w->updateSv2Display("share_submitted", {{"meets_block_target",true},{"hash", d}});
        w->rememberMiningBlock(498, a, RewardOrigin::Solo);
        QVERIFY(w->importPoolBlocks(QString(R"([{"height":499,"hash":"%1","status":"accepted","reward_una":999}])").arg(c).toUtf8()));
        auto check = [&](int height, QString hash, QString id) {
            QVERIFY(!w->payoutCheckAlias_.isEmpty());
            w->onRpcResult(w->payoutCheckAlias_, hash);
            w->onRpcResult(w->payoutCheckAlias_, QJsonObject{{"hash",hash},{"height",height},{"tx",QJsonArray{id}}});
        };
        check(500, d, a);
        check(499, c, b);
        check(498, a, c);
        QVERIFY(w->pendingPayoutChecks_.isEmpty());
        QCOMPARE(w->miningPayouts_.size(), 4);
        QCOMPARE(w->miningPayouts_.at(2).origin, RewardOrigin::Solo);
        QCOMPARE(w->miningPayouts_.at(3).origin, RewardOrigin::Unclassified);
        QVERIFY(w->lblAddressRewards_->isVisible());
        QVERIFY(w->lblAddressRewards_->text().contains("1.75 DIN"));
        QVERIFY(w->lblAddressRewards_->toolTip().contains("1.25 DIN"));
        QVERIFY(w->lblAddressRewards_->toolTip().contains("1 block"));
        w->showMiningEarnings();
        auto* dialog = w->findChild<QDialog*>("miningEarningsDialog");
        QVERIFY(dialog);
        auto* table = dialog->findChild<QTableWidget*>("miningPayouts");
        auto* summary = dialog->findChild<QLabel*>("earningsSummary");
        auto click = [dialog](const char* id) {
            auto* button = dialog->findChild<QPushButton*>(id);
            QVERIFY(button && button->isEnabled());
            button->click();
        };
        QCOMPARE(table->rowCount(), 2);
        QVERIFY(summary->text().contains("1.75 DIN"));
        QVERIFY(summary->text().contains("1.25 DIN"));
        pool1["confirmations"] = 100;
        history[3] = pool1;
        w->updateMiningRewards(history);
        QVERIFY(summary->text().contains("1.75 DIN"));
        QVERIFY(!summary->text().contains("1.25 DIN"));
        click("rewardSource1");
        QCOMPARE(table->rowCount(), 1);
        QCOMPARE(table->item(0,5)->text(), "100 DIN");
        click("rewardSource2");
        QCOMPARE(table->rowCount(), 1);
        table->selectRow(0);
        click("labelPool");
        click("rewardSource0");
        QCOMPARE(table->rowCount(), 3);
        QVERIFY(summary->text().contains("3.95 DIN"));
        QCOMPARE(table->item(2,3)->text(), "Manual");
        w->currentWalletName_ = "other-wallet";
        w->refreshMiningEarnings();
        QCOMPARE(table->rowCount(), 2);
        w->currentWalletName_.clear();
        w->refreshMiningEarnings();
        QCOMPARE(table->rowCount(), 3);
        table->selectRow(2);
        click("clearRewardLabel");
        QCOMPARE(table->rowCount(), 2);
        w->showMiningRewardsWaiting();
        QCOMPARE(table->rowCount(), 0);
        dialog->close();
        QVERIFY(w->lblAddressRewards_->isHidden());
        w->updateMiningRewards(history);
        w->showMiningRewardsUnavailable();
        QVERIFY(w->lblAddressRewards_->isHidden());
        w->isMining_ = false;
    }

    void rewardEvidenceRejectsForksAndStaleChecks() {
        auto w = makeWindow();
        QVERIFY(w);
        w->edtMiningAddress_->setText("same");
        const QString a(64, 'a'), b(64, 'b');
        const QJsonArray rows{QJsonObject{{"address","same"},{"type","mined"},{"amount",1.},
            {"height",40},{"txid",a},{"confirmations",9}}};
        w->rememberMiningBlock(40, b, RewardOrigin::Pool);
        w->updateMiningRewards(rows);
        const auto old = w->payoutCheckAlias_;
        QVERIFY(!old.isEmpty());
        w->onRpcResult(old, a);
        QCOMPARE(w->miningPayouts_.first().origin, RewardOrigin::Unclassified);
        w->updateMiningRewards(rows);
        w->onRpcResult(w->payoutCheckAlias_, b);
        w->onRpcResult(w->payoutCheckAlias_, QJsonObject{{"hash",b},{"height",40},{"tx",QJsonArray{b,a}}});
        QCOMPARE(w->miningPayouts_.first().origin, RewardOrigin::Unclassified);
        w->updateMiningRewards(rows);
        w->onRpcResult(w->payoutCheckAlias_, b);
        const auto stale = w->payoutCheckAlias_;
        w->showMiningRewardsUnavailable();
        w->updateMiningRewards(rows);
        w->onRpcResult(stale, QJsonObject{{"hash",b},{"height",40},{"tx",QJsonArray{a}}});
        QCOMPARE(w->miningPayouts_.first().origin, RewardOrigin::Unclassified);
        w->onRpcError(w->payoutCheckAlias_, -1, "error");
        QVERIFY(w->pendingPayoutChecks_.isEmpty());
        w->edtMiningAddress_->setText("different");
        QVERIFY(w->miningPayouts_.isEmpty());
    }

    void immersiveSettingsAndLog() {
        QSettings().setValue("mining/cinemaFps", 0);
        QSettings().setValue("mining/rainDensity", 101);
        auto window = makeWindow();
        QVERIFY(window);
        auto* w = window.get();
        auto* mode = w->findChild<QComboBox*>("miningDisplayMode");
        auto* log = w->findChild<QPushButton*>("miningLogToggle");
        auto* cinema = w->miningCinema_;
        QVERIFY(mode && log && cinema);
        QCOMPARE(mode->currentIndex(), 0);
        QVERIFY(!cinema->isVisible());
        QCOMPARE(w->miningCinemaFps_, 12);
        QCOMPARE(cinema->density(), 1);
        auto* out = output(*w);
        out->setPlainText("Isolated log marker");
        mode->setCurrentIndex(1);
        QTRY_VERIFY(cinema->isVisible() && !out->isVisible());
        QVERIFY(!w->miningCinematicTimer_->isActive());
        QVERIFY(!w->isMiningLocal() && !w->minerCtrl_->running());

        // Only exercise the GUI. The controller stays stopped.
        w->isMining_ = true;
        w->activeMinerType_ = "sv2_pool";
        w->updateSv2Display("new_job", {{"height", 123456}});
        w->mining_stats_.mining_started = QDateTime::currentMSecsSinceEpoch() - 4528000;
        w->mining_stats_.current_hashrate = 42850000.;
        w->setMiningOutputCinematicEnabled(true);
        QVERIFY(w->miningCinematicTimer_->isActive());
        QCOMPARE(w->miningCinematicTimer_->interval(), 83);
        QCOMPARE(w->findChild<QLabel*>("cinemaHashrate")->text(), "42.85");
        QCOMPARE(w->findChild<QLabel*>("cinemaHeight")->text(), "123456");
        QVERIFY(w->findChild<QLabel*>("cinemaSession")->text().startsWith("01:15:"));
        const auto first = cinema->grab().toImage();
        const auto count = w->miningCinematicFrame_;
        QTRY_VERIFY(w->miningCinematicFrame_ > count);
        QVERIFY(first != cinema->grab().toImage());
        w->updateSv2Display("new_job", {});
        w->updateMiningCinemaReadings();
        QCOMPARE(w->findChild<QLabel*>("cinemaHeight")->text(), QStringLiteral("—"));
        w->updateSv2Display("new_job", {{"height", "123457"}});
        w->updateMiningCinemaReadings();
        QCOMPARE(w->findChild<QLabel*>("cinemaHeight")->text(), "123457");
        w->updateSv2Display("reconnect_wait", {});
        w->updateMiningCinemaReadings();
        QCOMPARE(w->findChild<QLabel*>("cinemaHeight")->text(), QStringLiteral("—"));
        QCOMPARE(w->findChild<QLabel*>("cinemaHashrate")->text(), QStringLiteral("—"));
        for (int fps : {5, 12, 30, 20}) {
            auto* action = w->findChild<QAction*>(QString("miningFps%1").arg(fps));
            QVERIFY(action);
            action->trigger();
            QCOMPARE(w->miningCinematicTimer_->interval(), qRound(1000. / fps));
        }
        auto* dense = w->findChild<QAction*>("miningDensity2");
        QVERIFY(dense);
        dense->trigger();
        QCOMPARE(cinema->density(), 2);
        log->click();
        QVERIFY(!cinema->isVisible() && out->isVisible());
        QCOMPARE(out->toPlainText(), "Isolated log marker");
        QVERIFY(!w->miningCinematicTimer_->isActive());
        log->click();
        QVERIFY(w->miningCinematicTimer_->isActive());
        QVERIFY(!w->minerCtrl_->running());
        w->isMining_ = false;
        w->setMiningOutputCinematicEnabled(false);
        QCOMPARE(w->findChild<QLabel*>("cinemaHeight")->text(), QStringLiteral("—"));
        window.reset();
        window = makeWindow();
        QVERIFY(window);
        QCOMPARE(window->findChild<QComboBox*>("miningDisplayMode")->currentIndex(), 1);
        QCOMPARE(window->miningCinemaFps_, 20);
        QCOMPARE(window->miningCinema_->density(), 2);
        QVERIFY(!window->isMiningLocal() && !window->minerCtrl_->running());
    }

    void detachedAndFullscreenFollowTheVisiblePage() {
        auto window = makeWindow();
        QVERIFY(window);
        auto* w = window.get();
        auto* timer = w->miningCinematicTimer_;
        auto* tabs = w->mainTabs_;
        auto* mode = w->findChild<QComboBox*>("miningDisplayMode");
        auto* detach = w->findChild<QPushButton*>("desktopDetach");
        auto* full = w->findChild<QPushButton*>("desktopFullScreen");
        auto* reduce = w->findChild<QCheckBox*>("desktopReduceMotion");
        QVERIFY(mode && detach && full && reduce);
        w->isMining_ = true;
        w->setMiningOutputCinematicEnabled(true);
        QVERIFY(timer->isActive());
        detach->click();
        auto* dialog = qobject_cast<QDialog*>(output(*w)->window());
        QVERIFY(dialog && dialog->isVisible());
        tabs->setCurrentIndex(0);
        QVERIFY(output(*w)->isVisible());
        const auto start = w->miningCinematicFrame_;
        QTRY_VERIFY(w->miningCinematicFrame_ > start);
        mode->setCurrentIndex(1);
        auto* cinema = w->miningCinema_;
        QTRY_VERIFY(cinema->isVisible() && timer->isActive());
        dialog->showMinimized();
        QTRY_VERIFY(!timer->isActive());
        dialog->showNormal();
        QTRY_VERIFY(timer->isActive());
        reduce->setChecked(true);
        QVERIFY(!timer->isActive());
        w->showMiningCandidate(123456);
        QVERIFY(!cinema->celebrating());
        auto* mark = w->findChild<QLabel*>("desktopAwardMark");
        QVERIFY(mark && mark->isVisible() && !mark->pixmap().isNull());
        reduce->setChecked(false);
        QTRY_VERIFY(timer->isActive());
        full->click();
        QTRY_VERIFY(dialog->isFullScreen() && !w->miningControlsGroup_->isVisible());
        QVERIFY(cinema->isVisible() && timer->isActive());
        QTest::keyClick(dialog, Qt::Key_Escape);
        QTRY_VERIFY(dialog->isVisible() && !dialog->isFullScreen());
        QVERIFY(w->miningControlsGroup_->isVisible());
        detach->click();
        QTRY_VERIFY(!timer->isActive());
        tabs->setCurrentWidget(w->miningTabWidget_);
        QTRY_VERIFY(timer->isActive());
        full->click();
        QTRY_VERIFY(cinema->window()->isFullScreen());
        full->click();
        QTRY_VERIFY(cinema->window() == w);
        QVERIFY(w->miningControlsGroup_->isVisible());
        QVERIFY(timer->isActive() && !w->minerCtrl_->running());
        w->isMining_ = false;
        w->setMiningOutputCinematicEnabled(false);
    }

    void discoveryIsBoundedAndSharesAreNotBlocks() {
        auto window = makeWindow();
        QVERIFY(window);
        auto* w = window.get();
        auto* cinema = w->miningCinema_;
        w->findChild<QComboBox*>("miningDisplayMode")->setCurrentIndex(1);
        w->isMining_ = true;
        w->setMiningOutputCinematicEnabled(true);
        const auto accepted = w->lblBlocksFound_->text();
        w->parseMiningOutput("Pool share accepted");
        w->parseMiningOutput("No block found");
        w->updateSv2Display("share_accepted", {{"accepted_count", 10}});
        w->updateSv2Display("share_submitted", {{"meets_block_target", false}});
        QVERIFY(!cinema->celebrating());
        w->updateSv2Display("share_submitted", {{"meets_block_target", true}});
        QVERIFY(cinema->celebrating());
        cinema->present(w->miningCinemaClock_.elapsed() + dinero::qt::kBlockFoundHighlightMs);
        QVERIFY(!cinema->celebrating());
        Q_EMIT w->minerCtrl_->blockFound("test", 123456);
        Q_EMIT w->minerCtrl_->blockFoundDetailed("test", 123456, 42, "prev", "merkle",
                                                 "utreexo", 1, 2, 3);
        QVERIFY(cinema->celebrating());
        QCOMPARE(w->lblBlocksFound_->text(), accepted);
        QCOMPARE(w->miningSessionFinds_.size(), 1);
        QVERIFY(w->miningCinematicTimer_->isActive());
        Q_EMIT w->minerCtrl_->logLine("Error: test-only diagnostic");
        auto* notice = w->findChild<QLabel*>("desktopAward");
        QVERIFY(notice && notice->isVisible() && notice->text().contains("Log"));
        QVERIFY(!notice->text().contains("test-only diagnostic"));
        auto* candidateMark = w->findChild<QLabel*>("desktopAwardMark");
        QVERIFY(candidateMark && candidateMark->isHidden());
        cinema->candidate(1000, 123456);
        cinema->present(1000 + dinero::qt::kBlockFoundHighlightMs - 1);
        QVERIFY(cinema->celebrating());
        cinema->present(1000 + dinero::qt::kBlockFoundHighlightMs);
        QVERIFY(!cinema->celebrating());
        w->mainTabs_->setCurrentIndex(0);
        w->showMiningCandidate(123457);
        QVERIFY(!cinema->celebrating());
        QVERIFY(!w->minerCtrl_->running());
        w->isMining_ = false;
    }

    void compactMiningCaptionsFitEveryLanguage() {
        namespace i18n = dinero::qt::i18n;
        for (const auto& language : i18n::AvailableLanguages()) {
            QTranslator catalog;
            if (language.code != i18n::SourceLanguageCode()) {
                QVERIFY(catalog.load(i18n::CatalogResourcePath(language.code)));
                QVERIFY(QCoreApplication::installTranslator(&catalog));
            }
            const auto remove = qScopeGuard([&] { QCoreApplication::removeTranslator(&catalog); });
            MiningCinema display(nullptr);
            display.setLayoutDirection(i18n::TextDirection(language.code));
            display.resize(320, 250);
            display.show();
            MiningCinema::Readings sample;
            sample.running = true;
            sample.hashesPerSecond = 5000000;
            for (const int columns : {3, 4}) {
                sample.acceptedShares = columns == 4 ? 123 : -1;
                display.setReadings(sample);
                int captions = 0;
                for (auto* label : display.findChildren<QLabel*>()) {
                    if (!label->buddy() || label->isHidden()) continue;
                    ++captions;
                    QVERIFY(!label->text().isEmpty());
                    const auto metrics = label->fontMetrics();
                    const auto room = label->contentsRect();
                    const QSize need = label->wordWrap()
                        ? metrics.boundingRect(room, Qt::AlignCenter | Qt::TextWordWrap, label->text()).size()
                        : QSize(metrics.horizontalAdvance(label->text()), metrics.height());
                    QVERIFY2(need.width() <= room.width() && need.height() <= room.height(),
                             qPrintable(QString("%1 / %2 (%3x%4 in %5x%6, %7)")
                                 .arg(language.code, label->text()).arg(need.width()).arg(need.height())
                                 .arg(room.width()).arg(room.height()).arg(label->fontInfo().family())));
                }
                QCOMPARE(captions, columns);
            }

        }
    }

    void digitalRainAndScoreboard() {
        MiningCinema display(nullptr);
        display.resize(992, 540);
        display.show();
        QVERIFY(QTest::qWaitForWindowExposed(&display));
        MiningCinema::Readings sample;
        sample.running = true;
        sample.source = "SOLO  /  OFFLINE DEMO";
        sample.hashesPerSecond = 42850000.;
        sample.height = 123456;
        sample.sessionSeconds = 100 * 3600 + 59;
        sample.nonce = 42;
        sample.hash = QString(64, QLatin1Char('a'));
        display.setReadings(sample);
        QCOMPARE(display.findChild<QLabel*>("cinemaSession")->text(), "100:00:59");
        display.setDensity(0);
        display.present(1000);
        const auto sparse = display.grab().toImage();
        display.setDensity(2);
        const auto dense = display.grab().toImage();
        const auto green = [](const QImage& image) {
            int count = 0;
            for (int y = 0; y < image.height()*3/4; y += 2)
                for (int x = 0; x < image.width(); x += 2) {
                    const auto c = image.pixelColor(x, y);
                    if (c.green() > 70 && c.green() - c.red() > 20) ++count;
                }
            return count;
        };
        QVERIFY(green(sparse) > 100);
        QVERIFY(green(dense) > green(sparse));
        display.candidate(1000, 123456);
        display.present(2200);
        const auto discovery = display.grab().toImage();
        const auto center = discovery.pixelColor(discovery.width()/2,
                                                  qRound(discovery.height() * .415 * 5 / 6));
        QVERIFY(center.red() > 225 && center.green() > 150 && center.blue() < 160);
        sample.reducedMotion = true;
        sample.hashesPerSecond = std::numeric_limits<double>::infinity();
        sample.height = 0;
        sample.sessionSeconds = -1;
        display.setReadings(sample);
        const auto still = display.grab().toImage();
        display.candidate(2300, 123457);
        display.present(2400);
        QVERIFY(!display.celebrating());
        QCOMPARE(display.grab().toImage(), still);
        for (const char* name : {"cinemaHashrate", "cinemaHeight", "cinemaSession"})
            QCOMPARE(display.findChild<QLabel*>(name)->text(), QStringLiteral("—"));
    }


    // The status line is the tagline only, whatever the wallet's state: it
    // used to read "Not-Mining - … - Post-Quantum Native | No wallet - enter
    // address manually or create wallet", and kept that after an address was typed.
    void statusLineIsTheTaglineInEveryWalletState() {
        auto window = makeWindow();
        QVERIFY(window);
        auto* status = window->findChild<QLabel*>("miningStatusLine");
        QVERIFY(status);
        const QString tagline = "Dinero: Real Money For Free People";
        QCOMPARE(status->text(), tagline);

        window->walletSwitchInFlight_ = false;
        window->walletRescanning_ = false;
        window->edtMiningAddress_->clear();
        window->currentWalletName_.clear();  // no wallet
        window->walletUnlocked_ = false;
        window->updateWalletUIState();
        QCOMPARE(status->text(), tagline);

        window->currentWalletName_ = "Hotel";  // a wallet, locked
        window->updateWalletUIState();
        QCOMPARE(status->text(), tagline);

        window->walletUnlocked_ = true;  // unlocked
        window->updateWalletUIState();
        QCOMPARE(status->text(), tagline);
        // What the wallet's state means for the button is still said, on the button.
        QVERIFY(!window->btnUseWalletAddr_->toolTip().isEmpty());
    }

    void useWalletSelectsFirstTaprootAddressWithoutReceiveTab() {
        auto window = makeWindow();
        QVERIFY(window);
        window->currentWalletName_ = "Hotel";
        window->walletUnlocked_ = true;
        window->walletSwitchInFlight_ = false;
        window->walletRescanning_ = false;
        window->tblAddresses_->setRowCount(0);
        window->updateWalletUIState();

        window->edtMiningAddress_->setText("din1pmanual");
        window->onSetMiningAddress();
        QVERIFY(window->miningWalletAddressPending_);
        QCOMPARE(window->edtMiningAddress_->text(), QString("din1pmanual"));

        const QJsonArray addresses{
            QJsonObject{{"address", "din1plater"}, {"account", 0}, {"change", 0}, {"index", 8}},
            QJsonObject{{"address", "din1rquantum"}, {"account", 0}, {"change", 0}, {"index", 0}},
            QJsonObject{{"address", "din1pimported"}, {"account", -1}, {"change", 0}, {"index", 0}},
            QJsonObject{{"address", "din1pchange"}, {"account", 0}, {"change", 1}, {"index", 0}},
            QJsonObject{{"address", "din1pfirst"}, {"account", 0}, {"change", 0}, {"index", 0}}
        };
        window->onRpcResult("mining.use_wallet_address", addresses);
        QVERIFY(!window->miningWalletAddressPending_);
        QCOMPARE(window->edtMiningAddress_->text(), QString("din1pfirst"));
        QCOMPARE(window->tblAddresses_->rowCount(), 0);

        // A paste made after the click wins over the delayed RPC reply.
        window->onSetMiningAddress();
        window->edtMiningAddress_->setText("din1pnewmanual");
        window->onRpcResult("mining.use_wallet_address", addresses);
        QCOMPARE(window->edtMiningAddress_->text(), QString("din1pnewmanual"));
    }

    void useWalletDoesNotFallBackToAnotherAddress() {
        auto window = makeWindow();
        QVERIFY(window);
        window->currentWalletName_ = "Hotel";
        window->walletUnlocked_ = true;
        window->walletSwitchInFlight_ = false;
        window->walletRescanning_ = false;
        window->edtMiningAddress_->setText("din1pmanual");
        window->onSetMiningAddress();
        QVERIFY(window->miningWalletAddressPending_);

        QTimer::singleShot(0, [] {
            for (QWidget* widget : QApplication::topLevelWidgets()) {
                if (auto* box = qobject_cast<QMessageBox*>(widget)) box->accept();
            }
        });
        window->onRpcResult("mining.use_wallet_address",
            QJsonArray{QJsonObject{{"address", "din1plater"},
                                   {"account", 0}, {"change", 0}, {"index", 1}}});
        QVERIFY(!window->miningWalletAddressPending_);
        QCOMPARE(window->edtMiningAddress_->text(), QString("din1pmanual"));
    }

    void buttonsSitInTheTopRightCorner() {
        auto window = makeWindow();
        QVERIFY(window);
        auto* out = output(*window);
        auto* minus = window->findChild<QPushButton*>("miningZoomOut");
        auto* plus = window->findChild<QPushButton*>("miningZoomIn");
        QVERIFY(out && minus && plus);
        QVERIFY(minus->isVisible() && plus->isVisible());
        const QRect area(out->mapTo(window.get(), QPoint(0, 0)), out->size());
        const QRect p(plus->mapTo(window.get(), QPoint(0, 0)), plus->size());
        const QRect m(minus->mapTo(window.get(), QPoint(0, 0)), minus->size());
        QVERIFY2(area.right() - p.right() <= 30, "+ is not at the right edge");
        QVERIFY2(p.top() - area.top() <= 30, "+ is not on the top line");
        QVERIFY2(m.right() < p.left() && qAbs(m.top() - p.top()) <= 2, "- should sit just left of +");
    }

    void controlsFollowOutputAcrossWideResize() {
        auto window = makeWindow();
        QVERIFY(window);
        auto* out = output(*window);
        auto* plus = window->findChild<QPushButton*>("miningZoomIn");
        auto* minus = window->findChild<QPushButton*>("miningZoomOut");
        auto* red = window->findChild<QPushButton*>("miningHashColorRed");
        QVERIFY(out && plus && minus && red);
        const int originalWidth = out->width();
        const auto atRightEdge = [&] {
            const QRect area(out->mapTo(window.get(), QPoint(0, 0)), out->size());
            const QRect button(plus->mapTo(window.get(), QPoint(0, 0)), plus->size());
            return area.right() - button.right() >= 0 && area.right() - button.right() <= 30;
        };
        window->resize(3000, 1100);
        QTRY_VERIFY(out->width() > originalWidth + 500);
        QTRY_VERIFY(atRightEdge());
        QVERIFY(red->geometry().right() < minus->geometry().left());
        QVERIFY(minus->geometry().right() < plus->geometry().left());
        window->resize(1440, 1000);
        QTRY_VERIFY(atRightEdge());
    }

    void hashColorsSwitchImmediatelyAndResetOnNewWindow() {
        auto window = makeWindow();
        QVERIFY(window);
        auto* out = output(*window);
        auto* zoom = window->findChild<QPushButton*>("miningZoomIn");
        auto* minus = window->findChild<QPushButton*>("miningZoomOut");
        QVERIFY(out && zoom && minus);
        QCOMPARE(out->grab().toImage().pixelColor(out->width() / 2, 10), QColor("#000000"));
        const struct { const char* name; quint32 rgb; } choices[] = {
            {"miningHashColorGreen", 0x00ff00},
            {"miningHashColorBlue", 0x489cff},
            {"miningHashColorWhite", 0xffffff},
            {"miningHashColorRed", 0xff5050},
        };
        QPushButton* previous = nullptr;
        for (const auto& choice : choices) {
            auto* button = window->findChild<QPushButton*>(choice.name);
            QVERIFY(button);
            QVERIFY(button->isVisible());
            QCOMPARE(button->size(), QSize(12, 20));
            QCOMPARE(button->iconSize(), QSize(12, 12));
            QVERIFY(button->x() > out->width() / 2);
            QVERIFY(button->geometry().right() < minus->geometry().left());
            QCOMPARE(button->y(), zoom->y());
            // QImage uses physical pixels, including at 150% and 200% zoom.
            const auto swatch = button->grab().toImage();
            const QColor center = swatch.pixelColor(swatch.width() / 2, swatch.height() / 2);
            QCOMPARE(center.red(), int((choice.rgb >> 16) & 0xff));
            QCOMPARE(center.green(), int((choice.rgb >> 8) & 0xff));
            QCOMPARE(center.blue(), int(choice.rgb & 0xff));
            if (previous) {
                QVERIFY(previous->geometry().right() < button->geometry().left());
                QVERIFY(button->geometry().left() - previous->geometry().right() <= 2);
            }
            previous = button;
        }
        QCOMPARE(window->miningHashColorRgb_, 0x00ff00u);
        QVERIFY(window->findChild<QPushButton*>("miningHashColorGreen")->isChecked());
        for (const auto& choice : choices) {
            auto* button = window->findChild<QPushButton*>(choice.name);
            QTest::mouseClick(button, Qt::LeftButton);
            QCOMPARE(window->miningHashColorRgb_, choice.rgb);
            QVERIFY(button->isChecked());
        }
        QTest::mouseClick(window->findChild<QPushButton*>("miningHashColorRed"), Qt::LeftButton);
        QCOMPARE(window->miningHashColorRgb_, 0xff5050u);
        window.reset();

        auto again = makeWindow();
        QVERIFY(again);
        QCOMPARE(again->miningHashColorRgb_, 0x00ff00u);
        QVERIFY(again->findChild<QPushButton*>("miningHashColorGreen")->isChecked());
    }

    void buttonsChangeTheTextSizeAndRememberIt() {
        {
            auto window = makeWindow();
            QVERIFY(window);
            auto* out = output(*window);
            QCOMPARE(fontPx(out), 10);
            QTest::mouseClick(window->findChild<QPushButton*>("miningZoomIn"), Qt::LeftButton);
            QCOMPARE(fontPx(out), 11);
            QTest::mouseClick(window->findChild<QPushButton*>("miningZoomOut"), Qt::LeftButton);
            QTest::mouseClick(window->findChild<QPushButton*>("miningZoomOut"), Qt::LeftButton);
            QCOMPARE(fontPx(out), 9);
            QCOMPARE(out->font().pixelSize(), 9);  // the stylesheet sets it in px
        }
        auto again = makeWindow();
        QVERIFY(again);
        QCOMPARE(fontPx(output(*again)), 9);  // remembered across launches
    }

    void sizeStaysWithinReadableBounds() {
        auto window = makeWindow();
        QVERIFY(window);
        auto* plus = window->findChild<QPushButton*>("miningZoomIn");
        auto* minus = window->findChild<QPushButton*>("miningZoomOut");
        for (int i = 0; i < 20; ++i) QTest::mouseClick(minus, Qt::LeftButton);
        QCOMPARE(fontPx(output(*window)), 6);
        QVERIFY(!minus->isEnabled());
        for (int i = 0; i < 30; ++i) QTest::mouseClick(plus, Qt::LeftButton);
        QCOMPARE(fontPx(output(*window)), 18);
        QVERIFY(!plus->isEnabled());
    }

    void commandPlusAndMinusWorkOnTheMiningOutput() {
        auto window = makeWindow();
        QVERIFY(window);
        auto* out = output(*window);
        out->setFocus();
        QCoreApplication::processEvents();
        QTest::keyClick(out, Qt::Key_Plus, Qt::ControlModifier);   // Cmd + on macOS
        QCOMPARE(fontPx(out), 11);
        QTest::keyClick(out, Qt::Key_Equal, Qt::ControlModifier);  // Cmd = (the + key unshifted)
        QCOMPARE(fontPx(out), 12);
        QTest::keyClick(out, Qt::Key_Minus, Qt::ControlModifier);  // Cmd -
        QCOMPARE(fontPx(out), 11);
    }
};
#ifdef Q_OS_WIN
// QtTest can route its default Windows output to the debugger. Preserve
// failed assertions for CTest even on runners without an attached console.
int main(int argc, char** argv) {
    QApplication app(argc, argv);
    app.setAttribute(Qt::AA_Use96Dpi, true);
    MiningOutputZoomTest test;
    if (argc > 1) return QTest::qExec(&test, argc, argv);
    QTemporaryDir dir;
    if (!dir.isValid()) return QTest::qExec(&test, argc, argv);
    QFile log(dir.filePath("mining.txt"));
    auto args = app.arguments();
    args << "-o" << log.fileName() + ",txt";
    const int result = QTest::qExec(&test, args);
    if (result != 0 && log.open(QIODevice::ReadOnly)) {
        const auto data = log.readAll();
        std::fwrite(data.constData(), 1, data.size(), stderr);
    }
    return result;
}
#else
QTEST_MAIN(MiningOutputZoomTest)
#endif
#include "test_mining_output_zoom.moc"
