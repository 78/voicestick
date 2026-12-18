#include "game_window.h"
#include "app_config.h"
#include <string>
#include <wrl.h>
#include <WebView2EnvironmentOptions.h>

namespace voicestick {
using Microsoft::WRL::Callback;
static constexpr UINT kFocusContent = WM_APP + 1;

static bool GameUrl(std::wstring_view url) { return url.starts_with(AppConfig::games_url); }

void GameWindow::FocusContent() {
    if (controller_ && GetForegroundWindow() == hwnd_ && !IsIconic(hwnd_))
        controller_->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
}

void GameWindow::BringToFront() {
    if (IsIconic(hwnd_))
        ShowWindow(hwnd_, SW_RESTORE);
    // A BLE gesture can arrive while another app owns keyboard focus.
    // Raise the popup, then return it to the normal band for Alt+Tab.
    constexpr UINT flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOOWNERZORDER;
    SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0, flags | SWP_SHOWWINDOW);
    SetForegroundWindow(hwnd_);
    SetWindowPos(hwnd_, HWND_NOTOPMOST, 0, 0, 0, 0, flags | SWP_NOACTIVATE);
    FocusContent();
}

void GameWindow::Open() {
    launch_foreground_ = GetForegroundWindow();
    if (launch_foreground_ != hwnd_ && IsWindowVisible(launch_foreground_))
        previous_ = launch_foreground_;
    if (hwnd_) {
        BringToFront();
        if (view_)
            view_->Navigate(AppConfig::games_url);
        return;
    }
    lobby_ = true;
    POINT mouse{};
    GetCursorPos(&mouse);
    MONITORINFO monitor{sizeof(monitor)};
    GetMonitorInfoW(MonitorFromPoint(mouse, MONITOR_DEFAULTTOPRIMARY), &monitor);
    auto r = monitor.rcMonitor;
    WNDCLASSW wc{};
    wc.lpfnWndProc = Proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"VoiceStickGames";
    wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassW(&wc);
    hwnd_ = CreateWindowExW(WS_EX_APPWINDOW, wc.lpszClassName, L"VoiceStick Games", WS_POPUP, r.left, r.top,
                            r.right - r.left, r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd_) {
        Fail();
        return;
    }
    SetWindowLongPtrW(hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    BringToFront();
    auto weak = weak_from_this();
    const auto generation = ++generation_;
    auto folder = AppConfig::DefaultDebugAudioDirectory().parent_path() / L"GamesWebView";
    auto options = Microsoft::WRL::Make<CoreWebView2EnvironmentOptions>();
    options->put_AdditionalBrowserArguments(L"--autoplay-policy=no-user-gesture-required");
    auto done = Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
        [weak, generation](HRESULT hr, ICoreWebView2Environment* env) -> HRESULT {
            auto self = weak.lock();
            if (!self || self->generation_ != generation)
                return S_OK;
            auto ready = Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                [weak, generation](HRESULT status, ICoreWebView2Controller* controller) -> HRESULT {
                    auto game = weak.lock();
                    if (!game || game->generation_ != generation)
                        return S_OK;
                    if (FAILED(status) || !controller)
                        game->Fail();
                    else
                        game->Attach(controller);
                    return S_OK;
                });
            if (FAILED(hr) || !env || FAILED(env->CreateCoreWebView2Controller(self->hwnd_, ready.Get())))
                self->Fail();
            return S_OK;
        });
    if (FAILED(CreateCoreWebView2EnvironmentWithOptions(nullptr, folder.c_str(), options.Get(), done.Get())))
        Fail();
}

void GameWindow::Attach(ICoreWebView2Controller* controller) {
    controller_ = controller;
    if (FAILED(controller_->get_CoreWebView2(&view_)) || !view_) {
        Fail();
        return;
    }
    RECT bounds{};
    GetClientRect(hwnd_, &bounds);
    controller_->put_Bounds(bounds);
    controller_->put_IsVisible(TRUE);
    // Retry after asynchronous startup only if the user hasn't switched away.
    if (launch_foreground_ && GetForegroundWindow() == launch_foreground_ && !IsIconic(hwnd_))
        BringToFront();
    else
        FocusContent();
    EventRegistrationToken token{};
    // Avoid synchronous calls back into WebView2 during accelerator events.
    view_->add_SourceChanged(
        Callback<ICoreWebView2SourceChangedEventHandler>(
            [weak = weak_from_this()](ICoreWebView2* sender, ICoreWebView2SourceChangedEventArgs*) -> HRESULT {
                auto game = weak.lock();
                LPWSTR source = nullptr;
                if (!game || FAILED(sender->get_Source(&source)) || !source) return S_OK;
                std::wstring url(source);
                CoTaskMemFree(source);
                url = url.substr(0, url.find_first_of(L"?#"));
                game->lobby_ = url == AppConfig::games_url ||
                               url == std::wstring(AppConfig::games_url) + L"index.html";
                return S_OK;
            }).Get(), &token);
    view_->add_NavigationStarting(
        Callback<ICoreWebView2NavigationStartingEventHandler>([](ICoreWebView2*,
                                                                 ICoreWebView2NavigationStartingEventArgs* args)
                                                                  -> HRESULT {
            LPWSTR uri = nullptr;
            args->get_Uri(&uri);
            if (!uri || !GameUrl(uri))
                args->put_Cancel(TRUE);
            CoTaskMemFree(uri);
            return S_OK;
        }).Get(),
        &token);
    view_->add_NewWindowRequested(
        Callback<ICoreWebView2NewWindowRequestedEventHandler>([](ICoreWebView2* view,
                                                                 ICoreWebView2NewWindowRequestedEventArgs* args)
                                                                  -> HRESULT {
            args->put_Handled(TRUE);
            LPWSTR uri = nullptr;
            args->get_Uri(&uri);
            if (uri && GameUrl(uri))
                view->Navigate(uri);
            CoTaskMemFree(uri);
            return S_OK;
        }).Get(),
        &token);
    view_->add_WebMessageReceived(
        Callback<ICoreWebView2WebMessageReceivedEventHandler>(
            [window = hwnd_](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                LPWSTR message = nullptr, source = nullptr;
                args->get_Source(&source);
                args->TryGetWebMessageAsString(&message);
                if (message && source && GameUrl(source) && wcscmp(message, L"close") == 0)
                    PostMessageW(window, WM_CLOSE, 0, 0);
                CoTaskMemFree(message);
                CoTaskMemFree(source);
                return S_OK;
            })
            .Get(),
        &token);
    controller_->add_AcceleratorKeyPressed(
        Callback<ICoreWebView2AcceleratorKeyPressedEventHandler>(
            [weak = weak_from_this()](ICoreWebView2Controller*,
                                      ICoreWebView2AcceleratorKeyPressedEventArgs* args) -> HRESULT {
                UINT key = 0;
                args->get_VirtualKey(&key);
                COREWEBVIEW2_KEY_EVENT_KIND kind{};
                args->get_KeyEventKind(&kind);
                auto game = weak.lock();
                if (game && kind == COREWEBVIEW2_KEY_EVENT_KIND_KEY_DOWN &&
                    ((key == VK_ESCAPE && game->InLobby()) || (key == 'W' && GetKeyState(VK_CONTROL) < 0))) {
                    args->put_Handled(TRUE);
                    PostMessageW(game->hwnd_, WM_CLOSE, 0, 0);
                }
                return S_OK;
            })
            .Get(),
        &token);
    const auto script = LR"JS(
        if (window === top && location.href.startsWith('https://78.github.io/voicestick-games/')) {
          window.__voicestickNativeShell = true;
          window.voicestickCloseGameWindow = () => chrome.webview.postMessage('close');
          addEventListener('DOMContentLoaded', () => {
            const b = document.createElement('button');
            b.textContent = '\u00d7';
            b.title = 'Close (Ctrl+W)';
            b.style.cssText = 'position:fixed;top:12px;right:12px;z-index:2147483647;background:#101726cf;color:white;border:1px solid #ffffff50;border-radius:50%;width:38px;height:38px;line-height:30px;font-size:24px;opacity:0;cursor:pointer;transition:opacity .2s';
            b.onclick = window.voicestickCloseGameWindow;
            document.body.append(b);
            addEventListener('mousemove', e => b.style.opacity = e.clientX > innerWidth-110 && e.clientY < 100 ? 1 : 0);
          });
        })JS";
    view_->AddScriptToExecuteOnDocumentCreated(
        script, Callback<ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler>(
                    [weak = weak_from_this(), generation = generation_](HRESULT, LPCWSTR) -> HRESULT {
                        if (auto game = weak.lock(); game && game->generation_ == generation)
                            game->view_->Navigate(AppConfig::games_url);
                        return S_OK;
                    })
                    .Get());
}

void GameWindow::Fail() {
    Close();
    MessageBoxW(nullptr, L"Unable to start VoiceStick Games. Check the Microsoft Edge WebView2 Runtime.",
                L"VoiceStick Games", MB_OK | MB_ICONERROR);
}

void GameWindow::Close() {
    if (!hwnd_)
        return;
    const bool restore = GetForegroundWindow() == hwnd_;
    ++generation_;
    if (controller_)
        controller_->Close();
    view_.Reset();
    controller_.Reset();
    DestroyWindow(hwnd_);
    hwnd_ = nullptr;
    if (on_close)
        on_close();
    if (restore && IsWindow(previous_))
        SetForegroundWindow(previous_);
    previous_ = launch_foreground_ = nullptr;
}

LRESULT CALLBACK GameWindow::Proc(HWND window, UINT msg, WPARAM wp, LPARAM lp) {
    auto game = reinterpret_cast<GameWindow*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (game && msg == WM_ACTIVATE && LOWORD(wp) != WA_INACTIVE) {
        game->launch_foreground_ = nullptr;
        PostMessageW(window, kFocusContent, 0, 0);
    }
    if (game && msg == kFocusContent) {
        game->FocusContent();
        return 0;
    }
    if (game && msg == WM_KEYDOWN && wp == VK_ESCAPE && game->InLobby()) {
        PostMessageW(window, WM_CLOSE, 0, 0);
        return 0;
    }
    if (game && msg == WM_CLOSE) {
        game->Close();
        return 0;
    }
    if (game && msg == WM_SIZE && game->controller_) {
        RECT rect{};
        GetClientRect(window, &rect);
        game->controller_->put_Bounds(rect);
    }
    return DefWindowProcW(window, msg, wp, lp);
}
} // namespace voicestick
