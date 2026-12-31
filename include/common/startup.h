#pragma once
#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <mutex>
#include <string>
#include <string_view>

// What a starting node and whoever started it tell each other. Opening a long
// chain takes a while, and until it is done there is no RPC to ask.
namespace dinero::startup {

// Set when the node is asked to stop: a signal, the parent that went away, the
// closed standard input, the RPC. The main loop waits for it; the start looks
// at it between its steps and in its long loops, so that a node which is still
// starting stops as well instead of finishing the start first.
inline std::atomic<bool> g_stop_requested{false};
inline bool StopRequested() { return g_stop_requested.load(std::memory_order_relaxed); }

// One line on the standard output for the part of the start that is running,
// e.g. "[Startup] blocks 120000/217378". The desktop app keeps this output in
// a file and shows the newest line in words. A step that reports often is
// written at most twice a second, but always when it begins and when it ends.
inline void Progress(std::string_view step, uint64_t done = 0, uint64_t total = 0) {
    static std::mutex mutex;
    static std::string last;
    static std::chrono::steady_clock::time_point next;
    std::lock_guard lock(mutex);
    const auto now = std::chrono::steady_clock::now();
    if (step == last && done != total && now < next) return;
    last = step;
    next = now + std::chrono::milliseconds(500);
    std::string line = "[Startup] " + last;
    if (total) line += ' ' + std::to_string(done) + '/' + std::to_string(total);
    std::cout << line + '\n' << std::flush;
}

}  // namespace dinero::startup
