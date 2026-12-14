// Copyright (c) 2026 The Dinero Developers
// Distributed under the MIT software license, see the accompanying file COPYING.
#pragma once

#include <QLabel>
#include <QPainter>
#include <QPainterPath>

// Geometry from resources/branding/symbols/dinero-symbol-small.svg.
// Share the exact paths at every scale, including on builds without QtSvg.
inline void paintDineroSign(QPainter& painter, const QRectF& box, const QColor& color) {
    painter.save();
    painter.setRenderHint(QPainter::Antialiasing);
    painter.translate(box.topLeft());
    painter.scale(box.width() / 1000., box.height() / 1000.);
    painter.setBrush(Qt::NoBrush);
    QPen pen(color, 140, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
    painter.setPen(pen);
    QPainterPath outline;
    outline.moveTo(275, 155);
    outline.lineTo(440, 155);
    outline.cubicTo(655, 155, 810, 320, 810, 500);
    outline.cubicTo(810, 680, 655, 845, 440, 845);
    outline.lineTo(275, 845);
    outline.closeSubpath();
    painter.drawPath(outline);
    pen.setWidthF(96);
    painter.setPen(pen);
    painter.drawLine(360, 70, 360, 930);
    painter.drawLine(510, 70, 510, 930);
    painter.restore();
}

class DineroWordmark final : public QLabel {
public:
    DineroWordmark() : QLabel(QStringLiteral("DINERO")) {
        setObjectName("desktopBrand");
        setAccessibleName(QStringLiteral("Dinero"));
        setTextFormat(Qt::PlainText);
        setLayoutDirection(Qt::LeftToRight);
        setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
        setContentsMargins(markSize + 6, 0, 0, 0);
        setMinimumHeight(markSize);
        setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Preferred);
    }

protected:
    void paintEvent(QPaintEvent* event) override {
        QLabel::paintEvent(event);
        QPainter painter(this);
        paintDineroSign(painter, {0, (height() - markSize) / 2.0, markSize, markSize},
                        palette().color(QPalette::WindowText));
    }

private:
    static constexpr int markSize = 22;
};
