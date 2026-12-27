// Copyright (c) 2026 The Dinero Developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include "topologysection.h"
#include "dashboardtypes.h"

#include <QGraphicsEllipseItem>
#include <QGraphicsScene>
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
