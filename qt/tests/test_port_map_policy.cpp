// Router port mapping default for the embedded node (portmappolicy.h).
#include "portmappolicy.h"

#include <QSettings>
#include <QTemporaryDir>
#include <QtTest>

class PortMapPolicyTest : public QObject {
    Q_OBJECT
private Q_SLOTS:
    // A user who never chose gets port mapping; a stored choice is kept,
    // including "off" saved by v8.2.7, which had it off by default.
    void mappingIsOnUnlessTheUserTurnedItOff() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QSettings settings(dir.filePath("settings.ini"), QSettings::IniFormat);

        QVERIFY(!settings.contains(PortMapPolicy::key()));
        QVERIFY(PortMapPolicy::enabled(settings));

        settings.setValue(PortMapPolicy::key(), false);
        QVERIFY(!PortMapPolicy::enabled(settings));

        settings.setValue(PortMapPolicy::key(), true);
        QVERIFY(PortMapPolicy::enabled(settings));
    }

    // The key is the one v8.2.7 stored; a rename would drop users' choices.
    void theStoredKeyIsTheV827One() {
        QCOMPARE(PortMapPolicy::key(), QStringLiteral("network/p2p_portmap_user_enabled_v2"));
    }

    // The pre-8.2.7 automatic value is not read: only an explicit choice counts.
    void theOldAutomaticValueIsIgnored() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QSettings settings(dir.filePath("settings.ini"), QSettings::IniFormat);
        settings.setValue("network/p2p_portmap_auto_allowed_v1", false);
        QVERIFY(PortMapPolicy::enabled(settings));
    }
};

QTEST_GUILESS_MAIN(PortMapPolicyTest)
#include "test_port_map_policy.moc"
