#include "gtk4_app.h"
#include "log.h"
#include "version.h"

#include <adwaita.h>

int main(int argc, char** argv) {
    // Prefer X11/XWayland when DISPLAY is available so GNOME honors always-on-top,
    // non-activating input hints, click-through masks, and explicit overlay placement.
    if (!g_getenv("GDK_BACKEND")) {
        if (const char* display = g_getenv("DISPLAY"); display && display[0] != '\0') {
            g_setenv("GDK_BACKEND", "x11,wayland", FALSE);
        }
    }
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
