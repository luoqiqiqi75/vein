// http_server.h — pipelining-safe HTTP/1.1 server built on transport::TcpServer + libhv http_parser.
#pragma once

#include "runtime.h"

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
#include <hv/httpdef.h>
#include <hv/http_parser.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ve::transport {

struct HttpRequest
{
    http_method method    = HTTP_GET;
    std::string url;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    bool        keepAlive = true;
    uint16_t    httpMajor = 1;
    uint16_t    httpMinor = 1;

    std::string_view path() const noexcept
    {
        auto cut = url.find_first_of("?#");
        return cut == std::string::npos ? std::string_view(url) : std::string_view(url.data(), cut);
    }

    std::string_view query() const noexcept
    {
        auto q = url.find('?');
        if (q == std::string::npos) return {};
        auto end = url.find('#', q + 1);
        return end == std::string::npos
            ? std::string_view(url.data() + q + 1, url.size() - q - 1)
            : std::string_view(url.data() + q + 1, end - q - 1);
    }

    std::string_view header(std::string_view name) const noexcept
    {
        for (const auto& kv : headers) {
            if (iequals(kv.first, name)) return kv.second;
        }
        return {};
    }
};

struct HttpResponse
{
    int         status      = HTTP_STATUS_OK;
    std::string contentType = "text/plain";
    std::string body;
    std::vector<std::pair<std::string, std::string>> headers;

    void fillJson(std::string json, int st = HTTP_STATUS_OK)
    {
        status      = st;
        contentType = "application/json";
        body        = std::move(json);
    }

    void fillText(std::string text, int st = HTTP_STATUS_OK, std::string ct = "text/plain")
    {
        status      = st;
        contentType = std::move(ct);
        body        = std::move(text);
    }

    std::string serialize(bool keepAlive, bool headOnly = false) const
    {
        const char* reason = http_status_str(static_cast<http_status>(status));
        if (!reason || *reason == '\0') reason = "OK";

        std::string out;
        out.reserve(160 + (headOnly ? 0 : body.size()));
        out += "HTTP/1.1 ";
        out += std::to_string(status);
        out += ' ';
        out += reason;
        out += "\r\n";
        if (!contentType.empty()) {
            out += "Content-Type: ";
            out += contentType;
            out += "\r\n";
        }
        for (const auto& kv : headers) {
            out += kv.first;
            out += ": ";
            out += kv.second;
            out += "\r\n";
        }
        out += "Content-Length: ";
        out += std::to_string(body.size());
        out += "\r\nConnection: ";
        out += keepAlive ? "keep-alive" : "close";
        out += "\r\n\r\n";
        if (!headOnly && !body.empty()) {
            out += body;
        }
        return out;
    }
};

class HttpServer
{
public:
    using ChannelPtr = TcpServer::ChannelPtr;

    explicit HttpServer(hv::EventLoopPtr loop) : _tcp(std::move(loop)) {}
    ~HttpServer() { stop(); }

    HttpServer(const HttpServer&) = delete;
    HttpServer& operator=(const HttpServer&) = delete;

    std::function<void(const ChannelPtr&)>                onConnect;
    std::function<void(const ChannelPtr&, HttpRequest&&)> onRequest;
    std::function<void(const ChannelPtr&)>                onClose;

    std::size_t maxPayload = 16u * 1024u * 1024u;

    const hv::EventLoopPtr& loop() const noexcept { return _tcp.loop(); }

    bool start(const std::string& host, uint16_t port)
    {
        _tcp.onConnect = [this](const ChannelPtr& ch) {
            auto state = std::make_shared<ConnState>(this, ch);
            ch->setContextPtr(state);
            if (onConnect) onConnect(ch);
        };
        _tcp.onMessage = [this](const ChannelPtr& ch, std::string_view data) {
            auto state = ch->getContextPtr<ConnState>();
            if (!state) return;
            if (state->tooLarge) return;
            if (!state->feed(data)) {
                if (state->tooLarge) {
                    HttpResponse rep;
                    rep.fillJson("{\"error\":\"payload too large\"}", 413);
                    sendResponse(ch, rep, false);
                } else {
                    ch->close(false);
                }
            }
        };
        _tcp.onClose = [this](const ChannelPtr& ch) {
            if (onClose) onClose(ch);
            ch->deleteContextPtr();
        };
        return _tcp.start(host, port);
    }

    void stop() { _tcp.stop(); }
    bool isRunning() const noexcept { return _tcp.isRunning(); }
    uint16_t localPort() const noexcept { return _tcp.localPort(); }

    void sendResponse(const std::weak_ptr<hv::SocketChannel>& weakCh,
                      const HttpResponse& rep, bool keepAlive, bool headOnly = false)
    {
        _tcp.send(weakCh, rep.serialize(keepAlive, headOnly), !keepAlive);
    }

    void closeChannel(const std::weak_ptr<hv::SocketChannel>& weakCh)
    {
        _tcp.closeChannel(weakCh);
    }

private:
    struct ConnState
    {
        HttpServer*                  owner = nullptr;
        std::weak_ptr<hv::SocketChannel> weakCh;
        http_parser                  parser{};
        http_parser_settings         settings{};
        HttpRequest                  current;
        std::string                  curField;
        std::string                  curValue;
        bool                         inValue = false;
        bool                         tooLarge = false;

        ConnState(HttpServer* o, const ChannelPtr& ch) : owner(o), weakCh(ch)
        {
            http_parser_settings_init(&settings);
            settings.on_message_begin = [](http_parser* p) -> int {
                auto* s = static_cast<ConnState*>(p->data);
                s->current = HttpRequest{};
                s->curField.clear();
                s->curValue.clear();
                s->inValue = false;
                return 0;
            };
            settings.on_url = [](http_parser* p, const char* at, size_t len) -> int {
                static_cast<ConnState*>(p->data)->current.url.append(at, len);
                return 0;
            };
            settings.on_header_field = [](http_parser* p, const char* at, size_t len) -> int {
                auto* s = static_cast<ConnState*>(p->data);
                if (s->inValue) {
                    s->flushHeader();
                    s->inValue = false;
                }
                s->curField.append(at, len);
                return 0;
            };
            settings.on_header_value = [](http_parser* p, const char* at, size_t len) -> int {
                auto* s = static_cast<ConnState*>(p->data);
                s->inValue = true;
                s->curValue.append(at, len);
                return 0;
            };
            settings.on_headers_complete = [](http_parser* p) -> int {
                auto* s = static_cast<ConnState*>(p->data);
                s->flushHeader();
                s->current.method    = static_cast<http_method>(p->method);
                s->current.httpMajor = p->http_major;
                s->current.httpMinor = p->http_minor;
                s->current.keepAlive = http_should_keep_alive(p) != 0;
                if (p->content_length != UINT64_MAX && p->content_length > s->owner->maxPayload) {
                    s->tooLarge = true;
                    return -1;
                }
                if (iequals(s->current.header("Expect"), "100-continue")) {
                    if (auto ch = s->weakCh.lock(); ch && ch->isConnected()) {
                        static constexpr char cont[] = "HTTP/1.1 100 Continue\r\n\r\n";
                        ch->write(cont, static_cast<int>(sizeof(cont) - 1));
                    }
                }
                return 0;
            };
            settings.on_body = [](http_parser* p, const char* at, size_t len) -> int {
                auto* s = static_cast<ConnState*>(p->data);
                if (len > s->owner->maxPayload - s->current.body.size()) {
                    s->tooLarge = true;
                    return -1;
                }
                s->current.body.append(at, len);
                return 0;
            };
            settings.on_message_complete = [](http_parser* p) -> int {
                auto* s = static_cast<ConnState*>(p->data);
                if (auto ch = s->weakCh.lock(); ch && s->owner->onRequest) {
                    HttpRequest req = std::move(s->current);
                    s->current = HttpRequest{};
                    s->owner->onRequest(ch, std::move(req));
                }
                return 0;
            };
            http_parser_init(&parser, HTTP_REQUEST);
            parser.data = this;
        }

        void flushHeader()
        {
            if (!curField.empty()) {
                current.headers.emplace_back(std::move(curField), std::move(curValue));
                curField.clear();
                curValue.clear();
            }
        }

        bool feed(std::string_view data)
        {
            size_t nparsed = http_parser_execute(&parser, &settings, data.data(), data.size());
            if (parser.http_errno != HPE_OK || nparsed != data.size()) {
                return false;
            }
            return true;
        }
    };

    TcpServer _tcp;
};

} // namespace ve::transport
