#include "core/SyncWorker.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <fmt/format.h>
#include <glib.h>
#include <glibmm/error.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <vector>

#include "core/Core.hpp"
#include "core/SyncLink.hpp"
#include "i18n/I18n.hpp"
#include "util/Format.hpp"
#include "util/MainThread.hpp"
#include "util/Paths.hpp"

namespace dp {

using core::Domain;
namespace fs = std::filesystem;

std::string device_fingerprint() {
    uint8_t key[32];
    if (con_get_pub_key(&key) != 0) {
        return {};
    }
    return fmt::fingerprint(key);
}

namespace {

constexpr int kPollMs = 200;
constexpr int kConnectTimeoutMs = 10000;

struct Ctx {
    std::shared_ptr<std::atomic<bool>> cancel;
    std::shared_ptr<GCancellable> io_cancel;
    std::shared_ptr<std::atomic<bool>> finished;
    std::weak_ptr<int> alive;
    SyncWorker::Listener listener;

    void send(SyncMessage m) const {
        m.time = std::time(nullptr);
        post([alive = alive, l = listener, m = std::move(m)] {
            if (!alive.expired()) {
                l(m);
            }
        });
    }
    void text(Level lv, const std::string& t) const { send({SyncMessage::Text, lv, t, false}); }
    bool cancelled() const { return cancel->load(); }
};

struct Fd {
    int fd = -1;
    explicit Fd(int f = -1) : fd(f) {}
    ~Fd() {
        if (fd >= 0) {
            ::close(fd);
        }
    }
    Fd(Fd&& o) noexcept : fd(o.fd) { o.fd = -1; }
    Fd& operator=(Fd&& o) noexcept {
        std::swap(fd, o.fd);
        return *this;
    }
};

std::string errno_text() {
    return std::strerror(errno);
}

void tune(int fd) {
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
}

/// waits for one connection on `port` (`loopback` — 127.0.0.1 only).
Fd accept_one(uint16_t port, bool loopback, const Ctx& ctx) {
    Fd ls(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    if (ls.fd < 0) {
        throw SyncFailure{errno_text()};
    }
    int one = 1;
    setsockopt(ls.fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(loopback ? INADDR_LOOPBACK : INADDR_ANY);
    if (::bind(ls.fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) < 0 ||
        ::listen(ls.fd, 1) < 0) {
        throw SyncFailure{tr("sync.err.bind", {std::to_string(port), errno_text()})};
    }
    for (;;) {
        if (ctx.cancelled()) {
            throw SyncFailure{tr("sync.cancelled"), true};
        }
        pollfd p{ls.fd, POLLIN, 0};
        const int r = ::poll(&p, 1, kPollMs);
        if (r < 0 && errno != EINTR) {
            throw SyncFailure{errno_text()};
        }
        if (r <= 0) {
            continue;
        }
        sockaddr_in peer{};
        socklen_t plen = sizeof peer;
        Fd s(::accept4(ls.fd, reinterpret_cast<sockaddr*>(&peer), &plen, SOCK_CLOEXEC));
        if (s.fd < 0) {
            continue;
        }
        char ip[INET_ADDRSTRLEN] = {};
        inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof ip);
        ctx.text(Level::Ok, tr("sync.connected",
                               {std::string(ip) + ":" + std::to_string(ntohs(peer.sin_port))}));
        tune(s.fd);
        return s;
    }
}

/// `host[:port]` → a connected socket.
Fd connect_to(const std::string& target, uint16_t default_port, const Ctx& ctx) {
    ctx.text(Level::Info, tr("sync.connecting", {target}));
    std::unique_ptr<GSocketClient, decltype(&g_object_unref)> client(g_socket_client_new(),
                                                                     g_object_unref);
    g_socket_client_set_enable_proxy(client.get(), false);
    g_socket_client_set_timeout(client.get(), kConnectTimeoutMs / 1000);
    GError* raw_error = nullptr;
    std::unique_ptr<GSocketConnection, decltype(&g_object_unref)> connection(
        g_socket_client_connect_to_host(client.get(), target.c_str(), default_port,
                                        ctx.io_cancel.get(), &raw_error),
        g_object_unref);
    std::unique_ptr<GError, decltype(&g_error_free)> error(raw_error, g_error_free);
    if (ctx.cancelled()) {
        throw SyncFailure{tr("sync.cancelled"), true};
    }
    if (!connection) {
        throw SyncFailure{error ? error->message : tr("sync.err.unreachable")};
    }
    const int fd = g_socket_get_fd(g_socket_connection_get_socket(connection.get()));
    Fd socket(fcntl(fd, F_DUPFD_CLOEXEC, 0));
    if (socket.fd < 0) {
        throw SyncFailure{errno_text()};
    }
    tune(socket.fd);
    ctx.text(Level::Ok, tr("sync.connected", {target}));
    return socket;
}

void adb(const std::vector<std::string>& args, const Ctx& ctx) {
    std::vector<const char*> argv{"adb"};
    for (const auto& arg : args) {
        argv.push_back(arg.c_str());
    }
    argv.push_back(nullptr);

    GError* raw_error = nullptr;
    const auto flags =
        GSubprocessFlags(G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_PIPE);
    std::unique_ptr<GSubprocess, decltype(&g_object_unref)> child(
        g_subprocess_newv(argv.data(), flags, &raw_error), g_object_unref);
    if (!child) {
        std::unique_ptr<GError, decltype(&g_error_free)> error(raw_error, g_error_free);
        throw SyncFailure{::fmt::format("{} ({})", tr("sync.err.adb_missing"), error->message)};
    }
    char* raw_stderr = nullptr;
    const bool communicated = g_subprocess_communicate_utf8(
        child.get(), nullptr, ctx.io_cancel.get(), nullptr, &raw_stderr, &raw_error);
    std::unique_ptr<char, decltype(&g_free)> err(raw_stderr, g_free);
    std::unique_ptr<GError, decltype(&g_error_free)> error(raw_error, g_error_free);
    if (!communicated) {
        g_subprocess_force_exit(child.get());
        if (ctx.cancelled()) {
            throw SyncFailure{tr("sync.cancelled"), true};
        }
        throw SyncFailure{error->message};
    }
    if (!g_subprocess_get_successful(child.get())) {
        const auto detail = err ? fmt::trim(err.get()) : "";
        throw SyncFailure{::fmt::format("adb {}: {}", fmt::join(args, " "), detail)};
    }
}

class SocketLink final : public SyncLink {
   public:
    SocketLink(Fd socket, const Ctx& ctx) : socket_(std::move(socket)), ctx_(ctx) {}
    size_t read(uint8_t* data, size_t size) override {
        pollfd p{socket_.fd, POLLIN, 0};
        int r = ::poll(&p, 1, kPollMs);
        if (r == 0 || (r < 0 && errno == EINTR)) {
            return 0;
        }
        if (r < 0) {
            throw SyncFailure{errno_text()};
        }
        ssize_t n = ::recv(socket_.fd, data, size, 0);
        if (n < 0 && (errno == EINTR || errno == EAGAIN)) {
            return 0;
        }
        if (n < 0) {
            throw SyncFailure{errno_text()};
        }
        if (n == 0) {
            throw SyncFailure{tr("sync.err.closed")};
        }
        return n;
    }
    void write(const uint8_t* data, size_t size) override {
        while (size) {
            ssize_t n = ::send(socket_.fd, data, size, MSG_NOSIGNAL | MSG_DONTWAIT);
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                if (ctx_.cancelled()) {
                    throw SyncFailure{tr("sync.cancelled"), true};
                }
                pollfd ready{socket_.fd, POLLOUT, 0};
                if (::poll(&ready, 1, kPollMs) < 0 && errno != EINTR) {
                    throw SyncFailure{errno_text()};
                }
                continue;
            }
            if (n <= 0) {
                throw SyncFailure{errno_text()};
            }
            data += n;
            size -= n;
        }
    }

   private:
    Fd socket_;
    const Ctx& ctx_;
};

/// brings the transport up; `host` — this side listened.
std::unique_ptr<SyncLink> establish(const SyncTarget& t, bool& host, const Ctx& ctx) {
    const std::string p = "tcp:" + std::to_string(t.port);
    switch (t.kind) {
        case SyncTarget::TcpListen:
            host = true;
            ctx.text(Level::Info, tr("sync.waiting", {std::to_string(t.port)}));
            return std::make_unique<SocketLink>(accept_one(t.port, false, ctx), ctx);
        case SyncTarget::TcpConnect:
            host = false;
            return std::make_unique<SocketLink>(connect_to(t.address, t.port, ctx), ctx);
        case SyncTarget::Accessory: {
            host = false;
            auto link =
                open_accessory(*ctx.cancel, [&](std::string msg) { ctx.text(Level::Info, msg); });
            ctx.text(Level::Ok, tr("sync.usb.connected"));
            return link;
        }
        case SyncTarget::AdbConnect:
            host = false;
            adb({"forward", p, p}, ctx);
            ctx.text(Level::Info, tr("sync.adb_forward", {p}));
            return std::make_unique<SocketLink>(connect_to("127.0.0.1", t.port, ctx), ctx);
        case SyncTarget::AdbListen:
            host = true;
            adb({"reverse", p, p}, ctx);
            ctx.text(Level::Info, tr("sync.adb_reverse", {p}));
            return std::make_unique<SocketLink>(accept_one(t.port, true, ctx), ctx);
    }
    throw SyncFailure{"?"};
}

void flush_output(FFISyncSession* s, SyncLink& link) {
    uint8_t* ptr = nullptr;
    size_t len = 0;
    if (sync_take_output(s, &ptr, &len) != 0 || !ptr) {
        return;
    }
    auto free_output = [len](uint8_t* p) {
        sync_free_bytes(p, len);
    };
    std::unique_ptr<uint8_t, decltype(free_output)> guard(ptr, free_output);
    link.write(ptr, len);
}

/// writes the files of a received portion: a song over the local file with
/// the same name if there is one, anything else next to the music.
void import_portion(FFISyncSession* s, const std::string& music_dir, const Ctx& ctx) {
    FFISyncFiles files{};
    if (sync_import_files(s, &files) != 0) {
        return;
    }
    std::vector<std::string> written(files.len);
    std::vector<const char*> paths(files.len, nullptr);
    std::error_code ec;
    fs::create_directories(music_dir, ec);
    for (size_t i = 0; i < files.len; ++i) {
        const FFISyncFile& f = files.ptr[i];
        const fs::path dest = (f.replace && f.kind == FFI_IMPORT_SONG)
                                  ? fs::path(f.replace)
                                  : paths::unique_path(music_dir, core::str(f.name));
        std::ofstream out(dest, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(f.data), static_cast<std::streamsize>(f.data_len));
        out.close();
        if (!out) {
            ctx.text(Level::Warn, tr("sync.write_failed", {core::str(f.name)}));
            continue;
        }
        written[i] = dest.string();
        paths[i] = written[i].c_str();
    }
    if (uint32_t st = sync_import_done(s, paths.empty() ? nullptr : paths.data(), paths.size());
        st != 0) {
        ctx.text(Level::Error, tr("sync.import_failed", {core::status_text(Domain::Sync, st)}));
    }
}

void describe_transfer(const FFISyncEvent& ev, const FFISyncItems& data, const Ctx& ctx) {
    SyncMessage message;
    message.kind = SyncMessage::Transfer;
    message.items.reserve(data.len);
    size_t songs = 0;
    for (size_t i = 0; i < data.len; ++i) {
        const auto& item = data.ptr[i];
        if (item.kind == FFI_SYNC_ITEM_SONG || item.kind == FFI_SYNC_ITEM_SONG_METADATA) {
            ++songs;
        }
        message.items.push_back({item.kind, item.track_id, core::str(item.name)});
    }
    message.text = tr(ev.kind == FFI_SYNC_EV_SENT ? "sync.sent" : "sync.received",
                      {std::to_string(songs), std::to_string(data.len - songs)});
    ctx.send(std::move(message));
}

std::string wire(uint32_t status) {
    const std::string key = "status.wire." + std::to_string(status);
    const std::string& t = tr(key);
    return t == key ? "#" + std::to_string(status) : t;
}

void describe(const FFISyncEvent& ev, const FFISyncItems& items, const Ctx& ctx) {
    switch (ev.kind) {
        case FFI_SYNC_EV_PAIRED: {
            std::string name = "#" + std::to_string(ev.paired_id);
            FFIConPairedList l{};
            if (con_get_paired(&l) == 0) {
                for (size_t i = 0; i < l.len; ++i) {
                    if (l.ptr[i].id == ev.paired_id) {
                        name += " " + core::str(l.ptr[i].name) + " [" +
                                fmt::fingerprint(l.ptr[i].pub_key) + "]";
                    }
                }
                con_free_paired_list(l);
            }
            ctx.text(Level::Ok, tr("sync.paired", {name}));
            break;
        }
        case FFI_SYNC_EV_SENT:
        case FFI_SYNC_EV_RECEIVED:
            describe_transfer(ev, items, ctx);
            break;
        case FFI_SYNC_EV_PEER_REJECTED:
            ctx.text(Level::Warn, tr("sync.rejected", {wire(ev.status)}));
            break;
        case FFI_SYNC_EV_DONE:
            ctx.text(Level::Ok, tr("sync.done"));
            break;
        case FFI_SYNC_EV_FAILED:
            ctx.text(Level::Error,
                     tr(ev.by_peer ? "sync.failed_peer" : "sync.failed_here", {wire(ev.status)}));
            break;
        default:
            break;
    }
}

FFISyncSession* open_session(uint64_t con, bool host, const SyncMode& m, uint32_t& st) {
    FFISyncSession* s = nullptr;
    switch (m.kind) {
        case SyncMode::Sync:
            st = sync_new(con, host, &s);
            break;
        case SyncMode::Receive:
            st = sync_new_receive(con, host, m.force, &s);
            break;
        case SyncMode::Send: {
            core::CStrings names(m.what.playlists);
            const uint32_t what = m.what.kind == exchange::Selection::Library     ? 0
                                  : m.what.kind == exchange::Selection::Playlists ? 1
                                                                                  : 2;
            st = sync_new_send(con, host, what, names.data(), names.size(),
                               m.what.tracks.empty() ? nullptr : m.what.tracks.data(),
                               m.what.tracks.size(), m.flags.audio, m.flags.names, m.flags.covers,
                               &s);
            break;
        }
    }
    return st == 0 ? s : nullptr;
}

/// carries bytes between the transport and the session; `true` — complete.
bool drive(SyncLink& link, bool host, uint64_t con, const SyncMode& mode,
           const std::string& music_dir, const Ctx& ctx, bool& changed) {
    uint32_t st = 0;
    FFISyncSession* s = open_session(con, host, mode, st);
    if (!s) {
        throw SyncFailure{core::status_text(Domain::Sync, st)};
    }
    std::unique_ptr<FFISyncSession, decltype(&sync_free)> guard(s, sync_free);
    std::vector<uint8_t> buf(256 * 1024);
    bool complete = false;
    for (;;) {
        flush_output(s, link);
        FFISyncEvent ev{};
        FFISyncItems items{};
        while (sync_poll_event_details(s, &ev, &items) == 0 && ev.kind != FFI_SYNC_EV_NONE) {
            if (ev.kind == FFI_SYNC_EV_IMPORT) {
                import_portion(s, music_dir, ctx);
            }
            if (ev.kind == FFI_SYNC_EV_RECEIVED) {
                changed = true;
            }
            if (ev.kind == FFI_SYNC_EV_DONE) {
                complete = true;
            }
            describe(ev, items, ctx);
        }
        if (sync_finished(s)) {
            break;
        }
        if (ctx.cancelled()) {
            sync_cancel(s);
            ctx.text(Level::Warn, tr("sync.cancelled"));
            break;
        }
        const size_t n = link.read(buf.data(), buf.size());
        if (n) {
            sync_feed(s, buf.data(), n);
        }
    }
    // the last answer (`Ack` / `Abort`) still has to reach the peer.
    flush_output(s, link);
    return complete;
}

void run(const SyncTarget& target, const SyncMode& mode, const std::string& music_dir,
         const Ctx& ctx) {
    bool complete = false, changed = false;
    try {
        if (auto fp = device_fingerprint(); !fp.empty()) {
            ctx.text(Level::Info, tr("sync.this_device", {fp}));
        }
        bool host = false;
        auto link = establish(target, host, ctx);
        uint64_t con = 0;
        if (uint32_t st = con_add(&con); st != 0) {
            throw SyncFailure{core::status_text(Domain::Con, st)};
        }
        if (uint32_t st = con_connect(con); st != 0) {
            con_remove(con);
            throw SyncFailure{core::status_text(Domain::Con, st)};
        }
        try {
            complete = drive(*link, host, con, mode, music_dir, ctx, changed);
        } catch (...) {
            con_disconnect(con);
            con_remove(con);
            throw;
        }
        con_disconnect(con);
        con_remove(con);
    } catch (const SyncFailure& f) {
        ctx.text(f.cancelled ? Level::Warn : Level::Error, f.text);
    } catch (const Glib::Error& error) {
        ctx.text(Level::Error, error.what());
    } catch (const std::exception& error) {
        ctx.text(Level::Error, error.what());
    }
    ctx.finished->store(true);
    if (changed) {
        ctx.send({SyncMessage::LibraryChanged, Level::Info, {}, false});
    }
    ctx.send({SyncMessage::Finished, Level::Info, {}, complete});
}

}  // namespace

SyncWorker::SyncWorker(SyncTarget target, SyncMode mode, std::string music_dir, Listener listener) {
    Ctx ctx{cancel_, io_cancel_, finished_, alive_, std::move(listener)};
    launch_worker([ctx, target = std::move(target), mode = std::move(mode),
                   music_dir = std::move(music_dir)] { run(target, mode, music_dir, ctx); });
}

SyncWorker::~SyncWorker() {
    cancel();
}

void SyncWorker::cancel() {
    cancel_->store(true);
    g_cancellable_cancel(io_cancel_.get());
}

}  // namespace dp
