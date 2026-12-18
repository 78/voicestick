#pragma once
#include <Windows.h>
#include "gesture_menu_animation.h"
#include <chrono>
#include <memory>

namespace voicestick {
class GestureMenu {
public:
    GestureMenu();
    ~GestureMenu();
    void Show(GestureAction action, double pointer, bool pinned);
    void Dismiss(bool confirmed);
    void Hide();
    bool Visible() const { return hwnd_ && IsWindowVisible(hwnd_) && !animation_.closing; }

private:
    using Clock = std::chrono::steady_clock;
    HWND hwnd_ = nullptr;
    GestureAction selected_{GestureAction::Cancel};
    float pointer_ = 0;
    bool pinned_ = false;
    struct TileLabels;
    std::unique_ptr<TileLabels[]> labels_;
    GestureMenuAnimation animation_;
    Clock::time_point last_frame_;
    void Tick();
    void Paint(HDC dc);
    static LRESULT CALLBACK Proc(HWND, UINT, WPARAM, LPARAM);
};
} // namespace voicestick
