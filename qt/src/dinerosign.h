// Copyright (c) 2026 The Dinero Developers
// Distributed under the MIT software license, see the accompanying file COPYING.
#pragma once

#include <QLabel>
#include <QPainter>
#include <QPainterPath>

// The two paths in resources/branding/symbols, also for builds without QtSvg.
inline void paintDineroSign(QPainter& painter, const QRectF& box) {
    painter.save();
    painter.setRenderHint(QPainter::Antialiasing);
    const bool small = painter.deviceTransform().mapRect(box).height() <= 24;
    const qreal left = small ? 256.25 : 260;
    const qreal right = small ? 743.75 : 740;
    const qreal tangent = small ? 601 : 599;
    painter.translate(box.topLeft());
    painter.scale(box.width() / 1000., box.height() / 1000.);
    painter.setBrush(Qt::NoBrush);
    QPen pen(QColor(255, 153, 61), small ? 112.5 : 120, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
    painter.setPen(pen);
    QPainterPath outline;
    outline.moveTo(left, 170);
    outline.lineTo(410, 170);
    outline.cubicTo(tangent, 170, right, 315, right, 500);
    outline.cubicTo(right, 685, tangent, 830, 410, 830);
    outline.lineTo(left, 830);
    outline.closeSubpath();
    painter.drawPath(outline);
    pen.setWidthF(small ? 62.5 : 80);
    painter.setPen(pen);
    const qreal top = small ? 51.25 : 60;
    for (const qreal x : {small ? 406.25 : 400., small ? 531.25 : 520.}) {
        painter.drawLine(QLineF(x, top, x, 1000 - top));
    }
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
        paintDineroSign(painter, {0, (height() - markSize) / 2.0, markSize, markSize});
    }

private:
    static constexpr int markSize = 22;
};
