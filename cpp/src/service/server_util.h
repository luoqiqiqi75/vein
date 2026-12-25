// server_util.h — internal helpers for libhv-based ve::service servers.
//
// Private (under src/), not exported.
//
// Service I/O is intentionally separate from ve::Loop. Loop is the abstract
// scheduler for VE tasks and may be backed by Qt, EventLoop, or an application
// event loop. ServerRuntime owns transport-layer libhv I/O resources: one
// shared EventLoopThreadPool plus every server wrapper constructed on it.
#pragma once

#include "ve/core/loop.h"
#include "../transport/runtime.h"
#include "../transport/http_server.h"

#include <atomic>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ve {
namespace service {

class ServerRuntime
{
    struct Resource
    {
        std::shared_ptr<void> keepAlive;
        std::function<void()> requestStop;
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

    template <typename Server, typename... Args>
    std::shared_ptr<Server> make(Args&&... args)
    {
        auto server = std::make_shared<Server>(std::forward<Args>(args)...);
        std::weak_ptr<Server> weak = server;
        std::lock_guard<std::mutex> lock(_mutex);
        if (_shutdown) {
            throw std::logic_error("ServerRuntime is shut down");
        }
        _resources.push_back(Resource{
            server,
            [weak]() {
                if (auto s = weak.lock()) s->stop(false);
            }
        });
        return server;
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
            if (resource.requestStop) resource.requestStop();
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
    explicit ConnectionLoopCleanup(std::string name) : _loop(std::move(name))
    {
        _loop.start();
    }

    ~ConnectionLoopCleanup()
    {
        drain();
        _loop.stop();
    }

    template<typename State>
    void retire(std::shared_ptr<State> state)
    {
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
};

struct ExecutionConnection
{
    std::unique_ptr<EventLoop> loop;
    std::atomic<bool> connected{true};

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
        state->loop = std::make_unique<EventLoop>(_name + "." + std::to_string(key));
        if (!state->loop->start()) return false;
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

    std::shared_ptr<State> getOrAdd(std::size_t key, const std::function<std::shared_ptr<State>()>& factory)
    {
        {
            std::lock_guard<std::mutex> lock(_mutex);
            auto it = _states.find(key);
            if (it != _states.end()) return it->second;
        }
        auto state = factory();
        state->loop = std::make_unique<EventLoop>(_name + "." + std::to_string(key));
        if (!state->loop->start()) return nullptr;
        std::lock_guard<std::mutex> lock(_mutex);
        auto [it, inserted] = _states.emplace(key, state);
        if (!inserted) {
            state->loop->stop();
            return it->second;
        }
        return state;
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

// Active runtime for built-in server wrappers. It is module-scoped and is
// published before any wrapper is constructed.
ServerRuntime& serverRuntime();

} // namespace service
} // namespace ve
