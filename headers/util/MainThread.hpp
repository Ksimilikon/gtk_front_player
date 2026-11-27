// running code on the GTK main thread from any thread, and background work
// whose result comes back to the main thread.
#pragma once

#include <functional>
#include <memory>
#include <utility>

namespace dp {

/// Queues a callback on the GTK main thread. Safe to call from any thread.
void post(std::function<void()> fn);
/// Discards queued callbacks and stops accepting new ones. Main thread only.
void stop_posting();
/// Starts a worker owned by the application. Main thread only.
void launch_worker(std::function<void()> fn);
/// Waits for outstanding workers. Cancel interruptible work before calling.
void join_workers();

/// a token a UI object holds; background results check it before touching the
/// object (the object may be gone by then).
using Alive = std::shared_ptr<int>;
using AliveRef = std::weak_ptr<int>;
inline Alive make_alive() {
    return std::make_shared<int>(0);
}

/// runs `work` on a worker thread, then `done(result)` on the main thread
/// if `alive` still exists.
template <typename Work, typename Done>
void run_async(AliveRef alive, Work work, Done done) {
    launch_worker(
        [alive = std::move(alive), work = std::move(work), done = std::move(done)]() mutable {
            auto result = work();
            post([alive, done = std::move(done), result = std::move(result)]() mutable {
                if (!alive.expired()) {
                    done(std::move(result));
                }
            });
        });
}

}  // namespace dp
