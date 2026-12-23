#include "input_injector_linux.h"

#include "app_config.h"
#include "log.h"

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/extensions/XTest.h>
#include <X11/keysym.h>
#include <atspi/atspi.h>
#include <gdk/x11/gdkx.h>
#include <gio/gio.h>
#include <glib-unix.h>
#include <gtk/gtk.h>
#include <linux/input-event-codes.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace voicestick {

namespace {

constexpr const char* kPortalName = "org.freedesktop.portal.Desktop";
constexpr const char* kPortalPath = "/org/freedesktop/portal/desktop";
constexpr const char* kRemoteDesktop = "org.freedesktop.portal.RemoteDesktop";
constexpr guint32 kDeviceKeyboard = 1;
constexpr guint32 kDevicePointer = 2;
constexpr guint32 kPersistUntilRevoked = 2;
constexpr guint kClipboardSettleMs = 50;
constexpr guint kPortalFocusMs = 180;
constexpr guint kPortalKeyStepMs = 20;
constexpr guint kEnterAfterPasteMs = 120;

bool IsWaylandSession() {
    if (const char* wd = g_getenv("WAYLAND_DISPLAY"); wd && wd[0] != '\0') return true;
    if (const char* st = g_getenv("XDG_SESSION_TYPE"); st && std::string_view(st) == "wayland") return true;
    return false;
}

bool NeedsManualX11ClipboardBridge() {
    if (!IsWaylandSession()) return false;
    GdkDisplay* display = gdk_display_get_default();
    if (!display) return true;
    G_GNUC_BEGIN_IGNORE_DEPRECATIONS
    const bool is_x11 = GDK_IS_X11_DISPLAY(display);
    G_GNUC_END_IGNORE_DEPRECATIONS
    return !is_x11;
}

struct AtspiBudget {
    int remaining_nodes = 400;
    std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(100);

    bool Expired() const {
        return remaining_nodes <= 0 || std::chrono::steady_clock::now() >= deadline;
    }
};

AtspiAccessible* FindFocusedInSubtree(AtspiAccessible* node, int depth, AtspiBudget& budget) {
    if (!node || depth > 12 || budget.Expired()) return nullptr;
    --budget.remaining_nodes;
    AtspiStateSet* states = atspi_accessible_get_state_set(node);
    const bool focused = states && atspi_state_set_contains(states, ATSPI_STATE_FOCUSED);
    if (states) g_object_unref(states);
    if (focused) {
        g_object_ref(node);
        return node;
    }
    const int count = atspi_accessible_get_child_count(node, nullptr);
    for (int i = 0; i < count && !budget.Expired(); ++i) {
        AtspiAccessible* child = atspi_accessible_get_child_at_index(node, i, nullptr);
        if (!child) continue;
        AtspiAccessible* found = FindFocusedInSubtree(child, depth + 1, budget);
        g_object_unref(child);
        if (found) return found;
    }
    return nullptr;
}

AtspiAccessible* FindFocused(AtspiAccessible* desktop) {
    if (!desktop) return nullptr;
    const guint self_pid = static_cast<guint>(getpid());
    AtspiBudget budget;
    const int app_count = atspi_accessible_get_child_count(desktop, nullptr);
    for (int a = 0; a < app_count && !budget.Expired(); ++a) {
        AtspiAccessible* app = atspi_accessible_get_child_at_index(desktop, a, nullptr);
        if (!app) continue;
        // Never query our own GTK process synchronously over AT-SPI D-Bus,
        // which would self-deadlock the GLib main loop.
        GError* pid_err = nullptr;
        const guint pid = atspi_accessible_get_process_id(app, &pid_err);
        if (pid_err) g_error_free(pid_err);
        if (pid == self_pid) {
            g_object_unref(app);
            continue;
        }
        const int win_count = atspi_accessible_get_child_count(app, nullptr);
        for (int w = 0; w < win_count && !budget.Expired(); ++w) {
            AtspiAccessible* win = atspi_accessible_get_child_at_index(app, w, nullptr);
            if (!win) continue;
            AtspiStateSet* states = atspi_accessible_get_state_set(win);
            const bool active = states && atspi_state_set_contains(states, ATSPI_STATE_ACTIVE);
            if (states) g_object_unref(states);
            if (active) {
                AtspiAccessible* found = FindFocusedInSubtree(win, 0, budget);
                g_object_unref(win);
                g_object_unref(app);
                return found;
            }
            g_object_unref(win);
        }
        g_object_unref(app);
    }
    return nullptr;
}

AtspiAccessible* FindEditable(AtspiAccessible* node) {
    AtspiAccessible* current = node;
    while (current) {
        AtspiEditableText* editable = atspi_accessible_get_editable_text_iface(current);
        if (editable) {
            g_object_unref(editable);
            if (current != node) g_object_ref(current);
            return current;
        }
        AtspiAccessible* parent = atspi_accessible_get_parent(current, nullptr);
        if (current != node) g_object_unref(current);
        current = parent;
    }
    return nullptr;
}

bool InsertAt(AtspiAccessible* node, const std::string& text) {
    AtspiEditableText* editable = atspi_accessible_get_editable_text_iface(node);
    AtspiText* iface = atspi_accessible_get_text_iface(node);
    bool ok = false;
    if (editable && iface) {
        gint caret = atspi_text_get_caret_offset(iface, nullptr);
        if (caret < 0) caret = 0;
        ok = atspi_editable_text_insert_text(editable, caret, text.c_str(),
                                             static_cast<gint>(text.size()), nullptr);
    }
    if (iface) g_object_unref(iface);
    if (editable) g_object_unref(editable);
    return ok;
}

bool InsertWithAtspi(const std::string& text) {
    static bool atspi_initialized = false;
    if (!atspi_initialized) {
        atspi_init();
        atspi_initialized = true;
    }
    AtspiAccessible* desktop = atspi_get_desktop(0);
    if (!desktop) return false;
    AtspiAccessible* focused = FindFocused(desktop);
    g_object_unref(desktop);
    if (!focused) return false;
    AtspiAccessible* editable = FindEditable(focused);
    bool ok = false;
    if (editable) {
        ok = InsertAt(editable, text);
        if (editable != focused) g_object_unref(editable);
    }
    g_object_unref(focused);
    return ok;
}

std::string SenderToken(GDBusConnection* connection) {
    const char* unique = g_dbus_connection_get_unique_name(connection);
    std::string token = unique ? unique : "";
    // Portal request/session paths use the unique name with the leading ':'
    // removed, not replaced. ":1.79" becomes "1_79".
    if (!token.empty() && token.front() == ':') token.erase(token.begin());
    for (char& ch : token) {
        if (ch == '.') ch = '_';
    }
    return token;
}

std::string RandomToken() {
    char buf[48] = {};
    std::snprintf(buf, sizeof(buf), "vs%" G_GUINT64_FORMAT,
                  static_cast<guint64>(g_get_monotonic_time()) ^ g_random_int());
    return buf;
}

std::string RequestPath(GDBusConnection* connection, const std::string& token) {
    return "/org/freedesktop/portal/desktop/request/" + SenderToken(connection) + "/" + token;
}

std::string SessionPath(GDBusConnection* connection, const std::string& token) {
    return "/org/freedesktop/portal/desktop/session/" + SenderToken(connection) + "/" + token;
}

std::filesystem::path RestoreTokenPath() {
    return AppConfig::ConfigDirectory() / "remote-desktop.token";
}

std::string LoadRestoreToken() {
    std::ifstream in(RestoreTokenPath());
    std::string token;
    if (in) std::getline(in, token);
    return token;
}

void SaveRestoreToken(const std::string& token) {
    std::error_code error;
    std::filesystem::create_directories(RestoreTokenPath().parent_path(), error);
    std::ofstream out(RestoreTokenPath(), std::ios::trunc);
    if (out) out << token;
}

struct PortalWait {
    GDBusConnection* connection = nullptr;
    std::string request_path;
    guint sub = 0;
    int refs = 2;
    bool finished = false;
    std::function<void(guint32, GVariant*)> done;

    void Subscribe(const std::string& path) {
        if (sub) {
            g_dbus_connection_signal_unsubscribe(connection, sub);
            sub = 0;
        }
        request_path = path;
        sub = g_dbus_connection_signal_subscribe(
            connection, kPortalName, "org.freedesktop.portal.Request", "Response",
            request_path.c_str(), nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
            [](GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*,
               GVariant* parameters, gpointer data) {
                auto* wait = static_cast<PortalWait*>(data);
                guint32 response = 2;
                GVariant* results = nullptr;
                g_variant_get(parameters, "(u@a{sv})", &response, &results);
                wait->Complete(response, results);
                if (results) g_variant_unref(results);
                wait->Release();
            },
            this, nullptr);
    }

    void Complete(guint32 response, GVariant* results) {
        if (finished) return;
        finished = true;
        auto callback = std::move(done);
        if (sub) {
            g_dbus_connection_signal_unsubscribe(connection, sub);
            sub = 0;
        }
        if (callback) callback(response, results);
    }

    void Release() {
        if (--refs <= 0) delete this;
    }
};

void PortalCall(GDBusConnection* connection,
                const char* iface,
                const char* method,
                GVariant* args,
                const std::string& handle_token,
                std::function<void(guint32, GVariant*)> done) {
    auto* wait = new PortalWait{};
    wait->connection = connection;
    wait->done = std::move(done);
    wait->Subscribe(RequestPath(connection, handle_token));

    g_dbus_connection_call(
        connection, kPortalName, kPortalPath, iface, method, args,
        G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, 120000, nullptr,
        [](GObject* source, GAsyncResult* result, gpointer data) {
            auto* wait = static_cast<PortalWait*>(data);
            GError* error = nullptr;
            auto* reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
            if (error) {
                LogApp(std::string("RemoteDesktop portal call failed: ") + error->message);
                g_error_free(error);
                wait->Complete(2, nullptr);
                wait->Release();
            } else if (reply) {
                const gchar* handle = nullptr;
                g_variant_get(reply, "(&o)", &handle);
                if (!wait->finished && handle && wait->request_path != handle) {
                    LogApp(std::string("RemoteDesktop request handle is ") + handle);
                    wait->Subscribe(handle);
                }
                g_variant_unref(reply);
            }
            wait->Release();
        },
        wait);
}

void PortalKeycodeAsync(GDBusConnection* connection, const std::string& session, gint32 keycode, bool press) {
    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE("a{sv}"));
    g_dbus_connection_call(
        connection, kPortalName, kPortalPath, kRemoteDesktop, "NotifyKeyboardKeycode",
        g_variant_new("(oa{sv}iu)", session.c_str(), &options, keycode, press ? 1u : 0u),
        nullptr, G_DBUS_CALL_FLAGS_NONE, 2000, nullptr,
        [](GObject* source, GAsyncResult* result, gpointer) {
            GError* error = nullptr;
            auto* reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
            if (error) {
                LogApp(std::string("RemoteDesktop key inject failed: ") + error->message);
                g_error_free(error);
            }
            if (reply) g_variant_unref(reply);
        },
        nullptr);
}

struct X11EventSource {
    GSource source;
    GPollFD poll_fd;
    Display* display;
    std::function<void()>* dispatch_fn;
};

gboolean X11SourcePrepare(GSource* base, gint* timeout) {
    auto* src = reinterpret_cast<X11EventSource*>(base);
    *timeout = -1;
    return src->display && XPending(src->display) > 0 ? TRUE : FALSE;
}

gboolean X11SourceCheck(GSource* base) {
    auto* src = reinterpret_cast<X11EventSource*>(base);
    if (!src->display) return FALSE;
    return (XPending(src->display) > 0 || (src->poll_fd.revents & G_IO_IN) != 0) ? TRUE : FALSE;
}

gboolean X11SourceDispatch(GSource* base, GSourceFunc, gpointer) {
    auto* src = reinterpret_cast<X11EventSource*>(base);
    if (src->dispatch_fn && *src->dispatch_fn) (*src->dispatch_fn)();
    return G_SOURCE_CONTINUE;
}

void X11SourceFinalize(GSource* base) {
    auto* src = reinterpret_cast<X11EventSource*>(base);
    delete src->dispatch_fn;
    src->dispatch_fn = nullptr;
}

GSourceFuncs kX11SourceFuncs = {
    X11SourcePrepare,
    X11SourceCheck,
    X11SourceDispatch,
    X11SourceFinalize,
    nullptr,
    nullptr,
};

} // namespace

InputInjectorLinux::InputInjectorLinux(GtkApplication* application) : application_(application) {
    if (NeedsManualX11ClipboardBridge()) {
        EnsureX11Clipboard();
    }
}

InputInjectorLinux::~InputInjectorLinux() {
    if (paste_timeout_) g_source_remove(paste_timeout_);
    if (enter_timeout_) g_source_remove(enter_timeout_);
    if (portal_focus_timeout_) g_source_remove(portal_focus_timeout_);
    CancelPortalKeySequence();
    if (x11_source_id_) g_source_remove(x11_source_id_);
    HidePortalParentWindow();
    ClosePortalSession();
    auto* display = static_cast<Display*>(x11_display_);
    if (display && x11_window_) XDestroyWindow(display, x11_window_);
    if (display) XCloseDisplay(display);
}

void InputInjectorLinux::EnsureX11Clipboard() {
    if (x11_display_) return;
    Display* display = XOpenDisplay(nullptr);
    if (!display) return;
    x11_display_ = display;
    x11_atom_clipboard_ = XInternAtom(display, "CLIPBOARD", False);
    x11_atom_targets_ = XInternAtom(display, "TARGETS", False);
    x11_atom_utf8_ = XInternAtom(display, "UTF8_STRING", False);
    x11_atom_text_plain_utf8_ = XInternAtom(display, "text/plain;charset=utf-8", False);
    x11_atom_text_plain_ = XInternAtom(display, "text/plain", False);
    if (IsWaylandSession()) {
        XSetWindowAttributes attrs{};
        attrs.override_redirect = True;
        attrs.event_mask = PropertyChangeMask;
        x11_window_ = XCreateWindow(display, DefaultRootWindow(display), -32, -32, 1, 1, 0,
                                    CopyFromParent, InputOutput, CopyFromParent,
                                    CWOverrideRedirect | CWEventMask, &attrs);
        auto* raw = g_source_new(&kX11SourceFuncs, sizeof(X11EventSource));
        auto* src = reinterpret_cast<X11EventSource*>(raw);
        src->display = display;
        src->dispatch_fn = new std::function<void()>([this] { HandleX11Events(); });
        src->poll_fd.fd = ConnectionNumber(display);
        src->poll_fd.events = G_IO_IN;
        src->poll_fd.revents = 0;
        g_source_add_poll(raw, &src->poll_fd);
        x11_source_id_ = g_source_attach(raw, nullptr);
        g_source_unref(raw);
    }
}

void InputInjectorLinux::OfferX11Clipboard(const std::string& text) {
    EnsureX11Clipboard();
    auto* display = static_cast<Display*>(x11_display_);
    if (!display || !x11_window_ || !x11_atom_clipboard_) return;
    x11_clipboard_text_ = text;
    XSetSelectionOwner(display, static_cast<Atom>(x11_atom_clipboard_), x11_window_, CurrentTime);
    XFlush(display);
    HandleX11Events();
}

void InputInjectorLinux::HandleX11Events() {
    auto* display = static_cast<Display*>(x11_display_);
    if (!display) return;
    while (XPending(display)) {
        XEvent event;
        XNextEvent(display, &event);
        if (event.type == SelectionRequest) ReplySelectionRequest(&event);
    }
}

void InputInjectorLinux::ReplySelectionRequest(void* raw_event) {
    auto* display = static_cast<Display*>(x11_display_);
    auto* event = static_cast<XEvent*>(raw_event);
    if (!display || !event) return;
    const XSelectionRequestEvent& request = event->xselectionrequest;
    const Atom targets = static_cast<Atom>(x11_atom_targets_);
    const Atom utf8 = static_cast<Atom>(x11_atom_utf8_);
    const Atom text_plain_utf8 = static_cast<Atom>(x11_atom_text_plain_utf8_);
    const Atom text_plain = static_cast<Atom>(x11_atom_text_plain_);
    const Atom prop = request.property != None ? request.property : request.target;
    XEvent reply{};
    reply.xselection.type = SelectionNotify;
    reply.xselection.display = request.display;
    reply.xselection.requestor = request.requestor;
    reply.xselection.selection = request.selection;
    reply.xselection.target = request.target;
    reply.xselection.property = prop;
    reply.xselection.time = request.time;
    if (request.target == targets) {
        const Atom offered[] = {targets, utf8, XA_STRING, text_plain_utf8, text_plain};
        XChangeProperty(display, request.requestor, prop, XA_ATOM, 32,
                        PropModeReplace, reinterpret_cast<const unsigned char*>(offered),
                        static_cast<int>(std::size(offered)));
    } else if (request.target == utf8 || request.target == XA_STRING ||
               request.target == text_plain_utf8 || request.target == text_plain) {
        XChangeProperty(display, request.requestor, prop, request.target, 8,
                        PropModeReplace,
                        reinterpret_cast<const unsigned char*>(x11_clipboard_text_.data()),
                        static_cast<int>(x11_clipboard_text_.size()));
    } else {
        reply.xselection.property = None;
    }
    XSendEvent(display, request.requestor, False, NoEventMask, &reply);
    XFlush(display);
}

void InputInjectorLinux::CopyToClipboard(const std::string& text) {
    if (NeedsManualX11ClipboardBridge()) {
        OfferX11Clipboard(text);
    }
    auto* display = gdk_display_get_default();
    if (!display) return;
    auto* clipboard = gdk_display_get_clipboard(display);
    gdk_clipboard_set_text(clipboard, text.c_str());
}

bool InputInjectorLinux::InjectX11CtrlV() {
    EnsureX11Clipboard();
    auto* display = static_cast<Display*>(x11_display_);
    if (!display) return false;
    int event_base = 0, error_base = 0, major = 0, minor = 0;
    if (!XTestQueryExtension(display, &event_base, &error_base, &major, &minor)) {
        return false;
    }
    const KeyCode ctrl = XKeysymToKeycode(display, XK_Control_L);
    const KeyCode v = XKeysymToKeycode(display, XK_v);
    if (ctrl == 0 || v == 0) return false;
    XTestFakeKeyEvent(display, ctrl, True, 0);
    XTestFakeKeyEvent(display, v, True, 15);
    XTestFakeKeyEvent(display, v, False, 30);
    XTestFakeKeyEvent(display, ctrl, False, 45);
    XFlush(display);
    return true;
}

bool InputInjectorLinux::InjectX11Enter() {
    auto* display = static_cast<Display*>(x11_display_);
    if (!display) return false;
    int event_base = 0, error_base = 0, major = 0, minor = 0;
    if (!XTestQueryExtension(display, &event_base, &error_base, &major, &minor)) {
        return false;
    }
    const KeyCode ret = XKeysymToKeycode(display, XK_Return);
    if (ret == 0) return false;
    XTestFakeKeyEvent(display, ret, True, CurrentTime);
    XTestFakeKeyEvent(display, ret, False, CurrentTime);
    XFlush(display);
    return true;
}

void InputInjectorLinux::ScheduleX11Enter() {
    if (enter_timeout_) g_source_remove(enter_timeout_);
    enter_timeout_ = g_timeout_add(kEnterAfterPasteMs, [](gpointer data) -> gboolean {
        auto* self = static_cast<InputInjectorLinux*>(data);
        self->enter_timeout_ = 0;
        if (self->InjectX11Enter()) {
            LogApp("XTest Enter sent");
        } else {
            LogApp("XTest Enter failed");
        }
        return G_SOURCE_REMOVE;
    }, this);
}

void InputInjectorLinux::NotifyCopied() {
    if (!application_) return;
    auto* notification = g_notification_new("VoiceStick");
    g_notification_set_body(notification, "Text copied. Press Ctrl+V to paste.");
    g_application_send_notification(G_APPLICATION(application_), "voicestick-copied", notification);
    g_object_unref(notification);
}

void InputInjectorLinux::ClosePortalSession() {
    CancelPortalKeySequence();
    if (portal_focus_timeout_) {
        g_source_remove(portal_focus_timeout_);
        portal_focus_timeout_ = 0;
    }
    auto* connection = static_cast<GDBusConnection*>(portal_connection_);
    if (portal_closed_sub_ && connection) {
        g_dbus_connection_signal_unsubscribe(connection, portal_closed_sub_);
        portal_closed_sub_ = 0;
    }
    if (connection && !portal_session_path_.empty()) {
        g_dbus_connection_call(connection, kPortalName, portal_session_path_.c_str(),
                               "org.freedesktop.portal.Session", "Close", nullptr,
                               nullptr, G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, nullptr, nullptr);
    }
    portal_session_path_.clear();
    portal_ready_ = false;
    portal_requesting_ = false;
    if (portal_connection_) {
        g_object_unref(static_cast<GDBusConnection*>(portal_connection_));
        portal_connection_ = nullptr;
    }
}

void InputInjectorLinux::HidePortalParentWindow() {
    if (!portal_window_) return;
    gtk_window_destroy(GTK_WINDOW(portal_window_));
    portal_window_ = nullptr;
}

void InputInjectorLinux::ShowPortalParentWindow() {
    if (portal_window_) return;
    portal_window_ = gtk_application_window_new(application_);
    gtk_window_set_title(GTK_WINDOW(portal_window_), "VoiceStick");
    gtk_window_set_default_size(GTK_WINDOW(portal_window_), 480, 240);
    gtk_window_set_resizable(GTK_WINDOW(portal_window_), FALSE);

    auto* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_widget_set_margin_top(box, 20);
    gtk_widget_set_margin_bottom(box, 20);
    gtk_widget_set_margin_start(box, 20);
    gtk_widget_set_margin_end(box, 20);

    auto* hint = gtk_label_new(
        "识别结果已复制。GNOME 马上会弹出远程控制授权框，请打开「允许远程交互」并允许。");
    gtk_label_set_wrap(GTK_LABEL(hint), TRUE);
    gtk_widget_set_halign(hint, GTK_ALIGN_START);
    gtk_box_append(GTK_BOX(box), hint);

    auto* text = gtk_label_new(pending_text_.c_str());
    gtk_label_set_wrap(GTK_LABEL(text), TRUE);
    gtk_label_set_selectable(GTK_LABEL(text), TRUE);
    gtk_widget_set_halign(text, GTK_ALIGN_START);
    gtk_box_append(GTK_BOX(box), text);

    auto* allow = gtk_button_new_with_label("没看到系统授权框，重新请求");
    gtk_widget_add_css_class(allow, "suggested-action");
    gtk_box_append(GTK_BOX(box), allow);
    g_signal_connect(allow, "clicked", reinterpret_cast<GCallback>(+[](GtkButton*, gpointer data) {
        auto* self = static_cast<InputInjectorLinux*>(data);
        auto pending = std::move(self->portal_pending_);
        self->ClosePortalSession();
        self->portal_requesting_ = true;
        self->portal_pending_ = std::move(pending);
        self->BeginPortalSession();
    }), this);

    auto* later = gtk_button_new_with_label("关闭，我自己按 Ctrl+V");
    gtk_box_append(GTK_BOX(box), later);
    g_signal_connect(later, "clicked", reinterpret_cast<GCallback>(+[](GtkButton*, gpointer data) {
        auto* self = static_cast<InputInjectorLinux*>(data);
        self->portal_requesting_ = false;
        auto callback = std::move(self->portal_pending_);
        self->HidePortalParentWindow();
        if (callback) callback(false);
    }), this);

    g_signal_connect(portal_window_, "close-request",
        reinterpret_cast<GCallback>(+[](GtkWindow*, gpointer data) -> gboolean {
            auto* self = static_cast<InputInjectorLinux*>(data);
            self->portal_window_ = nullptr;
            if (self->portal_requesting_ && !self->portal_ready_) {
                self->ClosePortalSession();
                self->portal_requesting_ = false;
                auto callback = std::move(self->portal_pending_);
                if (callback) callback(false);
            }
            return FALSE;
        }), this);

    gtk_window_set_child(GTK_WINDOW(portal_window_), box);
    gtk_window_present(GTK_WINDOW(portal_window_));
    BeginPortalSession();
}

void InputInjectorLinux::BeginPortalSession() {
    GError* error = nullptr;
    auto* connection = static_cast<GDBusConnection*>(portal_connection_);
    if (!connection) {
        connection = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &error);
        if (!connection) {
            if (error) {
                LogApp(std::string("No session bus for RemoteDesktop portal: ") + error->message);
                g_error_free(error);
            }
            portal_requesting_ = false;
            auto callback = std::move(portal_pending_);
            HidePortalParentWindow();
            if (callback) callback(false);
            return;
        }
        portal_connection_ = connection;
    }

    const guint generation = ++portal_generation_;
    const auto finish = [this, generation](bool ok) {
        if (generation != portal_generation_) return;
        portal_requesting_ = false;
        HidePortalParentWindow();
        auto callback = std::move(portal_pending_);
        if (callback) callback(ok);
    };

    const auto session_token = RandomToken();
    const auto create_token = RandomToken();
    portal_session_path_ = SessionPath(connection, session_token);
    LogApp("RemoteDesktop CreateSession " + portal_session_path_);

    GVariantBuilder create_opts;
    g_variant_builder_init(&create_opts, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&create_opts, "{sv}", "handle_token", g_variant_new_string(create_token.c_str()));
    g_variant_builder_add(&create_opts, "{sv}", "session_handle_token",
                          g_variant_new_string(session_token.c_str()));
    PortalCall(connection, kRemoteDesktop, "CreateSession", g_variant_new("(a{sv})", &create_opts), create_token,
        [this, connection, finish](guint32 response, GVariant* results) {
            if (response != 0) {
                LogApp("RemoteDesktop CreateSession denied");
                portal_session_path_.clear();
                finish(false);
                return;
            }
            const gchar* session = nullptr;
            if (results && g_variant_lookup(results, "session_handle", "&s", &session) && session) {
                portal_session_path_ = session;
            }
            LogApp("RemoteDesktop SelectDevices keyboard+pointer");
            const auto select_token = RandomToken();
            GVariantBuilder select_opts;
            g_variant_builder_init(&select_opts, G_VARIANT_TYPE("a{sv}"));
            g_variant_builder_add(&select_opts, "{sv}", "handle_token",
                                  g_variant_new_string(select_token.c_str()));
            g_variant_builder_add(&select_opts, "{sv}", "types",
                                  g_variant_new_uint32(kDeviceKeyboard | kDevicePointer));
            g_variant_builder_add(&select_opts, "{sv}", "persist_mode",
                                  g_variant_new_uint32(kPersistUntilRevoked));
            if (const auto restore = LoadRestoreToken(); !restore.empty()) {
                g_variant_builder_add(&select_opts, "{sv}", "restore_token",
                                      g_variant_new_string(restore.c_str()));
            }
            PortalCall(connection, kRemoteDesktop, "SelectDevices",
                       g_variant_new("(oa{sv})", portal_session_path_.c_str(), &select_opts),
                       select_token,
                [this, connection, finish](guint32 response, GVariant*) {
                    if (response != 0) {
                        LogApp("RemoteDesktop SelectDevices denied");
                        ClosePortalSession();
                        finish(false);
                        return;
                    }
                    LogApp("RemoteDesktop Start; waiting for GNOME dialog");
                    const auto start_token = RandomToken();
                    GVariantBuilder start_opts;
                    g_variant_builder_init(&start_opts, G_VARIANT_TYPE("a{sv}"));
                    g_variant_builder_add(&start_opts, "{sv}", "handle_token",
                                          g_variant_new_string(start_token.c_str()));
                    PortalCall(connection, kRemoteDesktop, "Start",
                               g_variant_new("(osa{sv})", portal_session_path_.c_str(), "",
                                             &start_opts),
                               start_token,
                        [this, connection, finish](guint32 response, GVariant* results) {
                            if (response != 0) {
                                LogApp("RemoteDesktop Start denied; stay with Ctrl+V");
                                ClosePortalSession();
                                finish(false);
                                return;
                            }
                            const gchar* restore = nullptr;
                            if (results && g_variant_lookup(results, "restore_token", "&s", &restore) && restore) {
                                SaveRestoreToken(restore);
                            }
                            portal_ready_ = true;
                            portal_closed_sub_ = g_dbus_connection_signal_subscribe(
                                connection, kPortalName, "org.freedesktop.portal.Session", "Closed",
                                portal_session_path_.c_str(), nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
                                [](GDBusConnection*, const gchar*, const gchar*, const gchar*,
                                   const gchar*, GVariant*, gpointer data) {
                                    auto* self = static_cast<InputInjectorLinux*>(data);
                                    LogApp("RemoteDesktop session closed");
                                    self->portal_ready_ = false;
                                    self->portal_session_path_.clear();
                                    self->portal_closed_sub_ = 0;
                                },
                                this, nullptr);
                            LogApp("RemoteDesktop keyboard share granted");
                            finish(true);
                        });
                });
        });
}

void InputInjectorLinux::EnsurePortalKeyboard(std::function<void(bool)> done) {
    if (portal_ready_ && !portal_session_path_.empty()) {
        done(true);
        return;
    }
    if (portal_requesting_) {
        portal_pending_ = std::move(done);
        return;
    }
    portal_requesting_ = true;
    portal_pending_ = std::move(done);
    ShowPortalParentWindow();
}

void InputInjectorLinux::CancelPortalKeySequence() {
    if (portal_key_timeout_) {
        g_source_remove(portal_key_timeout_);
        portal_key_timeout_ = 0;
    }
    if (portal_ctrl_held_) {
        portal_ctrl_held_ = false;
        auto* connection = static_cast<GDBusConnection*>(portal_connection_);
        if (connection && !portal_session_path_.empty()) {
            PortalKeycodeAsync(connection, portal_session_path_, KEY_LEFTCTRL, false);
        }
    }
}

bool InputInjectorLinux::InjectPortalCtrlV(bool press_enter) {
    auto* connection = static_cast<GDBusConnection*>(portal_connection_);
    if (!connection || portal_session_path_.empty()) return false;
    CancelPortalKeySequence();

    struct KeyStep {
        gint32 keycode;
        bool press;
    };
    struct KeySequence {
        InputInjectorLinux* self;
        std::vector<KeyStep> steps;
        std::size_t index = 0;
        bool press_enter = false;
    };

    portal_ctrl_held_ = true;
    PortalKeycodeAsync(connection, portal_session_path_, KEY_LEFTCTRL, true);

    auto* seq = new KeySequence{
        this,
        {
            {KEY_V, true},
            {KEY_V, false},
            {KEY_LEFTCTRL, false},
        },
        0,
        press_enter,
    };

    portal_key_timeout_ = g_timeout_add_full(
        G_PRIORITY_DEFAULT, kPortalKeyStepMs,
        [](gpointer data) -> gboolean {
            auto* s = static_cast<KeySequence*>(data);
            auto* self = s->self;
            auto* conn = static_cast<GDBusConnection*>(self->portal_connection_);
            if (!conn || self->portal_session_path_.empty() || s->index >= s->steps.size()) {
                self->portal_key_timeout_ = 0;
                self->portal_ctrl_held_ = false;
                return G_SOURCE_REMOVE;
            }
            const KeyStep step = s->steps[s->index++];
            if (step.keycode == KEY_LEFTCTRL) {
                self->portal_ctrl_held_ = step.press;
            }
            PortalKeycodeAsync(conn, self->portal_session_path_, step.keycode, step.press);
            if (s->index < s->steps.size()) {
                return G_SOURCE_CONTINUE;
            }
            self->portal_key_timeout_ = 0;
            if (s->press_enter) {
                self->SchedulePortalEnter();
            }
            return G_SOURCE_REMOVE;
        },
        seq,
        [](gpointer data) { delete static_cast<KeySequence*>(data); });
    return true;
}

bool InputInjectorLinux::InjectPortalEnter() {
    auto* connection = static_cast<GDBusConnection*>(portal_connection_);
    if (!connection || portal_session_path_.empty()) return false;
    CancelPortalKeySequence();
    PortalKeycodeAsync(connection, portal_session_path_, KEY_ENTER, true);
    portal_key_timeout_ = g_timeout_add(kPortalKeyStepMs, [](gpointer data) -> gboolean {
        auto* self = static_cast<InputInjectorLinux*>(data);
        self->portal_key_timeout_ = 0;
        auto* conn = static_cast<GDBusConnection*>(self->portal_connection_);
        if (conn && !self->portal_session_path_.empty()) {
            PortalKeycodeAsync(conn, self->portal_session_path_, KEY_ENTER, false);
        }
        return G_SOURCE_REMOVE;
    }, this);
    return true;
}

void InputInjectorLinux::SchedulePortalEnter() {
    if (enter_timeout_) g_source_remove(enter_timeout_);
    enter_timeout_ = g_timeout_add(kEnterAfterPasteMs, [](gpointer data) -> gboolean {
        auto* self = static_cast<InputInjectorLinux*>(data);
        self->enter_timeout_ = 0;
        if (self->InjectPortalEnter()) {
            LogApp("RemoteDesktop Enter sent");
        } else {
            LogApp("RemoteDesktop Enter failed");
        }
        return G_SOURCE_REMOVE;
    }, this);
}

bool InputInjectorLinux::Paste(const std::string& text, bool press_enter) {
    pending_text_ = text;
    pending_enter_ = press_enter;
    CopyToClipboard(text);
    if (enter_timeout_) {
        g_source_remove(enter_timeout_);
        enter_timeout_ = 0;
    }
    if (portal_focus_timeout_) {
        g_source_remove(portal_focus_timeout_);
        portal_focus_timeout_ = 0;
    }
    CancelPortalKeySequence();
    if (paste_timeout_) {
        g_source_remove(paste_timeout_);
        paste_timeout_ = 0;
    }
    paste_timeout_ = g_timeout_add(kClipboardSettleMs, [](gpointer data) -> gboolean {
        auto* self = static_cast<InputInjectorLinux*>(data);
        self->paste_timeout_ = 0;
        self->FinishPaste();
        return G_SOURCE_REMOVE;
    }, this);
    return true;
}

void InputInjectorLinux::FinishPaste() {
    if (!IsWaylandSession()) {
        if (InjectX11CtrlV()) {
            LogApp("Pasted through X11 XTest");
            if (pending_enter_) ScheduleX11Enter();
            return;
        }
    } else if (portal_ready_ && !portal_session_path_.empty()) {
        if (InjectPortalCtrlV(pending_enter_)) {
            LogApp("Pasted through RemoteDesktop portal");
            return;
        }
    }
    EnsurePortalKeyboard([this](bool granted) {
        if (!granted) {
            if (IsWaylandSession() && InsertWithAtspi(pending_text_)) {
                LogApp("Inserted text through AT-SPI");
                return;
            }
            LogApp("Automatic paste is not available; use Ctrl+V");
            NotifyCopied();
            if (on_paste_failed) on_paste_failed(pending_text_);
            return;
        }
        if (portal_focus_timeout_) {
            g_source_remove(portal_focus_timeout_);
            portal_focus_timeout_ = 0;
        }
        portal_focus_timeout_ = g_timeout_add(kPortalFocusMs, [](gpointer data) -> gboolean {
            auto* self = static_cast<InputInjectorLinux*>(data);
            self->portal_focus_timeout_ = 0;
            self->CopyToClipboard(self->pending_text_);
            if (self->InjectPortalCtrlV(self->pending_enter_)) {
                LogApp("Pasted through RemoteDesktop portal");
            } else {
                LogApp("RemoteDesktop inject failed; use Ctrl+V");
                self->NotifyCopied();
                if (self->on_paste_failed) self->on_paste_failed(self->pending_text_);
            }
            return G_SOURCE_REMOVE;
        }, this);
    });
}

} // namespace voicestick
