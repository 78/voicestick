#pragma once
#include <Windows.h>
#include "gesture_tracker.h"

namespace voicestick {
class GestureMenu {
public:
    ~GestureMenu();
    void Show(GestureAction action, double pointer, bool pinned);
    void Hide();
    bool Visible() const { return hwnd_ && IsWindowVisible(hwnd_); }

private:
    HWND hwnd_ = nullptr;
    GestureAction selected_{GestureAction::Cancel};
    double pointer_ = 0;
    bool pinned_ = false;
    void Paint(HDC dc);
    static LRESULT CALLBACK Proc(HWND, UINT, WPARAM, LPARAM);
};
} // namespace voicestick
