// Per-connection context shared by commands, network requests and the REPL.
#pragma once

#include "ve/core/object.h"

namespace ve {

class Data;

namespace service {

enum : int {
    ERR_INVALID     = -2,
    ERR_NOT_FOUND   = -3,
    ERR_UNSUPPORTED = -4,
};

struct Session : Object
{
    using SendFn = std::function<void(const Var&)>;

    Data*  root = nullptr;
    Data*  current = nullptr;
    std::shared_ptr<Loop> event_loop;
    SendFn send;

    explicit Session(Data* r_d, Data* c_d, SendFn s = {})
        : Object("_session"), root(r_d), current(c_d), send(std::move(s)) {}

    ~Session() override
    {
        _alive->store(false, std::memory_order_release);
    }

    std::shared_ptr<std::atomic<bool>> aliveToken() const { return _alive; }

    // Keep the token through the execution chain and its completion callbacks.
    std::shared_ptr<void> beginAsync()
    {
        auto state = _async;
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            ++state->pending;
        }
        return std::shared_ptr<void>(state.get(), [state](void*) {
            std::lock_guard<std::mutex> lock(state->mutex);
            --state->pending;
            state->done.notify_all();
        });
    }

    bool hasPendingAsync() const
    {
        std::lock_guard<std::mutex> lock(_async->mutex);
        return _async->pending != 0;
    }

    void waitAsync()
    {
        auto state = _async;
        std::unique_lock<std::mutex> lock(state->mutex);
        state->done.wait(lock, [state] { return state->pending == 0; });
    }

private:
    struct AsyncState {
        std::mutex mutex;
        std::condition_variable done;
        std::size_t pending = 0;
    };
    std::shared_ptr<AsyncState> _async = std::make_shared<AsyncState>();
    std::shared_ptr<std::atomic<bool>> _alive = std::make_shared<std::atomic<bool>>(true);
};

} // namespace service
} // namespace ve
