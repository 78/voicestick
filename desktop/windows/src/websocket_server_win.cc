#include "websocket_server_win.h"

#include <websocket.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstring>
#include <vector>

namespace voicestick {

namespace {

using Clock = std::chrono::steady_clock;
constexpr std::size_t kMaxRequestBytes = 16 * 1024;
constexpr std::size_t kMaxMessageBytes = 16 * 1024;
constexpr std::size_t kMaxQueuedBytes = 128 * 1024;
constexpr std::size_t kMaxClients = 8;
constexpr auto kHandshakeTimeout = std::chrono::seconds(5);
constexpr auto kWriteTimeout = std::chrono::seconds(5);

std::string_view TrimHeader(std::string_view value) {
    constexpr std::string_view whitespace = " \t";
    const auto start = value.find_first_not_of(whitespace);
    if (start == std::string_view::npos) return {};
    return value.substr(start, value.find_last_not_of(whitespace) - start + 1);
}

std::string LowerAscii(std::string_view value) {
    std::string result(value);
    for (char& ch : result) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return result;
}

} // namespace

struct WebSocketServerWin::Client {
    Client(SOCKET socket, ClientId id) : socket(socket), id(id) {}
    ~Client() {
        if (protocol) WebSocketDeleteHandle(protocol);
        closesocket(socket);
    }

    void Queue(const void* data, std::size_t size) {
        if (!size) return;
        if (output.size() - output_offset + size > kMaxQueuedBytes) {
            dead = true;
            return;
        }
        if (output_offset) {
            output.erase(0, output_offset);
            output_offset = 0;
        }
        if (output.empty()) last_write = Clock::now();
        output.append(static_cast<const char*>(data), size);
    }

    // WebSocketGetAction supplies framing and handles protocol-level control frames.
    bool QueueNetworkAction(WEB_SOCKET_BUFFER* buffers, ULONG count, void* context) {
        ULONG copied = 0;
        for (ULONG i = 0; i < count && !dead; ++i) {
            Queue(buffers[i].Data.pbBuffer, buffers[i].Data.ulBufferLength);
            if (!dead) copied += buffers[i].Data.ulBufferLength;
        }
        WebSocketCompleteAction(protocol, context, copied);
        return !dead;
    }

    void Send(WEB_SOCKET_BUFFER_TYPE type, WEB_SOCKET_BUFFER& buffer) {
        if (FAILED(WebSocketSend(protocol, type, &buffer, nullptr))) {
            dead = true;
            return;
        }
        while (!dead) {
            WEB_SOCKET_BUFFER buffers[2]{};
            ULONG count = 2;
            WEB_SOCKET_ACTION action{};
            WEB_SOCKET_BUFFER_TYPE frame_type{};
            void* context = nullptr;
            if (FAILED(WebSocketGetAction(protocol, WEB_SOCKET_SEND_ACTION_QUEUE,
                                          buffers, &count, &action, &frame_type, nullptr, &context))) {
                dead = true;
                return;
            }
            if (action == WEB_SOCKET_SEND_TO_NETWORK_ACTION) {
                QueueNetworkAction(buffers, count, context);
            } else if (action == WEB_SOCKET_INDICATE_SEND_COMPLETE_ACTION) {
                WebSocketCompleteAction(protocol, context, 0);
                return;
            } else {
                dead = true;
            }
        }
    }

    SOCKET socket;
    ClientId id;
    WEB_SOCKET_HANDLE protocol = nullptr;
    Clock::time_point accepted = Clock::now();
    Clock::time_point last_write = accepted;
    std::string input;
    std::string output;
    std::string text;
    std::size_t output_offset = 0;
    void* receive_action = nullptr;
    WEB_SOCKET_BUFFER receive_buffer{};
    bool upgraded = false;
    bool closing = false;
    bool dead = false;
};

WebSocketServerWin::WebSocketServerWin() = default;
WebSocketServerWin::~WebSocketServerWin() { Stop(); }

bool WebSocketServerWin::Start(HWND window, UINT message, std::uint16_t port, std::string& error) {
    if (listener_ != INVALID_SOCKET) return true;
    WSADATA info{};
    const int startup_error = WSAStartup(MAKEWORD(2, 2), &info);
    if (startup_error != 0) {
        error = "Could not initialize Winsock (" + std::to_string(startup_error) + ").";
        return false;
    }
    winsock_started_ = true;
    listener_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    int address_size = sizeof(address);
    const BOOL exclusive = TRUE;
    if (listener_ == INVALID_SOCKET ||
        setsockopt(listener_, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                   reinterpret_cast<const char*>(&exclusive), sizeof(exclusive)) == SOCKET_ERROR ||
        bind(listener_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == SOCKET_ERROR ||
        getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &address_size) == SOCKET_ERROR ||
        listen(listener_, static_cast<int>(kMaxClients)) == SOCKET_ERROR ||
        WSAAsyncSelect(listener_, window, message, FD_ACCEPT) == SOCKET_ERROR) {
        error = "Could not listen on ws://127.0.0.1:" + std::to_string(port) +
                " (Winsock " + std::to_string(WSAGetLastError()) + ").";
        Stop();
        return false;
    }
    window_ = window;
    message_ = message;
    port_ = ntohs(address.sin_port);
    return true;
}

void WebSocketServerWin::Stop() {
    clients_.clear();
    if (listener_ != INVALID_SOCKET) closesocket(listener_);
    listener_ = INVALID_SOCKET;
    if (winsock_started_) WSACleanup();
    winsock_started_ = false;
}

void WebSocketServerWin::HandleSocketMessage(WPARAM socket, LPARAM event) {
    const auto handle = static_cast<SOCKET>(socket);
    const auto kind = WSAGETSELECTEVENT(event);
    const auto error = WSAGETSELECTERROR(event);
    if (handle == listener_) {
        if (!error && kind == FD_ACCEPT) AcceptClients();
    } else if (auto it = clients_.find(handle); it != clients_.end()) {
        auto& client = *it->second;
        if (error) {
            client.dead = true;
        } else if (kind == FD_READ) {
            Read(client);
        } else if (kind == FD_WRITE) {
            Flush(client);
        } else if (kind == FD_CLOSE) {
            client.dead = true;
        }
    }
    ReapClients();
}

void WebSocketServerWin::AcceptClients() {
    for (std::size_t i = 0; i < kMaxClients; ++i) {
        const SOCKET socket = accept(listener_, nullptr, nullptr);
        if (socket == INVALID_SOCKET) return;
        auto client = std::make_unique<Client>(socket, next_id_++);
        if (clients_.size() < kMaxClients &&
            WSAAsyncSelect(socket, window_, message_, FD_READ | FD_WRITE | FD_CLOSE) == 0) {
            const BOOL no_delay = TRUE;
            setsockopt(socket, IPPROTO_TCP, TCP_NODELAY,
                       reinterpret_cast<const char*>(&no_delay), sizeof(no_delay));
            clients_.emplace(socket, std::move(client));
        }
    }
}

bool WebSocketServerWin::Upgrade(Client& client, std::string_view request) {
    const auto request_end = request.find("\r\n");
    const auto request_line = request.substr(0, request_end);
    if (request_end == std::string_view::npos || !request_line.starts_with("GET /") ||
        !request_line.ends_with(" HTTP/1.1")) return false;
    request.remove_prefix(request_end + 2);

    std::map<std::string, std::string> headers;
    while (!request.empty()) {
        const auto line_end = request.find("\r\n");
        if (line_end == std::string_view::npos) return false;
        const auto line = request.substr(0, line_end);
        request.remove_prefix(line_end + 2);
        const auto colon = line.find(':');
        if (colon == std::string_view::npos || colon == 0) return false;
        const auto name = line.substr(0, colon);
        const auto value = TrimHeader(line.substr(colon + 1));
        if (name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-") !=
                std::string_view::npos ||
            std::ranges::any_of(value, [](unsigned char ch) { return ch < 0x20 || ch >= 0x7f; }) ||
            !headers.emplace(LowerAscii(name), value).second) return false;
    }
    if (!headers.contains("host") || !headers.contains("origin") ||
        headers.contains("content-length") || headers.contains("transfer-encoding")) return false;
    const auto port_suffix = ":" + std::to_string(port_);
    const auto host = LowerAscii(headers.at("host"));
    if (host != "127.0.0.1" + port_suffix && host != "localhost" + port_suffix) return false;

    std::vector<WEB_SOCKET_HTTP_HEADER> request_headers;
    for (auto& [name, value] : headers) {
        request_headers.push_back({const_cast<char*>(name.data()), static_cast<ULONG>(name.size()),
                                   value.data(), static_cast<ULONG>(value.size())});
    }
    PWEB_SOCKET_HTTP_HEADER response_headers = nullptr;
    ULONG response_count = 0;
    if (FAILED(WebSocketCreateServerHandle(nullptr, 0, &client.protocol)) ||
        FAILED(WebSocketBeginServerHandshake(client.protocol, nullptr, nullptr, 0,
                                              request_headers.data(), static_cast<ULONG>(request_headers.size()),
                                              &response_headers, &response_count))) return false;
    std::string response = "HTTP/1.1 101 Switching Protocols\r\n";
    for (ULONG i = 0; i < response_count; ++i) {
        const auto& header = response_headers[i];
        response.append(header.pcName, header.ulNameLength);
        response += ": ";
        response.append(header.pcValue, header.ulValueLength);
        response += "\r\n";
    }
    response += "\r\n";
    if (FAILED(WebSocketEndServerHandshake(client.protocol)) ||
        FAILED(WebSocketReceive(client.protocol, nullptr, nullptr))) return false;
    client.Queue(response.data(), response.size());
    client.upgraded = true;
    if (on_connected) on_connected(client.id, headers.at("origin"));
    return true;
}

void WebSocketServerWin::Read(Client& client) {
    if (client.dead || client.closing) return;
    if (!client.upgraded) {
        std::array<char, 4096> buffer{};
        // recv reenables notifications for subsequent unread data.
        const int size = recv(client.socket, buffer.data(), static_cast<int>(buffer.size()), 0);
        if (size <= 0) {
            client.dead = size == 0 || WSAGetLastError() != WSAEWOULDBLOCK;
            return;
        }
        client.input.append(buffer.data(), size);
        const auto end = client.input.find("\r\n\r\n");
        if (client.input.size() > kMaxRequestBytes ||
            (end != std::string::npos && !Upgrade(client, std::string_view(client.input).substr(0, end + 2)))) {
            client.dead = true;
            return;
        }
        if (!client.upgraded) return;
        client.input.erase(0, end + 4);
        Flush(client);
    }
    ReceiveFrames(client);
}

void WebSocketServerWin::ReceiveFrames(Client& client) {
    // Limit the number of actions per window message so a busy socket can't starve UI or BLE.
    for (int i = 0; i < 128 && !client.dead && !client.closing; ++i) {
        if (client.receive_action) {
            auto& data = client.receive_buffer.Data;
            int size;
            if (!client.input.empty()) {
                size = static_cast<int>(std::min<std::size_t>(data.ulBufferLength, client.input.size()));
                std::memcpy(data.pbBuffer, client.input.data(), size);
                client.input.erase(0, size);
            } else {
                size = recv(client.socket, reinterpret_cast<char*>(data.pbBuffer),
                            static_cast<int>(data.ulBufferLength), 0);
                if (size < 0 && WSAGetLastError() == WSAEWOULDBLOCK) return;
            }
            WebSocketCompleteAction(client.protocol, client.receive_action, size > 0 ? size : 0);
            client.receive_action = nullptr;
            if (size <= 0) client.dead = true;
            continue;
        }

        WEB_SOCKET_BUFFER buffers[2]{};
        ULONG count = 2;
        WEB_SOCKET_ACTION action{};
        WEB_SOCKET_BUFFER_TYPE type{};
        void* context = nullptr;
        if (FAILED(WebSocketGetAction(client.protocol, WEB_SOCKET_RECEIVE_ACTION_QUEUE,
                                      buffers, &count, &action, &type, nullptr, &context))) {
            client.dead = true;
            return;
        }
        switch (action) {
        case WEB_SOCKET_RECEIVE_FROM_NETWORK_ACTION:
            client.receive_action = context;
            client.receive_buffer = buffers[0];
            break;
        case WEB_SOCKET_SEND_TO_NETWORK_ACTION:
            client.QueueNetworkAction(buffers, count, context);
            Flush(client);
            break;
        case WEB_SOCKET_INDICATE_RECEIVE_COMPLETE_ACTION: {
            const bool text = type == WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE || type == WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE;
            if (text) {
                const auto& data = buffers[0].Data;
                if (client.text.size() + data.ulBufferLength > kMaxMessageBytes) {
                    WebSocketCompleteAction(client.protocol, context, 0);
                    Close(client.id, 1009);
                    return;
                }
                if (data.ulBufferLength) {
                    client.text.append(reinterpret_cast<const char*>(data.pbBuffer), data.ulBufferLength);
                }
            }
            const USHORT close_code = type == WEB_SOCKET_CLOSE_BUFFER_TYPE ? buffers[0].CloseStatus.usStatus : 0;
            WebSocketCompleteAction(client.protocol, context, 0);
            if (type == WEB_SOCKET_CLOSE_BUFFER_TYPE) {
                Close(client.id, close_code == 0 || close_code == 1005 ? 1000 : close_code);
                return;
            }
            // Client messages are JSON text. Reject unsupported binary commands.
            if (type == WEB_SOCKET_BINARY_FRAGMENT_BUFFER_TYPE || type == WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE) {
                Close(client.id, 1003);
                return;
            }
            if (type == WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE) {
                if (on_text) on_text(client.id, client.text);
                client.text.clear();
            }
            if (!client.closing && FAILED(WebSocketReceive(client.protocol, nullptr, nullptr))) client.dead = true;
            break;
        }
        case WEB_SOCKET_NO_ACTION:
            return;
        default:
            client.dead = true;
            return;
        }
    }
    if (!client.dead && !client.closing) PostMessageW(window_, message_, client.socket, WSAMAKESELECTREPLY(FD_READ, 0));
}

void WebSocketServerWin::Flush(Client& client) {
    while (!client.dead && client.output_offset < client.output.size()) {
        const int sent = send(client.socket, client.output.data() + client.output_offset,
                              static_cast<int>(client.output.size() - client.output_offset), 0);
        if (sent <= 0) {
            client.dead = sent == 0 || WSAGetLastError() != WSAEWOULDBLOCK;
            return;
        }
        client.output_offset += sent;
        client.last_write = Clock::now();
    }
    client.output.clear();
    client.output_offset = 0;
    if (client.closing) client.dead = true;
}

void WebSocketServerWin::Tick() {
    const auto now = Clock::now();
    for (auto& [_, client] : clients_) {
        if ((!client->upgraded && now - client->accepted >= kHandshakeTimeout) ||
            (!client->output.empty() && now - client->last_write >= kWriteTimeout)) {
            client->dead = true;
        }
    }
    ReapClients();
}

void WebSocketServerWin::ReapClients() {
    for (auto it = clients_.begin(); it != clients_.end();) {
        if (!it->second->dead) {
            ++it;
            continue;
        }
        const auto id = it->second->id;
        it = clients_.erase(it);
        if (on_closed) on_closed(id);
    }
}

WebSocketServerWin::Client* WebSocketServerWin::Find(ClientId id) const {
    for (const auto& [_, client] : clients_) {
        if (client->id == id && client->upgraded && !client->dead && !client->closing) return client.get();
    }
    return nullptr;
}

bool WebSocketServerWin::IsOpen(ClientId id) const { return Find(id) != nullptr; }

void WebSocketServerWin::SendText(ClientId id, std::string_view text) {
    if (auto* client = Find(id)) {
        WEB_SOCKET_BUFFER buffer{};
        buffer.Data.pbBuffer = reinterpret_cast<BYTE*>(const_cast<char*>(text.data()));
        buffer.Data.ulBufferLength = static_cast<ULONG>(text.size());
        client->Send(WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE, buffer);
        Flush(*client);
    }
}

void WebSocketServerWin::SendBinary(ClientId id, std::span<const std::uint8_t> bytes) {
    if (auto* client = Find(id)) {
        WEB_SOCKET_BUFFER buffer{};
        buffer.Data.pbBuffer = const_cast<BYTE*>(bytes.data());
        buffer.Data.ulBufferLength = static_cast<ULONG>(bytes.size());
        client->Send(WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE, buffer);
        Flush(*client);
    }
}

void WebSocketServerWin::Close(ClientId id, USHORT status) {
    if (auto* client = Find(id)) {
        client->closing = true;
        WEB_SOCKET_BUFFER buffer{};
        buffer.CloseStatus.usStatus = status;
        client->Send(WEB_SOCKET_CLOSE_BUFFER_TYPE, buffer);
        Flush(*client);
    }
}

} // namespace voicestick
