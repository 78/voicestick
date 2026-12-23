#pragma once

#include "voice_stick_coordinator.h"

#include <gtk/gtk.h>

#include <functional>
#include <string>

namespace voicestick {

class InputInjectorLinux : public InputInjector {
public:
    explicit InputInjectorLinux(GtkApplication* application);
    ~InputInjectorLinux() override;

    bool Paste(const std::string& text, bool press_enter) override;
    std::function<void(std::string)> on_paste_failed;

private:
    void CopyToClipboard(const std::string& text);
    void NotifyCopied();
    void FinishPaste();
    void EnsureX11Clipboard();
    void OfferX11Clipboard(const std::string& text);
    void HandleX11Events();
    void ReplySelectionRequest(void* event);
    bool InjectX11CtrlV();
    bool InjectX11Enter();
    void ScheduleX11Enter();
    void EnsurePortalKeyboard(std::function<void(bool)> done);
    void BeginPortalSession();
    void ShowPortalParentWindow();
    void HidePortalParentWindow();
    bool InjectPortalCtrlV(bool press_enter);
    bool InjectPortalEnter();
    void SchedulePortalEnter();
    void CancelPortalKeySequence();
    void ClosePortalSession();

    GtkApplication* application_ = nullptr;
    std::string pending_text_;
    bool pending_enter_ = false;
    guint paste_timeout_ = 0;
    guint enter_timeout_ = 0;
    guint portal_focus_timeout_ = 0;
    guint portal_key_timeout_ = 0;
    bool portal_ctrl_held_ = false;
    void* x11_display_ = nullptr;
    unsigned long x11_window_ = 0;
    unsigned long x11_atom_clipboard_ = 0;
    unsigned long x11_atom_targets_ = 0;
    unsigned long x11_atom_utf8_ = 0;
    unsigned long x11_atom_text_plain_utf8_ = 0;
    unsigned long x11_atom_text_plain_ = 0;
    guint x11_source_id_ = 0;
    std::string x11_clipboard_text_;
    void* portal_connection_ = nullptr;
    std::string portal_session_path_;
    guint portal_closed_sub_ = 0;
    bool portal_ready_ = false;
    bool portal_requesting_ = false;
    guint portal_generation_ = 0;
    std::function<void(bool)> portal_pending_;
    GtkWidget* portal_window_ = nullptr;
};

} // namespace voicestick
