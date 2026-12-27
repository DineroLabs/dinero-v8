// Copyright (c) 2026 The Dinero Developers
// Distributed under the MIT software license, see the accompanying file COPYING.
#pragma once

#include <QPainter>

// Reserve the same trailing space for both menus. Qt's platform indicators
// otherwise use different baselines for a combo box and a button with a menu.
template<class Control>
class MiningDropdown final : public Control {
    void paintEvent(QPaintEvent* event) override {
        Control::paintEvent(event);
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(QPen(this->palette().buttonText().color(), 1.5, Qt::SolidLine,
                      Qt::RoundCap, Qt::RoundJoin));
        p.translate(this->isRightToLeft() ? 13 : this->width() - 13, this->height() / 2);
        p.drawPolyline(QPolygonF{{-3.5, -1.5}, {0, 2}, {3.5, -1.5}});
    }
};
