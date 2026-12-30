// Real transports exercise connection isolation, ordering and command affinity.
#include <ve/entry.h>
#include <ve/core/asset.h>
#include <ve/core/command.h>
#include <ve/core/pipeline.h>
#include <ve/core/schema.h>
#include <ve/service/node_service.h>
#include <ve/service/hosting_service.h>

#include "../../src/service/node/node_server_util.h"
#include "../../src/service/terminal/terminal_session.h"
#include "../../src/util/transport/runtime.h"

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
#include <hv/UdpClient.h>
#include <hv/httpdef.h>
#include <hv/http_parser.h>
#include <hv/wsdef.h>
#include <hv/WebSocketParser.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

#include <chrono>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace ve;
using namespace std::chrono_literals;

namespace {

void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

uint16_t unusedPort(int sockType = SOCK_STREAM)
{
#ifdef _WIN32
    WSAInit();
#endif
    int fd = static_cast<int>(::socket(AF_INET, sockType, 0));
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

struct Gate {
    std::mutex mutex;
    std::condition_variable changed;
    bool open = true;
    int started = 0;
    int finished = 0;
    std::set<Loop*> loops;

    void reset()
    {
        std::lock_guard<std::mutex> lock(mutex);
        open = false;
        started = 0;
        finished = 0;
        loops.clear();
    }

    void release()
    {
        std::lock_guard<std::mutex> lock(mutex);
        open = true;
        changed.notify_all();
    }

    void enter()
    {
        std::unique_lock<std::mutex> lock(mutex);
        ++started;
        loops.insert(loop::current());
        changed.notify_all();
        changed.wait(lock, [this] { return open; });
        ++finished;
        changed.notify_all();
    }

    void waitStarted(int count)
    {
        std::unique_lock<std::mutex> lock(mutex);
        require(changed.wait_for(lock, 3s, [=] { return started >= count; }),
                "commands did not start on independent execution loops");
        require(loops.size() >= static_cast<std::size_t>(count),
                "foreground connections shared an execution loop");
    }

    void waitFinished(int count)
    {
        std::unique_lock<std::mutex> lock(mutex);
        require(changed.wait_for(lock, 3s, [=] { return finished >= count; }),
                "commands did not finish");
    }
};

struct ReleaseGate {
    Gate& gate;
    ~ReleaseGate() { gate.release(); }
};

enum class Wire { Json, Binary, Repl };

struct HttpClientTag {};
struct WsClientTag {};
struct TcpClientTag {};
struct UdpClientTag {};

class TestUdpClient
{
    std::shared_ptr<hv::EventLoopThread> _thread;
    std::shared_ptr<hv::UdpClientEventLoopTmpl<hv::SocketChannel>> _client;
public:
    std::function<void(std::string_view)> onMessage;

    bool connect(uint16_t port)
    {
        transport::silenceLog();
        _thread = std::make_shared<hv::EventLoopThread>();
        _thread->start(true);
        auto loop = _thread->loop();
        _client = std::make_shared<hv::UdpClientEventLoopTmpl<hv::SocketChannel>>(loop);
        _client->onMessage = [this](const hv::SocketChannelPtr&, hv::Buffer* buf) {
            if (buf && buf->size() > 0 && onMessage) {
                onMessage(std::string_view(static_cast<const char*>(buf->data()), buf->size()));
            }
        };
        return transport::runSync(loop, [this, port]() -> bool {
            if (_client->createsocket(static_cast<int>(port), "127.0.0.1") < 0) return false;
            return _client->startRecv() == 0;
        });
    }

    void send(std::string data)
    {
        if (!_thread || !_client) return;
        auto loop = _thread->loop();
        if (!loop || !loop->isRunning()) return;
        loop->queueInLoop([c = _client, data = std::move(data)]() {
            c->sendto(data);
        });
    }

    void stop()
    {
        if (_thread && _client) {
            auto loop = _thread->loop();
            if (loop && loop->isRunning()) {
                transport::runSync(loop, [c = _client]() { c->closesocket(); });
            }
            _thread->stop(true);
        }
        _client.reset();
        _thread.reset();
    }

    ~TestUdpClient() { stop(); }
};

class TestWsClient
{
    transport::TcpClient _tcp;
    WebSocketParser      _wsParser;
    std::string          _handshakeBuf;
    bool                 _upgraded = false;
    std::mutex           _mtx;
    std::condition_variable _cv;
public:
    std::function<void(std::string_view)> onMessage;

    bool connect(uint16_t port)
    {
        _wsParser.onMessage = [this](int opcode, const std::string& msg) {
            if ((opcode == WS_OPCODE_TEXT || opcode == WS_OPCODE_BINARY) && onMessage) {
                onMessage(msg);
            }
        };
        _tcp.onMessage = [this](std::string_view data) {
            if (!_upgraded) {
                _handshakeBuf.append(data);
                auto end = _handshakeBuf.find("\r\n\r\n");
                if (end == std::string::npos) return;
                std::string tail = _handshakeBuf.substr(end + 4);
                {
                    std::lock_guard<std::mutex> lk(_mtx);
                    _upgraded = true;
                }
                _cv.notify_all();
                if (!tail.empty()) {
                    _wsParser.FeedRecvData(tail.data(), tail.size());
                }
                return;
            }
            _wsParser.FeedRecvData(data.data(), data.size());
        };
        if (!_tcp.connect("127.0.0.1", port)) return false;
        _tcp.send(
            "GET / HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
            "Sec-WebSocket-Version: 13\r\n\r\n"
        );
        std::unique_lock<std::mutex> lk(_mtx);
        return _cv.wait_for(lk, 2s, [this] { return _upgraded; });
    }

    void send(std::string_view text)
    {
        const int sz = ws_calc_frame_size(static_cast<int>(text.size()), true);
        std::string frame(static_cast<std::size_t>(sz), '\0');
        ws_client_build_frame(frame.data(), text.data(), static_cast<int>(text.size()), WS_OPCODE_TEXT, true);
        _tcp.send(std::move(frame));
    }

    void stop() { _tcp.stop(); }
    ~TestWsClient() { stop(); }
};

class TestHttpClient
{
    transport::TcpClient _tcp;
    http_parser          _parser{};
    http_parser_settings _settings{};
    std::string          _curBody;
    std::string          _cur_field;
    std::string          _cur_value;
    std::string          _cur_content_type;
    bool                 _in_value = false;
public:
    struct Response {
        int status = 0;
        std::string content_type;
        std::string body;
    };
    std::function<void(std::string_view)> onBody;
    std::function<void(const Response&)> on_response;

    bool connect(uint16_t port)
    {
        http_parser_settings_init(&_settings);
        _settings.on_message_begin = [](http_parser* p) -> int {
            auto* self = static_cast<TestHttpClient*>(p->data);
            self->_curBody.clear();
            self->_cur_field.clear();
            self->_cur_value.clear();
            self->_cur_content_type.clear();
            self->_in_value = false;
            return 0;
        };
        _settings.on_header_field = [](http_parser* p, const char* at, size_t len) -> int {
            auto* self = static_cast<TestHttpClient*>(p->data);
            if (self->_in_value) {
                if (transport::iequals(self->_cur_field, "Content-Type")) self->_cur_content_type = self->_cur_value;
                self->_cur_field.clear();
                self->_cur_value.clear();
                self->_in_value = false;
            }
            self->_cur_field.append(at, len);
            return 0;
        };
        _settings.on_header_value = [](http_parser* p, const char* at, size_t len) -> int {
            auto* self = static_cast<TestHttpClient*>(p->data);
            self->_in_value = true;
            self->_cur_value.append(at, len);
            return 0;
        };
        _settings.on_headers_complete = [](http_parser* p) -> int {
            auto* self = static_cast<TestHttpClient*>(p->data);
            if (self->_in_value && transport::iequals(self->_cur_field, "Content-Type"))
                self->_cur_content_type = self->_cur_value;
            return 0;
        };
        _settings.on_body = [](http_parser* p, const char* at, size_t len) -> int {
            static_cast<TestHttpClient*>(p->data)->_curBody.append(at, len);
            return 0;
        };
        _settings.on_message_complete = [](http_parser* p) -> int {
            auto* self = static_cast<TestHttpClient*>(p->data);
            if (self->on_response) self->on_response(Response{static_cast<int>(p->status_code), self->_cur_content_type, self->_curBody});
            if (self->onBody) self->onBody(self->_curBody);
            return 0;
        };
        http_parser_init(&_parser, HTTP_RESPONSE);
        _parser.data = this;

        _tcp.onMessage = [this](std::string_view data) {
            http_parser_execute(&_parser, &_settings, data.data(), data.size());
        };
        return _tcp.connect("127.0.0.1", port);
    }

    void request(const std::string& target, const std::string& body, http_method method)
    {
        std::string raw;
        raw.reserve(160 + body.size());
        raw += http_method_str(method);
        raw += ' ';
        raw += target;
        raw += " HTTP/1.1\r\nHost: localhost\r\nConnection: keep-alive\r\nContent-Length: ";
        raw += std::to_string(body.size());
        raw += "\r\n\r\n";
        raw += body;
        _tcp.send(std::move(raw));
    }

    void stop() { _tcp.stop(); }
    ~TestHttpClient() { stop(); }
};

template<typename ClientTag, Wire Format = Wire::Json>
class Peer
{
    std::conditional_t<std::is_same_v<ClientTag, HttpClientTag>, TestHttpClient,
        std::conditional_t<std::is_same_v<ClientTag, WsClientTag>, TestWsClient,
        std::conditional_t<std::is_same_v<ClientTag, UdpClientTag>, TestUdpClient,
                           transport::TcpClient>>> _client;
    std::mutex _mutex;
    std::condition_variable _changed;
    std::string _received;
    Bytes _frames;

    void receive(std::string_view data)
    {
        std::lock_guard<std::mutex> lock(_mutex);
        if constexpr (Format == Wire::Binary) {
            _frames.insert(_frames.end(), data.begin(), data.end());
            uint8_t flag;
            Var value;
            while (service::bin::tryPopFrame(_frames, flag, value)) {
                Data node;
                schema::toData<schema::VarS>(&node, value);
                _received += schema::fromData<schema::JsonS>(&node, schema::JsonS::compact()) + "\n";
            }
        } else {
            _received.append(data);
        }
        _changed.notify_all();
    }

public:
    explicit Peer(uint16_t port)
    {
        if constexpr (std::is_same_v<ClientTag, HttpClientTag>) {
            _client.onBody = [this](std::string_view body) { receive(body); };
            require(_client.connect(port), "HTTP client failed to connect");
        } else if constexpr (std::is_same_v<ClientTag, WsClientTag>) {
            _client.onMessage = [this](std::string_view data) { receive(data); };
            require(_client.connect(port), "WS client failed to connect");
        } else if constexpr (std::is_same_v<ClientTag, UdpClientTag>) {
            _client.onMessage = [this](std::string_view data) { receive(data); };
            require(_client.connect(port), "UDP client failed to connect");
        } else {
            _client.setConnectTimeoutMs(2000);
            _client.onMessage = [this](std::string_view data) { receive(data); };
            require(_client.connect("127.0.0.1", port), "TCP client failed to connect");
        }
    }

    ~Peer() { _client.stop(); }

    void send(const std::string& json)
    {
        if constexpr (std::is_same_v<ClientTag, HttpClientTag>) {
            _client.request("/ve", json, HTTP_POST);
        } else if constexpr (std::is_same_v<ClientTag, WsClientTag>) {
            _client.send(json);
        } else if constexpr (Format == Wire::Binary) {
            Data node;
            schema::toData<schema::JsonS>(&node, json);
            auto frame = service::bin::encodeFrame(service::bin::FLAG_REQUEST,
                                                   schema::fromData<schema::VarS>(&node));
            _client.send(std::string(frame.begin(), frame.end()));
        } else if constexpr (Format == Wire::Repl) {
            Data node;
            schema::toData<schema::JsonS>(&node, json);
            auto command = node.get("cmd").toString();
            if (command.empty()) command = "get /probe";
            if (node.get("async").toBool(false)) command = "async " + command;
            _client.send(command + "\n");
        } else {
            _client.send(json + "\n");
        }
    }

    void expect(const std::string& text)
    {
        std::unique_lock<std::mutex> lock(_mutex);
        if (!_changed.wait_for(lock, 2s, [&] { return _received.find(text) != std::string::npos; }))
            throw std::runtime_error("missing response '" + text + "': " + _received);
        _received.erase(0, _received.find(text) + text.size());
    }

    std::string received()
    {
        std::lock_guard<std::mutex> lock(_mutex);
        return _received;
    }

    template<typename T = ClientTag>
    std::enable_if_t<std::is_same_v<T, HttpClientTag>> request(
        const std::string& target, const std::string& body = "{}", http_method method = HTTP_POST)
    {
        _client.request(target, body, method);
    }
};

const std::string slow = R"({"cmd":"_test.service.slow","id":1})";
const std::string get = R"({"op":"get","params":{"path":"probe"},"id":2})";
const std::string background = R"({"cmd":"_test.service.bound","async":true,"id":3})";

void checkAsyncBatchShutdown(bool push_result)
{
    Gate registration;
    Gate execution;
    registration.reset();
    execution.reset();
    EventLoop worker("test.shutdown.worker");
    worker.start();
    Data root;
    service::ConnectionLoops<service::NodeConnection> connections("test.shutdown.connection");
    auto state = std::make_shared<service::NodeConnection>();
    state->session = std::make_shared<service::Session>(&root, &root);
    require(connections.add(1, state), "connection loop failed to start");
    std::weak_ptr<service::NodeConnection> weak_state = state;
    std::atomic<int> completed{0};
    std::atomic<int> replies{0};
    std::atomic<bool> wrong_loop{false};
    const std::string prefix = push_result ? "_test.shutdown.reply" : "_test.shutdown.http";
    auto bound = command::reg(prefix + ".bound", [&](Data*, Data*, Data*) {
        execution.enter();
        return Result::ok();
    });
    bound->set("_loop", Var::ptr(static_cast<Loop*>(&worker)));
    command::reg(prefix + ".default", [&](Data* ctx, Data*, Data*) {
        if (loop::current() != state->loop.get()
            || ctx->get("_session").as<service::Session*>() != state->session.get()) wrong_loop = true;
        ++completed;
        return Result::ok();
    });
    Pipeline pipe;
    pipe.contextData()->set("async", true);
    auto batch = pipe.contextData()->at("batch");
    batch->append()->set("cmd", prefix + ".bound");
    batch->append()->set("cmd", prefix + ".default");
    ReleaseGate release_registration{registration};
    ReleaseGate release_execution{execution};
    state->loop->post([&] {
        registration.enter();
        service::executeNodeRequest(pipe, state->session, [&](const Data&) { ++replies; }, push_result);
    });
    registration.waitStarted(1);
    connections.remove(1);
    registration.release();
    execution.waitStarted(1);
    auto responsive = std::make_shared<std::promise<void>>();
    auto response = responsive->get_future();
    state->loop->post([responsive] { responsive->set_value(); });
    require(response.wait_for(3s) == std::future_status::ready,
            "connection loop stopped before the async batch finished");
    execution.release();
    connections.stop(true);
    worker.stop();
    bound->remove("_loop");
    state.reset();
    require(completed.load() == 1, "remaining batch command did not finish");
    require(replies.load() == (push_result ? 2 : 1), "async reply count changed");
    require(!wrong_loop.load(), "remaining command lost its connection loop or session");
    require(weak_state.expired(), "connection remained alive after async completion");
    std::cout << "PASS async batch shutdown " << (push_result ? "with reply" : "HTTP acknowledgement") << std::endl;
}

void checkReplAsyncShutdown()
{
    struct ReplConnection : service::ExecutionConnection {
        std::unique_ptr<service::TerminalSession> session;
        void waitAsync() { session->waitAsync(); }
    };
    Gate registration;
    registration.reset();
    Data root;
    service::ConnectionLoops<ReplConnection> connections("test.shutdown.repl");
    auto state = std::make_shared<ReplConnection>();
    state->session = std::make_unique<service::TerminalSession>(&root);
    require(connections.add(1, state), "REPL connection loop failed to start");
    std::weak_ptr<ReplConnection> weak_state = state;
    std::atomic<int> completed{0};
    std::atomic<int> outputs{0};
    command::reg("_test.shutdown.repl", [&](Data*, Data*, Data*) {
        ++completed;
        return Result::ok();
    });
    state->session->setAsyncOutput([&](const std::string&) { ++outputs; });
    ReleaseGate release_registration{registration};
    state->loop->post([&] {
        state->session->execute("async _test.shutdown.repl");
        state->session->execute("a _test.shutdown.repl");
        registration.enter();
    });
    registration.waitStarted(1);
    connections.remove(1);
    registration.release();
    connections.stop(true);
    state.reset();
    require(completed.load() == 2, "queued REPL async commands were discarded");
    require(outputs.load() == 2, "REPL completion callbacks did not finish");
    require(weak_state.expired(), "REPL connection remained alive after completion");
    std::cout << "PASS queued REPL async shutdown" << std::endl;
}

template<typename ClientTag, Wire Format = Wire::Json>
void checkTransport(const char* name, uint16_t port, Gate& gate)
{
    std::cout << "CHECK " << name << std::endl;
    {
        Peer<ClientTag, Format> reader(port);
        if constexpr (Format == Wire::Repl) {
            reader.send(R"({"cmd":"schema xml /read_probe -d 1"})");
        } else {
            reader.send(R"({"cmd":"_test.service.accept","id":17})");
            reader.expect("queued-foreground");
            reader.send(R"({"op":"children","params":{"path":"read_probe","offset":1,"limit":1}})");
            reader.expect("item#1");
            reader.send(R"({"op":"meta","params":{"path":"read_probe"}})");
            reader.expect("\"count\": 3");
            reader.send(R"({"op":"pull","params":{"path":"read_probe","format":"xml","depth":1}})");
        }
        reader.expect("<item>second</item>");
    }
    std::vector<std::unique_ptr<Peer<ClientTag, Format>>> busy;
    gate.reset();
    ReleaseGate release{gate};
    for (int i = 0; i < 3; ++i) {
        busy.push_back(std::make_unique<Peer<ClientTag, Format>>(port));
        busy.back()->send(slow);
    }
    gate.waitStarted(3);
    {
        Peer<ClientTag, Format> probe(port);
        probe.send(get);
        probe.expect("424242");
    }
    // Foreground commands on the same connection must remain ordered.
    busy.front()->send(get);
    gate.release();
    busy.front()->expect("finished");
    busy.front()->expect("424242");
    for (std::size_t i = 1; i < busy.size(); ++i) busy[i]->expect("finished");
    busy.clear();

    // A bound command can run asynchronously while this connection continues.
    gate.reset();
    Peer<ClientTag, Format> async_peer(port);
    async_peer.send(background);
    async_peer.expect("accepted");
    gate.waitStarted(1);
    async_peer.send(get);
    async_peer.expect("424242");
    gate.release();
    gate.waitFinished(1);
    if constexpr (!std::is_same_v<ClientTag, HttpClientTag>) async_peer.expect("finished");

    // An unbound async command uses this connection's execution queue.
    gate.reset();
    async_peer.send(R"({"cmd":"_test.service.slow","async":true,"id":4})");
    async_peer.expect("accepted");
    gate.waitStarted(1);
    {
        Peer<ClientTag, Format> probe(port);
        probe.send(get);
        probe.expect("424242");
    }
    gate.release();
    gate.waitFinished(1);
    if constexpr (!std::is_same_v<ClientTag, HttpClientTag>) async_peer.expect("finished");
    async_peer.send(get);
    async_peer.expect("424242");

    // Disconnect cannot join a long-running command on a transport worker.
    gate.reset();
    {
        Peer<ClientTag, Format> retiring(port);
        retiring.send(slow);
        gate.waitStarted(1);
    }
    {
        Peer<ClientTag, Format> probe(port);
        probe.send(get);
        probe.expect("424242");
    }
    gate.release();
    gate.waitFinished(1);
    std::cout << "PASS " << name << std::endl;
}

void checkHosting(uint16_t port, Gate& gate)
{
    std::cout << "CHECK hosting proxy" << std::endl;
    std::vector<std::unique_ptr<Peer<HttpClientTag>>> busy;
    gate.reset();
    ReleaseGate release{gate};
    for (int i = 0; i < 3; ++i) {
        busy.push_back(std::make_unique<Peer<HttpClientTag>>(port));
        busy.back()->request("/proxy");
    }
    try {
        gate.waitStarted(3);
    } catch (...) {
        for (auto& peer : busy) std::cerr << "proxy response: " << peer->received() << std::endl;
        throw;
    }
    Peer<HttpClientTag> probe(port);
    probe.request("/probe.txt");
    probe.expect("static-probe-424242");
    gate.release();
    for (auto& peer : busy) peer->expect("finished");
    std::cout << "PASS hosting proxy" << std::endl;
}

void checkHttpRoutes(uint16_t port, Gate& gate)
{
    std::cout << "CHECK HTTP routes (/d, /a, /cmd, /data, /asset, /command)" << std::endl;
    gate.reset();
    ReleaseGate release{gate};
    Peer<HttpClientTag> peer(port);

    peer.request("/command/_test.service.bound?async=1", R"({"name":"abc","value":123})");
    peer.expect("accepted");
    gate.waitStarted(1);
    peer.request("/d/probe", "", HTTP_GET);
    peer.expect("424242");
    gate.release();
    gate.waitFinished(1);

    peer.request("/d/http_crud/absent", "", HTTP_GET);
    peer.expect("data not found");
    require(data::root()->find("http_crud") == nullptr, "GET /d must never auto-create nodes");

    peer.request("/data/http_crud", R"({"k1":10,"k2":20})", HTTP_PUT);
    peer.request("/d/http_crud/k1", "", HTTP_GET);
    peer.expect("10");
    peer.request("/data/http_crud", R"({"k1":99})", HTTP_POST);
    peer.request("/data/http_crud", "", HTTP_GET);
    peer.expect("99");
    require(data::root()->find("http_crud/k2") == nullptr, "POST /data must overwrite strictly");
    peer.request("/data/http_crud", "", HTTP_DELETE);
    peer.request("/d/http_crud", "", HTTP_GET);
    peer.expect("data not found");

    peer.request("/asset/http_cat", R"({"ver":3,"name":"arm6"})", HTTP_PUT);
    peer.request("/a", "", HTTP_GET);
    peer.expect("http_cat");
    peer.request("/a/http_cat/name", "", HTTP_GET);
    peer.expect("arm6");
    peer.request("/asset/http_cat", "", HTTP_GET);
    peer.expect("VEBN");
    peer.request("/asset/http_cat", "", HTTP_DELETE);
    peer.request("/a/http_cat", "", HTTP_GET);
    peer.expect("asset not found");

    peer.request("/d/read_probe/item%231", "", HTTP_GET);
    peer.expect("second");
    peer.request("/d/read_probe/item:1", "", HTTP_GET);
    peer.expect("second");
    peer.request("/data/http_host/127.0.0.1:12000", R"({"v":77})", HTTP_PUT);
    peer.request("/d/http_host/127.0.0.1:12000/v", "", HTTP_GET);
    peer.expect("77");
    require(data::root()->find("http_host/127.0.0.1:12000/v") != nullptr, "PUT /data must keep literal ':' key name");
    peer.request("/data/http_host", "", HTTP_DELETE);

    peer.request("/cmd", "", HTTP_GET);
    peer.expect("_test.service.bound");
    peer.request("/command/get", "", HTTP_GET);
    peer.expect("\"name\": \"get\"");

    // Write/delete routes return 200 with empty body and no application/json Content-Type;
    // invalid JSON on /ve or /command does not inject "data": null.
    {
        TestHttpClient raw;
        std::mutex resp_mtx;
        std::condition_variable resp_cv;
        std::vector<TestHttpClient::Response> responses;
        raw.on_response = [&](const TestHttpClient::Response& r) {
            std::lock_guard<std::mutex> lk(resp_mtx);
            responses.push_back(r);
            resp_cv.notify_all();
        };
        require(raw.connect(port), "raw HTTP client failed to connect");
        auto next_response = [&](std::size_t expected) {
            std::unique_lock<std::mutex> lk(resp_mtx);
            require(resp_cv.wait_for(lk, 2s, [&] { return responses.size() >= expected; }), "missing HTTP response");
            return responses[expected - 1];
        };

        raw.request("/data/http_empty_ct", R"({"v":1})", HTTP_PUT);
        auto r1 = next_response(1);
        require(r1.status == 200 && r1.body.empty() && r1.content_type.empty(),
                "PUT /data must return empty 200 without Content-Type");

        raw.request("/data/http_empty_ct", "", HTTP_DELETE);
        auto r2 = next_response(2);
        require(r2.status == 200 && r2.body.empty() && r2.content_type.empty(),
                "DELETE /data must return empty 200 without Content-Type");

        raw.request("/asset/http_empty_asset", R"({"v":1})", HTTP_PUT);
        auto r3 = next_response(3);
        require(r3.status == 200 && r3.body.empty() && r3.content_type.empty(),
                "PUT /asset must return empty 200 without Content-Type");

        raw.request("/asset/http_empty_asset", "", HTTP_DELETE);
        auto r4 = next_response(4);
        require(r4.status == 200 && r4.body.empty() && r4.content_type.empty(),
                "DELETE /asset must return empty 200 without Content-Type");

        raw.request("/ve", "{bad json", HTTP_POST);
        auto r5 = next_response(5);
        require(r5.status == 200 && r5.body.find("\"code\"") != std::string::npos
                && r5.body.find("\"data\"") == std::string::npos,
                "POST /ve invalid JSON must not inject data: null");

        raw.request("/command/search", "{bad json", HTTP_POST);
        auto r6 = next_response(6);
        require(r6.status == 200 && r6.body.find("\"code\"") != std::string::npos
                && r6.body.find("\"data\"") == std::string::npos,
                "POST /command invalid JSON must not inject data: null");
    }

    std::cout << "PASS HTTP routes" << std::endl;
}

void checkBinTcpClient(uint16_t port, Gate& gate)
{
    std::cout << "CHECK BinTcpClient multi-in-flight, callAsync, notify, unpackReply" << std::endl;

    command::reg("_test.bin.fail_data", [](Data*, Data*, Data* out) -> Result {
        out->set("detail", "boom");
        return Result::fail(-7, "expected failure");
    });
    command::reg("_test.bin.echo_seq", [](Data*, Data* params, Data* out) -> Result {
        out->set("seq", params->get("seq"));
        return Result::ok();
    });

    // 0. Deterministic out-of-order id demux test on a minimal raw binary server
    {
        hv::EventLoopThread rawLoop;
        rawLoop.start(true);
        transport::TcpServer rawSrv(rawLoop.loop());
        std::mutex rawMtx;
        std::vector<std::pair<hv::SocketChannelPtr, Var>> held;
        Bytes rxBuf;
        rawSrv.onMessage = [&](const hv::SocketChannelPtr& ch, std::string_view data) {
            std::lock_guard<std::mutex> lk(rawMtx);
            rxBuf.insert(rxBuf.end(), data.begin(), data.end());
            uint8_t flag = 0;
            Var msg;
            while (service::bin::tryPopFrame(rxBuf, flag, msg)) {
                held.emplace_back(ch, std::move(msg));
                if (held.size() == 2) {
                    // Reply to #2 FIRST, then #1 (strictly out-of-order!)
                    for (int idx : {1, 0}) {
                        const auto& reqDict = held[idx].second.toDict();
                        Var::DictV rep;
                        rep["id"] = reqDict.value("id");
                        rep["code"] = Var(int64_t(0));
                        Var::DictV d;
                        d["tag"] = reqDict.value("tag");
                        rep["data"] = Var(std::move(d));
                        auto frame = service::bin::encodeFrame(service::bin::FLAG_RESPONSE, Var(std::move(rep)));
                        rawSrv.send(held[idx].first, std::string(frame.begin(), frame.end()));
                    }
                    held.clear();
                }
            }
        };
        require(rawSrv.start("127.0.0.1", 0), "raw binary server failed to start");

        service::BinTcpClient oooClient;
        require(oooClient.connect("127.0.0.1", rawSrv.localPort()), "ooo BinTcpClient connect failed");

        Var r1, r2;
        {
            Var::DictV d1; d1["tag"] = Var("first");  r1 = Var(std::move(d1));
            Var::DictV d2; d2["tag"] = Var("second"); r2 = Var(std::move(d2));
        }
        std::promise<std::string> p1, p2;
        auto f1 = p1.get_future();
        auto f2 = p2.get_future();
        require(oooClient.callAsync(r1, [&](const Var& resp) {
            Var data;
            bool good = resp.isDict() && service::BinTcpClient::unpackReply(resp, &data).isSuccess();
            p1.set_value(good ? data.toDict().value("tag").toString() : "ERR");
        }, 2000), "ooo callAsync 1 failed");
        require(oooClient.callAsync(r2, [&](const Var& resp) {
            Var data;
            bool good = resp.isDict() && service::BinTcpClient::unpackReply(resp, &data).isSuccess();
            p2.set_value(good ? data.toDict().value("tag").toString() : "ERR");
        }, 2000), "ooo callAsync 2 failed");

        require(f2.wait_for(2s) == std::future_status::ready && f2.get() == "second",
                "out-of-order id routing mismatched request 2");
        require(f1.wait_for(2s) == std::future_status::ready && f1.get() == "first",
                "out-of-order id routing mismatched request 1");
        oooClient.disconnect();
        rawSrv.stop();
        rawLoop.stop(true);
    }

    service::BinTcpClient client;
    require(client.connect("127.0.0.1", port), "BinTcpClient failed to connect");

    // A synchronous call from a default callback would block its own reply and timer.
    {
        Var::DictV req;
        req["cmd"] = Var("_test.bin.echo_seq");
        std::promise<bool> rejected;
        auto result = rejected.get_future();
        require(client.callAsync(Var(req), [&](const Var& resp) {
            Var nested;
            rejected.set_value(resp.isDict() && !client.call(Var(req), nested, 2000));
        }, 2000), "async reentry probe failed");
        require(result.wait_for(std::chrono::seconds(1)) == std::future_status::ready && result.get(),
                "synchronous call on BinTcpClient IO thread should fail immediately");
    }

    // 1. Multi-threaded concurrent call() on one BinTcpClient connection
    {
        constexpr int kWorkers = 4;
        constexpr int kPerWorker = 10;
        std::vector<std::future<bool>> workers;
        for (int w = 0; w < kWorkers; ++w) {
            workers.push_back(std::async(std::launch::async, [&, w]() -> bool {
                for (int i = 0; i < kPerWorker; ++i) {
                    const int64_t seq = w * 100 + i;
                    Var::DictV req;
                    req["cmd"] = Var("_test.bin.echo_seq");
                    Var::DictV params;
                    params["seq"] = Var(seq);
                    req["params"] = Var(std::move(params));
                    Var resp;
                    if (!client.call(Var(std::move(req)), resp, 3000)) return false;
                    Var data;
                    if (!service::BinTcpClient::unpackReply(resp, &data).isSuccess()) return false;
                    if (!data.isDict() || data.toDict().value("seq").toInt64(-1) != seq) return false;
                }
                return true;
            }));
        }
        for (auto& wf : workers) {
            require(wf.get(), "concurrent multi-thread BinTcpClient::call mismatch or failure");
        }
    }

    // 2. callAsync + cbLoop thread affinity + unpackReply on error with data
    EventLoop cbLoop("test.bin.client.cb");
    require(cbLoop.start(), "cbLoop failed to start");

    // On a separate callback loop, a nested call can wait for the same connection.
    {
        Var::DictV req;
        req["cmd"] = Var("_test.bin.echo_seq");
        std::promise<bool> completed;
        auto result = completed.get_future();
        require(client.callAsync(Var(req), [&](const Var& first) {
            Var reply;
            const bool ok = loop::current() == &cbLoop && first.isDict()
                         && client.call(Var(req), reply, 2000)
                         && service::BinTcpClient::unpackReply(reply).isSuccess()
                         && first.toDict().value("id") != reply.toDict().value("id");
            completed.set_value(ok);
        }, 2000, &cbLoop), "callback loop probe failed");
        require(result.wait_for(3s) == std::future_status::ready && result.get(),
                "nested call on a separate callback loop failed");
    }

    {
        Var::DictV d;
        d["cmd"] = Var("_test.bin.fail_data");
        Var failReq(std::move(d));

        std::promise<bool> p;
        auto fut = p.get_future();
        require(client.callAsync(failReq, [&](const Var& resp) {
            bool good = resp.isDict() && loop::current() == &cbLoop;
            Var errData;
            Result r = service::BinTcpClient::unpackReply(resp, &errData);
            good = good && r.code() == -7
                   && r.message() == "expected failure"
                   && errData.isDict() && errData.toDict().value("detail").toString() == "boom";
            p.set_value(good);
        }, 2000, &cbLoop), "BinTcpClient::callAsync submit failed");
        require(fut.wait_for(3s) == std::future_status::ready && fut.get(),
                "BinTcpClient::callAsync error/affinity check failed");
    }

    // 3. callAsync per-request timeout fires cleanly without hanging or leaking pending id
    {
        Var::DictV d;
        d["cmd"] = Var("_test.service.slow");
        Var slowReq(std::move(d));

        gate.reset();
        ReleaseGate timeoutRelease{gate};
        std::promise<bool> p;
        auto fut = p.get_future();
        require(client.callAsync(slowReq, [&](const Var& resp) {
            p.set_value(resp.isNull() && loop::current() == &cbLoop);
        }, 150, &cbLoop), "BinTcpClient::callAsync slow submit failed");
        gate.waitStarted(1);
        require(fut.wait_for(2s) == std::future_status::ready && fut.get(),
                "BinTcpClient::callAsync timeout did not fire on cbLoop");
        gate.release();
        gate.waitFinished(1);
    }

    // 4. onNotify + subscribe direct Var push (zero JSON)
    {
        d("bin_sub_probe")->set(100);
        std::promise<int64_t> notifyProm;
        auto notifyFut = notifyProm.get_future();
        std::atomic<bool> notified{false};
        client.onNotify([&](const Var& ev) {
            if (notified.exchange(true)) return;
            if (loop::current() != &cbLoop || !ev.isDict()) {
                notifyProm.set_value(-1);
                return;
            }
            const auto& m = ev.toDict();
            if (m.value("event").toString() == "data.changed"
                && m.value("path").toString() == "bin_sub_probe") {
                notifyProm.set_value(m.value("data").toInt64(-2));
            } else {
                notifyProm.set_value(-3);
            }
        }, &cbLoop);

        Var::DictV sd;
        sd["op"] = Var("subscribe");
        Var::DictV sp;
        sp["path"] = Var("bin_sub_probe");
        sd["params"] = Var(std::move(sp));
        Var subResp;
        require(client.call(Var(std::move(sd)), subResp, 2000), "bin subscribe call failed");
        require(service::BinTcpClient::unpackReply(subResp).isSuccess(), "bin subscribe failed");

        d("bin_sub_probe")->set(777);
        require(notifyFut.wait_for(2s) == std::future_status::ready && notifyFut.get() == 777,
                "BinTcpClient notify callback did not receive direct Var push on cbLoop");
    }

    // Losing a connection must complete each accepted call exactly once.
    // Neither duplicate IDs nor sends rejected after disconnect own a callback.
    {
        gate.reset();
        ReleaseGate release{gate};
        Var::DictV dict;
        dict["cmd"] = Var("_test.service.slow");
        dict["id"] = Var(99123);
        const Var request(std::move(dict));
        std::atomic<int> completions{0};
        auto complete = [&](const Var&) { ++completions; };
        require(client.callAsync(request, complete, 2000), "pending request not accepted");
        gate.waitStarted(1);
        require(!client.callAsync(request, complete, 2000), "duplicate pending id was accepted");
        client.disconnect();
        gate.release();
        gate.waitFinished(1);
        require(!client.callAsync(request, complete, 1), "disconnected request was accepted");
        require(completions.load() == 1, "pending request completed more or less than once");
    }
    cbLoop.stop();
    std::cout << "PASS BinTcpClient" << std::endl;
}

void checkHostAndEphemeralPorts()
{
    std::cout << "CHECK config/host, runtime node state, and ephemeral port: 0 across all servers" << std::endl;

    auto initNode = [](Data& node) {
        node.set("config/host", "127.0.0.1");
        node.set("config/port", 0);
    };

    auto checkTcpReachable = [](uint16_t p, const char* label) {
        require(p > 0, label);
        transport::TcpClient cli;
        cli.setConnectTimeoutMs(1000);
        require(cli.connect("127.0.0.1", p), label);
        cli.stop();
    };

    auto checkTcpServer = [&](auto factory, const char* name) {
        Data node;
        initNode(node);
        int listeningEvents = 0;
        node.at("runtime/listening")->onChanged(nullptr, [&](const Var&, const Var&) {
            ++listeningEvents;
        });
        auto s = factory(&node);
        require(s->start(), name);
        require(node.get("runtime/listening").toBool(false), name);
        require(node.get("runtime/host").toString() == "127.0.0.1", name);
        const int bound = node.get("runtime/port").toInt(0);
        checkTcpReachable(static_cast<uint16_t>(bound), name);
        s->stop();
        require(!node.get("runtime/listening").toBool(true), name);
        require(listeningEvents >= 2, name);
    };

    checkTcpServer([](Data* n) { return std::make_unique<service::NodeHttpServer>(n); }, "NodeHttpServer port:0");
    checkTcpServer([](Data* n) { return std::make_unique<service::NodeWsServer>(n); }, "NodeWsServer port:0");
    checkTcpServer([](Data* n) { return std::make_unique<service::NodeTcpServer>(n); }, "NodeTcpServer port:0");
    checkTcpServer([](Data* n) { n->set("config/schema", "msgpack"); return std::make_unique<service::NodeTcpServer>(n); }, "MessagePack TCP port:0");
    checkTcpServer([](Data* n) { return std::make_unique<service::HostingServer>(n); }, "HostingServer port:0");

    {
        Data node;
        initNode(node);
        service::NodeUdpServer s(&node);
        require(s.start(), "NodeUdpServer port:0 start failed");
        require(node.get("runtime/listening").toBool(false), "NodeUdpServer runtime/listening");
        const int bound = node.get("runtime/port").toInt(0);
        require(bound > 0, "NodeUdpServer port:0 runtime/port is 0");
        Peer<UdpClientTag> udp(static_cast<uint16_t>(bound));
        udp.send(get);
        udp.expect("424242");
        s.stop();
        require(!node.get("runtime/listening").toBool(true), "NodeUdpServer stop runtime/listening");
    }

    // Also verify TerminalModule openServer with port: 0 and host: 127.0.0.1 (set in main)
    require(module::instance("ve.service.terminal"), "TerminalModule was not initialized");
    require(d("ve/service/terminal/server/repl/runtime/host")->getString() == "127.0.0.1",
            "TerminalModule ignored the terminal bind address");
    require(d("ve/service/terminal/server/repl/runtime/listening")->getBool(false),
            "TerminalModule ephemeral terminal/repl did not listen");
    const int replPort = d("ve/service/terminal/server/repl/runtime/port")->getInt(0);
    require(replPort > 0, "TerminalModule ephemeral runtime/port was not populated");
    require(d("ve/service/terminal/server/repl/config/port")->getInt(-1) == 0,
            "TerminalModule overwrote config/port:0");
    checkTcpReachable(static_cast<uint16_t>(replPort), "TerminalModule ephemeral port unreachable");

    std::cout << "PASS config/host and ephemeral port: 0" << std::endl;
}

void checkWebSecurity()
{
    std::cout << "CHECK WsServer and NodeHttpServer Host/Origin security" << std::endl;

    auto rawExchange = [](uint16_t port, const std::string& req) -> std::string {
        transport::TcpClient cli;
        cli.setConnectTimeoutMs(1000);
        std::mutex m;
        std::condition_variable cv;
        std::string resp;
        cli.onMessage = [&](std::string_view d) {
            {
                std::lock_guard<std::mutex> lk(m);
                resp.append(d);
            }
            cv.notify_all();
        };
        require(cli.connect("127.0.0.1", port), "raw security probe connect failed");
        cli.send(req);
        std::unique_lock<std::mutex> lk(m);
        cv.wait_for(lk, 2s, [&] { return resp.find("\r\n\r\n") != std::string::npos; });
        cli.stop();
        return resp;
    };

    auto checkPayloadLimit = [](auto makeServer, std::string bytes) {
        Data config;
        config.set("config/host", "127.0.0.1");
        config.set("config/port", 0);
        config.set("config/max_payload", 16);
        auto server = makeServer(&config);
        require(server->start(), "limited TCP server start failed");
        std::promise<void> disconnected;
        transport::TcpClient cli;
        cli.onDisconnect = [&](int, const std::string&) { disconnected.set_value(); };
        require(cli.connect("127.0.0.1", static_cast<uint16_t>(config.get("runtime/port").toInt())),
                "limited TCP client connect failed");
        require(cli.send(bytes.substr(0, 2)) && cli.send(bytes.substr(2)), "TCP send failed");
        require(disconnected.get_future().wait_for(2s) == std::future_status::ready,
                "oversize TCP request did not close the connection");
        cli.stop();
        server->stop();
    };
    checkPayloadLimit([](Data* n) { return std::make_unique<service::NodeTcpServer>(n); }, std::string(17, 'x'));
    checkPayloadLimit([](Data* n) { n->set("config/schema", "msgpack"); return std::make_unique<service::NodeTcpServer>(n); },
                      std::string("\x00\x11\x00\x00\x00", 5));

    auto wsHandshake = [](const std::string& host_hdr, const std::string& origin_hdr) {
        std::string r = "GET / HTTP/1.1\r\nHost: " + host_hdr + "\r\nUpgrade: websocket\r\n"
                        "Connection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                        "Sec-WebSocket-Version: 13\r\n";
        if (!origin_hdr.empty()) r += "Origin: " + origin_hdr + "\r\n";
        r += "\r\n";
        return r;
    };

    // 1. Default loopback WsServer: blocks evil Origin & DNS rebinding Host, allows loopback Origin
    {
        Data node;
        node.set("config/host", "127.0.0.1");
        node.set("config/port", 0);
        service::NodeWsServer ws(&node);
        require(ws.start(), "security WsServer start failed");
        const uint16_t p = static_cast<uint16_t>(node.get("runtime/port").toInt(0));

        auto evil_origin = rawExchange(p, wsHandshake("127.0.0.1:" + std::to_string(p), "https://evil.example"));
        require(evil_origin.find("403 Forbidden") != std::string::npos, "evil Origin was not rejected");

        auto dns_rebind = rawExchange(p, wsHandshake("evil.example:" + std::to_string(p), ""));
        require(dns_rebind.find("403 Forbidden") != std::string::npos, "DNS rebinding Host was not rejected");

        auto local_origin = rawExchange(p, wsHandshake("127.0.0.1:" + std::to_string(p), "http://localhost:5173"));
        require(local_origin.find("101 Switching Protocols") != std::string::npos, "loopback Origin was rejected");

        auto no_origin = rawExchange(p, wsHandshake("127.0.0.1:" + std::to_string(p), ""));
        require(no_origin.find("101 Switching Protocols") != std::string::npos, "non-browser client was rejected");
        ws.stop();
    }

    // 2. Explicit config/origins allowlist
    {
        Data node;
        node.set("config/host", "127.0.0.1");
        node.set("config/port", 0);
        node.at("config/origins")->append()->set("https://hmi.example");
        service::NodeWsServer ws(&node);
        require(ws.start(), "allowlist WsServer start failed");
        const uint16_t p = static_cast<uint16_t>(node.get("runtime/port").toInt(0));

        auto allowed = rawExchange(p, wsHandshake("127.0.0.1:" + std::to_string(p), "https://hmi.example"));
        require(allowed.find("101 Switching Protocols") != std::string::npos, "origins entry was rejected");

        auto blocked = rawExchange(p, wsHandshake("127.0.0.1:" + std::to_string(p), "http://localhost:5173"));
        require(blocked.find("403 Forbidden") != std::string::npos, "non-listed Origin bypassed origins");
        ws.stop();
    }

    // 3. NodeHttpServer config/origins & CORS preflight
    {
        Data node;
        node.set("config/host", "127.0.0.1");
        node.set("config/port", 0);
        node.at("config/origins")->append()->set("https://hmi.example");
        node.at("config/origins")->append()->set("http://localhost:5173");
        node.set("config/max_payload", 4);
        service::NodeHttpServer http(&node);
        require(http.start(), "NodeHttpServer start failed");
        const uint16_t p = static_cast<uint16_t>(node.get("runtime/port").toInt(0));

        for (const char* headers : {"Host: evil.example", "Host: localhost\r\nOrigin: https://other.example"}) {
            auto rejected = rawExchange(p, std::string("GET /health HTTP/1.1\r\n") + headers + "\r\n\r\n");
            require(rejected.find("403 Forbidden") != std::string::npos, "HTTP Host/Origin check failed");
        }
        for (const char* origin : {"https://hmi.example", "http://localhost:5173", "http://localhost:80"}) {
            auto allowed = rawExchange(p, std::string("GET /health HTTP/1.1\r\nHost: localhost\r\nOrigin: ")
                                          + origin + "\r\n\r\n");
            require(allowed.find("200 OK") != std::string::npos, "HTTP allowed Origin rejected");
        }
        auto preflight = rawExchange(p, "OPTIONS /d/probe HTTP/1.1\r\nHost: 127.0.0.1\r\nOrigin: https://hmi.example\r\nConnection: close\r\n\r\n");
        require(preflight.find("204 No Content") != std::string::npos, "OPTIONS preflight failed");
        require(preflight.find("Access-Control-Allow-Origin: https://hmi.example") != std::string::npos,
                "preflight missing ACAO header");

        auto get_rep = rawExchange(p, "GET /d/probe HTTP/1.1\r\nHost: 127.0.0.1\r\nOrigin: http://localhost:5173\r\nConnection: close\r\n\r\n");
        require(get_rep.find("200 OK") != std::string::npos, "cross-origin GET failed");
        require(get_rep.find("Access-Control-Allow-Origin: http://localhost:5173") != std::string::npos,
                "cross-origin GET missing ACAO header");
        for (const char* verb : {"PUT", "POST"}) {
            const auto bad = rawExchange(p, std::string(verb) + " /data/foo%23abc HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 1\r\n\r\n1");
            require(bad.find("400 Bad Request") != std::string::npos, "invalid path must produce HTTP 400");
        }
        const std::string request = "POST /ve HTTP/1.1\r\nHost: 127.0.0.1\r\n";
        require(rawExchange(p, request + "Content-Length: 5\r\n\r\n").find("413 ") != std::string::npos,
                "oversize Content-Length not rejected before reading body");
        require(rawExchange(p, request + "Transfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n2\r\nde\r\n0\r\n\r\n").find("413 ") != std::string::npos,
                "chunked request limit not enforced");
        http.stop();
    }

    std::cout << "PASS Web security and HTTP CORS" << std::endl;

    // 4. Native RFC 6455 WS Ping/Pong dead-peer detection (config/ping_interval_ms)
    {
        Data node;
        node.set("config/host", "127.0.0.1");
        node.set("config/port", 0);
        node.set("config/ping_interval_ms", 60);
        service::NodeWsServer ws(&node);
        require(ws.start(), "ping WsServer start failed");
        const uint16_t p = static_cast<uint16_t>(node.get("runtime/port").toInt(0));

        // Responsive client receives RFC 6455 Ping (0x89 0x00), replies masked Pong, and receives next Ping
        {
            transport::TcpClient cli;
            cli.setConnectTimeoutMs(1000);
            std::mutex m;
            std::condition_variable cv;
            std::string buf;
            bool handshaked = false;
            int pings = 0;
            cli.onMessage = [&](std::string_view d) {
                bool send_pong = false;
                {
                    std::lock_guard<std::mutex> lk(m);
                    buf.append(d);
                    if (!handshaked) {
                        auto end = buf.find("\r\n\r\n");
                        if (end != std::string::npos) {
                            require(buf.find("101 Switching Protocols") != std::string::npos, "ws ping handshake failed");
                            buf.erase(0, end + 4);
                            handshaked = true;
                        }
                    }
                    while (handshaked && buf.size() >= 2) {
                        if (static_cast<unsigned char>(buf[0]) == 0x89 && static_cast<unsigned char>(buf[1]) == 0x00) {
                            buf.erase(0, 2);
                            ++pings;
                            send_pong = true;
                        } else {
                            break;
                        }
                    }
                }
                if (send_pong) {
                    const char pong_frame[6] = {'\x8A', '\x80', '\x11', '\x22', '\x33', '\x44'};
                    cli.send(std::string(pong_frame, 6));
                }
                cv.notify_all();
            };
            require(cli.connect("127.0.0.1", p), "ws ping alive connect failed");
            cli.send(wsHandshake("127.0.0.1:" + std::to_string(p), ""));
            {
                std::unique_lock<std::mutex> lk(m);
                require(cv.wait_for(lk, 2s, [&] { return pings >= 2; }),
                        "responsive WS client did not stay alive across two RFC 6455 Pings");
            }
            cli.stop();
        }

        // Unresponsive (half-open) client ignores Ping and is closed by server
        {
            transport::TcpClient cli;
            cli.setConnectTimeoutMs(1000);
            std::mutex m;
            std::condition_variable cv;
            bool closed_by_server = false;
            cli.onDisconnect = [&](int, const std::string&) {
                {
                    std::lock_guard<std::mutex> lk(m);
                    closed_by_server = true;
                }
                cv.notify_all();
            };
            require(cli.connect("127.0.0.1", p), "ws ping dead connect failed");
            cli.send(wsHandshake("127.0.0.1:" + std::to_string(p), ""));
            {
                std::unique_lock<std::mutex> lk(m);
                require(cv.wait_for(lk, 2s, [&] { return closed_by_server; }),
                        "unresponsive WS client was not closed after missed Pong");
            }
            cli.stop();
        }

        ws.stop();
        std::cout << "PASS WS Ping/Pong liveness" << std::endl;
    }
}

void checkEntryShutdown()
{
    Gate execution;
    execution.reset();
    ReleaseGate release{execution};
    Loop* original_main = loop::main();
    Loop* main_loop = nullptr;
    bool shutdown_started = false;
    bool late_deinit_dispatched = false;
    bool running_in_destructor = false;
    struct LifecycleProbe : Module {
        Loop*& main;
        bool& dispatched;
        bool& running;
        Gate& execution;
        bool& shutdown;
        LifecycleProbe(Loop*& m, bool& d, bool& r, Gate& e, bool& s)
            : Module("ve.shutdown_test"), main(m), dispatched(d), running(r), execution(e), shutdown(s) {}
        void deinit() override
        {
            shutdown = true;
            main->post([this] {
                dispatched = true;
                execution.release();
                entry::deinit();
                entry::requestQuit(11);
            });
        }
        ~LifecycleProbe() override { running = main->isRunning(); }
    };
    module::factory().reg("ve.shutdown_test", Var::callable([&]() -> Module* {
        return new LifecycleProbe(main_loop, late_deinit_dispatched, running_in_destructor,
                                  execution, shutdown_started);
    }));
    module::factory().data("ve.shutdown_test", '.')->set("priority", 60);

    Data options;
    options.set("config_file", "__ve_service_test_absent.json");
    options.set("log/level", "error");
    options.set("modules/ve/core/config/rescue/enabled", false);
    options.set("modules/ve/service/customize", true);
    const auto port = unusedPort();
    options.set("modules/ve/service/node/server/http/config/transport", "http");
    options.set("modules/ve/service/node/server/http/config/schema", "json");
    options.set("modules/ve/service/node/server/http/config/port", port);
    options.set("modules/ve/service/node/server/http/config/max_retry", 0);
    entry::setup(&options);
    entry::init();
    main_loop = loop::main();
    const std::string backend = main_loop->name();
    const auto main_thread = std::this_thread::get_id();
    bool on_main = false;
    bool completed = false;
    command::reg("_test.entry.slow", [&](Data*, Data*, Data*) {
        execution.enter();
        return Result::ok();
    });
    auto bound = command::reg("_test.entry.main", [&](Data*, Data*, Data*) {
        on_main = loop::current() == main_loop && std::this_thread::get_id() == main_thread
            && main_loop->isRunning() && shutdown_started;
        return Result::ok();
    });
    bound->set("_loop", Var::ptr(main_loop));
    command::reg("_test.entry.finish", [&](Data*, Data*, Data*) {
        completed = true;
        return Result::ok();
    });
    auto requester = std::async(std::launch::async, [&] {
        try {
            Peer<HttpClientTag> peer(port);
            peer.send(R"({"async":true,"batch":[{"cmd":"_test.entry.slow"},{"cmd":"_test.entry.main"},{"cmd":"_test.entry.finish"}]})");
            peer.expect("accepted");
            execution.waitStarted(1);
            main_loop->quit(7);
        } catch (...) {
            execution.release();
            entry::requestQuit(1);
            throw;
        }
    });
    const int code = entry::run();
    entry::deinit();
    requester.get();
    bound->remove("_loop");
    require(code == 7, "nested quit changed the requested exit code");
    require(on_main, "main-loop command lost affinity or did not run during shutdown");
    require(completed, "async batch did not finish before module destruction");
    require(late_deinit_dispatched, "main-loop provider released scheduling during deinit");
    require(running_in_destructor, "main loop stopped before module destruction");
    require(loop::main() == original_main, "main-loop provider did not restore the original main");
    std::cout << "PASS " << backend << " entry shutdown with connection/main/connection async batch" << std::endl;
}

struct OccupiedPorts {
    uint16_t base = 0;
    std::unique_ptr<transport::TcpServer> first;
    std::unique_ptr<transport::TcpServer> second;
    void stop()
    {
        if (second) second->stop();
        if (first) first->stop();
    }
};

OccupiedPorts occupyConsecutiveTcpPorts(const hv::EventLoopPtr& loop)
{
    for (int attempt = 0; attempt < 32; ++attempt) {
        auto first = std::make_unique<transport::TcpServer>(loop);
        if (!first->start("127.0.0.1", 0)) continue;
        const uint16_t base = first->localPort();
        if (base == 0 || base > 65520) continue;
        auto second = std::make_unique<transport::TcpServer>(loop);
        if (!second->start("127.0.0.1", static_cast<uint16_t>(base + 1))) continue;
        return {base, std::move(first), std::move(second)};
    }
    throw std::runtime_error("failed to reserve two consecutive TCP ports");
}

void checkStandaloneWithoutService()
{
    std::cout << "CHECK standalone servers without ve.service" << std::endl;
    require(module::instance("ve.service") == nullptr, "ve.service unexpectedly active in standalone mode");
    d("standalone_probe")->set(12345);

    auto initNode = [](Data& n) {
        n.set("config/host", "127.0.0.1");
        n.set("config/port", 0);
    };

    // 1. All public server classes construct, listen and stop cleanly without ve.service.
    auto checkStandalone = [&](auto make, const char* label, bool probeHttp = false) {
        Data node;
        initNode(node);
        auto server = make(&node);
        require(server->start(), label);
        const uint16_t port = static_cast<uint16_t>(node.get("runtime/port").toInt(0));
        require(node.get("runtime/listening").toBool(false) && port > 0, label);
        if (probeHttp) {
            Peer<HttpClientTag> client(port);
            client.request("/d/standalone_probe", "", HTTP_GET);
            client.expect("12345");
        }
        server->stop();
        require(!node.get("runtime/listening").toBool(true), label);
    };
    checkStandalone([](Data* n) { return std::make_unique<service::NodeHttpServer>(n); }, "standalone NodeHttpServer", true);
    checkStandalone([](Data* n) { return std::make_unique<service::NodeWsServer>(n); }, "standalone NodeWsServer");
    checkStandalone([](Data* n) { return std::make_unique<service::NodeTcpServer>(n); }, "standalone NodeTcpServer");
    checkStandalone([](Data* n) { return std::make_unique<service::NodeUdpServer>(n); }, "standalone NodeUdpServer");
    checkStandalone([](Data* n) { return std::make_unique<service::HostingServer>(n); }, "standalone HostingServer");

    // 2. Port retry never mutates config/port and reports runtime/listening once.
    {
        hv::EventLoopThread blockerThread;
        blockerThread.start(true);
        auto occupied = occupyConsecutiveTcpPorts(blockerThread.loop());
        const uint16_t base = occupied.base;

        Data retryNode;
        retryNode.set("config/host", "127.0.0.1");
        retryNode.set("config/port", static_cast<int>(base));
        retryNode.set("config/max_retry", 8);
        int configPortEvents = 0;
        int listeningEvents = 0;
        retryNode.at("config/port")->onChanged(nullptr, [&](const Var&, const Var&) { ++configPortEvents; });
        retryNode.at("runtime/listening")->onChanged(nullptr, [&](const Var&, const Var&) { ++listeningEvents; });

        service::NodeHttpServer retry(&retryNode);
        require(retry.start(), "standalone port retry failed");
        require(configPortEvents == 0, "port retry mutated live config/port");
        require(retryNode.get("config/port").toInt() == base, "config/port value changed after retry");
        require(listeningEvents == 1, "port retry emitted multiple runtime/listening signals");
        const int bound = retryNode.get("runtime/port").toInt(0);
        require(bound >= base + 2 && bound <= base + 8, "port retry bound unexpected port");
        require(!retry.start(), "duplicate start() on running server unexpectedly succeeded");
        require(retryNode.get("runtime/listening").toBool(false) && listeningEvents == 1,
                "duplicate start() clobbered runtime/listening");
        retry.stop();
        require(!retryNode.get("runtime/listening").toBool(true) && listeningEvents == 2,
                "stop() did not transition runtime/listening");

        Data failNode;
        failNode.set("config/host", "127.0.0.1");
        failNode.set("config/port", static_cast<int>(base));
        failNode.set("config/max_retry", 1);
        int failConfigEvents = 0;
        int failListeningEvents = 0;
        failNode.at("config/port")->onChanged(nullptr, [&](const Var&, const Var&) { ++failConfigEvents; });
        failNode.at("runtime/listening")->onChanged(nullptr, [&](const Var&, const Var&) { ++failListeningEvents; });

        service::NodeHttpServer failed(&failNode);
        require(!failed.start(), "all-busy port range unexpectedly succeeded");
        require(failConfigEvents == 0, "failed bind mutated live config/port");
        require(failNode.get("config/port").toInt() == base, "failed bind altered config/port");
        require(failListeningEvents == 1 && !failNode.get("runtime/listening").toBool(true),
                "failed bind did not report runtime/listening=false once");

        occupied.stop();
        blockerThread.stop(true);
    }

    // 3. ServerRuntime::track drops servers on shutdown and rejects tracking after shutdown.
    {
        struct TrackedProbe {
            bool stopped = false;
            bool* destroyed = nullptr;
            ~TrackedProbe() { if (destroyed) *destroyed = true; }
            void stop(bool) { stopped = true; }
        };
        bool destroyed = false;
        service::ServerRuntime rt(1);
        std::weak_ptr<TrackedProbe> weak;
        {
            auto probe = std::make_shared<TrackedProbe>();
            probe->destroyed = &destroyed;
            weak = probe;
            require(rt.track(probe), "ServerRuntime::track failed before shutdown");
        }
        require(!weak.expired() && !destroyed, "ServerRuntime did not retain tracked server");
        rt.shutdown();
        require(weak.expired() && destroyed, "ServerRuntime::shutdown did not release tracked server");
        auto late = std::make_shared<TrackedProbe>();
        require(!rt.track(late), "ServerRuntime::track accepted server after shutdown");
    }

    // 4. ConnectionLoopCleanup with no retired connections drains and destroys cleanly.
    {
        service::ConnectionLoopCleanup idle("test.idle.cleanup");
        idle.drain();
    }

    std::cout << "PASS standalone servers without ve.service" << std::endl;
}

} // namespace

int main(int argc, char** argv)
{
    if (argc == 2 && std::string(argv[1]) == "--standalone") {
        try {
            checkStandaloneWithoutService();
            return 0;
        } catch (const std::exception& e) {
            std::cerr << "FAIL " << e.what() << std::endl;
            return 1;
        }
    }
    if (argc == 2 && std::string(argv[1]) == "--entry-shutdown") {
        try {
            checkEntryShutdown();
            return 0;
        } catch (const std::exception& e) {
            std::cerr << "FAIL " << e.what() << std::endl;
            return 1;
        }
    }
    if (argc == 2 && std::string(argv[1]) == "--async-shutdown") {
        try {
            checkAsyncBatchShutdown(true);
            checkAsyncBatchShutdown(false);
            checkReplAsyncShutdown();
            return 0;
        } catch (const std::exception& e) {
            std::cerr << "FAIL " << e.what() << std::endl;
            return 1;
        }
    }

    Gate gate;
    EventLoop command_loop("test.service.command");
    command_loop.start();
    Data options;
    options.set("config_file", "__ve_service_test_absent.json");
    options.set("log/level", "error");
    options.set("modules/ve/core/config/rescue/enabled", false);
    options.set("modules/ve/service/customize", true);
    options.set("modules/ve/service/default/node/server/ignored/config/port", 0);
    options.set("modules/ve/service/terminal/server/repl/enable", true);
    options.set("modules/ve/service/terminal/server/repl/config/host", "127.0.0.1");
    options.set("modules/ve/service/terminal/server/repl/config/port", 0);
    struct Endpoint { const char* path; const char* transport; const char* schema; };
    const Endpoint endpoints[] = {
        {"node/server/api", "http", "json"},
        {"node/server/events", "ws", "json"},
        {"node/server/commands", "tcp", "json"},
        {"node/server/datagrams", "udp", "json"},
        {"node/server/fast", "tcp", "msgpack"},
        {"terminal/server/ai", nullptr, nullptr},
        {"node/server/second", "tcp", "json"},
    };
    std::vector<uint16_t> ports;
    for (const auto& endpoint : endpoints) {
        const bool udp = endpoint.transport && std::string_view(endpoint.transport) == "udp";
        ports.push_back(unusedPort(udp ? SOCK_DGRAM : SOCK_STREAM));
        auto* listener = options.at("modules/ve/service/" + std::string(endpoint.path));
        if (endpoint.transport) {
            listener->set("config/transport", endpoint.transport);
            listener->set("config/schema", endpoint.schema);
        } else {
            listener->set("enable", true);
        }
        listener->set("config/port", ports.back());
        listener->set("config/max_retry", 0);
    }
    auto* invalid = options.at("modules/ve/service/node/server/invalid/config");
    invalid->set("transport", "tcp");
    invalid->set("schema", "unknown");
    invalid->set("port", 0);
    auto* outbound = options.at("modules/ve/service/node/client/local/config");
    outbound->set("transport", "tcp");
    outbound->set("schema", "msgpack");
    outbound->set("port", ports[4]);
    auto hosting_port = unusedPort();

    hv::EventLoopThread retryBlockerThread;
    retryBlockerThread.start(true);
    OccupiedPorts retryOccupied;
    for (int attempt = 0; attempt < 32; ++attempt) {
        auto candidate = occupyConsecutiveTcpPorts(retryBlockerThread.loop());
        bool overlaps = (hosting_port >= candidate.base && hosting_port <= candidate.base + 8);
        for (uint16_t p : ports) {
            if (p >= candidate.base && p <= candidate.base + 8) overlaps = true;
        }
        if (!overlaps) {
            retryOccupied = std::move(candidate);
            break;
        }
        candidate.stop();
    }
    require(retryOccupied.base != 0, "failed to reserve non-overlapping ports for retry test");
    const uint16_t retryBase = retryOccupied.base;
    auto* retryOkCfg = options.at("modules/ve/service/node/server/retry_ok/config");
    retryOkCfg->set("transport", "tcp");
    retryOkCfg->set("schema", "json");
    retryOkCfg->set("host", "127.0.0.1");
    retryOkCfg->set("port", static_cast<int>(retryBase));
    retryOkCfg->set("max_retry", 8);
    auto* retryFailCfg = options.at("modules/ve/service/node/server/retry_fail/config");
    retryFailCfg->set("transport", "tcp");
    retryFailCfg->set("schema", "json");
    retryFailCfg->set("host", "127.0.0.1");
    retryFailCfg->set("port", static_cast<int>(retryBase));
    retryFailCfg->set("max_retry", 1);

    int retryOkPortChanges = 0;
    int retryFailPortChanges = 0;
    struct RetryWatchProbe : Module {
        int& ok_changes;
        int& fail_changes;
        RetryWatchProbe(int& ok, int& fail)
            : Module("ve.retry_watch_test"), ok_changes(ok), fail_changes(fail) {}
        void prepare() override
        {
            if (auto* p = data::root()->find("ve/service/node/server/retry_ok/config/port"))
                p->onChanged(this, [this](const Var&, const Var&) { ++ok_changes; });
            if (auto* p = data::root()->find("ve/service/node/server/retry_fail/config/port"))
                p->onChanged(this, [this](const Var&, const Var&) { ++fail_changes; });
        }
    };
    module::factory().reg("ve.retry_watch_test", Var::callable([&]() -> Module* {
        return new RetryWatchProbe(retryOkPortChanges, retryFailPortChanges);
    }));
    module::factory().data("ve.retry_watch_test", '.')->set("priority", 60);
    auto hosting_root = std::filesystem::temp_directory_path()
        / ("ve_service_test_" + std::to_string(hosting_port));
    std::filesystem::create_directory(hosting_root);
    std::ofstream(hosting_root / "probe.txt") << "static-probe-424242";
    auto hosting_config = options.at("modules/ve/service/hosting/server/http");
    hosting_config->set("enable", true);
    hosting_config->set("config/port", hosting_port);
    hosting_config->set("config/max_retry", 0);
    auto mount = hosting_config->at("config/mounts")->append();
    mount->set("prefix", "/");
    mount->set("root", hosting_root.string());
    auto proxy = mount->at("proxy")->append();
    proxy->set("prefix", "/proxy");
    proxy->set("target", "http://127.0.0.1:" + std::to_string(ports[0]) + "/command/_test.service.slow");
    entry::setup(&options);
    int replListeningEvents = 0;
    auto* listening = d("ve/service/terminal/server/repl/runtime/listening");
    listening->onChanged(nullptr, [&](const Var&, const Var&) { ++replListeningEvents; });
    entry::init();
    d("probe")->set(424242);
    Data* read_probe = d("read_probe");
    read_probe->append("item")->set("first");
    read_probe->append("item")->set("second");
    read_probe->append()->set("anonymous");
    read_probe->child(0)->append("nested")->set(42);
    std::atomic<bool> wrong_loop{false};
    auto execute = [&](Data* out) {
        gate.enter();
        out->set("finished", true);
        return Result::ok();
    };
    command::reg("_test.service.accept", [](Data*, Data*) {
        return Result::accept(9, "queued-foreground");
    });
    command::reg("_test.service.slow", [&](Data*, Data*, Data* out) {
        if (!loop::current() || loop::current() == &command_loop) wrong_loop = true;
        return execute(out);
    });
    auto bound = command::reg("_test.service.bound", [&](Data*, Data*, Data* out) {
        if (loop::current() != &command_loop) wrong_loop = true;
        return execute(out);
    });
    bound->set("_loop", Var::ptr(static_cast<Loop*>(&command_loop)));

    int result = 0;
    try {
        for (std::size_t i = 0; i < ports.size(); ++i) {
            const std::string path = std::string("ve/service/") + endpoints[i].path;
            auto* endpoint = data::root()->find(path);
            require(endpoint && endpoint->get("runtime/listening").toBool()
                    && endpoint->get("runtime/port").toInt() == ports[i],
                    ("Missing listener state under " + path).c_str());
        }
        checkAsyncBatchShutdown(true);
        checkAsyncBatchShutdown(false);
        checkReplAsyncShutdown();
        require(!data::root()->find("ve/service/default"), "service template survived startup");
        require(!data::root()->find("ve/service/node/server/ignored"), "customized services inherited the file template");
        require(!data::root()->find("ve/service/node/server/http"), "default HTTP endpoint leaked into named config");
        auto* invalidState = data::root()->find("ve/service/node/server/invalid/runtime");
        require(invalidState && !invalidState->get("listening").toBool(true)
                && !invalidState->get("last_error").toString().empty(), "invalid schema was not reported");
        require(retryOkPortChanges == 0 && retryFailPortChanges == 0,
                "openServer port retry mutated live config/port");
        auto* retryOk = data::root()->find("ve/service/node/server/retry_ok");
        require(retryOk && retryOk->get("config/port").toInt() == retryBase
                && retryOk->get("runtime/listening").toBool(false),
                "openServer port retry did not start on fallback port");
        const int retryBound = retryOk->get("runtime/port").toInt(0);
        require(retryBound >= retryBase + 2 && retryBound <= retryBase + 8,
                "openServer port retry bound outside expected fallback range");
        {
            Peer<TcpClientTag> retried(static_cast<uint16_t>(retryBound));
            retried.send(R"({"op":"get","params":{"path":"probe"}})");
            retried.expect("424242");
        }
        auto* retryFail = data::root()->find("ve/service/node/server/retry_fail");
        require(retryFail && retryFail->get("config/port").toInt() == retryBase
                && !retryFail->get("runtime/listening").toBool(true),
                "openServer all-busy port range unexpectedly reported listening");
        require(!data::root()->find("ve/service/node/client/local/enable"),
                "the node client added an enable flag");
        auto* local = service::binTcpClient("local");
        require(local && local->isConnected() && data::root()->get("ve/service/node/client/local/runtime/connected").toBool(),
                "configured binary client did not connect");
        {
            Data request;
            request.set("op", "get");
            request.set("params/path", "probe");
            Var response;
            require(local->call(schema::VarS::fromData(&request), response, 2000),
                    "named MessagePack request failed");
            Data reply;
            require(schema::VarS::toData(&reply, response) && reply.get("data/value").toInt() == 424242,
                    "named MessagePack client received an incorrect value");
        }
        {
            Peer<TcpClientTag> second(ports[6]);
            second.send(R"({"op":"get","params":{"path":"probe"}})");
            second.expect("424242");
        }
        checkTransport<HttpClientTag>("HTTP", ports[0], gate);
        checkTransport<WsClientTag>("WS", ports[1], gate);
        checkTransport<TcpClientTag>("TCP", ports[2], gate);
        checkTransport<UdpClientTag>("UDP peers", ports[3], gate);
        checkTransport<TcpClientTag, Wire::Binary>("Bin TCP", ports[4], gate);
        checkTransport<TcpClientTag, Wire::Repl>("REPL", ports[5], gate);
        checkHttpRoutes(ports[0], gate);
        checkHosting(hosting_port, gate);
        checkBinTcpClient(ports[4], gate);
        checkHostAndEphemeralPorts();
        checkWebSecurity();
        require(!wrong_loop.load(), "unbound command executed outside a VE loop");
    } catch (const std::exception& e) {
        std::cerr << "FAIL " << e.what() << std::endl;
        result = 1;
    }
    gate.release();
    entry::deinit();
    retryOccupied.stop();
    retryBlockerThread.stop(true);
    module::factory().data()->erase("ve/retry_watch_test");
    if (data::root()->get("ve/service/node/client/local/runtime/connected").toBool(true)) {
        std::cerr << "FAIL configured binary client did not disconnect" << std::endl;
        result = 1;
    }
    if (listening->getBool(true) || replListeningEvents < 2) {
        std::cerr << "FAIL terminal listener did not report start and stop" << std::endl;
        result = 1;
    }
    bound->remove("_loop");
    command_loop.stop();
    std::filesystem::remove_all(hosting_root);
    return result;
}
