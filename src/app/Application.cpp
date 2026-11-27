#include "app/Application.hpp"

#include <fcntl.h>
#include <fmt/format.h>
#include <glib-unix.h>
#include <gtkmm/box.h>
#include <gtkmm/button.h>
#include <gtkmm/label.h>
#include <gtkmm/window.h>
#include <sys/file.h>
#include <unistd.h>

#include <cerrno>
#include <csignal>
#include <exception>
#include <system_error>

#include "config.h"
#include "core/Core.hpp"
#include "core/Covers.hpp"
#include "core/Library.hpp"
#include "core/Mods.hpp"
#include "core/Player.hpp"
#include "i18n/I18n.hpp"
#include "theme/Theme.hpp"
#include "ui/MainWindow.hpp"
#include "util/Log.hpp"
#include "util/MainThread.hpp"
#include "util/Paths.hpp"
#include "util/Settings.hpp"

namespace dp {

void request_restart() {
    auto app = std::dynamic_pointer_cast<Application>(Gio::Application::get_default());
    if (app && app->window_) {
        app->window_->close_with_action([instance = app.get()] { instance->restart_ = true; });
    }
}

Glib::RefPtr<Application> Application::create() {
    return Glib::make_refptr_for_instance(new Application());
}

Application::Application() : Gtk::Application(DP_APP_ID, Gio::Application::Flags::DEFAULT_FLAGS) {}

Application::~Application() {
    g_clear_handle_id(&interrupt_source_, g_source_remove);
    g_clear_handle_id(&terminate_source_, g_source_remove);
    if (instance_lock_ >= 0) {
        ::close(instance_lock_);
    }
}

void Application::install_signal_handlers() {
    interrupt_source_ = g_unix_signal_add(
        SIGINT,
        [](gpointer data) -> gboolean {
            static_cast<Application*>(data)->stop_from_signal(SIGINT);
            return G_SOURCE_CONTINUE;
        },
        this);
    terminate_source_ = g_unix_signal_add(
        SIGTERM,
        [](gpointer data) -> gboolean {
            static_cast<Application*>(data)->stop_from_signal(SIGTERM);
            return G_SOURCE_CONTINUE;
        },
        this);
}

void Application::stop_from_signal(int signal) {
    restart_ = false;
    exit_status_ = 128 + signal;
    quit();
}

void Application::on_startup() {
    Gtk::Application::on_startup();
    install_signal_handlers();
    try {
        initialize();
    } catch (const Glib::Error& e) {
        startup_error_ = e.what();
    } catch (const std::exception& e) {
        startup_error_ = e.what();
    }
    if (!startup_error_.empty()) {
        exit_status_ = 1;
        Log::get().error("startup", startup_error_);
    }
}

void Application::initialize() {
    // GApplication forwards activation on the session bus. The file lock
    // also protects the library when another instance uses a different bus.
    const auto dir = paths::app_dir();
    std::filesystem::create_directories(dir);
    const auto lock_path = dir / "gtk.lock";
    instance_lock_ = ::open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (instance_lock_ < 0) {
        throw std::system_error(errno, std::generic_category(), lock_path.string());
    }
    if (flock(instance_lock_, LOCK_EX | LOCK_NB) < 0) {
        const int error = errno;
        ::close(instance_lock_);
        instance_lock_ = -1;
        if (error == EWOULDBLOCK) {
            exit_status_ = 1;
            Log::get().warn("startup",
                            fmt::format("Dream Player is already using {}", dir.string()));
            return;
        }
        throw std::system_error(error, std::generic_category(), lock_path.string());
    }

    paths::ensure_dirs();
    Settings::get().load(paths::settings_file());
    const auto res = paths::resource_dir();
    I18n::get().load(res / "lang", Settings::get().str(key::language, "auto"));
    Theme::register_fonts(res / "fonts");
    Theme::get().apply(res / "themes", Settings::get().str(key::theme, "dark"));

    core::Dirs dirs{dir, dir, dir,
                    Settings::get().str(key::music_dir, paths::default_music_dir().string())};
    const uint32_t status = core::init(dirs);
    if (status != 0) {
        startup_error_ =
            tr("app.core_init_failed", {core::status_text(core::Domain::Init, status)});
        if (auto detail = core::last_panic(); !detail.empty()) {
            startup_error_ = fmt::format("{}\n{}", startup_error_, detail);
        }
        return;
    }
    core_ok_ = true;
    Log::get().info("core", tr("app.core_ready", {DP_CORE_VERSION}));

    if (auto device = Settings::get().str(key::output_device); !device.empty()) {
        engine_set_output_device(device.c_str());
    }
    Library::get().reload();
    Player::get().start();
    Mods::get().start();
    if (Library::get().tracks().empty()) {
        Library::get().index_dir_async(dirs.music.string());
    }
}

void Application::show_fatal() {
    if (!fatal_window_) {
        fatal_window_ = std::make_unique<Gtk::Window>();
        fatal_window_->set_title("Dream Player");
        fatal_window_->set_default_size(420, -1);
        auto* box = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 12);
        box->set_margin(16);
        auto* message = Gtk::make_managed<Gtk::Label>(startup_error_);
        message->set_wrap(true);
        message->set_selectable(true);
        box->append(*message);
        auto* close_button = Gtk::make_managed<Gtk::Button>(tr("common.cancel"));
        close_button->signal_clicked().connect(sigc::mem_fun(*fatal_window_, &Gtk::Window::close));
        box->append(*close_button);
        fatal_window_->set_child(*box);
        add_window(*fatal_window_);
    }
    fatal_window_->present();
}

void Application::on_activate() {
    if (!startup_error_.empty()) {
        show_fatal();
        return;
    }
    if (!core_ok_) {
        quit();
        return;
    }
    if (!window_) {
        window_ = std::make_unique<ui::MainWindow>();
        add_window(*window_);
        mpris_.start([this] { window_->present(); }, [this] { window_->close(); });
    }
    window_->present();
}

void Application::on_shutdown() {
    mpris_.stop();
    stop_posting();
    if (core_ok_) {
        Player::get().stop_polling();
    }
    window_.reset();
    fatal_window_.reset();
    Covers::get().stop();
    join_workers();
    if (core_ok_) {
        mods_set_error_listener(nullptr);
        mods_stop_all();
        engine_stop();
    }
    Gtk::Application::on_shutdown();
    g_clear_handle_id(&interrupt_source_, g_source_remove);
    g_clear_handle_id(&terminate_source_, g_source_remove);
}

}  // namespace dp
