#include "gesture_menu.h"
#include <ole2.h>
#include <gdiplus.h>
#include <string>

namespace voicestick {
using namespace Gdiplus;
struct GestureMenu::TileLabels {
    GraphicsPath icon, title, hint;
};

GestureMenu::GestureMenu() = default;
GestureMenu::~GestureMenu() {
    if (hwnd_)
        DestroyWindow(hwnd_);
}
void GestureMenu::Hide() {
    if (hwnd_) {
        KillTimer(hwnd_, 1);
        ShowWindow(hwnd_, SW_HIDE);
    }
}

void GestureMenu::Dismiss(bool confirmed) {
    if (!Visible())
        return;
    animation_.closing = true;
    animation_.confirmed = confirmed;
    last_frame_ = Clock::now();
}

void GestureMenu::Tick() {
    const auto now = Clock::now();
    const float ms = std::chrono::duration<float, std::milli>(now - last_frame_).count();
    last_frame_ = now;
    animation_.Advance(ms, selected_, pointer_);
    if (animation_.Finished()) {
        Hide();
        return;
    }
    SetLayeredWindowAttributes(hwnd_, 0, static_cast<BYTE>(255 * animation_.Opacity()), LWA_ALPHA);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void GestureMenu::Show(GestureAction action, double pointer, bool pinned) {
    if (!hwnd_) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = Proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"VoiceStickGestureMenu";
        RegisterClassW(&wc);
        hwnd_ = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST, wc.lpszClassName,
                                L"VoiceStick Gesture Menu", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr,
                                wc.hInstance, nullptr);
        if (!hwnd_)
            return;
        SetWindowLongPtrW(hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    }
    selected_ = action;
    pointer_ = static_cast<float>(pointer);
    if (!Visible()) {
        if (pinned_ != pinned)
            labels_.reset();
        pinned_ = pinned;
        animation_ = {};
        animation_.pointer = pointer_ * .5f;
        last_frame_ = Clock::now();
        SetLayeredWindowAttributes(hwnd_, 0, 0, LWA_ALPHA);
        POINT pt{};
        GetCursorPos(&pt);
        MONITORINFO info{sizeof(info)};
        GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY), &info);
        const RECT r = info.rcWork;
        const int width = std::min<int>(r.right - r.left - 32, MulDiv(1108, GetDpiForWindow(hwnd_), 96));
        int height = width * 316 / 1108;
        SetWindowRgn(hwnd_, CreateRoundRectRgn(0, 0, width + 1, height + 1, width / 15, width / 15), FALSE);
        SetWindowPos(hwnd_, HWND_TOPMOST, (r.left + r.right - width) / 2, (r.top + r.bottom - height) / 2,
                     width, height, SWP_SHOWWINDOW | SWP_NOACTIVATE);
        if (!SetTimer(hwnd_, 1, 16, nullptr))
            Hide();
    }
}

void GestureMenu::Paint(HDC dc) {
    RECT r{};
    GetClientRect(hwnd_, &r);
    if (!r.right || !r.bottom)
        return;
    Bitmap buffer(r.right, r.bottom, PixelFormat32bppPARGB);
    Graphics g(&buffer);
    g.ScaleTransform(r.right / 1108.f, r.bottom / 316.f);
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
    LinearGradientBrush bg(Point(0, 0), Point(1108, 316), Color(255, 23, 32, 57), Color(255, 9, 16, 34));
    g.FillRectangle(&bg, 0, 0, 1108, 316);
    StringFormat fmt;
    fmt.SetAlignment(StringAlignmentCenter);
    fmt.SetLineAlignment(StringAlignmentCenter);
    auto text = [&](const wchar_t* s, float x, float y, float size, Color color) {
        Font font(L"Segoe UI", size, FontStyleBold, UnitPixel);
        SolidBrush ink(color);
        g.DrawString(s, -1, &font, PointF(x, y), &fmt, &ink);
    };
    const wchar_t* titles[] = {L"Games",    L"Chrome",     L"Restore Last",
                               L"Cancel",   L"Switch App", pinned_ ? L"Unpin App" : L"Pin App",
                               L"Translate"};
    const wchar_t* hints[] = {L"VoiceStick Games", L"Google Chrome",
                              L"Previous Draft",   L"",
                              L"Next Saved App",   pinned_ ? L"Remove Saved" : L"Save Current",
                              L"Toggle Translate"};
    const wchar_t* icons[] = {
        L"\uE7FC", L"\uE774", L"\uE7A7", L"\uE711", L"\uE8C4", pinned_ ? L"\uE77A" : L"\uE718", L"\uE8C1"};
    // Lay out glyphs once in tile coordinates. Grid-fitting each animation frame
    // changes advances and baselines as the scale crosses pixel boundaries.
    if (!labels_) {
        labels_ = std::make_unique<TileLabels[]>(7);
        FontFamily symbols(L"Segoe MDL2 Assets"), ui(L"Segoe UI");
        for (int i = 0; i < 7; ++i) {
            auto& label = labels_[i];
            label.icon.AddString(icons[i], -1, &symbols, FontStyleRegular, 35, PointF(64, 111), &fmt);
            label.title.AddString(titles[i], -1, &ui, FontStyleBold, 17, PointF(64, 151), &fmt);
            if (i != 3)
                label.hint.AddString(hints[i], -1, &ui, FontStyleBold, 12, PointF(64, 174), &fmt);
        }
    }
    const Color accents[] = {Color(0xfffa8f3d), Color(0xff539fff), Color(0xff62c5ff),
                             Color(0xff64718d), Color(0xff33d499), Color(pinned_ ? 0xfff56b6b : 0xffffbc50),
                             Color(0xffbf85fc)};
    const Color white(0xfff8fbff), muted(0xffb6c5dc);
    text(L"\u25C0    MOVE LEFT / RIGHT    \u25B6", 554, 31, 14, muted);
    int index = int(selected_) + 3;
    Pen rail(Color(0xff425374), 4);
    g.DrawLine(&rail, 122, 233, 986, 233);
    for (int i = 0; i < 7; ++i) {
        const auto& slot = animation_.tiles[i];
        const float center = 554 + (i - 3) * 144 * (.86f + .14f * animation_.progress);
        const auto state = g.Save();
        g.TranslateTransform(center, 132 - slot.lift);
        g.ScaleTransform(slot.scale, slot.scale);
        g.TranslateTransform(-64, -132);
        constexpr int x = 64, side = 128;
        const bool active = i == index && (!animation_.closing || animation_.confirmed);
        auto tint = [&](Color color) {
            return Color(static_cast<BYTE>(255 * (slot.alpha / animation_.Opacity())), color.GetR(), color.GetG(), color.GetB());
        };
        GraphicsPath path;
        if (i == 3)
            path.AddEllipse(x - side / 2, 132 - side / 2, side, side);
        else {
            int left = x - side / 2, top = 132 - side / 2;
            path.AddArc(left, top, 54, 54, 180, 90);
            path.AddArc(left + side - 54, top, 54, 54, 270, 90);
            path.AddArc(left + side - 54, top + side - 54, 54, 54, 0, 90);
            path.AddArc(left, top + side - 54, 54, 54, 90, 90);
            path.CloseFigure();
        }
        SolidBrush tile(tint(active ? accents[i] : Color(0xff1e2c48)));
        Pen edge(tint(active ? white : Color(0xff35486b)), active ? 2.f : 1.f);
        g.FillPath(&tile, &path);
        g.DrawPath(&edge, &path);
        Color ink = active && i != 3 ? Color(0xff0e1930) : white;
        const auto& label = labels_[i];
        SolidBrush icon(tint(active ? ink : accents[i])), title(tint(ink)), hint(tint(active ? ink : muted));
        g.FillPath(&icon, &label.icon);
        g.FillPath(&title, &label.title);
        if (i != 3)
            g.FillPath(&hint, &label.hint);
        g.Restore(state);
        SolidBrush dot(muted);
        g.FillEllipse(&dot, 119 + 144 * i, 230, 6, 6);
    }
    SolidBrush thumb(white);
    g.FillEllipse(&thumb, 544 + int(animation_.pointer * 144), 223, 20, 20);
    std::wstring footer =
        index == 3 ? L"Release to Cancel  \u00b7  Move Left or Right"
                   : std::wstring(L"Release  \u2192  ") + titles[index] + L"  \u00b7  " + hints[index];
    text(footer.c_str(), 554, 277, 19, white);
    Graphics out(dc);
    out.DrawImage(&buffer, 0, 0, r.right, r.bottom);
}

LRESULT CALLBACK GestureMenu::Proc(HWND window, UINT msg, WPARAM wp, LPARAM lp) {
    auto self = reinterpret_cast<GestureMenu*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (msg == WM_TIMER && wp == 1 && self) {
        self->Tick();
        return 0;
    }
    if (msg == WM_PAINT && self) {
        PAINTSTRUCT ps{};
        self->Paint(BeginPaint(window, &ps));
        EndPaint(window, &ps);
        return 0;
    }
    if (msg == WM_NCHITTEST)
        return HTTRANSPARENT;
    return DefWindowProcW(window, msg, wp, lp);
}
} // namespace voicestick
