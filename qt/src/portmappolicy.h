#pragma once

#include <QSettings>
#include <QString>

// Router port mapping (UPnP/NAT-PMP) for the embedded node.
namespace PortMapPolicy {

// Written only by Network → Enable router port mapping.
inline QString key() { return QStringLiteral("network/p2p_portmap_user_enabled_v2"); }

// On unless the user turned it off. Inbound peers matter on a young chain,
// and the node's shutdown no longer waits on a router that never answers.
// A stored choice, including "off" from v8.2.7, is kept.
inline bool enabled(const QSettings& settings) { return settings.value(key(), true).toBool(); }

}  // namespace PortMapPolicy
