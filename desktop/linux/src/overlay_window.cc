#include "overlay_window.h"

#include "log.h"

#include <cairo.h>
#include <pango/pangocairo.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <string>
#include <string_view>

#include <gdk/x11/gdkx.h>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/shape.h>

namespace voicestick {

namespace {

double EaseOutCubic(double t) {
    t = std::clamp(t, 0.0, 1.0);
    const double inv = 1.0 - t;
    return 1.0 - inv * inv * inv;
}

std::string ThemeCssRgba(OverlayThemeColor color) {
    switch (color) {
    case OverlayThemeColor::kPink: return "rgba(255, 214, 230, 0.94)";
    case OverlayThemeColor::kGreen: return "rgba(214, 242, 214, 0.94)";
    case OverlayThemeColor::kYellow: return "rgba(255, 240, 184, 0.94)";
    case OverlayThemeColor::kBlue: return "rgba(209, 232, 255, 0.94)";
    case OverlayThemeColor::kPurple: return "rgba(230, 214, 255, 0.94)";
    case OverlayThemeColor::kWhite:
    default:
        return "rgba(255, 255, 255, 0.94)";
    }
}

constexpr int kLowBatteryThreshold = 20;
constexpr int kBatteryIconW = 16;
constexpr int kBatteryIconH = 8;

std::string FormatDeviceStatusText(const std::string& device_id) {
    if (device_id.empty()) return {};
    return "VS-" + device_id;
}

std::string FormatBatteryAccessibilityLabel(const DeviceBatteryStatus& status) {
    const std::string base = "Battery " + std::to_string(status.percent) + " percent";
    if (status.charging) {
        return base + ", charging";
    }
    if (status.percent < kLowBatteryThreshold) {
        return base + ", low";
    }
    return base;
}

void AppendRoundedRectPath(cairo_t* cr, double x, double y, double w, double h, double r) {
    const double radius = std::min(r, std::min(w, h) / 2.0);
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - radius, y + radius, radius, -M_PI / 2.0, 0.0);
    cairo_arc(cr, x + w - radius, y + h - radius, radius, 0.0, M_PI / 2.0);
    cairo_arc(cr, x + radius, y + h - radius, radius, M_PI / 2.0, M_PI);
    cairo_arc(cr, x + radius, y + radius, radius, M_PI, 3.0 * M_PI / 2.0);
    cairo_close_path(cr);
}

bool IsBlankText(std::string_view text) {
    return std::all_of(text.begin(), text.end(), [](unsigned char c) {
        return std::isspace(c) != 0;
    });
}

void SetActionButtonMarkup(GtkWidget* button, const std::string& base, const std::string& shortcut, bool light_fg) {
    if (!button) return;
    char* escaped_base = g_markup_escape_text(base.c_str(), -1);
    std::string markup;
    if (shortcut.empty()) {
        markup = std::string("<b>") + escaped_base + "</b>";
    } else {
        char* escaped_shortcut = g_markup_escape_text(shortcut.c_str(), -1);
        const char* alpha = light_fg ? "82%" : "58%";
        markup = std::string("<b>") + escaped_base + "</b> <span size=\"small\" alpha=\"" + alpha + "\">[" +
                 escaped_shortcut + "]</span>";
        g_free(escaped_shortcut);
    }
    g_free(escaped_base);
    GtkWidget* child = gtk_button_get_child(GTK_BUTTON(button));
    if (!child || !GTK_IS_LABEL(child)) {
        child = gtk_label_new(nullptr);
        gtk_button_set_child(GTK_BUTTON(button), child);
    }
    gtk_label_set_markup(GTK_LABEL(child), markup.c_str());
}

void MeasurePangoText(const std::string& value, int wrap_width, int& out_w, int& out_h) {
    cairo_surface_t* scratch = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 8, 8);
    cairo_t* cr = cairo_create(scratch);
    PangoLayout* layout = pango_cairo_create_layout(cr);
    if (wrap_width > 0) {
        pango_layout_set_width(layout, wrap_width * PANGO_SCALE);
        pango_layout_set_wrap(layout, PANGO_WRAP_WORD_CHAR);
    } else {
        pango_layout_set_width(layout, -1);
    }
    auto* font = pango_font_description_from_string("Sans");
    pango_font_description_set_absolute_size(font, 30 * PANGO_SCALE);
    pango_layout_set_font_description(layout, font);
    pango_font_description_free(font);
    const std::string sample = value.empty() ? " " : value;
    pango_layout_set_text(layout, sample.c_str(), -1);
    pango_layout_get_pixel_size(layout, &out_w, &out_h);
    g_object_unref(layout);
    cairo_destroy(cr);
    cairo_surface_destroy(scratch);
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

struct OverlayWindow::Impl {
    enum class Phase {
        kPreview,
        kCountdown,
        kConfirmation,
    };

    enum class IndicatorMode {
        kListening,
        kCountdown,
        kPaused,
        kError,
    };

    static constexpr int kMinLogicalW = 360;
    static constexpr int kMinConfirmW = 400;
    static constexpr int kMaxLogicalW = 720;
    static constexpr int kMiddleLogicalW = (kMinLogicalW + kMaxLogicalW) / 2;
    static constexpr int kMinBodyH = 112;
    static constexpr int kDefaultMaxBodyH = 560;
    static constexpr int kHorizontalPad = 28;
    static constexpr int kConfirmFooterH = 54;
    static constexpr int kConfirmFailureFooterH = 78;
    static constexpr gint64 kFadeDurationUs = 120'000;
    static constexpr gint64 kResizeDurationUs = 180'000;

    GtkApplication* application = nullptr;
    GtkWidget* window = nullptr;
    GtkWidget* canvas_scroller = nullptr;
    GtkWidget* canvas_box = nullptr;
    GtkWidget* card = nullptr;
    GtkWidget* body_overlay = nullptr;
    GtkWidget* header_box = nullptr;
    GtkWidget* device_status_box = nullptr;
    GtkWidget* device_status_label = nullptr;
    GtkWidget* battery_indicator = nullptr;
    GtkWidget* output_mode_label = nullptr;
    GtkWidget* body_box = nullptr;
    GtkWidget* wave_layer = nullptr;
    GtkWidget* text_box = nullptr;
    GtkWidget* preview_scroller = nullptr;
    GtkWidget* text_label = nullptr;
    GtkWidget* hint_label = nullptr;
    GtkWidget* draft_scroller = nullptr;
    GtkWidget* draft_editor = nullptr;
    GtkWidget* confirm_footer = nullptr;
    GtkWidget* confirm_failure_label = nullptr;
    GtkWidget* confirm_cancel_button = nullptr;
    GtkWidget* confirm_send_button = nullptr;
    GtkCssProvider* css_provider = nullptr;
    std::string css_class_id;

    OverlayThemeColor color = OverlayThemeColor::kWhite;
    OverlayPosition position = OverlayPosition::kCenter;
    std::string device_id;
    std::optional<DeviceBatteryStatus> battery_status;
    std::string output_mode_text;
    std::string active_output_mode_text;
    std::string text;
    std::string hint;

    Phase phase = Phase::kPreview;
    IndicatorMode indicator_mode = IndicatorMode::kListening;
    double countdown_progress = 1.0;
    double target_level = 0.0;
    double level = 0.0;
    double wave_phase = 0.0;
    double dock_progress = 0.0;
    double target_dock_progress = 0.0;
    double countdown_morph = 0.0;
    gint64 listening_since_us = 0;

    int canvas_w = kMaxLogicalW;
    int max_body_h = kDefaultMaxBodyH;
    int canvas_h = kDefaultMaxBodyH + kConfirmFailureFooterH;
    int card_w = kMinLogicalW;
    int body_h = kMinBodyH;
    int total_h = kMinBodyH;
    int card_local_x = 0;
    int card_local_y = 0;
    int floor_card_w = 0;
    int floor_body_h = 0;
    bool have_canvas_anchor = false;
    bool have_card_anchor = false;

    guint hide_timeout = 0;
    guint countdown_source = 0;
    gint64 countdown_start_us = 0;
    gint64 countdown_duration_us = 0;
    guint wave_tick_id = 0;
    gint64 wave_last_tick_us = 0;
    guint fade_tick_id = 0;
    gint64 fade_start_us = 0;
    double fade_from = 0.0;
    double fade_to = 1.0;
    double card_opacity = 0.0;
    bool is_fading_out = false;
    guint resize_tick_id = 0;
    gint64 resize_start_us = 0;
    double cur_x = 0.0;
    double cur_y = 0.0;
    double cur_w = 0.0;
    double cur_h = 0.0;
    bool have_cur_rect = false;
    double resize_from_x = 0.0;
    double resize_from_y = 0.0;
    double resize_from_w = 0.0;
    double resize_from_h = 0.0;
    double resize_to_x = 0.0;
    double resize_to_y = 0.0;
    double resize_to_w = 0.0;
    double resize_to_h = 0.0;
    guint partial_source = 0;
    guint reposition_idle = 0;
    std::string pending_partial;
    std::function<void()> on_complete;

    std::uint64_t confirmation_id = 0;
    ConfirmationShortcuts shortcuts;
    bool use_current_field = false;
    bool editing_started = false;
    bool setting_draft_programmatically = false;
    bool suppress_close_cancel = false;
    std::function<void(std::uint64_t, std::string, bool)> on_confirm_send;
    std::function<void(std::uint64_t)> on_confirm_cancel;
    std::function<void(std::uint64_t)> on_confirm_begin_editing;

    std::string CurrentDraftText() const {
        if (!draft_editor) return {};
        auto* buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(draft_editor));
        GtkTextIter start, end;
        gtk_text_buffer_get_bounds(buffer, &start, &end);
        char* raw = gtk_text_buffer_get_text(buffer, &start, &end, FALSE);
        std::string result = raw ? raw : "";
        g_free(raw);
        return result;
    }

    void UpdateThemeCss() {
        if (!css_provider || css_class_id.empty()) return;
        const std::string bg = ThemeCssRgba(color);
        const std::string scope = "." + css_class_id;
        const std::string css =
            "window" + scope + ", window" + scope + ".background { background: transparent; background-color: transparent; box-shadow: none; }\n" +
            scope + " .voicestick-overlay-canvas, " + scope + " .voicestick-overlay-canvas viewport, " +
            scope + " .voicestick-overlay-preview-scroller, " + scope + " .voicestick-overlay-preview-scroller viewport { "
            "background: transparent; background-color: transparent; border: none; box-shadow: none; }\n" +
            scope + " .voicestick-overlay-card { background-color: " + bg + "; "
            "border-radius: 24px; border: 1px solid rgba(0,0,0,0.08); "
            "padding: 0px; }\n" +
            scope + " .voicestick-overlay-meta { font-size: 11px; color: rgba(0,0,0,0.40); }\n" +
            scope + " .voicestick-overlay-text { font-size: 30px; color: rgba(0,0,0,0.68); }\n" +
            scope + " .voicestick-overlay-hint { font-size: 13px; font-weight: 500; color: rgba(0,0,0,0.42); }\n" +
            scope + " textview.voicestick-overlay-editor { font-size: 30px; color: rgba(0,0,0,0.68); "
            "caret-color: rgba(0,0,0,0.68); background-color: transparent; border: none; padding: 4px 2px; }\n" +
            scope + " textview.voicestick-overlay-editor text { background-color: transparent; color: rgba(0,0,0,0.68); }\n" +
            scope + " textview.voicestick-overlay-editor text selection { "
            "background-color: rgba(37, 99, 235, 0.24); color: rgba(0,0,0,0.88); }\n" +
            scope + " .voicestick-overlay-failure { font-size: 13px; font-weight: 500; color: rgba(0,0,0,0.68); }\n" +
            scope + " button.voicestick-overlay-cancel { "
            "background-color: rgba(255,255,255,0.84); background-image: none; color: rgba(0,0,0,0.84); "
            "border: 1px solid rgba(0,0,0,0.16); border-radius: 9px; min-height: 36px; min-width: 96px; "
            "padding: 6px 16px; font-size: 15px; box-shadow: none; }\n" +
            scope + " button.voicestick-overlay-cancel:hover { background-color: rgba(255,255,255,0.96); }\n" +
            scope + " button.voicestick-overlay-cancel:active { background-color: rgba(235,235,235,0.96); }\n" +
            scope + " button.voicestick-overlay-send { "
            "background-color: #2563eb; background-image: none; color: #ffffff; "
            "border: 1px solid rgba(0,0,0,0.08); border-radius: 9px; min-height: 36px; min-width: 96px; "
            "padding: 6px 16px; font-size: 15px; box-shadow: none; }\n" +
            scope + " button.voicestick-overlay-send:hover { background-color: #1d4ed8; }\n" +
            scope + " button.voicestick-overlay-send:active { background-color: #1e40af; }\n" +
            scope + " button.voicestick-overlay-send:disabled { opacity: 0.45; }\n";
        gtk_css_provider_load_from_string(css_provider, css.c_str());
    }

    void UpdateHeaderLabels() {
        if (!device_status_label || !output_mode_label) return;
        const auto left_text = FormatDeviceStatusText(device_id);
        gtk_label_set_text(GTK_LABEL(device_status_label), left_text.c_str());
        gtk_widget_set_visible(device_status_label, !left_text.empty());
        if (!left_text.empty()) {
            gtk_accessible_update_property(
                GTK_ACCESSIBLE(device_status_label),
                GTK_ACCESSIBLE_PROPERTY_LABEL, left_text.c_str(),
                -1);
        } else {
            gtk_accessible_reset_property(
                GTK_ACCESSIBLE(device_status_label),
                GTK_ACCESSIBLE_PROPERTY_LABEL);
        }

        const bool show_battery = !left_text.empty() && battery_status.has_value();
        if (battery_indicator) {
            gtk_widget_set_visible(battery_indicator, show_battery);
            if (show_battery) {
                const auto a11y_label = FormatBatteryAccessibilityLabel(*battery_status);
                gtk_accessible_update_property(
                    GTK_ACCESSIBLE(battery_indicator),
                    GTK_ACCESSIBLE_PROPERTY_LABEL, a11y_label.c_str(),
                    -1);
                gtk_widget_queue_draw(battery_indicator);
            } else {
                gtk_accessible_reset_property(
                    GTK_ACCESSIBLE(battery_indicator),
                    GTK_ACCESSIBLE_PROPERTY_LABEL);
            }
        }
        if (device_status_box) {
            gtk_widget_set_visible(device_status_box, !left_text.empty());
        }

        gtk_label_set_text(GTK_LABEL(output_mode_label), active_output_mode_text.c_str());
        gtk_widget_set_visible(output_mode_label, !active_output_mode_text.empty());

        if (header_box) {
            gtk_widget_set_visible(header_box, !left_text.empty() || !active_output_mode_text.empty());
        }
    }

    void DrawBatteryIndicator(cairo_t* cr, int width, int height) const {
        if (!battery_status.has_value()) return;
        const auto& status = *battery_status;
        const bool is_low = !status.charging && status.percent < kLowBatteryThreshold;

        const double main_r = is_low ? 0.90 : 0.0;
        const double main_g = is_low ? 0.18 : 0.0;
        const double main_b = is_low ? 0.16 : 0.0;
        const double main_a = is_low ? 0.92 : 0.40;
        const double track_a = is_low ? 0.24 : 0.18;

        const double dx = (width - static_cast<double>(kBatteryIconW)) / 2.0;
        const double dy = (height - static_cast<double>(kBatteryIconH)) / 2.0;

        cairo_save(cr);
        cairo_translate(cr, dx, dy);
        cairo_push_group(cr);

        // Positive terminal cap
        AppendRoundedRectPath(cr, 14.7, 2.5, 1.3, 3.0, 0.65);
        cairo_set_source_rgba(cr, main_r, main_g, main_b, main_a);
        cairo_fill(cr);

        if (status.charging) {
            // Solid battery body with crisp cutout lightning bolt
            AppendRoundedRectPath(cr, 0.0, 0.0, 14.0, 8.0, 2.0);
            cairo_set_source_rgba(cr, main_r, main_g, main_b, main_a);
            cairo_fill(cr);

            cairo_save(cr);
            cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
            cairo_new_sub_path(cr);
            cairo_move_to(cr, 7.8, 1.0);
            cairo_line_to(cr, 5.0, 4.15);
            cairo_line_to(cr, 6.85, 4.15);
            cairo_line_to(cr, 6.2, 7.0);
            cairo_line_to(cr, 9.0, 3.85);
            cairo_line_to(cr, 7.15, 3.85);
            cairo_close_path(cr);
            cairo_fill(cr);
            cairo_restore(cr);
        } else {
            // Solid translucent track + solid proportional fill clipped inside
            AppendRoundedRectPath(cr, 0.0, 0.0, 14.0, 8.0, 2.0);
            cairo_set_source_rgba(cr, main_r, main_g, main_b, track_a);
            cairo_fill(cr);

            const int clamped_percent = std::clamp<int>(status.percent, 0, 100);
            if (clamped_percent > 0) {
                cairo_save(cr);
                AppendRoundedRectPath(cr, 0.0, 0.0, 14.0, 8.0, 2.0);
                cairo_clip(cr);
                const double fill_w = std::max(2.0, 14.0 * static_cast<double>(clamped_percent) / 100.0);
                cairo_rectangle(cr, 0.0, 0.0, fill_w, 8.0);
                cairo_set_source_rgba(cr, main_r, main_g, main_b, main_a);
                cairo_fill(cr);
                cairo_restore(cr);
            }
        }

        cairo_pop_group_to_source(cr);
        cairo_paint(cr);
        cairo_restore(cr);
    }

    void UpdateConfirmButtons() {
        if (confirm_cancel_button) {
            SetActionButtonMarkup(confirm_cancel_button, "Cancel", shortcuts.cancel, false);
        }
        if (confirm_send_button) {
            if (use_current_field) {
                SetActionButtonMarkup(confirm_send_button, "Paste Here", "", true);
            } else {
                SetActionButtonMarkup(confirm_send_button, "Send", shortcuts.send, true);
            }
            gtk_widget_set_sensitive(confirm_send_button, !IsBlankText(CurrentDraftText()));
        }
    }

    void DrawWave(cairo_t* cr, int width, int height) const {
        if (width <= 0 || height <= 0) return;
        if (indicator_mode != IndicatorMode::kListening &&
            indicator_mode != IndicatorMode::kCountdown &&
            indicator_mode != IndicatorMode::kError) {
            return;
        }
        if (phase == Phase::kConfirmation) return;

        const double dock = std::clamp(dock_progress, 0.0, 1.0);
        const double centered_span = 164.0;
        const double docked_span = std::max(centered_span, static_cast<double>(width) - 56.0);
        const double span = centered_span + (docked_span - centered_span) * dock;
        const double left_x = (static_cast<double>(width) - span) * 0.5;
        const double right_x = left_x + span;
        const double centered_y = static_cast<double>(height) * 0.5;
        const double docked_y = static_cast<double>(height) - 13.0;
        const double mid_y = centered_y + (docked_y - centered_y) * dock;

        cairo_set_antialias(cr, CAIRO_ANTIALIAS_BEST);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);

        if (indicator_mode == IndicatorMode::kError) {
            cairo_set_source_rgba(cr, 224.0 / 255.0, 71.0 / 255.0, 71.0 / 255.0, 173.0 / 255.0);
            cairo_set_line_width(cr, 2.4);
            cairo_move_to(cr, left_x, docked_y);
            cairo_line_to(cr, right_x, docked_y);
            cairo_stroke(cr);
            return;
        }

        if (indicator_mode == IndicatorMode::kCountdown) {
            const double morph = std::clamp(countdown_morph, 0.0, 1.0);
            const double stroke = 2.2 + 0.3 * morph;
            const double track_alpha = 0.08 + 0.08 * morph;
            const double fill_alpha = 0.62 + 0.18 * morph;

            if (track_alpha > 0.005) {
                cairo_set_source_rgba(cr, 36.0 / 255.0, 138.0 / 255.0, 242.0 / 255.0, track_alpha);
                cairo_set_line_width(cr, stroke);
                cairo_move_to(cr, left_x, mid_y);
                cairo_line_to(cr, right_x, mid_y);
                cairo_stroke(cr);
            }

            const double remaining = std::clamp(countdown_progress, 0.0, 1.0);
            const double active_span = span * remaining;
            if (active_span > 0.5) {
                const double residual_amp = level * 1.65 * (1.0 - 0.68 * dock) * (1.0 - morph) * 10.5;
                cairo_set_source_rgba(cr, 36.0 / 255.0, 138.0 / 255.0, 242.0 / 255.0, fill_alpha);
                cairo_set_line_width(cr, stroke);
                if (residual_amp <= 0.15) {
                    cairo_move_to(cr, left_x, mid_y);
                    cairo_line_to(cr, left_x + active_span, mid_y);
                    cairo_stroke(cr);
                } else {
                    for (int i = 0; i <= 120; ++i) {
                        const double t = static_cast<double>(i) / 120.0;
                        const double env = std::sin(t * M_PI);
                        const double px = left_x + active_span * t;
                        const double local_dp = (px - left_x) + 10.0;
                        const double y = std::sin(local_dp * 0.055 - wave_phase) * residual_amp * env * env;
                        if (i == 0) {
                            cairo_move_to(cr, px, mid_y + y);
                        } else {
                            cairo_line_to(cr, px, mid_y + y);
                        }
                    }
                    cairo_stroke(cr);
                }
            }
            return;
        }

        const double idle_alpha = 0.45 * (1.0 - 0.36 * dock);
        const double base_stroke = 2.4 * (1.0 - 0.30 * dock);
        if (level <= 0.001) {
            cairo_set_source_rgba(cr, 36.0 / 255.0, 138.0 / 255.0, 242.0 / 255.0, idle_alpha);
            cairo_set_line_width(cr, base_stroke);
            cairo_move_to(cr, left_x, mid_y);
            cairo_line_to(cr, right_x, mid_y);
            cairo_stroke(cr);
            return;
        }

        const double dock_amp_mul = 1.0 - 0.68 * dock;
        const double dock_alpha_mul = 1.0 - 0.42 * dock;
        const double amp_scale = level * 1.65 * dock_amp_mul;
        const double reveal = std::min(1.0, level * 3.5);
        struct WaveSpec {
            double amp;
            double freq;
            double speed;
            double phase;
            double stroke;
            double r;
            double g;
            double b;
            double a;
        };
        const WaveSpec waves[] = {
            {5.2 * amp_scale, 0.095, 0.78, 3.1, 1.6 * (1.0 - 0.30 * dock),
             41.0 / 255.0, 194.0 / 255.0, 217.0 / 255.0, 0.42 * reveal * dock_alpha_mul},
            {7.5 * amp_scale, 0.078, 1.28, 1.7, 2.2 * (1.0 - 0.32 * dock),
             97.0 / 255.0, 117.0 / 255.0, 245.0 / 255.0, 0.55 * reveal * dock_alpha_mul},
            {10.5 * amp_scale, 0.055, 1.0, 0.0, base_stroke + (0.6 * (1.0 - 0.5 * dock)) * reveal,
             36.0 / 255.0, 138.0 / 255.0, 242.0 / 255.0, (0.45 + 0.47 * reveal) * dock_alpha_mul},
        };
        for (const auto& wave : waves) {
            cairo_set_source_rgba(cr, wave.r, wave.g, wave.b, wave.a);
            cairo_set_line_width(cr, wave.stroke);
            for (int i = 0; i <= 160; ++i) {
                const double t = static_cast<double>(i) / 160.0;
                const double env = std::sin(t * M_PI);
                const double px = left_x + span * t;
                const double local_dp = (px - left_x) + 10.0;
                const double y = std::sin(local_dp * wave.freq - wave_phase * wave.speed + wave.phase) *
                                 wave.amp * env * env;
                if (i == 0) {
                    cairo_move_to(cr, px, mid_y + y);
                } else {
                    cairo_line_to(cr, px, mid_y + y);
                }
            }
            cairo_stroke(cr);
        }
    }

    void StartWaveAnimation() {
        if (wave_tick_id || !wave_layer) return;
        wave_last_tick_us = g_get_monotonic_time();
        wave_tick_id = gtk_widget_add_tick_callback(
            wave_layer,
            [](GtkWidget* w, GdkFrameClock*, gpointer data) -> gboolean {
                auto* self = static_cast<Impl*>(data);
                if (self->indicator_mode != IndicatorMode::kListening &&
                    self->indicator_mode != IndicatorMode::kCountdown) {
                    self->wave_tick_id = 0;
                    return G_SOURCE_REMOVE;
                }
                const gint64 now_us = g_get_monotonic_time();
                const double dt = std::clamp(static_cast<double>(now_us - self->wave_last_tick_us) / 1e6, 0.0, 0.05);
                self->wave_last_tick_us = now_us;
                const double frames = dt * 60.0;

                const double base_ease = self->target_level > self->level ? 0.36 : 0.20;
                const double ease = 1.0 - std::pow(1.0 - base_ease, frames);
                self->level += (self->target_level - self->level) * ease;
                self->target_level *= std::pow(0.88, frames);
                if (self->level < 0.008 && self->target_level < 0.008) {
                    self->level = 0.0;
                    self->target_level = 0.0;
                }

                const double dock_diff = self->target_dock_progress - self->dock_progress;
                if (std::abs(dock_diff) > 0.004) {
                    const double dock_ease = 1.0 - std::pow(1.0 - 0.22, frames);
                    self->dock_progress += dock_diff * dock_ease;
                } else {
                    self->dock_progress = self->target_dock_progress;
                }

                if (self->indicator_mode == IndicatorMode::kListening) {
                    if (self->level > 0.001) {
                        self->wave_phase += dt * (2.6 + self->level * 4.4);
                    }
                } else if (self->indicator_mode == IndicatorMode::kCountdown) {
                    if (self->countdown_morph < 1.0) {
                        self->countdown_morph = std::min(1.0, self->countdown_morph + dt / 0.10);
                    }
                    if (self->level > 0.001) {
                        self->wave_phase += dt * (2.6 + self->level * 4.4);
                    }
                    if (self->countdown_duration_us > 0) {
                        const double duration_us = static_cast<double>(self->countdown_duration_us);
                        const double hold_us = std::min(80000.0, duration_us * 0.12);
                        const double sweep_us = std::max(50000.0, duration_us - hold_us);
                        const double elapsed_us = static_cast<double>(std::max<gint64>(0, now_us - self->countdown_start_us));
                        const double sweep_elapsed_us = std::max(0.0, elapsed_us - hold_us);
                        self->countdown_progress = std::clamp(1.0 - sweep_elapsed_us / sweep_us, 0.0, 1.0);
                    }
                }

                gtk_widget_queue_draw(w);
                return G_SOURCE_CONTINUE;
            },
            this, nullptr);
    }

    void StopWaveAnimation() {
        if (wave_tick_id) {
            if (wave_layer) gtk_widget_remove_tick_callback(wave_layer, wave_tick_id);
            wave_tick_id = 0;
        }
    }

    void FinishCountdown() {
        auto complete = std::move(on_complete);
        HideWindow();
        if (complete) complete();
    }

    void TriggerConfirmSend() {
        const auto draft = CurrentDraftText();
        if (IsBlankText(draft)) return;
        auto cb = on_confirm_send;
        const auto id = confirmation_id;
        const bool current_field = use_current_field;
        if (cb) cb(id, draft, current_field);
    }

    void ActivateForEditing(guint32 event_time) {
        if (phase != Phase::kConfirmation || !window) return;
        if (!gtk_window_is_active(GTK_WINDOW(window))) {
            if (GdkSurface* surface = gtk_native_get_surface(GTK_NATIVE(window))) {
                G_GNUC_BEGIN_IGNORE_DEPRECATIONS
                if (GDK_IS_X11_SURFACE(surface)) {
                    Display* xdisplay = gdk_x11_display_get_xdisplay(gdk_surface_get_display(surface));
                    const Window xid = gdk_x11_surface_get_xid(surface);
                    if (xdisplay && xid) {
                        const guint32 ts = event_time != GDK_CURRENT_TIME
                                               ? event_time
                                               : gdk_x11_get_server_time(surface);
                        if (ts != GDK_CURRENT_TIME) {
                            gdk_x11_surface_set_user_time(surface, ts);
                        }
                        const Atom active_atom = XInternAtom(xdisplay, "_NET_ACTIVE_WINDOW", False);
                        if (active_atom != None) {
                            XEvent ev{};
                            ev.xclient.type = ClientMessage;
                            ev.xclient.window = xid;
                            ev.xclient.message_type = active_atom;
                            ev.xclient.format = 32;
                            ev.xclient.data.l[0] = 1; // application source
                            ev.xclient.data.l[1] = static_cast<long>(ts);
                            ev.xclient.data.l[2] = 0;
                            XSendEvent(xdisplay, DefaultRootWindow(xdisplay), False,
                                       SubstructureRedirectMask | SubstructureNotifyMask, &ev);
                            XFlush(xdisplay);
                        }
                    }
                }
                G_GNUC_END_IGNORE_DEPRECATIONS
            }
            gtk_window_present(GTK_WINDOW(window));
        }
        if (draft_editor && !gtk_widget_has_focus(draft_editor)) {
            gtk_widget_grab_focus(draft_editor);
        }
    }

    void NotifyEditingStarted() {
        if (phase != Phase::kConfirmation || editing_started) return;
        editing_started = true;
        if (on_confirm_begin_editing) {
            on_confirm_begin_editing(confirmation_id);
        }
    }

    void TriggerConfirmCancel() {
        auto cb = on_confirm_cancel;
        const auto id = confirmation_id;
        if (cb) cb(id);
        if (phase == Phase::kConfirmation) {
            HideWindow();
        }
    }

    void EnsureWindow() {
        if (window) return;
        window = application ? gtk_application_window_new(application) : gtk_window_new();
        gtk_window_set_title(GTK_WINDOW(window), "VoiceStick Overlay");
        gtk_window_set_decorated(GTK_WINDOW(window), FALSE);
        gtk_window_set_resizable(GTK_WINDOW(window), FALSE);

        char cls[48] = {};
        std::snprintf(cls, sizeof(cls), "voicestick-ov-%p", static_cast<void*>(this));
        css_class_id = cls;
        for (char& ch : css_class_id) {
            if (!std::isalnum(static_cast<unsigned char>(ch)) && ch != '-') ch = '-';
        }
        gtk_widget_add_css_class(window, css_class_id.c_str());

        if (!css_provider) {
            css_provider = gtk_css_provider_new();
            if (auto* gdk_display = gdk_display_get_default()) {
                gtk_style_context_add_provider_for_display(
                    gdk_display, GTK_STYLE_PROVIDER(css_provider),
                    GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
            }
        }
        UpdateThemeCss();

        card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        gtk_widget_add_css_class(card, "voicestick-overlay-card");
        gtk_widget_set_halign(card, GTK_ALIGN_FILL);
        gtk_widget_set_valign(card, GTK_ALIGN_FILL);
        gtk_widget_set_hexpand(card, TRUE);
        gtk_widget_set_vexpand(card, TRUE);

        body_overlay = gtk_overlay_new();
        gtk_widget_set_halign(body_overlay, GTK_ALIGN_FILL);
        gtk_widget_set_valign(body_overlay, GTK_ALIGN_FILL);
        gtk_widget_set_hexpand(body_overlay, TRUE);
        gtk_widget_set_vexpand(body_overlay, TRUE);

        header_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        gtk_widget_set_halign(header_box, GTK_ALIGN_FILL);
        gtk_widget_set_valign(header_box, GTK_ALIGN_START);
        gtk_widget_set_margin_top(header_box, 8);
        gtk_widget_set_margin_start(header_box, 14);
        gtk_widget_set_margin_end(header_box, 14);
        gtk_widget_set_can_target(header_box, FALSE);

        device_status_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 5);
        gtk_widget_set_hexpand(device_status_box, TRUE);
        gtk_widget_set_halign(device_status_box, GTK_ALIGN_START);
        gtk_widget_set_valign(device_status_box, GTK_ALIGN_CENTER);

        device_status_label = gtk_label_new("");
        gtk_label_set_xalign(GTK_LABEL(device_status_label), 0.0f);
        gtk_label_set_ellipsize(GTK_LABEL(device_status_label), PANGO_ELLIPSIZE_END);
        gtk_widget_add_css_class(device_status_label, "voicestick-overlay-meta");

        battery_indicator = gtk_drawing_area_new();
        gtk_drawing_area_set_content_width(GTK_DRAWING_AREA(battery_indicator), kBatteryIconW);
        gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(battery_indicator), kBatteryIconH);
        gtk_widget_set_valign(battery_indicator, GTK_ALIGN_CENTER);
        gtk_widget_set_visible(battery_indicator, FALSE);
        gtk_drawing_area_set_draw_func(
            GTK_DRAWING_AREA(battery_indicator),
            [](GtkDrawingArea*, cairo_t* cr, int w, int h, gpointer data) {
                static_cast<Impl*>(data)->DrawBatteryIndicator(cr, w, h);
            },
            this, nullptr);

        gtk_box_append(GTK_BOX(device_status_box), device_status_label);
        gtk_box_append(GTK_BOX(device_status_box), battery_indicator);

        output_mode_label = gtk_label_new("");
        gtk_label_set_xalign(GTK_LABEL(output_mode_label), 1.0f);
        gtk_label_set_ellipsize(GTK_LABEL(output_mode_label), PANGO_ELLIPSIZE_END);
        gtk_widget_add_css_class(output_mode_label, "voicestick-overlay-meta");

        gtk_box_append(GTK_BOX(header_box), device_status_box);
        gtk_box_append(GTK_BOX(header_box), output_mode_label);

        body_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
        gtk_widget_set_valign(body_box, GTK_ALIGN_CENTER);
        gtk_widget_set_vexpand(body_box, TRUE);
        gtk_widget_set_margin_top(body_box, 22);
        gtk_widget_set_margin_bottom(body_box, 22);
        gtk_widget_set_margin_start(body_box, kHorizontalPad);
        gtk_widget_set_margin_end(body_box, kHorizontalPad);

        wave_layer = gtk_drawing_area_new();
        gtk_widget_set_halign(wave_layer, GTK_ALIGN_FILL);
        gtk_widget_set_valign(wave_layer, GTK_ALIGN_FILL);
        gtk_widget_set_hexpand(wave_layer, TRUE);
        gtk_widget_set_vexpand(wave_layer, TRUE);
        gtk_widget_set_can_target(wave_layer, FALSE);
        gtk_drawing_area_set_draw_func(
            GTK_DRAWING_AREA(wave_layer),
            [](GtkDrawingArea*, cairo_t* cr, int w, int h, gpointer data) {
                static_cast<Impl*>(data)->DrawWave(cr, w, h);
            },
            this, nullptr);

        text_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
        gtk_widget_set_hexpand(text_box, TRUE);
        gtk_widget_set_valign(text_box, GTK_ALIGN_CENTER);

        preview_scroller = gtk_scrolled_window_new();
        gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(preview_scroller), GTK_POLICY_NEVER, GTK_POLICY_EXTERNAL);
        gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(preview_scroller), TRUE);
        gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(preview_scroller), 0);
        gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(preview_scroller), max_body_h - 48);
        gtk_scrolled_window_set_kinetic_scrolling(GTK_SCROLLED_WINDOW(preview_scroller), FALSE);
        gtk_scrolled_window_set_overlay_scrolling(GTK_SCROLLED_WINDOW(preview_scroller), FALSE);
        gtk_widget_set_focusable(preview_scroller, FALSE);
        gtk_widget_set_hexpand(preview_scroller, TRUE);
        gtk_widget_add_css_class(preview_scroller, "voicestick-overlay-preview-scroller");

        text_label = gtk_label_new("");
        gtk_label_set_wrap(GTK_LABEL(text_label), TRUE);
        gtk_label_set_wrap_mode(GTK_LABEL(text_label), PANGO_WRAP_WORD_CHAR);
        gtk_label_set_justify(GTK_LABEL(text_label), GTK_JUSTIFY_CENTER);
        gtk_label_set_xalign(GTK_LABEL(text_label), 0.5f);
        gtk_widget_set_hexpand(text_label, TRUE);
        gtk_widget_add_css_class(text_label, "voicestick-overlay-text");
        gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(preview_scroller), text_label);

        hint_label = gtk_label_new("");
        gtk_label_set_wrap(GTK_LABEL(hint_label), TRUE);
        gtk_label_set_justify(GTK_LABEL(hint_label), GTK_JUSTIFY_CENTER);
        gtk_label_set_xalign(GTK_LABEL(hint_label), 0.5f);
        gtk_widget_add_css_class(hint_label, "voicestick-overlay-hint");
        gtk_widget_set_visible(hint_label, FALSE);

        draft_scroller = gtk_scrolled_window_new();
        gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(draft_scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
        gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(draft_scroller), 0);
        gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(draft_scroller), 200);
        gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(draft_scroller), TRUE);
        gtk_widget_set_focusable(draft_scroller, FALSE);
        gtk_widget_set_hexpand(draft_scroller, TRUE);
        gtk_widget_set_valign(draft_scroller, GTK_ALIGN_CENTER);
        gtk_widget_set_visible(draft_scroller, FALSE);

        draft_editor = gtk_text_view_new();
        gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(draft_editor), GTK_WRAP_WORD_CHAR);
        gtk_text_view_set_justification(GTK_TEXT_VIEW(draft_editor), GTK_JUSTIFY_CENTER);
        gtk_text_view_set_accepts_tab(GTK_TEXT_VIEW(draft_editor), FALSE);
        gtk_widget_add_css_class(draft_editor, "voicestick-overlay-editor");
        gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(draft_scroller), draft_editor);

        gtk_box_append(GTK_BOX(text_box), preview_scroller);
        gtk_box_append(GTK_BOX(text_box), hint_label);
        gtk_box_append(GTK_BOX(text_box), draft_scroller);
        gtk_box_append(GTK_BOX(body_box), text_box);
        gtk_overlay_set_child(GTK_OVERLAY(body_overlay), body_box);
        gtk_overlay_add_overlay(GTK_OVERLAY(body_overlay), wave_layer);
        gtk_overlay_add_overlay(GTK_OVERLAY(body_overlay), header_box);
        gtk_box_append(GTK_BOX(card), body_overlay);

        confirm_footer = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
        gtk_widget_set_margin_start(confirm_footer, 24);
        gtk_widget_set_margin_end(confirm_footer, 24);
        gtk_widget_set_margin_bottom(confirm_footer, 12);
        gtk_widget_set_visible(confirm_footer, FALSE);

        confirm_failure_label = gtk_label_new("Click an input field, then Paste Here.");
        gtk_label_set_xalign(GTK_LABEL(confirm_failure_label), 1.0f);
        gtk_label_set_wrap(GTK_LABEL(confirm_failure_label), TRUE);
        gtk_widget_add_css_class(confirm_failure_label, "voicestick-overlay-failure");
        gtk_widget_set_visible(confirm_failure_label, FALSE);
        gtk_box_append(GTK_BOX(confirm_footer), confirm_failure_label);

        auto* actions = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
        gtk_widget_set_halign(actions, GTK_ALIGN_END);
        confirm_cancel_button = gtk_button_new();
        gtk_widget_add_css_class(confirm_cancel_button, "voicestick-overlay-cancel");
        confirm_send_button = gtk_button_new();
        gtk_widget_add_css_class(confirm_send_button, "voicestick-overlay-send");
        gtk_box_append(GTK_BOX(actions), confirm_cancel_button);
        gtk_box_append(GTK_BOX(actions), confirm_send_button);
        gtk_box_append(GTK_BOX(confirm_footer), actions);
        gtk_box_append(GTK_BOX(card), confirm_footer);

        // Fixed-size transparent canvas so growing the card inside the overlay
        // never resizes or moves the X11/GTK window (eliminates resize flicker).
        canvas_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        gtk_widget_set_hexpand(canvas_box, TRUE);
        gtk_widget_set_vexpand(canvas_box, TRUE);
        gtk_box_append(GTK_BOX(canvas_box), card);

        canvas_scroller = gtk_scrolled_window_new();
        gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(canvas_scroller), GTK_POLICY_EXTERNAL, GTK_POLICY_EXTERNAL);
        gtk_scrolled_window_set_propagate_natural_width(GTK_SCROLLED_WINDOW(canvas_scroller), FALSE);
        gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(canvas_scroller), FALSE);
        gtk_scrolled_window_set_kinetic_scrolling(GTK_SCROLLED_WINDOW(canvas_scroller), FALSE);
        gtk_scrolled_window_set_overlay_scrolling(GTK_SCROLLED_WINDOW(canvas_scroller), FALSE);
        // Keep canvas_scroller itself unfocusable without disabling can-focus for
        // its entire descendant subtree (which would block draft_editor focus in GTK4).
        gtk_widget_set_focusable(canvas_scroller, FALSE);
        gtk_widget_add_css_class(canvas_scroller, "voicestick-overlay-canvas");
        gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(canvas_scroller), canvas_box);

        gtk_window_set_child(GTK_WINDOW(window), canvas_scroller);
        ApplyCanvasSize(true);

        auto* buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(draft_editor));
        g_signal_connect(buffer, "changed", reinterpret_cast<GCallback>(+[](GtkTextBuffer*, gpointer data) {
            auto* self = static_cast<Impl*>(data);
            if (!self->setting_draft_programmatically) {
                self->NotifyEditingStarted();
            }
            self->UpdateConfirmButtons();
        }), this);

        auto* editor_click = gtk_gesture_click_new();
        gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(editor_click), 0);
        gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(editor_click), GTK_PHASE_CAPTURE);
        g_signal_connect(editor_click, "pressed",
                         reinterpret_cast<GCallback>(+[](GtkGestureClick* gesture, int, double, double, gpointer data) {
                             auto* self = static_cast<Impl*>(data);
                             self->ActivateForEditing(
                                 gtk_event_controller_get_current_event_time(GTK_EVENT_CONTROLLER(gesture)));
                             self->NotifyEditingStarted();
                         }),
                         this);
        gtk_widget_add_controller(draft_editor, GTK_EVENT_CONTROLLER(editor_click));

        auto* editor_key = gtk_event_controller_key_new();
        gtk_event_controller_set_propagation_phase(editor_key, GTK_PHASE_CAPTURE);
        g_signal_connect(editor_key, "key-pressed",
                         reinterpret_cast<GCallback>(+[](GtkEventControllerKey*, guint keyval, guint,
                                                         GdkModifierType state, gpointer data) -> gboolean {
                             const bool is_escape = keyval == GDK_KEY_Escape;
                             const bool is_ctrl_enter =
                                 (keyval == GDK_KEY_Return || keyval == GDK_KEY_KP_Enter) &&
                                 (state & GDK_CONTROL_MASK) != 0;
                             if (!is_escape && !is_ctrl_enter) {
                                 static_cast<Impl*>(data)->NotifyEditingStarted();
                             }
                             return FALSE;
                         }),
                         this);
        gtk_widget_add_controller(draft_editor, editor_key);

        g_signal_connect(confirm_cancel_button, "clicked", reinterpret_cast<GCallback>(+[](GtkButton*, gpointer data) {
            static_cast<Impl*>(data)->TriggerConfirmCancel();
        }), this);
        g_signal_connect(confirm_send_button, "clicked", reinterpret_cast<GCallback>(+[](GtkButton*, gpointer data) {
            static_cast<Impl*>(data)->TriggerConfirmSend();
        }), this);

        auto* key_controller = gtk_event_controller_key_new();
        gtk_event_controller_set_propagation_phase(key_controller, GTK_PHASE_CAPTURE);
        g_signal_connect(key_controller, "key-pressed",
                         reinterpret_cast<GCallback>(+[](GtkEventControllerKey*, guint keyval, guint,
                                                         GdkModifierType state, gpointer data) -> gboolean {
                             auto* self = static_cast<Impl*>(data);
                             if (self->phase != Phase::kConfirmation) return FALSE;
                             if (keyval == GDK_KEY_Escape) {
                                 self->TriggerConfirmCancel();
                                 return TRUE;
                             }
                             if ((keyval == GDK_KEY_Return || keyval == GDK_KEY_KP_Enter) &&
                                 (state & GDK_CONTROL_MASK) != 0) {
                                 self->TriggerConfirmSend();
                                 return TRUE;
                             }
                             return FALSE;
                         }),
                         this);
        gtk_widget_add_controller(window, key_controller);

        g_signal_connect(window, "realize", reinterpret_cast<GCallback>(+[](GtkWidget*, gpointer data) {
            auto* self = static_cast<Impl*>(data);
            self->ApplyWindowHintsAndPosition();
        }), this);
        g_signal_connect(window, "map", reinterpret_cast<GCallback>(+[](GtkWidget*, gpointer data) {
            auto* self = static_cast<Impl*>(data);
            self->ApplyWindowHintsAndPosition();
            self->ScheduleRepositionIdle();
        }), this);
        g_signal_connect(window, "close-request", reinterpret_cast<GCallback>(+[](GtkWindow*, gpointer data) -> gboolean {
            auto* self = static_cast<Impl*>(data);
            if (!self->suppress_close_cancel && self->phase == Phase::kConfirmation) {
                self->TriggerConfirmCancel();
            } else {
                self->HideWindow();
            }
            return TRUE;
        }), this);

        UpdateHeaderLabels();
        UpdateConfirmButtons();
    }

    void ResetGeometry() {
        StopResizeAnimation();
        floor_card_w = 0;
        floor_body_h = 0;
        have_canvas_anchor = false;
        have_card_anchor = false;
        have_cur_rect = false;
    }

    void SetCardRectMargins(int x, int y, int w, int h) {
        if (!card) return;
        gtk_widget_set_margin_start(card, std::max(0, x));
        gtk_widget_set_margin_end(card, std::max(0, canvas_w - x - w));
        gtk_widget_set_margin_top(card, std::max(0, y));
        gtk_widget_set_margin_bottom(card, std::max(0, canvas_h - y - h));
    }

    void MeasureLabelText(const std::string& value, int wrap_width, int& out_w, int& out_h) const {
        if (text_label) {
            const std::string sample = value.empty() ? " " : value;
            PangoLayout* layout = gtk_widget_create_pango_layout(text_label, sample.c_str());
            if (wrap_width > 0) {
                pango_layout_set_width(layout, wrap_width * PANGO_SCALE);
                pango_layout_set_wrap(layout, PANGO_WRAP_WORD_CHAR);
            } else {
                pango_layout_set_width(layout, -1);
            }
            pango_layout_get_pixel_size(layout, &out_w, &out_h);
            g_object_unref(layout);
            return;
        }
        MeasurePangoText(value, wrap_width, out_w, out_h);
    }

    void StopResizeAnimation() {
        if (resize_tick_id) {
            if (card) gtk_widget_remove_tick_callback(card, resize_tick_id);
            resize_tick_id = 0;
        }
    }

    void StopFadeAnimation() {
        if (fade_tick_id) {
            if (card) gtk_widget_remove_tick_callback(card, fade_tick_id);
            fade_tick_id = 0;
        }
        is_fading_out = false;
    }

    void StartFade(double target_opacity, bool hide_on_finish) {
        if (!card) return;
        StopFadeAnimation();
        fade_from = card_opacity;
        fade_to = target_opacity;
        is_fading_out = hide_on_finish;
        fade_start_us = g_get_monotonic_time();
        if (std::abs(fade_to - fade_from) < 0.005) {
            card_opacity = fade_to;
            gtk_widget_set_opacity(card, card_opacity);
            if (hide_on_finish) {
                CompleteHideNow();
            }
            return;
        }
        fade_tick_id = gtk_widget_add_tick_callback(
            card,
            [](GtkWidget* widget, GdkFrameClock*, gpointer data) -> gboolean {
                auto* self = static_cast<Impl*>(data);
                const gint64 elapsed = std::max<gint64>(0, g_get_monotonic_time() - self->fade_start_us);
                const double t = std::min(1.0, static_cast<double>(elapsed) / static_cast<double>(kFadeDurationUs));
                const double e = EaseOutCubic(t);
                self->card_opacity = self->fade_from + (self->fade_to - self->fade_from) * e;
                gtk_widget_set_opacity(widget, self->card_opacity);
                if (t >= 1.0) {
                    self->fade_tick_id = 0;
                    self->card_opacity = self->fade_to;
                    gtk_widget_set_opacity(widget, self->card_opacity);
                    if (self->is_fading_out) {
                        self->is_fading_out = false;
                        self->CompleteHideNow();
                    }
                    return G_SOURCE_REMOVE;
                }
                return G_SOURCE_CONTINUE;
            },
            this, nullptr);
    }

    void CompleteHideNow() {
        StopWaveAnimation();
        StopResizeAnimation();
        StopFadeAnimation();
        ResetGeometry();
        phase = Phase::kPreview;
        use_current_field = false;
        editing_started = false;
        target_level = 0.0;
        level = 0.0;
        wave_phase = 0.0;
        dock_progress = 0.0;
        target_dock_progress = 0.0;
        countdown_morph = 0.0;
        card_opacity = 0.0;
        if (card) gtk_widget_set_opacity(card, 0.0);
        if (window) {
            gtk_window_set_focus(GTK_WINDOW(window), nullptr);
            suppress_close_cancel = true;
            gtk_widget_set_visible(window, FALSE);
            suppress_close_cancel = false;
        }
    }

    void ApplyCanvasSize(bool force) {
        GdkRectangle mon{};
        GetPrimaryMonitorGeometry(mon);
        const int next_w = std::min(kMaxLogicalW, std::max(kMinConfirmW, mon.width - 48));
        constexpr int kScreenMargin = 28;
        const int next_max_body_h = std::max(
            kMinBodyH,
            mon.height - std::max(120, kScreenMargin * 2 + kConfirmFailureFooterH));
        const int next_h = std::min(mon.height - kScreenMargin * 2, next_max_body_h + kConfirmFailureFooterH);
        const bool changed = force || (next_w != canvas_w || next_h != canvas_h || next_max_body_h != max_body_h);
        canvas_w = next_w;
        max_body_h = next_max_body_h;
        canvas_h = next_h;
        if (!changed) return;

        have_canvas_anchor = false;
        if (preview_scroller) {
            gtk_scrolled_window_set_max_content_height(
                GTK_SCROLLED_WINDOW(preview_scroller), std::max(48, max_body_h - 48));
        }
        if (canvas_scroller) {
            gtk_scrolled_window_set_max_content_width(GTK_SCROLLED_WINDOW(canvas_scroller), -1);
            gtk_scrolled_window_set_min_content_width(GTK_SCROLLED_WINDOW(canvas_scroller), canvas_w);
            gtk_scrolled_window_set_max_content_width(GTK_SCROLLED_WINDOW(canvas_scroller), canvas_w);
            gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(canvas_scroller), -1);
            gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(canvas_scroller), canvas_h);
            gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(canvas_scroller), canvas_h);
            gtk_widget_set_size_request(canvas_scroller, canvas_w, canvas_h);
        }
        if (window) {
            gtk_window_set_default_size(GTK_WINDOW(window), canvas_w, canvas_h);
        }
    }

    void ApplyCardMargins() {
        if (!card) return;
        const int max_body_band = std::min(max_body_h, std::max(kMinBodyH, canvas_h - kConfirmFailureFooterH));
        int local_x = 0;
        int local_y = 0;
        switch (position) {
        case OverlayPosition::kTopLeft:
            local_x = 0;
            local_y = 0;
            break;
        case OverlayPosition::kTopRight:
            local_x = std::max(0, canvas_w - card_w);
            local_y = 0;
            break;
        case OverlayPosition::kBottomLeft:
            local_x = 0;
            local_y = std::max(0, canvas_h - total_h);
            break;
        case OverlayPosition::kBottomRight:
            local_x = std::max(0, canvas_w - card_w);
            local_y = std::max(0, canvas_h - total_h);
            break;
        case OverlayPosition::kCenter:
        default:
            local_x = std::max(0, (canvas_w - card_w) / 2);
            if (phase == Phase::kConfirmation && have_card_anchor) {
                local_y = std::clamp(card_local_y, 0, std::max(0, canvas_h - total_h));
            } else {
                local_y = std::clamp((max_body_band - body_h) / 2, 0, std::max(0, canvas_h - total_h));
            }
            break;
        }
        card_local_x = local_x;
        card_local_y = local_y;
        have_card_anchor = true;

        const bool can_animate =
            have_cur_rect && window && gtk_widget_get_visible(window) && !is_fading_out &&
            phase != Phase::kConfirmation;
        if (!can_animate) {
            StopResizeAnimation();
            cur_x = static_cast<double>(card_local_x);
            cur_y = static_cast<double>(card_local_y);
            cur_w = static_cast<double>(card_w);
            cur_h = static_cast<double>(total_h);
            have_cur_rect = true;
            SetCardRectMargins(card_local_x, card_local_y, card_w, total_h);
            return;
        }

        // Snap width/x immediately so GtkLabel wraps directly at the target
        // width without temporarily overflowing into extra lines mid-animation,
        // and smoothly animate height/y transitions.
        cur_x = static_cast<double>(card_local_x);
        cur_w = static_cast<double>(card_w);

        if (resize_tick_id != 0 &&
            std::abs(resize_to_y - card_local_y) < 0.5 &&
            std::abs(resize_to_h - total_h) < 0.5) {
            resize_from_x = cur_x;
            resize_to_x = cur_x;
            resize_from_w = cur_w;
            resize_to_w = cur_w;
            SetCardRectMargins(
                card_local_x,
                static_cast<int>(std::lround(cur_y)),
                card_w,
                static_cast<int>(std::lround(cur_h)));
            return;
        }

        const bool changed =
            std::abs(cur_y - card_local_y) >= 0.5 ||
            std::abs(cur_h - total_h) >= 0.5;
        if (!changed) {
            StopResizeAnimation();
            cur_y = static_cast<double>(card_local_y);
            cur_h = static_cast<double>(total_h);
            SetCardRectMargins(card_local_x, card_local_y, card_w, total_h);
            return;
        }

        StopResizeAnimation();
        resize_from_x = cur_x;
        resize_from_y = cur_y;
        resize_from_w = cur_w;
        resize_from_h = cur_h;
        resize_to_x = static_cast<double>(card_local_x);
        resize_to_y = static_cast<double>(card_local_y);
        resize_to_w = static_cast<double>(card_w);
        resize_to_h = static_cast<double>(total_h);
        SetCardRectMargins(
            card_local_x,
            static_cast<int>(std::lround(cur_y)),
            card_w,
            static_cast<int>(std::lround(cur_h)));
        resize_start_us = g_get_monotonic_time();
        resize_tick_id = gtk_widget_add_tick_callback(
            card,
            [](GtkWidget*, GdkFrameClock*, gpointer data) -> gboolean {
                auto* self = static_cast<Impl*>(data);
                const gint64 elapsed = std::max<gint64>(0, g_get_monotonic_time() - self->resize_start_us);
                const double t = std::min(1.0, static_cast<double>(elapsed) / static_cast<double>(kResizeDurationUs));
                const double e = EaseOutCubic(t);
                self->cur_x = self->resize_from_x + (self->resize_to_x - self->resize_from_x) * e;
                self->cur_y = self->resize_from_y + (self->resize_to_y - self->resize_from_y) * e;
                self->cur_w = self->resize_from_w + (self->resize_to_w - self->resize_from_w) * e;
                self->cur_h = self->resize_from_h + (self->resize_to_h - self->resize_from_h) * e;
                self->SetCardRectMargins(
                    static_cast<int>(std::lround(self->cur_x)),
                    static_cast<int>(std::lround(self->cur_y)),
                    static_cast<int>(std::lround(self->cur_w)),
                    static_cast<int>(std::lround(self->cur_h)));
                if (t >= 1.0) {
                    self->resize_tick_id = 0;
                    self->cur_x = self->resize_to_x;
                    self->cur_y = self->resize_to_y;
                    self->cur_w = self->resize_to_w;
                    self->cur_h = self->resize_to_h;
                    return G_SOURCE_REMOVE;
                }
                return G_SOURCE_CONTINUE;
            },
            this, nullptr);
    }

    bool ComputeDimensions(const std::string& value, bool keep_existing_body) {
        ApplyCanvasSize(false);
        const int max_w = canvas_w;
        const int side_chrome = kHorizontalPad * 2;
        const int prev_w = card_w;
        const int prev_total_h = total_h;
        const int prev_x = card_local_x;
        const int prev_y = card_local_y;

        if (!keep_existing_body) {
            int single_w = 0, single_h = 0;
            MeasureLabelText(value, 0, single_w, single_h);

            // Snap to 3 discrete width tiers so streaming partials stay calm
            // inside the fixed-size transparent canvas.
            const int minimum = phase == Phase::kConfirmation ? kMinConfirmW : kMinLogicalW;
            const int tier1 = std::min(max_w, minimum);
            const int tier2 = std::min(max_w, kMiddleLogicalW);
            const int tier3 = max_w;
            const int needed_w = single_w + side_chrome;
            int w = tier3;
            if (needed_w <= tier1) {
                w = tier1;
            } else if (needed_w <= tier2) {
                w = tier2;
            }
            if (floor_card_w > 0) {
                w = std::max(w, floor_card_w);
            }
            w = std::min(w, canvas_w);

            const int wrap_w = std::max(120, w - side_chrome);
            int text_w = single_w, text_h = single_h;
            if (single_w > wrap_w || value.find('\n') != std::string::npos) {
                MeasureLabelText(value, wrap_w, text_w, text_h);
            }
            const int hint_h = hint.empty() ? 0 : 22;
            int h = std::clamp(text_h + hint_h + 60, kMinBodyH, max_body_h);
            if (floor_body_h > 0) {
                h = std::max(h, floor_body_h);
            }
            card_w = w;
            body_h = std::min(h, std::max(kMinBodyH, canvas_h - kConfirmFailureFooterH));
            floor_card_w = card_w;
            floor_body_h = body_h;
        } else {
            if (phase == Phase::kConfirmation) {
                card_w = std::min(canvas_w, std::max(card_w, kMinConfirmW));
                const int wrap_w = std::max(120, card_w - side_chrome);
                int text_w = 0, text_h = 0;
                MeasureLabelText(value, wrap_w, text_w, text_h);
                const int min_confirm_body_h = std::clamp(text_h + 60, kMinBodyH, max_body_h);
                body_h = std::min(std::max(body_h, min_confirm_body_h),
                                  std::max(kMinBodyH, canvas_h - kConfirmFailureFooterH));
                floor_body_h = std::max(floor_body_h, body_h);
            }
        }

        const int footer_h = (phase == Phase::kConfirmation)
                                 ? (use_current_field ? kConfirmFailureFooterH : kConfirmFooterH)
                                 : 0;
        total_h = std::min(canvas_h, body_h + footer_h);

        if (draft_scroller && phase == Phase::kConfirmation) {
            const int wrap_w = std::max(120, card_w - side_chrome);
            int draft_w = 0, draft_h = 0;
            MeasureLabelText(value, wrap_w, draft_w, draft_h);
            const int max_editor_h = std::clamp(body_h - 44, 48, max_body_h - 44);
            const int min_editor_h = std::clamp(draft_h + 16, 48, max_editor_h);
            gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(draft_scroller), -1);
            gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(draft_scroller), min_editor_h);
            gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(draft_scroller), max_editor_h);
        }
        ApplyCardMargins();
        return (card_w != prev_w || total_h != prev_total_h || card_local_x != prev_x || card_local_y != prev_y);
    }

    void ComputeCanvasPlacement(int& out_x, int& out_y) {
        GdkRectangle mon{};
        GetPrimaryMonitorGeometry(mon);
        constexpr int margin_x = 24;
        constexpr int margin_y = 48;
        const int max_body_band = std::min(max_body_h, std::max(kMinBodyH, canvas_h - kConfirmFailureFooterH));

        int x = mon.x + (mon.width - canvas_w) / 2;
        int y = mon.y + (mon.height - max_body_band) / 2;
        switch (position) {
        case OverlayPosition::kTopLeft:
            x = mon.x + margin_x;
            y = mon.y + margin_y;
            break;
        case OverlayPosition::kTopRight:
            x = mon.x + mon.width - canvas_w - margin_x;
            y = mon.y + margin_y;
            break;
        case OverlayPosition::kBottomLeft:
            x = mon.x + margin_x;
            y = mon.y + mon.height - canvas_h - margin_y;
            break;
        case OverlayPosition::kBottomRight:
            x = mon.x + mon.width - canvas_w - margin_x;
            y = mon.y + mon.height - canvas_h - margin_y;
            break;
        case OverlayPosition::kCenter:
        default:
            break;
        }
        const int max_x = mon.x + std::max(0, mon.width - canvas_w - margin_x);
        const int max_y = mon.y + std::max(0, mon.height - canvas_h - margin_y);
        x = std::clamp(x, mon.x + margin_x, std::max(mon.x + margin_x, max_x));
        y = std::clamp(y, mon.y + margin_y, std::max(mon.y + margin_y, max_y));
        have_canvas_anchor = true;
        out_x = x;
        out_y = y;
    }

    void UpdateInputMaskAndFocus() {
        if (!window) return;
        GdkSurface* surface = gtk_native_get_surface(GTK_NATIVE(window));
        if (!surface) return;

        const bool interactive = (phase == Phase::kConfirmation);
        if (interactive) {
            cairo_rectangle_int_t rect = {card_local_x, card_local_y, card_w, total_h};
            cairo_region_t* region = cairo_region_create_rectangle(&rect);
            gdk_surface_set_input_region(surface, region);
            cairo_region_destroy(region);
        } else {
            cairo_region_t* empty = cairo_region_create();
            gdk_surface_set_input_region(surface, empty);
            cairo_region_destroy(empty);
        }

        G_GNUC_BEGIN_IGNORE_DEPRECATIONS
        if (!GDK_IS_X11_SURFACE(surface)) return;
        Display* xdisplay = gdk_x11_display_get_xdisplay(gdk_surface_get_display(surface));
        const Window xid = gdk_x11_surface_get_xid(surface);
        if (!xdisplay || !xid) return;

        const int scale = std::max(1, gdk_surface_get_scale_factor(surface));
        if (interactive) {
            XRectangle xrect{};
            xrect.x = static_cast<short>(card_local_x * scale);
            xrect.y = static_cast<short>(card_local_y * scale);
            xrect.width = static_cast<unsigned short>(std::max(1, card_w * scale));
            xrect.height = static_cast<unsigned short>(std::max(1, total_h * scale));
            XShapeCombineRectangles(xdisplay, xid, ShapeInput, 0, 0, &xrect, 1, ShapeSet, YXBanded);
        } else {
            XShapeCombineRectangles(xdisplay, xid, ShapeInput, 0, 0, nullptr, 0, ShapeSet, Unsorted);
        }

        XWMHints* existing_hints = XGetWMHints(xdisplay, xid);
        XWMHints wm_hints{};
        if (existing_hints) {
            wm_hints = *existing_hints;
            XFree(existing_hints);
        }
        wm_hints.flags |= InputHint;
        wm_hints.input = interactive ? True : False;
        XSetWMHints(xdisplay, xid, &wm_hints);
        XFlush(xdisplay);
        G_GNUC_END_IGNORE_DEPRECATIONS
    }

    void ApplyWindowHintsAndPosition() {
        if (!window) return;
        GdkSurface* surface = gtk_native_get_surface(GTK_NATIVE(window));
        if (!surface) return;

        UpdateInputMaskAndFocus();

        G_GNUC_BEGIN_IGNORE_DEPRECATIONS
        if (!GDK_IS_X11_SURFACE(surface)) return;
        Display* xdisplay = gdk_x11_display_get_xdisplay(gdk_surface_get_display(surface));
        const Window xid = gdk_x11_surface_get_xid(surface);
        if (!xdisplay || !xid) return;

        gdk_x11_surface_set_skip_taskbar_hint(surface, TRUE);
        gdk_x11_surface_set_skip_pager_hint(surface, TRUE);
        if (!editing_started && !gtk_window_is_active(GTK_WINDOW(window))) {
            gdk_x11_surface_set_user_time(surface, 0);
        }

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
                ev.xclient.data.l[0] = 1; // _NET_WM_STATE_ADD
                ev.xclient.data.l[1] = static_cast<long>(a);
                ev.xclient.data.l[2] = static_cast<long>(b);
                ev.xclient.data.l[3] = 2;
                XSendEvent(xdisplay, root, False,
                           SubstructureRedirectMask | SubstructureNotifyMask, &ev);
            };
            send_state(state_above, state_sticky);
            send_state(state_skip_taskbar, state_skip_pager);
        }

        int logical_x = 0, logical_y = 0;
        ComputeCanvasPlacement(logical_x, logical_y);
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

    void ScrollPreviewToBottom() {
        if (!preview_scroller) return;
        if (GtkAdjustment* vadj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(preview_scroller))) {
            const double upper = gtk_adjustment_get_upper(vadj);
            const double page = gtk_adjustment_get_page_size(vadj);
            gtk_adjustment_set_value(vadj, std::max(0.0, upper - page));
        }
    }

    void ShowNonInteractive(IndicatorMode mode, const std::string& value, const std::string& hint_text,
                            bool show_output_mode) {
        EnsureWindow();
        const bool was_visible = gtk_widget_get_visible(window);
        const bool was_fading_out = is_fading_out;
        const bool was_confirmation = (phase == Phase::kConfirmation);
        if (was_fading_out) {
            StopFadeAnimation();
        }
        phase = (mode == IndicatorMode::kCountdown) ? Phase::kCountdown : Phase::kPreview;
        indicator_mode = mode;
        text = value;
        hint = hint_text;
        active_output_mode_text = show_output_mode ? output_mode_text : "";
        use_current_field = false;

        if (mode == IndicatorMode::kListening) {
            target_dock_progress = text.empty() ? 0.0 : 1.0;
        } else if (mode == IndicatorMode::kCountdown) {
            target_dock_progress = 1.0;
        } else if (mode == IndicatorMode::kError) {
            dock_progress = 1.0;
            target_dock_progress = 1.0;
        }

        gtk_widget_set_visible(confirm_footer, FALSE);
        gtk_widget_set_visible(confirm_failure_label, FALSE);
        gtk_widget_set_visible(draft_scroller, FALSE);
        gtk_widget_set_visible(preview_scroller, !text.empty());
        gtk_label_set_text(GTK_LABEL(text_label), text.c_str());
        gtk_label_set_text(GTK_LABEL(hint_label), hint.c_str());
        gtk_widget_set_visible(hint_label, !hint.empty());

        const bool show_wave = (mode == IndicatorMode::kListening ||
                                mode == IndicatorMode::kCountdown ||
                                mode == IndicatorMode::kError);
        if (wave_layer) {
            gtk_widget_set_visible(wave_layer, show_wave);
        }

        UpdateHeaderLabels();
        ComputeDimensions(text, false);
        ScrollPreviewToBottom();

        if (mode == IndicatorMode::kListening || mode == IndicatorMode::kCountdown) {
            StartWaveAnimation();
            if (wave_layer) gtk_widget_queue_draw(wave_layer);
        } else {
            StopWaveAnimation();
            if (wave_layer) gtk_widget_queue_draw(wave_layer);
        }

        if (!gtk_widget_get_realized(window)) {
            gtk_widget_realize(window);
        }
        if (!was_visible || !have_canvas_anchor) {
            ApplyWindowHintsAndPosition();
            if (!was_visible) {
                card_opacity = 0.0;
                if (card) gtk_widget_set_opacity(card, 0.0);
                gtk_widget_set_visible(window, TRUE);
            }
            StartFade(1.0, false);
            ScheduleRepositionIdle();
        } else {
            if (was_fading_out || card_opacity < 0.995) {
                StartFade(1.0, false);
            }
            if (was_confirmation) {
                UpdateInputMaskAndFocus();
            }
        }
    }

    void ShowConfirmation(std::uint64_t id,
                          const std::string& value,
                          const ConfirmationShortcuts& next_shortcuts,
                          std::function<void(std::uint64_t, std::string, bool)> on_send,
                          std::function<void(std::uint64_t)> on_cancel,
                          std::function<void(std::uint64_t)> on_begin_editing) {
        CancelTimers();
        EnsureWindow();
        const bool was_visible = gtk_widget_get_visible(window);
        const bool was_fading_out = is_fading_out;
        if (was_fading_out) {
            StopFadeAnimation();
        }
        const bool keep_body = (phase == Phase::kCountdown && was_visible && !was_fading_out);
        if (phase != Phase::kCountdown) {
            countdown_progress = 1.0;
        }
        phase = Phase::kConfirmation;
        indicator_mode = IndicatorMode::kPaused;
        StopWaveAnimation();
        if (wave_layer) gtk_widget_set_visible(wave_layer, FALSE);

        confirmation_id = id;
        shortcuts = next_shortcuts;
        use_current_field = false;
        editing_started = false;
        on_confirm_send = std::move(on_send);
        on_confirm_cancel = std::move(on_cancel);
        on_confirm_begin_editing = std::move(on_begin_editing);
        text = value;
        hint.clear();
        active_output_mode_text.clear();

        auto* buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(draft_editor));
        setting_draft_programmatically = true;
        gtk_text_buffer_set_text(buffer, value.c_str(), -1);
        GtkTextIter start;
        gtk_text_buffer_get_start_iter(buffer, &start);
        gtk_text_buffer_place_cursor(buffer, &start);
        setting_draft_programmatically = false;

        gtk_widget_set_visible(preview_scroller, FALSE);
        gtk_widget_set_visible(hint_label, FALSE);
        gtk_widget_set_visible(draft_scroller, TRUE);
        gtk_widget_set_visible(confirm_failure_label, FALSE);
        gtk_widget_set_visible(confirm_footer, TRUE);

        UpdateHeaderLabels();
        UpdateConfirmButtons();
        ComputeDimensions(value, keep_body);

        if (!gtk_widget_get_realized(window)) {
            gtk_widget_realize(window);
        }
        if (!was_visible || !have_canvas_anchor) {
            ApplyWindowHintsAndPosition();
            if (!was_visible) {
                card_opacity = 0.0;
                if (card) gtk_widget_set_opacity(card, 0.0);
                gtk_widget_set_visible(window, TRUE);
            }
            StartFade(1.0, false);
            ScheduleRepositionIdle();
        } else {
            if (was_fading_out || card_opacity < 0.995) {
                StartFade(1.0, false);
            }
            UpdateInputMaskAndFocus();
        }
    }

    void HideWindow() {
        CancelTimers();
        StopWaveAnimation();
        if (!window || !gtk_widget_get_visible(window)) {
            CompleteHideNow();
            return;
        }
        // Release focus immediately when leaving interactive confirmation so
        // pasting returns to the previously focused app without delay.
        if (phase == Phase::kConfirmation) {
            CompleteHideNow();
            return;
        }
        StartFade(0.0, true);
    }

    void CancelTimers() {
        if (hide_timeout) {
            g_source_remove(hide_timeout);
            hide_timeout = 0;
        }
        if (countdown_source) {
            g_source_remove(countdown_source);
            countdown_source = 0;
        }
        if (partial_source) {
            g_source_remove(partial_source);
            partial_source = 0;
        }
        if (reposition_idle) {
            g_source_remove(reposition_idle);
            reposition_idle = 0;
        }
        pending_partial.clear();
    }

    void Shutdown() {
        CancelTimers();
        StopWaveAnimation();
        StopResizeAnimation();
        StopFadeAnimation();
        if (window) {
            suppress_close_cancel = true;
            gtk_window_destroy(GTK_WINDOW(window));
            window = nullptr;
            canvas_scroller = nullptr;
            canvas_box = nullptr;
            card = nullptr;
            body_overlay = nullptr;
            header_box = nullptr;
            device_status_box = nullptr;
            device_status_label = nullptr;
            battery_indicator = nullptr;
            output_mode_label = nullptr;
            body_box = nullptr;
            wave_layer = nullptr;
            text_box = nullptr;
            preview_scroller = nullptr;
            text_label = nullptr;
            hint_label = nullptr;
            draft_scroller = nullptr;
            draft_editor = nullptr;
            confirm_footer = nullptr;
            confirm_failure_label = nullptr;
            confirm_cancel_button = nullptr;
            confirm_send_button = nullptr;
        }
        if (css_provider) {
            if (auto* gdk_display = gdk_display_get_default()) {
                gtk_style_context_remove_provider_for_display(gdk_display, GTK_STYLE_PROVIDER(css_provider));
            }
            g_object_unref(css_provider);
            css_provider = nullptr;
        }
    }
};

OverlayWindow::OverlayWindow(GtkApplication* application) : impl_(std::make_unique<Impl>()) {
    impl_->application = application;
}

OverlayWindow::~OverlayWindow() {
    impl_->Shutdown();
}

void OverlayWindow::SetThemeColor(OverlayThemeColor color) {
    impl_->color = color;
    impl_->UpdateThemeCss();
}

void OverlayWindow::SetPosition(OverlayPosition position) {
    impl_->position = position;
    impl_->have_canvas_anchor = false;
    impl_->have_card_anchor = false;
    if (impl_->window && gtk_widget_get_visible(impl_->window) && impl_->phase != Impl::Phase::kConfirmation) {
        impl_->ApplyCardMargins();
        impl_->ApplyWindowHintsAndPosition();
    }
}

void OverlayWindow::SetDeviceStatus(std::string device_id, std::optional<DeviceBatteryStatus> battery_status) {
    if (impl_->device_id == device_id && impl_->battery_status == battery_status) return;
    impl_->device_id = std::move(device_id);
    impl_->battery_status = battery_status;
    impl_->UpdateHeaderLabels();
}

void OverlayWindow::SetOutputMode(std::string mode_text) {
    impl_->output_mode_text = std::move(mode_text);
    if (impl_->window && gtk_widget_get_visible(impl_->window) &&
        impl_->phase == Impl::Phase::kPreview &&
        impl_->indicator_mode == Impl::IndicatorMode::kListening) {
        impl_->active_output_mode_text = impl_->output_mode_text;
        impl_->UpdateHeaderLabels();
    }
}

void OverlayWindow::ShowListening() {
    impl_->CancelTimers();
    impl_->ResetGeometry();
    impl_->wave_phase = 0.0;
    impl_->target_level = 0.0;
    impl_->level = 0.0;
    impl_->dock_progress = 0.0;
    impl_->target_dock_progress = 0.0;
    impl_->countdown_morph = 0.0;
    impl_->wave_last_tick_us = g_get_monotonic_time();
    impl_->ShowNonInteractive(Impl::IndicatorMode::kListening, "", "", true);
    impl_->listening_since_us = g_get_monotonic_time();
}

void OverlayWindow::SetAudioLevel(double level) {
    impl_->target_level = std::clamp(level, 0.0, 1.0);
}

void OverlayWindow::ShowPartial(const std::string& text) {
    impl_->pending_partial = text;
    if (impl_->partial_source) return;
    impl_->partial_source = g_timeout_add(100, [](gpointer data) -> gboolean {
        auto* self = static_cast<OverlayWindow::Impl*>(data);
        self->partial_source = 0;
        self->ShowNonInteractive(Impl::IndicatorMode::kListening, self->pending_partial, "", true);
        return G_SOURCE_REMOVE;
    }, impl_.get());
}

void OverlayWindow::ShowFinalCountdown(const std::string& text,
                                       int duration_ms,
                                       std::function<void()> on_complete) {
    const bool from_listening = (impl_->indicator_mode == Impl::IndicatorMode::kListening &&
                                 impl_->phase == Impl::Phase::kPreview &&
                                 impl_->window && gtk_widget_get_visible(impl_->window));
    impl_->CancelTimers();
    impl_->on_complete = std::move(on_complete);
    impl_->countdown_progress = 1.0;
    impl_->countdown_start_us = g_get_monotonic_time();
    impl_->countdown_duration_us = static_cast<gint64>(std::max(0, duration_ms)) * 1000;
    impl_->target_dock_progress = 1.0;
    if (!from_listening) {
        impl_->dock_progress = 1.0;
        impl_->level = 0.0;
        impl_->target_level = 0.0;
    } else {
        impl_->target_level = 0.0;
    }
    impl_->countdown_morph = 0.0;
    impl_->wave_last_tick_us = impl_->countdown_start_us;
    impl_->ShowNonInteractive(Impl::IndicatorMode::kCountdown,
                              text.empty() ? "No speech" : text, "", false);
    if (duration_ms <= 0) {
        auto complete = std::move(impl_->on_complete);
        impl_->HideWindow();
        if (complete) complete();
        return;
    }
    impl_->countdown_source = g_timeout_add(
        static_cast<guint>(duration_ms),
        [](gpointer data) -> gboolean {
            auto* self = static_cast<Impl*>(data);
            self->countdown_source = 0;
            self->FinishCountdown();
            return G_SOURCE_REMOVE;
        },
        impl_.get());
}

void OverlayWindow::ShowPausedFinal(const std::string& text) {
    ShowPausedConfirmation(0, text, {}, {}, {});
}

void OverlayWindow::ShowPausedConfirmation(
    std::uint64_t confirmation_id,
    const std::string& text,
    const ConfirmationShortcuts& shortcuts,
    std::function<void(std::uint64_t, std::string, bool)> on_send,
    std::function<void(std::uint64_t)> on_cancel,
    std::function<void(std::uint64_t)> on_begin_editing) {
    impl_->ShowConfirmation(confirmation_id, text, shortcuts, std::move(on_send),
                            std::move(on_cancel), std::move(on_begin_editing));
}

void OverlayWindow::UpdateConfirmationShortcuts(const ConfirmationShortcuts& shortcuts) {
    if (impl_->shortcuts == shortcuts) return;
    impl_->shortcuts = shortcuts;
    impl_->UpdateConfirmButtons();
}

void OverlayWindow::ShowConfirmationSendFailure() {
    if (impl_->phase != Impl::Phase::kConfirmation) return;
    impl_->use_current_field = true;
    if (impl_->confirm_failure_label) {
        gtk_widget_set_visible(impl_->confirm_failure_label, TRUE);
    }
    impl_->UpdateConfirmButtons();
    impl_->ComputeDimensions(impl_->text, true);
    impl_->UpdateInputMaskAndFocus();
}

std::optional<std::string> OverlayWindow::CurrentConfirmationDraft() const {
    if (impl_->phase != Impl::Phase::kConfirmation) return std::nullopt;
    return impl_->CurrentDraftText();
}

void OverlayWindow::ShowOutputModeToast(const std::string& text) {
    impl_->CancelTimers();
    impl_->ResetGeometry();
    impl_->countdown_progress = 1.0;
    impl_->ShowNonInteractive(Impl::IndicatorMode::kPaused, text, "", false);
    impl_->hide_timeout = g_timeout_add(1500, [](gpointer data) -> gboolean {
        auto* self = static_cast<Impl*>(data);
        self->hide_timeout = 0;
        self->HideWindow();
        return G_SOURCE_REMOVE;
    }, impl_.get());
}

void OverlayWindow::ShowError(const std::string& text, std::function<void()> on_complete) {
    impl_->CancelTimers();
    impl_->dock_progress = 1.0;
    impl_->target_dock_progress = 1.0;
    impl_->level = 0.0;
    impl_->target_level = 0.0;
    impl_->countdown_morph = 0.0;
    impl_->on_complete = std::move(on_complete);
    impl_->ShowNonInteractive(Impl::IndicatorMode::kError,
                              text.empty() ? "Unknown ASR error" : text, "ASR Error", false);
    impl_->hide_timeout = g_timeout_add(2000, [](gpointer data) -> gboolean {
        auto* self = static_cast<Impl*>(data);
        self->hide_timeout = 0;
        auto complete = std::move(self->on_complete);
        self->HideWindow();
        if (complete) complete();
        return G_SOURCE_REMOVE;
    }, impl_.get());
}

void OverlayWindow::ShowMessage(const std::string& text) {
    impl_->CancelTimers();
    impl_->countdown_progress = 1.0;
    impl_->ShowNonInteractive(Impl::IndicatorMode::kPaused, text, "", false);
}

void OverlayWindow::HideShortRecording() {
    // START and END may be dispatched in the same GTK frame.
    const auto remaining_us = impl_->listening_since_us + 120000 - g_get_monotonic_time();
    if (remaining_us <= 0 || !impl_->window || !gtk_widget_get_visible(impl_->window) ||
        impl_->indicator_mode != Impl::IndicatorMode::kListening) {
        impl_->HideWindow();
        return;
    }
    if (impl_->hide_timeout) g_source_remove(impl_->hide_timeout);
    impl_->hide_timeout = g_timeout_add(static_cast<guint>((remaining_us + 999) / 1000),
        [](gpointer data) -> gboolean {
            auto* self = static_cast<Impl*>(data);
            self->hide_timeout = 0;
            self->HideWindow();
            return G_SOURCE_REMOVE;
        }, impl_.get());
}

void OverlayWindow::Hide(std::function<void()> on_hidden) {
    impl_->HideWindow();
    if (on_hidden) on_hidden();
}

} // namespace voicestick
