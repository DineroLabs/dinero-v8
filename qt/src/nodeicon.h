#pragma once
#include <QIcon>
#include <QLineF>
#include <QPainter>

// Small hub and three connected endpoints, shared by the rail and My node.
inline QIcon nodeIcon(const QColor& color = QColor("#aeb8c4")) {
    QPixmap glyph(64, 64);
    glyph.fill(Qt::transparent);
    QPainter p(&glyph);
    p.setRenderHint(QPainter::Antialiasing);
    p.setWindow(0, 0, 32, 32);
    p.setPen(QPen(color, 2.2, Qt::SolidLine, Qt::RoundCap));
    const QPointF hub(16, 17);
    for (const auto point : {QPointF(16, 5), QPointF(5, 25), QPointF(27, 25)}) {
        const auto direction = (point - hub) / QLineF(hub, point).length();
        p.drawLine(hub + direction * 4, point - direction * 3);
        p.drawEllipse(point, 3, 3);
    }
    p.drawEllipse(hub, 4, 4);
    p.end();
    return QIcon(glyph);
}
