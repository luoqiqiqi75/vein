// http_proxy_server.h — streaming HTTP/HTTPS reverse proxy + static fallback server on libhv.
//
// Designed for ve::service::HostingServer:
//   - Proxied requests stream upload & download chunks without buffering full bodies.
//   - Static routes discard request bodies in bounded chunks without storing them.
//   - All socket / parser / timer state for a connection lives on its owning hv::EventLoop thread.
#pragma once

#include "http_server.h"

#include <cstdio>
#include <limits>
#include <optional>

namespace ve::transport {

struct ProxyTarget
{
    std::string host;
    std::string port;
    std::string target;
    bool        https     = false;
    uint32_t    timeoutMs = 30000;
};

namespace detail {

inline bool isStandardHopByHop(std::string_view name)
{
    static constexpr const char* kHop[] = {
        "host", "connection", "keep-alive", "transfer-encoding",
        "te", "trailer", "upgrade", "proxy-authorization",
        "proxy-authenticate", "expect"
    };
    for (const char* h : kHop) {
        if (iequals(name, h)) return true;
    }
    return false;
}

inline std::vector<std::string_view> parseConnectionTokens(
    const std::vector<std::pair<std::string, std::string>>& headers)
{
    std::vector<std::string_view> tokens;
    for (const auto& kv : headers) {
        if (!iequals(kv.first, "connection")) continue;
        std::string_view v = kv.second;
        while (!v.empty()) {
            auto comma = v.find(',');
            auto tok = comma == std::string_view::npos ? v : v.substr(0, comma);
            v = comma == std::string_view::npos ? std::string_view{} : v.substr(comma + 1);
            while (!tok.empty() && (tok.front() == ' ' || tok.front() == '\t')) tok.remove_prefix(1);
            while (!tok.empty() && (tok.back() == ' ' || tok.back() == '\t')) tok.remove_suffix(1);
            if (!tok.empty()) tokens.push_back(tok);
        }
    }
    return tokens;
}

inline void appendFilteredHeaders(
    const std::vector<std::pair<std::string, std::string>>& source,
    std::string& out, bool stripContentLength)
{
    auto connTokens = parseConnectionTokens(source);
    for (const auto& kv : source) {
        if (isStandardHopByHop(kv.first)) continue;
        if (stripContentLength && iequals(kv.first, "content-length")) continue;
        bool skip = false;
        for (auto tok : connTokens) {
            if (iequals(kv.first, tok)) { skip = true; break; }
        }
        if (skip) continue;
        out += kv.first;
        out += ": ";
        out += kv.second;
        out += "\r\n";
    }
}

inline std::string encodeChunk(const char* data, std::size_t len)
{
    char hdr[32];
    int n = std::snprintf(hdr, sizeof(hdr), "%zx\r\n", len);
    std::string out;
    out.reserve(static_cast<std::size_t>(n) + len + 2);
    out.append(hdr, static_cast<std::size_t>(n));
    out.append(data, len);
    out.append("\r\n", 2);
    return out;
}

inline std::string stripIpv6Brackets(std::string host)
{
    if (host.size() >= 2 && host.front() == '[' && host.back() == ']') {
        return host.substr(1, host.size() - 2);
    }
    return host;
}

} // namespace detail

class HttpProxyServer
{
public:
    using ChannelPtr = TcpServer::ChannelPtr;

    explicit HttpProxyServer(hv::EventLoopPtr loop) : _tcp(std::move(loop)) {}
    ~HttpProxyServer() { stop(); }

    HttpProxyServer(const HttpProxyServer&) = delete;
    HttpProxyServer& operator=(const HttpProxyServer&) = delete;

    uint64_t maxRequestBodyBytes = 64ull * 1024 * 1024;

    std::function<std::optional<ProxyTarget>(std::string_view)> resolveProxy;
    std::function<void(const ChannelPtr&)>                      onConnect;
    std::function<void(const ChannelPtr&, HttpRequest&&)>       onStaticRequest;
    std::function<void(const ChannelPtr&)>                      onClose;

    const hv::EventLoopPtr& loop() const noexcept { return _tcp.loop(); }

    bool start(const std::string& host, uint16_t port)
    {
        _tcp.onConnect = [this](const ChannelPtr& ch) {
            auto conn = std::make_shared<Conn>(this, ch);
            ch->setContextPtr(conn);
            if (onConnect) onConnect(ch);
        };
        _tcp.onMessage = [this](const ChannelPtr& ch, std::string_view data) {
            auto conn = ch->getContextPtr<Conn>();
            if (!conn) return;
            conn->onDownstreamData(data);
        };
        _tcp.onClose = [this](const ChannelPtr& ch) {
            if (auto conn = ch->getContextPtr<Conn>()) {
                conn->onDownstreamClosed();
            }
            if (onClose) onClose(ch);
            ch->deleteContextPtr();
        };
        return _tcp.start(host, port);
    }

    void stop() { _tcp.stop(); }
    bool isRunning() const noexcept { return _tcp.isRunning(); }
    uint16_t localPort() const noexcept { return _tcp.localPort(); }

    void sendResponse(const std::weak_ptr<hv::SocketChannel>& weak_ch,
                      const HttpResponse& rep, bool keep_alive, bool head_only = false)
    {
        sendStaticChunk(weak_ch, rep.serialize(keep_alive, head_only), true, keep_alive);
    }

    void sendStaticChunk(const std::weak_ptr<hv::SocketChannel>& weak_ch,
                         std::string data, bool is_final, bool keep_alive,
                         std::size_t high_water = 0, std::size_t low_water = 0,
                         std::function<void()> on_ready = {})
    {
        auto loop = _tcp.loop();
        if (!loop || !loop->isRunning() || !_tcp.isRunning()) return;
        loop->queueInLoop([weak_ch, data = std::move(data), is_final, keep_alive,
                           high_water, low_water, on_ready = std::move(on_ready)]() mutable {
            auto ch = weak_ch.lock();
            if (!ch || !ch->isConnected()) return;
            auto conn = ch->getContextPtr<Conn>();
            if (!conn || conn->mode != Conn::Mode::STATIC_STREAMING) return;

            if (!data.empty()) {
                if (ch->write(data.data(), static_cast<int>(data.size())) < 0) {
                    return;
                }
            }

            if (is_final) {
                conn->finishExchange(ch, keep_alive);
                return;
            }

            if (!on_ready) return;

            if (high_water == 0 || ch->writeBufsize() <= high_water) {
                on_ready();
                return;
            }

            ch->onwrite = [weak_ch, low_water, on_ready = std::move(on_ready)](hv::Buffer*) mutable {
                auto c = weak_ch.lock();
                if (!c) return;
                if (!c->isConnected()) {
                    c->onwrite = nullptr;
                    return;
                }
                if (c->writeBufsize() <= low_water) {
                    auto cb = std::move(on_ready);
                    c->onwrite = nullptr;
                    if (cb) cb();
                }
            };
        });
    }

    void closeChannel(const std::weak_ptr<hv::SocketChannel>& weakCh)
    {
        _tcp.closeChannel(weakCh);
    }

private:
    struct Conn : std::enable_shared_from_this<Conn>
    {
        enum class Mode {
            HEADERS,
            STATIC_DISCARD,
            STATIC_STREAMING,
            PROXY_CONNECTING,
            PROXY_STREAMING,
            DRAIN_AND_CLOSE,
            CLOSED
        };

        HttpProxyServer*                 owner = nullptr;
        std::weak_ptr<hv::SocketChannel> weakCh;
        http_parser                      reqParser{};
        http_parser_settings             reqSettings{};
        Mode                             mode = Mode::HEADERS;
        htimer_t*                        lingerTimer = nullptr;

        // Current downstream request headers/metadata
        HttpRequest req;
        std::string curField;
        std::string curValue;
        bool        inValue = false;
        bool        reqChunked = false;
        bool        reqHasContentLength = false;
        uint64_t    reqContentLength = 0;
        uint64_t    bodyBytesReceived = 0;
        bool        reqExpect100 = false;
        bool        reqComplete = false;
        bool        reqFailed = false;
        std::string nextReqTail;

        // Active upstream proxy exchange state (loop-thread only)
        ProxyTarget          proxyTarget;
        hio_t*               upstreamIo = nullptr;
        htimer_t*            deadlineTimer = nullptr;
        bool                 upstreamConnected = false;
        bool                 proxyFinished = false;
        bool                 respStarted = false;
        bool                 respKeepAlive = false;
        bool                 respStreamChunked = false;
        bool                 respInterim = false;
        bool                 respComplete = false;
        std::string          pendingUpstreamBody;

        http_parser          respParser{};
        http_parser_settings respSettings{};
        std::vector<std::pair<std::string, std::string>> respHeaders;
        std::string          respCurField;
        std::string          respCurValue;
        bool                 respInValue = false;

        Conn(HttpProxyServer* o, const ChannelPtr& ch) : owner(o), weakCh(ch)
        {
            initReqSettings();
            initRespSettings();
            resetReqParser();
        }

        ~Conn()
        {
            cancelLinger();
            cleanupUpstream();
        }

        void cancelLinger()
        {
            if (lingerTimer) {
                hevent_set_userdata(lingerTimer, nullptr);
                htimer_del(lingerTimer);
                lingerTimer = nullptr;
            }
        }

        static void shutdownSend(int fd)
        {
            if (fd < 0) return;
#ifdef _WIN32
            ::shutdown(fd, SD_SEND);
#else
            ::shutdown(fd, SHUT_WR);
#endif
        }

        static void onLingerCb(htimer_t* timer)
        {
            auto* c = static_cast<Conn*>(hevent_userdata(timer));
            if (!c) return;
            c->lingerTimer = nullptr;
            c->mode = Mode::CLOSED;
            if (auto ch = c->weakCh.lock(); ch && ch->isOpened()) {
                ch->close(false);
            }
        }

        // RFC 7230 §6.6 graceful tear-down: half-close write side after the error
        // response flushes, and drain unread request bytes briefly so the OS stack
        // does not emit TCP RST before the client reads the 4xx/5xx status.
        void beginGracefulClose(const ChannelPtr& ch)
        {
            mode = Mode::DRAIN_AND_CLOSE;
            ch->startRead();
            if (ch->isWriteComplete()) {
                shutdownSend(ch->fd());
            } else {
                std::weak_ptr<hv::SocketChannel> wch = ch;
                ch->onwrite = [wch](hv::Buffer*) {
                    if (auto c = wch.lock(); c && c->isWriteComplete()) {
                        shutdownSend(c->fd());
                        c->onwrite = nullptr;
                    }
                };
            }
            cancelLinger();
            lingerTimer = htimer_add(owner->loop()->loop(), &Conn::onLingerCb, 500, 1);
            if (lingerTimer) {
                hevent_set_userdata(lingerTimer, this);
            }
        }

        void initReqSettings()
        {
            http_parser_settings_init(&reqSettings);
            reqSettings.on_message_begin = [](http_parser* p) -> int {
                auto* c = static_cast<Conn*>(p->data);
                c->req = HttpRequest{};
                c->curField.clear();
                c->curValue.clear();
                c->inValue = false;
                c->reqChunked = false;
                c->reqHasContentLength = false;
                c->reqContentLength = 0;
                c->bodyBytesReceived = 0;
                c->reqExpect100 = false;
                c->reqComplete = false;
                c->reqFailed = false;
                c->mode = Mode::HEADERS;
                return 0;
            };
            reqSettings.on_url = [](http_parser* p, const char* at, size_t len) -> int {
                static_cast<Conn*>(p->data)->req.url.append(at, len);
                return 0;
            };
            reqSettings.on_header_field = [](http_parser* p, const char* at, size_t len) -> int {
                auto* c = static_cast<Conn*>(p->data);
                if (c->inValue) {
                    c->flushReqHeader();
                    c->inValue = false;
                }
                c->curField.append(at, len);
                return 0;
            };
            reqSettings.on_header_value = [](http_parser* p, const char* at, size_t len) -> int {
                auto* c = static_cast<Conn*>(p->data);
                c->inValue = true;
                c->curValue.append(at, len);
                return 0;
            };
            reqSettings.on_headers_complete = [](http_parser* p) -> int {
                return static_cast<Conn*>(p->data)->handleReqHeadersComplete(p);
            };
            reqSettings.on_body = [](http_parser* p, const char* at, size_t len) -> int {
                return static_cast<Conn*>(p->data)->handleReqBody(at, len);
            };
            reqSettings.on_message_complete = [](http_parser* p) -> int {
                return static_cast<Conn*>(p->data)->handleReqComplete(p);
            };
        }

        void initRespSettings()
        {
            http_parser_settings_init(&respSettings);
            respSettings.on_message_begin = [](http_parser* p) -> int {
                auto* c = static_cast<Conn*>(p->data);
                c->respHeaders.clear();
                c->respCurField.clear();
                c->respCurValue.clear();
                c->respInValue = false;
                c->respInterim = false;
                return 0;
            };
            respSettings.on_header_field = [](http_parser* p, const char* at, size_t len) -> int {
                auto* c = static_cast<Conn*>(p->data);
                if (c->respInValue) {
                    c->flushRespHeader();
                    c->respInValue = false;
                }
                c->respCurField.append(at, len);
                return 0;
            };
            respSettings.on_header_value = [](http_parser* p, const char* at, size_t len) -> int {
                auto* c = static_cast<Conn*>(p->data);
                c->respInValue = true;
                c->respCurValue.append(at, len);
                return 0;
            };
            respSettings.on_headers_complete = [](http_parser* p) -> int {
                return static_cast<Conn*>(p->data)->handleRespHeadersComplete(p);
            };
            respSettings.on_body = [](http_parser* p, const char* at, size_t len) -> int {
                return static_cast<Conn*>(p->data)->handleRespBody(at, len);
            };
            respSettings.on_message_complete = [](http_parser* p) -> int {
                return static_cast<Conn*>(p->data)->handleRespComplete();
            };
        }

        void resetReqParser()
        {
            http_parser_init(&reqParser, HTTP_REQUEST);
            reqParser.data = this;
        }

        void flushReqHeader()
        {
            if (!curField.empty()) {
                req.headers.emplace_back(std::move(curField), std::move(curValue));
                curField.clear();
                curValue.clear();
            }
        }

        void flushRespHeader()
        {
            if (!respCurField.empty()) {
                respHeaders.emplace_back(std::move(respCurField), std::move(respCurValue));
                respCurField.clear();
                respCurValue.clear();
            }
        }

        void sendErrorAndClose(int status, const char* text = nullptr)
        {
            reqFailed = true;
            cleanupUpstream();
            if (auto ch = weakCh.lock(); ch && ch->isConnected()) {
                HttpResponse rep;
                const char* msg = text ? text : http_status_str(static_cast<http_status>(status));
                rep.fillText(msg ? msg : "Error", status, "text/plain");
                std::string raw = rep.serialize(false, false);
                ch->write(raw.data(), static_cast<int>(raw.size()));
                beginGracefulClose(ch);
            } else {
                mode = Mode::CLOSED;
            }
        }

        int handleReqHeadersComplete(http_parser* p)
        {
            flushReqHeader();
            req.method    = static_cast<http_method>(p->method);
            req.httpMajor = p->http_major;
            req.httpMinor = p->http_minor;
            req.keepAlive = http_should_keep_alive(p) != 0;
            reqChunked    = (p->flags & F_CHUNKED) != 0;
            reqHasContentLength = (p->flags & F_CONTENTLENGTH) != 0
                && p->content_length != (std::numeric_limits<uint64_t>::max)();
            reqContentLength = reqHasContentLength ? p->content_length : 0;

            auto expect = req.header("expect");
            if (!expect.empty()) {
                if (!iequals(expect, "100-continue")) {
                    sendErrorAndClose(HTTP_STATUS_EXPECTATION_FAILED, "Unsupported Expect header");
                    return -1;
                }
                reqExpect100 = true;
            }

            if (reqHasContentLength && reqContentLength > owner->maxRequestBodyBytes) {
                sendErrorAndClose(HTTP_STATUS_PAYLOAD_TOO_LARGE,
                                  "Request body exceeds max_request_body_bytes");
                return -1;
            }

            std::optional<ProxyTarget> target;
            if (owner->resolveProxy) {
                target = owner->resolveProxy(req.url);
            }

            if (!target) {
                mode = Mode::STATIC_DISCARD;
                if (reqExpect100) {
                    if (auto ch = weakCh.lock(); ch && ch->isConnected()) {
                        static constexpr char cont[] = "HTTP/1.1 100 Continue\r\n\r\n";
                        ch->write(cont, static_cast<int>(sizeof(cont) - 1));
                    }
                }
                return 0;
            }

            if (target->https) {
#ifndef VE_ENABLE_SSL
                sendErrorAndClose(HTTP_STATUS_NOT_IMPLEMENTED,
                                  "HTTPS proxy not supported in this build");
                return -1;
#endif
            }

            startProxy(std::move(*target));
            return reqFailed ? -1 : 0;
        }

        int handleReqBody(const char* at, size_t len)
        {
            if (mode == Mode::CLOSED || reqFailed) return -1;
            bodyBytesReceived += len;
            if (bodyBytesReceived > owner->maxRequestBodyBytes) {
                if (mode == Mode::PROXY_CONNECTING || mode == Mode::PROXY_STREAMING) {
                    failProxy(HTTP_STATUS_PAYLOAD_TOO_LARGE);
                } else {
                    sendErrorAndClose(HTTP_STATUS_PAYLOAD_TOO_LARGE,
                                      "Request body exceeds max_request_body_bytes");
                }
                return -1;
            }

            if (mode == Mode::STATIC_DISCARD) {
                return 0;
            }

            if (mode == Mode::PROXY_CONNECTING) {
                pendingUpstreamBody.append(at, len);
                return 0;
            }

            if (mode == Mode::PROXY_STREAMING && upstreamIo && !proxyFinished) {
                writeUpstreamBodyChunk(at, len);
            }
            return 0;
        }

        int handleReqComplete(http_parser* p)
        {
            if (mode == Mode::CLOSED || reqFailed) return -1;
            reqComplete = true;

            if (mode == Mode::STATIC_DISCARD) {
                if (auto ch = weakCh.lock(); ch && ch->isConnected() && owner->onStaticRequest) {
                    mode = Mode::STATIC_STREAMING;
                    ch->stopRead();
                    http_parser_pause(p, 1);
                    HttpRequest completed = std::move(req);
                    req = HttpRequest{};
                    owner->onStaticRequest(ch, std::move(completed));
                    return 0;
                }
                mode = Mode::HEADERS;
                return 0;
            }

            if (mode == Mode::PROXY_STREAMING && upstreamIo && !proxyFinished) {
                if (reqChunked) {
                    hio_write(upstreamIo, "0\r\n\r\n", 5);
                }
            }

            // Pause parsing after this request so a follow-up keep-alive request
            // waits cleanly until the active proxy exchange finishes.
            if (auto ch = weakCh.lock(); ch && ch->isConnected()) {
                ch->stopRead();
            }
            http_parser_pause(p, 1);
            return 0;
        }

        void onDownstreamData(std::string_view data)
        {
            if (mode == Mode::CLOSED || mode == Mode::DRAIN_AND_CLOSE) return;
            size_t nparsed = http_parser_execute(&reqParser, &reqSettings, data.data(), data.size());
            if (reqFailed || mode == Mode::CLOSED) return;

            if (reqParser.http_errno == HPE_PAUSED) {
                if (nparsed < data.size()) {
                    nextReqTail.append(data.data() + nparsed, data.size() - nparsed);
                }
                return;
            }
            if (reqParser.http_errno != HPE_OK || nparsed != data.size()) {
                if (mode == Mode::PROXY_CONNECTING || mode == Mode::PROXY_STREAMING) {
                    failProxy(HTTP_STATUS_BAD_REQUEST);
                } else {
                    sendErrorAndClose(HTTP_STATUS_BAD_REQUEST, "Bad Request");
                }
            }
        }

        void onDownstreamClosed()
        {
            mode = Mode::CLOSED;
            proxyFinished = true;
            if (auto ch = weakCh.lock()) {
                ch->onwrite = nullptr;
            }
            cancelLinger();
            cleanupUpstream();
        }

        void finishExchange(const ChannelPtr& ch, bool keep_alive)
        {
            if (mode == Mode::CLOSED || mode == Mode::DRAIN_AND_CLOSE) return;
            if (!ch || !ch->isConnected()) {
                mode = Mode::CLOSED;
                return;
            }
            ch->onwrite = nullptr;
            if (!keep_alive) {
                mode = Mode::CLOSED;
                ch->close(false);
                return;
            }
            mode = Mode::HEADERS;
            resetReqParser();
            ch->startRead();
            if (!nextReqTail.empty()) {
                std::string tail = std::move(nextReqTail);
                nextReqTail.clear();
                onDownstreamData(tail);
            }
        }

        // ---- Upstream proxy exchange (all on owning hv::EventLoop thread) ----

        void startProxy(ProxyTarget target)
        {
            proxyTarget         = std::move(target);
            mode                = Mode::PROXY_CONNECTING;
            upstreamConnected   = false;
            proxyFinished       = false;
            respStarted         = false;
            respKeepAlive       = req.keepAlive;
            respStreamChunked   = false;
            respInterim         = false;
            respComplete        = false;
            pendingUpstreamBody.clear();
            respHeaders.clear();

            auto ch = weakCh.lock();
            if (!ch || !ch->isConnected()) {
                mode = Mode::CLOSED;
                reqFailed = true;
                return;
            }
            // Pause further socket reads while connecting upstream.
            ch->stopRead();

            std::string connectHost = detail::stripIpv6Brackets(proxyTarget.host);
            int connectPort = 0;
            if (!proxyTarget.port.empty()) {
                try { connectPort = std::stoi(proxyTarget.port); } catch (...) { connectPort = 0; }
            }
            if (connectPort <= 0) connectPort = proxyTarget.https ? 443 : 80;
            if (proxyTarget.port.empty()) proxyTarget.port = std::to_string(connectPort);

            hloop_t* hloop = owner->loop()->loop();
            upstreamIo = hio_create_socket(hloop, connectHost.c_str(), connectPort,
                                           HIO_TYPE_TCP, HIO_CLIENT_SIDE);
            if (!upstreamIo) {
                failProxy(HTTP_STATUS_BAD_GATEWAY);
                return;
            }

            if (proxyTarget.https) {
                hio_enable_ssl(upstreamIo);
                if (!is_ipaddr(connectHost.c_str())) {
                    hio_set_hostname(upstreamIo, connectHost.c_str());
                }
            }

            hevent_set_userdata(upstreamIo, this);
            hio_setcb_connect(upstreamIo, &Conn::onUpstreamConnectCb);
            hio_setcb_read(upstreamIo, &Conn::onUpstreamReadCb);
            hio_setcb_close(upstreamIo, &Conn::onUpstreamCloseCb);

            const uint32_t timeoutMs = (std::max)(uint32_t{1}, proxyTarget.timeoutMs);
            deadlineTimer = htimer_add(hloop, &Conn::onDeadlineCb, timeoutMs, 1);
            if (deadlineTimer) {
                hevent_set_userdata(deadlineTimer, this);
            }

            hio_connect(upstreamIo);
        }

        void cleanupUpstream()
        {
            if (deadlineTimer) {
                hevent_set_userdata(deadlineTimer, nullptr);
                htimer_del(deadlineTimer);
                deadlineTimer = nullptr;
            }
            if (upstreamIo) {
                hio_t* io = upstreamIo;
                upstreamIo = nullptr;
                hevent_set_userdata(io, nullptr);
                hio_setcb_connect(io, nullptr);
                hio_setcb_read(io, nullptr);
                hio_setcb_close(io, nullptr);
                hio_close(io);
            }
            pendingUpstreamBody.clear();
        }

        void failProxy(int status)
        {
            if (proxyFinished) return;
            proxyFinished = true;
            reqFailed = true;
            cleanupUpstream();

            auto ch = weakCh.lock();
            if (!ch || !ch->isConnected()) {
                mode = Mode::CLOSED;
                return;
            }
            if (!respStarted) {
                HttpResponse rep;
                const char* reason = http_status_str(static_cast<http_status>(status));
                rep.fillText(reason ? reason : "Bad Gateway", status, "text/plain");
                std::string raw = rep.serialize(false, false);
                ch->write(raw.data(), static_cast<int>(raw.size()));
                beginGracefulClose(ch);
            } else {
                mode = Mode::CLOSED;
                ch->close(false);
            }
        }

        void writeUpstreamBodyChunk(const char* data, std::size_t len)
        {
            if (!upstreamIo || len == 0) return;
            if (reqChunked) {
                std::string chunk = detail::encodeChunk(data, len);
                hio_write(upstreamIo, chunk.data(), chunk.size());
            } else {
                hio_write(upstreamIo, data, len);
            }
        }

        static void onDeadlineCb(htimer_t* timer)
        {
            auto* c = static_cast<Conn*>(hevent_userdata(timer));
            if (!c) return;
            c->deadlineTimer = nullptr;
            c->failProxy(HTTP_STATUS_GATEWAY_TIMEOUT);
        }

        static void onUpstreamConnectCb(hio_t* io)
        {
            auto* c = static_cast<Conn*>(hevent_userdata(io));
            if (!c || c->proxyFinished || c->mode == Mode::CLOSED) return;
            c->onUpstreamConnected();
        }

        static void onUpstreamReadCb(hio_t* io, void* buf, int readbytes)
        {
            auto* c = static_cast<Conn*>(hevent_userdata(io));
            if (!c || c->proxyFinished || c->mode == Mode::CLOSED) return;
            c->onUpstreamData(static_cast<const char*>(buf), static_cast<std::size_t>(readbytes));
        }

        static void onUpstreamCloseCb(hio_t* io)
        {
            auto* c = static_cast<Conn*>(hevent_userdata(io));
            if (!c) return;
            c->upstreamIo = nullptr;
            hevent_set_userdata(io, nullptr);
            c->onUpstreamClosed();
        }

        void onUpstreamConnected()
        {
            upstreamConnected = true;
            mode = Mode::PROXY_STREAMING;

            // Initialize upstream response parser
            http_parser_init(&respParser, HTTP_RESPONSE);
            respParser.data = this;

            // Build upstream HTTP/1.1 request header
            std::string hdr;
            hdr.reserve(512);
            hdr += http_method_str(req.method);
            hdr += ' ';
            hdr += proxyTarget.target;
            hdr += " HTTP/1.1\r\n";

            detail::appendFilteredHeaders(req.headers, hdr, true);

            std::string hostHdr = proxyTarget.host;
            if (hostHdr.find(':') != std::string::npos && hostHdr.front() != '[') {
                hostHdr = "[" + hostHdr + "]";
            }
            hostHdr += ":" + proxyTarget.port;
            hdr += "Host: ";
            hdr += hostHdr;
            hdr += "\r\nConnection: close\r\n";

            if (reqChunked) {
                hdr += "Transfer-Encoding: chunked\r\n";
            } else if (reqHasContentLength) {
                hdr += "Content-Length: ";
                hdr += std::to_string(reqContentLength);
                hdr += "\r\n";
            }
            hdr += "\r\n";

            hio_write(upstreamIo, hdr.data(), hdr.size());
            if (!upstreamIo || proxyFinished) return;

            // Flush any body bytes already received in the first downstream packet
            if (!pendingUpstreamBody.empty()) {
                writeUpstreamBodyChunk(pendingUpstreamBody.data(), pendingUpstreamBody.size());
                pendingUpstreamBody.clear();
                if (!upstreamIo || proxyFinished) return;
            }

            if (reqComplete) {
                if (reqChunked) {
                    hio_write(upstreamIo, "0\r\n\r\n", 5);
                    if (!upstreamIo || proxyFinished) return;
                }
            } else {
                if (reqExpect100) {
                    if (auto ch = weakCh.lock(); ch && ch->isConnected()) {
                        static constexpr char cont[] = "HTTP/1.1 100 Continue\r\n\r\n";
                        ch->write(cont, static_cast<int>(sizeof(cont) - 1));
                    }
                }
                if (auto ch = weakCh.lock(); ch && ch->isConnected()) {
                    ch->startRead();
                }
            }

            if (!upstreamIo || proxyFinished) return;
            hio_read_start(upstreamIo);
        }

        void onUpstreamData(const char* data, std::size_t len)
        {
            if (proxyFinished) return;
            size_t nparsed = http_parser_execute(&respParser, &respSettings, data, len);
            if (proxyFinished) return;
            if (respParser.http_errno != HPE_OK || nparsed != len) {
                failProxy(HTTP_STATUS_BAD_GATEWAY);
            }
        }

        void onUpstreamClosed()
        {
            if (proxyFinished) return;
            if (upstreamConnected && !respComplete) {
                // Signal EOF to http_parser so EOF-delimited responses complete cleanly.
                http_parser_execute(&respParser, &respSettings, "", 0);
            }
            if (!proxyFinished) {
                failProxy(HTTP_STATUS_BAD_GATEWAY);
            }
        }

        int handleRespHeadersComplete(http_parser* p)
        {
            flushRespHeader();
            const int status = static_cast<int>(p->status_code);
            if (status == 101) {
                failProxy(HTTP_STATUS_BAD_GATEWAY);
                return -1;
            }
            if (status >= 100 && status < 200) {
                respInterim = true;
                return 1; // 1xx responses carry no body; keep waiting for final response
            }

            auto ch = weakCh.lock();
            if (!ch || !ch->isConnected()) {
                proxyFinished = true;
                cleanupUpstream();
                return -1;
            }

            const bool isHead = (req.method == HTTP_HEAD);
            const bool noBodyStatus = (status == 204 || status == 304);
            const bool hasCL = (p->flags & F_CONTENTLENGTH) != 0
                && p->content_length != (std::numeric_limits<uint64_t>::max)();

            std::string hdr;
            hdr.reserve(512);
            hdr += "HTTP/1.";
            hdr += std::to_string(req.httpMinor);
            hdr += ' ';
            hdr += std::to_string(status);
            hdr += ' ';
            const char* reason = http_status_str(static_cast<http_status>(status));
            hdr += (reason && *reason) ? reason : "OK";
            hdr += "\r\n";

            detail::appendFilteredHeaders(respHeaders, hdr, true);

            respStreamChunked = false;
            if (hasCL) {
                hdr += "Content-Length: ";
                hdr += std::to_string(p->content_length);
                hdr += "\r\n";
            } else if (!isHead && !noBodyStatus) {
                if (req.httpMajor > 1 || (req.httpMajor == 1 && req.httpMinor >= 1)) {
                    hdr += "Transfer-Encoding: chunked\r\n";
                    respStreamChunked = true;
                } else {
                    respKeepAlive = false;
                }
            }

            hdr += "Connection: ";
            hdr += respKeepAlive ? "keep-alive" : "close";
            hdr += "\r\n\r\n";

            respStarted = true;
            ch->write(hdr.data(), static_cast<int>(hdr.size()));

            return (isHead || noBodyStatus) ? 1 : 0;
        }

        int handleRespBody(const char* at, size_t len)
        {
            if (proxyFinished || len == 0) return 0;
            auto ch = weakCh.lock();
            if (!ch || !ch->isConnected()) {
                proxyFinished = true;
                cleanupUpstream();
                return -1;
            }
            if (respStreamChunked) {
                std::string chunk = detail::encodeChunk(at, len);
                ch->write(chunk.data(), static_cast<int>(chunk.size()));
            } else {
                ch->write(at, static_cast<int>(len));
            }
            return 0;
        }

        int handleRespComplete()
        {
            if (respInterim) {
                respInterim = false;
                respHeaders.clear();
                return 0;
            }
            if (proxyFinished) return 0;
            respComplete = true;
            proxyFinished = true;

            auto ch = weakCh.lock();
            if (ch && ch->isConnected() && respStreamChunked) {
                ch->write("0\r\n\r\n", 5);
            }

            cleanupUpstream();
            finishExchange(ch, respKeepAlive);
            return 0;
        }
    };

    TcpServer _tcp;
};

} // namespace ve::transport
