// Copyright (c) 2026 The Dinero Developers
// Distributed under the MIT software license, see the accompanying file COPYING.
#pragma once

#include <QFrame>
#include <QHash>
#include <QMap>
#include <QTimer>
#include <QVariantAnimation>

class MiningScoreboardLabel;
class QLabel;
class QProgressBar;
class QPushButton;

// The newest blocks as a chain that grows to the right. A block that was just
// found slides in; the open slot behind it counts the time since then.
class BlockRibbon final : public QWidget {
    Q_OBJECT
public:
    struct Block { int height = -1; qint64 time = 0; int transactions = 0; QString hash; };
    enum class Next { Hidden, Searching, Syncing };

    explicit BlockRibbon(QWidget* parent = nullptr);
    void setTip(int height, Next next);
    void setBlock(const Block& block);
    void setRewards(const QHash<int, double>& rewards);
    void clear();
    qint64 newestTime() const { return blocks_.value(tip_).time; }
    int tip() const { return tip_; }
    bool sliding() const { return slide_.state() == QAbstractAnimation::Running; }
    int visibleBlocks() const;
    QString describe(int height) const;  // one block in words
    QRectF tile(int height) const;

Q_SIGNALS:
    void opened(const QString& hash);

protected:
    void paintEvent(QPaintEvent*) override;
    void mousePressEvent(QMouseEvent*) override;
    void mouseMoveEvent(QMouseEvent*) override;
    void leaveEvent(QEvent*) override;
    bool event(QEvent*) override;
    QSize sizeHint() const override { return {520, 86}; }
    QSize minimumSizeHint() const override { return {220, 86}; }

private:
    int heightAt(const QPointF& at) const;
    QMap<int, Block> blocks_;
    QHash<int, double> rewards_;  // block rewards of this wallet by height
    int tip_ = -1, hovered_ = -1;
    Next next_ = Next::Hidden;
    QVariantAnimation slide_;  // 1: the new block is still in the open slot
    QVariantAnimation glow_;   // 1: just found, 0: a block like the others
};

// What the network is doing right now: the block of this node and of the
// network, sync, the newest blocks, the peers, and four numbers. Shows only what it is given.
class NetworkPulse final : public QFrame {
    Q_OBJECT
public:
    enum Fact { Speed, Waiting, Reward, Halving };

    explicit NetworkPulse(QWidget* parent = nullptr);
    void setChain(int blocks, int headers);
    // The last block most of the peers have, or -1.
    void setNetworkHeight(int height);
    void setPeers(int total, int inbound, int outbound);
    void setFact(Fact fact, const QString& value);
    void setOffline();
    BlockRibbon* ribbon() const { return ribbon_; }

Q_SIGNALS:
    void peersOpened();

private:
    void refresh();
    int target() const;
    MiningScoreboardLabel *height_, *network_, *peers_;
    QLabel *status_, *inbound_, *outbound_;
    QProgressBar* progress_;
    BlockRibbon* ribbon_;
    QPushButton* peersButton_;
    QLabel* facts_[4];
    QTimer second_;
    int blocks_ = -1, headers_ = -1, reported_ = -1;
};
