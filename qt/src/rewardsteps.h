// Copyright (c) 2026 The Dinero Developers
// Distributed under the MIT software license, see the accompanying file COPYING.
#pragma once

#include "desktopstyle.h"

#include <QLocale>
#include <QPainter>
#include <QVector>
#include <QWidget>

// What a block pays over time: one step per halving, as wide as it lasts and
// as high as it pays, down to the reward that stays. A step's area is the
// coins it makes, so the filled part is everything mined so far.
class RewardSteps final : public QWidget {
public:
    explicit RewardSteps(QWidget* parent = nullptr) : QWidget(parent) {
        setStyleSheet("background:transparent;");
        setFixedHeight(112);
        setMinimumWidth(200);
    }

    // `epoch` steps are behind us, `done` (0 to 1) of the current one too.
    // `years` holds the expected year each step begins, where it is known.
    void setSchedule(double first, double last, int epoch, double done, const QVector<int>& years) {
        steps_.clear();
        for (double pays = first; first > 0 && last > 0 && pays > last && steps_.size() < 32; pays /= 2) steps_.append(pays);
        if (!steps_.isEmpty()) steps_.append(last);
        epoch_ = epoch;
        done_ = qBound(0.0, done, 1.0);
        years_ = years;
        update();
    }
    const QVector<double>& steps() const { return steps_; }
    double filled(int step) const { return step < epoch_ ? 1.0 : step == epoch_ ? done_ : 0.0; }
    QSize sizeHint() const override { return {420, 112}; }

protected:
    void paintEvent(QPaintEvent*) override {
        if (steps_.isEmpty()) return;
        const bool day = DesktopStyle::light();
        const QColor accent(day ? "#a84f00" : "#ff993d"), rest(day ? "#d3dae1" : "#35404b");
        const QColor text(day ? "#1d2734" : "#e6ebf1"), muted(day ? "#5a6878" : "#9fadbb");
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        auto face = font();
        face.setPixelSize(11);
        p.setFont(face);
        const qreal gap = 3, room = 17, base = height() - room, tall = base - room;
        const qreal wide = (width() - gap * (steps_.size() - 1)) / steps_.size();
        for (int i = 0; i < steps_.size(); ++i) {
            const qreal left = i * (wide + gap), high = qMax(3.0, tall * steps_[i] / steps_.first());
            const QRectF step(left, base - high, wide, high);
            p.fillRect(step, rest);
            p.fillRect(QRectF(left, step.top(), wide * filled(i), high), accent);
            p.setPen(i == epoch_ ? accent : text);
            p.drawText(QRectF(left, step.top() - room, wide + gap, room - 2), Qt::AlignLeft | Qt::AlignBottom, QLocale().toString(steps_[i], 'g', 3));
            p.setPen(muted);
            if (years_.value(i) > 0)
                p.drawText(QRectF(left, base + 2, wide + gap, room - 2), Qt::AlignLeft | Qt::AlignTop, QStringLiteral("~%1").arg(years_[i]));
        }
    }

private:
    QVector<double> steps_;
    QVector<int> years_;
    int epoch_ = 0;
    double done_ = 0;
};
