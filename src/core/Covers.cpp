#include "core/Covers.hpp"

#include <fmt/format.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <gdk/gdk.h>
#include <glibmm/bytes.h>

#include <algorithm>
#include <fstream>
#include <iterator>

#include "core/ffi.h"

namespace dp {

Covers& Covers::get() {
    static Covers c;
    return c;
}

Covers::~Covers() {
    stop();
}

void Covers::stop() {
    {
        std::lock_guard lock(mu_);
        stopping_ = true;
        jobs_.clear();
    }
    cv_.notify_one();
    if (worker_.joinable()) {
        worker_.join();
    }
    waiting_.clear();
    clear();
}

std::optional<Glib::RefPtr<Gdk::Texture>> Covers::Cache::lookup(const std::string& key) {
    const auto it = textures.find(key);
    if (it == textures.end()) {
        return std::nullopt;
    }
    const auto entry = std::find(order.begin(), order.end(), key);
    order.splice(order.end(), order, entry);
    return it->second;
}

void Covers::Cache::store(const std::string& key, const Glib::RefPtr<Gdk::Texture>& texture) {
    // a missing cover is cached too (null), so it isn't looked up again.
    if (lookup(key)) {
        textures.at(key) = texture;
        return;
    }
    order.push_back(key);
    try {
        textures.emplace(key, texture);
    } catch (...) {
        order.pop_back();
        throw;
    }
    while (order.size() > limit) {
        textures.erase(order.front());
        order.pop_front();
    }
}

void Covers::Cache::invalidate(const std::string& key, bool prefix) {
    order.remove_if([&](const std::string& entry) {
        const bool matches = prefix ? entry.starts_with(key) : entry == key;
        if (matches) {
            textures.erase(entry);
        }
        return matches;
    });
}

void Covers::Cache::clear() {
    textures.clear();
    order.clear();
}

static std::string core_bytes(int64_t id, const char* path) {
    uint8_t* ptr = nullptr;
    size_t len = 0;
    if (idx_get_track_cover(id, path, &ptr, &len) != 0 || !ptr) {
        return {};
    }
    auto free_bytes = [len](uint8_t* data) {
        idx_free_bytes(data, len);
    };
    const std::unique_ptr<uint8_t, decltype(free_bytes)> cover(ptr, free_bytes);
    return {reinterpret_cast<const char*>(cover.get()), len};
}

static Glib::RefPtr<Gdk::Texture> texture_of(const std::string& bytes) {
    if (bytes.empty()) {
        return {};
    }
    try {
        return Gdk::Texture::create_from_bytes(Glib::Bytes::create(bytes.data(), bytes.size()));
    } catch (const Glib::Error&) {
        return {};
    }
}

Glib::RefPtr<Gdk::Texture> Covers::track(int64_t id) {
    const std::string key = "t:" + std::to_string(id);
    if (auto cached = covers_.lookup(key)) {
        return *cached;
    }
    auto tex = texture_of(core_bytes(id, nullptr));
    covers_.store(key, tex);
    return tex;
}

Glib::RefPtr<Gdk::Texture> Covers::track_path(const std::string& path) {
    const std::string key = "p:" + path;
    if (auto cached = covers_.lookup(key)) {
        return *cached;
    }
    auto tex = texture_of(core_bytes(0, path.c_str()));
    covers_.store(key, tex);
    return tex;
}

Glib::RefPtr<Gdk::Texture> Covers::file(const std::string& path) {
    if (path.empty()) {
        return {};
    }
    const std::string key = "f:" + path;
    if (auto cached = covers_.lookup(key)) {
        return *cached;
    }
    Glib::RefPtr<Gdk::Texture> tex;
    try {
        tex = Gdk::Texture::create_from_filename(path);
    } catch (const Glib::Error&) {
    }
    covers_.store(key, tex);
    return tex;
}

std::string Covers::track_bytes(int64_t id) {
    return core_bytes(id, nullptr);
}

void Covers::thumb_track(int64_t id, int px, AliveRef alive, Callback cb) {
    const auto key = ::fmt::format("tt:{}@{}", id, px);
    request({key, id, {}, px, std::move(alive), std::move(cb)});
}

void Covers::thumb_file(const std::string& path, int px, AliveRef alive, Callback cb) {
    if (path.empty()) {
        return cb({});
    }
    const auto key = ::fmt::format("tf:{}@{}", path, px);
    request({key, 0, path, px, std::move(alive), std::move(cb)});
}

void Covers::request(Job job) {
    if (auto cached = thumbnails_.lookup(job.key)) {
        job.cb(*cached);
        return;
    }
    auto& w = waiting_[job.key];
    const bool queued = !w.empty();
    w.push_back(job);
    if (queued) {
        return;
    }
    {
        std::lock_guard lock(mu_);
        jobs_.push_front(std::move(job));  // the newest request first (what is on screen now)
        if (!worker_.joinable()) {
            worker_ = std::thread([this] { worker(); });
        }
    }
    cv_.notify_one();
}

/// decodes `bytes` and scales the picture so its shorter side is `side` px;
/// a memory texture (safe to build off the main thread).
static GdkTexture* decode_scaled(const std::string& bytes, int side) {
    if (bytes.empty()) {
        return nullptr;
    }
    GdkPixbufLoader* loader = gdk_pixbuf_loader_new();
    GdkTexture* out = nullptr;
    const auto* data = reinterpret_cast<const guchar*>(bytes.data());
    const bool written = gdk_pixbuf_loader_write(loader, data, bytes.size(), nullptr);
    const bool closed = gdk_pixbuf_loader_close(loader, nullptr);
    if (written && closed) {
        if (GdkPixbuf* pb = gdk_pixbuf_loader_get_pixbuf(loader)) {
            const int w = gdk_pixbuf_get_width(pb), h = gdk_pixbuf_get_height(pb);
            const double scale = std::min(1.0, static_cast<double>(side) / std::min(w, h));
            GdkPixbuf* scaled =
                scale < 1.0 ? gdk_pixbuf_scale_simple(pb, std::max(1, static_cast<int>(w * scale)),
                                                      std::max(1, static_cast<int>(h * scale)),
                                                      GDK_INTERP_BILINEAR)
                            : static_cast<GdkPixbuf*>(g_object_ref(pb));
            if (scaled) {
                GBytes* px = gdk_pixbuf_read_pixel_bytes(scaled);
                out = gdk_memory_texture_new(
                    gdk_pixbuf_get_width(scaled), gdk_pixbuf_get_height(scaled),
                    gdk_pixbuf_get_has_alpha(scaled) ? GDK_MEMORY_R8G8B8A8 : GDK_MEMORY_R8G8B8, px,
                    static_cast<gsize>(gdk_pixbuf_get_rowstride(scaled)));
                g_bytes_unref(px);
                g_object_unref(scaled);
            }
        }
    }
    g_object_unref(loader);
    return out;
}

void Covers::worker() {
    for (;;) {
        Job job;
        {
            std::unique_lock lock(mu_);
            cv_.wait(lock, [this] { return stopping_ || !jobs_.empty(); });
            if (stopping_) {
                return;
            }
            job = std::move(jobs_.front());
            jobs_.pop_front();
        }
        std::string bytes;
        if (job.id) {
            bytes = core_bytes(job.id, nullptr);
        } else {
            std::ifstream in(job.path, std::ios::binary);
            bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
        // twice the displayed size: sharp on HiDPI screens.
        auto unref_texture = [](GdkTexture* texture) {
            if (texture) {
                g_object_unref(texture);
            }
        };
        std::shared_ptr<GdkTexture> texture(decode_scaled(bytes, job.px * 2), unref_texture);
        post([this, key = std::move(job.key), texture = std::move(texture)] {
            Glib::RefPtr<Gdk::Texture> tex;
            if (texture) {
                tex = Glib::wrap(texture.get(), true);
            }
            thumbnails_.store(key, tex);
            auto it = waiting_.find(key);
            if (it == waiting_.end()) {
                return;
            }
            auto list = std::move(it->second);
            waiting_.erase(it);
            for (auto& j : list) {
                if (!j.alive.expired()) {
                    j.cb(tex);
                }
            }
        });
    }
}

void Covers::invalidate_track(int64_t id) {
    covers_.invalidate(::fmt::format("t:{}", id));
    thumbnails_.invalidate(::fmt::format("tt:{}@", id), true);
}

void Covers::clear() {
    covers_.clear();
    thumbnails_.clear();
}

}  // namespace dp
