#pragma once

#include <QString>
#include <QStringList>

#include <optional>

class QProcess;

namespace dinero::qt {

// How the app starts its own node, follows it until it answers, and stops it.

// The node stops when the app is gone, and when the app closes the pipe to it.
QStringList daemonLifetimeArgs();

// Asks the node to stop by closing that pipe, and waits. This works at any
// moment, also while the node is still opening its chain and has no RPC yet.
// Only a node that is still running after the wait is ended by force.
void stopDaemonOrKill(QProcess* daemon, int waitMs = 120'000);

// The part of the start the node is at, from the newest "[Startup] ..." line in
// its output file (see include/common/startup.h). Empty when it wrote none.
struct DaemonStartup {
    QString step;
    qint64 done = 0;
    qint64 total = 0;
};
std::optional<DaemonStartup> readDaemonStartup(const QString& datadir);

// The node holds its folder and has begun to load a chain. That takes longer
// than the app should wait before it shows its window.
bool daemonIsLoadingChain(const std::optional<DaemonStartup>& startup);

// The same in words for the start notice.
QString daemonStartupText(const DaemonStartup& startup);

}  // namespace dinero::qt
