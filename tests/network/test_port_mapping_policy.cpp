#include "network/bounded_worker.h"
#include "network/port_mapper.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <thread>

#if defined(DINERO_HAVE_NATPMP)
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#endif

static int g_fails = 0;

static void check(bool condition, const char* message) {
    std::printf("  %s %s\n", condition ? "PASS" : "FAIL", message);
    if (!condition) ++g_fails;
}

namespace {

using Clock = std::chrono::steady_clock;

double SecondsSince(Clock::time_point start) {
    return std::chrono::duration<double>(Clock::now() - start).count();
}

// A worker that honours cancel is joined at once.
void BoundedWorkerJoinsCooperativeWorker() {
    dinero::network::BoundedWorker worker;
    worker.Start([](const std::shared_ptr<dinero::network::BoundedWorker::State>& state) {
        while (!state->WaitCancelled(std::chrono::seconds(10))) {
        }
    });
    const auto start = Clock::now();
    const auto stopped = worker.Stop(std::chrono::milliseconds(2000));
    check(stopped == dinero::network::BoundedWorker::StopResult::Joined,
          "a worker that honours cancel is joined");
    check(SecondsSince(start) < 1.0, "joining a cooperative worker is prompt");
}

// A worker stuck in a call that ignores cancel (a router that never answers)
// must not hold Stop() past its bound, and must not reach its owner after.
void BoundedWorkerAbandonsStuckWorker() {
    struct Probe {
        std::atomic<bool> finished_blocking{false};
        std::atomic<bool> reached_owner{false};
        std::atomic<bool> owner_refused{false};
    };
    auto probe = std::make_shared<Probe>();
    dinero::network::BoundedWorker worker;
    worker.Start([probe](const std::shared_ptr<dinero::network::BoundedWorker::State>& state) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2000));  // ignores cancel
        probe->finished_blocking = true;
        if (!state->WithOwner([&] { probe->reached_owner = true; })) probe->owner_refused = true;
    });
    const auto start = Clock::now();
    const auto stopped = worker.Stop(std::chrono::milliseconds(300));
    const double elapsed = SecondsSince(start);
    check(stopped == dinero::network::BoundedWorker::StopResult::Abandoned,
          "a worker stuck past the bound is abandoned");
    check(elapsed < 1.0, "Stop() returns within its bound while the worker is stuck");
    const auto wait_start = Clock::now();
    while (!probe->finished_blocking && SecondsSince(wait_start) < 5.0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    check(probe->finished_blocking.load(), "the abandoned worker ran on");
    check(!probe->reached_owner.load() && probe->owner_refused.load(),
          "an abandoned worker cannot reach its owner");
}

#if defined(DINERO_HAVE_NATPMP)
// A NAT-PMP gateway that never answers: libnatpmp's retry wait doubles to
// 64 s, so a cancel must still be seen within a short slice, not after the
// current wait. This is what held up Windows shutdown past the watchdog.
void NatPmpSilentGatewayHonoursAbortPromptly() {
#ifdef _WIN32
    using Socket = SOCKET;
    const Socket kBad = INVALID_SOCKET;
#else
    using Socket = int;
    const Socket kBad = -1;
#endif
    Socket silent = socket(AF_INET, SOCK_DGRAM, 0);
    check(silent != kBad, "silent NAT-PMP gateway socket opens");
    if (silent == kBad) return;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(5351);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const bool bound = bind(silent, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0;
    check(bound, "silent NAT-PMP gateway binds 127.0.0.1:5351");
    if (bound) {
        dinero::network::PortMappingConfig config;
        config.mode = dinero::network::PortMappingMode::NatPmp;
        config.internal_port = 20999;
        config.external_port = 20999;
        config.natpmp_gateway = htonl(INADDR_LOOPBACK);
        const auto start = Clock::now();
        const auto abort_at = start + std::chrono::seconds(4);
        config.should_abort = [abort_at] { return Clock::now() >= abort_at; };
        dinero::network::PortMappingSession session;
        const auto result = session.Start(config);
        const double elapsed = SecondsSince(start);
        std::printf("  (NAT-PMP start returned after %.2f s: %s)\n", elapsed, result.message.c_str());
        check(!result.success, "a silent NAT-PMP gateway maps nothing");
        check(elapsed >= 3.9, "the silent gateway was waited on until the abort");
        check(elapsed < 5.0, "an abort is honoured within a short slice of the retry wait");
    }
#ifdef _WIN32
    closesocket(silent);
#else
    close(silent);
#endif
}

// A NAT-PMP gateway that answers: the public address it reports must be the
// one advertised, and its reply must not be taken as the mapping reply. With
// first_address_delay_ms past libnatpmp's 250 ms resend, the gateway answers
// the address request twice, leaving one stale reply behind.
void NatPmpAnsweringGatewayReportsPublicAddress(int first_address_delay_ms) {
    std::printf("  -- answering gateway, first address reply after %d ms\n",
                first_address_delay_ms);
#ifdef _WIN32
    using Socket = SOCKET;
    const Socket kBad = INVALID_SOCKET;
#else
    using Socket = int;
    const Socket kBad = -1;
#endif
    Socket gw = socket(AF_INET, SOCK_DGRAM, 0);
    check(gw != kBad, "answering NAT-PMP gateway socket opens");
    if (gw == kBad) return;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(5351);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const bool bound = bind(gw, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0;
    check(bound, "answering NAT-PMP gateway binds 127.0.0.1:5351");

    std::atomic<bool> stop{false};
    std::atomic<int> address_requests{0};
    std::thread gateway([&] {
        while (bound && !stop.load()) {
            fd_set fds;
            FD_ZERO(&fds);
            FD_SET(gw, &fds);
            timeval tv{0, 50000};
            if (select(static_cast<int>(gw) + 1, &fds, nullptr, nullptr, &tv) <= 0) continue;
            unsigned char req[16] = {0};
            sockaddr_in from{};
            socklen_t from_len = sizeof(from);
            const auto n = recvfrom(gw, reinterpret_cast<char*>(req), sizeof(req), 0,
                                    reinterpret_cast<sockaddr*>(&from), &from_len);
            if (n < 2 || req[0] != 0) continue;
            unsigned char resp[16] = {0};
            int len = 0;
            resp[1] = static_cast<unsigned char>(128 + req[1]);
            if (req[1] == 0 && n == 2) {
                if (address_requests.fetch_add(1) == 0 && first_address_delay_ms > 0) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(first_address_delay_ms));
                }
                resp[8] = 203; resp[9] = 0; resp[10] = 113; resp[11] = 7;  // 203.0.113.7
                len = 12;
            } else if ((req[1] == 1 || req[1] == 2) && n == 12) {
                std::memcpy(resp + 8, req + 4, 8);  // private port, public port, lifetime
                len = 16;
            } else {
                continue;
            }
            sendto(gw, reinterpret_cast<const char*>(resp), len, 0,
                   reinterpret_cast<const sockaddr*>(&from), from_len);
        }
    });

    if (bound) {
        dinero::network::PortMappingConfig config;
        config.mode = dinero::network::PortMappingMode::NatPmp;
        config.internal_port = 20999;
        config.external_port = 20999;
        config.natpmp_gateway = htonl(INADDR_LOOPBACK);
        const auto abort_at = Clock::now() + std::chrono::seconds(10);
        config.should_abort = [abort_at] { return Clock::now() >= abort_at; };
        dinero::network::PortMappingSession session;
        const auto result = session.Start(config);
        std::printf("  (NAT-PMP answering gateway: %s -> %s)\n",
                    result.message.c_str(), result.external_address.c_str());
        check(address_requests.load() >= 1, "the gateway was asked for its public address");
        check(result.success, "an answering NAT-PMP gateway maps the port");
        check(result.external_address == "203.0.113.7:20999",
              "the gateway's public address is advertised with the mapped port");
        session.Stop();
    }
    stop.store(true);
    gateway.join();
#ifdef _WIN32
    closesocket(gw);
#else
    close(gw);
#endif
}
#endif

}  // namespace

int main() {
    using dinero::network::PortMappingNextActionDelay;
    using namespace std::chrono_literals;

    check(PortMappingNextActionDelay(true, 7200, 300) == 3600s,
          "successful mapping renews at half-life");
    check(PortMappingNextActionDelay(true, 40, 300) == 30s,
          "short leases retain a bounded renewal floor");
    check(PortMappingNextActionDelay(false, 7200, 300) == 300s,
          "failed discovery retries on the configured cadence");
    check(PortMappingNextActionDelay(false, 7200, 1) == 30s,
          "failed discovery cannot busy-loop");

    const auto compile_info = dinero::network::GetPortMappingCompileInfo();
    check(compile_info.available() == (compile_info.upnp || compile_info.natpmp),
          "compile capability reports its concrete backends consistently");

    BoundedWorkerJoinsCooperativeWorker();
    BoundedWorkerAbandonsStuckWorker();
#if defined(DINERO_HAVE_NATPMP)
#ifdef _WIN32
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    NatPmpSilentGatewayHonoursAbortPromptly();
    NatPmpAnsweringGatewayReportsPublicAddress(0);
    NatPmpAnsweringGatewayReportsPublicAddress(400);
#else
    std::printf("  SKIP NAT-PMP gateway tests (libnatpmp not compiled in)\n");
#endif

    if (g_fails != 0) {
        std::printf("\n%d CHECK(S) FAILED\n", g_fails);
        return 1;
    }
    std::printf("\nALL PORT MAPPING POLICY CHECKS PASSED\n");
    return 0;
}
