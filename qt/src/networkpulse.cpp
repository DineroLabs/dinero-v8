// Copyright (c) 2026 The Dinero Developers
// Distributed under the MIT software license, see the accompanying file COPYING.
#include "networkpulse.h"

#include "desktopstyle.h"
#include "peerheightsemantics.h"
#include "scoreboardlabel.h"

#include <QDateTime>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QHelpEvent>
#include <QLocale>
#include <QMouseEvent>
#include <QPainter>
#include <QProgressBar>
#include <QPushButton>
#include <QToolTip>
#include <QVBoxLayout>

#include <cmath>

namespace {
constexpr int kKeptBlocks = 16;
constexpr qreal kTile = 92, kLink = 14, kTop = 6, kTall = 74;
constexpr qint64 kOldTip = 2 * 60 * 60;  // seconds; blocks come about once a minute

QColor shade(const char* night, const char* day) { return QColor(DesktopStyle::light() ? day : night); }

// 42 s, 3 min, 5 h: the same in every language.
QString age(qint64 seconds) {
    if (seconds < 60) return QStringLiteral("%1 s").arg(seconds);
    if (seconds < 3600) return QStringLiteral("%1 min").arg(seconds / 60);
    if (seconds < 86400) return QStringLiteral("%1 h").arg(seconds / 3600);
    return QStringLiteral("%1 d").arg(seconds / 86400);
}

QString clock(qint64 seconds) {
    const auto tail = QStringLiteral("%1:%2").arg(seconds / 60 % 60, seconds < 3600 ? 1 : 2, 10, QLatin1Char('0'))
                          .arg(seconds % 60, 2, 10, QLatin1Char('0'));
    return seconds < 3600 ? tail : QStringLiteral("%1:%2").arg(seconds / 3600).arg(tail);
}

// A button as large as what is laid out in it.
class PeersButton final : public QPushButton {
public:
    QSize sizeHint() const override { return layout() ? layout()->sizeHint() : QPushButton::sizeHint(); }
    QSize minimumSizeHint() const override { return sizeHint(); }
};

qint64 since(qint64 time) { return qMax<qint64>(0, QDateTime::currentSecsSinceEpoch() - time); }

QString din(double amount) {
    auto text = QString::number(amount, 'f', 2);
    while (text.endsWith(QLatin1Char('0'))) text.chop(1);
    if (text.endsWith(QLatin1Char('.'))) text.chop(1);
    return QStringLiteral("+%1 DIN").arg(text);
}
}

BlockRibbon::BlockRibbon(QWidget* parent) : QWidget(parent) {
    setObjectName("overviewBlockRibbon");
    setAccessibleName(tr("Newest blocks"));
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    setMouseTracking(true);
    setStyleSheet("background:transparent;");
    slide_.setDuration(450);
    slide_.setEasingCurve(QEasingCurve::OutCubic);
    glow_.setDuration(6000);
    for (auto* animation : {&slide_, &glow_}) {
        animation->setStartValue(1.0);
        animation->setEndValue(0.0);
        connect(animation, &QVariantAnimation::valueChanged, this, [this] { update(); });
    }
}

void BlockRibbon::setTip(int height, Next next) {
    const bool found = next == Next::Searching && next_ == Next::Searching && tip_ >= 0 && height == tip_ + 1;
    next_ = next;
    if (height != tip_) {
        slide_.stop();
        glow_.stop();
        tip_ = height;
        // Blocks above the tip are gone after a chain change.
        blocks_.erase(blocks_.upperBound(tip_), blocks_.end());
        while (blocks_.size() > kKeptBlocks) blocks_.erase(blocks_.begin());
        if (found && isVisible() && !DesktopStyle::reducedMotion()) {
            slide_.start();
            glow_.start();
        }
        setAccessibleDescription(describe(tip_));
    }
    update();
}

void BlockRibbon::setBlock(const Block& block) {
    if (block.height < 0 || block.height > tip_ || block.height <= tip_ - kKeptBlocks) return;
    blocks_.insert(block.height, block);
    if (block.height == tip_) setAccessibleDescription(describe(tip_));
    update();
}

void BlockRibbon::setRewards(const QHash<int, double>& rewards) {
    rewards_ = rewards;
    update();
}

void BlockRibbon::clear() {
    slide_.stop();
    glow_.stop();
    blocks_.clear();
    tip_ = -1;
    next_ = Next::Hidden;
    setAccessibleDescription({});
    update();
}

int BlockRibbon::visibleBlocks() const {
    return tip_ < 0 ? 0 : qMin(tip_ + 1, qMax(1, int((width() - 2 - kTile) / (kTile + kLink))));
}

QRectF BlockRibbon::tile(int height) const {
    const qreal slot = tip_ - height + 1 - (sliding() ? slide_.currentValue().toReal() : 0.0);
    return {width() - 1 - kTile - slot * (kTile + kLink), kTop, kTile, kTall};
}

int BlockRibbon::heightAt(const QPointF& at) const {
    for (int i = 0; i < visibleBlocks(); ++i)
        if (tile(tip_ - i).contains(at)) return tip_ - i;
    return -1;
}

QString BlockRibbon::describe(int height) const {
    if (height < 0) return {};
    QStringList lines{tr("Block %1").arg(QLocale().toString(height))};
    const auto block = blocks_.value(height);
    if (block.height == height) {
        lines << QLocale().toString(QDateTime::fromSecsSinceEpoch(block.time), QLocale::ShortFormat)
              << tr("Transactions: %1").arg(block.transactions);
        if (rewards_.contains(height)) lines << tr("This block paid you %1").arg(din(rewards_.value(height)).mid(1));
    }
    return lines.join(QLatin1Char('\n'));
}

void BlockRibbon::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    const auto accent = shade("#ff993d", "#a84f00");
    const auto edge = shade("#3d4854", "#c3ccd6"), fill = shade("#282f38", "#ffffff");
    const auto text = shade("#eef2f7", "#1d2734"), muted = shade("#9fadbb", "#5a6878");
    auto strong = font(), small = font();
    strong.setPixelSize(14);
    strong.setWeight(QFont::DemiBold);
    small.setPixelSize(11);
    const auto line = [&](const QRectF& box, int row, const QFont& face, const QColor& color, const QString& words) {
        p.setFont(face);
        p.setPen(color);
        const QRectF at(box.left() + 9, box.top() + 7 + row * 21, box.width() - 14, 20);
        p.drawText(at, Qt::AlignVCenter | Qt::AlignLeft, QFontMetricsF(face).elidedText(words, Qt::ElideRight, at.width()));
    };
    const auto link = [&](const QRectF& box, const QPen& pen) {
        p.setPen(pen);
        p.drawLine(QPointF(box.right() + 2, box.center().y()), QPointF(box.right() + kLink - 2, box.center().y()));
    };

    const qreal arriving = sliding() ? slide_.currentValue().toReal() : 0.0;
    if (next_ != Next::Hidden && tip_ >= 0) {
        const QRectF open(width() - 1 - kTile, kTop, kTile, kTall);
        const bool searching = next_ == Next::Searching;
        p.setOpacity(1.0 - arriving);
        p.setBrush(Qt::NoBrush);
        p.setPen(QPen(searching ? accent : edge, 1.2, Qt::DashLine));
        p.drawRoundedRect(open, 9, 9);
        line(open, 0, small, muted, tr("Next block"));
        if (searching) {
            line(open, 1, strong, accent, newestTime() > 0 ? clock(since(newestTime())) : QStringLiteral("…"));
            line(open, 2, small, muted, tr("Searching"));
        } else {
            line(open, 1, small, muted, tr("Syncing"));
        }
    }
    const int count = visibleBlocks();
    for (int i = 0; i < count; ++i) {
        const int height = tip_ - i;
        const auto box = tile(height);
        const auto block = blocks_.value(height);
        const bool known = block.height == height, paid = rewards_.contains(height);
        const qreal fresh = i == 0 && glow_.state() == QAbstractAnimation::Running ? glow_.currentValue().toReal() : 0.0;
        p.setOpacity(1.0 - 0.6 * i / qMax(1, count));  // older blocks step back
        const auto mix = [fresh](const QColor& from, const QColor& to) {
            return QColor::fromRgbF(from.redF() + (to.redF() - from.redF()) * fresh, from.greenF() + (to.greenF() - from.greenF()) * fresh,
                                    from.blueF() + (to.blueF() - from.blueF()) * fresh);
        };
        const bool open = height == hovered_ && !block.hash.isEmpty();
        p.setPen(QPen(paid || open ? accent : mix(edge, accent), open ? 1.8 : 1.2));
        p.setBrush(mix(fill, shade("#5a3a1c", "#f6d9ba")));
        p.drawRoundedRect(box, 9, 9);
        line(box, 0, strong, text, QLocale().toString(height));
        line(box, 1, small, muted, known ? age(since(block.time)) : QStringLiteral("…"));
        if (paid) line(box, 2, small, accent, din(rewards_.value(height)));
        else if (known) line(box, 2, small, muted, QStringLiteral("%1 tx").arg(block.transactions));
        if (i > 0 || next_ != Next::Hidden)
            link(box, i > 0 ? QPen(edge, 3, Qt::SolidLine, Qt::RoundCap)
                            : QPen(edge, 2, Qt::DotLine, Qt::RoundCap));
    }
}

void BlockRibbon::mouseMoveEvent(QMouseEvent* event) {
    const int height = heightAt(event->position());
    setCursor(height >= 0 && !blocks_.value(height).hash.isEmpty() ? Qt::PointingHandCursor : Qt::ArrowCursor);
    if (height != hovered_) hovered_ = height, update();
}

void BlockRibbon::leaveEvent(QEvent*) {
    hovered_ = -1;
    update();
}

void BlockRibbon::mousePressEvent(QMouseEvent* event) {
    const auto hash = blocks_.value(heightAt(event->position())).hash;
    if (event->button() == Qt::LeftButton && !hash.isEmpty()) Q_EMIT opened(hash);
}

bool BlockRibbon::event(QEvent* event) {
    if (event->type() != QEvent::ToolTip) return QWidget::event(event);
    auto* help = static_cast<QHelpEvent*>(event);
    const int height = heightAt(help->pos());
    if (height >= 0) QToolTip::showText(help->globalPos(), describe(height), this);
    else QToolTip::hideText();
    return true;
}

NetworkPulse::NetworkPulse(QWidget* parent) : QFrame(parent) {
    setObjectName("desktopLive");
    setAccessibleName(tr("Live network"));
    setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
    setStyleSheet(QStringLiteral(R"(
        QFrame#desktopLive {background:#1d232a; border:1px solid #33404b; border-radius:12px;}
        QFrame#desktopLive QLabel {background:transparent; border:none; color:#b1bfcd; font-size:12px;}
        QFrame#desktopLive QLabel[eyebrow="true"] {
            color:#aabacb; font-weight:600; font-size:11px; letter-spacing:1px;}
        QFrame#desktopLive QLabel#overviewLiveHeight, QFrame#desktopLive QLabel#overviewLivePeerCount {color:#f2f5f9;}
        QFrame#desktopLive QLabel#overviewLiveNetwork {color:#ff993d;}
        QFrame#desktopLive QLabel#overviewLiveInbound {color:#57d5ba; font-weight:600;}
        QFrame#desktopLive QLabel#overviewLiveOutbound {color:#ffab55; font-weight:600;}
        QFrame#desktopLive QLabel[fact="true"] {color:#e6ebf1; font-weight:600;}
        QPushButton#overviewLivePeers {background:transparent; border:1px solid transparent; border-radius:10px; padding:0;}
        QPushButton#overviewLivePeers:hover, QPushButton#overviewLivePeers:focus {background:#262e37; border-color:#3d4854;}
        QFrame#overviewLiveRule {background:#2d3741; border:none;}
        QProgressBar#overviewLiveProgress {background:#303a44; border:none; border-radius:3px;}
        QProgressBar#overviewLiveProgress::chunk {background:#ff993d; border-radius:3px;}
    )"));
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(20, 12, 16, 10);
    root->setSpacing(8);

    auto* live = new QHBoxLayout;
    live->setSpacing(8);
    root->addLayout(live);
    auto* chain = new QVBoxLayout;
    chain->setSpacing(6);
    const auto eyebrow = [](const QString& words) {
        auto* label = new QLabel(words);
        label->setProperty("eyebrow", true);
        return label;
    };
    const auto number = [](const char* name, int width) {
        auto* label = new MiningScoreboardLabel(QStringLiteral("—"));
        label->setObjectName(QLatin1String(name));
        label->setGlyphScale(2.0);
        label->setMinimumSize(width, 34);
        return label;
    };
    auto* heights = new QGridLayout;
    heights->setHorizontalSpacing(24);
    heights->setVerticalSpacing(2);
    height_ = number("overviewLiveHeight", 132);
    network_ = number("overviewLiveNetwork", 132);
    heights->addWidget(height_, 0, 0);
    heights->addWidget(network_, 0, 1);
    heights->addWidget(new QLabel(tr("Your node")), 1, 0);
    heights->addWidget(new QLabel(tr("Network")), 1, 1);
    status_ = new QLabel;
    status_->setObjectName("overviewLiveStatus");
    progress_ = new QProgressBar;
    progress_->setObjectName("overviewLiveProgress");
    progress_->setRange(0, 1000);
    progress_->setTextVisible(false);
    progress_->setFixedHeight(6);
    chain->addStretch();
    chain->addWidget(eyebrow(tr("BLOCK HEIGHT")));
    chain->addLayout(heights);
    chain->addWidget(status_);
    chain->addWidget(progress_);
    chain->addStretch();
    live->addLayout(chain);

    ribbon_ = new BlockRibbon;
    live->addWidget(ribbon_, 1);

    // The peers are one button to the full list.
    peersButton_ = new PeersButton;
    auto* peers = new QVBoxLayout(peersButton_);
    peers->setContentsMargins(14, 2, 14, 2);
    peers->setSpacing(3);
    peers_ = number("overviewLivePeerCount", 44);
    inbound_ = new QLabel;
    inbound_->setObjectName("overviewLiveInbound");
    outbound_ = new QLabel;
    outbound_->setObjectName("overviewLiveOutbound");
    peers->addStretch();
    for (QWidget* w : std::initializer_list<QWidget*>{eyebrow(tr("PEERS")), peers_, inbound_, outbound_}) peers->addWidget(w);
    peers->addStretch();
    for (auto* w : peersButton_->findChildren<QWidget*>()) w->setAttribute(Qt::WA_TransparentForMouseEvents);
    peersButton_->setObjectName("overviewLivePeers");
    peersButton_->setCursor(Qt::PointingHandCursor);
    peersButton_->setToolTip(tr("Show all peers"));
    connect(peersButton_, &QPushButton::clicked, this, &NetworkPulse::peersOpened);
    live->addWidget(peersButton_);

    auto* rule = new QFrame;
    rule->setObjectName("overviewLiveRule");
    rule->setFixedHeight(1);
    root->addWidget(rule);
    auto* facts = new QHBoxLayout;
    facts->setSpacing(7);
    const QString names[] = {tr("Network speed"), tr("Waiting payments"), tr("Block reward"), tr("Next halving")};
    for (int i = 0; i < 4; ++i) {
        if (i > 0) facts->addStretch();
        facts->addWidget(new QLabel(names[i]));
        facts_[i] = new QLabel(QStringLiteral("—"));
        facts_[i]->setProperty("fact", true);
        facts_[i]->setObjectName(QStringLiteral("overviewLiveFact%1").arg(i));
        facts->addWidget(facts_[i]);
    }
    root->addLayout(facts);

    second_.setInterval(1000);
    connect(&second_, &QTimer::timeout, this, [this] {
        if (!isVisible() || blocks_ < 0) return;
        refresh();
        ribbon_->update();
    });
    second_.start();
    setOffline();
}

void NetworkPulse::setChain(int blocks, int headers) {
    blocks_ = blocks;
    headers_ = headers;
    ribbon_->setTip(blocks, blocks >= target() ? BlockRibbon::Next::Searching : BlockRibbon::Next::Syncing);
    refresh();
}

void NetworkPulse::setNetworkHeight(int height) {
    if (blocks_ < 0 || height == reported_) return;
    reported_ = height;
    setChain(blocks_, headers_);
}

// Where this node has to get to. It checked the headers itself. What the peers
// say counts when it is clearly more: a node that stopped has no newer headers.
int NetworkPulse::target() const {
    return reported_ > blocks_ + dinero::qt::kPeerBehindBlocks ? qMax(headers_, reported_) : headers_;
}

void NetworkPulse::setPeers(int total, int inbound, int outbound) {
    peers_->setText(total < 0 ? QStringLiteral("—") : QString::number(total));
    inbound_->setText(inbound < 0 ? QString() : tr("%1 inbound").arg(inbound));
    outbound_->setText(outbound < 0 ? QString() : tr("%1 outbound").arg(outbound));
    peersButton_->updateGeometry();
    peersButton_->setAccessibleName(QStringList{tr("Show all peers"), inbound_->text(), outbound_->text()}.join(QStringLiteral(", ")));
}

void NetworkPulse::setFact(Fact fact, const QString& value) {
    facts_[fact]->setText(value.trimmed().isEmpty() ? QStringLiteral("—") : value.trimmed());
}

// Numbers of a node that no longer answers must not look current.
void NetworkPulse::setOffline() {
    blocks_ = headers_ = reported_ = -1;
    ribbon_->clear();
    setPeers(-1, -1, -1);
    for (auto* fact : facts_) fact->setText(QStringLiteral("—"));
    refresh();
}

void NetworkPulse::refresh() {
    const auto say = [this](const QString& words, const char* color) {
        const auto look = QStringLiteral("color:%1; font-weight:600;").arg(QLatin1String(color));
        if (status_->text() != words) status_->setText(words);
        if (status_->property("look").toString() != look) {
            status_->setProperty("look", look);
            status_->setStyleSheet(look);
        }
    };
    const int target = this->target();
    const bool syncing = blocks_ >= 0 && target > blocks_;
    progress_->setVisible(syncing);
    const auto show = [this](QLabel* label, int height, const QString& whose) {
        label->setText(blocks_ < 0 ? QStringLiteral("—") : QLocale(QLocale::English).toString(height));
        label->setAccessibleName(QStringList{tr("BLOCK HEIGHT"), whose, label->text()}.join(QLatin1Char(' ')));
    };
    show(height_, blocks_, tr("Your node"));
    show(network_, qMax(headers_, reported_), tr("Network"));
    if (blocks_ < 0) return say(tr("Waiting for your node"), "#b1bfcd");
    if (syncing) {
        progress_->setValue(int(1000.0 * blocks_ / target));
        return say(tr("Syncing %1%, %2 blocks to go").arg(QString::number(std::floor(1000.0 * blocks_ / target) / 10, 'f', 1),
                                                         QLocale().toString(target - blocks_)), "#ffab55");
    }
    // As many blocks as headers is also true for a node that has not heard of
    // newer blocks yet.
    if (ribbon_->newestTime() > 0 && since(ribbon_->newestTime()) > kOldTip)
        return say(tr("Looking for newer blocks"), "#ffab55");
    say(tr("Up to date"), "#57d5ba");
}
