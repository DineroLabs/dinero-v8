// Copyright (c) 2026 The Dinero Developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "topologysection.h"
#include "dinerosign.h"

#include <QBrush>
#include <QCoreApplication>
#include <QFont>
#include <QGraphicsEllipseItem>
#include <QGraphicsLineItem>
#include <QGraphicsScene>
#include <QGraphicsTextItem>
#include <QGraphicsView>
#include <QHBoxLayout>
#include <QKeySequence>
#include <QLabel>
#include <QMenu>
#include <QPainter>
#include <QPalette>
#include <QPen>
#include <QRegularExpression>
#include <QResizeEvent>
#include <QShortcut>
#include <QStringList>
#include <QTextDocument>
#include <QToolButton>
#include <QVariant>
#include <QVBoxLayout>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>

namespace dinero::qt::dashboard {

namespace {
constexpr double kNodeRadius = 16.0;
}

// Zoom is relative to the scale that fits the current graph in this window.
class TopologyView final : public QGraphicsView {
public:
    using QGraphicsView::QGraphicsView;

    void zoomBy(double factor) {
        zoom_ = std::clamp(zoom_ * factor, 1.0, 12.0);
        refit();
    }

    void refit() {
        const auto area = sceneRect();
        if (area.isEmpty() || viewport()->width() < 8 || viewport()->height() < 8) return;
        const auto center = mapToScene(viewport()->rect()).boundingRect().center();
        const double fit = std::min({1.0, (viewport()->width() - 6.0) / area.width(),
                                     (viewport()->height() - 6.0) / area.height()});
        setTransform(QTransform::fromScale(fit * zoom_, fit * zoom_));
        setDragMode(zoom_ > 1.0 ? ScrollHandDrag : NoDrag);
        centerOn(zoom_ > 1.0 ? center : area.center());
        placeLabels();
    }

protected:
    void resizeEvent(QResizeEvent* event) override {
        QGraphicsView::resizeEvent(event);
        refit();
    }
    void wheelEvent(QWheelEvent* event) override {
        if (event->modifiers().testFlag(Qt::ControlModifier) && event->angleDelta().y()) {
            zoomBy(event->angleDelta().y() > 0 ? 1.25 : 0.8);
            event->accept();
        } else {
            QGraphicsView::wheelEvent(event);
        }
    }

private:
    // Keep text readable when the dots shrink. Try the other side of a
    // node when the first choice would obscure a neighbor or its label.
    void placeLabels() {
        const auto items = scene()->items(Qt::AscendingOrder);
        QVector<QRectF> occupied;
        for (auto* item : items) {
            if (item->type() == QGraphicsEllipseItem::Type)
                occupied.push_back(item->sceneBoundingRect().adjusted(-2, -2, 2, 2));
        }
        const double scale = 1.0 / transform().m11();
        const double pad = kNodeRadius + 4.0;
        for (auto* item : items) {
            if (item->type() != QGraphicsTextItem::Type) continue;
            item->setScale(scale);
            const auto size = item->boundingRect().size() * scale;
            const auto p = item->data(1).toPointF();
            item->hide();
            for (const QPointF offset : {QPointF(-size.width()/2, pad),
                                         QPointF(-size.width()/2, -pad - size.height()),
                                         QPointF(pad, -size.height()/2),
                                         QPointF(-pad - size.width(), -size.height()/2)}) {
                const QRectF label(p + offset, size);
                if (!sceneRect().contains(label)) continue;
                if (std::any_of(occupied.begin(), occupied.end(),
                        [&](const QRectF& box) { return label.intersects(box); })) continue;
                item->setPos(label.topLeft());
                item->show();
                occupied.push_back(label);
                break;
            }
        }
    }

    double zoom_{1.0};
};

namespace {
constexpr double kPi = 3.14159265358979323846;

class TopologyLabel final : public QGraphicsTextItem {
public:
    using QGraphicsTextItem::QGraphicsTextItem;
    void paint(QPainter* painter, const QStyleOptionGraphicsItem* option, QWidget* widget) override {
        const auto bg = defaultTextColor().lightness() > 127 ? QColor(22, 31, 42, 230)
                                                              : QColor(250, 251, 253, 230);
        painter->save();
        painter->setPen(Qt::NoPen);
        painter->setBrush(bg);
        painter->drawRoundedRect(boundingRect(), 3, 3);
        painter->restore();
        QGraphicsTextItem::paint(painter, option, widget);
    }
};

class TopologyDot final : public QGraphicsEllipseItem {
public:
    TopologyDot(const QPointF& center, const QColor& color)
        : QGraphicsEllipseItem(-kNodeRadius, -kNodeRadius, 2 * kNodeRadius, 2 * kNodeRadius) {
        setPos(center);
        // Keep the node color on the rim and give the orange mark a contrasting fill.
        setPen(QPen(color, 2.5));
        setBrush(color.darker(280));
        setZValue(1);  // Long neighboring labels must not cover the mark.
    }

    void paint(QPainter* painter, const QStyleOptionGraphicsItem* option, QWidget* widget) override {
        QGraphicsEllipseItem::paint(painter, option, widget);
        paintDineroSign(*painter, rect().adjusted(5, 5, -5, -5));
    }
};

QVector<TopologyNode> nodesOfKind(const TopologySnapshot& snapshot,
                                  std::initializer_list<QString> kinds) {
    QVector<TopologyNode> out;
    for (const auto& node : snapshot.nodes) {
        for (const auto& kind : kinds) {
            if (node.kind == kind) {
                out.push_back(node);
                break;
            }
        }
    }
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) {
        return a.id < b.id;
    });
    return out;
}

bool isBannableEndpoint(const QString& endpoint) {
    if (endpoint.trimmed().startsWith(QStringLiteral("relay:"))) {
        return false;
    }
    QString host = endpoint.trimmed();
    if (host.startsWith('[')) {
        const int close = host.indexOf(']');
        if (close <= 1) return false;
        host = host.mid(1, close - 1);
    } else if (host.count(':') == 1) {
        host = host.left(host.lastIndexOf(':'));
    }
    static const QRegularExpression ipv4(
        QStringLiteral(R"(^(\d{1,3}\.){3}\d{1,3}$)"));
    static const QRegularExpression ipv6(
        QStringLiteral(R"(^[0-9a-fA-F:]+$)"));
    return ipv4.match(host).hasMatch() ||
           (host.contains(':') && ipv6.match(host).hasMatch());
}

}  // namespace

TopologySection::TopologySection(QWidget* parent) : QFrame(parent) {
    setFrameShape(QFrame::StyledPanel);
    setFrameShadow(QFrame::Sunken);

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(8, 8, 8, 8);
    root->setSpacing(8);

    header_label_ = new QLabel(tr("Topology — waiting for peers"), this);
    QFont f = header_label_->font();
    f.setBold(true);
    header_label_->setFont(f);
    auto* heading = new QHBoxLayout;
    heading->addWidget(header_label_, 1);
    root->addLayout(heading);

    scene_ = new QGraphicsScene(this);
    view_ = new TopologyView(scene_, this);
    const auto addZoom = [this, heading](const QString& id, const QString& label,
                                        QKeySequence key, double factor) {
        auto* button = new QToolButton(this);
        button->setObjectName(id);
        button->setText(label);
        button->setToolTip(key.toString(QKeySequence::NativeText));
        button->setMinimumSize(30, 26);
        auto* shortcut = new QShortcut(key, this);
        shortcut->setContext(Qt::WidgetWithChildrenShortcut);
        connect(shortcut, &QShortcut::activated, button, &QToolButton::click);
        connect(button, &QToolButton::clicked, view_, [this, factor] { view_->zoomBy(factor); });
        heading->addWidget(button);
    };
    addZoom("topologyZoomOut", "−", QKeySequence::ZoomOut, 0.8);
    addZoom("topologyZoomIn", "+", QKeySequence::ZoomIn, 1.25);
    addZoom("topologyFit", QCoreApplication::translate("DesktopShell", "Fit content"),
            QKeySequence(QStringLiteral("Ctrl+0")), 0.0);
    view_->setRenderHint(QPainter::Antialiasing, true);
    view_->setFocusPolicy(Qt::StrongFocus);
    view_->setResizeAnchor(QGraphicsView::AnchorViewCenter);
    view_->setFrameShape(QFrame::NoFrame);
    view_->setMinimumHeight(260);
    view_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    view_->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    view_->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(view_, &QGraphicsView::customContextMenuRequested,
            this, &TopologySection::onContextMenuRequested);
    root->addWidget(view_);
}

void TopologySection::setTopologySnapshot(const TopologySnapshot& snapshot) {
    scene_->clear();
    rendered_nodes_ = snapshot.nodes.size();
    rendered_edges_ = snapshot.edges.size();

    header_label_->setText(tr("Topology — %1 nodes / %2 paths")
        .arg(rendered_nodes_)
        .arg(rendered_edges_));

    QHash<QString, QPointF> positions;
    const QPointF center(0.0, 0.0);

    for (const auto& node : snapshot.nodes) {
        if (node.kind == QStringLiteral("self")) {
            positions.insert(node.id, center);
            break;
        }
    }

    const auto connected = nodesOfKind(snapshot, {
        QStringLiteral("direct"),
        QStringLiteral("fleet"),
        QStringLiteral("relay_virtual"),
    });
    const auto hints = nodesOfKind(snapshot, {QStringLiteral("hint")});
    // Give each dot room for its hit target. Connected peers occupy the
    // inner rings and relay hints start on a separate ring.
    double radius = 96.0;
    const auto place = [&](const QVector<TopologyNode>& nodes, double phase) {
        for (int first = 0; first < nodes.size();) {
            const int capacity = int(2 * kPi * radius / 46.0);
            const int count = std::min(capacity, int(nodes.size()) - first);
            for (int i = 0; i < count; ++i)
                positions.insert(nodes[first + i].id, positionFor(i, count, radius, phase));
            first += count;
            radius += 54.0;
            phase += kPi / count;
        }
    };
    place(connected, -kPi / 2.0);
    place(hints, -kPi / 3.0);

    for (const auto& edge : snapshot.edges) {
        if (!positions.contains(edge.from_id) || !positions.contains(edge.to_id)) {
            continue;
        }
        auto color = colorForEdge(edge);
        color.setAlpha(snapshot.nodes.size() > 30 ? 88 : 200);
        QPen pen(color);
        pen.setWidthF(edge.kind == QStringLiteral("hint") ? 1.1 : 1.8);
        if (edge.kind == QStringLiteral("relay_virtual")) {
            pen.setStyle(Qt::DashLine);
        } else if (edge.kind == QStringLiteral("hint")) {
            pen.setStyle(Qt::DotLine);
        }
        auto* item = scene_->addLine(QLineF(positions.value(edge.from_id),
                                            positions.value(edge.to_id)),
                                     pen);
        if (!edge.via_relay.isEmpty()) {
            item->setToolTip(tr("%1 via %2").arg(edge.kind, edge.via_relay));
        } else {
            item->setToolTip(edge.kind);
        }
    }

    for (const auto& node : snapshot.nodes) {
        const QPointF p = positions.value(node.id, center);
        auto* dot = new TopologyDot(p, colorForNode(node));
        scene_->addItem(dot);
        dot->setToolTip(nodeTooltip(node));
        dot->setData(0, QVariant::fromValue(node));
    }
    scene_->setSceneRect(scene_->itemsBoundingRect().adjusted(-68, -34, 68, 34));

    // Keep every node interactive. In a dense graph the other labels are
    // available on hover, without a wall of overlapping addresses.
    for (const auto& node : snapshot.nodes) {
        if (snapshot.nodes.size() > 14 && node.kind != "self" &&
            node.kind != "fleet" && node.named_node_id.isEmpty()) continue;
        const QPointF p = positions.value(node.id, center);
        auto* text = new TopologyLabel(node.label);
        scene_->addItem(text);
        text->document()->setDocumentMargin(2);
        text->setZValue(0.5);
        QFont font = text->font();
        font.setPointSize(node.kind == QStringLiteral("self") ? 9 : 8);
        font.setBold(node.kind == QStringLiteral("self") ||
                     node.kind == QStringLiteral("fleet"));
        text->setFont(font);
        text->setDefaultTextColor(palette().color(QPalette::WindowText));
        text->setData(1, p);
        text->setToolTip(nodeTooltip(node));
        text->setData(0, QVariant::fromValue(node));
    }
    view_->refit();
}

void TopologySection::onContextMenuRequested(const QPoint& pos) {
    const QPointF scene_pos = view_->mapToScene(pos);
    TopologyNode node;
    bool found = false;
    for (auto* item : scene_->items(scene_pos)) {
        const auto value = item->data(0);
        if (value.canConvert<TopologyNode>()) {
            node = value.value<TopologyNode>();
            found = true;
            break;
        }
    }
    if (!found || node.kind == QStringLiteral("self")) return;

    QMenu menu(this);
    auto* copy_endpoint = menu.addAction(tr("Copy endpoint"));
    copy_endpoint->setEnabled(!node.endpoint.isEmpty());
    auto* reconnect = menu.addAction(tr("Try direct reconnect"));
    reconnect->setEnabled(node.kind != QStringLiteral("relay_virtual") &&
                          node.kind != QStringLiteral("hint") &&
                          !node.endpoint.isEmpty());
    QAction* dial_hint = nullptr;
    if (node.kind == QStringLiteral("hint")) {
        dial_hint = menu.addAction(tr("Dial via relay hint"));
    }
    QAction* disconnect = nullptr;
    QAction* ban_1h = nullptr;
    QAction* ban_24h = nullptr;
    if (node.connected) {
        menu.addSeparator();
        disconnect = menu.addAction(tr("Disconnect peer"));
        ban_1h = menu.addAction(tr("Ban 1 hour"));
        ban_24h = menu.addAction(tr("Ban 24 hours"));
        const bool can_ban = isBannableEndpoint(node.endpoint);
        ban_1h->setEnabled(can_ban);
        ban_24h->setEnabled(can_ban);
    }

    QAction* chosen = menu.exec(view_->mapToGlobal(pos));
    if (!chosen) return;
    if (chosen == copy_endpoint) {
        Q_EMIT copyEndpointRequested(node.endpoint);
    } else if (chosen == reconnect) {
        Q_EMIT tryDirectReconnectRequested(node.endpoint);
    } else if (chosen == dial_hint) {
        HintRow hint;
        hint.target_node_id_hex = targetIdFromHintNode(node);
        hint.endpoint = node.endpoint;
        Q_EMIT dialRelayHintRequested(hint);
    } else if (chosen == disconnect) {
        Q_EMIT disconnectPeerRequested(node.endpoint);
    } else if (chosen == ban_1h) {
        Q_EMIT banPeerRequested(node.endpoint, 3600);
    } else if (chosen == ban_24h) {
        Q_EMIT banPeerRequested(node.endpoint, 86400);
    }
}

QPointF TopologySection::positionFor(int index, int count, double radius,
                                     double phase_radians) {
    if (count <= 0) return {};
    const double angle = phase_radians + (2.0 * kPi * index / count);
    return QPointF(std::cos(angle) * radius * 1.85, std::sin(angle) * radius);
}

QString TopologySection::nodeTooltip(const TopologyNode& node) {
    QStringList lines;
    lines << node.label;
    if (!node.named_node_id.isEmpty()) lines << QStringLiteral("Node ID: %1").arg(node.named_node_id);
    if (!node.endpoint.isEmpty()) lines << node.endpoint;
    lines << QStringLiteral("kind: %1").arg(node.kind);
    if (!node.bucket.isEmpty()) lines << QStringLiteral("bucket: %1").arg(node.bucket);
    if (node.quality_score >= 0) {
        lines << QStringLiteral("quality: %1").arg(node.quality_score);
    }
    lines << (node.connected ? QStringLiteral("connected")
                             : QStringLiteral("known hint only"));
    return lines.join('\n');
}

QColor TopologySection::colorForNode(const TopologyNode& node) {
    if (node.kind == QStringLiteral("self")) return QColor(48, 120, 210);
    if (node.kind == QStringLiteral("fleet")) return QColor(70, 155, 90);
    if (node.kind == QStringLiteral("relay_virtual")) return QColor(130, 85, 210);
    if (node.kind == QStringLiteral("hint")) return QColor(185, 190, 200);
    if (node.bucket == QStringLiteral("demote")) return QColor(220, 145, 65);
    return QColor(80, 150, 220);
}

QColor TopologySection::colorForEdge(const TopologyEdge& edge) {
    if (edge.kind == QStringLiteral("relay_virtual")) return QColor(130, 85, 210);
    if (edge.kind == QStringLiteral("hint")) return QColor(150, 155, 165);
    return QColor(80, 150, 220);
}

QString TopologySection::targetIdFromHintNode(const TopologyNode& node) {
    if (node.id.startsWith(QStringLiteral("hint:"))) {
        return node.id.mid(QStringLiteral("hint:").size());
    }
    return {};
}

}  // namespace dinero::qt::dashboard
