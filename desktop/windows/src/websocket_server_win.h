#pragma once

#include <winsock2.h>
#include <windows.h>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace voicestick {

// The listener, protocol actions, and callbacks all run on the window thread.
class WebSocketServerWin {
public:
    using ClientId = std::uint64_t;

    WebSocketServerWin();
    ~WebSocketServerWin();
    bool Start(HWND window, UINT message, std::uint16_t port, std::string& error);
    std::uint16_t Port() const { return port_; }
    void Stop();
    void HandleSocketMessage(WPARAM socket, LPARAM event);
    void Tick();
    bool IsOpen(ClientId id) const;
    void SendText(ClientId id, std::string_view text);
    void SendBinary(ClientId id, std::span<const std::uint8_t> bytes);
    void Close(ClientId id, USHORT status = 1000);

    std::function<void(ClientId, std::string_view)> on_connected;
    std::function<void(ClientId, std::string_view)> on_text;
    std::function<void(ClientId)> on_closed;

private:
    struct Client;
    Client* Find(ClientId id) const;
    void AcceptClients();
    bool Upgrade(Client& client, std::string_view request);
    void Read(Client& client);
    void ReceiveFrames(Client& client);
    void Flush(Client& client);
    void ReapClients();

    SOCKET listener_ = INVALID_SOCKET;
    bool winsock_started_ = false;
    HWND window_ = nullptr;
    UINT message_ = 0;
    std::uint16_t port_ = 0;
    ClientId next_id_ = 1;
    std::map<SOCKET, std::unique_ptr<Client>> clients_;
};

} // namespace voicestick
