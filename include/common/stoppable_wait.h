#pragma once
#include <chrono>
#include <condition_variable>
#include <mutex>

namespace dinero {

// The pause of a worker loop that runs every few seconds. Stop() ends the
// pause at once, so that whoever joins the worker does not wait it out.
class StoppableWait {
public:
    void Start() {
        std::lock_guard lock(mutex_);
        stopped_ = false;
    }
    void Stop() {
        {
            std::lock_guard lock(mutex_);
            stopped_ = true;
        }
        changed_.notify_all();
    }
    // True if the whole pause is over, false if it was stopped.
    template <class Rep, class Period>
    bool For(std::chrono::duration<Rep, Period> pause) {
        std::unique_lock lock(mutex_);
        return !changed_.wait_for(lock, pause, [this] { return stopped_; });
    }

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    bool stopped_ = false;
};

}  // namespace dinero
