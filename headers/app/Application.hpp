// the GTK application: brings up settings, localization, the theme and the
// core, then the main window and the D-Bus (MPRIS) server.
#pragma once

#include <gtkmm/application.h>

#include <memory>

#include "dbus/Mpris.hpp"

namespace dp {

namespace ui {
class MainWindow;
}

/// quits (asking about unsaved changes first) and starts the app again.
void request_restart();

class Application : public Gtk::Application {
   public:
    static Glib::RefPtr<Application> create();
    ~Application() override;
    bool restart_requested() const { return restart_; }
    int exit_status() const { return exit_status_; }

   protected:
    Application();
    void on_startup() override;
    void on_activate() override;
    void on_shutdown() override;

   private:
    friend void request_restart();

    void initialize();
    void show_fatal();
    void install_signal_handlers();
    void stop_from_signal(int signal);
    bool core_ok_ = false;
    bool restart_ = false;
    int exit_status_ = 0;
    int instance_lock_ = -1;
    guint interrupt_source_ = 0;
    guint terminate_source_ = 0;
    std::string startup_error_;
    std::unique_ptr<ui::MainWindow> window_;
    std::unique_ptr<Gtk::Window> fatal_window_;
    Mpris mpris_;
};

}  // namespace dp
