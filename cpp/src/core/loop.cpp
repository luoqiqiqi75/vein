#include "ve/core/loop.h"
#include "ve/core/log.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <exception>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <queue>
#include <thread>
#include <utility>
#include <vector>

namespace ve {

// ============================================================================
// Loop
// ============================================================================

Loop::Loop(const std::string& name)
    : Entity(name)
{}

Loop::~Loop() = default;

void Loop::post(Task task)
{
    if (task) task();
}

bool Loop::start() { return false; }
bool Loop::stop() { return false; }
bool Loop::isRunning() const { return _running.load(std::memory_order_acquire); }
size_t Loop::processEvents() { return 0; }

Loop::TimerHandle Loop::addTimer(uint64_t, bool, Task) { return 0; }
bool Loop::removeTimer(TimerHandle) { return false; }

int Loop::exec()
{
    if (_running.exchange(true, std::memory_order_acq_rel)) return -1;
    while (_running.load(std::memory_order_acquire)) {
        if (processEvents() == 0) std::this_thread::yield();
    }
    return _exit_code.load(std::memory_order_acquire);
}

void Loop::quit(int exit_code)
{
    _exit_code.store(exit_code, std::memory_order_release);
    _running.store(false, std::memory_order_release);
}

// ============================================================================
// Built-in pure C++17 task + timer scheduler
// ============================================================================

namespace {

static unsigned _pool_threads()
{
#ifdef VE_LOOP_POOL_THREADS
    static_assert(VE_LOOP_POOL_THREADS > 0, "VE_LOOP_POOL_THREADS must be positive");
    static_assert(VE_LOOP_POOL_THREADS <= std::numeric_limits<int>::max(),
                  "VE_LOOP_POOL_THREADS must fit within int range");
    return VE_LOOP_POOL_THREADS;
#else
    return std::max(1u, std::thread::hardware_concurrency()) * 2;
#endif
}

struct CurrentLoopScope
{
    Loop* previous;
    explicit CurrentLoopScope(Loop* current) : previous(loop::current())
    {
        loop::setCurrent(current);
    }
    ~CurrentLoopScope()
    {
        loop::setCurrent(previous);
    }
};

// Unified task queue + min-heap timer scheduler shared by MainLoop, EventLoop,
// and PoolLoop. No external networking or OS-specific event library required:
// worker threads block directly on condition_variable::wait / wait_until, so
// PoolLoop spawns exactly N threads with no extra timer thread.
//
// Timer guarantees:
//   - A repeating timer is popped before its tick runs and re-armed only after
//     the tick returns, so one timer never overlaps itself even on PoolLoop,
//     while independent timers still execute concurrently across workers.
//   - Slow ticks advance fixed-rate deadlines and skip missed slots rather
//     than bursting to catch up.
//   - User callbacks and captured objects are never invoked or destroyed while
//     holding the internal mutex, preventing re-entrant deadlocks (including
//     removeTimer() from inside a timer's own tick).
class LoopCore
{
public:
    using Clock  = std::chrono::steady_clock;
    using Handle = Loop::TimerHandle;

    static constexpr uint64_t MAX_TIMER_MS = 3153600000000ULL; // ~100 years

    struct TimerRec
    {
        Handle            handle    = 0;
        Task              tick;
        Clock::duration   interval{};
        Clock::time_point deadline{};
        bool              repeat    = true;
        bool              armed     = false;
        bool              cancelled = false;
    };
    using TimerRecPtr = std::shared_ptr<TimerRec>;

    struct HeapEntry
    {
        Clock::time_point deadline;
        uint64_t          order;
        TimerRecPtr       rec;

        bool operator>(const HeapEntry& o) const noexcept
        {
            if (deadline != o.deadline) return deadline > o.deadline;
            return order > o.order;
        }
    };

    struct WorkItem
    {
        Task        task;
        TimerRecPtr timer;
    };

    void post(Task task)
    {
        if (!task) return;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            tasks_.push_back(std::move(task));
        }
        cv_.notify_one();
    }

    Handle addTimer(uint64_t ms, bool repeat, Task tick)
    {
        if (!tick) return 0;
        const auto interval = std::chrono::milliseconds(std::min(ms, MAX_TIMER_MS));
        const auto deadline = Clock::now() + interval;

        Handle h = 0;
        bool notify = false;
        std::vector<TimerRecPtr> garbage;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            h = ++next_handle_;
            auto rec = std::make_shared<TimerRec>();
            rec->handle    = h;
            rec->tick      = std::move(tick);
            rec->interval  = interval;
            rec->deadline  = deadline;
            rec->repeat    = repeat;
            rec->armed     = true;
            rec->cancelled = false;
            timer_map_[h] = rec;

            pruneCancelledTopLocked(garbage);
            notify = !halted_ && (timers_.empty() || deadline < timers_.top().deadline);
            timers_.push(HeapEntry{deadline, ++next_order_, std::move(rec)});
        }
        if (notify) cv_.notify_one();
        return h;
    }

    bool removeTimer(Handle h)
    {
        TimerRecPtr removed;
        std::vector<TimerRecPtr> garbage;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            auto it = timer_map_.find(h);
            if (it == timer_map_.end()) return false;
            removed = std::move(it->second);
            timer_map_.erase(it);
            removed->cancelled = true;
            removed->armed     = false;
            maybeCompactTimersLocked(garbage);
        }
        return true;
    }

    void clearTimers()
    {
        std::vector<TimerRecPtr> dead;
        TimerHeap old_heap;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            dead.reserve(timer_map_.size());
            for (auto& kv : timer_map_) {
                kv.second->cancelled = true;
                kv.second->armed     = false;
                dead.push_back(std::move(kv.second));
            }
            timer_map_.clear();
            old_heap.swap(timers_);
        }
        // dead and old_heap destroyed outside lock
    }

    void halt()
    {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            halted_ = true;
        }
        cv_.notify_all();
    }

    void restart()
    {
        std::lock_guard<std::mutex> lk(mtx_);
        halted_ = false;
    }

    bool popOne(WorkItem& out, bool block, bool& prefer_timer, const uint64_t* max_timer_order = nullptr)
    {
        out.task  = nullptr;
        out.timer.reset();

        std::vector<TimerRecPtr> garbage;
        std::unique_lock<std::mutex> lk(mtx_);
        for (;;) {
            if (halted_) return false;

            pruneCancelledTopLocked(garbage);

            const bool has_task = !tasks_.empty();
            bool has_due_timer = false;
            if (!timers_.empty()) {
                const auto& top = timers_.top();
                if ((!max_timer_order || top.order <= *max_timer_order)
                    && top.deadline <= Clock::now()) {
                    has_due_timer = true;
                }
            }

            if (has_task && (!has_due_timer || !prefer_timer)) {
                out.task = std::move(tasks_.front());
                tasks_.pop_front();
                prefer_timer = true;
                const bool has_timers = !timers_.empty();
                lk.unlock();
                if (has_timers) cv_.notify_one();
                return true;
            }

            if (has_due_timer) {
                auto entry = std::move(const_cast<HeapEntry&>(timers_.top()));
                timers_.pop();
                out.timer = std::move(entry.rec);
                out.timer->armed = false;
                if (!out.timer->repeat) {
                    // Forget before firing so removeTimer() is honest inside a single-shot tick.
                    timer_map_.erase(out.timer->handle);
                }
                prefer_timer = false;
                pruneCancelledTopLocked(garbage);
                const bool more_timers = !timers_.empty();
                lk.unlock();
                if (more_timers) cv_.notify_one();
                return true;
            }

            if (!block) return false;

            // Free any cancelled timer captures outside the lock before sleeping.
            if (!garbage.empty()) {
                lk.unlock();
                garbage.clear();
                lk.lock();
                continue;
            }

            if (timers_.empty()) {
                cv_.wait(lk);
            } else {
                const auto next_deadline = timers_.top().deadline;
                cv_.wait_until(lk, next_deadline);
            }
        }
    }

    void runItem(WorkItem& item, const char* tag)
    {
        if (item.task) {
            Task task = std::move(item.task);
            try {
                task();
            } catch (const std::exception& e) {
                veLogE << tag << " handler threw:" << e.what();
            } catch (...) {
                veLogE << tag << " handler threw";
            }
            return;
        }

        if (item.timer) {
            TimerRecPtr rec = std::move(item.timer);
            try {
                rec->tick();
            } catch (const std::exception& e) {
                veLogE << "timer tick threw:" << e.what();
            } catch (...) {
                veLogE << "timer tick threw";
            }

            if (rec->repeat) {
                bool notify = false;
                std::vector<TimerRecPtr> garbage;
                {
                    std::lock_guard<std::mutex> lk(mtx_);
                    if (!rec->cancelled) {
                        const auto now = Clock::now();
                        rec->deadline += rec->interval;
                        // A tick slower than the interval must not burst to catch up.
                        if (rec->deadline <= now) rec->deadline = now + rec->interval;
                        rec->armed = true;
                        pruneCancelledTopLocked(garbage);
                        notify = !halted_ && (timers_.empty() || rec->deadline < timers_.top().deadline);
                        timers_.push(HeapEntry{rec->deadline, ++next_order_, rec});
                    }
                }
                if (notify) cv_.notify_one();
            }
        }
    }

    void run(const char* tag)
    {
        bool prefer_timer = false;
        WorkItem item;
        while (popOne(item, /*block=*/true, prefer_timer)) {
            runItem(item, tag);
        }
    }

    size_t poll(const char* tag)
    {
        uint64_t max_timer_order = 0;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (halted_) return 0;
            max_timer_order = next_order_;
        }

        size_t count = 0;
        bool prefer_timer = false;
        WorkItem item;
        while (popOne(item, /*block=*/false, prefer_timer, &max_timer_order)) {
            runItem(item, tag);
            ++count;
        }
        return count;
    }

private:
    using TimerHeap = std::priority_queue<HeapEntry, std::vector<HeapEntry>, std::greater<HeapEntry>>;

    void pruneCancelledTopLocked(std::vector<TimerRecPtr>& garbage)
    {
        while (!timers_.empty()) {
            const auto& top = timers_.top();
            if (top.rec && !top.rec->cancelled && top.rec->armed) break;
            auto entry = std::move(const_cast<HeapEntry&>(timers_.top()));
            timers_.pop();
            if (entry.rec) garbage.push_back(std::move(entry.rec));
        }
    }

    void maybeCompactTimersLocked(std::vector<TimerRecPtr>& garbage)
    {
        if (timers_.size() <= timer_map_.size() * 2 + 64) return;
        std::vector<HeapEntry> kept;
        kept.reserve(timer_map_.size());
        while (!timers_.empty()) {
            auto entry = std::move(const_cast<HeapEntry&>(timers_.top()));
            timers_.pop();
            if (entry.rec && !entry.rec->cancelled && entry.rec->armed) {
                kept.push_back(std::move(entry));
            } else if (entry.rec) {
                garbage.push_back(std::move(entry.rec));
            }
        }
        timers_ = TimerHeap(std::greater<HeapEntry>{}, std::move(kept));
    }

    std::mutex                        mtx_;
    std::condition_variable           cv_;
    std::deque<Task>                  tasks_;
    TimerHeap                         timers_;
    UnorderedHashMap<Handle, TimerRecPtr> timer_map_;
    uint64_t                          next_handle_ = 0;
    uint64_t                          next_order_  = 0;
    bool                              halted_      = false;
};

class MainLoop : public Loop
{
    LoopCore          core_;
    std::atomic<bool> exec_exit_{false};

public:
    MainLoop() : Loop("main") {}
    ~MainLoop() override { stop(); }

    void post(Task task) override
    {
        core_.post(std::move(task));
    }

    int exec() override
    {
        if (_running.exchange(true, std::memory_order_acq_rel)) return -1;
        exec_exit_.store(false, std::memory_order_release);
        core_.restart();
        CurrentLoopScope scope(this);

        bool prefer_timer = false;
        LoopCore::WorkItem item;
        while (!exec_exit_.load(std::memory_order_acquire) && isRunning()) {
            if (!core_.popOne(item, /*block=*/true, prefer_timer)) break;
            core_.runItem(item, "MainLoop");
        }
        return _exit_code.load(std::memory_order_acquire);
    }

    void quit(int exit_code = 0) override
    {
        post([this, exit_code] {
            _exit_code.store(exit_code, std::memory_order_release);
            exec_exit_.store(true, std::memory_order_release);
        });
    }

    bool stop() override
    {
        if (!_running.exchange(false, std::memory_order_acq_rel)) return false;
        core_.clearTimers();
        core_.halt();
        return true;
    }

    size_t processEvents() override
    {
        CurrentLoopScope scope(this);
        return core_.poll("MainLoop");
    }

    TimerHandle addTimer(uint64_t ms, bool repeat, Task tick) override
    {
        return core_.addTimer(ms, repeat, std::move(tick));
    }

    bool removeTimer(TimerHandle handle) override { return core_.removeTimer(handle); }
};

} // namespace

// ============================================================================
// EventLoop
// ============================================================================

struct EventLoop::Private
{
    LoopCore    core;
    std::mutex  lifecycle_mtx;
    std::thread worker;

    void run(EventLoop* self)
    {
        CurrentLoopScope scope(self);
        core.run("EventLoop");
        self->_running.store(false, std::memory_order_release);
    }
};

EventLoop::EventLoop(const std::string& name) : Loop(name), _p(std::make_unique<Private>())
{}

EventLoop::~EventLoop()
{
    stop();
}

void EventLoop::post(Task task)
{
    _p->core.post(std::move(task));
}

bool EventLoop::start()
{
    std::lock_guard<std::mutex> lk(_p->lifecycle_mtx);
    if (_running.exchange(true, std::memory_order_acq_rel)) {
        veLogE << "EventLoop::start: loop is already running";
        return false;
    }
    if (_p->worker.joinable()) {
        _running.store(false, std::memory_order_release);
        veLogE << "EventLoop::start: previous worker requires stop()";
        return false;
    }

    _p->core.restart();
    _p->worker = std::thread([this] { _p->run(this); });
    return true;
}

bool EventLoop::stop()
{
    std::thread to_join;
    {
        std::lock_guard<std::mutex> lk(_p->lifecycle_mtx);
        const bool was_running = _running.exchange(false, std::memory_order_acq_rel);
        const bool had_worker  = _p->worker.joinable();
        if (!was_running && !had_worker) return false;
        _p->core.clearTimers();   // timers do not outlive the scheduler
        _p->core.halt();
        if (had_worker && _p->worker.get_id() != std::this_thread::get_id()) {
            to_join = std::move(_p->worker);
        }
    }
    if (to_join.joinable()) to_join.join();
    return true;
}

Loop::TimerHandle EventLoop::addTimer(uint64_t ms, bool repeat, Task tick)
{
    return _p->core.addTimer(ms, repeat, std::move(tick));
}

bool EventLoop::removeTimer(TimerHandle handle) { return _p->core.removeTimer(handle); }

size_t EventLoop::processEvents()
{
    CurrentLoopScope scope(this);
    return _p->core.poll("EventLoop");
}

int EventLoop::exec()
{
    {
        std::lock_guard<std::mutex> lk(_p->lifecycle_mtx);
        if (_running.exchange(true, std::memory_order_acq_rel)) {
            veLogE << "EventLoop::exec: loop is already running";
            return -1;
        }
        if (_p->worker.joinable()) {
            _running.store(false, std::memory_order_release);
            veLogE << "EventLoop::exec: previous worker requires stop()";
            return -1;
        }
        _p->core.restart();
    }
    _p->run(this);
    return _exit_code.load(std::memory_order_acquire);
}

void EventLoop::quit(int exit_code)
{
    Loop::quit(exit_code);
    _p->core.halt();
}

// ============================================================================
// PoolLoop
// ============================================================================

struct PoolLoop::Private
{
    LoopCore                 core;
    std::vector<std::thread> workers;
    unsigned                 threads;
    std::mutex               mtx;

    explicit Private(unsigned n)
        : threads(n ? n : _pool_threads())
    {}
};

PoolLoop::PoolLoop(const std::string& name, unsigned threads)
    : Loop(name), _p(std::make_unique<Private>(threads))
{}

PoolLoop::~PoolLoop()
{
    stop();
}

void PoolLoop::post(Task task)
{
    _p->core.post(std::move(task));
}

bool PoolLoop::start()
{
    std::lock_guard<std::mutex> lk(_p->mtx);
    if (_running.exchange(true, std::memory_order_acq_rel)) return false;

    _p->core.restart();
    _p->workers.reserve(_p->threads);
    for (unsigned i = 0; i < _p->threads; ++i) {
        _p->workers.emplace_back([st = _p.get(), self = this] {
            CurrentLoopScope scope(self);
            st->core.run("PoolLoop");
        });
    }
    return true;
}

bool PoolLoop::stop()
{
    std::vector<std::thread> to_join;
    {
        std::lock_guard<std::mutex> lk(_p->mtx);
        const bool was_running = _running.exchange(false, std::memory_order_acq_rel);
        if (!was_running && _p->workers.empty()) return false;
        _p->core.clearTimers();
        _p->core.halt();
        const auto self_id = std::this_thread::get_id();
        std::vector<std::thread> kept;
        for (auto& w : _p->workers) {
            if (w.joinable() && w.get_id() == self_id) kept.push_back(std::move(w));
            else if (w.joinable()) to_join.push_back(std::move(w));
        }
        _p->workers = std::move(kept);
    }
    for (auto& w : to_join) {
        if (w.joinable()) w.join();
    }
    return true;
}

Loop::TimerHandle PoolLoop::addTimer(uint64_t ms, bool repeat, Task tick)
{
    return _p->core.addTimer(ms, repeat, std::move(tick));
}

bool PoolLoop::removeTimer(TimerHandle handle) { return _p->core.removeTimer(handle); }

size_t PoolLoop::processEvents()
{
    CurrentLoopScope scope(this);
    return _p->core.poll("PoolLoop");
}

// ============================================================================
// Built-in core loop singletons
// ============================================================================

namespace {

struct CoreLoops
{
    MainLoop default_main;
    PoolLoop default_pool{"pool"};
    Loop* main = nullptr;
    Loop* pool = nullptr;
};

CoreLoops& coreLoops()
{
    static CoreLoops s;
    return s;
}

thread_local Loop* t_currentLoop = nullptr;

} // namespace

Loop* loop::main()
{
    auto& loops = coreLoops();
    return loops.main ? loops.main : &loops.default_main;
}

Loop* loop::pool()
{
    auto& loops = coreLoops();
    if (loops.pool) return loops.pool;
    if (!loops.default_pool.isRunning()) loops.default_pool.start();
    return &loops.default_pool;
}

void loop::stopDefaultPool()
{
    coreLoops().default_pool.stop();
}

void loop::setMain(Loop* loop)
{
    coreLoops().main = loop;
}

void loop::setPool(Loop* loop)
{
    coreLoops().pool = loop;
}

Loop* loop::current() { return t_currentLoop; }
void  loop::setCurrent(Loop* loop) { t_currentLoop = loop; }

} // namespace ve
