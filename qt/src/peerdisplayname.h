// Copyright (c) 2026 The Dinero Developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
#pragma once

#include <QJsonObject>
#include <QRegularExpression>

namespace dinero::qt {

struct PeerDisplayName {
    QString name;
    QString id;
    QString client;
};

// A connected peer proves its ID, but can choose any nickname. Never use
// this display text to select an endpoint or classify a peer as a seed.
inline PeerDisplayName peerDisplayName(const QJsonObject& peer) {
    if (!peer["identity_proven"].toBool()) return {};
    static const QRegularExpression idPattern(QStringLiteral(R"(\A[0-9a-f]{40}\z)"));
    static const QRegularExpression agentPattern(QStringLiteral(
        R"(\A(/dinerod(?::[A-Za-z0-9._-]{1,64}|-ios-utreexo|-mac-fullblock)) \(([A-Za-z0-9_-][A-Za-z0-9 _-]{0,23})\)/\z)"));
    const QString id = peer["node_id"].toString();
    if (!idPattern.match(id).hasMatch()) return {};
    const auto agent = agentPattern.match(peer["subver"].toString());
    if (!agent.hasMatch()) return {};
    const QString name = agent.captured(2);
    if (name.endsWith(' ') || name.contains("  ")) return {};
    return {name, id, agent.captured(1) + "/"};
}

} // namespace dinero::qt
