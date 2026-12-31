// ----------------------------------------------------------------------------
// loop.h — Qt Loop implementations and QCoreApplication early setup
// ----------------------------------------------------------------------------
#pragma once

#include "ve/core/loop.h"
#include "ve/qt/global.h"

class QCoreApplication;
class QEventLoop;

namespace ve {
class Data;
} // namespace ve

namespace ve::qt {

/// Reads `cfg` if supplied, else `ve/qt/config` (never `ve/entry`), and applies
/// Qt application attributes (before QCoreApplication exists), environment
/// variables, and deduplicated PATH-style prepends.
VE_QT_API void setupQCoreApplication(const Data* cfg = nullptr);

// QObject timerEvent scheduler shared by both Qt loops (defined in qt_loop.cpp).
class QtTimers;

class VE_QT_API QtLoop : public Loop
{
public:
    explicit QtLoop(QEventLoop* loop = nullptr, const std::string& name = "qt");
    ~QtLoop() override;

    void   post(Task task) override;
    size_t processEvents() override;

    TimerHandle addTimer(uint64_t ms, bool repeat, Task tick) override;
    bool        removeTimer(TimerHandle handle) override;

private:
    QEventLoop* _loop = nullptr;
    std::unique_ptr<QtTimers> _timers;
};

class VE_QT_API QtMainLoop : public Loop
{
public:
    explicit QtMainLoop(QCoreApplication* app = nullptr, const std::string& name = "qt.main");
    ~QtMainLoop() override;

    void   post(Task task) override;
    size_t processEvents() override;

    int    exec() override;   // native QCoreApplication::exec()
    void   quit(int exit_code = 0) override;
    bool   stop() override;

    TimerHandle addTimer(uint64_t ms, bool repeat, Task tick) override;
    bool        removeTimer(TimerHandle handle) override;

private:
    QCoreApplication* _app = nullptr;
    std::unique_ptr<QtTimers> _timers;
};

} // namespace ve::qt
