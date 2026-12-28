#include "ve/qt/qt_entry.h"
#include "ve/qt/qt_loop.h"

#include "ve/entry.h"
#include "ve/core/log.h"
#include "ve/core/module.h"
#include "ve/core/data.h"

#include <QAbstractButton>
#include <QApplication>
#include <QCoreApplication>
#include <QDir>
#include <QEventLoop>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QMetaObject>
#include <QMouseEvent>
#include <QThread>
#include <QTimer>
#include <QTimerEvent>
#include <QWidget>
#include <QtGlobal>

#include <atomic>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace ve::qt {

namespace {

Data* qtConfigNode()
{
    Data* r = data::root();
    if (!r) {
        return nullptr;
    }
    if (Data* cfg = r->find("ve/qt/config")) {
        return cfg;
    }
    return r->find("ve/entry/modules/ve/qt/config");
}

class QtOperationRecorder : public QObject
{
    bool event_lock_ = false;

public:
    explicit QtOperationRecorder(QObject* parent = nullptr) : QObject(parent) {}

protected:
    bool eventFilter(QObject* o, QEvent* e) override
    {
        auto lock_f = [this] {
            if (event_lock_) {
                return false;
            }
            event_lock_ = true;
            QTimer::singleShot(0, this, [this] { event_lock_ = false; });
            return true;
        };
        switch (e->type()) {
            case QEvent::MouseButtonPress:
            case QEvent::MouseButtonDblClick:
                if (qobject_cast<QWidget*>(o) && lock_f()) {
                    if (auto ab = qobject_cast<QAbstractButton*>(o)) {
                        if (ab->text().isEmpty()) {
                            qInfo() << "<rescue.record> [BTN]" << dynamic_cast<QMouseEvent*>(e) << o;
                        } else {
                            qInfo().nospace() << "<rescue.record> [BTN " << ab->text() << "] "
                                              << dynamic_cast<QMouseEvent*>(e) << " " << o;
                        }
                    } else {
                        qInfo() << "<rescue.record>" << dynamic_cast<QMouseEvent*>(e) << o;
                    }
                }
                break;
            case QEvent::KeyPress:
                if (qobject_cast<QWidget*>(o) && lock_f()) {
                    qInfo() << "<rescue.record>" << dynamic_cast<QKeyEvent*>(e) << o;
                }
                break;
            default: break;
        }
        return false;
    }
};

static bool installQtMessageHandlerIfNeeded(Data* cfg, QtMessageHandler& prev_out)
{
    bool on = true;
    if (cfg) {
        if (Data* n = cfg->find("log/install_qt_message_handler")) {
            on = n->getBool(true);
        }
    }
    if (!on) {
        return false;
    }

    prev_out = qInstallMessageHandler([](QtMsgType type, const QMessageLogContext&, const QString& msg) {
        auto* app = QCoreApplication::instance();
        QString thread_info = (app && QThread::currentThread() == app->thread())
            ? QStringLiteral("M")
            : QString::number(reinterpret_cast<unsigned long long>(QThread::currentThreadId()) & 0xffffffff, 16);
        const std::string text = msg.toStdString();
        switch (type) {
            case QtDebugMsg:
                veLogD << thread_info.toStdString() << ") " << text;
                break;
            case QtInfoMsg:
                veLogI << thread_info.toStdString() << ") " << text;
                break;
            case QtWarningMsg:
                veLogW << thread_info.toStdString() << ") " << text;
                break;
            case QtCriticalMsg:
                veLogE << thread_info.toStdString() << ") " << text;
                break;
            case QtFatalMsg:
                veLogS << thread_info.toStdString() << ") " << text;
                break;
        }
    });
    return true;
}

} // namespace

void applyEarlySettings()
{
    Data* cfg = qtConfigNode();

    bool share_gl = true;
    bool use_96 = QCoreApplication::testAttribute(Qt::AA_Use96Dpi);
    if (cfg) {
        if (Data* n = cfg->find("attr/ShareOpenGLContexts")) {
            share_gl = n->getBool(true);
        }
        if (Data* n = cfg->find("attr/Use96Dpi")) {
            use_96 = n->getBool(QCoreApplication::testAttribute(Qt::AA_Use96Dpi));
        }
    }
    QCoreApplication::setAttribute(Qt::AA_ShareOpenGLContexts, share_gl);
    QCoreApplication::setAttribute(Qt::AA_Use96Dpi, use_96);

    if (!cfg) {
        return;
    }

    if (Data* env = cfg->find("env")) {
        for (Data* ch : *env) {
            const std::string& k = ch->name();
            if (k.empty()) {
                continue;
            }
            std::string v = ch->getString("");
            qputenv(k.c_str(), QByteArray(v.data(), int(v.size())));
        }
    }

    if (Data* prep_root = cfg->find("path/prepend")) {
#if defined(Q_OS_WIN)
        const char* env_key = "PATH";
        const char sep = ';';
#elif defined(Q_OS_MACOS)
        const char* env_key = "DYLD_LIBRARY_PATH";
        const char sep = ':';
#else
        const char* env_key = "LD_LIBRARY_PATH";
        const char sep = ':';
#endif
        QString existing = QString::fromLocal8Bit(qgetenv(env_key));
        QString current_dir = QDir().absolutePath();
        QString prefix;
        for (Data* path_d : *prep_root) {
            QString env_path = QString::fromStdString(path_d->getString(""));
            if (env_path.isEmpty()) {
                continue;
            }
            if (env_path == QLatin1String(".")) {
                env_path = current_dir;
            } else if (env_path.startsWith(QLatin1String("./")) || env_path.startsWith(QLatin1String(".\\"))) {
                env_path.replace(0, 1, current_dir);
            }
            env_path.replace('/', QDir::separator());
            if (!prefix.isEmpty()) {
                prefix.append(sep);
            }
            prefix.append(env_path);
        }
        if (!prefix.isEmpty()) {
            QString full = existing.isEmpty() ? prefix : (prefix + sep + existing);
            qputenv(env_key, full.toLocal8Bit());
        }
    }
}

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
        : owner_(owner), state_(state)
    {}

    void arm(const QtTimerRecPtr& rec)
    {
        if (rec->dead()) return;   // removed while this arm sat in the queue
        rec->qt_id = startTimer(rec->interval, Qt::PreciseTimer);
        if (rec->qt_id) {
            by_qt_[rec->qt_id] = rec;
        } else {
            rec->cancel();
            if (auto state = state_.lock()) state->retire(rec);
        }
    }

    void runTask(Task& task)
    {
        // Keep QtTimerState pinned for the duration of the check; if QtTimers
        // has already been torn down, owner_ is gone and the queued task drops.
        if (state_.expired()) return;
        Loop* prev = loop::current();
        loop::setCurrent(owner_);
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
        by_qt_.erase(rec->qt_id);
        rec->qt_id = 0;
    }

protected:
    void timerEvent(QTimerEvent* event) override
    {
        auto it = by_qt_.find(event->timerId());
        if (it == by_qt_.end()) {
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
            if (auto state = state_.lock()) state->retire(rec);
        }

        Loop* prev = loop::current();
        loop::setCurrent(owner_);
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
    Loop* owner_ = nullptr;
    std::weak_ptr<QtTimerState> state_;
    std::unordered_map<int, QtTimerRecPtr> by_qt_;
};

class QtTimers
{
public:
    using TimerHandle = Loop::TimerHandle;

    QtTimers(Loop* owner, QObject* context)
    {
        if (!context) return;
        host_ = new QtTimerHost(owner, state_);   // parentless, so it can be moved
        host_->moveToThread(context->thread());
    }

    ~QtTimers()
    {
        // Cancel first so queued arms and later timer events become no-ops. The
        // host stops its native timers as it dies; cross-thread QObject
        // destruction is deferred to its owning event loop.
        state_->cancelAll();
        state_.reset();
        if (!host_) return;
        if (host_->thread() == QThread::currentThread()) delete host_;
        else host_->deleteLater();
        host_ = nullptr;
    }

    TimerHandle add(uint64_t ms, bool repeat, Task tick)
    {
        if (!tick || !host_) return 0;

        auto rec = std::make_shared<QtTimerRec>();
        rec->tick     = std::move(tick);
        rec->handle   = ++seq_;
        constexpr uint64_t kMaxInt = static_cast<uint64_t>(std::numeric_limits<int>::max());
        rec->interval = static_cast<int>(ms > kMaxInt ? kMaxInt : ms);
        rec->repeat   = repeat;

        state_->add(rec);

        QMetaObject::invokeMethod(host_, [host = host_, rec] { host->arm(rec); },
                                  Qt::QueuedConnection);
        return rec->handle;
    }

    bool remove(TimerHandle h)
    {
        QtTimerRecPtr rec = state_->take(h);
        if (!rec) return false;
        if (rec->dead()) return false;   // a single shot already retired it
        kill(rec);
        return true;
    }

    void post(Task task)
    {
        if (!task || !host_) return;
        QMetaObject::invokeMethod(host_, [host = host_, task = std::move(task)]() mutable {
            host->runTask(task);
        }, Qt::QueuedConnection);
    }

    void cancelAll()
    {
        state_->cancelAll();
    }

private:
    void kill(const QtTimerRecPtr& rec)
    {
        rec->cancel();
        if (!host_) return;
        QMetaObject::invokeMethod(host_, [host = host_, rec] { host->stop(rec); },
                                  Qt::QueuedConnection);
    }

    QtTimerHost* host_ = nullptr;
    QtTimerStatePtr state_ = std::make_shared<QtTimerState>();
    std::atomic<TimerHandle> seq_{0};
};

QtLoop::QtLoop(QEventLoop* loop, const std::string& name)
    : Loop(name)
    , loop_(loop)
    , timers_(std::make_unique<QtTimers>(this, loop))
{}

QtLoop::~QtLoop() = default;

void QtLoop::post(Task task)
{
    timers_->post(std::move(task));
}

size_t QtLoop::processEvents()
{
    if (!loop_) return 0;
    loop_->processEvents();
    return 0;
}

Loop::TimerHandle QtLoop::addTimer(uint64_t ms, bool repeat, Task tick)
{
    return timers_->add(ms, repeat, std::move(tick));
}

bool QtLoop::removeTimer(TimerHandle handle)
{
    return timers_->remove(handle);
}

QtMainLoop::QtMainLoop(QCoreApplication* app, const std::string& name)
    : Loop(name)
    , app_(app ? app : QCoreApplication::instance())
    , timers_(std::make_unique<QtTimers>(this, app_))
{}

QtMainLoop::~QtMainLoop() = default;

void QtMainLoop::post(Task task)
{
    timers_->post(std::move(task));
}

size_t QtMainLoop::processEvents()
{
    if (!app_) return 0;
    QCoreApplication::processEvents();
    return 0;
}

int QtMainLoop::exec()
{
    if (!app_) return 0;
    if (_running.exchange(true)) return -1;
    const bool main_exec = this == loop::main();
    const int code = app_->exec();
    if (!main_exec) _running.store(false);
    return code;
}

void QtMainLoop::quit(int exit_code)
{
    if (this == loop::main()) {
        _exit_code.store(exit_code);
        if (app_) {
            QMetaObject::invokeMethod(app_, [exit_code] {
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
    timers_->cancelAll();
    const bool active = _running.exchange(false);
    if (active) QCoreApplication::exit(_exit_code.load());
    return active;
}

Loop::TimerHandle QtMainLoop::addTimer(uint64_t ms, bool repeat, Task tick)
{
    return timers_->add(ms, repeat, std::move(tick));
}

bool QtMainLoop::removeTimer(TimerHandle handle)
{
    return timers_->remove(handle);
}

class QtModule : public Module
{
    QCoreApplication* app_ = nullptr;
    QtMainLoop* main_loop_ = nullptr;
    Loop* previous_main_loop_ = nullptr;
    bool owns_app_ = false;
    bool installed_msg_handler_ = false;
    QtMessageHandler prev_msg_handler_ = nullptr;
    std::unique_ptr<QtOperationRecorder> recorder_;
    // Qt keeps a reference to the argument count for the life of the app.
    std::pair<int, char**> args_{};

    void cleanup()
    {
        if (recorder_) {
            if (app_) app_->removeEventFilter(recorder_.get());
            recorder_.reset();
        }
        if (installed_msg_handler_) {
            qInstallMessageHandler(prev_msg_handler_);
            installed_msg_handler_ = false;
            prev_msg_handler_ = nullptr;
        }
        if (main_loop_) {
            loop::setMain(previous_main_loop_);
            if (loop::current() == main_loop_) loop::setCurrent(previous_main_loop_);
            delete main_loop_;
            main_loop_ = nullptr;
        }
        if (owns_app_) {
            delete app_;
            owns_app_ = false;
        }
        app_ = nullptr;
    }

public:
    QtModule() = default;

    ~QtModule() override
    {
        cleanup();
    }

protected:
    void init() override
    {
        Data* cfg = data()->find("config");

        std::string app_type = "gui";
        if (cfg) {
            if (Data* atn = cfg->find("app_type")) {
                app_type = atn->getString("gui");
            }
        }

        applyEarlySettings();

        if (QCoreApplication::instance()) {
            app_ = QCoreApplication::instance();
        } else {
            args_ = entry::args();
            if (app_type == "widgets") {
                app_ = new QApplication(args_.first, args_.second);
            } else {
                app_ = new QGuiApplication(args_.first, args_.second);
            }
            owns_app_ = true;
        }

        main_loop_ = new QtMainLoop(app_);
        previous_main_loop_ = loop::main();
        loop::setMain(main_loop_);
    }

    void prepare() override
    {
        Data* cfg = data()->find("config");

        if (!installed_msg_handler_) {
            installed_msg_handler_ = installQtMessageHandlerIfNeeded(cfg, prev_msg_handler_);
        }

        if (cfg && app_ && !recorder_) {
            if (Data* n = cfg->find("rescue/record_ui_events")) {
                if (n->getBool(false)) {
                    recorder_ = std::make_unique<QtOperationRecorder>();
                    app_->installEventFilter(recorder_.get());
                }
            }
        }
    }

    void deinit() override
    {
        cleanup();
    }
};

} // namespace ve::qt

VE_REGISTER_PRIORITY_MODULE(ve.qt, ve::qt::QtModule, 5, 1)
