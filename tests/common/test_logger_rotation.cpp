// issue #224: size-based log rotation + reopen for the daemon Logger.
// gtest assertions gate in release builds (unlike assert(), which is a no-op
// under NDEBUG).

#include "common/logger.h"
#include "common/startup.h"
#include "common/stoppable_wait.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <thread>

namespace fs = std::filesystem;

namespace {
std::string ReadFile(const std::string& path) {
    std::ifstream f(path);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}
}  // namespace

// When the active log crosses max_bytes it rotates, and only max_files archives
// are kept (older dropped) — so disk use is bounded.
TEST(LoggerRotation, RotatesAndCapsArchives) {
    const auto dir = fs::temp_directory_path() / "dinero_logrot_rotate";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string logpath = (dir / "debug.log").string();

    dinero::Logger logger;
    logger.setLogLevel(dinero::LogLevel::INFO);
    logger.setLogFile(logpath);
    logger.setRotation(/*max_bytes=*/1000, /*max_files=*/3);

    const std::string msg(50, 'x');  // each line ~ "[INFO] " + 50 = 58 bytes
    for (int i = 0; i < 400; ++i) {
        logger.info(msg);
    }
    logger.shutdown();  // flush + close

    ASSERT_TRUE(fs::exists(logpath));
    // Active file is bounded (cap + at most one over-the-line write).
    EXPECT_LT(fs::file_size(logpath), static_cast<std::uintmax_t>(1000 + 200));
    // Exactly max_files archives are kept.
    EXPECT_TRUE(fs::exists(logpath + ".1"));
    EXPECT_TRUE(fs::exists(logpath + ".2"));
    EXPECT_TRUE(fs::exists(logpath + ".3"));
    EXPECT_FALSE(fs::exists(logpath + ".4"));  // capped at max_files=3

    fs::remove_all(dir);
}

// max_bytes == 0 disables rotation (legacy unbounded behavior).
TEST(LoggerRotation, RotationDisabledWhenZero) {
    const auto dir = fs::temp_directory_path() / "dinero_logrot_off";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string logpath = (dir / "debug.log").string();

    dinero::Logger logger;
    logger.setLogFile(logpath);
    logger.setRotation(/*max_bytes=*/0, /*max_files=*/3);  // disabled
    for (int i = 0; i < 200; ++i) {
        logger.info(std::string(50, 'y'));
    }
    logger.shutdown();

    EXPECT_FALSE(fs::exists(logpath + ".1"));  // never rotated
    EXPECT_GT(fs::file_size(logpath), static_cast<std::uintmax_t>(200 * 50));

    fs::remove_all(dir);
}

// requestReopen() (the SIGHUP path) makes the next write reopen the configured
// path — so external logrotate that renamed the file out gets a fresh file
// instead of the daemon leaking writes to the renamed inode.
TEST(LoggerRotation, ReopenAfterExternalRename) {
    const auto dir = fs::temp_directory_path() / "dinero_logrot_reopen";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string logpath = (dir / "debug.log").string();

    dinero::Logger logger;
    logger.setLogFile(logpath);
    logger.setRotation(/*max_bytes=*/0, /*max_files=*/5);  // rotation off; testing reopen
    logger.info("before");

    // Simulate external logrotate moving the file aside.
    fs::rename(logpath, logpath + ".moved");
    ASSERT_FALSE(fs::exists(logpath));

    logger.requestReopen();
    logger.info("after");  // triggers reopen -> recreates the original path
    logger.shutdown();

    ASSERT_TRUE(fs::exists(logpath));                                  // reopened
    EXPECT_NE(ReadFile(logpath).find("after"), std::string::npos);     // new line in new file
    EXPECT_NE(ReadFile(logpath + ".moved").find("before"), std::string::npos);  // old line in moved file

    fs::remove_all(dir);
}

// Loading a long chain leaves out its line for every block, and only that:
// warnings, other threads and what comes after it are written.
TEST(LoggerQuietInfo, LeavesOutInfoOfThisThreadOnly) {
    const auto dir = fs::temp_directory_path() / "dinero_log_quiet";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string logpath = (dir / "debug.log").string();
    dinero::Logger logger;
    logger.setLogLevel(dinero::LogLevel::DEBUG);
    logger.setLogFile(logpath);
    logger.info("before");
    {
        const dinero::QuietInfo quiet;
        {
            const dinero::QuietInfo again;
            logger.info("hidden-1");
        }
        logger.debug("hidden-2");
        logger.info("hidden-3");
        logger.warning("a warning");
        logger.error("an error");
        std::thread([&] { logger.info("another thread"); }).join();
    }
    logger.info("after");
    logger.shutdown();
    const std::string text = ReadFile(logpath);
    EXPECT_EQ(text.find("hidden"), std::string::npos) << text;
    for (const char* line : {"before", "a warning", "an error", "another thread", "after"})
        EXPECT_NE(text.find(line), std::string::npos) << line;
    fs::remove_all(dir);
}

// The lines the desktop app reads while the node starts.
TEST(StartupProgress, WritesBeginAndEndOfAStepAndNotEveryCount) {
    std::ostringstream captured;
    auto* const previous = std::cout.rdbuf(captured.rdbuf());
    dinero::startup::Progress("opening");
    for (int i = 0; i <= 100000; ++i) dinero::startup::Progress("blocks", i, 100000);
    dinero::startup::Progress("wallets");
    std::cout.rdbuf(previous);
    const std::string text = captured.str();
    EXPECT_EQ(text.rfind("[Startup] opening\n[Startup] blocks 0/100000\n", 0), 0u) << text.substr(0, 200);
    const std::string end = "[Startup] blocks 100000/100000\n[Startup] wallets\n";
    ASSERT_GE(text.size(), end.size());
    EXPECT_EQ(text.substr(text.size() - end.size()), end);
    // Twice a second at most: far fewer lines than counts on any machine.
    EXPECT_LT(std::count(text.begin(), text.end(), '\n'), 1000);
}

TEST(StoppableWait, StopEndsThePauseAtOnce) {
    using namespace std::chrono;
    dinero::StoppableWait pause;
    EXPECT_TRUE(pause.For(milliseconds(1)));
    bool whole = true;
    const auto begin = steady_clock::now();
    std::thread worker([&] { whole = pause.For(minutes(10)); });
    std::this_thread::sleep_for(milliseconds(20));
    pause.Stop();
    worker.join();
    EXPECT_FALSE(whole);
    EXPECT_FALSE(pause.For(minutes(10)));  // Stopped before the pause began.
    EXPECT_LT(steady_clock::now() - begin, minutes(5));
    pause.Start();
    EXPECT_TRUE(pause.For(milliseconds(1)));
}
