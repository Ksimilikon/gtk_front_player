// library sync with another device (like the TUI's `sync` module): the
// protocol, pairing and encryption live in the core (`con_*`, `sync_*`); the
// worker thread only carries bytes over a transport and writes received
// files. Transports: TCP (wait / connect by address) and USB through AOA or ADB port
// forwarding. The side that listens is the host.
#pragma once

#include <gio/gio.h>

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "core/Exchange.hpp"
#include "core/ffi.h"
#include "util/Log.hpp"

namespace dp {

inline constexpr uint16_t kSyncPort = 47800;

struct SyncTarget {
    enum Kind { TcpListen, TcpConnect, AdbConnect, AdbListen, Accessory } kind = TcpListen;
    uint16_t port = kSyncPort;
    std::string address;  // TcpConnect: host[:port]
};

struct SyncMode {
    enum Kind { Sync, Receive, Send } kind = Sync;
    bool force = false;        // Receive
    exchange::Selection what;  // Send
    exchange::Flags flags;     // Send
};

struct SyncItem {
    FFISyncItemKind kind;
    int64_t track_id;
    std::string name;
};

struct SyncMessage {
    enum Kind { Text, Transfer, LibraryChanged, Finished } kind = Text;
    Level level = Level::Info;
    std::string text;
    bool complete = false;  // Finished
    int64_t time = 0;
    std::vector<SyncItem> items{};
};

class SyncWorker {
   public:
    using Listener = std::function<void(const SyncMessage&)>;

    /// starts the worker; `listener` is called on the main thread.
    SyncWorker(SyncTarget target, SyncMode mode, std::string music_dir, Listener listener);
    /// Cancels the transport. The application joins the worker at shutdown.
    ~SyncWorker();

    void cancel();
    bool running() const { return !finished_->load(); }

   private:
    std::shared_ptr<std::atomic<bool>> cancel_ = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<GCancellable> io_cancel_{g_cancellable_new(), g_object_unref};
    std::shared_ptr<std::atomic<bool>> finished_ = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<int> alive_ = std::make_shared<int>(0);
};

/// this device's key fingerprint (empty if the keys are unavailable).
std::string device_fingerprint();

}  // namespace dp
