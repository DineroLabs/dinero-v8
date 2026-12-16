#include <QApplication>
#include <QStandardPaths>
#include <QDir>
#include <QCoreApplication>
#include <QProcess>
#include <QSettings>
#include <QTcpSocket>
#include <QThread>
#include <QElapsedTimer>
#include <QDebug>
#include <QFile>
#include <QFileInfo>
#include <QLockFile>
#include <iostream>
#include <memory>
#include <functional>
#include <optional>
#include <string>
#include "bundledsnapshotpolicy.h"
#include "daemonstartuppolicy.h"
#include "daemonoutput.h"
#include "walletrecoverypolicy.h"
#include <QMessageBox>
#include <QPushButton>
#include <QCheckBox>
#include <QIcon>
#include <QMenu>
#include <QTranslator>
#include <QProgressDialog>
#include <QFileDialog>
#include <QLocale>
#include <QEventLoop>
#include <QTimer>
#include <QMutex>
#include <QPointer>
#include <QDateTime>
#include <QJsonDocument>
#include <QJsonObject>
#ifndef Q_OS_WIN
#include <signal.h>
#include <sys/types.h>
#endif
#ifdef Q_OS_WIN
// windows.h pollutes the global namespace with #defines for ERROR, DELETE,
// IN, OUT, etc. Several of those collide with enum values in our Qt UI
// headers (DebugConsole::LogLevel::ERROR is the most common offender).
// WIN32_LEAN_AND_MEAN trims most of the pollution; we explicitly undef
// the few macros that still come through and clash here.
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  ifdef ERROR
#    undef ERROR
#  endif
#  ifdef DELETE
#    undef DELETE
#  endif
#  ifdef IN
#    undef IN
#  endif
#  ifdef OUT
#    undef OUT
#  endif
#endif
#include "mainwindow.h"
#include "desktopstyle.h"
#include "build_identity.h"
#include "debugconsole.h"
#include "portcheck.h"
#include "apprestart.h"
#include "i18n.h"

#include "swaplaunchpolicy.h"
#include "portmappolicy.h"
#include "minercontroller.h"
#include <solo_miner/build_identity.h>

#ifdef HAVE_QT_QUICK
#include <QQmlApplicationEngine>
#include <QQmlContext>
#endif

// Global pointer to debug console for message handler
// Using QPointer to safely handle object deletion
static QPointer<dinero::DebugConsole> g_debugConsole;
static QMutex g_logMutex;

namespace {

constexpr int kDineroMainnetP2PPort = 20999;

bool p2pPortMappingAllowed() {
    return PortMapPolicy::enabled(QSettings());
}

QString bundledTorPath() {
#ifdef Q_OS_MAC
    const QFileInfo candidate(QDir(QCoreApplication::applicationDirPath())
        .absoluteFilePath("../Resources/tor/tor/tor"));
    if (candidate.exists() && candidate.isFile() && candidate.isExecutable() &&
        !candidate.isSymLink()) {
        return candidate.absoluteFilePath();
    }
#endif
    return {};
}

void appendDaemonNetworkArgs(QStringList& args) {
    args << "--listen" << "--p2pport" << QString::number(kDineroMainnetP2PPort)
         << "--rpc" << "--rpcport" << "20998";
    if (p2pPortMappingAllowed()) {
        args << "--portmap=auto";
    }
    // The Swap tab's "Enable swaps" switch.
    args << SwapLaunchPolicy::daemonArgs(QSettings().value(SwapLaunchPolicy::enabledKey(), false).toBool(),
                                        QSettings().value(SwapLaunchPolicy::bitcoinWalletKey(), false).toBool());
}

QStringList currentBootstrapAddnodes() {
    return {
        "-addnode=173.249.200.59:20999", // SJ
        "-addnode=172.93.167.32:20999",  // NA
        "-addnode=92.118.190.62:20999",  // EU1
    };
}

// Height-specific snapshots shipped in the app's Resources. The newest is the
// fresh-install primary; older files are retained only to restart an exact
// persisted AssumeUTXO lifecycle created by the previous desktop release.
// All remain armed on every start. The daemon treats them as inert on an
// ordinary synced datadir, but an interrupted first sync needs the exact old
// artifact even after the app bundle has been upgraded.
constexpr char kBundledSnapshotPrimary[] = "dinero-assumeutxo-198077-v6-full.dat";
constexpr char kBundledSnapshotV828[] = "dinero-assumeutxo-169068-v6-full.dat";
constexpr char kBundledSnapshotPreviousRelease[] = "dinero-assumeutxo-167856-v6-full.dat";
constexpr char kBundledSnapshotImmediatePrevious[] = "dinero-assumeutxo-163965-v6-full.dat";
constexpr char kBundledSnapshotPreviousPrimary[] = "dinero-assumeutxo-155650-v6-full.dat";
constexpr char kBundledSnapshotPriorFullV6[] = "dinero-assumeutxo-153578-v6-full.dat";
constexpr char kBundledSnapshotRecentFallback[] = "dinero-assumeutxo-153051-v6-full.dat";
constexpr char kBundledSnapshotFallback[] = "dinero-assumeutxo-148375-v5.dat";
constexpr char kBundledSnapshotLegacyFallback[] = "dinero-assumeutxo-99677-v4.dat";
constexpr char kBundledSnapshotOldestFallback[] = "utxo-snapshot-65300.dat";

QString findBundledSnapshot(const char* filename) {
    // Locate a bundled snapshot across platform install layouts:
    //  - macOS .app: applicationDirPath() == <app>/Contents/MacOS → ../Resources/<file>
    //  - Windows / Linux: bundled next to the executable (install root)
    const QString appDir = QCoreApplication::applicationDirPath();
    const QString file = QString::fromLatin1(filename);
    const QStringList candidates = {
        QFileInfo(appDir + "/../Resources/" + file).absoluteFilePath(),  // macOS .app bundle
        QFileInfo(appDir + "/" + file).absoluteFilePath(),               // Windows/Linux next-to-exe
    };
    QString snapshotPath;
    for (const QString& candidate : candidates) {
        if (QFile::exists(candidate)) {
            return candidate;
        }
    }
    return {};
}

void appendAssumeUtxoSnapshotArgs(QStringList& args, const QString& datadir) {
    if (datadir.isEmpty()) {
        return;
    }

    const auto selected = dinero::qt::SelectBundledSnapshots({
        findBundledSnapshot(kBundledSnapshotPrimary).toStdString(),
        findBundledSnapshot(kBundledSnapshotV828).toStdString(),
        findBundledSnapshot(kBundledSnapshotPreviousRelease).toStdString(),
        findBundledSnapshot(kBundledSnapshotImmediatePrevious).toStdString(),
        findBundledSnapshot(kBundledSnapshotPreviousPrimary).toStdString(),
        findBundledSnapshot(kBundledSnapshotPriorFullV6).toStdString(),
        findBundledSnapshot(kBundledSnapshotRecentFallback).toStdString(),
        findBundledSnapshot(kBundledSnapshotFallback).toStdString(),
        findBundledSnapshot(kBundledSnapshotLegacyFallback).toStdString(),
        findBundledSnapshot(kBundledSnapshotOldestFallback).toStdString()});
    const QString primary = QString::fromStdString(selected.primary);
    if (primary.isEmpty()) {
        qWarning() << "No bundled AssumeUTXO snapshot found — a fresh datadir will sync from genesis";
        return;
    }

    qInfo() << "Arming bundled AssumeUTXO primary" << primary;
    args << QString("--assumeutxo_snapshot=%1").arg(primary);
    QStringList fallbacks;
    for (const auto& path : selected.fallbacks) {
        const auto fallback = QString::fromStdString(path);
        qInfo() << "Arming exact-lifecycle AssumeUTXO fallback" << fallback;
        fallbacks << fallback;
    }
    if (!fallbacks.isEmpty()) {
        args << QString("--assumeutxo_snapshot_fallbacks=%1").arg(fallbacks.join(';'));
    }
    // Wallet-usable-at-tip during background validation: without this the
    // desktop default profile (mac_fullblock) holds the active tip at the
    // snapshot base until the genesis->base replay completes, so a payment
    // received above the base shows 0 confirmations (and never reaches the
    // wallet index) for the whole first-run validation window — hours of
    // "where's my money?" on every fresh install. The full-v6 snapshot is verified
    // against its selected header-chain commitment and burial before loading; validation
    // still runs to completion in the background (#361 forward-connect;
    // the posture the iOS profile has always shipped).
    args << QStringLiteral("--assumeutxo_forward_connect=1");
}

} // namespace

// Temporary message handler - suppresses output until Debug Console is ready
static void suppressingMessageHandler(QtMsgType type, const QMessageLogContext& context, const QString& msg) {
  // Suppress all output in production builds
  // In debug builds, still print critical errors to stderr
#ifndef QT_NO_DEBUG
  if (type == QtCriticalMsg || type == QtFatalMsg) {
    fprintf(stderr, "[FATAL] %s\n", msg.toUtf8().constData());
  }
#endif
}

// Custom Qt message handler - redirects all qDebug/qWarning/qCritical to Debug Console
static void customMessageHandler(QtMsgType type, const QMessageLogContext& context, const QString& msg) {
  QMutexLocker locker(&g_logMutex);

  // Map Qt message types to DebugConsole log levels
  dinero::DebugConsole::LogLevel level;
  switch (type) {
    case QtDebugMsg:
      level = dinero::DebugConsole::LogLevel::DEBUG;
      break;
    case QtInfoMsg:
      level = dinero::DebugConsole::LogLevel::INFO;
      break;
    case QtWarningMsg:
      level = dinero::DebugConsole::LogLevel::WARNING;
      break;
    case QtCriticalMsg:
    case QtFatalMsg:
      level = dinero::DebugConsole::LogLevel::ERROR;
      break;
    default:
      level = dinero::DebugConsole::LogLevel::INFO;
  }

  // Send to debug console if available
  // Use queued connection to ensure GUI is fully initialized
  // QPointer will automatically become null if the object is destroyed
  if (!g_debugConsole.isNull()) {
    // Capture by value to avoid dangling pointer issues
    QPointer<dinero::DebugConsole> consolePtr = g_debugConsole;
    QMetaObject::invokeMethod(g_debugConsole.data(), [consolePtr, level, msg]() {
      // Check if console still exists when lambda executes
      if (!consolePtr.isNull()) {
        consolePtr->logGuiEvent(level, msg);
      }
    }, Qt::QueuedConnection);
  }

  // Also print to stderr in debug builds (helpful for development)
#ifndef QT_NO_DEBUG
  fprintf(stderr, "%s\n", msg.toUtf8().constData());
#endif
}

static QString defaultDataDir() {
#if defined(Q_OS_WIN)
    const QString appData = QDir::fromNativeSeparators(qEnvironmentVariable("APPDATA"));
    const QString dir = appData.isEmpty()
        ? QDir::home().filePath("Dinero")
        : QDir(appData).filePath("Dinero");
#elif defined(Q_OS_MAC)
    const QString legacyDir = QDir::home().filePath(".dinero");
    const QString dir = QDir::home().filePath("Library/Application Support/Dinero");

    if (!QDir(dir).exists() && QDir(legacyDir).exists()) {
        QDir().mkpath(QFileInfo(dir).absolutePath());
        if (QDir().rename(legacyDir, dir)) {
            qInfo() << "Migrated macOS Dinero data directory from" << legacyDir << "to" << dir;
        } else {
            qWarning() << "Could not migrate macOS Dinero data directory from" << legacyDir
                       << "to" << dir << "- continuing with legacy directory";
            return legacyDir;
        }
    }
#else
    const QString dir = QDir::home().filePath(".dinero");
#endif
    QDir().mkpath(dir);
    return dir;
}

static QString defaultMinerPath() {
    const QString appDir = QCoreApplication::applicationDirPath();
#if defined(Q_OS_MAC)
    return QDir(appDir).absoluteFilePath("../Resources/dinero-miner");
#elif defined(Q_OS_WIN)
    return QDir(appDir).absoluteFilePath("dinero-miner.exe");
#else
    return QDir(appDir).absoluteFilePath("dinero-miner");
#endif
}

static QString defaultDaemonPath() {
    const QString appDir = QCoreApplication::applicationDirPath();
    QDir dir(appDir);

#if defined(Q_OS_MAC)
    // Check multiple possible locations in priority order
    QString homeDir = QDir::homePath();
    QStringList possiblePaths = {
        dir.absoluteFilePath("../Resources/dinerod"), // macOS app bundle Resources
        dir.absoluteFilePath("dinerod"),           // Same directory (packaged binaries)
        dir.absoluteFilePath("../dinerod"),        // Parent directory (build directory)
        dir.absoluteFilePath("../../../dinerod"),  // .app bundle structure
        homeDir + "/Desktop/MAC_DINERO/bin/dinerod",  // Desktop deployment folder
        "/usr/local/bin/dinerod",                  // System installation
    };

    for (const QString& path : possiblePaths) {
        QFileInfo info(path);
        if (info.exists() && info.isExecutable()) {
            qDebug() << "Found daemon at:" << info.absoluteFilePath();
            return info.absoluteFilePath();
        }
    }

    // If not found, return most likely path (will fail with clear error)
    qWarning() << "Daemon binary not found in any expected location";
    qWarning() << "Searched paths:" << possiblePaths;
    return dir.absoluteFilePath("dinerod");

#elif defined(Q_OS_WIN)
    // Windows: check same directory first, then parent
    QStringList possiblePaths = {
        dir.absoluteFilePath("dinerod.exe"),
        dir.absoluteFilePath("../dinerod.exe"),
    };
    for (const QString& path : possiblePaths) {
        if (QFileInfo(path).exists()) {
            return path;
        }
    }
    return dir.absoluteFilePath("dinerod.exe");

#else
    // Linux/BSD: check same directory first, then parent, then system
    QStringList possiblePaths = {
        dir.absoluteFilePath("dinerod"),
        dir.absoluteFilePath("../dinerod"),
        "/usr/local/bin/dinerod",
        "/usr/bin/dinerod",
    };
    for (const QString& path : possiblePaths) {
        QFileInfo info(path);
        if (info.exists() && info.isExecutable()) {
            return info.absoluteFilePath();
        }
    }
    return dir.absoluteFilePath("dinerod");
#endif
}

// Path to dinero-cli, used by the graceful-shutdown helper to send a
// `dinero-cli stop` RPC before falling back to terminate()/kill(). Mirrors
// defaultDaemonPath()'s search order; dinero-cli ships in the same directory
// as dinerod on every platform.
static QString defaultCliPath() {
    const QString appDir = QCoreApplication::applicationDirPath();
    QDir dir(appDir);

#if defined(Q_OS_MAC)
    QString homeDir = QDir::homePath();
    QStringList possiblePaths = {
        dir.absoluteFilePath("../Resources/dinero-cli"),
        dir.absoluteFilePath("dinero-cli"),
        dir.absoluteFilePath("../dinero-cli"),
        dir.absoluteFilePath("../../../dinero-cli"),
        homeDir + "/Desktop/MAC_DINERO/bin/dinero-cli",
        "/usr/local/bin/dinero-cli",
    };
    for (const QString& path : possiblePaths) {
        QFileInfo info(path);
        if (info.exists() && info.isExecutable()) {
            return info.absoluteFilePath();
        }
    }
    return dir.absoluteFilePath("dinero-cli");

#elif defined(Q_OS_WIN)
    QStringList possiblePaths = {
        dir.absoluteFilePath("dinero-cli.exe"),
        dir.absoluteFilePath("../dinero-cli.exe"),
    };
    for (const QString& path : possiblePaths) {
        if (QFileInfo(path).exists()) {
            return path;
        }
    }
    return dir.absoluteFilePath("dinero-cli.exe");

#else
    QStringList possiblePaths = {
        dir.absoluteFilePath("dinero-cli"),
        dir.absoluteFilePath("../dinero-cli"),
        "/usr/local/bin/dinero-cli",
        "/usr/bin/dinero-cli",
    };
    for (const QString& path : possiblePaths) {
        QFileInfo info(path);
        if (info.exists() && info.isExecutable()) {
            return info.absoluteFilePath();
        }
    }
    return dir.absoluteFilePath("dinero-cli");
#endif
}

// === Daemon orphan-process lifecycle (rc6 backlog item, fixed in v2.2.6-rc2) ===
//
// Problem: when dinero-qt exits or crashes, the dinerod child it spawned
// can survive — leaking a process, holding port 20998, and locking the
// datadir. Visible to users as zombie dinerod processes after a Qt crash;
// visible in the smoke harness as a leftover daemon between test modes
// blocking the next dinerod from binding RPC.
//
// Fix has two parts:
//
//   1. gracefulShutdownDaemon(): a clean shutdown sequence that runs on
//      normal Qt exit (when app.exec() returns). Sends `dinero-cli stop`
//      first so dinerod flushes wallet / chain / mempool state to disk,
//      then falls back to QProcess::terminate() and finally kill() if
//      the daemon doesn't acknowledge.
//
//   2. assignDaemonToWinJobObject(): on Windows only, the dinerod child
//      is assigned to a Job Object with JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE.
//      When dinero-qt's last handle to the job closes — including on
//      hard crashes that bypass app.exec() — the Windows kernel kills
//      every process in the job. Bulletproof on Windows.
//
// POSIX (Linux/macOS) gets the same crash cleanup through dinerod's
// --embedded-parent-pid mode. Qt passes its own PID when it launches the
// bundled daemon; dinerod arms PR_SET_PDEATHSIG on Linux and kqueue parent
// monitoring on macOS/BSD. Normal operator daemons do not pass that flag.

#ifdef Q_OS_WIN
// Single per-process Job Object that owns every dinerod we spawn. Created
// on first call to assignDaemonToWinJobObject(); never explicitly closed
// — the OS releases the handle on dinero-qt exit, which is exactly the
// trigger for KILL_ON_JOB_CLOSE.
static HANDLE g_dinerodJob = NULL;
#endif

static void assignDaemonToWinJobObject(QProcess* daemonProc) {
#ifdef Q_OS_WIN
    if (!daemonProc) return;

    if (g_dinerodJob == NULL) {
        g_dinerodJob = CreateJobObjectW(NULL, NULL);
        if (g_dinerodJob == NULL) {
            qWarning() << "CreateJobObject failed (error" << GetLastError()
                       << ") — daemon orphan cleanup on crash will not work";
            return;
        }
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(g_dinerodJob,
                                     JobObjectExtendedLimitInformation,
                                     &limits, sizeof(limits))) {
            qWarning() << "SetInformationJobObject failed (error" << GetLastError()
                       << ") — daemon orphan cleanup on crash may not work";
        }
    }

    DWORD pid = static_cast<DWORD>(daemonProc->processId());
    if (pid == 0) {
        qWarning() << "Daemon QProcess has no PID; skipping Job Object assignment";
        return;
    }
    HANDLE childHandle = OpenProcess(PROCESS_SET_QUOTA | PROCESS_TERMINATE,
                                     FALSE, pid);
    if (childHandle == NULL) {
        qWarning() << "OpenProcess(" << pid << ") failed (error" << GetLastError()
                   << ") — daemon will not be tied to parent lifetime";
        return;
    }
    if (!AssignProcessToJobObject(g_dinerodJob, childHandle)) {
        DWORD err = GetLastError();
        // ERROR_ACCESS_DENIED here usually means the child already belongs
        // to a non-nestable job (rare on modern Windows; some Defender
        // configs do this). Log and continue — the graceful-shutdown path
        // still applies on normal exit.
        qWarning() << "AssignProcessToJobObject failed (error" << err
                   << ") — daemon will rely on graceful shutdown only";
    }
    CloseHandle(childHandle);
#else
    Q_UNUSED(daemonProc);
#endif
}

// Set when the app is quitting on purpose (aboutToQuit). The unexpected-
// daemon-exit handler checks this so a daemon we terminate during shutdown
// doesn't trigger a "daemon exited unexpectedly" dialog.
static bool g_quittingCleanly = false;

static QString daemonLogTail(const QString& datadir, int maxLines = 20) {
    const QStringList candidates = {
        dinero::qt::daemonOutputLogPath(datadir),
        QDir(datadir).filePath("debug.log"),
        QDir(datadir).filePath("dinero.log"),
        QDir(datadir).filePath("p2p.log")};
    QFile log;
    QString selected;
    for (const QString& path : candidates) {
        QFileInfo info(path);
        if (!info.isFile()) continue;
        if (selected.isEmpty() || info.lastModified() > QFileInfo(selected).lastModified()) {
            selected = path;
        }
    }
    if (selected.isEmpty()) {
        return QStringLiteral("(no daemon log found in %1)").arg(datadir);
    }
    log.setFileName(selected);
    if (!log.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return QStringLiteral("(could not read %1)").arg(selected);
    }
    // debug.log can be large; read only the trailing 64 KiB.
    const qint64 kTailBytes = 64 * 1024;
    if (log.size() > kTailBytes) {
        log.seek(log.size() - kTailBytes);
    }
    const QStringList lines = QString::fromUtf8(log.readAll())
                                  .split('\n', Qt::SkipEmptyParts);
    const int start = qMax(0, static_cast<int>(lines.size()) - maxLines);
    return QStringLiteral("Last lines of %1:\n%2")
        .arg(selected, lines.mid(start).join('\n'));
}

static QString datadirLockDiagnostic(const QString& datadir) {
    const QString lockPath = QDir(datadir).filePath("dinerod.lock");
    const QString pidPath = QDir(datadir).filePath("dinerod.pid");
    QStringList details{QStringLiteral("Datadir lock: %1").arg(lockPath)};

    QFile pidFile(pidPath);
    if (pidFile.open(QIODevice::ReadOnly | QIODevice::Text)) {
        details << QStringLiteral("PID file: %1").arg(QString::fromUtf8(pidFile.readAll()).trimmed());
    } else {
        details << QStringLiteral("PID file: absent");
    }

#ifdef Q_OS_MAC
    QProcess lsof;
    lsof.start(QStringLiteral("/usr/sbin/lsof"),
               {QStringLiteral("-t"), QStringLiteral("--"), lockPath});
    if (lsof.waitForFinished(2000)) {
        const QStringList owners = QString::fromUtf8(lsof.readAllStandardOutput())
                                       .split('\n', Qt::SkipEmptyParts);
        if (owners.isEmpty()) {
            details << QStringLiteral("Current lock owner: none");
        } else {
            for (const QString& pid : owners) {
                QProcess ps;
                ps.start(QStringLiteral("/bin/ps"),
                         {QStringLiteral("-p"), pid, QStringLiteral("-o"), QStringLiteral("comm=")});
                ps.waitForFinished(1000);
                const QString command = QString::fromUtf8(ps.readAllStandardOutput()).trimmed();
                details << QStringLiteral("Current lock owner: PID %1%2")
                               .arg(pid, command.isEmpty() ? QString() : QStringLiteral(" (%1)").arg(command));
            }
        }
    } else {
        details << QStringLiteral("Current lock owner: unavailable (lsof timed out)");
    }
#endif
    return details.join('\n');
}

static QString daemonFailureDetails(QProcess* process, const QString& datadir) {
    Q_UNUSED(process);
    return QStringLiteral("%1\n\n%2")
        .arg(daemonLogTail(datadir, 40), datadirLockDiagnostic(datadir));
}

static void gracefulShutdownDaemon(QProcess* daemonProc, const QString& datadir) {
    if (!daemonProc) return;
    if (daemonProc->state() != QProcess::Running) {
        qDebug() << "Daemon already stopped; nothing to do";
        return;
    }

    qDebug() << "Shutting down daemon (RPC stop -> terminate -> kill)...";

    // Step 1: graceful RPC stop using the cookie from this daemon's datadir.
    // History download and P2P workers may still be active when Qt closes.
    const QString cliPath = defaultCliPath();
    constexpr int kGracefulStopMs = 120'000;
    if (QFile::exists(cliPath)) {
        QProcess stopProc;
        stopProc.start(cliPath, QStringList() << (QStringLiteral("-datadir=") + datadir)
                       << "-rpcclienttimeout=5" << "stop");
        const bool accepted = stopProc.waitForFinished(7000)
            && stopProc.exitStatus() == QProcess::NormalExit && stopProc.exitCode() == 0;
        if (daemonProc->state() == QProcess::NotRunning
            || daemonProc->waitForFinished(accepted ? kGracefulStopMs : 5000)) {
            qDebug() << "Daemon exited after RPC stop attempt"
                     << daemonProc->exitCode() << daemonProc->exitStatus();
            return;
        }
        qWarning() << "Daemon still active after RPC stop attempt; escalating";
    } else {
        qDebug() << "dinero-cli not found at" << cliPath << "; skipping RPC stop";
    }

    // Step 2: ask the OS to terminate (SIGTERM on POSIX,
    // CtrlBreak/CloseWindow on Windows GUI; for our console-less daemon
    // this typically just calls TerminateProcess after a short grace).
    daemonProc->terminate();
    if (daemonProc->waitForFinished(5000)) {
        qDebug() << "Daemon terminated";
        return;
    }

    // Step 3: hard kill. Last resort; daemon may have left state in an
    // inconsistent disk state, but on next start dinerod will doctor-check
    // and recover.
    qWarning() << "Daemon didn't respond to terminate() within 5s; calling kill()";
    daemonProc->kill();
    daemonProc->waitForFinished(3000);
}

// Exit code for genesis mismatch (must match dinerod main.cpp)
static constexpr int GENESIS_MISMATCH_EXIT_CODE = 10;

// Check if daemon is running by testing connection to RPC port.
// TCP-bind only — does NOT prove the daemon is responding to requests.
// Used as a fast pre-check; pair with isDaemonHealthy() for liveness.
static bool isDaemonRunning(int timeoutMs = 100) {
    return tcpPortAccepts("127.0.0.1", 20998, timeoutMs);
}

// Check if daemon is actually serving HTTP. Sends a no-auth POST and
// requires *some* HTTP response within timeout — even a 401 proves the
// HTTP server is alive. A bound port that hangs (stuck dinerod in
// chainstate recovery, REORG ABORT loop, or mid-startup) returns false.
static bool isDaemonHealthy(int timeoutMs = 3000) {
    QTcpSocket socket;
    socket.connectToHost("127.0.0.1", 20998);
    if (!socket.waitForConnected(timeoutMs)) {
        return false;
    }
    // Minimal JSON-RPC ping. No cookie auth needed — we just want to
    // see ANY HTTP status line back.
    const QByteArray body =
        "{\"jsonrpc\":\"1.0\",\"id\":\"qt-ping\",\"method\":\"getblockcount\",\"params\":[]}";
    QByteArray req = "POST / HTTP/1.1\r\n"
                     "Host: 127.0.0.1:20998\r\n"
                     "Content-Type: application/json\r\n"
                     "Content-Length: " + QByteArray::number(body.size()) + "\r\n"
                     "Connection: close\r\n\r\n" + body;
    socket.write(req);
    if (!socket.waitForBytesWritten(timeoutMs)) {
        return false;
    }
    if (!socket.waitForReadyRead(timeoutMs)) {
        return false;
    }
    QByteArray response = socket.readAll();
    return response.startsWith("HTTP/");
}

// Find PIDs of any dinerod processes whose --datadir matches ours.
// Used to clean up orphans from prior force-quit Qt sessions before
// spawning a fresh daemon. Returns empty list if none found or pgrep
// is unavailable.
static QList<qint64> findStaleDinerodPids(const QString& datadir) {
    QList<qint64> pids;
#ifndef Q_OS_WIN
    QProcess pgrep;
    pgrep.start("pgrep", QStringList() << "-f" << "/dinerod ");
    if (!pgrep.waitForFinished(2000)) {
        pgrep.kill();
        return pids;
    }
    const QStringList lines = QString::fromUtf8(pgrep.readAllStandardOutput())
                                  .split('\n', Qt::SkipEmptyParts);
    const QString datadirNorm = QDir::cleanPath(datadir);
    for (const QString& pidStr : lines) {
        bool ok = false;
        qint64 pid = pidStr.trimmed().toLongLong(&ok);
        if (!ok || pid <= 0) continue;
        // Read this PID's full command line to check --datadir match.
        QProcess ps;
        ps.start("ps", QStringList() << "-p" << QString::number(pid) << "-o" << "command=");
        if (!ps.waitForFinished(1000)) {
            ps.kill();
            continue;
        }
        const QString cmd = QString::fromUtf8(ps.readAllStandardOutput());
        // Match either `--datadir <path>` or `--datadir=<path>`.
        // Skip non-dinerod processes whose path happens to contain "/dinerod ".
        if (!cmd.contains("/dinerod ") && !cmd.endsWith("/dinerod")) continue;
        if (cmd.contains("--datadir=" + datadirNorm) ||
            cmd.contains("--datadir " + datadirNorm) ||
            cmd.contains("-datadir=" + datadirNorm) ||
            cmd.contains("-datadir " + datadirNorm)) {
            pids.append(pid);
        }
    }
#else
    Q_UNUSED(datadir);
#endif
    return pids;
}

// Cleanly terminate any stale dinerod processes for our datadir.
// Sends SIGTERM, waits up to 10s, then SIGKILLs survivors. Safe to
// call when no orphans exist (no-op).
static void killStaleDinerodForDatadir(const QString& datadir) {
#ifndef Q_OS_WIN
    QList<qint64> pids = findStaleDinerodPids(datadir);
    if (pids.isEmpty()) return;
    qWarning() << "Found stale dinerod PIDs for our datadir, terminating:" << pids;
    for (qint64 pid : pids) {
        ::kill(static_cast<pid_t>(pid), SIGTERM);
    }
    // Grace period for graceful shutdown (chainstate flush).
    for (int i = 0; i < 50; ++i) {  // 10s total
        QThread::msleep(200);
        QList<qint64> remaining;
        for (qint64 pid : pids) {
            if (::kill(static_cast<pid_t>(pid), 0) == 0) remaining.append(pid);
        }
        if (remaining.isEmpty()) {
            qDebug() << "All stale dinerod PIDs exited cleanly";
            return;
        }
        pids = remaining;
    }
    // Anyone still alive is wedged. Hard-kill is the right call here:
    // they were already orphan/stuck (no parent UI, RPC unresponsive).
    qWarning() << "Stale dinerod PIDs did not exit on SIGTERM, sending SIGKILL:" << pids;
    for (qint64 pid : pids) {
        ::kill(static_cast<pid_t>(pid), SIGKILL);
    }
    QThread::msleep(500);
#else
    Q_UNUSED(datadir);
#endif
}

// Robust, cross-platform orphan sweep: kill any Dinero process (dinerod OR
// dinero-seeder) holding the daemon RPC port (127.0.0.1:20998), identified by
// PORT rather than by command-line/datadir matching. Both killStaleDinerodForDatadir
// and killStaleOrphanSeeders match by cmdline and were complete no-ops on Windows,
// so a force-quit/crash dinerod — OR an orphaned dinero-seeder (issue #295: a
// seeder squats 127.0.0.1:20998 so a fresh dinerod can never bind RPC) — kept the
// port and EVERY relaunch hit the "Daemon Failed" dialog. The caller only reaches
// here once any running daemon is confirmed unhealthy (a healthy one is adopted
// earlier), so the port-holder is a wedged orphan; the name check
// (dinerod/dinero-seeder) prevents collateral kills of unrelated processes
// (notably NOT dinero-qt itself). Non-static so the MainWindow daemon-restart
// retry path (mainwindow.cpp) can sweep the port before re-spawning, too.
void killStaleDinerodByPort() {
    constexpr int kRpcPort = 20998;
#ifdef Q_OS_WIN
    QProcess ps;
    ps.start("powershell", QStringList()
        << "-NoProfile" << "-Command"
        << QStringLiteral(
               "Get-NetTCPConnection -State Listen -LocalPort %1 -ErrorAction SilentlyContinue | "
               "ForEach-Object { $p = Get-Process -Id $_.OwningProcess -ErrorAction SilentlyContinue; "
               "if ($p -and ($p.Name -eq 'dinerod' -or $p.Name -eq 'dinero-seeder')) { $p.Id } }").arg(kRpcPort));
    if (!ps.waitForFinished(4000)) { ps.kill(); return; }
    const QStringList pidLines = QString::fromUtf8(ps.readAllStandardOutput())
                                     .split('\n', Qt::SkipEmptyParts);
    for (const QString& pidStr : pidLines) {
        bool ok = false;
        qint64 pid = pidStr.trimmed().toLongLong(&ok);
        if (!ok || pid <= 0) continue;
        qWarning() << "Killing orphan Dinero process (dinerod/seeder) holding RPC port" << kRpcPort << "PID" << pid;
        QProcess tk;
        tk.start("taskkill", QStringList() << "/F" << "/PID" << QString::number(pid));
        tk.waitForFinished(3000);
    }
    QThread::msleep(500);
#else
    auto pidsOnPort = [&]() -> QList<qint64> {
        QList<qint64> out;
        QProcess lsof;
        lsof.start("lsof", QStringList() << "-nP"
                   << QStringLiteral("-iTCP:%1").arg(kRpcPort) << "-sTCP:LISTEN" << "-t");
        if (!lsof.waitForFinished(2000)) { lsof.kill(); return out; }
        const QStringList lines = QString::fromUtf8(lsof.readAllStandardOutput())
                                      .split('\n', Qt::SkipEmptyParts);
        for (const QString& s : lines) {
            bool ok = false;
            qint64 pid = s.trimmed().toLongLong(&ok);
            if (!ok || pid <= 0) continue;
            // Confirm the process is dinerod before killing.
            QProcess pscomm;
            pscomm.start("ps", QStringList() << "-p" << QString::number(pid) << "-o" << "comm=");
            if (!pscomm.waitForFinished(1000)) { pscomm.kill(); continue; }
            const QString comm = QString::fromUtf8(pscomm.readAllStandardOutput()).trimmed();
            if (comm.endsWith("dinerod") || comm.endsWith("dinero-seeder")) out.append(pid);
        }
        return out;
    };
    QList<qint64> pids = pidsOnPort();
    if (pids.isEmpty()) return;
    for (qint64 pid : pids) {
        qWarning() << "Killing orphan Dinero process (dinerod/seeder) holding RPC port" << kRpcPort << "PID" << pid;
        ::kill(static_cast<pid_t>(pid), SIGTERM);
    }
    QThread::msleep(1500);
    // Hard-kill any survivor still on the port.
    for (qint64 pid : pidsOnPort()) {
        ::kill(static_cast<pid_t>(pid), SIGKILL);
    }
    QThread::msleep(300);
#endif
}

// Sweep orphaned dinero-seeder processes (issue #295: an rc37 seeder
// survived 3 days holding 127.0.0.1:20998, so the fresh dinerod could
// never bind RPC and the GUI waited forever). The seeder is normally a
// child of dinerod; one whose parent is gone (PPID == 1) is by
// definition stale, so killing it can't break a live opt-in seeder.
static void killStaleOrphanSeeders() {
#ifndef Q_OS_WIN
    QProcess pgrep;
    pgrep.start("pgrep", QStringList() << "-f" << "dinero-seeder");
    if (!pgrep.waitForFinished(2000)) {
        pgrep.kill();
        return;
    }
    const QStringList lines = QString::fromUtf8(pgrep.readAllStandardOutput())
                                  .split('\n', Qt::SkipEmptyParts);
    QList<qint64> orphans;
    for (const QString& pidStr : lines) {
        bool ok = false;
        qint64 pid = pidStr.trimmed().toLongLong(&ok);
        if (!ok || pid <= 0) continue;
        QProcess ps;
        ps.start("ps", QStringList() << "-p" << QString::number(pid) << "-o" << "ppid=");
        if (!ps.waitForFinished(1000)) {
            ps.kill();
            continue;
        }
        const qint64 ppid = QString::fromUtf8(ps.readAllStandardOutput())
                                .trimmed().toLongLong();
        if (ppid == 1) orphans.append(pid);
    }
    if (orphans.isEmpty()) return;
    qWarning() << "Found orphaned dinero-seeder PIDs, terminating:" << orphans;
    for (qint64 pid : orphans) {
        ::kill(static_cast<pid_t>(pid), SIGTERM);
    }
    for (int i = 0; i < 15; ++i) {  // 3s grace
        QThread::msleep(200);
        QList<qint64> remaining;
        for (qint64 pid : orphans) {
            if (::kill(static_cast<pid_t>(pid), 0) == 0) remaining.append(pid);
        }
        if (remaining.isEmpty()) return;
        orphans = remaining;
    }
    qWarning() << "Orphaned dinero-seeder PIDs did not exit on SIGTERM, sending SIGKILL:" << orphans;
    for (qint64 pid : orphans) {
        ::kill(static_cast<pid_t>(pid), SIGKILL);
    }
    QThread::msleep(200);
#endif
}

// Start the daemon in the background (returns QProcess* for output capture)
static QProcess* startDaemon(const QString& datadir, dinero::DebugConsole* debugConsole,
                             dinero::qt::WalletIndexStartupMode walletIndexMode) {
    QString daemonPath = defaultDaemonPath();

    // Check if daemon binary exists
    if (!QFile::exists(daemonPath)) {
        qWarning() << "Daemon binary not found at:" << daemonPath;
        return nullptr;
    }

    qDebug() << "Starting daemon:" << daemonPath;
    qDebug() << "Data directory:" << datadir;

    // Create daemon process. Parented to the application instance so the
    // QProcess object itself can never outlive the app (#295); actual child
    // teardown happens in the aboutToQuit handler / post-exec shutdown.
    QProcess* daemonProc = new QProcess(QCoreApplication::instance());

    // Build arguments WITH SEED NODES
    QStringList args;
    if (!datadir.isEmpty()) {
        args << "--datadir" << datadir;
    }
    args << QString("--embedded-parent-pid=%1").arg(QCoreApplication::applicationPid());
    // Scheduled Orchard has no typed adapter for the legacy Lightning oracles.
    // Desktop does not use them, so declare them disabled before daemon startup.
    args << "--lightning.oracles.enable=0";

    // Enable inbound P2P + RPC so Qt wallet can connect and the node can
    // request UPnP/NAT-PMP mapping from the same early launcher used at app boot.
    appendDaemonNetworkArgs(args);
    const QString tor = bundledTorPath();
    if (!tor.isEmpty()) {
        args << "--onion=auto" << "--tormode=automatic"
             << QStringLiteral("--embeddedtorpath=%1").arg(tor);
    }

    // CRITICAL: Add current fleet bootstrap nodes so daemon can connect to network.
    args << currentBootstrapAddnodes();

    // Fresh wallet: fast-sync from the bundled AssumeUTXO snapshot rather than
    // syncing from genesis (removes the long, catch-up-stall-prone first run).
    if (dinero::qt::ShouldArmBundledSnapshot(walletIndexMode))
        appendAssumeUtxoSnapshotArgs(args, datadir);

    // Track C: Liquidity Vault. Daemon defaults are vault=1 and
    // (as of v2.1.29) shadow=0 — credits open for real once a
    // deposit reaches k_credit confirmations. Operators wire the
    // auto-observer by passing `-vault.address=<din1p…>` and
    // optional `-vault.account=<id>` on the daemon command line.

    // A startup-time Keychain prompt can block the GUI event loop. Redirect
    // both streams to a diagnostic file so dinerod never blocks on a full pipe.
    Q_UNUSED(debugConsole);
    QString outputError;
    if (!dinero::qt::configureDaemonOutput(daemonProc, datadir, &outputError)) {
        qWarning() << "Cannot configure daemon output:" << outputError;
        delete daemonProc;
        return nullptr;
    }

    // Start the daemon
    daemonProc->start(daemonPath, args);

    if (!daemonProc->waitForStarted(5000)) {
        qWarning() << "Failed to start daemon:" << daemonProc->errorString();
        delete daemonProc;
        return nullptr;
    }

    qDebug() << "Daemon started successfully with PID:" << daemonProc->processId();

    // Tie this daemon's lifetime to dinero-qt's process handle on Windows
    // so a crash of the GUI takes the daemon down with it. No-op on POSIX
    // (see Phase 2 in the lifecycle comment above).
    assignDaemonToWinJobObject(daemonProc);

    // Wait for daemon to be ready (up to 10 seconds)
    for (int i = 0; i < 100; i++) {
        QThread::msleep(100);

        // Check if daemon exited early (genesis mismatch or other error)
        if (daemonProc->state() == QProcess::NotRunning) {
            qWarning() << "Daemon exited early with code:" << daemonProc->exitCode();
            // Don't delete — caller inspects the exit code and fails loud
            // (#295: silently dropping this left the GUI waiting forever).
            return daemonProc;
        }

        if (isDaemonRunning(100)) {
            qDebug() << "Daemon is ready!";
            return daemonProc;
        }
    }

    qWarning() << "Daemon started but didn't become ready within 10 seconds";
    // Don't delete process - it's still running
    return daemonProc;
}

// Ensure daemon is running, start if needed. Returns QProcess* if we started it.
static QProcess* ensureDaemonRunning(const QString& datadir, dinero::DebugConsole* debugConsole,
                                     dinero::qt::WalletIndexStartupMode walletIndexMode) {
    qDebug() << "═══════════════════════════════════════════════════════";
    qDebug() << "Checking daemon status...";
    qDebug() << "Data directory:" << datadir;

    // Two-stage check: TCP-bind first (fast no-op when port is free),
    // then HTTP ping to confirm the daemon is actually serving requests.
    // Port-bound-but-stuck daemons (chainstate recovery, REORG ABORT)
    // pass the TCP check but fail the HTTP one — without this, the UI
    // would silently attach to a wedged daemon and look broken.
    if (isDaemonRunning(2000) && isDaemonHealthy(3000)) {
        qDebug() << "✅ Daemon is already running and responsive";
        qDebug() << "═══════════════════════════════════════════════════════";
        return nullptr;  // We didn't start it, so we don't own it
    }

    // #341 hardening: before force-sweeping the RPC port, distinguish a WEDGED
    // orphan from a daemon that is merely slow to finish starting. A fast-synced
    // node loading all wallets can legitimately take ~75-90s to serve RPC (see
    // the startup watchdog in mainwindow.cpp) — during that window it holds the
    // port but fails the health check above, and killing it here would bounce a
    // healthy daemon (a second GUI instance, an externally-started dinerod, or a
    // launch race). This path runs pre-event-loop (called from main() before
    // app.exec()), so a bounded wait does not freeze a live UI. If the port is
    // held, wait out the startup window: adopt the daemon the moment it becomes
    // healthy, and only fall through to the sweep if it never does (genuinely
    // wedged/orphaned). When the port is free — the common fresh-launch case —
    // isDaemonRunning() is false and we skip the wait entirely and spawn
    // immediately. A squatting seeder (#295) never becomes healthy, so it still
    // recovers — after the grace window rather than instantly.
    if (isDaemonRunning(1000)) {
        // Windows slow-start: a node with many wallets at high height can take
        // ~150s to serve RPC. Wait well past that before deeming a port-held
        // daemon wedged, so we ADOPT a healthy-but-slow daemon instead of
        // killing it (the 90s default sweept a still-initializing daemon and
        // looped forever). Override with DINERO_QT_STARTUP_GRACE_MS.
        const int envGraceMs = qEnvironmentVariableIntValue("DINERO_QT_STARTUP_GRACE_MS");
        const qint64 kStartupGraceMs = envGraceMs > 0 ? static_cast<qint64>(envGraceMs) : 300000;
        QElapsedTimer settle;
        settle.start();
        while (settle.elapsed() < kStartupGraceMs) {
            if (isDaemonHealthy(2000)) {
                qDebug() << "✅ Port-held daemon became healthy after"
                         << settle.elapsed() << "ms of startup grace — adopting it "
                            "(not sweeping)";
                qDebug() << "═══════════════════════════════════════════════════════";
                return nullptr;  // a healthy daemon owns the port; not ours
            }
            if (!isDaemonRunning(500)) break;  // it exited / freed the port → spawn
            QThread::msleep(1000);
        }
        qWarning() << "RPC port still held by an unresponsive process after the "
                      "startup grace window — treating it as wedged/orphaned and sweeping";
    }

    // Sweep any orphan dinerod from a prior force-quit Qt session that
    // shares our datadir. Without this, the spawn below races with the
    // orphan over port 20998 and the LOCK file. Also sweep orphaned
    // dinero-seeder processes that can squat the RPC port (#295).
    killStaleDinerodForDatadir(datadir);
    killStaleOrphanSeeders();
    killStaleDinerodByPort();

    qDebug() << "Daemon not detected (or unresponsive), attempting to start fresh...";

    // Bounded spawn retry (#295 follow-up). On a quick relaunch the previous
    // session's daemon may still be releasing port 20998 / the datadir LOCK
    // for a second or two, so a fresh dinerod exits 1 ("port in use") on the
    // first attempt and then succeeds. Without a retry the caller fired a
    // scary "daemon exited before the wallet could connect" dialog on every
    // such start, even though the GUI connected fine moments later. Retry a
    // few times — only fall through (and let the caller fail loud) on a
    // genuinely persistent failure.
    constexpr int kMaxSpawnAttempts = 3;
    QProcess* daemonProc = nullptr;
    for (int attempt = 1; attempt <= kMaxSpawnAttempts; ++attempt) {
        daemonProc = startDaemon(datadir, debugConsole, walletIndexMode);

        if (daemonProc && daemonProc->state() != QProcess::NotRunning) {
            qDebug() << "✅ Successfully started daemon";
            qDebug() << "═══════════════════════════════════════════════════════";
            return daemonProc;
        }

        // Genesis mismatch is a real, non-transient condition the caller
        // handles with its own wipe-and-restart flow — never retry it.
        if (daemonProc && daemonProc->exitCode() == GENESIS_MISMATCH_EXIT_CODE) {
            return daemonProc;
        }

        // A wallet recovery folder that dinerod refused to prepare is reported
        // now: the refusal happens before any port is opened, and repeating
        // the preparation is not shown to be safe.
        if (daemonProc) {
            const bool recoveryFolder = QFileInfo::exists(QDir(datadir).filePath(
                QString::fromLatin1(dinero::qt::kWalletRecoveryTargetMarker)));
            const QByteArray tail = daemonLogTail(datadir, 200).toUtf8();
            const bool fatal = !dinero::qt::FirstDaemonFatalLine(
                std::string_view(tail.constData(), static_cast<size_t>(tail.size()))).empty();
            if (!dinero::qt::ShouldRetryDaemonSpawn(recoveryFolder, fatal)) return daemonProc;
        }

        if (attempt < kMaxSpawnAttempts) {
            const int code = daemonProc ? daemonProc->exitCode() : -1;
            qWarning() << "Daemon spawn attempt" << attempt << "of" << kMaxSpawnAttempts
                       << "failed (exit code" << code << "); likely a prior daemon "
                          "still releasing the port — retrying after a short wait";
            if (daemonProc) { delete daemonProc; daemonProc = nullptr; }

            // The previous daemon may have just finished settling and become
            // healthy — adopt it rather than spawning again.
            if (isDaemonRunning(500) && isDaemonHealthy(2000)) {
                qDebug() << "✅ A healthy daemon became available; adopting it";
                return nullptr;  // not ours
            }

            // Clear any stale instance and give the port + LOCK time to free.
            killStaleDinerodForDatadir(datadir);
            killStaleOrphanSeeders();
            killStaleDinerodByPort();
            QThread::msleep(1500);
        }
    }

    if (!daemonProc) {
        qWarning() << "═══════════════════════════════════════════════════════";
        qWarning() << "❌ ERROR: Failed to auto-start daemon after"
                   << kMaxSpawnAttempts << "attempts";
        qWarning() << "";
        qWarning() << "Possible causes:";
        qWarning() << "  1. Another daemon instance is already running with this datadir";
        qWarning() << "  2. Daemon binary not found or not executable";
        qWarning() << "  3. Port 20998 is already in use by another process";
        qWarning() << "";
        qWarning() << "You can try:";
        qWarning() << "  - Close any other Dinero applications";
        qWarning() << "  - Check if port 20998 is available: lsof -i :20998";
        qWarning() << "  - Start dinerod manually: ./dinerod --datadir" << datadir;
        qWarning() << "═══════════════════════════════════════════════════════";
    }
    return daemonProc;  // null or last dead process → caller fails loud (genuine failure)
}

// macOS: running from a mounted DMG is common and makes orphaned child
// processes stickier (#295). Offer the conventional "Move to Applications"
// drag-install hint once; "Don't show again" persists via QSettings.
#ifdef Q_OS_MAC
static void maybeOfferMoveToApplications() {
    if (!QCoreApplication::applicationDirPath().startsWith(QStringLiteral("/Volumes/"))) {
        return;
    }
    const QString suppressKey = QStringLiteral("ui/dmg_install_prompt_suppressed_v1");
    QSettings settings;
    if (settings.value(suppressKey, false).toBool()) {
        return;
    }
    QMessageBox box;
    box.setIcon(QMessageBox::Information);
    box.setWindowTitle("Running from Disk Image");
    box.setText("Dinero is running directly from the disk image.");
    box.setInformativeText(
        "For best results, drag Dinero.app into your Applications folder "
        "and launch it from there. Running from the mounted disk image can "
        "leave background processes behind after quitting.");
    auto* dontShowAgain = new QCheckBox("Don't show this again", &box);
    box.setCheckBox(dontShowAgain);
    box.setStandardButtons(QMessageBox::Ok);
    box.exec();
    if (dontShowAgain->isChecked()) {
        settings.setValue(suppressKey, true);
    }
}
#endif

// Pre-spawn port check (#295): if something accepts TCP on the daemon RPC
// port but does not answer HTTP, it is a squatter (e.g. an orphaned
// dinero-seeder) — a fresh dinerod will fail to bind and exit. Ask the
// user instead of silently entering an endless "waiting" state.
// Returns false if the user chose to quit.
static bool confirmRpcPortSquatter() {
    if (!isDaemonRunning(500)) {
        return true;  // Port free — normal startup.
    }
    if (isDaemonHealthy(3000)) {
        return true;  // Usable daemon — ensureDaemonRunning() connects to it.
    }
    QMessageBox box;
    box.setIcon(QMessageBox::Warning);
    box.setWindowTitle("Port Already in Use");
    box.setText("Port 20998 is already in use — another Dinero process may be running.");
    box.setInformativeText(
        "Something is listening on the daemon RPC port (127.0.0.1:20998) but "
        "is not responding like a Dinero daemon. This is usually a leftover "
        "Dinero process from a previous session.\n\n"
        "Dinero will try to clean up stale processes and continue, but if the "
        "port stays occupied the daemon cannot start. You can also quit and "
        "check what holds the port (lsof -i :20998).");
    QPushButton* continueBtn = box.addButton("Continue", QMessageBox::AcceptRole);
    box.addButton("Quit", QMessageBox::RejectRole);
    box.setDefaultButton(continueBtn);
    box.exec();
    return box.clickedButton() == continueBtn;
}

struct WalletIndexMaintenanceResult {
    bool completed = false;
    bool timedOut = false;
    int exitCode = -1;
    QString output;
};

// Run only the bundled daemon's foreground maintenance mode. It owns the
// datadir lock and all source/backup checks; Qt never opens the index itself.
// Drain its output while it runs so a verbose preflight cannot block on a
// full process pipe before the timeout can fire.
static WalletIndexMaintenanceResult runWalletIndexMaintenance(
    const QString& daemonPath, const QStringList& args, int timeoutMs,
    const QString& progressText = {}) {
  QProcess process;
  process.setProcessChannelMode(QProcess::MergedChannels);
  WalletIndexMaintenanceResult result;
  auto drain = [&]() {
    result.output += QString::fromUtf8(process.readAllStandardOutput());
    constexpr qsizetype kMaxDiagnosticChars = 32768;
    if (result.output.size() > kMaxDiagnosticChars)
      result.output.remove(0, result.output.size() - kMaxDiagnosticChars);
  };
  QObject::connect(&process, &QProcess::readyReadStandardOutput, &process, drain);
  process.start(daemonPath, args);
  if (!process.waitForStarted(5000)) {
    drain();
    result.output += process.errorString();
    return result;
  }

  QTimer timeout;
  timeout.setSingleShot(true);
  QEventLoop loop;
  QObject::connect(&process, qOverload<int, QProcess::ExitStatus>(&QProcess::finished),
                   &loop, &QEventLoop::quit);
  QObject::connect(&timeout, &QTimer::timeout, &loop, [&]() {
    result.timedOut = true;
    loop.quit();
  });
  std::unique_ptr<QProgressDialog> progress;
  if (!progressText.isEmpty()) {
    progress = std::make_unique<QProgressDialog>();
    progress->setWindowTitle(QStringLiteral("Updating wallet history"));
    progress->setLabelText(progressText);
    progress->setRange(0, 0);
    progress->setCancelButton(nullptr);
    progress->setMinimumDuration(0);
    progress->setWindowModality(Qt::ApplicationModal);
    progress->show();
  }
  timeout.start(timeoutMs);
  if (process.state() != QProcess::NotRunning) loop.exec();
  timeout.stop();
  if (process.state() != QProcess::NotRunning) {
    process.kill();
    process.waitForFinished(3000);
  }
  drain();
  if (progress) progress->close();
  result.completed = !result.timedOut && process.exitStatus() == QProcess::NormalExit;
  result.exitCode = process.exitCode();
  return result;
}

// Which data folder the app opens after the old-snapshot dialog.
constexpr char kActiveDirAfterLegacySnapshotKey[] = "data/active_dir_after_legacy_snapshot_v1";
constexpr char kUsePreservedLegacyDirKey[] = "data/use_preserved_legacy_dir_v1";

// English source text plus its Slovenian wording; other languages come from
// the LegacySnapshotDialog catalog and fall back to English.
using RecoveryWording = std::function<QString(const char*, const char*)>;

// Reads <datadir>/wallet_recovery_target_v1. The marker dinerod writes is the
// source of truth for "this folder is a wallet recovery"; app settings only
// remember which folder to reopen.
static std::optional<dinero::qt::RecoveryMarker> readWalletRecoveryMarker(const QString& datadir) {
  QFile file(QDir(datadir).filePath(QString::fromLatin1(dinero::qt::kWalletRecoveryTargetMarker)));
  if (!file.exists()) return std::nullopt;
  QByteArray contents;
  if (file.open(QIODevice::ReadOnly)) contents = file.read(64 * 1024);
  // An unreadable marker still marks the folder; it reads as unfinished.
  return dinero::qt::ParseRecoveryMarker(std::string_view(contents.constData(),
                                                          static_cast<size_t>(contents.size())));
}

static bool daemonSupportsWalletAdoption(const QString& daemonPath) {
  // Older dinerod builds may ignore unknown switches and start a node in the
  // target folder. Only a build that advertises the command may be asked.
  const auto help = runWalletIndexMaintenance(daemonPath, {QStringLiteral("--help")}, 10000);
  return help.completed && help.exitCode == 0 &&
         help.output.contains(QStringLiteral("--adopt-wallets-status"));
}

static std::optional<dinero::qt::AdoptWalletsStatus> runWalletAdoption(
    const QString& daemonPath, bool copy, const QString& source, const QString& target,
    const QString& progressText = {}) {
  const auto run = runWalletIndexMaintenance(daemonPath,
      {copy ? QStringLiteral("--adopt-wallets") : QStringLiteral("--adopt-wallets-status"),
       QStringLiteral("--from"), source, QStringLiteral("--datadir"), target},
      copy ? 30 * 60 * 1000 : 120000, progressText);
  if (!run.completed) return std::nullopt;
  const QByteArray utf8 = run.output.toUtf8();
  auto status = dinero::qt::ParseAdoptWalletsStatus(
      std::string_view(utf8.constData(), static_cast<size_t>(utf8.size())));
  // Exit 0 means possible or done, 1 means refused; anything else is doubt.
  if (status && (run.exitCode == 0) != (status->result != dinero::qt::AdoptWalletsResult::Refused))
    return std::nullopt;
  return status;
}

static QString recoverySizeText(quint64 bytes) {
  return QLocale().formattedDataSize(static_cast<qint64>(bytes), 0);
}

static QString walletRecoveryRefusalText(const dinero::qt::AdoptWalletsStatus& status,
                                         const RecoveryWording& wording) {
  const QString reason = QString::fromStdString(status.reason);
  const QString detail = QString::fromStdString(status.detail);
  if (reason == QLatin1String("target_insufficient_space"))
    return wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog",
        "There is not enough free space there. Wallet recovery needs %1 free; %2 is free. "
        "Choose a folder on a drive with more space."),
        "Tam ni dovolj prostora. Obnova denarnic potrebuje %1 prostora; prostega je %2. "
        "Izberite mapo na disku z več prostora.")
        .arg(recoverySizeText(status.requiredFreeBytes), recoverySizeText(status.targetFreeBytes));
  if (reason == QLatin1String("source_in_use") || reason == QLatin1String("target_in_use"))
    return wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog",
        "A Dinero node is using one of these folders. Close every Dinero window and node, then try again."),
        "Eno od teh map uporablja vozlišče Dinero. Zaprite vsa okna in vozlišča Dinero ter poskusite znova.");
  if (reason == QLatin1String("source_unregistered_wallet_file"))
    return wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog",
        "The old folder contains a wallet file Dinero does not recognise:\n%1\n\n"
        "Nothing was copied. Do not delete or move that file. Keep your recovery words and contact Dinero support."),
        "Stara mapa vsebuje datoteko denarnice, ki je Dinero ne prepozna:\n%1\n\n"
        "Nič ni bilo kopirano. Te datoteke ne izbrišite in ne premikajte. Ohranite obnovitvene besede "
        "in se obrnite na podporo Dinero.")
        .arg(detail);
  if (reason == QLatin1String("source_has_swaps"))
    return wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog",
        "The old folder has swap files whose secrets cannot be moved automatically. Nothing in the old "
        "folder was changed. Finish or cancel those swaps in the old folder first, or contact Dinero support."),
        "Stara mapa vsebuje datoteke menjav, katerih skrivnosti ni mogoče samodejno prenesti. V stari mapi ni bilo "
        "nič spremenjeno. Te menjave najprej dokončajte ali prekličite v stari mapi ali se obrnite na podporo Dinero.");
  if (reason == QLatin1String("source_has_pool_ledger"))
    return wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog",
        "The old folder holds a mining pool's payout ledger, which cannot be moved automatically. "
        "Nothing in the old folder was changed. Contact Dinero support."),
        "Stara mapa vsebuje knjigo izplačil rudarskega bazena, ki je ni mogoče samodejno prenesti. "
        "V stari mapi ni bilo nič spremenjeno. Obrnite se na podporo Dinero.");
  if (reason == QLatin1String("target_inside_source"))
    return wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog",
        "The new folder would be inside the old data folder. Choose a folder outside the old one."),
        "Nova mapa bi bila znotraj stare podatkovne mape. Izberite mapo zunaj stare mape.");
  if (reason == QLatin1String("source_inside_target"))
    return wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog",
        "The chosen location contains the old data folder. Choose a folder that is not above the old one."),
        "Izbrana lokacija vsebuje staro podatkovno mapo. Izberite mapo, ki ni nad staro mapo.");
  if (reason == QLatin1String("source_has_legacy_seed_file"))
    return wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog",
        "The old folder holds an older form of wallet seed file (wallet.conf) that cannot be moved "
        "automatically. Nothing in the old folder was changed. Do not delete or move that file. Keep your "
        "recovery words and contact Dinero support."),
        "Stara mapa vsebuje starejšo obliko datoteke s semenom denarnice (wallet.conf), ki je ni mogoče "
        "samodejno prenesti. V stari mapi ni bilo nič spremenjeno. Te datoteke ne izbrišite in ne premikajte. "
        "Ohranite obnovitvene besede in se obrnite na podporo Dinero.");
  if (dinero::qt::NextRecoveryStep(status) == dinero::qt::RecoveryNextStep::ChooseAnotherFolder)
    return wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog",
        "This location cannot be used for wallet recovery. Choose another folder.\n\nCode: %1"),
        "Te lokacije ni mogoče uporabiti za obnovo denarnic. Izberite drugo mapo.\n\nKoda: %1")
        .arg(reason);
  return wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog",
      "Dinero could not recover the wallets automatically. Nothing in the old folder was changed. "
      "Keep your recovery words and contact Dinero support.\n\nCode: %1"),
      "Dinero denarnic ni mogel samodejno obnoviti. V stari mapi ni bilo nič spremenjeno. "
      "Ohranite obnovitvene besede in se obrnite na podporo Dinero.\n\nKoda: %1")
      .arg(detail.isEmpty() ? reason : reason + QStringLiteral(" (") + detail + QStringLiteral(")"));
}

static QString newRecoveryFolder(const QDir& parent) {
  const QString stem = QStringLiteral("Dinero-recovered-%1")
      .arg(QDateTime::currentDateTimeUtc().toString(QStringLiteral("yyyyMMdd-HHmmss")));
  for (int attempt = 0; attempt < 100; ++attempt) {
    const QString name = attempt == 0 ? stem : stem + QStringLiteral("-%1").arg(attempt);
    const QFileInfo info(parent.filePath(name));
    if (!info.exists() && !info.isSymbolicLink()) return info.absoluteFilePath();
  }
  return {};
}

// "Recover existing wallets": copy the old folder's wallets into a new folder
// that checks the whole chain from the first block. dinerod does the copy and
// every safety check; the old folder is only read. Returns the new folder to
// open, or nullopt when the app should close (cancelled, refused or failed).
// Called before any daemon is started.
static std::optional<QString> recoverWalletsIntoFullHistoryFolder(
    const QString& original, const QString& daemonPath, const RecoveryWording& wording) {
  using dinero::qt::RecoveryNextStep;
  const QString title = wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog", "Recover existing wallets"),
                                "Obnovi obstoječe denarnice");
  QString target = newRecoveryFolder(QFileInfo(original).dir());
  while (true) {
    if (target.isEmpty()) {
      QMessageBox::critical(nullptr, title, wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog",
          "Dinero could not create a separate data folder. The old data is untouched."),
          "Dinero ni mogel ustvariti ločene podatkovne mape. Stari podatki so nedotaknjeni."));
      return std::nullopt;
    }
    const auto status = runWalletAdoption(daemonPath, false, original, target);
    if (!status) {
      QMessageBox::critical(nullptr, title, wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog",
          "Dinero could not check the old wallets. Nothing was changed. "
          "Keep your recovery words and contact Dinero support."),
          "Dinero ni mogel preveriti starih denarnic. Nič ni bilo spremenjeno. "
          "Ohranite obnovitvene besede in se obrnite na podporo Dinero."));
      return std::nullopt;
    }
    const RecoveryNextStep step = dinero::qt::NextRecoveryStep(*status);
    if (step == RecoveryNextStep::Done) break;

    QMessageBox box;
    box.setWindowTitle(title);
    QPushButton* copy = nullptr;
    QPushButton* other = nullptr;
    if (step == RecoveryNextStep::Proceed) {
      box.setIcon(QMessageBox::Question);
      QStringList names;
      for (const auto& wallet : status->wallets) {
        QString line = QStringLiteral("• ") + QString::fromStdString(wallet.name);
        if (wallet.locked)
          line += QStringLiteral(" — ") + wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog",
              "its password is needed later"), "pozneje bo potrebno njeno geslo");
        names << line;
      }
      box.setText(wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog",
          "Dinero will copy these wallets into a new folder that checks the whole blockchain "
          "from the first block. The old folder is only read and stays as it is.\n\n%1"),
          "Dinero bo te denarnice kopiral v novo mapo, ki preveri celotno verigo blokov od prvega "
          "bloka. Stara mapa se samo bere in ostane nespremenjena.\n\n%1")
          .arg(names.join(QLatin1Char('\n'))));
      QString details = wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog",
          "New folder:\n%1\n\nSpace needed: %2 (free there: %3)\n\n"
          "The first sync checks every block and can take days, and much longer if this folder "
          "is on a hard disk rather than an SSD. Once the wallets are copied you can quit Dinero "
          "during the sync; it carries on where it stopped. Balances appear when each wallet's "
          "history is checked."),
          "Nova mapa:\n%1\n\nPotreben prostor: %2 (tam prostega: %3)\n\n"
          "Prva sinhronizacija preveri vsak blok in lahko traja več dni, precej dlje pa, če je ta "
          "mapa na trdem disku namesto na SSD. Ko so denarnice kopirane, lahko Dinero med "
          "sinhronizacijo zaprete; nadaljuje tam, kjer je ostal. Stanja se prikažejo, ko je preverjena zgodovina vsake denarnice.")
          .arg(QDir::toNativeSeparators(target), recoverySizeText(status->requiredFreeBytes),
               recoverySizeText(status->targetFreeBytes));
      // Files of wallets deleted earlier stay in the old folder and are not
      // copied; their shielded notes can hold funds the recovery phrase
      // cannot bring back, so that folder must be kept.
      if (dinero::qt::OldFolderStillHoldsData(*status)) {
        details += QStringLiteral("\n\n") + wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog",
            "Keep the old folder. It still holds files from wallets deleted earlier, which are not "
            "copied. They can hold funds that the recovery words cannot bring back."),
            "Staro mapo obdržite. V njej so še datoteke denarnic, ki so bile prej izbrisane, in te se "
            "ne kopirajo. V njih so lahko sredstva, ki jih obnovitvene besede ne morejo vrniti.");
      }
      box.setInformativeText(details);
      copy = box.addButton(wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog", "Copy wallets"),
                                   "Kopiraj denarnice"), QMessageBox::AcceptRole);
    } else {
      box.setIcon(QMessageBox::Warning);
      box.setText(walletRecoveryRefusalText(*status, wording));
      if (step == RecoveryNextStep::ChooseAnotherFolder)
        box.setInformativeText(QDir::toNativeSeparators(target));
    }
    if (step != RecoveryNextStep::Stop)
      other = box.addButton(wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog", "Choose another folder…"),
                                    "Izberi drugo mapo …"), QMessageBox::ActionRole);
    auto* cancel = box.addButton(step == RecoveryNextStep::Stop
        ? wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog", "Close"), "Zapri")
        : wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog", "Cancel"), "Prekliči"),
        QMessageBox::RejectRole);
    box.setDefaultButton(cancel);
    box.setEscapeButton(cancel);
    box.exec();

    if (other && box.clickedButton() == other) {
      const QString parent = QFileDialog::getExistingDirectory(nullptr,
          wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog", "Choose where to put the recovered wallets"),
                  "Izberite, kam shraniti obnovljene denarnice"),
          QFileInfo(target).dir().absolutePath());
      if (!parent.isEmpty()) target = newRecoveryFolder(QDir(parent));
      continue;
    }
    if (!copy || box.clickedButton() != copy) return std::nullopt;

    if (isDaemonRunning(300)) {
      QMessageBox::warning(nullptr, title, walletRecoveryRefusalText(
          dinero::qt::AdoptWalletsStatus{dinero::qt::AdoptWalletsResult::Refused, "source_in_use"}, wording));
      return std::nullopt;
    }
    const auto copied = runWalletAdoption(daemonPath, true, original, target,
        wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog", "Copying wallets…"), "Kopiranje denarnic …"));
    if (!copied) {
      QMessageBox::critical(nullptr, title, wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog",
          "The wallet copy did not finish. The old folder was not changed. "
          "Reopen Dinero to try again, or contact Dinero support."),
          "Kopiranje denarnic se ni končalo. Stara mapa ni bila spremenjena. "
          "Znova odprite Dinero in poskusite ponovno ali se obrnite na podporo Dinero."));
      return std::nullopt;
    }
    if (dinero::qt::NextRecoveryStep(*copied) == RecoveryNextStep::Done) break;
    // A refusal at copy time (for example space used up meanwhile) is shown
    // the same way as at check time.
    QMessageBox::warning(nullptr, title, walletRecoveryRefusalText(*copied, wording));
    if (dinero::qt::NextRecoveryStep(*copied) == RecoveryNextStep::Stop) return std::nullopt;
  }

  QSettings settings;
  // The marker in the new folder records the old one; settings only reopen it.
  settings.setValue(QString::fromLatin1(kActiveDirAfterLegacySnapshotKey), target);
  settings.setValue(QString::fromLatin1(kUsePreservedLegacyDirKey), false);
  settings.sync();
  if (settings.status() != QSettings::NoError) {
    QMessageBox::critical(nullptr, title, wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog",
        "The wallets were copied to:\n%1\n\nbut Dinero could not save that location. "
        "The old data is untouched. Contact Dinero support."),
        "Denarnice so bile kopirane v:\n%1\n\nvendar Dinero te lokacije ni mogel shraniti. "
        "Stari podatki so nedotaknjeni. Obrnite se na podporo Dinero.")
        .arg(QDir::toNativeSeparators(target)));
    return std::nullopt;
  }
  return target;
}

// A recovery folder whose copy did not finish cannot start a node. Offer to
// finish it from the old folder named in the marker, before any daemon start.
static bool finishUnfinishedWalletRecovery(const QString& datadir,
                                           const dinero::qt::RecoveryMarker& marker) {
  const QString title = QStringLiteral("Recover existing wallets");
  const QString source = QString::fromStdString(marker.source);
  const QString daemonPath = defaultDaemonPath();
  if (source.isEmpty() || !QFileInfo(daemonPath).isExecutable() ||
      !daemonSupportsWalletAdoption(daemonPath)) {
    QMessageBox::critical(nullptr, title,
        QStringLiteral("The wallet copy into this folder did not finish, and this version of Dinero "
                       "cannot finish it:\n%1\n\nThe old wallet folder was not changed. Contact Dinero support.")
            .arg(QDir::toNativeSeparators(datadir)));
    return false;
  }
  QMessageBox ask;
  ask.setWindowTitle(title);
  ask.setIcon(QMessageBox::Warning);
  ask.setText(QStringLiteral("The wallet copy into this folder did not finish. Finish it now?"));
  ask.setInformativeText(QStringLiteral("New folder:\n%1\n\nOld folder (only read):\n%2")
      .arg(QDir::toNativeSeparators(datadir), QDir::toNativeSeparators(source)));
  auto* finish = ask.addButton(QStringLiteral("Finish copy"), QMessageBox::AcceptRole);
  auto* quit = ask.addButton(QStringLiteral("Quit"), QMessageBox::RejectRole);
  ask.setDefaultButton(finish);
  ask.setEscapeButton(quit);
  ask.exec();
  if (ask.clickedButton() != finish) return false;
  if (isDaemonRunning(300)) {
    QMessageBox::warning(nullptr, title,
        QStringLiteral("A Dinero node is running. Close every Dinero window and node, then try again."));
    return false;
  }
  const auto copied = runWalletAdoption(daemonPath, true, source, datadir, QStringLiteral("Copying wallets…"));
  if (copied && dinero::qt::NextRecoveryStep(*copied) == dinero::qt::RecoveryNextStep::Done) return true;
  QMessageBox::critical(nullptr, title,
      QStringLiteral("The wallet copy could not be finished. The old folder was not changed. "
                     "Contact Dinero support.\n\nCode: %1")
          .arg(copied ? QString::fromStdString(copied->reason) : QStringLiteral("no_status")));
  return false;
}

// An old pre-Orchard snapshot cannot serve a newly created wallet. Offer a
// separate datadir with the current bundled snapshot before launching the
// daemon. The original directory is never renamed or deleted. A user with
// existing wallet material must explicitly acknowledge that the new profile
// does not transfer those wallets or their coins.
static std::optional<QString> selectLegacySnapshotDataDir(const QString& original) {
  constexpr auto kActiveDirKey = kActiveDirAfterLegacySnapshotKey;
  constexpr auto kUseOldDirKey = kUsePreservedLegacyDirKey;
  QSettings settings;
  QString languageCode = dinero::qt::i18n::CurrentLanguageCode();
  QTranslator catalog;
  auto loadCatalog = [&]() {
    if (languageCode == dinero::qt::i18n::SourceLanguageCode()) return;
    catalog.load(dinero::qt::i18n::CatalogResourcePath(languageCode));
  };
  loadCatalog();
  auto wording = [&languageCode, &catalog](const char* english, const char* slovenian) {
    if (languageCode == QStringLiteral("sl")) return QString::fromUtf8(slovenian);
    if (languageCode != dinero::qt::i18n::SourceLanguageCode()) {
      const QString translated = catalog.translate("LegacySnapshotDialog", english);
      if (!translated.isEmpty()) return translated;
    }
    return QString::fromUtf8(english);
  };
  const QString selected = settings.value(QString::fromLatin1(kActiveDirKey)).toString();
  if (!selected.isEmpty()) {
    if (settings.value(QString::fromLatin1(kUseOldDirKey), false).toBool()) {
      if (!QFileInfo(original).isDir()) {
        QMessageBox::critical(nullptr, wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog", "Preserved Dinero data is missing"),
            "Ohranjeni podatki Dinera manjkajo"),
            wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog", "The preserved Dinero data folder is missing:\n%1\n\n"
                    "Dinero will not silently switch to a different wallet."),
                    "Mapa z ohranjenimi podatki Dinera manjka:\n%1\n\n"
                    "Dinero ne bo samodejno preklopil na drugo denarnico.").arg(original));
        return std::nullopt;
      }
      return original;
    }
    if (!QFileInfo(selected).isDir()) {
      QMessageBox::critical(nullptr, wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog", "Dinero wallet data is missing"),
          "Podatki denarnice Dinero manjkajo"),
          wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog", "The selected Dinero data folder is missing:\n%1\n\n"
                  "Restore that folder before opening the wallet. "
                  "Dinero will not silently switch to a different wallet."),
                  "Izbrana mapa s podatki Dinera manjka:\n%1\n\n"
                  "Pred odpiranjem denarnice obnovite to mapo. "
                  "Dinero ne bo samodejno preklopil na drugo denarnico.").arg(selected));
      return std::nullopt;
    }
    return selected;
  }
  if (isDaemonRunning(300)) return original;
  const QString daemonPath = defaultDaemonPath();
  if (!QFileInfo(daemonPath).isExecutable()) return original;
  const auto help = runWalletIndexMaintenance(daemonPath, {QStringLiteral("--help")}, 10000);
  if (!help.completed || help.exitCode != 0 ||
      !help.output.contains(QStringLiteral("--legacy-snapshot-status")))
    return original;
  const auto status = runWalletIndexMaintenance(daemonPath,
      {QStringLiteral("--legacy-snapshot-status"), QStringLiteral("--datadir"), original}, 60000);
  if (!status.completed || status.exitCode != 0) return original;
  bool empty = false;
  bool hasWallets = false;
  for (const auto& line : status.output.split('\n')) {
    empty |= line.trimmed() == QStringLiteral("legacy_snapshot_status=legacy_empty");
    hasWallets |= line.trimmed() == QStringLiteral("legacy_snapshot_status=legacy_wallets");
  }
  if (!empty && !hasWallets) return original;

  QMessageBox choice;
  choice.setIcon(hasWallets ? QMessageBox::Warning : QMessageBox::Information);
  auto* start = choice.addButton(QString(), QMessageBox::AcceptRole);
  auto* later = choice.addButton(QString(), QMessageBox::RejectRole);
  auto* switchLanguage = choice.addButton(QString(), QMessageBox::ActionRole);
  QPushButton* helpButton = nullptr;
  QCheckBox* acknowledge = nullptr;
  if (hasWallets) {
    helpButton = choice.addButton(QString(), QMessageBox::HelpRole);
    acknowledge = new QCheckBox(&choice);
    choice.setCheckBox(acknowledge);
    start->setEnabled(false);
    QObject::connect(acknowledge, &QCheckBox::toggled, start, &QPushButton::setEnabled);
  }
  auto updateWording = [&]() {
    choice.setWindowTitle(wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog", "Update Dinero wallet data"), "Posodobitev podatkov denarnice Dinero"));
    choice.setText(wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog",
        "This computer has older Dinero data. A new wallet here might miss coins."),
        "V računalniku so starejši podatki Dinera. Nova denarnica tukaj morda ne bi prikazala kovancev."));
    if (hasWallets) {
      choice.setInformativeText(wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog",
          "Dinero found existing wallet files. A separate new wallet can use current "
          "blockchain data, but it will NOT show or transfer coins from those existing wallets. "
          "Keep their recovery words and the old data folder.\n\n"
          "Old data folder:\n%1"),
          "Dinero je našel datoteke obstoječih denarnic. Ločena nova denarnica lahko uporablja "
          "novejše podatke verige blokov, vendar NE bo prikazala ali prenesla kovancev iz obstoječih "
          "denarnic. Ohranite njihove obnovitvene besede in staro podatkovno mapo.\n\n"
          "Stara podatkovna mapa:\n%1")
          .arg(QDir::toNativeSeparators(original)));
    } else {
      choice.setInformativeText(wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog",
          "Dinero found no wallet files or recovery keys in this data folder. "
          "It can start a new, separate data folder using current blockchain data. "
          "The old folder stays untouched at:\n%1\n\n"
          "The new node will need time to verify wallet history before you can create a wallet."),
          "Dinero v tej podatkovni mapi ni našel datotek denarnice ali obnovitvenih ključev. "
          "Ustvari lahko novo, ločeno podatkovno mapo z novejšimi podatki verige blokov. "
          "Stara mapa ostane nedotaknjena:\n%1\n\n"
          "Novo vozlišče mora pred ustvarjanjem denarnice preveriti zgodovino denarnic. To lahko traja nekaj časa.")
          .arg(QDir::toNativeSeparators(original)));
    }
    start->setText(hasWallets
        ? wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog", "Start a separate new wallet"), "Začni z ločeno novo denarnico")
        : wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog", "Start with current data"), "Začni z novejšimi podatki"));
    later->setText(wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog", "Keep old data for now"), "Za zdaj obdrži stare podatke"));
    QString nativeLanguage = QStringLiteral("English");
    for (const auto& language : dinero::qt::i18n::AvailableLanguages()) {
      if (language.code == languageCode) { nativeLanguage = language.nativeName; break; }
    }
    switchLanguage->setText(wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog", "Language"), "Jezik") + QStringLiteral(": ") + nativeLanguage);
    if (helpButton) helpButton->setText(wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog", "Recover existing wallets"), "Obnovi obstoječe denarnice"));
    if (acknowledge) acknowledge->setText(wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog",
        "I understand this does not move my existing wallets or coins"),
        "Razumem, da to ne prenese mojih obstoječih denarnic ali kovancev"));
  };
  updateWording();
  choice.setDefaultButton(later);
  choice.setEscapeButton(later);
  while (true) {
    choice.exec();
    if (choice.clickedButton() != switchLanguage) break;
    QMenu menu;
    for (const auto& language : dinero::qt::i18n::AvailableLanguages()) {
      QAction* action = menu.addAction(QIcon(language.flagIconPath), language.nativeName);
      action->setData(language.code);
      action->setCheckable(true);
      action->setChecked(language.code == languageCode);
    }
    QAction* selectedLanguage = menu.exec(switchLanguage->mapToGlobal(
        QPoint(0, switchLanguage->height())));
    if (!selectedLanguage) { updateWording(); continue; }
    languageCode = selectedLanguage->data().toString();
    QApplication::setLayoutDirection(dinero::qt::i18n::TextDirection(languageCode));
    loadCatalog();
    settings.setValue(dinero::qt::i18n::LanguageSettingsKey(), languageCode);
    settings.sync();
    updateWording();
  }
  if (helpButton && choice.clickedButton() == helpButton) {
    if (!isDaemonRunning(300) && daemonSupportsWalletAdoption(daemonPath))
      return recoverWalletsIntoFullHistoryFolder(original, daemonPath, wording);
    QMessageBox::information(nullptr, wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog", "Recover an existing wallet"), "Obnova obstoječe denarnice"),
        wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog", "Your wallet files are still in:\n%1\n\n"
                "Do not delete this folder. A wallet with coins from before the current "
                "snapshot needs its full history checked before its balance can be trusted. "
                "Keep your recovery words and ask Dinero support to help recover the existing wallet. "
                "You can reopen the app later to create a separate new wallet."),
                "Datoteke vaše denarnice so še vedno v mapi:\n%1\n\n"
                "Te mape ne izbrišite. Preden lahko zaupate stanju denarnice s kovanci iz časa "
                "pred novejšim snapshotom, je treba preveriti njeno celotno zgodovino. "
                "Ohranite obnovitvene besede in se za pomoč pri obnovi obrnite na podporo Dinero. "
                "Aplikacijo lahko pozneje znova odprete in ustvarite ločeno novo denarnico.")
            .arg(QDir::toNativeSeparators(original)));
    return std::nullopt;
  }
  if (choice.clickedButton() != start) return original;

  // Avoid adopting a daemon that started on the old datadir while the user
  // read the dialog. No running process may be silently switched to a new
  // wallet source.
  if (isDaemonRunning(300)) {
    QMessageBox::warning(nullptr, wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog", "Dinero is already running"), "Dinero že deluje"),
        wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog", "A Dinero node started while this window was open. "
                "Close it and reopen the wallet to start with current data."),
                "Medtem ko je bilo to okno odprto, se je zagnalo vozlišče Dinero. "
                "Zaprite ga in znova odprite denarnico za uporabo novejših podatkov."));
    return std::nullopt;
  }
  const QDir parent = QFileInfo(original).dir();
  const QString stem = QStringLiteral("Dinero-current-%1")
      .arg(QDateTime::currentDateTimeUtc().toString(QStringLiteral("yyyyMMdd-HHmmss")));
  QString replacement;
  for (int attempt = 0; attempt < 100; ++attempt) {
    const QString name = attempt == 0 ? stem : stem + QStringLiteral("-%1").arg(attempt);
    const QString candidate = parent.filePath(name);
    const QFileInfo info(candidate);
    if (!info.exists() && !info.isSymbolicLink()) { replacement = candidate; break; }
  }
  if (replacement.isEmpty() || !QDir().mkpath(replacement)) {
    QMessageBox::critical(nullptr, wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog", "Could not create Dinero data"), "Podatkov Dinera ni bilo mogoče ustvariti"),
        wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog", "Dinero could not create a separate data folder. The old data is untouched."),
                "Dinero ni mogel ustvariti ločene podatkovne mape. Stari podatki so nedotaknjeni."));
    return std::nullopt;
  }
  settings.setValue(QString::fromLatin1(kActiveDirKey), replacement);
  settings.setValue(QString::fromLatin1(kUseOldDirKey), false);
  settings.sync();
  if (settings.status() != QSettings::NoError) {
    QMessageBox::critical(nullptr, wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog", "Could not save Dinero data location"),
        "Lokacije podatkov Dinera ni bilo mogoče shraniti"),
        wording(QT_TRANSLATE_NOOP("LegacySnapshotDialog", "Dinero could not save the new data folder location. The old data is untouched."),
                "Dinero ni mogel shraniti lokacije nove podatkovne mape. Stari podatki so nedotaknjeni."));
    return std::nullopt;
  }
  return replacement;
}

// The normal launcher can adopt an already responsive daemon. After a user
// switches wallet data folders, prove that such a daemon serves the selected
// folder before attaching the GUI to it. A stale cookie or an older daemon
// that cannot answer this identity request is an uncertainty, not a match.
static bool runningDaemonMatchesDataDir(const QString& datadir) {
  QFile cookie(QDir(datadir).filePath(QStringLiteral(".cookie")));
  if (!cookie.open(QIODevice::ReadOnly)) return false;
  const QByteArray secret = cookie.readAll().trimmed();
  if (secret.isEmpty() || secret.size() > 512 ||
      secret.contains('\r') || secret.contains('\n')) return false;
  QTcpSocket socket;
  socket.connectToHost(QStringLiteral("127.0.0.1"), 20998);
  if (!socket.waitForConnected(3000)) return false;
  const QByteArray body =
      "{\"jsonrpc\":\"1.0\",\"id\":\"qt-data-folder\",\"method\":\"rpc.getcontext\",\"params\":[]}";
  const QByteArray request = "POST / HTTP/1.1\r\n"
      "Host: 127.0.0.1:20998\r\n"
      "Authorization: Basic " + secret.toBase64() + "\r\n"
      "Content-Type: application/json\r\n"
      "Content-Length: " + QByteArray::number(body.size()) + "\r\n"
      "Connection: close\r\n\r\n" + body;
  socket.write(request);
  if (!socket.waitForBytesWritten(3000)) return false;
  QByteArray response;
  QElapsedTimer timer;
  timer.start();
  while (timer.elapsed() < 10000 && response.size() < 131072) {
    if (socket.waitForReadyRead(1000)) response += socket.readAll();
    const auto headerEnd = response.indexOf("\r\n\r\n");
    if (headerEnd < 0) continue;
    const QByteArray header = response.left(headerEnd);
    if (!header.startsWith("HTTP/1.1 200 ") && !header.startsWith("HTTP/1.0 200 "))
      return false;
    const auto reply = QJsonDocument::fromJson(response.mid(headerEnd + 4));
    if (!reply.isObject()) continue;
    const QString served = reply.object().value(QStringLiteral("result"))
                               .toObject().value(QStringLiteral("datadir")).toString();
    const QString expectedPath = QFileInfo(datadir).canonicalFilePath();
    const QString servedPath = QFileInfo(served).canonicalFilePath();
    if (expectedPath.isEmpty() || servedPath.isEmpty()) return false;
#ifdef Q_OS_WIN
    return expectedPath.compare(servedPath, Qt::CaseInsensitive) == 0;
#else
    return expectedPath == servedPath;
#endif
  }
  return false;
}

static std::optional<dinero::qt::WalletIndexStartupMode>
offerFullArchiveWalletIndexUpgrade(const QString& datadir, bool recoveryTarget) {
  using dinero::qt::WalletIndexStartupMode;
  const QString index = QDir(datadir).filePath(QStringLiteral("blockchain/utxo"));
  if (!QFileInfo(index).isFile() || isDaemonRunning(300))
    return WalletIndexStartupMode::LegacyOrUnavailable;
  const QString daemonPath = defaultDaemonPath();
  if (!QFileInfo(daemonPath).isExecutable())
    return WalletIndexStartupMode::LegacyOrUnavailable;

  // Old/externally supplied dinerod builds may silently ignore unknown CLI
  // switches and start a node. Require an advertised read-only command first.
  const auto help = runWalletIndexMaintenance(daemonPath, {"--help"}, 10000);
  if (!help.completed || help.exitCode != 0 ||
      !help.output.contains(QStringLiteral("--wallet-index-v3-status")))
    return WalletIndexStartupMode::LegacyOrUnavailable;

  const QStringList rootArgs = {QStringLiteral("--datadir"), datadir};
  const auto status = runWalletIndexMaintenance(
      daemonPath, QStringList{QStringLiteral("--wallet-index-v3-status")} + rootArgs,
      60000);
  if (!status.completed || status.exitCode != 0)
    return WalletIndexStartupMode::LegacyOrUnavailable;
  bool available = false;
  bool ready = false;
  for (const auto& line : status.output.split('\n')) {
    available |= line.trimmed() == QStringLiteral("wallet_index_v3_status=upgrade_available");
    ready |= line.trimmed() == QStringLiteral("wallet_index_v3_status=ready");
  }
  if (ready) return WalletIndexStartupMode::FullArchiveV3;
  if (!available) return WalletIndexStartupMode::LegacyOrUnavailable;
  if (!dinero::qt::ShouldOfferWalletIndexV3Upgrade(available))
    return WalletIndexStartupMode::LegacyOrUnavailable;

  if (dinero::qt::ShouldAskBeforeWalletIndexV3Upgrade(recoveryTarget)) {
    QMessageBox choice;
    choice.setIcon(QMessageBox::Information);
    choice.setWindowTitle(QStringLiteral("Update wallet history"));
    choice.setText(QStringLiteral("Update full-node wallet history"));
    choice.setInformativeText(QStringLiteral(
        "This existing full-node data needs an offline wallet-index update before "
        "the desktop app can open it. Dinero will verify the source and make a "
        "separate rollback copy before changing the index. Your wallet keys are "
        "not changed. The node starts after the update.\n\n"
        "If you choose Not now, Dinero quits without starting the node and your "
        "data stays unchanged. You can update the next time you open Dinero."));
    auto* upgrade = choice.addButton(QStringLiteral("Update history"), QMessageBox::AcceptRole);
    auto* later = choice.addButton(QStringLiteral("Not now"), QMessageBox::RejectRole);
    choice.setDefaultButton(later);
    choice.setEscapeButton(later);
    choice.exec();
    if (!dinero::qt::ShouldLaunchDaemonAfterWalletIndexChoice(
            choice.clickedButton() == upgrade ? dinero::qt::WalletIndexUpgradeChoice::Update
                                              : dinero::qt::WalletIndexUpgradeChoice::NotNow))
      return std::nullopt;
  }

  const auto updated = runWalletIndexMaintenance(
      daemonPath, QStringList{QStringLiteral("--upgrade-wallet-index-v3")} + rootArgs,
      600000, QStringLiteral("Verifying the full node and preserving the old wallet index…"));
  const auto verified = updated.completed && updated.exitCode == 0 &&
      updated.output.contains(QStringLiteral("Wallet index v3 offline upgrade verified"));
  if (verified) return WalletIndexStartupMode::FullArchiveV3;

  QMessageBox failure;
  failure.setIcon(QMessageBox::Critical);
  failure.setWindowTitle(QStringLiteral("Wallet history update stopped"));
  failure.setText(QStringLiteral("Dinero could not verify the wallet history update."));
  failure.setInformativeText(QStringLiteral(
      "The node was not started. Keep the data directory and any rollback copy "
      "in place. Inspect the details before retrying."));
  failure.setDetailedText(updated.timedOut
      ? QStringLiteral("The update exceeded ten minutes.\n") + updated.output
      : updated.output);
  failure.exec();
  return std::nullopt;
}

int main(int argc, char** argv) {
  // This package inspection must precede QApplication and daemon discovery.
  // --version is accepted as a safe fallback for package checks of old builds.
  if ((argc == 2 || (argc == 3 && std::string(argv[2]) == "--version")) &&
      std::string(argv[1]) == "--orchard-build-info") {
#if defined(DIN_ENABLE_ORCHARD_UI) && DIN_ENABLE_ORCHARD_UI
    std::cout << "{\"schema\":1,\"component\":\"dinero-qt\",\"orchard_ui\":true}\n";
#else
    std::cout << "{\"schema\":1,\"component\":\"dinero-qt\",\"orchard_ui\":false}\n";
#endif
    return 0;
  }
  for (int i = 1; i < argc; ++i) {
    const QString arg = QString::fromUtf8(argv[i]);
    if (arg == "--version") {
      const auto solo_identity = dinero::solo::GetBuildIdentity();
      std::cout << dinero::qt::build::FormatIdentity();
      std::cout << "embedded_solo_miner_commit: " << solo_identity.full_sha << "\n";
      std::cout << "embedded_solo_miner_version: " << solo_identity.version << "\n";
      return 0;
    }
  }

  QApplication app(argc, argv);
  app.setApplicationName("Dinero");
  QIcon appIcon(QStringLiteral(":/wallet-icons/dinero-large.png"));
  appIcon.addFile(QStringLiteral(":/wallet-icons/dinero.png"));
  appIcon.addFile(QStringLiteral(":/wallet-icons/dinero-small.png"));
  app.setWindowIcon(appIcon);
  app.setApplicationVersion(QStringLiteral(DINERO_RELEASE_TAG));
  app.setOrganizationName("Dinero");
  QApplication::setLayoutDirection(dinero::qt::i18n::TextDirection(
      dinero::qt::i18n::CurrentLanguageCode()));
  DesktopStyle::install();

  // Install suppressing message handler early to prevent console output
  // This will be replaced with the full Debug Console handler later
  qInstallMessageHandler(suppressingMessageHandler);

  // Production: Always use standard system data directory
  // This prevents conflicts with development data directories
  QString datadir = defaultDataDir();

  // Allow override via command-line argument
  QStringList args = app.arguments();
  bool explicitDataDir = false;
  for (int i = 1; i < args.size(); ++i) {
    if (args[i].startsWith("-datadir=")) {
      datadir = args[i].mid(9); // Extract value after "-datadir="
      explicitDataDir = true;
      break;
    }
  }
  if (!explicitDataDir) {
    // This lock lives beside the default datadir, so switching to a clean
    // sibling cannot open a gap between two desktop instances.
    static std::unique_ptr<QLockFile> defaultDataDirLock;
    defaultDataDirLock = std::make_unique<QLockFile>(
        QFileInfo(datadir).dir().filePath(QStringLiteral(".dinero-qt-default.lock")));
    defaultDataDirLock->setStaleLockTime(0);
    if (!defaultDataDirLock->tryLock(0)) {
      QMessageBox::information(nullptr, QStringLiteral("Dinero is already running"),
          QStringLiteral("Another Dinero wallet is already open for this account."));
      return 0;
    }
    const auto selected = selectLegacySnapshotDataDir(datadir);
    if (!selected) return 1;
    datadir = *selected;
  }
  // The legacy-data dialog can change the language before the wallet opens.
  // Install its final choice now, before constructing the main UI. Locale,
  // amount formatting, and recovery words remain unchanged.
  const bool localized = dinero::qt::i18n::InstallTranslator(app);
  QApplication::setLayoutDirection(localized
      ? dinero::qt::i18n::TextDirection(dinero::qt::i18n::CurrentLanguageCode())
      : Qt::LeftToRight);

  // Single-instance guard. dinero-qt embeds and manages a dinerod bound to
  // fixed ports (RPC 20998 / P2P 20999) against this datadir. A second GUI
  // launched during the first's daemon-startup window sees a not-yet-bound
  // port, so ensureDaemonRunning()'s "adopt the running daemon" path never
  // triggers — both GUIs race to spawn a daemon and the loser dies "port in
  // use", surfacing a scary "Daemon Failed to Start" dialog. The daemon's own
  // datadir LOCK stops two daemons, but nothing stopped two GUIs. Hold a
  // QLockFile for the process lifetime so only one wallet runs per datadir.
  // staleLockTime(0) disables time-based staleness so a long-running instance
  // is never treated as stale; QLockFile still clears a lock left by a crashed
  // prior instance via its PID-liveness check, so this self-heals after a crash.
  static QLockFile* singleInstanceLock =
      new QLockFile(QDir(datadir).filePath(QStringLiteral(".dinero-qt.lock")));
  singleInstanceLock->setStaleLockTime(0);
  bool acquiredSingleInstanceLock = singleInstanceLock->tryLock(0);
  if (!acquiredSingleInstanceLock &&
      dinero::qt::apprestart::StartedAwaitingRestart(args)) {
    QElapsedTimer restartLockWait;
    restartLockWait.start();
    while (!acquiredSingleInstanceLock &&
           restartLockWait.elapsed() < dinero::qt::apprestart::LockWaitMilliseconds()) {
      QThread::msleep(200);
      acquiredSingleInstanceLock = singleInstanceLock->tryLock(0);
    }
  }
  if (!acquiredSingleInstanceLock) {
    qWarning() << "Another dinero-qt instance already holds the lock for"
               << datadir << "- refusing to start a second instance";
    QMessageBox box;
    box.setIcon(QMessageBox::Information);
    box.setWindowTitle(QStringLiteral("Dinero"));
    box.setText(QStringLiteral("Dinero is already running."));
    box.setInformativeText(QStringLiteral(
        "Another copy of the Dinero wallet is already open for this data "
        "directory. Only one instance can run at a time.\n\n"
        "Switch to the window that is already open, or quit it before "
        "starting a new one."));
    box.exec();
    return 0;
  }

#ifdef Q_OS_MAC
  // One-time drag-install hint when launched from a mounted DMG (#295).
  maybeOfferMoveToApplications();
#endif

  // Fail loud if a non-daemon process is squatting the RPC port (#295).
  if (!confirmRpcPortSquatter()) {
    return 0;
  }
  // A healthy daemon on another wallet folder must never be silently
  // adopted after the legacy-snapshot profile switch.
  if (!QSettings().value("data/active_dir_after_legacy_snapshot_v1").toString().isEmpty() &&
      isDaemonRunning(300) && isDaemonHealthy(3000) &&
      !runningDaemonMatchesDataDir(datadir)) {
    QMessageBox::warning(nullptr, QStringLiteral("Another Dinero node is running"),
        QStringLiteral("A Dinero node is already using the wallet connection, but its data folder "
                       "could not be verified as the selected wallet. Close that node, then reopen Dinero. "
                       "No wallet data was changed."));
    return 1;
  }

  // An already verified v3 source needs a snapshot-free daemon launch. An
  // eligible v2 full-archive source offers a user-confirmed offline upgrade.
  // A healthy externally managed daemon is adopted without changing its data.
  // A wallet recovery folder (marked by dinerod) checks the chain from the
  // first block: finish an interrupted copy first, and never arm a snapshot.
  const auto recoveryMarker = readWalletRecoveryMarker(datadir);
  if (recoveryMarker && recoveryMarker->state == dinero::qt::RecoveryMarkerState::Unfinished &&
      !finishUnfinishedWalletRecovery(datadir, *recoveryMarker))
    return 1;
  const auto detectedWalletIndexMode =
      offerFullArchiveWalletIndexUpgrade(datadir, recoveryMarker.has_value());
  if (!detectedWalletIndexMode) return 1;
  const std::optional<dinero::qt::WalletIndexStartupMode> walletIndexMode =
      dinero::qt::WithRecoveryTarget(*detectedWalletIndexMode, recoveryMarker.has_value());

  // Auto-launch daemon if not already running
  QProcess* daemonProcess = ensureDaemonRunning(datadir, nullptr, *walletIndexMode);

  // Check if daemon exited with genesis mismatch
  if (daemonProcess &&
      daemonProcess->state() == QProcess::NotRunning &&
      daemonProcess->exitCode() == GENESIS_MISMATCH_EXIT_CODE) {

    if (!dinero::qt::ShouldOfferChainWipe(*walletIndexMode)) {
      QMessageBox::critical(nullptr, "Incompatible Chain Data",
        "The authenticated wallet history index belongs to this chain. "
        "Dinero will not wipe chain data while it is active. "
        "See the daemon error details and restore a matching data directory.");
      delete daemonProcess;
      return 1;
    }

    QMessageBox msgBox;
    msgBox.setWindowTitle("Incompatible Chain Data");
    msgBox.setIcon(QMessageBox::Warning);
    msgBox.setText(
      "Your chain data is from an older or incompatible version of Dinero.\n\n"
      "This can happen after a chain reset or major upgrade. "
      "Your wallet will be backed up automatically before wiping.\n\n"
      "Wipe chain data and restart with a fresh sync?"
    );
    QPushButton* wipeBtn = msgBox.addButton("Wipe and Restart", QMessageBox::AcceptRole);
    msgBox.addButton("Quit", QMessageBox::RejectRole);
    msgBox.exec();

    if (msgBox.clickedButton() == wipeBtn) {
      // Re-launch daemon with --wipe-stale-chain
      delete daemonProcess;
      daemonProcess = nullptr;

      QString daemonPath = defaultDaemonPath();
      QStringList wipeArgs;
      if (!datadir.isEmpty()) {
        wipeArgs << "--datadir" << datadir;
      }
      wipeArgs << "--wipe-stale-chain";
      wipeArgs << "--lightning.oracles.enable=0";
      appendDaemonNetworkArgs(wipeArgs);
      wipeArgs << currentBootstrapAddnodes();

      daemonProcess = new QProcess(QCoreApplication::instance());
      QString outputError;
      if (!dinero::qt::configureDaemonOutput(daemonProcess, datadir, &outputError)) {
        QMessageBox::critical(nullptr, "Error", outputError);
        delete daemonProcess;
        return 1;
      }
      daemonProcess->start(daemonPath, wipeArgs);

      if (!daemonProcess->waitForStarted(5000)) {
        QMessageBox::critical(nullptr, "Error",
          "Failed to restart daemon after wipe.\n" + daemonProcess->errorString());
        delete daemonProcess;
        return 1;
      }

      // Wait for daemon to be ready after wipe
      bool ready = false;
      for (int i = 0; i < 300; i++) {  // 30 seconds — wipe + init takes longer
        QThread::msleep(100);
        if (daemonProcess->state() == QProcess::NotRunning) {
          QMessageBox::critical(nullptr, "Error",
            "Daemon exited unexpectedly after chain wipe (exit code: "
            + QString::number(daemonProcess->exitCode()) + ").\n\n"
            + daemonFailureDetails(daemonProcess, datadir));
          delete daemonProcess;
          return 1;
        }
        if (isDaemonRunning(100)) {
          ready = true;
          break;
        }
      }

      if (!ready) {
        qWarning() << "Daemon wipe+restart didn't become ready within 30 seconds, continuing anyway...";
      }
    } else {
      // User chose Quit
      delete daemonProcess;
      return 0;
    }
  }

  // Fail loud on any other early daemon exit (#295): previously this was
  // a qWarning the user never saw, leaving the GUI in an endless
  // "waiting" state when e.g. the RPC port could not be bound.
  if (daemonProcess && daemonProcess->state() == QProcess::NotRunning) {
    const int exitCode = daemonProcess->exitCode();
    QMessageBox box;
    box.setIcon(QMessageBox::Critical);
    box.setWindowTitle("Daemon Failed to Start");
    box.setText(QString("The Dinero daemon (dinerod) exited during startup "
                        "with exit code %1.").arg(exitCode));
    // A node that refuses to start says why on a "[FATAL]" line (for example
    // a wallet recovery folder it cannot prepare). Show that reason itself
    // rather than generic guesses about ports.
    const QByteArray tail = daemonLogTail(datadir, 200).toUtf8();
    const QString fatal = QString::fromStdString(dinero::qt::FirstDaemonFatalLine(
        std::string_view(tail.constData(), static_cast<size_t>(tail.size()))));
    // A recovery folder whose chain storage cannot be prepared refuses every
    // start; say what to do about it before the node's own reason.
    QString advice;
    switch (dinero::qt::ClassifyDaemonFatal(fatal.toStdString())) {
    case dinero::qt::DaemonFatalKind::RecoveryStorageNoSpace:
      advice = QStringLiteral(
          "The drive holding this wallet recovery folder does not have enough free space to "
          "prepare its chain storage. Free up space on that drive and start Dinero again, but do "
          "not delete the old Dinero folder: it still holds your wallets. If you cannot free "
          "enough space, contact Dinero support. Nothing in the old folder was changed.\n\n");
      break;
    case dinero::qt::DaemonFatalKind::RecoveryStorageRefused:
      advice = QStringLiteral(
          "This wallet recovery folder's chain storage could not be prepared. Nothing in the old "
          "folder was changed. Contact Dinero support and include the details below.\n\n");
      break;
    case dinero::qt::DaemonFatalKind::Other:
      break;
    }
    box.setInformativeText(fatal.isEmpty()
      ? QStringLiteral(
          "Common causes:\n"
          "  • Port 20998 is already in use by another process\n"
          "  • Another Dinero instance is using the same data directory\n\n"
          "See the daemon log below for details (Show Details).")
      : advice + fatal + QStringLiteral("\n\nSee the daemon log below for details (Show Details)."));
    box.setDetailedText(daemonFailureDetails(daemonProcess, datadir));
    QPushButton* continueBtn =
        box.addButton("Continue Anyway", QMessageBox::AcceptRole);
    box.addButton("Quit", QMessageBox::RejectRole);
    box.setDefaultButton(continueBtn);
    box.exec();

    const bool keepGoing = box.clickedButton() == continueBtn;
    delete daemonProcess;  // already dead — nothing to shut down
    daemonProcess = nullptr;
    if (!keepGoing) {
      return 1;
    }
  }

  // Child lifecycle (#295): make sure every quit path (menu Quit, Cmd+Q,
  // window close, app-level quit) tears the daemon down. aboutToQuit fires
  // for all of them; the post-exec gracefulShutdownDaemon() call below is
  // kept as an idempotent backstop (it no-ops once the daemon is stopped).
  QPointer<QProcess> daemonProcessGuard(daemonProcess);
  QObject::connect(&app, &QCoreApplication::aboutToQuit, [daemonProcessGuard, datadir]() {
    g_quittingCleanly = true;
    if (daemonProcessGuard) {
      gracefulShutdownDaemon(daemonProcessGuard.data(), datadir);
    }
  });

  // Fail loud if our daemon dies AFTER startup but before/while the GUI is
  // using it (#295). Suppressed during intentional shutdown.
  if (daemonProcess) {
    QObject::connect(daemonProcess,
                     qOverload<int, QProcess::ExitStatus>(&QProcess::finished),
                     [datadir, daemonProcess](int exitCode, QProcess::ExitStatus status) {
      if (g_quittingCleanly) {
        return;
      }
      if (status == QProcess::NormalExit && exitCode == 0) {
        // Clean stop (e.g. the GUI's Stop Daemon button sent `stop` via
        // RPC). The connection UI already reflects this; no error dialog.
        qDebug() << "Daemon exited cleanly (user-requested stop)";
        return;
      }
      qWarning() << "Daemon exited unexpectedly with code:" << exitCode;
      QMessageBox box;
      box.setIcon(QMessageBox::Critical);
      box.setWindowTitle("Daemon Stopped Unexpectedly");
      box.setText(QString("The Dinero daemon (dinerod) exited unexpectedly "
                          "with exit code %1.").arg(exitCode));
      box.setInformativeText(
        "The wallet is no longer connected to the network. You can restart "
        "the daemon from the toolbar (Start Daemon) or quit and relaunch.\n\n"
        "See the daemon log below for details (Show Details).");
      box.setDetailedText(daemonFailureDetails(daemonProcess, datadir));
      box.exec();
    });
  }

#ifdef HAVE_QT_QUICK
  // Register MinerController with QML (if Qt Quick is available)
  qmlRegisterType<MinerController>("Dinero", 1, 0, "MinerController");
#endif

  // ensureDaemonRunning() above is the sole production bootstrap owner. Tell
  // MainWindow not to schedule a second launch while this daemon is still in
  // its (potentially long) wallet-replay startup phase.
  MainWindow w(dinero::qt::kProductionDaemonBootstrapOwner);
  w.setDatadir(datadir);

  // Show window first
  w.show();

  // Debug console disabled temporarily - causes crashes
  // TODO: Fix DebugConsole initialization in MainWindow constructor
  // auto* consolePtr = w.getDebugConsole();
  // if (consolePtr != nullptr) {
  //   g_debugConsole = consolePtr;
  //   qInstallMessageHandler(customMessageHandler);
  // }

  int ret = app.exec();

  // Graceful daemon shutdown if we started it. Sends `dinero-cli stop`
  // first (flushes wallet/chain to disk), then escalates to terminate()
  // and kill() with timeouts. On Windows the Job Object created in
  // startDaemon() also kills the daemon if dinero-qt itself crashed
  // before reaching this point.
  if (daemonProcess) {
    gracefulShutdownDaemon(daemonProcess, datadir);
    delete daemonProcess;
  }

  if (dinero::qt::apprestart::RestartRequested()) {
    const QString program = QCoreApplication::applicationFilePath();
    const QStringList relaunchArgs =
        dinero::qt::apprestart::RelaunchArguments(args);
    if (!QProcess::startDetached(program, relaunchArgs)) {
      qWarning() << "restart: relaunch failed; start Dinero manually";
    }
  }

  return ret;
}
