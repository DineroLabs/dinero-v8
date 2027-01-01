#include <QtTest>
#include <QFile>
#include <QJsonDocument>
#include <QJsonArray>
#include <QJsonObject>
#include <QCryptographicHash>
#include "upgradepolicy.h"

class TestUpgradePolicy : public QObject {
    Q_OBJECT
private Q_SLOTS:
    void parse() {
        const auto v = UpgradePolicy::parseVersion("v8.1.12-metal-fix1");
        QCOMPARE(v.major, 8); QCOMPARE(v.minor, 1); QCOMPARE(v.patch, 12);
        QVERIFY(!UpgradePolicy::parseVersion("unknown").valid());
        QVERIFY(!UpgradePolicy::parseVersion("8.x.1").valid());
        QCOMPARE(UpgradePolicy::compare(UpgradePolicy::parseVersion("8.1.9"), UpgradePolicy::parseVersion("8.1.12")), -1);
    }
    void nodeReleaseHeightParsing() {
        QCOMPARE(UpgradePolicy::parseReleaseActivationHeight(QJsonObject{{"release_activation_height", 125000}}),
                 std::optional<quint32>(125000));
        QCOMPARE(UpgradePolicy::parseReleaseActivationHeight(QJsonObject{{"release_activation_height", 4294967295.0}}),
                 std::optional<quint32>());  // node's "unset" sentinel
        QCOMPARE(UpgradePolicy::parseReleaseActivationHeight(QJsonObject{{"release_activation_height", 0}}),
                 std::optional<quint32>());
        QCOMPARE(UpgradePolicy::parseReleaseActivationHeight(QJsonObject{{"release_activation_height", "125000"}}),
                 std::optional<quint32>());
        QCOMPARE(UpgradePolicy::parseReleaseActivationHeight(QJsonObject{}), std::optional<quint32>());
        // The Dinero pool's height counts as soon as there is one.
        const auto both = [](double next) {
            return UpgradePolicy::parseReleaseActivationHeight(QJsonObject{
                {"release_activation_height", 150000}, {"dinero_shielded_activation_height", next}});
        };
        QCOMPARE(both(250000), std::optional<quint32>(250000));
        QCOMPARE(both(4294967295.0), std::optional<quint32>(150000));
    }
    // docs/release/network-upgrade.v8.3.1.json is copied to a release once the
    // height is chosen. Until then no wallet may read it as a notice.
    void dineroPoolNotice() {
        QFile f(QStringLiteral(UPGRADE_TEMPLATE));
        QVERIFY(f.open(QIODevice::ReadOnly));
        auto notice = QJsonDocument::fromJson(f.readAll()).object();
        QVERIFY(!UpgradePolicy::parseNotice(notice, "dinero-qt").present);
        notice["activation_height"] = 250000;
        for (const auto* component : {"dinero-qt", "dinerod"})
            QVERIFY2(UpgradePolicy::parseNotice(notice, component).present, component);
        const auto parsed = UpgradePolicy::parseNotice(notice, "dinero-qt");
        const std::optional<quint32> old(150000), updated(250000);
        const auto state = [&](const char* app, quint32 tip, std::optional<quint32> node) {
            const auto r = UpgradePolicy::evaluate(app, "v8.3.1", parsed, tip, node);
            return QString("%1 %2").arg(UpgradePolicy::stateName(r.state)).arg(r.blocksLeft);
        };
        QCOMPARE(state("8.2.11", 220000, old), QString("update_required 30000"));
        QCOMPARE(state("8.2.11", 250000, old), QString("required_overdue 0"));
        QCOMPARE(state("8.3.1", 220000, updated), QString("scheduled_ready 30000"));
        QCOMPARE(state("8.3.1", 250000, updated), QString("none -1"));
        QCOMPARE(state("8.3.0", 220000, updated), QString("scheduled_ready 30000"));
        QCOMPARE(state("8.3.0", 250000, updated), QString("update_available -1"));
    }
    void sharedVectors() {
        QFile f(QStringLiteral(UPGRADE_VECTORS));
        QVERIFY(f.open(QIODevice::ReadOnly));
        const QByteArray bytes = f.readAll();
        // Pin the v8.2.0 desktop vectors. Sync this file with DineroDPI before its release.
        QCOMPARE(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex(),
                 QByteArray("8da1160917a32657136faaa5db15e19737a4787c61a595df24daa40305661c86"));
        const auto root = QJsonDocument::fromJson(bytes).object();
        const auto cases = root["cases"].toArray();
        QVERIFY(cases.size() >= 19);
        for (const auto& cv : cases) {
            const auto c = cv.toObject();
            const auto notice = c["notice"].isObject()
                ? UpgradePolicy::parseNotice(c["notice"].toObject(), "dinero-qt") : UpgradePolicy::Notice{};
            std::optional<quint32> nodeH;
            if (c["node_release_height"].isDouble()) nodeH = quint32(c["node_release_height"].toDouble());
            const auto r = UpgradePolicy::evaluate(c["app"].toString(), c["latest"].toString(), notice,
                                                   quint32(c["tip"].toDouble()), nodeH);
            const auto e = c["expect"].toObject();
            QVERIFY2(UpgradePolicy::stateName(r.state) == e["state"].toString(),
                     qPrintable(c["name"].toString() + " got " + UpgradePolicy::stateName(r.state)));
            const qint64 want = e["blocks_left"].isNull() ? -1 : qint64(e["blocks_left"].toDouble());
            QVERIFY2(r.blocksLeft == want, qPrintable(c["name"].toString() + " blocks_left " + QString::number(r.blocksLeft)));
        }
    }
};
QTEST_GUILESS_MAIN(TestUpgradePolicy)
#include "test_upgrade_policy.moc"
