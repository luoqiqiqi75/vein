// Real sockets verify upload streaming, framing, limits and proxy deadlines.
#include <ve/entry.h>
#include <ve/service/hosting_service.h>
#include "../../src/util/transport/runtime.h"

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
#include <hv/httpdef.h>
#include <hv/http_parser.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace ve;
using namespace std::chrono_literals;

namespace {

void require(bool value, const char* message)
{
    if (!value) throw std::runtime_error(message);
}

uint16_t unusedPort()
{
#ifdef _WIN32
    WSAInit();
#endif
    int fd = static_cast<int>(::socket(AF_INET, SOCK_STREAM, 0));
    require(fd >= 0, "failed to create probe socket");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    require(::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0, "failed to bind probe socket");
    socklen_t len = sizeof(addr);
    require(::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0, "failed to inspect probe port");
    closesocket(fd);
    return ntohs(addr.sin_port);
}

uint64_t checksum(std::string_view data, uint64_t hash = 14695981039346656037ull)
{
    for (unsigned char c : data) hash = (hash ^ c) * 1099511628211ull;
    return hash;
}

struct Observations {
    std::mutex mutex;
    std::condition_variable changed;
    std::size_t bytes = 0;
    int longRequests = 0;
};

struct UpstreamConn {
    hv::EventLoopPtr loop;
    std::weak_ptr<hv::SocketChannel> weakCh;
    Observations& seen;
    http_parser parser{};
    http_parser_settings settings{};
    htimer_t* delayTimer = nullptr;

    http_method method = HTTP_GET;
    std::string target;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string curField, curValue;
    bool inValue = false;
    std::size_t bytes = 0;
    uint64_t hash = 14695981039346656037ull;

    UpstreamConn(hv::EventLoopPtr l, const hv::SocketChannelPtr& ch, Observations& obs)
        : loop(std::move(l)), weakCh(ch), seen(obs)
    {
        http_parser_settings_init(&settings);
        settings.on_url = [](http_parser* p, const char* at, size_t len) -> int {
            static_cast<UpstreamConn*>(p->data)->target.append(at, len);
            return 0;
        };
        settings.on_header_field = [](http_parser* p, const char* at, size_t len) -> int {
            auto* c = static_cast<UpstreamConn*>(p->data);
            if (c->inValue) { c->flushHeader(); c->inValue = false; }
            c->curField.append(at, len);
            return 0;
        };
        settings.on_header_value = [](http_parser* p, const char* at, size_t len) -> int {
            auto* c = static_cast<UpstreamConn*>(p->data);
            c->inValue = true;
            c->curValue.append(at, len);
            return 0;
        };
        settings.on_headers_complete = [](http_parser* p) -> int {
            auto* c = static_cast<UpstreamConn*>(p->data);
            c->flushHeader();
            c->method = static_cast<http_method>(p->method);
            if (c->target == "/v1/long-delay") {
                std::lock_guard<std::mutex> lk(c->seen.mutex);
                ++c->seen.longRequests;
                c->seen.changed.notify_all();
            }
            return 0;
        };
        settings.on_body = [](http_parser* p, const char* at, size_t len) -> int {
            auto* c = static_cast<UpstreamConn*>(p->data);
            c->bytes += len;
            c->hash = checksum({at, len}, c->hash);
            {
                std::lock_guard<std::mutex> lk(c->seen.mutex);
                c->seen.bytes += len;
                c->seen.changed.notify_all();
            }
            return 0;
        };
        settings.on_message_complete = [](http_parser* p) -> int {
            static_cast<UpstreamConn*>(p->data)->reply();
            return 0;
        };
        http_parser_init(&parser, HTTP_REQUEST);
        parser.data = this;
    }

    ~UpstreamConn() { cancelTimer(); }

    void cancelTimer()
    {
        if (delayTimer) {
            hevent_set_userdata(delayTimer, nullptr);
            htimer_del(delayTimer);
            delayTimer = nullptr;
        }
    }

    void flushHeader()
    {
        if (!curField.empty()) {
            headers.emplace_back(std::move(curField), std::move(curValue));
            curField.clear();
            curValue.clear();
        }
    }

    std::string header(std::string_view name) const
    {
        for (const auto& kv : headers) {
            if (transport::iequals(kv.first, name)) return kv.second;
        }
        return {};
    }

    void feed(std::string_view data)
    {
        http_parser_execute(&parser, &settings, data.data(), data.size());
    }

    void reply()
    {
        if (target == "/v1/delay" || target == "/v1/long-delay") {
            uint32_t ms = (target == "/v1/delay") ? 400 : 31000;
            delayTimer = htimer_add(loop->loop(), [](htimer_t* t) {
                auto* c = static_cast<UpstreamConn*>(hevent_userdata(t));
                if (!c) return;
                c->delayTimer = nullptr;
                c->send();
            }, ms, 1);
            if (delayTimer) hevent_set_userdata(delayTimer, this);
        } else {
            send();
        }
    }

    void send()
    {
        auto ch = weakCh.lock();
        if (!ch || !ch->isConnected()) return;

        std::string body;
        if (target == "/v1/large") body.assign(3 * 1024 * 1024, 'r');
        else body = target + " " + std::to_string(bytes) + " " + std::to_string(hash);

        std::string raw;
        raw.reserve(512 + body.size());
        raw += "HTTP/1.1 200 OK\r\n";
        raw += "Connection: close\r\n";
        raw += "X-Upstream-Host: " + header("host") + "\r\n";
        raw += "X-Content-Type: " + header("content-type") + "\r\n";
        raw += "X-Hop-Leaked: " + std::string(header("x-private-hop").empty() ? "no" : "yes") + "\r\n";
        raw += "Set-Cookie: a=1\r\n";
        raw += "Set-Cookie: b=2\r\n";

        if (target == "/v1/chunked") {
            raw += "Transfer-Encoding: chunked\r\n\r\n";
            if (method != HTTP_HEAD) {
                char hex[32];
                int n = std::snprintf(hex, sizeof(hex), "%zx\r\n", body.size());
                raw.append(hex, static_cast<std::size_t>(n));
                raw += body;
                raw += "\r\n0\r\n\r\n";
            }
        } else if (target == "/v1/eof") {
            raw += "\r\n";
            if (method != HTTP_HEAD) raw += body;
        } else {
            raw += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n";
            if (method != HTTP_HEAD) raw += body;
        }

        ch->write(raw.data(), static_cast<int>(raw.size()));
        ch->close(false);
    }
};

class Upstream {
    hv::EventLoopThread thread_;
    std::unique_ptr<transport::TcpServer> server_;
    uint16_t port_ = 0;
public:
    Observations seen;

    Upstream()
    {
        transport::silenceLog();
        thread_.start(true);
        port_ = unusedPort();
        server_ = std::make_unique<transport::TcpServer>(thread_.loop());
        server_->onConnect = [this](const hv::SocketChannelPtr& ch) {
            ch->setContextPtr(std::make_shared<UpstreamConn>(thread_.loop(), ch, seen));
        };
        server_->onMessage = [](const hv::SocketChannelPtr& ch, std::string_view data) {
            if (auto c = ch->getContextPtr<UpstreamConn>()) c->feed(data);
        };
        server_->onClose = [](const hv::SocketChannelPtr& ch) {
            if (auto c = ch->getContextPtr<UpstreamConn>()) c->cancelTimer();
            ch->deleteContextPtr();
        };
        require(server_->start("127.0.0.1", port_), "upstream failed to listen");
    }

    ~Upstream()
    {
        if (server_) server_->stop();
        thread_.stop(true);
    }

    uint16_t port() const { return port_; }
};

struct TestHttpResponse {
    int status = 0;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;

    std::string header(std::string_view name) const
    {
        for (const auto& kv : headers) {
            if (transport::iequals(kv.first, name)) return kv.second;
        }
        return {};
    }

    std::size_t countHeader(std::string_view name) const
    {
        std::size_t n = 0;
        for (const auto& kv : headers) {
            if (transport::iequals(kv.first, name)) ++n;
        }
        return n;
    }
};

class BlockingSocket {
    int fd_ = -1;
    std::string rxBuf_;
public:
    BlockingSocket()
    {
#ifdef _WIN32
        WSAInit();
#endif
    }
    ~BlockingSocket() { close(); }

    void connect(uint16_t port, std::chrono::milliseconds timeout = 10s)
    {
        fd_ = static_cast<int>(::socket(AF_INET, SOCK_STREAM, 0));
        require(fd_ >= 0, "client socket creation failed");
        so_rcvtimeo(fd_, static_cast<int>(timeout.count()));
        so_sndtimeo(fd_, static_cast<int>(timeout.count()));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        require(::connect(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0,
                "client connect failed");
    }

    void close()
    {
        if (fd_ >= 0) {
            closesocket(fd_);
            fd_ = -1;
        }
    }

    void writeAll(std::string_view data)
    {
        std::size_t off = 0;
        while (off < data.size()) {
            int n = static_cast<int>(::send(fd_, data.data() + off,
                static_cast<int>(data.size() - off), 0));
            require(n > 0, "socket write failed");
            off += static_cast<std::size_t>(n);
        }
    }

    int readInterimStatus()
    {
        while (rxBuf_.find("\r\n\r\n") == std::string::npos) {
            char tmp[4096];
            int n = static_cast<int>(::recv(fd_, tmp, sizeof(tmp), 0));
            require(n > 0, "socket read failed waiting for interim response");
            rxBuf_.append(tmp, static_cast<std::size_t>(n));
        }
        auto end = rxBuf_.find("\r\n\r\n");
        std::string head = rxBuf_.substr(0, end);
        rxBuf_.erase(0, end + 4);
        int code = 0;
        if (auto sp = head.find(' '); sp != std::string::npos) {
            code = std::atoi(head.c_str() + sp + 1);
        }
        return code;
    }

    void setRecvBuf(int bytes)
    {
        ::setsockopt(fd_, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&bytes), sizeof(bytes));
    }

    void readSome(std::size_t min_bytes)
    {
        while (rxBuf_.size() < min_bytes) {
            char tmp[1024];
            int n = static_cast<int>(::recv(fd_, tmp, sizeof(tmp), 0));
            require(n > 0, "socket read failed waiting for initial bytes");
            rxBuf_.append(tmp, static_cast<std::size_t>(n));
        }
    }

    TestHttpResponse readResponse(bool headOnly = false, int recv_chunk = 16384,
                                  std::chrono::milliseconds pace = 0ms)
    {
        struct ParseCtx {
            TestHttpResponse resp;
            std::string curField, curValue;
            bool inValue = false;
            bool headOnly = false;
            bool complete = false;

            void flush()
            {
                if (!curField.empty()) {
                    resp.headers.emplace_back(std::move(curField), std::move(curValue));
                    curField.clear();
                    curValue.clear();
                }
            }
        } ctx;
        ctx.headOnly = headOnly;

        http_parser parser{};
        http_parser_settings settings{};
        http_parser_settings_init(&settings);
        settings.on_header_field = [](http_parser* p, const char* at, size_t len) -> int {
            auto* c = static_cast<ParseCtx*>(p->data);
            if (c->inValue) { c->flush(); c->inValue = false; }
            c->curField.append(at, len);
            return 0;
        };
        settings.on_header_value = [](http_parser* p, const char* at, size_t len) -> int {
            auto* c = static_cast<ParseCtx*>(p->data);
            c->inValue = true;
            c->curValue.append(at, len);
            return 0;
        };
        settings.on_headers_complete = [](http_parser* p) -> int {
            auto* c = static_cast<ParseCtx*>(p->data);
            c->flush();
            c->resp.status = static_cast<int>(p->status_code);
            return c->headOnly ? 1 : 0;
        };
        settings.on_body = [](http_parser* p, const char* at, size_t len) -> int {
            static_cast<ParseCtx*>(p->data)->resp.body.append(at, len);
            return 0;
        };
        settings.on_message_complete = [](http_parser* p) -> int {
            static_cast<ParseCtx*>(p->data)->complete = true;
            http_parser_pause(p, 1);
            return 0;
        };
        http_parser_init(&parser, HTTP_RESPONSE);
        parser.data = &ctx;

        while (!ctx.complete) {
            if (!rxBuf_.empty()) {
                size_t np = http_parser_execute(&parser, &settings, rxBuf_.data(), rxBuf_.size());
                rxBuf_.erase(0, np);
                if (ctx.complete) break;
                require(parser.http_errno == HPE_OK, "HTTP response parse error");
            }
            char tmp[16384];
            const int want = (recv_chunk > 0 && recv_chunk < static_cast<int>(sizeof(tmp)))
                ? recv_chunk : static_cast<int>(sizeof(tmp));
            int n = static_cast<int>(::recv(fd_, tmp, want, 0));
            if (n == 0) {
                http_parser_execute(&parser, &settings, "", 0);
                break;
            }
            require(n > 0, "proxy request failed at transport");
            rxBuf_.append(tmp, static_cast<std::size_t>(n));
            if (pace.count() > 0) std::this_thread::sleep_for(pace);
        }
        require(ctx.complete, "incomplete HTTP response");
        return std::move(ctx.resp);
    }
};

TestHttpResponse request(uint16_t port, std::string target,
                         std::string body = {}, bool chunked = false,
                         std::chrono::milliseconds timeout = 10s)
{
    BlockingSocket sock;
    sock.connect(port, timeout);

    std::string raw;
    raw.reserve(256 + body.size() + 32);
    raw += "POST " + target + " HTTP/1.1\r\n";
    raw += "Host: localhost\r\n";
    raw += "Content-Type: application/octet-stream\r\n";
    raw += "Connection: X-Private-Hop, close\r\n";
    raw += "X-Private-Hop: secret\r\n";
    if (chunked) {
        raw += "Transfer-Encoding: chunked\r\n\r\n";
        if (!body.empty()) {
            char hex[32];
            int n = std::snprintf(hex, sizeof(hex), "%zx\r\n", body.size());
            raw.append(hex, static_cast<std::size_t>(n));
            raw += body;
            raw += "\r\n";
        }
        raw += "0\r\n\r\n";
    } else {
        raw += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n";
        raw += body;
    }

    sock.writeAll(raw);
    return sock.readResponse();
}

void checkStreaming(uint16_t port, Upstream& upstream, bool chunked)
{
    BlockingSocket sock;
    sock.connect(port);

    std::string header = "POST /api/echo?stream=1 HTTP/1.1\r\nHost: localhost\r\n";
    header += chunked ? "Transfer-Encoding: chunked\r\n" : "Content-Length: 131072\r\n";
    header += "Expect: 100-continue\r\n\r\n";
    sock.writeAll(header);

    require(sock.readInterimStatus() == HTTP_STATUS_CONTINUE, "missing 100 Continue");

    const std::string half(65536, 'u');
    std::size_t before;
    { std::lock_guard<std::mutex> lock(upstream.seen.mutex); before = upstream.seen.bytes; }
    if (chunked) sock.writeAll("10000\r\n");
    sock.writeAll(half);
    if (chunked) sock.writeAll("\r\n");
    {
        std::unique_lock<std::mutex> lock(upstream.seen.mutex);
        require(upstream.seen.changed.wait_for(lock, 2s, [&] { return upstream.seen.bytes >= before + half.size(); }),
                "upstream did not receive data before upload completed");
    }
    if (chunked) sock.writeAll("10000\r\n");
    sock.writeAll(half);
    if (chunked) sock.writeAll("\r\n0\r\n\r\n");

    auto response = sock.readResponse();
    require(response.status == HTTP_STATUS_OK, "streaming upload failed");
    require(response.body.find("131072 " + std::to_string(checksum(half + half))) != std::string::npos,
            "streaming upload bytes changed");

    // The same downstream connection remains usable after a streamed response.
    sock.writeAll("GET /api/echo HTTP/1.1\r\nHost: localhost\r\n\r\n");
    auto second = sock.readResponse();
    require(second.status == HTTP_STATUS_OK, "proxy keep-alive failed");
    std::cout << "PASS streaming " << (chunked ? "chunked" : "Content-Length") << " and keep-alive\n";
}

} // namespace

int main(int argc, char** argv)
{
    Upstream upstream;
    auto port = unusedPort();
    auto root = std::filesystem::temp_directory_path() / ("ve_hosting_proxy_" + std::to_string(port));
    std::filesystem::create_directory(root);
    std::ofstream(root / "probe.txt") << "static-ok";
    Data options;
    options.set("config_file", "__ve_hosting_proxy_test_absent.json");
    options.set("log/level", "error");
    options.set("modules/ve/core/config/rescue/enabled", false);
    options.at("whitelist")->append()->set("ve.core");
    options.at("whitelist")->append()->set("ve.service.hosting");
    options.set("modules/ve/service/terminal/enable", false);
    auto config = options.at("modules/ve/service/hosting/server/http");
    config->set("enable", true);
    config->set("config/port", port);
    config->set("config/max_retry", 0);
    config->set("config/max_request_body_bytes", 4 * 1024 * 1024);
    auto mount = config->at("config/mounts")->append();
    mount->set("prefix", "/");
    mount->set("root", root.string());
    const std::string target = "http://127.0.0.1:" + std::to_string(upstream.port()) + "/v1";
    for (const auto& rule : {std::make_pair("/api", 3000), std::make_pair("/short", 100), std::make_pair("/long", 35000)}) {
        auto proxy = mount->at("proxy")->append();
        proxy->set("prefix", rule.first);
        proxy->set("target", target);
        proxy->set("timeout_ms", rule.second);
    }
    auto proxyOnly = config->at("config/mounts")->append();
    proxyOnly->set("prefix", "/app");
    proxyOnly->set("spa_fallback", true);
    auto nestedRule = proxyOnly->at("proxy")->append();
    nestedRule->set("prefix", "/backend");
    nestedRule->set("target", "http://127.0.0.1:" + std::to_string(upstream.port()) + "/");
    entry::setup(&options);
    entry::init();
    int result = 0;
    try {
        require(!module::instance("ve.service.terminal") && !data::root()->find("ve/service/terminal")
                && !data::root()->find("ve/service/node") && module::instance("ve.service.hosting"),
                "hosting-only startup loaded an unrelated service");
        std::string payload(2 * 1024 * 1024, '\0');
        for (std::size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<char>(i % 251);
        auto direct = request(upstream.port(), "/v1/echo?x=1", payload);
        for (bool chunked : {false, true}) {
            auto proxied = request(port, "/api/echo?x=1", payload, chunked);
            if (proxied.status != HTTP_STATUS_OK || proxied.body != direct.body)
                std::cerr << "direct: " << direct.body << "; proxy (chunked=" << chunked
                          << "): " << proxied.status << " " << proxied.body << '\n';
            require(proxied.status == HTTP_STATUS_OK && proxied.body == direct.body, "2 MiB upload differs from direct");
            require(proxied.header("X-Hop-Leaked") == "no", "hop-by-hop field leaked");
            require(proxied.header("X-Upstream-Host") == "127.0.0.1:" + std::to_string(upstream.port()), "Host port missing");
            require(proxied.header("X-Content-Type") == "application/octet-stream", "content type changed");
            require(proxied.countHeader("Set-Cookie") == 2, "repeated response headers lost");
        }
        std::cout << "PASS 2 MiB binary upload (fixed and chunked) matches direct\n";
        checkStreaming(port, upstream, false);
        checkStreaming(port, upstream, true);
        for (bool chunked : {false, true}) {
            auto oversized = request(port, "/api/echo", std::string(4 * 1024 * 1024 + 1, 'x'), chunked);
            require(oversized.status == HTTP_STATUS_PAYLOAD_TOO_LARGE, "oversize upload did not return 413");
        }
        std::cout << "PASS configured body limit returns 413\n";
        auto slow = request(port, "/api/delay");
        require(slow.status == HTTP_STATUS_OK, "configured longer deadline failed");
        auto timedOut = request(port, "/short/delay");
        require(timedOut.status == HTTP_STATUS_GATEWAY_TIMEOUT, "configured short deadline did not return 504");
        std::cout << "PASS configurable deadlines (success and 504)\n";
        require(request(port, "/api/large").body == std::string(3 * 1024 * 1024, 'r'), "large response corrupted");
        for (const char* path : {"chunked", "eof"}) {
            auto response = request(port, "/api/" + std::string(path));
            require(response.body.find("/v1/" + std::string(path)) == 0, "response framing failed");
        }
        std::cout << "PASS large, chunked and EOF-delimited responses\n";
        {
            BlockingSocket sock;
            sock.connect(port);
            sock.writeAll("HEAD /api/echo HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
            auto response = sock.readResponse(true);
            require(response.status == HTTP_STATUS_OK && response.body.empty(), "HEAD failed");
        }
        require(request(port, "/probe.txt").body == "static-ok", "static files regressed");
        {
            // Percent-decoding, path traversal guard, symlink guard, streaming large file, and MIME types
            std::ofstream(root / "hello world.txt") << "decoded-space-ok";
            std::ofstream(root / "model.glb", std::ios::binary) << "glTF";
            std::ofstream(root / "robot.urdf") << "<robot/>";
            std::ofstream(root / "mod.mjs") << "export const x = 1;";
            std::string large(300 * 1024, '\0');
            for (std::size_t i = 0; i < large.size(); ++i) large[i] = static_cast<char>((i * 31) & 0xFF);
            {
                std::ofstream lf(root / "big.bin", std::ios::binary);
                lf.write(large.data(), static_cast<std::streamsize>(large.size()));
            }
            auto outside = root.parent_path() / ("ve_static_secret_" + std::to_string(port) + ".txt");
            std::ofstream(outside) << "top-secret";

            auto decoded = request(port, "/hello%20world.txt");
            require(decoded.status == HTTP_STATUS_OK && decoded.body == "decoded-space-ok",
                    "percent-decoded static path failed");
            auto traversal = request(port, "/%2e%2e/" + outside.filename().string());
            require(traversal.status == HTTP_STATUS_NOT_FOUND, "percent-encoded traversal was not blocked");
            auto bad_pct = request(port, "/probe%2.txt");
            require(bad_pct.status == HTTP_STATUS_NOT_FOUND, "malformed percent encoding was not rejected");

            std::error_code sym_ec;
            auto sym = root / "escape.txt";
            std::filesystem::create_symlink(outside, sym, sym_ec);
            if (!sym_ec) {
                auto escaped = request(port, "/escape.txt");
                std::filesystem::remove(sym, sym_ec);
                require(escaped.status == HTTP_STATUS_NOT_FOUND, "symlink escape was not blocked");
            }

            auto glb = request(port, "/model.glb");
            require(glb.status == HTTP_STATUS_OK && glb.header("Content-Type") == "model/gltf-binary",
                    ".glb MIME failed");
            auto urdf = request(port, "/robot.urdf");
            require(urdf.status == HTTP_STATUS_OK && urdf.header("Content-Type") == "application/xml",
                    ".urdf MIME failed");
            auto mjs = request(port, "/mod.mjs");
            require(mjs.status == HTTP_STATUS_OK && mjs.header("Content-Type") == "application/javascript",
                    ".mjs MIME failed");

            auto streamed = request(port, "/big.bin");
            require(streamed.status == HTTP_STATUS_OK && streamed.body == large,
                    "streamed 300 KiB static file differed");

            std::error_code rm_ec;
            std::filesystem::remove(outside, rm_ec);
            std::cout << "PASS static security (percent-decode, symlink guard, MIME, 300 KiB streaming)\n";
        }
        auto target_d = d("ve/service/hosting/server/http/config/mounts/#0/proxy/#0/target");
        target_d->set("http://127.0.0.1:" + std::to_string(upstream.port()) + "/v2");
        require(request(port, "/api/echo").body.find("/v2/echo") == 0, "dynamic target regressed");
        std::cout << "PASS static files and dynamic proxy target\n";
        require(request(port, "/app/backend/echo?x=1").body.find("/echo?x=1") == 0,
                "proxy-only mount or root target path failed");
        // A mount without a root must not serve the working directory through SPA fallback.
        const bool madeIndex = !std::filesystem::exists("index.html");
        if (madeIndex) std::ofstream("index.html") << "cwd-leak";
        auto missing = request(port, "/app/missing");
        if (madeIndex) std::filesystem::remove("index.html");
        require(missing.status == HTTP_STATUS_NOT_FOUND, "rootless SPA mount served working directory");
        std::cout << "PASS rootless SPA mount returns 404\n";

        {
            // Dynamic mount + trailing-slash prefix + empty->set->updated->cleared proxy target
            auto sub_root = root / "trail_dir";
            std::filesystem::create_directory(sub_root);
            std::ofstream(sub_root / "home.html") << "trail-home";

            auto mounts_d = d("ve/service/hosting/server/http/config/mounts");
            auto trail = mounts_d->append();
            trail->set("prefix", "/trail/");
            trail->set("root", sub_root.string());
            trail->set("default_file", "home.html");
            trail->set("spa_fallback", true);
            auto trail_rule = trail->at("proxy")->append();
            trail_rule->set("prefix", "/api/");
            trail_rule->set("target", "");

            // Empty target disables proxy and falls back to SPA static file.
            auto spa = request(port, "/trail/api/echo");
            require(spa.status == HTTP_STATUS_OK && spa.body == "trail-home",
                    "empty dynamic target did not fall back to static SPA");

            // Populating target enables proxying immediately even with trailing slashes.
            trail_rule->set("target", "http://127.0.0.1:" + std::to_string(upstream.port()) + "/v2");
            auto p1 = request(port, "/trail/api/echo");
            require(p1.status == HTTP_STATUS_OK && p1.body.find("/v2/echo") == 0,
                    "trailing-slash dynamic target enable failed");

            // Updating target live takes effect without external bindings.
            trail_rule->set("target", "http://127.0.0.1:" + std::to_string(upstream.port()) + "/v3");
            auto p2 = request(port, "/trail/api/echo");
            require(p2.status == HTTP_STATUS_OK && p2.body.find("/v3/echo") == 0,
                    "trailing-slash dynamic target update failed");

            // Removing the mount live stops routing immediately.
            mounts_d->remove(trail);
            auto gone = request(port, "/trail/api/echo");
            require(gone.status == HTTP_STATUS_NOT_FOUND, "removed mount still served requests");
            std::cout << "PASS dynamic mounts, trailing-slash prefixes, and live proxy updates\n";
        }

        {
            // Standalone HostingServer reads config/mounts directly with no HostingModule.
            auto standalone_port = unusedPort();
            Data standalone_node("http");
            standalone_node.set("config/port", standalone_port);
            standalone_node.set("config/max_retry", 0);
            auto sm = standalone_node.at("config/mounts")->append();
            sm->set("prefix", "/");
            sm->set("root", root.string());
            auto sr = sm->at("proxy")->append();
            sr->set("prefix", "/dyn/");
            sr->set("target", "http://127.0.0.1:" + std::to_string(upstream.port()) + "/v1");

            service::HostingServer standalone(&standalone_node);
            require(standalone.start(), "standalone HostingServer failed to start");
            require(request(standalone_port, "/dyn/echo").body.find("/v1/echo") == 0,
                    "standalone HostingServer initial proxy failed");
            sr->set("target", "http://127.0.0.1:" + std::to_string(upstream.port()) + "/v9");
            require(request(standalone_port, "/dyn/echo").body.find("/v9/echo") == 0,
                    "standalone HostingServer dynamic target update failed");
            standalone.stop();
            std::cout << "PASS standalone HostingServer reads config/mounts live\n";
        }

        {
            // HTTP/1.1 pipelined static (large + HEAD + 404) and proxy requests never interleave.
            std::string large(300 * 1024, '\0');
            for (std::size_t i = 0; i < large.size(); ++i) large[i] = static_cast<char>((i * 31) & 0xFF);

            BlockingSocket sock;
            sock.connect(port);
            sock.writeAll(
                "GET /big.bin HTTP/1.1\r\nHost: localhost\r\n\r\n"
                "HEAD /big.bin HTTP/1.1\r\nHost: localhost\r\n\r\n"
                "GET /does-not-exist HTTP/1.1\r\nHost: localhost\r\n\r\n"
                "GET /api/echo HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");

            auto r1 = sock.readResponse();
            require(r1.status == HTTP_STATUS_OK && r1.body == large,
                    "pipelined large static response corrupted");
            auto r2 = sock.readResponse(true);
            require(r2.status == HTTP_STATUS_OK && r2.body.empty(),
                    "pipelined HEAD static response failed");
            auto r3 = sock.readResponse();
            require(r3.status == HTTP_STATUS_NOT_FOUND,
                    "pipelined 404 static response failed");
            auto r4 = sock.readResponse();
            require(r4.status == HTTP_STATUS_OK && r4.body.find("/v2/echo") == 0,
                    "pipelined proxy response after static failed or interleaved");
            std::cout << "PASS pipelined static + HEAD + 404 + proxy keep-alive\n";
        }

        {
            // Event-driven backpressure streaming: 2 MiB file (> 512 KiB high-water) to slow reader.
            std::string huge(2 * 1024 * 1024, '\0');
            for (std::size_t i = 0; i < huge.size(); ++i) huge[i] = static_cast<char>((i * 131 + 7) & 0xFF);
            {
                std::ofstream hf(root / "huge.bin", std::ios::binary);
                hf.write(huge.data(), static_cast<std::streamsize>(huge.size()));
            }

            // Keep-alive slow download followed by another request on the same socket.
            {
                BlockingSocket sock;
                sock.connect(port, 20s);
                sock.setRecvBuf(8192);
                sock.writeAll("GET /huge.bin HTTP/1.1\r\nHost: localhost\r\n\r\n");
                auto r1 = sock.readResponse(false, 8192, 1ms);
                require(r1.status == HTTP_STATUS_OK && r1.body == huge,
                        "slow-reader keep-alive 2 MiB static download differed");
                sock.writeAll("GET /probe.txt HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
                auto r2 = sock.readResponse();
                require(r2.status == HTTP_STATUS_OK && r2.body == "static-ok",
                        "follow-up request after backpressured static download failed");
            }

            // Connection: close slow download delivers all bytes before EOF.
            {
                BlockingSocket sock;
                sock.connect(port, 20s);
                sock.setRecvBuf(8192);
                sock.writeAll("GET /huge.bin HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
                auto r = sock.readResponse(false, 8192, 1ms);
                require(r.status == HTTP_STATUS_OK && r.body == huge,
                        "slow-reader Connection:close 2 MiB static download truncated");
            }
            std::cout << "PASS event-driven static backpressure (keep-alive and close)\n";
        }

        if (argc == 2 && std::string(argv[1]) == "--long-timeout") {
            require(request(port, "/long/long-delay", {}, false, 40s).status == HTTP_STATUS_OK,
                    "request lasting more than 30 seconds failed");
            std::cout << "PASS 31-second upstream with configured 35-second deadline\n";
        }
        // Stop with a partial upload, an upstream request, and a backpressured static download active.
        BlockingSocket upload, waiting, stalled_static;
        std::size_t beforeBytes;
        int beforeRequests;
        {
            std::lock_guard<std::mutex> lock(upstream.seen.mutex);
            beforeBytes = upstream.seen.bytes;
            beforeRequests = upstream.seen.longRequests;
        }
        upload.connect(port);
        waiting.connect(port);
        stalled_static.connect(port);
        stalled_static.setRecvBuf(4096);
        upload.writeAll("POST /long/echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 99999\r\n\r\na");
        waiting.writeAll("GET /long/long-delay HTTP/1.1\r\nHost: localhost\r\n\r\n");
        stalled_static.writeAll("GET /huge.bin HTTP/1.1\r\nHost: localhost\r\n\r\n");
        stalled_static.readSome(1024);
        {
            std::unique_lock<std::mutex> lock(upstream.seen.mutex);
            require(upstream.seen.changed.wait_for(lock, 2s, [&] {
                return upstream.seen.bytes > beforeBytes && upstream.seen.longRequests > beforeRequests;
            }), "shutdown test did not start both proxy operations");
        }
        const auto start = std::chrono::steady_clock::now();
        entry::deinit();
        require(std::chrono::steady_clock::now() - start < 3s, "proxy shutdown waited for active operations");
        std::cout << "PASS shutdown cancels active proxy and backpressured static operations\n";
    } catch (const std::exception& error) {
        std::cerr << "FAIL " << error.what() << '\n';
        result = 1;
    }
    entry::deinit();
    std::error_code cleanup_ec;
    std::filesystem::remove_all(root, cleanup_ec);
    return result;
}
