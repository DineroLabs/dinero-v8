// Copyright (c) 2026 The Dinero Developers. Distributed under the MIT license.
#pragma once

#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QStringList>

namespace ServiceDiscoveryPolicy {
inline QString poolKey() {
    return QStringLiteral("mining/discoveredPools_v1");
}
inline QString usePoolKey() {
    return QStringLiteral("mining/useDiscoveredPools_v1");
}
inline QString path(const QString &datadir) {
    return QDir(datadir).filePath("p2p-services-v1.json");
}

struct Listing {
    bool pool;
    QString approval;
    QString endpoint;
    qint64 expires;
};

inline bool valid(const QString &record, bool pool) {
    static const QRegularExpression hex(QStringLiteral("\\A[0-9a-f]+\\z"));
    const auto f = record.split(':');
    if (f.size() != (pool ? 3 : 2) || f[0].size() != 40 || f[1].size() != 64) return false;
    for (int i : {0, 1}) {
        if (!hex.match(f[i]).hasMatch() || f[i] == QString(f[i].size(), '0')) return false;
    }
    if (!pool) return true;
    const int fee = f[2].toInt();
    return fee >= 0 && fee <= 10000 && QString::number(fee) == f[2];
}

inline bool independent(const QString &primary, const QString &backup, bool pool) {
    return (primary.isEmpty() && backup.isEmpty()) ||
           (valid(primary, pool) &&
            (backup.isEmpty() ||
             (valid(backup, pool) && primary.section(':', 0, 0) != backup.section(':', 0, 0) &&
              primary.section(':', 1, 1) != backup.section(':', 1, 1))));
}

// Display only. The daemon or miner resolves the current endpoint when it connects.
inline QList<Listing> listings(const QByteArray &bytes, qint64 now) {
    if (bytes.size() > 128 * 1024) return {};
    auto root = QJsonDocument::fromJson(bytes).object();
    const auto rows = root.value("services").toArray();
    if (root.value("version").toInt() != 1 || root.value("network").toString() != "mainnet" ||
        rows.size() > 256)
        return {};
    QList<Listing> out;
    const QRegularExpression socket(QStringLiteral("\\A(?:[0-9.]+|\\[[a-f0-9:]+\\]):[0-9]{1,5}\\z"));
    for (const auto &row : rows) {
        const auto obj = row.toObject();
        const auto kind = obj.value("kind").toString();
        const bool pool = kind == "pool";
        const auto issued = obj.value("issued").toInteger(-1),
                   expires = obj.value("expires").toInteger(-1);
        const int fee = obj.value("fee_bps").toInt(-1);
        const auto endpoint = obj.value("endpoint").toString();
        if ((!pool && kind != "tower") || (!pool && fee != 0) || issued < 0 ||
            issued > 0xffffffffLL - 900 || issued - 600 > now ||
            expires <= now || expires != issued + 900 || endpoint.size() > 48 ||
            !socket.match(endpoint).hasMatch())
            continue;
        auto approval = obj.value("node").toString() + ":" + obj.value("key").toString();
        if (pool) approval += ":" + QString::number(fee);
        if (valid(approval, pool)) out.push_back({pool, approval, endpoint, expires});
    }
    return out;
}
inline QStringList minerArgs(const QString &datadir, const QString &saved) {
    const auto entries = saved.split(',');
    if (datadir.isEmpty() || entries.size() > 2 || !valid(entries.first(), true) ||
        (entries.size() == 2 &&
         (entries.last().isEmpty() || !independent(entries.first(), entries.last(), true))))
        return {};
    QStringList args{"--service-directory", path(datadir)};
    for (int i = 0; i < entries.size(); ++i) {
        const auto f = entries[i].split(':');
        args << (i ? "--backup-pool-node" : "--pool-node") << f[0]
             << (i ? "--backup-server-pubkey" : "--server-pubkey") << f[1]
             << (i ? "--backup-max-pool-fee-bps" : "--max-pool-fee-bps") << f[2];
    }
    return args;
}
} // namespace ServiceDiscoveryPolicy
