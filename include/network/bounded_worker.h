#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

namespace dinero::network {

// A background thread whose Stop() waits a bounded time.
//
// Port mapping talks to the router through miniupnpc and libnatpmp, whose
// calls can block for a long time and cannot be interrupted. Stop() signals
// the worker and waits up to `bound` for it to finish. If it has not, Stop()
// abandons it: the thread is detached and its owner is marked gone, so it
// can never touch the owner again. The worker reaches its owner only through
// State::WithOwner(), and must not do blocking I/O inside it.
class BoundedWorker {
public:
    enum class StopResult { NotRunning, Joined, Abandoned };

    class State {
    public:
        bool Cancelled() const { return cancel_.load(); }

        // Waits for `delay` or until Stop() is called. Returns true if cancelled.
        bool WaitCancelled(std::chrono::milliseconds delay) {
            std::unique_lock<std::mutex> lock(wait_mutex_);
            return wait_cv_.wait_for(lock, delay, [this] { return cancel_.load(); });
        }

        // Runs fn while the owner still holds this worker. Returns false,
        // without running fn, once the owner has abandoned it.
        template <class F>
        bool WithOwner(F&& fn) {
            std::lock_guard<std::mutex> lock(owner_mutex_);
            if (!owner_alive_) return false;
            std::forward<F>(fn)();
            return true;
        }

    private:
        friend class BoundedWorker;

        std::atomic<bool> cancel_{false};
        std::mutex wait_mutex_;
        std::condition_variable wait_cv_;
        std::mutex owner_mutex_;
        bool owner_alive_{true};
        std::mutex done_mutex_;
        std::condition_variable done_cv_;
        bool done_{false};
    };

    BoundedWorker() = default;
    ~BoundedWorker() { Stop(kDefaultStopBound); }

    BoundedWorker(const BoundedWorker&) = delete;
    BoundedWorker& operator=(const BoundedWorker&) = delete;

    static constexpr std::chrono::milliseconds kDefaultStopBound{3000};

    // Starts `body` on a new thread, stopping any previous one first. Each
    // run gets its own State, so an abandoned run cannot reach the next one.
    void Start(std::function<void(const std::shared_ptr<State>&)> body,
               std::chrono::milliseconds stop_bound = kDefaultStopBound) {
        Stop(stop_bound);
        auto state = std::make_shared<State>();
        state_ = state;
        thread_ = std::thread([state, body = std::move(body)]() {
            body(state);
            std::lock_guard<std::mutex> lock(state->done_mutex_);
            state->done_ = true;
            state->done_cv_.notify_all();
        });
    }

    StopResult Stop(std::chrono::milliseconds bound = kDefaultStopBound) {
        if (!thread_.joinable()) {
            state_.reset();
            return StopResult::NotRunning;
        }
        auto state = std::move(state_);
        {
            std::lock_guard<std::mutex> lock(state->wait_mutex_);
            state->cancel_.store(true);
        }
        state->wait_cv_.notify_all();
        bool done = false;
        {
            std::unique_lock<std::mutex> lock(state->done_mutex_);
            done = state->done_cv_.wait_for(lock, bound, [&] { return state->done_; });
        }
        if (done) {
            thread_.join();
            return StopResult::Joined;
        }
        {
            std::lock_guard<std::mutex> lock(state->owner_mutex_);
            state->owner_alive_ = false;
        }
        thread_.detach();
        return StopResult::Abandoned;
    }

private:
    std::thread thread_;
    std::shared_ptr<State> state_;
};

}  // namespace dinero::network
