// Dream Player — a GTK 4 (gtkmm) desktop frontend for the rs_dream_player
// core on Linux.
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <iostream>

#include "app/Application.hpp"

int main(int argc, char* argv[]) {
    try {
        int status = 0;
        bool restart = false;
        {
            auto app = dp::Application::create();
            status = app->run(argc, argv);
            if (app->exit_status() != 0) {
                status = app->exit_status();
            }
            restart = app->restart_requested();
        }
        if (restart && status == 0) {
            execv("/proc/self/exe", argv);
            std::perror("Dream Player restart");
            return EXIT_FAILURE;
        }
        return status;
    } catch (const Glib::Error& error) {
        std::cerr << "Dream Player: " << error.what() << '\n';
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Dream Player: %s\n", error.what());
    }
    return EXIT_FAILURE;
}
