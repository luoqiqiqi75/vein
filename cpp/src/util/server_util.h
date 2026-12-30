// server_util.h — internal helpers for libhv-based ve::service servers.
//
// Private (under src/), not exported.
//
// Service I/O is intentionally separate from ve::Loop. Loop is the abstract
// scheduler for VE tasks and may be backed by EventLoop or an external host
// event loop. ServerRuntime owns transport-layer libhv I/O resources: one
// shared EventLoopThreadPool plus every server wrapper constructed on it.
#pragma once

#include "ve/core/data.h"
#include "ve/core/loop.h"
#include "ve/core/log.h"
#include "ve/entry.h"
#include "transport/runtime.h"
#include "transport/http_server.h"

namespace ve {
namespace service {

class ServerRuntime
{
    struct Resource
    {
        std::shared_ptr<void> keep_alive;
        std::function<void()> request_stop;
    };

public:
    explicit ServerRuntime(std::size_t threads = 4) : _pool(static_cast<int>(threads))
    {
        transport::silenceLog();
        _pool.start(true);
    }

    ~ServerRuntime()
    {
        shutdown();
    }

    ServerRuntime(const ServerRuntime&) = delete;
    ServerRuntime& operator=(const ServerRuntime&) = delete;

    hv::EventLoopPtr nextLoop() { return _pool.nextLoop(); }

    template <typename Server>
    bool track(const std::shared_ptr<Server>& server)
    {
        std::weak_ptr<Server> weak = server;
        std::lock_guard<std::mutex> lock(_mutex);
        if (_shutdown) return false;
        _resources.push_back(Resource{
            server,
            [weak]() {
                if (auto s = weak.lock()) s->stop(false);
            }
        });
        return true;
    }

    void shutdown()
    {
        std::vector<Resource> resources;
        {
            std::lock_guard<std::mutex> lock(_mutex);
            if (_shutdown) return;
            _shutdown = true;
            resources.swap(_resources);
        }

        for (auto& resource : resources) {
            if (resource.request_stop) resource.request_stop();
        }
        _pool.stop(true);
    }

private:
    hv::EventLoopThreadPool _pool;
    std::mutex _mutex;
    std::vector<Resource> _resources;
    bool _shutdown = false;
};

// Joins per-connection loops away from shared transport workers.
// The state owns its loop and waits for its async requests through waitAsync().
class ConnectionLoopCleanup
{
public:
    explicit ConnectionLoopCleanup(std::string name) : _loop(std::move(name)) {}

    ~ConnectionLoopCleanup()
    {
        drain();
        _loop.stop();
    }

    template<typename State>
    void retire(std::shared_ptr<State> state)
    {
        std::call_once(_start, [this] { _loop.start(); });
        // Finish request registration on the connection thread before waiting.
        auto done = std::make_shared<std::promise<void>>();
        auto ready = done->get_future().share();
        state->loop->post([done] { done->set_value(); });
        _loop.post([state = std::move(state), ready] {
            ready.wait();
            state->waitAsync();
            state->loop->stop();
        });
    }

    void drain()
    {
        if (!_loop.isRunning()) return;
        auto done = std::make_shared<std::promise<void>>();
        auto future = done->get_future();
        _loop.post([done] { done->set_value(); });
        Loop* driver = loop::current();
        if (driver && driver == loop::main()) {
            while (future.wait_for(std::chrono::milliseconds(1)) != std::future_status::ready) {
                driver->processEvents();
            }
        } else {
            future.wait();
        }
    }

private:
    EventLoop _loop;
    std::once_flag _start;
};

struct ExecutionConnection
{
    std::shared_ptr<EventLoop> loop;
    std::atomic<bool> connected{true};

    void bindLoop() {}
    void waitAsync() {}
};

// Transport callbacks only enqueue work. Each peer owns its execution thread,
// and disconnect joins that thread on the cleanup loop.
inline std::size_t connectionKey(const hv::SocketChannelPtr& channel)
{
    return static_cast<std::size_t>(channel->id());
}

template<typename State>
class ConnectionLoops
{
public:
    explicit ConnectionLoops(std::string name)
        : _name(std::move(name)), _cleanup(_name + ".cleanup") {}

    ~ConnectionLoops() { stop(true); }

    bool add(std::size_t key, std::shared_ptr<State> state)
    {
        state->loop = std::make_shared<EventLoop>(_name + "." + std::to_string(key));
        if (!state->loop->start()) return false;
        state->bindLoop();
        std::lock_guard<std::mutex> lock(_mutex);
        _states.emplace(key, std::move(state));
        return true;
    }

    std::shared_ptr<State> get(std::size_t key)
    {
        std::lock_guard<std::mutex> lock(_mutex);
        auto it = _states.find(key);
        return it == _states.end() ? nullptr : it->second;
    }

    void remove(std::size_t key)
    {
        std::shared_ptr<State> state;
        {
            std::lock_guard<std::mutex> lock(_mutex);
            auto it = _states.find(key);
            if (it == _states.end()) return;
            state = std::move(it->second);
            _states.erase(it);
        }
        retire(std::move(state));
    }

    void stop(bool wait)
    {
        std::unordered_map<std::size_t, std::shared_ptr<State>> states;
        {
            std::lock_guard<std::mutex> lock(_mutex);
            states.swap(_states);
        }
        for (auto& item : states) retire(std::move(item.second));
        if (wait) _cleanup.drain();
    }

    int count()
    {
        std::lock_guard<std::mutex> lock(_mutex);
        return static_cast<int>(_states.size());
    }

private:
    void retire(std::shared_ptr<State> state)
    {
        state->connected.store(false, std::memory_order_release);
        _cleanup.retire(std::move(state));
    }

    std::string _name;
    ConnectionLoopCleanup _cleanup;
    std::mutex _mutex;
    std::unordered_map<std::size_t, std::shared_ptr<State>> _states;
};

template<typename State, typename SendFn>
void sendIfConnected(const std::weak_ptr<State>& weak_state, SendFn&& sendFn)
{
    if (auto state = weak_state.lock();
        state && state->connected.load(std::memory_order_acquire)) {
        sendFn();
    }
}

template<typename State, typename Server, typename Handler>
void postHttpRequest(Server& server,
                     const std::shared_ptr<State>& state,
                     const hv::SocketChannelPtr& channel,
                     transport::HttpRequest req,
                     Handler handler)
{
    const bool keepAlive = req.keepAlive;
    const bool headOnly  = (req.method == HTTP_HEAD);
    std::weak_ptr<hv::SocketChannel> weak_ch = channel;
    if (!state) {
        transport::HttpResponse rep;
        rep.fillText("connection closed", HTTP_STATUS_SERVICE_UNAVAILABLE);
        server.sendResponse(weak_ch, rep, false, headOnly);
        return;
    }
    std::weak_ptr<State> weak_state = state;
    state->loop->post([&server, weak_state, weak_ch, req = std::move(req),
                       keepAlive, headOnly, handler = std::move(handler)]() mutable {
        auto st = weak_state.lock();
        if (!st || !st->connected.load(std::memory_order_acquire)) return;
        transport::HttpResponse rep;
        try {
            handler(req, rep, st);
        } catch (const std::exception& e) {
            rep.fillText(e.what(), HTTP_STATUS_INTERNAL_SERVER_ERROR);
        } catch (...) {
            rep.fillText("request failed", HTTP_STATUS_INTERNAL_SERVER_ERROR);
        }
        if (st->connected.load(std::memory_order_acquire)) {
            server.sendResponse(weak_ch, rep, keepAlive, headOnly);
        }
    });
}

// Shared I/O pool: owned by ve.service when active, or ref-counted per standalone servers.
std::shared_ptr<ServerRuntime> serverRuntime();

template<typename TransportServer>
bool bindServer(TransportServer& server, Data* node, const std::string& host,
                const char* label, int fallback_mod = 100, bool track_connections = false)
{
    auto fail = [&]() {
        node->set("runtime/listening", false);
        if (track_connections) node->set("runtime/connections", 0);
        return false;
    };

    const std::string path = node->path();
    const char* tag = path.empty() ? label : path.c_str();
    const Var port_v = node->get("config/port");
    int64_t port = 0;
    if (!port_v.isNull()) {
        if (!port_v.isInt()) {
            veLogEs(tag, "invalid port", port_v.toString());
            return fail();
        }
        port = port_v.toInt64();
    }
    if (port < 0 || port > 65535) {
        veLogEs(tag, "invalid port", port);
        return fail();
    }

    const int max_retry = node->get("config/max_retry").toInt(-1);
    int64_t end_port = port;
    if (port > 0) {
        if (max_retry >= 0) {
            end_port = (std::min)(int64_t{65535}, port + max_retry);
        } else if (fallback_mod > 0 && (port % fallback_mod) == 0) {
            end_port = (std::min)(int64_t{65535}, port + fallback_mod - 1);
        }
    }

    for (int64_t p = port; p <= end_port; ++p) {
        if (server.start(host, static_cast<uint16_t>(p))) {
            const uint16_t local = server.localPort();
            const int bound = static_cast<int>(local ? local : p);
            node->set("runtime/host", host);
            node->set("runtime/port", bound);
            node->set("runtime/listening", true);
            if (track_connections) node->set("runtime/connections", 0);
            if (port > 0 && bound != port) {
                veLogIs(tag, "started on fallback port", bound, "(default", port, "failed)");
            } else if (entry::verbose()) {
                veLogIs(tag, "started on port", bound);
            }
            return true;
        }
    }

    if (port == end_port) {
        veLogEs(tag, "failed to start on port", port);
    } else {
        veLogEs(tag, "failed to start on any port between", port, "and", end_port);
    }
    return fail();
}

template<typename T>
std::shared_ptr<T> openServer(Data* n)
{
    auto server = std::make_shared<T>(n);
    if (!server->start()) return {};
    if (!serverRuntime()->track(server)) {
        server->stop();
        return {};
    }
    return server;
}

} // namespace service
} // namespace ve
