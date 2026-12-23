#pragma once

#include <QLayout>
#include <QStyle>
#include <QWidget>

// Keep each control at least as wide as its styled label, including when
// changing language, font, wallet state or layout direction at runtime.
// Ask for another line before squeezing an item. Hidden actions take no space.
class WrapRow final : public QLayout {
public:
    explicit WrapRow(bool fill = false) : fill_(fill) {
        setContentsMargins(0, 0, 0, 0);
        setSpacing(8);
    }
    ~WrapRow() override {
        while (auto* item = takeAt(0)) delete item;
    }
    void addItem(QLayoutItem* item) override { items_.append(item); invalidate(); }
    int count() const override { return items_.size(); }
    QLayoutItem* itemAt(int i) const override { return items_.value(i); }
    QLayoutItem* takeAt(int i) override {
        if (i < 0 || i >= count()) return nullptr;
        auto* item = items_.takeAt(i);
        invalidate();
        return item;
    }
    QSize minimumSize() const override {
        QSize size(0, 0);
        for (auto* item : items_)
            if (!item->isEmpty()) size = size.expandedTo(item->sizeHint());
        return size.grownBy(contentsMargins());
    }
    QSize sizeHint() const override { return minimumSize(); }
    bool hasHeightForWidth() const override { return true; }
    int heightForWidth(int width) const override { return arrange(QRect(0, 0, width, 0), false); }
    void setGeometry(const QRect& rect) override {
        QLayout::setGeometry(rect);
        arrange(rect, true);
    }
private:
    int arrange(const QRect& rect, bool place) const {
        const auto area = rect.marginsRemoved(contentsMargins());
        const auto dir = parentWidget() ? parentWidget()->layoutDirection() : Qt::LeftToRight;
        int y = area.y();
        for (int i = 0; i < count();) {
            const int first = i;
            int used = 0, height = 0, visible = 0;
            for (; i < count(); ++i) {
                if (items_[i]->isEmpty()) continue;
                const auto size = items_[i]->sizeHint();
                const int next = used + (visible ? spacing() : 0) + size.width();
                if (visible && next > area.width()) break;
                used = next;
                height = qMax(height, size.height());
                ++visible;
            }
            if (!visible) break;
            if (y != area.y()) y += spacing();
            if (place) {
                int x = area.x();
                int extra = fill_ ? qMax(0, area.width() - used) : 0;
                for (int j = first; j < i; ++j) {
                    if (items_[j]->isEmpty()) continue;
                    const int share = extra / visible--;
                    extra -= share;
                    const auto size = items_[j]->sizeHint();
                    const QRect cell(x, y, size.width() + share, height);
                    items_[j]->setGeometry(QStyle::visualRect(dir, area, cell));
                    x += cell.width() + spacing();
                }
            }
            y += height;
        }
        return y - rect.y() + contentsMargins().bottom();
    }

    QList<QLayoutItem*> items_;
    const bool fill_;
};
