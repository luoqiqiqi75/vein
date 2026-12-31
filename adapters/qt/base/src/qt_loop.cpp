#include "ve/qt/loop.h"

#include "ve/core/log.h"

#include <QCoreApplication>
#include <QEventLoop>
#include <QMetaObject>
#include <QThread>
#include <QTimerEvent>

#include <exception>
#include <limits>

namespace ve::qt {

// ============================================================================
// QtTimers — QObject timerEvent scheduler shared by QtLoop and QtMainLoop
// ============================================================================
//
// Qt's native timer primitive is QObject::startTimer + timerEvent; QTimer is a
// QObject wrapper on top of it. Since ve::Object exposes the same shape, this
// binds straight to the primitive: one host QObject carries every timer on the
// loop, instead of allocating a QObject each.
//
// Qt timers may only be started and stopped on the thread that owns the host,
// but addTimer()/removeTimer() may be called from any thread, so both marshal
// onto the host. Each record carries a `cancelled` flag that takes effect
// synchronously on the calling thread. It prevents any later dispatch even
// though the killTimer() behind it is queued, and lets a remove that beats the
// queued arm win; a tick already executing is not preempted.
//
// Queued lambdas capture the host and the record, never the QtTimers — a
// QObject's pending posted events die with it, so teardown cannot leave a
// lambda pointing at freed scheduler state.
//
namespace {

struct QtTimerRec
{
    Task tick;
    Loop::TimerHandle handle = 0;
    int  interval = 0;
    bool repeat = true;
    std::atomic<bool> cancelled{false};
    int  qt_id = 0;   // host thread only

    bool dead() const { return cancelled.load(std::memory_order_acquire); }
    void cancel() { cancelled.store(true, std::memory_order_release); }
};

using QtTimerRecPtr = std::shared_ptr<QtTimerRec>;

// The registry is shared independently of QtTimers so the host can retire a
// single-shot before its tick without keeping a back-pointer to the scheduler.
// QtTimers may disappear while host work is still queued; the host therefore
// keeps only a weak reference to this state.
struct QtTimerState
{
    using TimerHandle = Loop::TimerHandle;

    void add(const QtTimerRecPtr& rec)
    {
        std::lock_guard<std::mutex> lk(mtx);
        recs[rec->handle] = rec;
    }

    QtTimerRecPtr take(TimerHandle handle)
    {
        std::lock_guard<std::mutex> lk(mtx);
        auto it = recs.find(handle);
        if (it == recs.end()) return {};
        QtTimerRecPtr rec = std::move(it->second);
        recs.erase(it);
        return rec;
    }

    void retire(const QtTimerRecPtr& rec)
    {
        std::lock_guard<std::mutex> lk(mtx);
        auto it = recs.find(rec->handle);
        if (it != recs.end() && it->second == rec) recs.erase(it);
    }

    void cancelAll()
    {
        std::unordered_map<TimerHandle, QtTimerRecPtr> dead;
        {
            std::lock_guard<std::mutex> lk(mtx);
            dead.swap(recs);
        }
        for (auto& kv : dead) kv.second->cancel();
    }

    std::mutex mtx;
    std::unordered_map<TimerHandle, QtTimerRecPtr> recs;
};

using QtTimerStatePtr = std::shared_ptr<QtTimerState>;

} // namespace

// Owns the Qt-side timer ids and dispatches ticks. Everything here runs on the
// host's own thread.
class QtTimerHost : public QObject
{
public:
    QtTimerHost(Loop* owner, const QtTimerStatePtr& state)
        : _owner(owner), _state(state)
    {}

    void arm(const QtTimerRecPtr& rec)
    {
        if (rec->dead()) return;   // removed while this arm sat in the queue
        rec->qt_id = startTimer(rec->interval, Qt::PreciseTimer);
        if (rec->qt_id) {
            _by_qt[rec->qt_id] = rec;
        } else {
            rec->cancel();
            if (auto state = _state.lock()) state->retire(rec);
        }
    }

    void runTask(Task& task)
    {
        // Keep QtTimerState pinned for the duration of the check; if QtTimers
        // has already been torn down, _owner is gone and the queued task drops.
        if (_state.expired()) return;
        Loop* prev = loop::current();
        loop::setCurrent(_owner);
        try {
            task();
        } catch (const std::exception& e) {
            veLogE << "qt loop task threw:" << e.what();
        } catch (...) {
            veLogE << "qt loop task threw";
        }
        loop::setCurrent(prev);
    }

    void stop(const QtTimerRecPtr& rec)
    {
        if (!rec->qt_id) return;
        killTimer(rec->qt_id);
        _by_qt.erase(rec->qt_id);
        rec->qt_id = 0;
    }

protected:
    void timerEvent(QTimerEvent* event) override
    {
        auto it = _by_qt.find(event->timerId());
        if (it == _by_qt.end()) {
            killTimer(event->timerId());   // stray id, nothing owns it
            return;
        }
        QtTimerRecPtr rec = it->second;    // copied: stop() invalidates the iterator

        if (rec->dead()) { stop(rec); return; }

        // Qt timers always repeat; single shot is retired here — before the
        // tick, so removeTimer() called inside it is honest.
        if (!rec->repeat) {
            rec->cancel();
            stop(rec);
            if (auto state = _state.lock()) state->retire(rec);
        }

        Loop* prev = loop::current();
        loop::setCurrent(_owner);
        // Throwing through the Qt event loop is undefined behaviour.
        try {
            rec->tick();
        } catch (const std::exception& e) {
            veLogE << "qt timer tick threw:" << e.what();
        } catch (...) {
            veLogE << "qt timer tick threw";
        }
        loop::setCurrent(prev);
    }

private:
    Loop* _owner = nullptr;
    std::weak_ptr<QtTimerState> _state;
    std::unordered_map<int, QtTimerRecPtr> _by_qt;
};

class QtTimers
{
public:
    using TimerHandle = Loop::TimerHandle;

    QtTimers(Loop* owner, QObject* context)
    {
        if (!context) return;
        _host = new QtTimerHost(owner, _state);   // parentless, so it can be moved
        _host->moveToThread(context->thread());
    }

    ~QtTimers()
    {
        // Cancel first so queued arms and later timer events become no-ops. The
        // host stops its native timers as it dies; cross-thread QObject
        // destruction is deferred to its owning event loop.
        _state->cancelAll();
        _state.reset();
        if (!_host) return;
        if (_host->thread() == QThread::currentThread()) delete _host;
        else _host->deleteLater();
        _host = nullptr;
    }

    TimerHandle add(uint64_t ms, bool repeat, Task tick)
    {
        if (!tick || !_host) return 0;

        auto rec = std::make_shared<QtTimerRec>();
        rec->tick     = std::move(tick);
        rec->handle   = ++_seq;
        constexpr uint64_t MAX_INT = static_cast<uint64_t>(std::numeric_limits<int>::max());
        rec->interval = static_cast<int>(ms > MAX_INT ? MAX_INT : ms);
        rec->repeat   = repeat;

        _state->add(rec);

        QMetaObject::invokeMethod(_host, [host = _host, rec] { host->arm(rec); },
                                  Qt::QueuedConnection);
        return rec->handle;
    }

    bool remove(TimerHandle h)
    {
        QtTimerRecPtr rec = _state->take(h);
        if (!rec) return false;
        if (rec->dead()) return false;   // a single shot already retired it
        kill(rec);
        return true;
    }

    void post(Task task)
    {
        if (!task || !_host) return;
        QMetaObject::invokeMethod(_host, [host = _host, task = std::move(task)]() mutable {
            host->runTask(task);
        }, Qt::QueuedConnection);
    }

    void cancelAll()
    {
        _state->cancelAll();
    }

private:
    void kill(const QtTimerRecPtr& rec)
    {
        rec->cancel();
        if (!_host) return;
        QMetaObject::invokeMethod(_host, [host = _host, rec] { host->stop(rec); },
                                  Qt::QueuedConnection);
    }

    QtTimerHost* _host = nullptr;
    QtTimerStatePtr _state = std::make_shared<QtTimerState>();
    std::atomic<TimerHandle> _seq{0};
};

QtLoop::QtLoop(QEventLoop* loop, const std::string& name)
    : Loop(name)
    , _loop(loop)
    , _timers(std::make_unique<QtTimers>(this, loop))
{}

QtLoop::~QtLoop() = default;

void QtLoop::post(Task task)
{
    _timers->post(std::move(task));
}

size_t QtLoop::processEvents()
{
    if (!_loop) return 0;
    _loop->processEvents();
    return 0;
}

Loop::TimerHandle QtLoop::addTimer(uint64_t ms, bool repeat, Task tick)
{
    return _timers->add(ms, repeat, std::move(tick));
}

bool QtLoop::removeTimer(TimerHandle handle)
{
    return _timers->remove(handle);
}

QtMainLoop::QtMainLoop(QCoreApplication* app, const std::string& name)
    : Loop(name)
    , _app(app ? app : QCoreApplication::instance())
    , _timers(std::make_unique<QtTimers>(this, _app))
{}

QtMainLoop::~QtMainLoop() = default;

void QtMainLoop::post(Task task)
{
    _timers->post(std::move(task));
}

size_t QtMainLoop::processEvents()
{
    if (!_app) return 0;
    QCoreApplication::processEvents();
    return 0;
}

int QtMainLoop::exec()
{
    if (!_app) return 0;
    if (_running.exchange(true)) return -1;
    const bool main_exec = this == loop::main();
    const int code = _app->exec();
    if (!main_exec) _running.store(false);
    return code;
}

void QtMainLoop::quit(int exit_code)
{
    if (this == loop::main()) {
        _exit_code.store(exit_code);
        if (_app) {
            QMetaObject::invokeMethod(_app, [exit_code] {
                QCoreApplication::exit(exit_code);
            }, Qt::QueuedConnection);
        }
    } else {
        Loop::quit(exit_code);
        QCoreApplication::exit(exit_code);
    }
}

bool QtMainLoop::stop()
{
    _timers->cancelAll();
    const bool active = _running.exchange(false);
    if (active) QCoreApplication::exit(_exit_code.load());
    return active;
}

Loop::TimerHandle QtMainLoop::addTimer(uint64_t ms, bool repeat, Task tick)
{
    return _timers->add(ms, repeat, std::move(tick));
}

bool QtMainLoop::removeTimer(TimerHandle handle)
{
    return _timers->remove(handle);
}

} // namespace ve::qt
