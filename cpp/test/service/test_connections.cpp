// Real transports exercise connection isolation, ordering and command affinity.
#include <ve/entry.h>
#include <ve/core/asset.h>
#include <ve/core/command.h>
#include <ve/core/pipeline.h>
#include <ve/core/schema.h>
#include <ve/service/bin_service.h>

#include "../../src/service/node_server_util.h"
#include "../../src/service/terminal_session.h"
#include "../../src/transport/runtime.h"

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
public:
    std::function<void(std::string_view)> onBody;

    bool connect(uint16_t port)
    {
        http_parser_settings_init(&_settings);
        _settings.on_message_begin = [](http_parser* p) -> int {
            static_cast<TestHttpClient*>(p->data)->_curBody.clear();
            return 0;
        };
        _settings.on_body = [](http_parser* p, const char* at, size_t len) -> int {
            static_cast<TestHttpClient*>(p->data)->_curBody.append(at, len);
            return 0;
        };
        _settings.on_message_complete = [](http_parser* p) -> int {
            auto* self = static_cast<TestHttpClient*>(p->data);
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
    bound->set("loop", Var::ptr(static_cast<Loop*>(&worker)));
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
    bound->remove("loop");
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

void checkStatic(uint16_t port, Gate& gate)
{
    std::cout << "CHECK static proxy" << std::endl;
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
    std::cout << "PASS static proxy" << std::endl;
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

    peer.request("/cmd", "", HTTP_GET);
    peer.expect("_test.service.bound");
    peer.request("/command/get", "", HTTP_GET);
    peer.expect("\"name\": \"get\"");

    std::cout << "PASS HTTP routes" << std::endl;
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
    options.set("modules/ve/client/terminal/stdio/enabled", false);
    options.set("modules/ve/client/terminal/tcp/enabled", false);
    const char* paths[] = {"node/ws", "node/tcp", "node/udp", "bin/tcp", "terminal/repl", "terminal/ai", "static"};
    for (const char* path : paths) options.set("modules/ve/server/" + std::string(path) + "/enable", false);
    const auto port = unusedPort();
    options.set("modules/ve/server/node/http/enable", true);
    options.set("modules/ve/server/node/http/config/port", port);
    options.set("modules/ve/server/node/http/config/max_retry", 0);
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
    bound->set("loop", Var::ptr(main_loop));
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
    bound->remove("loop");
    require(code == 7, "nested quit changed the requested exit code");
    require(on_main, "main-loop command lost affinity or did not run during shutdown");
    require(completed, "async batch did not finish before module destruction");
    require(late_deinit_dispatched, "main-loop provider released scheduling during deinit");
    require(running_in_destructor, "main loop stopped before module destruction");
    require(loop::main() == original_main, "main-loop provider did not restore the original main");
    std::cout << "PASS " << backend << " entry shutdown with connection/main/connection async batch" << std::endl;
}

} // namespace

int main(int argc, char** argv)
{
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
    options.set("modules/ve/client/terminal/stdio/enabled", false);
    options.set("modules/ve/client/terminal/tcp/enabled", false);
    options.set("modules/ve/server/terminal/repl/enable", false);
    const char* paths[] = {"node/http", "node/ws", "node/tcp", "node/udp", "bin/tcp", "terminal/ai"};
    std::vector<uint16_t> ports;
    for (const char* path : paths) {
        ports.push_back(unusedPort());
        auto server = options.at("modules/ve/server/" + std::string(path));
        server->set("enable", true);
        server->set("config/port", ports.back());
        server->set("config/max_retry", 0);
    }
    auto static_port = unusedPort();
    auto static_root = std::filesystem::temp_directory_path()
        / ("ve_service_test_" + std::to_string(static_port));
    std::filesystem::create_directory(static_root);
    std::ofstream(static_root / "probe.txt") << "static-probe-424242";
    auto static_config = options.at("modules/ve/server/static");
    static_config->set("enable", true);
    static_config->set("config/port", static_port);
    static_config->set("config/max_retry", 0);
    auto mount = static_config->at("config/mounts")->append();
    mount->set("prefix", "/");
    mount->set("root", static_root.string());
    auto proxy = mount->at("proxy")->append();
    proxy->set("prefix", "/proxy");
    proxy->set("target", "http://127.0.0.1:" + std::to_string(ports[0]) + "/command/_test.service.slow");
    entry::setup(&options);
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
    command::reg("_test.service.slow", [&](Data*, Data*, Data* out) {
        if (!loop::current() || loop::current() == &command_loop) wrong_loop = true;
        return execute(out);
    });
    auto bound = command::reg("_test.service.bound", [&](Data*, Data*, Data* out) {
        if (loop::current() != &command_loop) wrong_loop = true;
        return execute(out);
    });
    bound->set("loop", Var::ptr(static_cast<Loop*>(&command_loop)));

    int result = 0;
    try {
        checkAsyncBatchShutdown(true);
        checkAsyncBatchShutdown(false);
        checkReplAsyncShutdown();
        checkTransport<HttpClientTag>("HTTP", ports[0], gate);
        checkTransport<WsClientTag>("WS", ports[1], gate);
        checkTransport<TcpClientTag>("TCP", ports[2], gate);
        checkTransport<UdpClientTag>("UDP peers", ports[3], gate);
        checkTransport<TcpClientTag, Wire::Binary>("Bin TCP", ports[4], gate);
        checkTransport<TcpClientTag, Wire::Repl>("REPL", ports[5], gate);
        checkHttpRoutes(ports[0], gate);
        checkStatic(static_port, gate);
        require(!wrong_loop.load(), "unbound command executed outside a VE loop");
    } catch (const std::exception& e) {
        std::cerr << "FAIL " << e.what() << std::endl;
        result = 1;
    }
    gate.release();
    entry::deinit();
    bound->remove("loop");
    command_loop.stop();
    std::filesystem::remove_all(static_root);
    return result;
}
