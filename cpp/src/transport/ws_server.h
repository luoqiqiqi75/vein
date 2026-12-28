// ws_server.h — RFC 6455 WebSocket server built on transport::TcpServer + libhv WebSocketParser.
#pragma once

#include "runtime.h"

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
#include <hv/httpdef.h>
#include <hv/http_parser.h>
#include <hv/wsdef.h>
#include <hv/WebSocketParser.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ve::transport {

class WsServer
{
public:
    using ChannelPtr = TcpServer::ChannelPtr;

    explicit WsServer(hv::EventLoopPtr loop) : _tcp(std::move(loop)) {}
    ~WsServer() { stop(); }

    WsServer(const WsServer&) = delete;
    WsServer& operator=(const WsServer&) = delete;

    std::function<void(const ChannelPtr&)>                   onOpen;
    std::function<void(const ChannelPtr&, std::string_view)> onMessage;
    std::function<void(const ChannelPtr&)>                   onClose;

    std::vector<std::string> allowed_origins;
    int                      ping_interval_ms = 0;

    const hv::EventLoopPtr& loop() const noexcept { return _tcp.loop(); }

    bool start(const std::string& host, uint16_t port)
    {
        _loopback_bind = isLoopbackHost(host);
        _tcp.onConnect = [this](const ChannelPtr& ch) {
            auto state = std::make_shared<ConnState>(this, ch);
            ch->setContextPtr(state);
        };
        _tcp.onMessage = [this](const ChannelPtr& ch, std::string_view data) {
            auto state = ch->getContextPtr<ConnState>();
            if (!state) return;
            if (!state->feed(data)) {
                ch->close(false);
            }
        };
        _tcp.onClose = [this](const ChannelPtr& ch) {
            if (auto state = ch->getContextPtr<ConnState>(); state && state->opened) {
                if (onClose) onClose(ch);
            }
            ch->deleteContextPtr();
        };
        return _tcp.start(host, port);
    }

    void stop() { _tcp.stop(); }
    bool isRunning() const noexcept { return _tcp.isRunning(); }
    uint16_t localPort() const noexcept { return _tcp.localPort(); }

    static std::string buildServerFrame(std::string_view payload, enum ws_opcode opcode = WS_OPCODE_TEXT)
    {
        const int sz = ws_calc_frame_size(static_cast<int>(payload.size()), false);
        std::string frame(static_cast<std::size_t>(sz), '\0');
        ws_server_build_frame(frame.data(), payload.data(), static_cast<int>(payload.size()), opcode, true);
        return frame;
    }

    void sendText(const std::weak_ptr<hv::SocketChannel>& weakCh, std::string_view msg)
    {
        _tcp.send(weakCh, buildServerFrame(msg, WS_OPCODE_TEXT), false);
    }

    void closeChannel(const std::weak_ptr<hv::SocketChannel>& weakCh)
    {
        _tcp.closeChannel(weakCh);
    }

private:
    static std::string_view trimWs(std::string_view sv) noexcept
    {
        while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) sv.remove_prefix(1);
        while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) sv.remove_suffix(1);
        return sv;
    }

    static std::string_view stripPortAndBrackets(std::string_view host_port) noexcept
    {
        host_port = trimWs(host_port);
        if (host_port.empty()) return {};
        if (host_port.front() == '[') {
            auto end = host_port.find(']');
            return end == std::string_view::npos ? std::string_view{} : host_port.substr(1, end - 1);
        }
        auto colon = host_port.rfind(':');
        if (colon != std::string_view::npos && host_port.find(':') == colon) {
            return host_port.substr(0, colon);
        }
        return host_port;
    }

    static bool isLoopbackHost(std::string_view host) noexcept
    {
        host = stripPortAndBrackets(host);
        return iequals(host, "127.0.0.1") || iequals(host, "localhost") || host == "::1";
    }

    static std::string_view extractOriginHost(std::string_view origin) noexcept
    {
        origin = trimWs(origin);
        auto sep = origin.find("://");
        if (sep == std::string_view::npos) return {};
        auto rest = origin.substr(sep + 3);
        auto slash = rest.find_first_of("/?#");
        if (slash != std::string_view::npos) rest = rest.substr(0, slash);
        return stripPortAndBrackets(rest);
    }

    bool isHandshakeAllowed(std::string_view host_header, std::string_view origin_header) const noexcept
    {
        const auto req_host = stripPortAndBrackets(host_header);
        if (_loopback_bind && !req_host.empty() && !isLoopbackHost(req_host)) {
            return false;
        }
        origin_header = trimWs(origin_header);
        if (origin_header.empty()) return true;

        if (!allowed_origins.empty()) {
            for (const auto& allowed : allowed_origins) {
                if (allowed == "*" || iequals(origin_header, allowed)) return true;
            }
            return false;
        }

        const auto origin_host = extractOriginHost(origin_header);
        if (origin_host.empty()) return false;
        if (!req_host.empty() && iequals(origin_host, req_host)) return true;
        if (isLoopbackHost(origin_host) && (_loopback_bind || isLoopbackHost(req_host))) return true;
        return false;
    }

    struct ConnState
    {
        WsServer*                        owner = nullptr;
        std::weak_ptr<hv::SocketChannel> weakCh;
        http_parser                      httpParser{};
        http_parser_settings             httpSettings{};
        WebSocketParser                  wsParser;
        std::string                      curField;
        std::string                      curValue;
        bool                             inValue = false;
        std::string                      wsKey;
        std::string                      wsProtocol;
        std::string                      host_header;
        std::string                      origin_header;
        bool                             hasUpgrade = false;
        bool                             handshakeDone = false;
        bool                             opened = false;
        bool                             alive = true;

        ConnState(WsServer* o, const ChannelPtr& ch) : owner(o), weakCh(ch)
        {
            http_parser_settings_init(&httpSettings);
            httpSettings.on_header_field = [](http_parser* p, const char* at, size_t len) -> int {
                auto* s = static_cast<ConnState*>(p->data);
                if (s->inValue) {
                    s->flushHeader();
                    s->inValue = false;
                }
                s->curField.append(at, len);
                return 0;
            };
            httpSettings.on_header_value = [](http_parser* p, const char* at, size_t len) -> int {
                auto* s = static_cast<ConnState*>(p->data);
                s->inValue = true;
                s->curValue.append(at, len);
                return 0;
            };
            httpSettings.on_headers_complete = [](http_parser* p) -> int {
                auto* s = static_cast<ConnState*>(p->data);
                s->flushHeader();
                return 0;
            };
            httpSettings.on_message_complete = [](http_parser* p) -> int {
                auto* s = static_cast<ConnState*>(p->data);
                s->handshakeDone = true;
                return 0;
            };
            http_parser_init(&httpParser, HTTP_REQUEST);
            httpParser.data = this;

            wsParser.onMessage = [this](int opcode, const std::string& msg) {
                auto ch = weakCh.lock();
                if (!ch || !ch->isConnected()) return;
                alive = true;
                switch (opcode) {
                case WS_OPCODE_TEXT:
                case WS_OPCODE_BINARY:
                    if (owner->onMessage) owner->onMessage(ch, msg);
                    break;
                case WS_OPCODE_PING: {
                    auto pong = WsServer::buildServerFrame(msg, WS_OPCODE_PONG);
                    ch->write(pong.data(), static_cast<int>(pong.size()));
                    break;
                }
                case WS_OPCODE_PONG:
                    break;
                case WS_OPCODE_CLOSE: {
                    auto closeFrame = WsServer::buildServerFrame(msg, WS_OPCODE_CLOSE);
                    ch->write(closeFrame.data(), static_cast<int>(closeFrame.size()));
                    ch->close(false);
                    break;
                }
                default:
                    break;
                }
            };
        }

        void flushHeader()
        {
            if (curField.empty()) return;
            if (iequals(curField, "Upgrade") && iequals(curValue, "websocket")) {
                hasUpgrade = true;
            } else if (iequals(curField, SEC_WEBSOCKET_KEY)) {
                wsKey = curValue;
            } else if (iequals(curField, SEC_WEBSOCKET_PROTOCOL) && wsProtocol.empty()) {
                auto comma = curValue.find(',');
                wsProtocol = comma == std::string::npos ? curValue : curValue.substr(0, comma);
            } else if (iequals(curField, "Host")) {
                host_header = curValue;
            } else if (iequals(curField, "Origin")) {
                origin_header = curValue;
            }
            curField.clear();
            curValue.clear();
        }

        bool completeHandshake()
        {
            auto ch = weakCh.lock();
            if (!ch || !ch->isConnected()) return false;
            if (!hasUpgrade || wsKey.empty()) {
                static constexpr char bad[] =
                    "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                ch->write(bad, static_cast<int>(sizeof(bad) - 1));
                return false;
            }
            if (!owner->isHandshakeAllowed(host_header, origin_header)) {
                static constexpr char forbidden[] =
                    "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                ch->write(forbidden, static_cast<int>(sizeof(forbidden) - 1));
                return false;
            }
            char accept[64] = {0};
            ws_encode_key(wsKey.c_str(), accept);
            std::string rep =
                "HTTP/1.1 101 Switching Protocols\r\n"
                "Upgrade: websocket\r\n"
                "Connection: Upgrade\r\n"
                "Sec-WebSocket-Accept: ";
            rep += accept;
            rep += "\r\n";
            if (!wsProtocol.empty()) {
                rep += "Sec-WebSocket-Protocol: ";
                rep += wsProtocol;
                rep += "\r\n";
            }
            rep += "\r\n";
            ch->write(rep.data(), static_cast<int>(rep.size()));
            opened = true;
            alive = true;
            if (owner->ping_interval_ms > 0) {
                std::weak_ptr<hv::SocketChannel> weak = ch;
                ch->setHeartbeat(owner->ping_interval_ms, [weak]() {
                    auto c = weak.lock();
                    if (!c || !c->isConnected()) return;
                    auto st = c->getContextPtr<ConnState>();
                    if (!st) return;
                    if (!st->alive) {
                        c->close(false);
                        return;
                    }
                    st->alive = false;
                    auto ping = WsServer::buildServerFrame({}, WS_OPCODE_PING);
                    c->write(ping.data(), static_cast<int>(ping.size()));
                });
            }
            if (owner->onOpen) owner->onOpen(ch);
            return true;
        }

        bool feed(std::string_view data)
        {
            if (!opened) {
                size_t nparsed = http_parser_execute(&httpParser, &httpSettings, data.data(), data.size());
                if (httpParser.http_errno != HPE_OK && !httpParser.upgrade) {
                    return false;
                }
                if (httpParser.upgrade || handshakeDone) {
                    if (!completeHandshake()) return false;
                    if (nparsed < data.size()) {
                        const char* rem = data.data() + nparsed;
                        const size_t rlen = data.size() - nparsed;
                        int fed = wsParser.FeedRecvData(rem, rlen);
                        return fed == static_cast<int>(rlen);
                    }
                }
                return true;
            }
            int fed = wsParser.FeedRecvData(data.data(), data.size());
            return fed == static_cast<int>(data.size());
        }
    };

    TcpServer _tcp;
    bool      _loopback_bind = false;
};

} // namespace ve::transport
