#pragma once
#include <Windows.h>
#include <functional>
#include <memory>
#include <ole2.h>
#include <WebView2.h>
#include <wrl/client.h>

namespace voicestick {
class GameWindow : public std::enable_shared_from_this<GameWindow> {
public:
    void Open();
    void Close();
    bool InLobby() const { return hwnd_ && lobby_; }
    HWND Window() const { return hwnd_; }
    std::function<void()> on_close;
    ~GameWindow() {
        on_close = {};
        Close();
    }

private:
    bool lobby_ = true;
    HWND hwnd_ = nullptr;
    HWND previous_ = nullptr;
    HWND launch_foreground_ = nullptr;
    unsigned generation_ = 0;
    Microsoft::WRL::ComPtr<ICoreWebView2Controller> controller_;
    Microsoft::WRL::ComPtr<ICoreWebView2> view_;
    static LRESULT CALLBACK Proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    void BringToFront();
    void FocusContent();
    void Attach(ICoreWebView2Controller* controller);
    void Fail();
};
} // namespace voicestick
