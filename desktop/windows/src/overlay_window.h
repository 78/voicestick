#pragma once

#include "app_config.h"
#include "ble_protocol.h"

#include <Windows.h>

#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace Gdiplus {
class Graphics;
class RectF;
}

namespace voicestick {

class OverlayWindow {
public:
    explicit OverlayWindow(HINSTANCE instance, HWND parent);
    ~OverlayWindow();

    void ShowListening(std::string output_mode);
    void SetAudioLevel(double level) { target_level_ = level; }
    void ShowPartial(const std::string& text, std::string output_mode);
    void ShowOutputModeToast(const std::string& text);
    void ShowFinalCountdown(const std::string& text, int duration_ms, std::function<void()> on_complete);
    void ShowPausedFinal(const std::string& text, bool supports_shake,
                         bool has_secondary_button, bool has_primary_button);
    std::optional<std::string> EditedConfirmationText() const;
    std::optional<std::string> ConfirmationDraftForSending();
    void ConcealConfirmation();
    void ShowPasteHere();
    bool HandleDialogMessage(MSG* message);

    std::function<void()> on_send_confirmation;
    std::function<void()> on_cancel_confirmation;
    std::function<void()> on_begin_editing_confirmation;
    void ShowError(const std::string& text, std::function<void()> on_complete);
    void Hide(std::function<void()> on_hidden = {});
    void SetThemeColor(OverlayThemeColor color);
    void SetPosition(OverlayPosition position);
    void SetDeviceStatus(const std::string& device_id, std::optional<DeviceBatteryStatus> battery_status);

    HWND hwnd() const { return hwnd_; }
    const std::string& device_id() const { return device_id_; }
    void OnTimer(UINT_PTR timer_id);
    void OnPaint();
    void OnDpiChanged(UINT new_dpi, const RECT* suggested_rect);

private:
    enum class Mode { kListening, kCountdown, kPaused, kOutputMode, kError, kHidden };

    void Show(Mode mode, const std::string& text, const std::string& output_mode = "",
              bool animate_resize = false);
    void Reposition(bool animate_resize = false);
    void ApplyPreviewSize(int width, int height);
    bool AdvancePreviewSize();
    POINT TargetWindowOrigin(const RECT& work_area, int width, int height) const;
    int VisualOffsetX(int width, int visual_width) const;
    void SetSurfaceBounds(int x, int y, int width, int height);
    void PaintBody(HDC dc, int width, int height);
    bool EnsureFrameBitmap(int width, int height);
    void ReleaseFrameBitmap();
    void InvalidateStaticLayer();
    void BuildStaticLayer(int width, int height);
    void RefreshDpi();
    int Dp(int px) const;
    float DpF(int px) const;
    float TextTop() const;
    void PaintShadow(Gdiplus::Graphics& graphics, const Gdiplus::RectF& bounds);
    void PaintText(void* bits, int width, int height);
    void PaintStatusHeader(Gdiplus::Graphics& graphics, int width) const;
    void PaintIndicator(Gdiplus::Graphics& graphics, int x, int y, int size);

    bool CreateConfirmationControls();
    void BeginDraftEditing();
    void SetConfirmationFonts();
    void SetDraftParagraphFormat();
    int ConfirmationButtonWidth(std::wstring_view title);
    int MinimumConfirmationWidth();
    void SetConfirmationMode(bool active);
    void LayoutConfirmationControls();
    void UpdateShadow(int x, int y, int width, int height);
    void UpdateConfirmationDraft();
    void PaintConfirmationButton(const DRAWITEMSTRUCT& item);
    COLORREF BackgroundColor() const;

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

    HINSTANCE instance_;
    HWND parent_;
    HWND hwnd_ = nullptr;
    HWND shadow_window_ = nullptr;
    UINT shadow_dpi_ = 0;
    UINT surface_dpi_ = 0;
    HWND draft_edit_ = nullptr;
    HWND confirmation_status_ = nullptr;
    HWND send_button_ = nullptr;
    HWND cancel_button_ = nullptr;
    HFONT draft_font_ = nullptr;
    HFONT action_font_ = nullptr;
    HFONT status_font_ = nullptr;
    UINT confirmation_font_dpi_ = 0;
    bool confirmation_active_ = false;
    bool editing_draft_ = false;
    bool confirmation_has_secondary_button_ = false;
    RECT draft_area_{};
    bool retrying_paste_ = false;
    Mode mode_ = Mode::kHidden;
    double target_level_ = 0, level_ = 0, wave_phase_ = 0;
    double dock_progress_ = 0, target_dock_progress_ = 0;
    double countdown_morph_ = 0;
    ULONGLONG wave_tick_ = 0;
    void PaintWave(Gdiplus::Graphics& graphics, int width, int height);
    std::wstring text_;
    std::wstring output_mode_;
    std::string device_id_;
    std::wstring device_label_;
    std::optional<DeviceBatteryStatus> battery_status_;
    int body_text_height_ = 0;
    int draft_requested_height_ = 0;
    int max_content_height_ = 0;
    float paused_countdown_progress_ = 1.0f;
    std::function<void()> pending_callback_;
    int largest_visible_height_ = 0;
    int target_window_width_ = 0;
    int target_window_height_ = 0;
    int target_window_x_ = 0;
    int target_window_y_ = 0;
    std::optional<int> preview_top_anchor_;
    struct ResizeAnimation {
        SIZE from;
        std::chrono::steady_clock::time_point started_at;
    };
    std::optional<ResizeAnimation> resize_animation_;
    OverlayThemeColor theme_color_ = OverlayThemeColor::kWhite;
    OverlayPosition position_ = OverlayPosition::kCenter;
    ULONGLONG countdown_started_at_ms_ = 0;
    int countdown_duration_ms_ = 1000;
    UINT dpi_ = 96;
    bool should_wrap_text_ = false;
    HDC frame_dc_ = nullptr;
    HBITMAP frame_bitmap_ = nullptr;
    HGDIOBJ frame_old_bitmap_ = nullptr;
    void* frame_bits_ = nullptr;
    int frame_width_ = 0;
    int frame_height_ = 0;
    std::vector<BYTE> static_layer_bits_;
    bool static_layer_dirty_ = true;

    static constexpr UINT_PTR kAutoHideTimerId = 50;
    static constexpr UINT_PTR kAnimationTimerId = 52;
    static constexpr int kAnimationStepMs = 15;
    static constexpr int kResizeAnimationMs = 180;
    static constexpr int kCornerRadius = 24;
    static constexpr int kMinContentWidth = 360;
    static constexpr int kMinWidthLimit = 645;
    static constexpr int kMaxWidthLimit = 720;
    static constexpr int kMinContentHeight = 112;
    static constexpr int kHorizontalPadding = 32;
    static constexpr int kVerticalPadding = 24;
    static constexpr int kIndicatorSize = 34;
    static constexpr int kContentSpacing = 16;
    static constexpr int kTextFontSize = 30;
    static constexpr float kTextLineHeightMultiplier = 1.2f;
    static constexpr float kTextBaselineMultiplier = 0.92f;
    static constexpr int kMultilineGap = 4;
    static constexpr int kConfirmationFooterHeight = 50;
    static constexpr int kPasteFailureFooterHeight = 68;
    static constexpr BYTE kBackgroundAlpha = 242;
    static constexpr BYTE kInkRgb = 0;
    static constexpr BYTE kTextAlpha = 173;
    static constexpr int kShadowPadding = 12;
    static constexpr int kShadowBlur = 11;
    static constexpr int kShadowYOffset = 2;
    static constexpr int kPositionMargin = 28;
    static constexpr int kMaxAlpha = 255;
};

} // namespace voicestick
