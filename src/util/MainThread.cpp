#include "util/MainThread.hpp"

#include <glib.h>

#include <atomic>
#include <deque>
#include <exception>
#include <list>
#include <mutex>
#include <thread>

namespace dp {
namespace {

struct Dispatch {
    std::mutex mutex;
    std::deque<std::function<void()>> queue;
    GSource* source = nullptr;
    bool stopping = false;
};

Dispatch& dispatch() {
    static Dispatch state;
    return state;
}

void invoke_safely(const std::function<void()>& fn) noexcept {
    try {
        fn();
    } catch (const std::exception& e) {
        g_warning("Dream Player callback failed: %s", e.what());
    } catch (...) {
        g_warning("Dream Player callback failed");
    }
}

gboolean dispatch_one(gpointer data) {
    auto& state = *static_cast<Dispatch*>(data);
    std::function<void()> fn;
    {
        std::lock_guard lock(state.mutex);
        if (state.queue.empty()) {
            g_source_unref(std::exchange(state.source, nullptr));
            return G_SOURCE_REMOVE;
        }
        fn = std::move(state.queue.front());
        state.queue.pop_front();
    }
    invoke_safely(fn);
    return G_SOURCE_CONTINUE;
}

struct Worker {
    std::atomic<bool> finished{false};
    std::jthread thread;
};

// This list is accessed only on the main thread.
std::list<Worker>& workers() {
    static std::list<Worker> active;
    return active;
}

}  // namespace

void post(std::function<void()> fn) {
    auto& state = dispatch();
    std::lock_guard lock(state.mutex);
    if (state.stopping) {
        return;
    }
    state.queue.push_back(std::move(fn));
    if (!state.source) {
        state.source = g_idle_source_new();
        g_source_set_priority(state.source, G_PRIORITY_DEFAULT_IDLE);
        g_source_set_callback(state.source, dispatch_one, &state, nullptr);
        g_source_attach(state.source, nullptr);
    }
}

void stop_posting() {
    auto& state = dispatch();
    std::deque<std::function<void()>> pending;
    {
        std::lock_guard lock(state.mutex);
        state.stopping = true;
        pending.swap(state.queue);
        if (auto* source = std::exchange(state.source, nullptr)) {
            g_source_destroy(source);
            g_source_unref(source);
        }
    }
}

void launch_worker(std::function<void()> fn) {
    auto& active = workers();
    active.remove_if([](const Worker& worker) { return worker.finished.load(); });
    auto& worker = active.emplace_back();
    try {
        worker.thread = std::jthread([&worker, fn = std::move(fn)] {
            invoke_safely(fn);
            worker.finished.store(true);
        });
    } catch (...) {
        active.pop_back();
        throw;
    }
}

void join_workers() {
    workers().clear();
}

}  // namespace dp
