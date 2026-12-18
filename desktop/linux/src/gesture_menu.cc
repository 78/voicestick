#include "gesture_menu.h"

#include "gesture_menu_animation.h"

#include <cairo.h>
#include <pango/pangocairo.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <string>

#include <gdk/x11/gdkx.h>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/shape.h>

namespace voicestick {

namespace {

constexpr double kDesignW = 1108.0;
constexpr double kDesignH = 316.0;
constexpr double kTileCanvas = 148.0;
constexpr double kTileSide = 128.0;
constexpr double kFooterW = 920.0;
constexpr double kFooterH = 44.0;

struct Rgba {
    double r;
    double g;
    double b;
    double a;
};

constexpr Rgba HexColor(unsigned rgb, double a = 1.0) {
    return {
        static_cast<double>((rgb >> 16) & 0xff) / 255.0,
        static_cast<double>((rgb >> 8) & 0xff) / 255.0,
        static_cast<double>(rgb & 0xff) / 255.0,
        a,
    };
}

void AppendRoundedRect(cairo_t* cr, double x, double y, double w, double h, double r) {
    const double radius = std::min(r, std::min(w, h) * 0.5);
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - radius, y + radius, radius, -M_PI * 0.5, 0.0);
    cairo_arc(cr, x + w - radius, y + h - radius, radius, 0.0, M_PI * 0.5);
    cairo_arc(cr, x + radius, y + h - radius, radius, M_PI * 0.5, M_PI);
    cairo_arc(cr, x + radius, y + radius, radius, M_PI, M_PI * 1.5);
    cairo_close_path(cr);
}

void DrawCenteredText(cairo_t* cr, const char* text, double cx, double cy, double px_size,
                      bool bold, Rgba color) {
    PangoLayout* layout = pango_cairo_create_layout(cr);
    auto* font = pango_font_description_from_string(bold ? "Sans Bold" : "Sans");
    pango_font_description_set_absolute_size(font, static_cast<int>(std::lround(px_size * PANGO_SCALE)));
    pango_layout_set_font_description(layout, font);
    pango_font_description_free(font);
    pango_layout_set_text(layout, text, -1);
    int tw = 0, th = 0;
    pango_layout_get_pixel_size(layout, &tw, &th);
    cairo_save(cr);
    cairo_set_source_rgba(cr, color.r, color.g, color.b, color.a);
    cairo_move_to(cr, cx - tw * 0.5, cy - th * 0.5);
    pango_cairo_show_layout(cr, layout);
    cairo_restore(cr);
    g_object_unref(layout);
}

void DrawSlotIcon(cairo_t* cr, int index, double cx, double cy, Rgba color, bool pinned) {
    cairo_save(cr);
    cairo_translate(cr, cx, cy);
    cairo_set_source_rgba(cr, color.r, color.g, color.b, color.a);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_set_line_width(cr, 2.8);

    switch (index) {
    case 0: { // Games
        AppendRoundedRect(cr, -18.0, -10.0, 36.0, 20.0, 9.0);
        cairo_stroke(cr);
        cairo_move_to(cr, -10.0, -4.0);
        cairo_line_to(cr, -10.0, 4.0);
        cairo_move_to(cr, -14.0, 0.0);
        cairo_line_to(cr, -6.0, 0.0);
        cairo_stroke(cr);
        cairo_arc(cr, 7.0, 2.5, 2.1, 0.0, 2.0 * M_PI);
        cairo_fill(cr);
        cairo_arc(cr, 12.0, -2.5, 2.1, 0.0, 2.0 * M_PI);
        cairo_fill(cr);
        break;
    }
    case 1: { // Chrome
        cairo_arc(cr, 0.0, 0.0, 15.0, 0.0, 2.0 * M_PI);
        cairo_stroke(cr);
        cairo_move_to(cr, -14.5, 0.0);
        cairo_line_to(cr, 14.5, 0.0);
        cairo_stroke(cr);
        cairo_save(cr);
        cairo_scale(cr, 0.52, 1.0);
        cairo_arc(cr, 0.0, 0.0, 15.0, 0.0, 2.0 * M_PI);
        cairo_restore(cr);
        cairo_stroke(cr);
        break;
    }
    case 2: { // Restore Last
        cairo_arc(cr, 0.0, 1.0, 13.0, -M_PI * 0.80, M_PI * 0.72);
        cairo_stroke(cr);
        cairo_move_to(cr, -14.5, -12.0);
        cairo_line_to(cr, -10.5, -4.5);
        cairo_line_to(cr, -3.0, -8.0);
        cairo_stroke(cr);
        break;
    }
    case 3: { // Cancel
        cairo_move_to(cr, -11.0, -11.0);
        cairo_line_to(cr, 11.0, 11.0);
        cairo_move_to(cr, 11.0, -11.0);
        cairo_line_to(cr, -11.0, 11.0);
        cairo_stroke(cr);
        break;
    }
    case 4: { // Switch App
        AppendRoundedRect(cr, -15.0, -12.0, 20.0, 16.0, 3.5);
        cairo_stroke(cr);
        AppendRoundedRect(cr, -5.0, -4.0, 20.0, 16.0, 3.5);
        cairo_stroke(cr);
        break;
    }
    case 5: { // Pin / Unpin App
        cairo_move_to(cr, -7.0, -13.0);
        cairo_line_to(cr, 7.0, -13.0);
        cairo_line_to(cr, 5.0, -2.0);
        cairo_line_to(cr, 10.0, 3.0);
        cairo_line_to(cr, -10.0, 3.0);
        cairo_line_to(cr, -5.0, -2.0);
        cairo_close_path(cr);
        cairo_stroke(cr);
        cairo_move_to(cr, 0.0, 3.0);
        cairo_line_to(cr, 0.0, 14.0);
        cairo_stroke(cr);
        if (pinned) {
            cairo_move_to(cr, -13.0, -13.0);
            cairo_line_to(cr, 13.0, 13.0);
            cairo_stroke(cr);
        }
        break;
    }
    case 6: { // Translate
        DrawCenteredText(cr, "文A", 0.0, 0.0, 24.0, true, color);
        break;
    }
    default:
        break;
    }
    cairo_restore(cr);
}

bool GetPrimaryMonitorGeometry(GdkRectangle& rect) {
    rect = {0, 0, 1920, 1080};
    GdkDisplay* display = gdk_display_get_default();
    if (!display) return false;
    GListModel* monitors = gdk_display_get_monitors(display);
    if (!monitors || g_list_model_get_n_items(monitors) == 0) return false;
    auto* monitor = GDK_MONITOR(g_list_model_get_item(monitors, 0));
    if (!monitor) return false;
    gdk_monitor_get_geometry(monitor, &rect);
    g_object_unref(monitor);
    return true;
}

} // namespace

struct GestureMenu::Impl {
    GtkApplication* application = nullptr;
    GtkWidget* window = nullptr;
    GtkWidget* drawing_area = nullptr;
    GtkCssProvider* css_provider = nullptr;
    std::string css_class_id;

    GestureAction selected = GestureAction::Cancel;
    float target_pointer = 0.0f;
    bool pinned = false;
    GestureMenuAnimation animation{};
    int win_w = static_cast<int>(kDesignW);
    int win_h = static_cast<int>(kDesignH);

    // Pre-rendered Cairo caches so every animation frame does zero Pango/font work.
    cairo_surface_t* bg_surface = nullptr;
    std::array<cairo_surface_t*, 7> tile_inactive{};
    std::array<cairo_surface_t*, 7> tile_active{};
    std::array<cairo_surface_t*, 7> footer_surfaces{};
    bool cache_pinned = false;
    int cache_scale = 0;

    guint tick_id = 0;
    gint64 last_tick_us = 0;
    bool first_mapped_tick = true;
    guint reposition_idle = 0;

    void ClearCaches() {
        if (bg_surface) {
            cairo_surface_destroy(bg_surface);
            bg_surface = nullptr;
        }
        for (auto*& s : tile_inactive) {
            if (s) { cairo_surface_destroy(s); s = nullptr; }
        }
        for (auto*& s : tile_active) {
            if (s) { cairo_surface_destroy(s); s = nullptr; }
        }
        for (auto*& s : footer_surfaces) {
            if (s) { cairo_surface_destroy(s); s = nullptr; }
        }
        cache_scale = 0;
    }

    void EnsureCaches(int scale) {
        scale = std::clamp(scale, 1, 3);
        if (bg_surface && cache_scale == scale && cache_pinned == pinned) return;
        ClearCaches();
        cache_scale = scale;
        cache_pinned = pinned;

        const char* titles[7] = {
            "Games", "Chrome", "Restore Last", "Cancel",
            "Switch App", pinned ? "Unpin App" : "Pin App", "Translate",
        };
        const char* hints[7] = {
            "VoiceStick Games", "Google Chrome", "Previous Draft", "",
            "Next Saved App", pinned ? "Remove Saved" : "Save Current", "Toggle Translate",
        };
        const Rgba accents[7] = {
            HexColor(0xfa8f3d), HexColor(0x539fff), HexColor(0x62c5ff),
            HexColor(0x64718d), HexColor(0x33d499), HexColor(pinned ? 0xf56b6b : 0xffbc50),
            HexColor(0xbf85fc),
        };
        const Rgba white = HexColor(0xf8fbff);
        const Rgba muted = HexColor(0xb6c5dc);
        const Rgba dark_ink = HexColor(0x0e1930);

        // 1. Background card + header + rail + 7 slot dots
        bg_surface = cairo_image_surface_create(
            CAIRO_FORMAT_ARGB32, static_cast<int>(kDesignW) * scale, static_cast<int>(kDesignH) * scale);
        cairo_surface_set_device_scale(bg_surface, scale, scale);
        {
            cairo_t* cr = cairo_create(bg_surface);
            cairo_set_antialias(cr, CAIRO_ANTIALIAS_BEST);
            AppendRoundedRect(cr, 1.0, 1.0, kDesignW - 2.0, kDesignH - 2.0, 28.0);
            cairo_pattern_t* bg = cairo_pattern_create_linear(0.0, 0.0, kDesignW, kDesignH);
            cairo_pattern_add_color_stop_rgba(bg, 0.0, 23.0 / 255.0, 32.0 / 255.0, 57.0 / 255.0, 0.96);
            cairo_pattern_add_color_stop_rgba(bg, 1.0, 9.0 / 255.0, 16.0 / 255.0, 34.0 / 255.0, 0.96);
            cairo_set_source(cr, bg);
            cairo_fill_preserve(cr);
            cairo_pattern_destroy(bg);
            cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.14);
            cairo_set_line_width(cr, 1.5);
            cairo_stroke(cr);

            DrawCenteredText(cr, "\u25C0    MOVE LEFT / RIGHT    \u25B6", 554.0, 31.0, 14.0, true, muted);

            cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
            cairo_set_source_rgba(cr, 66.0 / 255.0, 83.0 / 255.0, 116.0 / 255.0, 1.0);
            cairo_set_line_width(cr, 4.0);
            cairo_move_to(cr, 122.0, 233.0);
            cairo_line_to(cr, 986.0, 233.0);
            cairo_stroke(cr);

            cairo_set_source_rgba(cr, muted.r, muted.g, muted.b, 0.9);
            for (int i = 0; i < 7; ++i) {
                cairo_arc(cr, 122.0 + 144.0 * i, 233.0, 3.0, 0.0, 2.0 * M_PI);
                cairo_fill(cr);
            }
            cairo_destroy(cr);
        }

        // 2. Inactive and active tiles (rendered at high-res scale so scaling up stays crisp)
        auto render_tile = [&](int i, bool active) -> cairo_surface_t* {
            const int s = scale * 2;
            cairo_surface_t* surf = cairo_image_surface_create(
                CAIRO_FORMAT_ARGB32, static_cast<int>(kTileCanvas) * s, static_cast<int>(kTileCanvas) * s);
            cairo_surface_set_device_scale(surf, s, s);
            cairo_t* cr = cairo_create(surf);
            cairo_set_antialias(cr, CAIRO_ANTIALIAS_BEST);
            const double cx = kTileCanvas * 0.5;
            const double cy = kTileCanvas * 0.5;
            if (i == 3) {
                cairo_new_sub_path(cr);
                cairo_arc(cr, cx, cy, kTileSide * 0.5, 0.0, 2.0 * M_PI);
                cairo_close_path(cr);
            } else {
                AppendRoundedRect(cr, cx - kTileSide * 0.5, cy - kTileSide * 0.5, kTileSide, kTileSide, 26.0);
            }
            const Rgba fill = active ? accents[i] : HexColor(0x1e2c48);
            cairo_set_source_rgba(cr, fill.r, fill.g, fill.b, 1.0);
            cairo_fill_preserve(cr);

            const Rgba edge = active ? white : HexColor(0x35486b);
            cairo_set_source_rgba(cr, edge.r, edge.g, edge.b, active ? 0.94 : 1.0);
            cairo_set_line_width(cr, active ? 2.2 : 1.2);
            cairo_stroke(cr);

            const Rgba ink = (active && i != 3) ? dark_ink : white;
            DrawSlotIcon(cr, i, cx, cy - 21.0, active ? ink : accents[i], pinned);
            DrawCenteredText(cr, titles[i], cx, cy + 19.0, 17.0, true, ink);
            if (i != 3) {
                DrawCenteredText(cr, hints[i], cx, cy + 42.0, 12.0, false, active ? ink : muted);
            }
            cairo_destroy(cr);
            return surf;
        };

        for (int i = 0; i < 7; ++i) {
            tile_inactive[static_cast<std::size_t>(i)] = render_tile(i, false);
            tile_active[static_cast<std::size_t>(i)] = render_tile(i, true);

            // 3. Footer labels
            cairo_surface_t* fsurf = cairo_image_surface_create(
                CAIRO_FORMAT_ARGB32, static_cast<int>(kFooterW) * scale, static_cast<int>(kFooterH) * scale);
            cairo_surface_set_device_scale(fsurf, scale, scale);
            cairo_t* cr = cairo_create(fsurf);
            cairo_set_antialias(cr, CAIRO_ANTIALIAS_BEST);
            std::string footer = (i == 3)
                                     ? "Release to Cancel  \u00b7  Move Left or Right"
                                     : std::string("Release  \u2192  ") + titles[i] + "  \u00b7  " + hints[i];
            DrawCenteredText(cr, footer.c_str(), kFooterW * 0.5, kFooterH * 0.5, 19.0, true, white);
            cairo_destroy(cr);
            footer_surfaces[static_cast<std::size_t>(i)] = fsurf;
        }
    }

    void EnsureWindow() {
        if (window) return;
        window = application ? gtk_application_window_new(application) : gtk_window_new();
        gtk_window_set_title(GTK_WINDOW(window), "VoiceStick Gesture Menu");
        gtk_window_set_decorated(GTK_WINDOW(window), FALSE);
        gtk_window_set_resizable(GTK_WINDOW(window), FALSE);

        char cls[48] = {};
        std::snprintf(cls, sizeof(cls), "voicestick-gm-%p", static_cast<void*>(this));
        css_class_id = cls;
        for (char& ch : css_class_id) {
            if (!std::isalnum(static_cast<unsigned char>(ch)) && ch != '-') ch = '-';
        }
        gtk_widget_add_css_class(window, css_class_id.c_str());

        css_provider = gtk_css_provider_new();
        const std::string css =
            "window." + css_class_id + ", window." + css_class_id + ".background { "
            "background: transparent; background-color: transparent; box-shadow: none; }\n";
        gtk_css_provider_load_from_string(css_provider, css.c_str());
        if (auto* display = gdk_display_get_default()) {
            gtk_style_context_add_provider_for_display(
                display, GTK_STYLE_PROVIDER(css_provider), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
        }

        drawing_area = gtk_drawing_area_new();
        gtk_widget_set_hexpand(drawing_area, TRUE);
        gtk_widget_set_vexpand(drawing_area, TRUE);
        gtk_drawing_area_set_draw_func(
            GTK_DRAWING_AREA(drawing_area),
            [](GtkDrawingArea*, cairo_t* cr, int w, int h, gpointer data) {
                static_cast<Impl*>(data)->Draw(cr, w, h);
            },
            this, nullptr);
        gtk_window_set_child(GTK_WINDOW(window), drawing_area);

        g_signal_connect(window, "realize", reinterpret_cast<GCallback>(+[](GtkWidget*, gpointer data) {
            static_cast<Impl*>(data)->ApplyWindowHintsAndPosition();
        }), this);
        g_signal_connect(window, "map", reinterpret_cast<GCallback>(+[](GtkWidget*, gpointer data) {
            auto* self = static_cast<Impl*>(data);
            self->ApplyWindowHintsAndPosition();
            self->ScheduleRepositionIdle();
        }), this);
    }

    void ApplyWindowHintsAndPosition() {
        if (!window) return;
        GdkSurface* surface = gtk_native_get_surface(GTK_NATIVE(window));
        if (!surface) return;

        cairo_region_t* empty = cairo_region_create();
        gdk_surface_set_input_region(surface, empty);
        cairo_region_destroy(empty);

        G_GNUC_BEGIN_IGNORE_DEPRECATIONS
        if (!GDK_IS_X11_SURFACE(surface)) return;
        Display* xdisplay = gdk_x11_display_get_xdisplay(gdk_surface_get_display(surface));
        const Window xid = gdk_x11_surface_get_xid(surface);
        if (!xdisplay || !xid) return;

        XShapeCombineRectangles(xdisplay, xid, ShapeInput, 0, 0, nullptr, 0, ShapeSet, Unsorted);
        XWMHints* existing_hints = XGetWMHints(xdisplay, xid);
        XWMHints wm_hints{};
        if (existing_hints) {
            wm_hints = *existing_hints;
            XFree(existing_hints);
        }
        wm_hints.flags |= InputHint;
        wm_hints.input = False;
        XSetWMHints(xdisplay, xid, &wm_hints);

        gdk_x11_surface_set_skip_taskbar_hint(surface, TRUE);
        gdk_x11_surface_set_skip_pager_hint(surface, TRUE);
        gdk_x11_surface_set_user_time(surface, 0);

        const Atom wm_type = XInternAtom(xdisplay, "_NET_WM_WINDOW_TYPE", False);
        const Atom type_utility = XInternAtom(xdisplay, "_NET_WM_WINDOW_TYPE_UTILITY", False);
        XChangeProperty(xdisplay, xid, wm_type, XA_ATOM, 32, PropModeReplace,
                        reinterpret_cast<const unsigned char*>(&type_utility), 1);

        const Atom wm_state = XInternAtom(xdisplay, "_NET_WM_STATE", False);
        const Atom state_above = XInternAtom(xdisplay, "_NET_WM_STATE_ABOVE", False);
        const Atom state_sticky = XInternAtom(xdisplay, "_NET_WM_STATE_STICKY", False);
        const Atom state_skip_taskbar = XInternAtom(xdisplay, "_NET_WM_STATE_SKIP_TASKBAR", False);
        const Atom state_skip_pager = XInternAtom(xdisplay, "_NET_WM_STATE_SKIP_PAGER", False);
        if (!gtk_widget_get_mapped(window)) {
            const Atom states[] = {state_above, state_sticky, state_skip_taskbar, state_skip_pager};
            XChangeProperty(xdisplay, xid, wm_state, XA_ATOM, 32, PropModeReplace,
                            reinterpret_cast<const unsigned char*>(states), 4);
        } else {
            const Window root = DefaultRootWindow(xdisplay);
            auto send_state = [&](Atom a, Atom b) {
                XEvent ev{};
                ev.xclient.type = ClientMessage;
                ev.xclient.window = xid;
                ev.xclient.message_type = wm_state;
                ev.xclient.format = 32;
                ev.xclient.data.l[0] = 1;
                ev.xclient.data.l[1] = static_cast<long>(a);
                ev.xclient.data.l[2] = static_cast<long>(b);
                ev.xclient.data.l[3] = 2;
                XSendEvent(xdisplay, root, False, SubstructureRedirectMask | SubstructureNotifyMask, &ev);
            };
            send_state(state_above, state_sticky);
            send_state(state_skip_taskbar, state_skip_pager);
        }

        GdkRectangle mon{};
        GetPrimaryMonitorGeometry(mon);
        const int logical_x = mon.x + (mon.width - win_w) / 2;
        const int logical_y = mon.y + (mon.height - win_h) / 2;
        const int scale = std::max(1, gdk_surface_get_scale_factor(surface));
        const int px_x = logical_x * scale;
        const int px_y = logical_y * scale;
        XSizeHints size_hints{};
        size_hints.flags = USPosition | PPosition;
        size_hints.x = px_x;
        size_hints.y = px_y;
        XSetWMNormalHints(xdisplay, xid, &size_hints);
        XMoveWindow(xdisplay, xid, px_x, px_y);
        XFlush(xdisplay);
        G_GNUC_END_IGNORE_DEPRECATIONS
    }

    void ScheduleRepositionIdle() {
        if (reposition_idle) return;
        reposition_idle = g_idle_add([](gpointer data) -> gboolean {
            auto* self = static_cast<Impl*>(data);
            self->reposition_idle = 0;
            if (self->window && gtk_widget_get_visible(self->window)) {
                self->ApplyWindowHintsAndPosition();
            }
            return G_SOURCE_REMOVE;
        }, this);
    }

    void StartAnimation() {
        if (tick_id || !drawing_area) return;
        last_tick_us = g_get_monotonic_time();
        tick_id = gtk_widget_add_tick_callback(
            drawing_area,
            [](GtkWidget* w, GdkFrameClock*, gpointer data) -> gboolean {
                auto* self = static_cast<Impl*>(data);
                if (!self->window || !gtk_widget_get_mapped(self->window)) {
                    self->last_tick_us = g_get_monotonic_time();
                    self->first_mapped_tick = true;
                    return G_SOURCE_CONTINUE;
                }
                const gint64 now_us = g_get_monotonic_time();
                float ms = 16.0f;
                if (self->first_mapped_tick) {
                    self->first_mapped_tick = false;
                } else {
                    ms = std::clamp(static_cast<float>(now_us - self->last_tick_us) / 1000.0f, 1.0f, 33.0f);
                }
                self->last_tick_us = now_us;

                self->animation.Advance(ms, self->selected, self->target_pointer);
                if (self->animation.Finished()) {
                    self->tick_id = 0;
                    if (self->window) gtk_widget_set_visible(self->window, FALSE);
                    return G_SOURCE_REMOVE;
                }
                gtk_widget_queue_draw(w);
                return G_SOURCE_CONTINUE;
            },
            this, nullptr);
    }

    void StopAnimation() {
        if (tick_id) {
            if (drawing_area) gtk_widget_remove_tick_callback(drawing_area, tick_id);
            tick_id = 0;
        }
    }

    void Draw(cairo_t* cr, int width, int height) {
        if (width <= 0 || height <= 0) return;
        const int scale = drawing_area ? gtk_widget_get_scale_factor(drawing_area) : 1;
        EnsureCaches(scale);

        const float progress = std::clamp(animation.progress, 0.0f, 1.0f);
        const int active_index = static_cast<int>(selected) + 3;

        cairo_save(cr);
        cairo_scale(cr, static_cast<double>(width) / kDesignW, static_cast<double>(height) / kDesignH);

        // 1. Background card (fast single surface blit)
        if (progress > 0.005f) {
            cairo_set_source_surface(cr, bg_surface, 0.0, 0.0);
            cairo_paint_with_alpha(cr, progress);
        }

        // 2. Seven fanned-out animated tiles (pre-rendered, zero Pango per frame!)
        for (int i = 0; i < 7; ++i) {
            const auto& slot = animation.tiles[static_cast<std::size_t>(i)];
            if (slot.alpha <= 0.005f) continue;
            const double center = 554.0 + (i - 3) * 144.0 * (0.76 + 0.24 * progress);
            const bool active = (i == active_index) && (!animation.closing || animation.confirmed);
            cairo_surface_t* surf = active ? tile_active[static_cast<std::size_t>(i)]
                                           : tile_inactive[static_cast<std::size_t>(i)];
            cairo_save(cr);
            cairo_translate(cr, center, 132.0 - slot.lift);
            cairo_scale(cr, slot.scale, slot.scale);
            cairo_set_source_surface(cr, surf, -kTileCanvas * 0.5, -kTileCanvas * 0.5);
            cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BILINEAR);
            cairo_paint_with_alpha(cr, std::clamp(static_cast<double>(slot.alpha), 0.0, 1.0));
            cairo_restore(cr);
        }

        // 3. Sliding thumb on rail
        if (progress > 0.01f) {
            const double thumb_x = 554.0 + std::clamp(static_cast<double>(animation.pointer), -3.0, 3.0) * 144.0;
            cairo_set_source_rgba(cr, 248.0 / 255.0, 251.0 / 255.0, 1.0, progress);
            cairo_arc(cr, thumb_x, 233.0, 10.0, 0.0, 2.0 * M_PI);
            cairo_fill(cr);

            // 4. Footer label (fast single surface blit)
            cairo_set_source_surface(cr, footer_surfaces[static_cast<std::size_t>(active_index)],
                                     554.0 - kFooterW * 0.5, 277.0 - kFooterH * 0.5);
            cairo_paint_with_alpha(cr, progress);
        }

        cairo_restore(cr);
    }

    void Shutdown() {
        StopAnimation();
        if (reposition_idle) {
            g_source_remove(reposition_idle);
            reposition_idle = 0;
        }
        ClearCaches();
        if (window) {
            gtk_window_destroy(GTK_WINDOW(window));
            window = nullptr;
            drawing_area = nullptr;
        }
        if (css_provider) {
            if (auto* display = gdk_display_get_default()) {
                gtk_style_context_remove_provider_for_display(display, GTK_STYLE_PROVIDER(css_provider));
            }
            g_object_unref(css_provider);
            css_provider = nullptr;
        }
    }
};

GestureMenu::GestureMenu(GtkApplication* application) : impl_(std::make_unique<Impl>()) {
    impl_->application = application;
}

GestureMenu::~GestureMenu() {
    impl_->Shutdown();
}

void GestureMenu::Show(GestureAction action, double pointer, bool pinned) {
    impl_->EnsureWindow();
    const bool first_show = !Visible();
    impl_->selected = action;
    impl_->target_pointer = static_cast<float>(std::clamp(pointer, -3.0, 3.0));

    if (first_show) {
        const bool was_mapped = impl_->window && gtk_widget_get_visible(impl_->window);
        impl_->pinned = pinned;
        impl_->animation = {};
        impl_->animation.pointer = impl_->target_pointer * 0.5f;

        if (!was_mapped) {
            GdkRectangle mon{};
            GetPrimaryMonitorGeometry(mon);
            impl_->win_w = std::min(static_cast<int>(kDesignW), std::max(640, mon.width - 48));
            impl_->win_h = static_cast<int>(std::lround(impl_->win_w * (kDesignH / kDesignW)));
            gtk_drawing_area_set_content_width(GTK_DRAWING_AREA(impl_->drawing_area), impl_->win_w);
            gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(impl_->drawing_area), impl_->win_h);
            gtk_window_set_default_size(GTK_WINDOW(impl_->window), impl_->win_w, impl_->win_h);

            if (!gtk_widget_get_realized(impl_->window)) {
                gtk_widget_realize(impl_->window);
            }
            impl_->EnsureCaches(gtk_widget_get_scale_factor(impl_->drawing_area));
            impl_->first_mapped_tick = true;
            impl_->ApplyWindowHintsAndPosition();
            gtk_widget_set_visible(impl_->window, TRUE);
            impl_->ScheduleRepositionIdle();
        }
        impl_->StartAnimation();
    }
}

void GestureMenu::Dismiss(bool confirmed) {
    if (!Visible()) return;
    impl_->animation.closing = true;
    impl_->animation.confirmed = confirmed;
    impl_->animation.closing_ms = 0.0f;
    impl_->StartAnimation();
}

void GestureMenu::Hide() {
    impl_->StopAnimation();
    impl_->animation = {};
    if (impl_->reposition_idle) {
        g_source_remove(impl_->reposition_idle);
        impl_->reposition_idle = 0;
    }
    if (impl_->window) {
        gtk_widget_set_visible(impl_->window, FALSE);
    }
}

bool GestureMenu::Visible() const {
    return impl_->window && gtk_widget_get_visible(impl_->window) && !impl_->animation.closing;
}

} // namespace voicestick
