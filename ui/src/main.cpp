#include <iostream>
#include <string>

#include "app_controller.h"
#include "base/event_loop.h"
#include "ui/application.h"

namespace ui = cutefish::ui;

int main(int argc, char** argv)
{
    bool demoMode = false;
    bool openDemoRooms = false;
    bool standalone = false;
    std::string configDir;
    std::string daemonSocket;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--demo") {
            demoMode = true;
        } else if (arg == "--open-demo-rooms") {
            openDemoRooms = true;
        } else if (arg == "--standalone") {
            standalone = true;
        } else if (arg == "--config-dir" && i + 1 < argc) {
            configDir = argv[++i];
        } else if (arg == "--daemon-socket" && i + 1 < argc) {
            daemonSocket = argv[++i];
        } else if (arg == "--help" || arg == "-h") {
            std::cout << "Usage: cutefish-kakao [--demo] [--open-demo-rooms] [--config-dir PATH] [--daemon-socket PATH] [--standalone]\n";
            return 0;
        }
    }

    ui::Application app(argc, argv, ui::Application::Platform::Wayland);
    app.setApplicationId("cutefish-kakao");

    cutefish_kakao::AppController controller(app, configDir, demoMode, openDemoRooms, daemonSocket, standalone);
    if (!controller.isValid()) {
        std::cerr << "[cutefish-kakao] Failed to initialize core engine.\n";
        return 1;
    }

    controller.start();
    return app.loop().run();
}
