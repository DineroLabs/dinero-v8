// Copyright (c) 2026 The Dinero Developers
// Distributed under the MIT software license, see the accompanying file COPYING.
#pragma once

#include <QPixmap>
#include <QWidget>
#include <array>

class MiningScoreboardLabel;
class QLabel;

// This widget has no miner, RPC or clock of its own. Only the owner supplies
// readings, discovery events and frame times. The rain is strictly decorative.
class MiningCinema final : public QWidget {
    Q_OBJECT
public:
    explicit MiningCinema(QWidget* parent);
    struct Readings {
        bool running = false;
        bool reducedMotion = false;
        QString source;
        double hashesPerSecond = 0;
        qint64 height = 0;
        qint64 sessionSeconds = -1;
        QString hash;
        quint32 nonce = 0;
    };
    void setReadings(const Readings& readings);
    void setDensity(int index);
    int density() const { return density_; }
    void present(qint64 elapsedMs);
    void candidate(qint64 elapsedMs, qint64 height);
    bool celebrating() const;

protected:
    void paintEvent(QPaintEvent*) override;
    void resizeEvent(QResizeEvent*) override;

private:
    void buildTrails(qreal scale);
    void drawRain(QPainter& p, const QRect& field);
    void drawDiscovery(QPainter& p, const QRect& field) const;
    void layoutHud();
    struct Trail {
        QPixmap strip;
        int length = 0;
    };
    static constexpr int kLayers = 3;
    static constexpr int kVariants = 16;
    std::array<Trail, kLayers * kVariants> trails_;
    qreal cachedScale_ = 0;
    int density_ = 1;
    int hudHeight_ = 0;
    qint64 ms_ = 0;
    qint64 discoveryMs_ = -1;
    qint64 discoveryHeight_ = 0;
    Readings readings_;
    std::array<MiningScoreboardLabel*, 3> values_{};
    std::array<QLabel*, 3> captions_{};
};
