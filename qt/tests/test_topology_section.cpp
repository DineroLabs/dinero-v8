// Copyright (c) 2026 The Dinero Developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "topologysection.h"
#include "dashboardtypes.h"

#include <QGraphicsEllipseItem>
#include <QGraphicsScene>
#include <QGraphicsView>
#include <QScrollBar>
#include <QToolButton>
#include <QLabel>
#include <QPainter>
#include <QtTest/QtTest>

using dinero::qt::dashboard::TopologyEdge;
using dinero::qt::dashboard::TopologyNode;
using dinero::qt::dashboard::TopologySection;
using dinero::qt::dashboard::TopologySnapshot;

class TestTopologySection : public QObject {
    Q_OBJECT

private Q_SLOTS:
    void empty_snapshot_renders_header() {
        TopologySection s;
        s.setTopologySnapshot({});
        QCOMPARE(s.renderedNodeCountForTest(), 0);
        QCOMPARE(s.renderedEdgeCountForTest(), 0);
        const auto labels = s.findChildren<QLabel*>();
        bool found = false;
        for (auto* l : labels) {
            if (l->text() == QStringLiteral("Topology — 0 nodes / 0 paths")) {
                found = true;
                break;
            }
        }
        QVERIFY(found);
    }

    void snapshot_counts_are_rendered() {
        TopologySnapshot snap;
        TopologyNode self;
        self.id = "self";
        self.label = "This node";
        self.kind = "self";
        self.connected = true;
        TopologyNode peer;
        peer.id = "peer:1.2.3.4:20999";
        peer.label = "1.2.3.4:20999";
        peer.endpoint = "1.2.3.4:20999";
        peer.kind = "direct";
        peer.connected = true;
        snap.nodes = {self, peer};
        TopologyEdge edge;
        edge.from_id = "self";
        edge.to_id = peer.id;
        edge.kind = "direct";
        snap.edges = {edge};

        TopologySection s;
        s.setTopologySnapshot(snap);
        QCOMPARE(s.renderedNodeCountForTest(), 2);
        QCOMPARE(s.renderedEdgeCountForTest(), 1);
    }

    void dense_map_fits_and_preserves_zoom() {
        TopologySection section;
        section.resize(920, 430);
        section.show();
        auto* view = section.findChild<QGraphicsView*>();
        auto* closer = section.findChild<QToolButton*>("topologyZoomIn");
        auto* farther = section.findChild<QToolButton*>("topologyZoomOut");
        auto* fit = section.findChild<QToolButton*>("topologyFit");
        QVERIFY(view && closer && farther && fit);
        QVERIFY(QTest::qWaitForWindowExposed(&section));
        auto graph = [](int n) {
            TopologySnapshot s;
            s.nodes.append(TopologyNode{"self", "This node", {}, "self", {}, -1, true});
            for (int i = 0; i < n; ++i) {
                const QString addr = QString("192.0.2.%1:20999").arg(i + 1);
                const auto id = "peer:" + addr;
                const bool hint = i >= 125;
                const auto kind = hint ? "hint" : (i < 3 ? "fleet" : "direct");
                const auto label = i < 4 ? QStringList{"SJ", "NA", "EU1", "Archive West"}.at(i) : addr;
                s.nodes.append(TopologyNode{id, label, addr, kind, {}, -1, !hint,
                                            i == 3 ? QString(40, 'a') : QString()});
                s.edges.append(TopologyEdge{"self", id, hint ? "hint" : "direct", {}});
            }
            return s;
        };
        const auto checkFit = [&](int count) {
            QCoreApplication::processEvents();
            const auto visible = view->mapToScene(view->viewport()->rect()).boundingRect();
            QVector<QRectF> dots;
            for (auto* item : view->scene()->items()) {
                if (!qgraphicsitem_cast<QGraphicsEllipseItem*>(item)) continue;
                const auto bounds = item->sceneBoundingRect();
                QVERIFY(visible.contains(bounds));
                for (const auto& previous : dots) QVERIFY(!previous.intersects(bounds));
                dots.append(bounds);
                QVERIFY(!item->toolTip().isEmpty());
            }
            QCOMPARE(dots.size(), count + 1);
            QCOMPARE(section.renderedEdgeCountForTest(), count);
        };
        section.setTopologySnapshot(graph(6));
        checkFit(6);
        const double smallGraphScale = view->transform().m11();
        const auto dense = graph(135);
        section.setTopologySnapshot(dense);
        checkFit(135);
        const auto scale = view->transform().m11();
        QVERIFY(scale < smallGraphScale);
        closer->click();
        closer->click();
        QVERIFY(view->transform().m11() > scale);
        QCOMPARE(view->dragMode(), QGraphicsView::ScrollHandDrag);
        auto* bar = view->verticalScrollBar();
        QVERIFY(bar->maximum() > bar->minimum());
        bar->setValue(bar->minimum() + 7);
        const int position = bar->value();
        const auto before = view->transform().m11();
        for (int i = 0; i < 4; ++i) section.setTopologySnapshot(dense);
        QCOMPARE(view->transform().m11(), before);
        QVERIFY(qAbs(bar->value() - position) <= 1);
        farther->click();
        QVERIFY(view->transform().m11() < before);
        fit->click();
        QCOMPARE(view->transform().m11(), scale);
        checkFit(135);
        section.resize(480, 315);
        checkFit(135);
        section.setTopologySnapshot(graph(6));
        checkFit(6);
    }

    void dinero_mark_on_every_node() {
        TopologySnapshot snap;
        snap.nodes = {
            {"self", "This node", {}, "self", {}},
            {"peer", "Peer", {}, "direct", "hot"},
            {"demoted", "Demoted", {}, "direct", "demote"},
            {"fleet", "EU1", {}, "fleet", "hot"},
            {"relay", "Relay", {}, "relay_virtual", "warm"},
            {"hint", "Hint", {}, "hint", "relay_candidate"},
        };
        TopologySection section;
        section.setTopologySnapshot(snap);
        auto* scene = section.findChild<QGraphicsScene*>();
        QVERIFY(scene);
        int circles = 0;
        for (auto* item : scene->items()) {
            auto* dot = qgraphicsitem_cast<QGraphicsEllipseItem*>(item);
            if (!dot) continue;
            ++circles;
            const auto center = dot->sceneBoundingRect().center();
            QCOMPARE(scene->itemAt(center, QTransform()), item);
            QVERIFY(item->data(0).canConvert<TopologyNode>());

            QImage image(64, 64, QImage::Format_ARGB32_Premultiplied);
            image.fill(Qt::transparent);
            QPainter painter(&image);
            scene->render(&painter, image.rect(), dot->mapRectToScene(dot->rect()));
            painter.end();

            // The D's stem, both currency strokes and the curve cross the center line.
            int bands = 0;
            bool inside = false;
            for (int x = 0; x < image.width(); ++x) {
                const bool orange = image.pixel(x, image.height() / 2) == qRgb(255, 153, 61);
                if (orange && !inside) ++bands;
                inside = orange;
            }
            QCOMPARE(bands, 4);
        }
        QCOMPARE(circles, snap.nodes.size());
    }
};

QTEST_MAIN(TestTopologySection)
#include "test_topology_section.moc"
