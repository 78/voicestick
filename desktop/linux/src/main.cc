#include "gtk4_app.h"
#include "log.h"
#include "version.h"

#include <adwaita.h>

int main(int argc, char** argv) {
    adw_init();
    auto* application = adw_application_new("me.voicestick.VoiceStick", G_APPLICATION_DEFAULT_FLAGS);
    voicestick::LogApp(std::string("VoiceStick ") + VOICESTICK_VERSION_STR + " starting");
    int status;
    bool restart;
    {
        voicestick::Gtk4App app(application);
        status = app.Run(argc, argv);
        restart = app.RestartRequested();
    }
    g_object_unref(application);
    if (restart) {
        auto* process = g_subprocess_new(G_SUBPROCESS_FLAGS_NONE, nullptr, voicestick::kInstalledAppPath, nullptr);
        if (!process) {
            voicestick::LogApp("Could not restart VoiceStick after the update");
            return 1;
        }
        g_object_unref(process);
    }
    return status;
}
