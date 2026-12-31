// The app starts its node, follows it until it answers and stops it. The node
// in these tests is this program again, started with --node.
#include "daemonlifetime.h"
#include "daemonoutput.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QLocale>
#include <QProcess>
#include <QTemporaryDir>
#include <QThread>

#include <csignal>
#include <cstdio>
#include <cstring>

namespace {

int g_failures = 0;

void Check(const char* what, bool ok, const QString& detail = QString()) {
    std::printf("  [%s] %s %s\n", ok ? "PASS" : "FAIL", what, detail.toUtf8().constData());
    if (!ok) ++g_failures;
}

void Text(const char* what, const QString& actual, const QString& expected) {
    Check(what, actual == expected, actual == expected ? QString() : QStringLiteral("got \"%1\"").arg(actual));
}

// "pipe": stops when its input closes and only then. "signal": an older node,
// which knows only the signal. "stuck": does not stop.
int Node(const char* kind) {
    if (std::strcmp(kind, "signal") == 0) {
        std::signal(SIGTERM, [](int) { std::_Exit(0); });
    } else {
        std::signal(SIGTERM, SIG_IGN);
    }
    std::puts("up");
    std::fflush(stdout);
    if (std::strcmp(kind, "pipe") == 0) {
        while (std::getchar() != EOF) {}
        std::puts("closed");
        return 0;
    }
    for (int i = 0; i < 600; ++i) QThread::msleep(100);
    return 3;
}

struct Ended {
    bool running = true;
    QProcess::ExitStatus status = QProcess::CrashExit;
    int code = -1;
    qint64 ms = 0;
    QByteArray output;
};

Ended StartAndStop(const QString& kind, int waitMs) {
    QTemporaryDir dir;
    QProcess node;
    if (!dinero::qt::configureDaemonOutput(&node, dir.path())) return {};
    node.start(QCoreApplication::applicationFilePath(), {QStringLiteral("--node"), kind});
    QFile log(dinero::qt::daemonOutputLogPath(dir.path()));
    if (!node.waitForStarted(5000) || !log.open(QIODevice::ReadOnly)) return {};
    for (int i = 0; i < 100 && log.size() == 0; ++i) QThread::msleep(50);
    QElapsedTimer timer;
    timer.start();
    dinero::qt::stopDaemonOrKill(&node, waitMs);
    return {node.state() != QProcess::NotRunning, node.exitStatus(), node.exitCode(), timer.elapsed(), log.readAll()};
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 3 && std::strcmp(argv[1], "--node") == 0) return Node(argv[2]);
    QCoreApplication app(argc, argv);
    QLocale::setDefault(QLocale(QLocale::English, QLocale::UnitedStates));
    using namespace dinero::qt;

    const QStringList args = daemonLifetimeArgs();
    Check("the node is told whose it is and how it is asked to stop",
          args.contains(QStringLiteral("--embedded-parent-pid=%1").arg(QCoreApplication::applicationPid())) &&
              args.contains(QStringLiteral("--stop-when-stdin-closes=1")));

    const Ended pipe = StartAndStop(QStringLiteral("pipe"), 20'000);
    Check("closing the pipe stops the node and it ends by itself",
          !pipe.running && pipe.status == QProcess::NormalExit && pipe.code == 0 &&
              pipe.output.contains("closed") && pipe.ms < 15'000,
          QStringLiteral("(%1 ms)").arg(pipe.ms));
#ifndef Q_OS_WIN
    const Ended older = StartAndStop(QStringLiteral("signal"), 20'000);
    Check("a node of an older version stops as well",
          !older.running && older.status == QProcess::NormalExit && older.code == 0 && older.ms < 15'000);
#endif
    const Ended stuck = StartAndStop(QStringLiteral("stuck"), 700);
    Check("a node that does not stop is given its time and then ended",
          !stuck.running && stuck.output.contains("up") && stuck.code != 3 && stuck.ms >= 650 && stuck.ms < 15'000,
          QStringLiteral("(%1 ms)").arg(stuck.ms));
    stopDaemonOrKill(nullptr);

    QTemporaryDir dir;
    Check("no output, no step", !readDaemonStartup(dir.path()));
    const auto after = [&](const QByteArray& output) {
        QFile log(daemonOutputLogPath(dir.path()));
        if (!log.open(QIODevice::WriteOnly | QIODevice::Truncate) || log.write(output) != output.size())
            Check("the test writes its log", false);
        log.close();
        return readDaemonStartup(dir.path());
    };
    const auto words = [&](const QByteArray& output) {
        const auto startup = after(output);
        return startup ? daemonStartupText(*startup) : QStringLiteral("nothing");
    };
    Check("a log without a step has none", !after("[DaemonApp] Initializing services...\n"));
    Text("the first step", words("[Startup] opening\n"), QStringLiteral("Opening your local chain data"));
    Text("the newest step counts, whatever comes after it",
         words("[Startup] opening\n[Startup] snapshot 10/40\nnoise\r\nmore [Startup] wallets\n"),
         QStringLiteral("Reading the starting snapshot: 25%"));
    Text("a line that is still being written is left out",
         words("[Startup] blocks 1024/220049\n[Startup] blocks 1200"),
         QStringLiteral("Opening the chain: block 1,024 of 220,049"));
    Text("Windows line ends", words("[Startup] blocks 5/9\r\n"), QStringLiteral("Opening the chain: block 5 of 9"));
    Text("an empty chain", words("[Startup] blocks\n"), QStringLiteral("Opening the chain"));
    Text("numbers that make no sense are not shown", words("[Startup] blocks 9/x\n"), QStringLiteral("Opening the chain"));
    Text("more than all is not shown", words("[Startup] snapshot 9/3\n"), QStringLiteral("Reading the starting snapshot"));
    Text("the check of the snapshot", words("[Startup] state\n"), QStringLiteral("Checking the starting snapshot"));
    Text("wallets", words("[Startup] wallets\n"), QStringLiteral("Opening your wallets"));
    Text("network", words("[Startup] network\n"), QStringLiteral("Connecting to the network"));
    Text("ready", words("[Startup] ready\n"), QStringLiteral("Almost ready"));
    Text("a step this version does not know", words("[Startup] tomorrow 1/2\n"), QStringLiteral("Opening your local chain data"));
    Text("a long log is read from its end",
         words("[Startup] opening\n" + QByteArray(3'000'000, 'x') + "\n[Startup] blocks 7/8\n"),
         QStringLiteral("Opening the chain: block 7 of 8"));

    Check("the window waits for a node that has only begun", !daemonIsLoadingChain(after("[Startup] opening\n")) &&
          !daemonIsLoadingChain(std::nullopt));
    Check("the window does not wait for a long chain", daemonIsLoadingChain(after("[Startup] snapshot 1/9\n")) &&
          daemonIsLoadingChain(after("[Startup] state\n")) && daemonIsLoadingChain(after("[Startup] blocks 1/9\n")));

    std::printf("%d failed\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
