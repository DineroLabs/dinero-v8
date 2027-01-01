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

// A peer can copy a name. Give the reader a short visual distinction while
// keeping the full ID in details. Neither text is a service approval.
inline QString peerNicknameLabel(const QString& name, const QString& id) {
    if (name.isEmpty() || id.size() != 40) return {};
    return name + QStringLiteral(" · ") + id.left(4) + QStringLiteral("…") + id.right(4);
}

// The wallet owns its server and fallback labels. Match server codes as
// whole words so variants like "S-J" and "NA backup" cannot borrow them,
// while ordinary names like "Nashville" still work.
inline bool reservedPeerName(const QString& name) {
    static const QRegularExpression server(QStringLiteral(
        R"((?:^|[ _-])(?:s[ _-]*j|n[ _-]*a|e[ _-]*u[ _-]*1)(?:[ _-]|$))"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression local(QStringLiteral(
        R"(^[ _-]*(?:(?:this|local)[ _-]*node|(?:private|relay)[ _-]*peer|network[ _-]*peer[ _-]*[0-9]*)[ _-]*$)"),
        QRegularExpression::CaseInsensitiveOption);
    return server.match(name).hasMatch() || local.match(name).hasMatch();
}

inline PeerDisplayName peerDisplayName(const QJsonObject& peer, bool knownServer) {
    static const QRegularExpression idPattern(QStringLiteral(R"(\A[0-9a-f]{40}\z)"));
    static const QRegularExpression agentPattern(QStringLiteral(
        R"(\A(/dinerod(?::[A-Za-z0-9._-]{1,64}|-ios-utreexo|-mac-fullblock)) \((.*)\)/\z)"));
    static const QRegularExpression namePattern(QStringLiteral(R"(\A[A-Za-z0-9_-][A-Za-z0-9 _-]{0,23}\z)"));
    const auto agent = agentPattern.match(peer["subver"].toString());
    if (!agent.hasMatch()) return {};
    // Strip the comment from Client even if the nickname cannot be shown.
    // The raw user agent remains available in diagnostics.
    const QString client = agent.captured(1) + "/";
    const QString name = agent.captured(2);
    const QString id = peer["node_id"].toString();
    if (knownServer || !peer["identity_proven"].toBool() || !idPattern.match(id).hasMatch() ||
        !namePattern.match(name).hasMatch() || name.endsWith(' ') || name.contains("  ") ||
        reservedPeerName(name)) return {{}, {}, client};
    return {name, id, client};
}

} // namespace dinero::qt
