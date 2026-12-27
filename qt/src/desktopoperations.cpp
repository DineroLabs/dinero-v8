// Copyright (c) 2026 The Dinero Developers
// Distributed under the MIT software license, see the accompanying file COPYING.
#include "desktopshell.h"
#include "nodeicon.h"
#include "desktopstyle.h"
#include "mainwindow.h"
#include "miningcinema.h"
#include "miningdropdown.h"
#include "dinerosign.h"
#include <QActionGroup>
#include <QMenu>
#include <QSettings>
#include <QTextEdit>
#include "connection_manager.h"
#include "inforow.h"
#include "mynodedashboard.h"
#include <QBoxLayout>
#include <QComboBox>
#include <QCompleter>
#include <QFontDatabase>
#include <QPlainTextEdit>
#include <QShortcut>
#include <QDateTime>
#include <QDialog>
#include <QFrame>
#include <QLabel>
#include <QLineEdit>
#include <QLinearGradient>
#include <QPainter>
#include <QPainterPath>
#include <QPushButton>
#include <QScrollArea>
#include <QTableWidget>
#include <QTextDocumentFragment>
#include <QTimer>
#include <algorithm>
#include <cmath>
#include <numeric>

namespace {
QString rateText(double hashes) {
    if (hashes >= 1e9) return DesktopShell::tr("%1 GH/s").arg(hashes/1e9, 0, 'f', 2);
    if (hashes >= 1e6) return DesktopShell::tr("%1 MH/s").arg(hashes/1e6, 0, 'f', 2);
    if (hashes >= 1e3) return DesktopShell::tr("%1 kH/s").arg(hashes/1e3, 0, 'f', 2);
    return DesktopShell::tr("%1 H/s").arg(hashes, 0, 'f', 1);
}

// Keep the series on the mining page so moving it to a window preserves it.
class RatePlot final : public QWidget {
    static constexpr int capacity = 90;
    QVector<double> data;
public:
    RatePlot() {
        setObjectName("miningRatePlot");
        setMinimumSize(68, 30);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
        setAccessibleName(DesktopShell::tr("Local hashrate, most recent 90 samples"));
        describe();
    }
    void sample(double value) {
        if (!std::isfinite(value) || value <= 0) {
            if (data.isEmpty()) return;
            data.clear();
        } else {
            data.append(value);
            if (data.size() > capacity) data.removeFirst();
        }
        describe();
        update();
    }
private:
    void describe() {
        QString text = accessibleName();
        if (!data.isEmpty()) {
            const auto average = std::accumulate(data.cbegin(), data.cend(), 0.) / data.size();
            text += QLatin1Char('\n') + DesktopShell::tr("Now %1 · Average %2")
                                           .arg(rateText(data.last()), rateText(average));
        }
        setToolTip(text);
        setAccessibleDescription(text);
    }
    void paintEvent(QPaintEvent*) override {
        if (data.isEmpty()) return;
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const QColor ink(DesktopStyle::light() ? "#a64909" : "#ffab55");
        const QRectF box = QRectF(rect()).adjusted(1, 5, -6, -5);
        // Keep the time axis fixed during startup. A minimum 10% range keeps
        // small fluctuations from looking like large changes in speed.
        const auto [lo, hi] = std::minmax_element(data.cbegin(), data.cend());
        const double span = std::max(*hi - *lo, *hi * .10);
        const double mid = *lo + (*hi - *lo) / 2;
        const double step = box.width() / (capacity - 1);
        QPainterPath line;
        for (int i = 0; i < data.size(); ++i) {
            const QPointF point(box.right() - (data.size() - 1 - i) * step,
                                box.center().y() - (data[i] - mid) / span * box.height());
            if (i == 0) line.moveTo(point);
            else line.lineTo(point);
        }
        const auto last = line.currentPosition();
        auto area = line;
        area.lineTo(last.x(), height());
        area.lineTo(line.elementAt(0).x, height());
        QLinearGradient fade(0, box.top(), 0, height());
        QColor tint = ink;
        tint.setAlpha(68);
        fade.setColorAt(0, tint);
        tint.setAlpha(0);
        fade.setColorAt(1, tint);
        p.fillPath(area, fade);
        p.setPen(QPen(ink, 1.6, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        p.drawPath(line);
        p.setPen(Qt::NoPen);
        tint.setAlpha(48);
        p.setBrush(tint);
        p.drawEllipse(last, 5, 5);
        p.setBrush(ink);
        p.drawEllipse(last, 2.6, 2.6);
    }
};

class MiningReading final : public QLabel {
public:
    QSize minimumSizeHint() const override {
        return {qMin(96, sizeHint().width()), sizeHint().height()};
    }
    void paintEvent(QPaintEvent* event) override {
        if (width() >= sizeHint().width()) return QLabel::paintEvent(event);
        QPainter p(this);
        p.setPen(palette().windowText().color());
        p.drawText(contentsRect(), Qt::AlignLeading | Qt::AlignVCenter,
                   fontMetrics().elidedText(text(), Qt::ElideRight, contentsRect().width()));
    }
};

QIcon miningWindowIcon(bool fullscreen, bool restore) {
    QPixmap glyph(48, 48);
    glyph.fill(Qt::transparent);
    QPainter p(&glyph);
    p.setRenderHint(QPainter::Antialiasing);
    p.setWindow(0, 0, 24, 24);
    p.setPen(QPen(QColor("#96a8ba"), 2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    if (fullscreen) {
        p.translate(12, 12);
        for (int i = 0; i < 4; ++i) {
            p.drawPolyline(QPolygonF{{3, -9}, restore ? QPointF(3, -3) : QPointF(9, -9), {9, -3}});
            p.rotate(90);
        }
    } else {
        p.drawPolyline(QPolygonF{{10, 4}, {4, 4}, {4, 20}, {20, 20}, {20, 14}});
        p.drawLine(11, 13, 21, 3);
        if (restore) p.drawPolyline(QPolygonF{{11, 6}, {11, 13}, {18, 13}});
        else p.drawPolyline(QPolygonF{{14, 3}, {21, 3}, {21, 10}});
    }
    p.end();
    return QIcon(glyph);
}

QString plain(QLabel* l) {
    if(!l)return {};
    auto raw=l->text();
    return Qt::mightBeRichText(raw)?QTextDocumentFragment::fromHtml(raw).toPlainText():raw;
}
}

void DesktopShell::buildOperations(){
    if(auto* view=qobject_cast<QScrollArea*>(win->explorerWindow_)){
        if(auto* stack=qobject_cast<QVBoxLayout*>(view->widget()->layout())){
            auto* row=new QHBoxLayout;
            row->addWidget(label(tr("Recent lookups")));
            lookups=new QComboBox;
            lookups->setObjectName("desktopLookups");
            lookups->setAccessibleName(tr("Explorer history for this session"));
            lookups->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
            lookups->setPlaceholderText(tr("This session only"));
            row->addWidget(lookups,1);
            auto* clear=button(tr("Clear"),"clearLookups",[this]{ lookups->clear(); });
            row->addWidget(clear);
            connect(lookups,&QComboBox::textActivated,this,[this](QString query){
                win->edtBlockHash_->setText(query);
                win->onRefreshBlocks();
            });
            stack->insertLayout(0,row);
        }
    }
    auto* mining=page("Mining");
    if(!mining)return;
    auto* stack=qobject_cast<QVBoxLayout*>(mining->layout());
    if(!stack)return;
    if (!win->txtMiningOutput_) return;
    auto* cinema = win->miningCinema_ = new MiningCinema(mining);
    stack->addWidget(cinema, 10);

    auto* bar = card("miningToolbar");
    bar->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    auto* grid = new QGridLayout(bar);
    grid->setContentsMargins(11, 5, 7, 5);
    grid->setSpacing(5);
    auto* summary = new QWidget;
    summary->setObjectName("miningSummary");
    miningSummary = summary;
    auto* stats = new QGridLayout(summary);
    stats->setContentsMargins(0, 0, 0, 0);
    stats->setVerticalSpacing(0);
    stats->setHorizontalSpacing(12);
    miningCaption = label(tr("LOCAL MINING"), "miningCaption");
    rate = label({}, "desktopRate");
    stats->addWidget(miningCaption, 0, 0);
    stats->addWidget(rate, 1, 0);
    auto* plot = new RatePlot;
    stats->addWidget(plot, 0, 1, 2, 1);
    stats->setColumnStretch(1, 1);
    auto* readings = new QVBoxLayout;
    readings->setSpacing(1);
    readings->setContentsMargins(0, 0, 6, 0);
    thermal = new MiningReading;
    thermal->setObjectName("desktopThermal");
    maturing = new MiningReading;
    maturing->setObjectName("miningMaturity");
    for (auto* reading : {thermal.data(), maturing.data()}) {
        reading->setTextFormat(Qt::PlainText);
        readings->addWidget(reading);
    }
    stats->addLayout(readings, 0, 2, 2, 1);
    auto* sample = new QTimer(plot);
    connect(sample, &QTimer::timeout, plot, [this, plot] {
        plot->sample(win->isMiningLocal() ? win->currentHashrate() : 0.);
    });
    sample->start(1000);
    grid->addWidget(summary, 0, 0);
    grid->setColumnStretch(0, 1);
    miningBrand = new DineroWordmark;
    miningBrand->setObjectName("miningBrand");
    miningBrand->hide();
    grid->addWidget(miningBrand, 0, 0, Qt::AlignLeft);

    QSettings prefs;
    auto* mode = new MiningDropdown<QComboBox>;
    mode->setObjectName("miningDisplayMode");
    mode->setAccessibleName(tr("Mining display"));
    mode->addItem(tr("Classic Matrix"));
    mode->addItem(tr("Matrix Immersive"));
    mode->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    mode->setCurrentIndex(prefs.value("mining/immersive", false).toBool() ? 1 : 0);
    grid->addWidget(mode, 0, 1);

    auto* effects = new MiningDropdown<QPushButton>;
    effects->setText(tr("Effects"));
    effects->setObjectName("miningEffects");
    effects->setAutoDefault(false);
    effects->setToolTip(tr("Digital rain density and frame rate"));
    auto* menu = new QMenu(effects);
    effects->setMenu(menu);
    auto* density = new QActionGroup(menu);
    menu->addSection(tr("Rain density"));
    const QStringList levels{tr("Sparse"), tr("Balanced"), tr("Dense")};
    const int savedDensity = prefs.value("mining/rainDensity", 1).toInt();
    cinema->setDensity(savedDensity >= 0 && savedDensity < levels.size() ? savedDensity : 1);
    for (int i = 0; i < levels.size(); ++i) {
        auto* action = menu->addAction(levels[i]);
        action->setObjectName(QString("miningDensity%1").arg(i));
        action->setCheckable(true);
        density->addAction(action);
        action->setChecked(cinema->density() == i);
        connect(action, &QAction::triggered, this, [cinema, i] {
            cinema->setDensity(i);
            QSettings().setValue("mining/rainDensity", i);
        });
    }
    menu->addSection(tr("Frame rate"));
    auto* fpsGroup = new QActionGroup(menu);
    const QList<int> rates{5, 12, 20, 30};
    const int savedRate = prefs.value("mining/cinemaFps", 12).toInt();
    win->miningCinemaFps_ = rates.contains(savedRate) ? savedRate : 12;
    for (const int fps : rates) {
        auto* action = menu->addAction(tr("%1 fps").arg(fps));
        action->setObjectName(QString("miningFps%1").arg(fps));
        action->setCheckable(true);
        fpsGroup->addAction(action);
        action->setChecked(fps == win->miningCinemaFps_);
        connect(action, &QAction::triggered, this, [this, fps] {
            QSettings().setValue("mining/cinemaFps", fps);
            win->miningCinemaFps_ = fps;
            win->setMiningOutputCinematicEnabled(win->isMining_);
        });
    }
    grid->addWidget(effects, 0, 2);

    // Keep the original read-only console and its history in the same layout.
    // Changing the display never starts, stops or reconfigures a worker.
    auto* log = new QPushButton(tr("Log"));
    log->setAutoDefault(false);
    log->setCheckable(true);
    log->setObjectName("miningLogToggle");
    grid->addWidget(log, 0, 3);
    const auto display = [this, mode, log, effects, cinema] {
        const bool immersive = mode->currentIndex() == 1;
        win->miningLogOnly_ = log->isChecked();
        const bool showCinema = immersive && !win->miningLogOnly_;
        effects->setVisible(immersive);
        effects->setEnabled(showCinema);
        log->setToolTip(win->miningLogOnly_ ? tr("Back to display")
                                            : tr("Show the original miner log without animation"));
        win->txtMiningOutput_->setVisible(!showCinema);
        cinema->setVisible(showCinema);
        win->setMiningOutputCinematicEnabled(win->isMining_);
    };
    connect(mode, &QComboBox::currentIndexChanged, this, [display, mode] {
        QSettings().setValue("mining/immersive", mode->currentIndex() == 1);
        display();
    });
    connect(log, &QPushButton::toggled, this, display);
    display();

    detachButton = button({}, "desktopDetach", [this] {
        if (minerWindow) minerWindow->close();
        else detachMining();
    });
    grid->addWidget(detachButton, 0, 4);
    fullscreenButton = button({}, "desktopFullScreen", [this] { detachMining(true); });
    grid->addWidget(fullscreenButton, 0, 5);
    for (auto* action : {detachButton.data(), fullscreenButton.data()}) {
        action->setIconSize(QSize(18, 18));
        action->setFixedSize(30, 30);
    }
    mode->setFixedHeight(30);
    effects->setFixedHeight(30);
    log->setFixedHeight(30);
    setMiningFullscreenUi(false);
    // The same candidate mark is visible in log and reduced-motion modes.
    auto* notice = new QHBoxLayout;
    awardMark = label({}, "desktopAwardMark");
    awardMark->setPixmap(QPixmap(QStringLiteral(":/wallet-icons/dinero-small.png")));
    awardMark->hide();
    notice->addWidget(awardMark);
    award = label({}, "desktopAward");
    award->setWordWrap(true);
    award->hide();
    noticeExpiry = new QTimer(award);
    noticeExpiry->setSingleShot(true);
    connect(noticeExpiry, &QTimer::timeout, award.data(), &QLabel::hide);
    connect(noticeExpiry, &QTimer::timeout, awardMark.data(), &QLabel::hide);
    notice->addWidget(award, 1);
    grid->addLayout(notice, 1, 0, 1, 6);
    stack->insertWidget(0, bar);
}

void DesktopShell::recordLookup(const QString& query){
    if(!lookups || private_ || query.isEmpty() || query.size()>256)return;
    const int prior=lookups->findText(query);
    if(prior>=0)lookups->removeItem(prior);
    lookups->insertItem(0,query);
    while(lookups->count()>20)lookups->removeItem(20);
    lookups->setCurrentIndex(-1);
}

void DesktopShell::blockFound(){
    notify(tr("Block candidate found"));
    if(!award)return;
    award->setText(tr("Block candidate found  ·  Acceptance requires node confirmation"));
    awardMark->show();
    award->setVisible(true);
    noticeExpiry->start(8500);
}

void DesktopShell::miningAlert() {
    if (!award) return;
    awardMark->hide();
    // Do not project raw logs, payout addresses or local paths on screen.
    award->setText(tr("Miner reported a problem  ·  Open Log for details"));
    award->show();
    noticeExpiry->start(12000);
}

void DesktopShell::refreshed(){
    const bool online=win->connectionMgr_ && win->connectionMgr_->isConnected();
    const auto status=online?tr("Connected"):tr("Disconnected");
    if(!prevNetwork.isEmpty()&&status!=prevNetwork)notify(online?tr("Node reconnected"):tr("Node disconnected"));
    prevNetwork=status;
    const auto info=online ? tr("Block %1   ·   %2   ·   %3")
        .arg(win->lblHeight_->valueText(),plain(win->lblPeersCount_),plain(win->lblSyncProgress_))
        : tr("Waiting for node data");
    nodeLine->setText("  "+status+"   ·   "+info);
    nodeLine->setToolTip(nodeLine->text());
    const bool changing=win->walletSwitchInFlight_;
    const bool bound=!changing&&(!win->currentWalletName_.isEmpty()||win->walletBalanceAccepted_);
    const bool ready=bound&&win->walletBalanceAccepted_&&!win->walletBalanceUnavailable_;
    identity->setText(changing?tr("Switching wallet…"):!bound?tr("No wallet selected"):win->currentWalletName_.isEmpty()?tr("Default wallet"):win->currentWalletName_);
    identity->setToolTip(Qt::mightBeRichText(identity->text())
        ? Qt::convertFromPlainText(identity->text()) : identity->text());
    if(balance){
        balance->setText(ready || (win->checkingRecoveredHistory_ && !win->walletRecoveryUnlockNeeded_)
            ? plain(win->lblBalance_) : !bound?tr("Awaiting wallet"):win->walletBalanceUnavailable_?tr("Balance unavailable"):tr("Checking balance…"));
        if(ready){
            const auto time=QDateTime::fromMSecsSinceEpoch(win->walletBalanceVerifiedAtMs_).toString("yyyy-MM-dd hh:mm:ss");
            hint->setText((online ? tr("Updated %1  ·  May include locked funds")
                                   : tr("Offline · Last checked %1  ·  May include locked funds")).arg(time));
        }else hint->setText(bound?tr("Waiting for a current wallet balance"):tr("Open a wallet to view your balance"));
    }
    if(latest){
        auto* table=win->tblTransactions_;
        int last=-1;
        if(ready)for(int i=0;i<table->rowCount();i++) {
            auto* time=table->item(i,0);
            if(time && (last<0||time->data(Qt::UserRole).toLongLong()>table->item(last,0)->data(Qt::UserRole).toLongLong()))last=i;
        }
        QStringList parts;
        if(last>=0)for(int c:{0,1,2,3,5})if(table->item(last,c))parts<<table->item(last,c)->text();
        latest->setText(parts.isEmpty()?tr("Open Activity to load transactions"):tr("Latest loaded   ·   %1").arg(parts.join("   ")));
    }
    if(rate){
        const double hashes=win->currentHashrate();
        const bool measured=win->isMiningLocal()&&std::isfinite(hashes)&&hashes>0.;
        const bool pool = win->isMining_ && (win->activeMinerType_.startsWith("sv2_pool") ||
                                            win->activeMinerType_ == "stratum_worker");
        miningCaption->setText(pool ? MainWindow::tr("POOL MINING") : tr("LOCAL MINING"));
        rate->setText(!win->isMiningLocal() ? tr("Idle")
            : pool && !win->poolChannelOpen_ ? QStringLiteral("—")
            : !measured ? tr("Measuring…") : rateText(hashes));
        QStringList available, details;
        const auto addSensor = [&](QLabel* sensor, bool valid) {
            const auto value = plain(sensor).simplified();
            if (value.isEmpty() || value.contains("--")) return;
            details << value;
            if (valid) available << value;
        };
        addSensor(win->lblCpuTemp_, plain(win->lblCpuTemp_) != MainWindow::tr("Temp: unavailable"));
        addSensor(win->lblPowerStatus_, true);
        const bool gpuSensor = win->overviewGpuTempAvailable_ || win->overviewGpuFanAvailable_;
        addSensor(win->lblGpuThermalsOverview_, gpuSensor && !pool);
        thermal->setText(available.join("   ·   "));
        thermal->setToolTip(details.join('\n'));
        thermal->setVisible(!available.isEmpty());
        if (pool) {
            QStringList readings;
            if (gpuSensor) readings << plain(win->lblGpuThermalsOverview_).simplified();
            readings << (win->miningCinema_->isHidden() ? win->poolRewardSummary()
                                                        : win->cmbMiningMode_->currentText());
            maturing->setText(readings.join("   ·   "));
        } else {
            maturing->setText(plain(win->lblRewardsMaturing_).simplified());
        }
        maturing->setToolTip(maturing->text());
        maturing->setVisible(!maturing->text().isEmpty());
        if (DesktopStyle::reducedMotion() && win->isMining_ && win->miningOutputVisible())
            win->updateMiningCinemaReadings();
    }
}

void DesktopShell::openNode(){
    if(nodeWindow){nodeWindow->showNormal();nodeWindow->raise();nodeWindow->activateWindow();return;}
    using namespace dinero::qt::dashboard;
    auto* panel=new MyNodeDashboard(win->rpc_,win);
    nodeWindow=panel;
    panel->setWindowFlag(Qt::Window);
    panel->setAttribute(Qt::WA_DeleteOnClose);
    panel->setWindowTitle(tr("Dinero · My node"));
    panel->setWindowIcon(nodeIcon(QColor("#ffab52")));
    panel->setObjectName("desktopNode");
    panel->setLocalMiningProvider([owner=win]{
        LocalMiningState s;
        s.active=owner->isMiningLocal();
        s.miner_type=owner->activeMinerType();
        s.hashrate=owner->currentHashrate();
        s.app_uptime=std::chrono::seconds(owner->appUptimeSeconds());
        return s;
    });
    panel->resize(660,780);
    panel->show();
    panel->start();
}

void DesktopShell::setMiningFullscreenUi(bool fullscreen) {
    if (!miningSummary) return;
    miningSummary->setVisible(!fullscreen);
    miningBrand->setVisible(fullscreen);
    win->miningControlsGroup_->setVisible(!fullscreen);
    win->updatePoolReadout();
    detachButton->setVisible(!fullscreen);
    detachButton->setIcon(miningWindowIcon(false, !minerWindow.isNull()));
    detachButton->setAccessibleName(minerWindow ? tr("Reattach") : tr("Detach"));
    detachButton->setToolTip(detachButton->accessibleName());
    fullscreenButton->setIcon(miningWindowIcon(true, fullscreen));
    fullscreenButton->setAccessibleName(fullscreen ? tr("Exit full screen") : tr("Full screen"));
    fullscreenButton->setToolTip(fullscreen ? tr("Exit full screen (Esc)") : tr("Full screen"));
}

void DesktopShell::exitMiningFullscreen() {
    if (!minerWindow) return;
    if (minerWindow->isFullScreen() && returnToDetached) minerWindow->showNormal();
    else minerWindow->close();
}

void DesktopShell::detachMining(bool large) {
    if (minerWindow) {
        if (large && minerWindow->isFullScreen()) {
            exitMiningFullscreen();
            return;
        }
        if (large) {
            returnToDetached = true;
            minerWindow->showFullScreen();
        } else if (minerWindow->isFullScreen() || minerWindow->isMinimized()) {
            minerWindow->showNormal();
        }
        minerWindow->raise();
        minerWindow->activateWindow();
        return;
    }
    auto* slot = qobject_cast<QScrollArea*>(win->miningTabWidget_);
    if (!slot || !slot->widget() || !miningSummary) { navigate("Mining"); return; }
    auto* dialog = new QDialog(win, Qt::Window);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setObjectName("desktopMiningWindow");
    dialog->setWindowTitle(tr("Dinero · Mining"));
    auto* layout = new QVBoxLayout(dialog);
    layout->setContentsMargins(0, 0, 0, 0);
    auto* view = new QScrollArea;
    view->setFrameShape(QFrame::NoFrame);
    view->setWidgetResizable(true);
    view->setWidget(slot->takeWidget());
    layout->addWidget(view);
    minerWindow = dialog;
    returnToDetached = false;
    setMiningFullscreenUi(large);
    auto* escape = new QShortcut(QKeySequence(Qt::Key_Escape), dialog);
    connect(escape, &QShortcut::activated, this, &DesktopShell::exitMiningFullscreen);
    auto* back = button(tr("Return mining here"), "desktopReturnMining", [dialog] { dialog->close(); });
    slot->setWidget(back);
    connect(dialog, &QDialog::finished, this, [this, view, slot] {
        if (auto* old = slot->takeWidget()) old->deleteLater();
        minerWindow = nullptr;
        setMiningFullscreenUi(false);
        slot->setWidget(view->takeWidget());
        win->setMiningOutputCinematicEnabled(win->isMining_);
    });
    dialog->resize(1120, 750);
    if (large) dialog->showFullScreen();
    else dialog->show();
    win->setMiningOutputCinematicEnabled(win->isMining_);
}

void DesktopShell::diagnostics() {
    if(console){console->raise();console->activateWindow();return;}
    console=new QDialog(win);
    console->setWindowTitle(tr("Dinero · Diagnostics"));
    console->setObjectName("desktopConsole");
    console->setAttribute(Qt::WA_DeleteOnClose);
    console->resize(630,440);
    auto* layout=new QVBoxLayout(console);
    auto* intro=label(tr("Read-only local status. No wallet data or arguments. Use the arrow keys for this session’s history."));
    intro->setWordWrap(true);
    layout->addWidget(intro);
    auto* output=new QPlainTextEdit;
    output->setObjectName("desktopDiagnosticsResult");
    output->setAccessibleName(tr("Diagnostic results"));
    output->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    output->setReadOnly(true);
    output->setMaximumBlockCount(240);
    layout->addWidget(output);
    const QStringList commands={"help","status","chain","peers","utreexo","mining","mempool","clear"};
    auto* row=new QHBoxLayout;
    auto* query=new QLineEdit;
    query->setObjectName("desktopCommand");
    query->setLayoutDirection(Qt::LeftToRight);
    query->setClearButtonEnabled(true);
    query->setPlaceholderText(commands.join(" · "));
    query->setAccessibleName(tr("Diagnostic command"));
    auto* completions=new QCompleter(commands,query);
    completions->setCaseSensitivity(Qt::CaseInsensitive);
    completions->setCompletionMode(QCompleter::InlineCompletion);
    query->setCompleter(completions);
    row->addWidget(query,1);
    auto* run=button(tr("Run"),"desktopRunDiagnostic",[this,query,output,commands]{
        const auto cmd=query->text().trimmed().toLower();
        query->clear();
        if(!commands.contains(cmd)){
            output->appendPlainText(tr("Unknown command. Enter help to list the local commands."));
            return;
        }
        if(cmd=="clear"){
            output->clear();
            query->setProperty("recent",QStringList());
            query->setProperty("position",0);
            return;
        }
        auto recent=query->property("recent").toStringList();
        recent.removeAll(cmd);
        recent.append(cmd);
        query->setProperty("recent",recent);
        query->setProperty("position",recent.size());
        const bool online=win->connectionMgr_&&win->connectionMgr_->isConnected();
        QString result;
        if(cmd=="help")result=commands.join("  ");
        else if(cmd=="mining")result=rate?rate->text():tr("Unavailable");
        else if(!online)result=tr("Node disconnected. Current data unavailable.");
        else if(cmd=="status")result=nodeLine->text().trimmed();
        else if(cmd=="chain")result=tr("Blocks %1 · Headers %2 · %3").arg(
            win->lblHeight_->valueText(),win->lblHeaders_->valueText(),plain(win->lblSyncProgress_));
        else if(cmd=="utreexo")result=plain(win->lblUtreexoHealth_)+"  "+plain(win->lblUtreexoState_);
        else if(cmd=="peers")result=plain(win->lblPeersCount_);
        else if(cmd=="mempool")result=plain(win->lblMempoolSize_)+"  "+plain(win->lblMempoolBytes_);
        output->appendPlainText(QTime::currentTime().toString("hh:mm:ss")+"  "+cmd+"\n"+
            (result.trimmed().isEmpty()?tr("Unavailable"):result));
    });
    row->addWidget(run);
    connect(query,&QLineEdit::returnPressed,run,&QPushButton::click);
    for(auto key:{Qt::Key_Up,Qt::Key_Down}){
        auto* shortcut=new QShortcut(QKeySequence(key),query);
        shortcut->setContext(Qt::WidgetShortcut);
        connect(shortcut,&QShortcut::activated,query,[query,key]{
            const auto recent=query->property("recent").toStringList();
            const int i=qBound(0,query->property("position").toInt()+(key==Qt::Key_Up?-1:1),int(recent.size()));
            query->setProperty("position",i);
            query->setText(recent.value(i));
        });
    }
    layout->addLayout(row);
    console->show();
    query->setFocus();
    query->setText("help");
    run->click();
}
