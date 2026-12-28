// pipeline.cpp - ordered command execution

#include "ve/core/pipeline.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <optional>

namespace ve {

struct Pipeline::Private
{
    Data ctx, input, output, procs;
    Object events;
    List<Command> commands;
    std::optional<Command> failed;
    Result result;

    enum State { IDLE, RUNNING, STOPPING };
    std::atomic<State> state{IDLE};

    void start()
    {
        if (state.exchange(RUNNING) != IDLE) std::terminate();
        result = Result::ok();
        failed.reset();
        events.trigger<STARTED>();
    }

    Command* next()
    {
        return state == RUNNING && !commands.empty() ? &commands.front() : nullptr;
    }

    void complete(Result step)
    {
        if (!step.isSuccess()) {
            State running = RUNNING;
            if (!state.compare_exchange_strong(running, STOPPING)) return;
            if (step.isError()) failed = commands.front();
        }
        result = std::move(step);
        commands.pop_front();
    }

    void finish()
    {
        if (state == STOPPING && result.isSuccess()) result = Result(CANCELED);
        commands.clear();
        events.trigger<FINISHED>();
        events.disconnectAll();
        procs.clear();
        state = IDLE;
    }
};

Pipeline::Pipeline(const Data* ctx) : _p(std::make_shared<Private>())
{
    if (ctx) _p->ctx.copy(ctx);
}

Pipeline::~Pipeline() = default;

Data* Pipeline::contextData() const { return &_p->ctx; }
Data* Pipeline::inputData() const { return &_p->input; }
Data* Pipeline::outputData() const { return &_p->output; }
const Data* Pipeline::errorData() const { return _p->failed ? _p->failed->outputData() : nullptr; }
const Result& Pipeline::result() const { return _p->result; }
Object* Pipeline::object() const { return &_p->events; }

Command* Pipeline::add(Command command)
{
    if (_p->state != Private::IDLE) std::terminate();
    command.setContextDatas(contextData(), command.inputData(), command.outputData());
    _p->commands.push_back(std::move(command));
    return &_p->commands.back();
}

Command* Pipeline::add(Data* entry, Data* in, Data* out)
{
    return add(Command(entry, contextData(), in ? in : inputData(), out ? out : outputData()));
}

Command* Pipeline::addProc(Proc proc, Loop* loop)
{
    auto* entry = _p->procs.append()->set(Var::callable(std::move(proc)));
    if (loop) entry->set("loop", Var::ptr(loop));
    return add(entry);
}

void Pipeline::onStarted(Object* observer, Callback cb, Loop* loop) { on<STARTED>(observer, std::move(cb), loop); }
void Pipeline::onFinished(Object* observer, Callback cb, Loop* loop) { on<FINISHED>(observer, std::move(cb), loop); }

void Pipeline::cancel() const
{
    Private::State running = Private::RUNNING;
    _p->state.compare_exchange_strong(running, Private::STOPPING);
}

void Pipeline::async() const
{
    _p->start();
    auto* caller = loop::current();
    if (caller) caller->post([self = *this, caller] { self.resume(caller); });
    else resume(nullptr);
}

void Pipeline::resume(Loop* caller) const
{
    while (Command* step = _p->next()) {
        if (step->loop() && step->loop() != caller) {
            step->call([self = *this, caller](Command& command) {
                self._p->complete(command.result());
                self.resume(caller);
            }, caller);
            return;
        }
        _p->complete(step->run().result());
    }
    _p->finish();
}

// Only a queued step can expire. Once running it borrows the caller's Data until it returns.
static Result runOnLoop(Command& step, int queueTimeoutMs)
{
    struct Dispatch {
        std::mutex mutex;
        std::condition_variable done;
        Command* pending;
    };
    auto dispatch = std::make_shared<Dispatch>();
    dispatch->pending = &step;
    step.loop()->post([dispatch] {
        std::lock_guard lock(dispatch->mutex);
        if (!dispatch->pending) return;
        dispatch->pending->run();
        dispatch->pending = nullptr;
        dispatch->done.notify_one();
    });

    std::unique_lock lock(dispatch->mutex);
    if (!dispatch->done.wait_for(lock, std::chrono::milliseconds(queueTimeoutMs),
                                 [&] { return !dispatch->pending; })) {
        dispatch->pending = nullptr;
        return Result::fail("command queue timeout");
    }
    return step.result();
}

void Pipeline::sync(Loop* caller) const
{
    sync(caller, 30000);
}

void Pipeline::sync(Loop* caller, int queueTimeoutMs) const
{
    if (!caller) caller = loop::current();
    _p->start();
    while (Command* step = _p->next()) {
        if (step->loop() && step->loop() != caller)
            _p->complete(runOnLoop(*step, queueTimeoutMs));
        else
            _p->complete(step->run().result());
    }
    _p->finish();
}

} // namespace ve
