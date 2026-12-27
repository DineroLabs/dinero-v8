// Copyright (c) 2026 The Dinero Developers
// Distributed under the MIT software license, see the accompanying file COPYING.
#include "miningcinema.h"
#include "dinerosign.h"
#include "responsiveuipolicy.h"
#include "scoreboardlabel.h"

#include <QFontDatabase>
#include <QPainter>
#include <QRadialGradient>
#include <cmath>

namespace {
constexpr double tau = 6.283185307179586;

// Stable lanes and glyphs across resizes. No RNG or string layout per glyph
// on the animation path.
quint32 mix(quint32 n) {
    n ^= n >> 16;
    n *= 0x7feb352du;
    n ^= n >> 15;
    n *= 0x846ca68bu;
    return n ^ (n >> 16);
}

QFont face(int px, qreal spacing = 0, bool mono = false) {
    QFont font = mono ? QFontDatabase::systemFont(QFontDatabase::FixedFont) : QFont();
    font.setPixelSize(px);
    font.setWeight(mono ? QFont::Medium : QFont::DemiBold);
    font.setLetterSpacing(QFont::AbsoluteSpacing, spacing);
    return font;
}

// Allow longer translations to use the full cell, even in a detached window.
QFont fittedFace(const QString& label, int width, int px, qreal spacing) {
    auto font = face(px, spacing);
    if (QFontMetrics(font).horizontalAdvance(label) > width) {
        font.setLetterSpacing(QFont::AbsoluteSpacing, 0);
        while (px > 8 && QFontMetrics(font).horizontalAdvance(label) > width)
            font.setPixelSize(--px);
        // A long caption can still overflow at the minimum readable size.
        const int advance = QFontMetrics(font).horizontalAdvance(label);
        if (width > 0 && advance > width)
            font.setStretch(qBound(60, 100 * width / advance, 100));
    }
    return font;
}

QString duration(qint64 seconds) {
    if (seconds < 0) return QStringLiteral("—");
    return QStringLiteral("%1:%2:%3").arg(seconds / 3600, 2, 10, QChar('0'))
        .arg(seconds / 60 % 60, 2, 10, QChar('0')).arg(seconds % 60, 2, 10, QChar('0'));
}

void text(QLabel* label, const QString& value) {
    if (label->text() != value) label->setText(value);
}
} // namespace

MiningCinema::MiningCinema(QWidget* parent) : QWidget(parent) {
    setObjectName("miningCinema");
    setAccessibleName(tr("Matrix Immersive mining display"));
    setAttribute(Qt::WA_OpaquePaintEvent);
    setMinimumSize(320, 250);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    const char* ids[] = {"cinemaHashrate", "cinemaHeight", "cinemaSession", "cinemaShares"};
    for (int i = 0; i < 4; ++i) {
        auto* caption = captions_[i] = new QLabel(this);
        auto* value = values_[i] = new MiningScoreboardLabel({}, this);
        value->setObjectName(ids[i]);
        value->setFitToWidth(true);
        caption->setAlignment(Qt::AlignCenter);
        value->setAlignment(Qt::AlignCenter);
        caption->setStyleSheet("background: transparent; border: none; color: rgb(146,197,172);");
        value->setStyleSheet("background: transparent; border: none; color: rgb(168,255,196);");
        caption->setBuddy(value);
    }
    captions_[1]->setText(tr("BLOCK HEIGHT"));
    captions_[2]->setText(tr("SESSION TIME"));
    captions_[3]->setText(tr("ACCEPTED SHARES"));
    captions_[3]->hide();
    values_[3]->hide();
    setReadings({});
}

void MiningCinema::setReadings(const Readings& input) {
    const int previous = columns();
    readings_ = input;
    if (!input.running || input.reducedMotion) discoveryMs_ = -1;
    const auto rate = input.hashesPerSecond;
    const bool measured = input.running && std::isfinite(rate) && rate > 0;
    double divisor = 1;
    QString unit = QStringLiteral("H/s");
    if (rate >= 1e12) { divisor = 1e12; unit = QStringLiteral("TH/s"); }
    else if (rate >= 1e9) { divisor = 1e9; unit = QStringLiteral("GH/s"); }
    else if (rate >= 1e6) { divisor = 1e6; unit = QStringLiteral("MH/s"); }
    else if (rate >= 1e3) { divisor = 1e3; unit = QStringLiteral("kH/s"); }
    const auto rateLabel = measured ? tr("HASHRATE  ·  %1").arg(unit) : tr("HASHRATE");
    if (columns() != previous || captions_[0]->text() != rateLabel) {
        captions_[3]->setVisible(columns() == 4);
        values_[3]->setVisible(columns() == 4);
        captions_[0]->setText(rateLabel);
        layoutHud();
    }
    text(values_[0], measured ? QString::number(rate / divisor, 'f', 2) : QStringLiteral("—"));
    text(values_[1], input.running && input.height > 0 ? QString::number(input.height) : QStringLiteral("—"));
    text(values_[2], duration(input.running ? input.sessionSeconds : -1));
    text(values_[3], columns() == 4 ? QString::number(input.acceptedShares) : QString());
    update();
}

void MiningCinema::setDensity(int index) {
    density_ = qBound(0, index, 2);
    update();
}

void MiningCinema::present(qint64 elapsedMs) {
    ms_ = elapsedMs;
    update();
}

void MiningCinema::candidate(qint64 elapsedMs, qint64 height) {
    if (readings_.reducedMotion || !readings_.running || !isVisible()) return;
    discoveryHeight_ = height;
    discoveryMs_ = elapsedMs;
    present(elapsedMs);
}

bool MiningCinema::celebrating() const {
    return discoveryMs_ >= 0 && ms_ >= discoveryMs_
        && ms_ - discoveryMs_ < dinero::qt::kBlockFoundHighlightMs;
}

void MiningCinema::resizeEvent(QResizeEvent*) {
    layoutHud();
}

void MiningCinema::layoutHud() {
    hudHeight_ = qBound(72, height() / 6, 126);
    const int labelHeight = hudHeight_ / 4;
    const int count = columns();
    for (int col = 0; col < count; ++col) {
        // Keep session time at the right edge when pool shares are present.
        const int i = count == 4 && col >= 2 ? 5 - col : col;
        const int x = col * width() / count;
        const int w = (col + 1) * width() / count - x;
        const int y = height() - hudHeight_;
        auto* value = values_[i];
        auto* caption = captions_[i];
        auto font = fittedFace(caption->text(), w - 4,
                               width() < 600 ? 9 : hudHeight_ >= 100 ? 12 : 10,
                               width() < 600 ? 0 : 1.8);
        // Some platform fonts ignore stretch. Use the spare space above
        // the digits for a second line instead of clipping a word or unit.
        const bool wrap = QFontMetrics(font).horizontalAdvance(caption->text()) > w - 4;
        const QRect bounds(x, y + (wrap ? 3 : 8), w, labelHeight + (wrap ? 4 : 0));
        if (wrap) {
            font.setStretch(QFont::Unstretched);
            while (font.pixelSize() > 7) {
                const auto size = QFontMetrics(font).boundingRect(
                    bounds, Qt::AlignCenter | Qt::TextWordWrap, caption->text()).size();
                if (size.width() <= bounds.width() && size.height() <= bounds.height()) break;
                font.setPixelSize(font.pixelSize() - 1);
            }
        }
        caption->setWordWrap(wrap);
        caption->setFont(font);
        caption->setGeometry(bounds);
        value->setGlyphScale(qMin(hudHeight_ / 45., (w - 22) / 75.));
        value->setGeometry(x + 8, y + labelHeight + 7, w - 16, hudHeight_ - labelHeight - 16);
    }
}

void MiningCinema::buildTrails(qreal scale) {
    cachedScale_ = scale;
    for (int layer = 0; layer < kLayers; ++layer) {
        const int px = 10 + 3 * layer;
        const int step = px + 2;
        const int width = 2 * step;
        const QFont font = face(px, 0, true);
        for (int k = 0; k < kVariants; ++k) {
            auto& trail = trails_[layer * kVariants + k];
            const quint32 seed = mix(271 + k + layer * 71);
            const int count = 7 + (seed % 17);
            trail.length = step * (count + 1);
            trail.strip = QPixmap(qCeil(width * scale), qCeil(trail.length * scale));
            trail.strip.setDevicePixelRatio(scale);
            trail.strip.fill(Qt::transparent);
            QPainter p(&trail.strip);
            p.setFont(font);
            p.setRenderHint(QPainter::TextAntialiasing);
            const QColor green[] = {QColor("#168659"), QColor("#06e878"), QColor("#36ff78")};
            const int alpha[] = {132, 175, 222};
            for (int j = 0; j < count; ++j) {
                const quint32 bits = mix(seed + j);
                if (j > 2 && bits % 19 == 0) continue;
                QColor color = green[layer];
                color.setAlpha(qRound(alpha[layer] * std::pow(1. - double(j) / count, 1.35)
                                      * (.70 + .30 * (bits % 257) / 256.)));
                const QRect cell(0, (count - 1 - j) * step + step / 2, width, step);
                if (j == 0) {
                    QRadialGradient glow(cell.center(), step * .9);
                    glow.setColorAt(0, QColor(70, 255, 146, 32 + 28 * layer));
                    glow.setColorAt(1, Qt::transparent);
                    p.fillRect(cell.adjusted(0, -step, 0, step), glow);
                    color = QColor(195, 255, 216, 85 + 82 * layer);
                }
                p.setPen(color);
                p.drawText(cell, Qt::AlignCenter,
                           QString(QLatin1Char("0123456789ABCDEF"[bits & 15])));
            }
        }
    }
}

void MiningCinema::drawRain(QPainter& p, const QRect& field) {
    if (!qFuzzyCompare(cachedScale_, devicePixelRatioF())) buildTrails(devicePixelRatioF());
    p.save();
    p.setClipRect(field);
    const double seconds = readings_.running && !readings_.reducedMotion ? ms_ / 1000. : 0.;
    const double pitch[] = {1.58, 1., .70};
    const int spacing[] = {12, 18, 31};
    const int speeds[] = {29, 67, 119};
    for (int layer = 0; layer < kLayers; ++layer) {
        const double gap = spacing[layer] * pitch[density_];
        for (int lane = 0; lane * gap < width() + gap; ++lane) {
            const quint32 seed = mix(731 + lane * 251 + layer * 39);
            const double x = gap * (lane + (seed % 79) / 100.);
            const double speed = speeds[layer] * (.72 + ((seed >> 8) % 61) / 100.);
            const int period = 310 + int((seed >> 16) % 300) + layer * 105;
            const double offset = speed * seconds + seed % period;
            const int cycle = int(offset / period);
            const int y = int(std::fmod(offset, period));
            for (int j = -1; y + j * period < field.height(); ++j) {
                const auto& trail = trails_[layer * kVariants + mix(seed + j - cycle) % kVariants];
                const int top = y + j * period;
                if (top + trail.length < 0) continue;
                p.drawPixmap(qRound(x - trail.strip.width() / (2 * cachedScale_)), top, trail.strip);
            }
        }
    }
    p.restore();
}

void MiningCinema::drawDiscovery(QPainter& p, const QRect& field) const {
    const double t = (ms_ - discoveryMs_) / double(dinero::qt::kBlockFoundHighlightMs);
    const double opacity = qMin(1., (1. - t) * 5.);
    const double expansion = 1. - std::pow(1. - qMin(1., t * 3.), 3.);
    const double unit = qBound(30., qMin(field.height() * .202, width() * .125), 136.);
    p.save();
    p.setClipRect(field);
    p.setOpacity(opacity);
    p.fillRect(field, QColor(1, 8, 5, 165));
    p.save();
    p.translate(width() / 2., field.height() * .415);
    p.setRenderHint(QPainter::Antialiasing);
    const double radius = unit * 2.8;
    QRadialGradient halo(0., 0., radius);
    halo.setColorAt(0, QColor(255, 183, 54, 190));
    halo.setColorAt(.28, QColor(234, 113, 13, 110));
    halo.setColorAt(.66, QColor(150, 67, 0, 38));
    halo.setColorAt(1, Qt::transparent);
    p.fillRect(QRectF(-radius, -radius, 2 * radius, 2 * radius), halo);
    for (int i = 0; i < 108; ++i) {
        const quint32 h = mix(354 + i);
        const double theta = tau * i / 108. + .04 * t;
        const QPointF dir(std::cos(theta), std::sin(theta));
        const double start = unit * (.58 + expansion * (.27 + (h % 151) / 100.) + .7 * t);
        const double end = start + unit * (.03 + ((h >> 8) % 34) * .01) * (1. - t);
        p.setPen(QPen(QColor(255, 190 + int(h % 64), 105, qRound((1. - t) * (95 + h % 149))),
                      (i % 5 == 0) ? 1.8 : .85));
        p.drawLine(dir * start, dir * end);
    }
    for (int i = 0; i < 2; ++i) {
        const double r = unit * (.59 + .23 * expansion + i * .075);
        p.setPen(QPen(QColor(255, 196, 79, i == 0 ? 185 : 78), 1.25));
        p.drawEllipse(QPointF(), r, r);
    }
    const double size = unit * (.55 + expansion * .45);
    paintDineroSign(p, {-size / 2, -size / 2, size, size});
    p.restore();
    const int y = qRound(field.height() * .415 + unit * 1.03);
    // Keep the rays behind the caption from competing with its strokes.
    QRadialGradient shade(width() / 2., y + 20., unit * 1.9 + 90.);
    shade.setColorAt(0, QColor(23, 13, 1, 185));
    shade.setColorAt(.6, QColor(23, 13, 1, 140));
    shade.setColorAt(1, Qt::transparent);
    p.save();
    p.translate(0, (y + 20.) * .78);
    p.scale(1, .22);
    p.fillRect(QRectF(0, y - 350., width(), 700.), shade);
    p.restore();
    const auto title = tr("BLOCK CANDIDATE");
    p.setFont(fittedFace(title, width() - 12, qBound(13, int(unit * .25), 28), 2.7));
    p.setPen(QColor("#ffdf99"));
    p.drawText(QRect(0, y, width(), int(unit / 3) + 10), Qt::AlignCenter, title);
    p.setFont(face(qBound(10, int(unit * .14), 15), .7));
    p.setPen(QColor("#ffe4c2"));
    const QString line = discoveryHeight_ > 0 ? tr("Found at height %1").arg(discoveryHeight_)
                                             : tr("Reported by miner");
    p.drawText(QRect(0, y + int(unit / 3) + 10, width(), 19), Qt::AlignCenter, line);
    p.restore();
}

void MiningCinema::paintEvent(QPaintEvent*) {
    QPainter p(this);
    const QRect field(0, 0, width(), height() - hudHeight_);
    p.fillRect(rect(), QColor("#020b08"));
    drawRain(p, field);
    QLinearGradient vignette(0, 0, 0, field.height());
    vignette.setColorAt(0, QColor(2, 11, 8, 243));
    vignette.setColorAt(.24, QColor(2, 11, 8, 10));
    vignette.setColorAt(.75, QColor(2, 11, 8, 0));
    vignette.setColorAt(1, QColor(2, 11, 8, 245));
    p.fillRect(field, vignette);
    if (!readings_.running) {
        p.fillRect(field, QColor(0, 10, 6, 156));
        const double side = qMin(66., field.height() * .205);
        const double y = field.height() * .47;
        paintDineroSign(p, {(width() - side) / 2., y - side * .5, side, side});
        p.setFont(face(13, 2));
        p.setPen(QColor("#daeee3"));
        p.drawText(QRect(0, int(y + side * .5 + 13), width(), 20), Qt::AlignCenter, tr("MINER IDLE"));
    }
    if (celebrating()) drawDiscovery(p, field);

    const int margin = width() < 640 ? 12 : 23;
    const bool active = readings_.running;
    const QColor accent(readings_.awaitingPool ? "#ffb466" : active ? "#57f798" : "#899b94");
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(Qt::NoPen);
    p.setBrush(accent);
    p.drawEllipse(QPointF(margin + 4, 21), 3.5, 3.5);
    p.setBrush(Qt::NoBrush);
    const int labelWidth = (width() - 2 * margin - 26) / 2;
    const int labelSize = width() < 640 ? 10 : 11;
    p.setPen(accent);
    const QString source = active ? readings_.source : tr("STANDBY");
    p.setFont(fittedFace(source, labelWidth, labelSize, 1.4));
    p.drawText(QRect(margin + 18, 8, labelWidth, 26), Qt::AlignVCenter, source);
    p.setPen(QColor("#97cbb0"));
    const QString info = !readings_.poolRewards.isEmpty() ? readings_.poolRewards
        : readings_.reducedMotion ? tr("REDUCED MOTION") : tr("DIGITAL RAIN");
    p.setFont(fittedFace(info, labelWidth, labelSize, 1.4));
    p.drawText(QRect(width() - margin - labelWidth, 8, labelWidth, 26),
               Qt::AlignVCenter | Qt::AlignRight, info);

    // Keep genuine header samples on a separate, legible line, never in
    // the decorative stream. The classic view retains the full headers.
    if (active && !readings_.hash.isEmpty() && (!celebrating() || field.height() >= 290)) {
        QRect band(margin, field.height() - 34, width() - 2 * margin, 32);
        p.fillRect(band, QColor(0, 12, 7, 206));
        p.setFont(face(width() >= 900 ? 12 : 10, .35, true));
        QString record = tr("NONCE  %1     HASH  %2").arg(readings_.nonce, 8, 16, QChar('0'))
                                                      .arg(readings_.hash);
        p.setPen(QColor("#a5dbb8"));
        p.drawText(band, Qt::AlignCenter, p.fontMetrics().elidedText(record, Qt::ElideMiddle, band.width()-8));
    }

    const int y = field.height();
    QLinearGradient hud(0, y, 0, height());
    hud.setColorAt(0, QColor("#0a211a"));
    hud.setColorAt(1, QColor("#030e0a"));
    p.fillRect(QRect(0, y, width(), hudHeight_), hud);
    p.setPen(QColor("#1f503d"));
    p.drawLine(0, y, width(), y);
    for (int i = 1; i < columns(); ++i) {
        const int x = width() * i / columns();
        p.drawLine(x, y + 18, x, height() - 18);
    }
    p.setPen(QColor("#21503d"));
    p.drawRect(rect().adjusted(0, 0, -1, -1));
    p.setPen(QPen(QColor("#57ce92"), 2));
    for (int i : {0, width()-1}) {
        const int dx = i ? -13 : 13;
        for (int j : {0, height()-1}) {
            p.drawLine(i, j, i + dx, j);
            p.drawLine(i, j, i, j + (j ? -13 : 13));
        }
    }
}
