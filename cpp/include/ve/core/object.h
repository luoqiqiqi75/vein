// ----------------------------------------------------------------------------
// object.h — ve::Object (signal/slot, thread-safe)
// ----------------------------------------------------------------------------
// Copyright (c) 2023-present Thilo and VersatileEngine contributors.
// SPDX-License-Identifier: MIT
// See LICENSE file in the project root for full license information.
// ----------------------------------------------------------------------------

#pragma once

#include <utility>

#include "base.h"
#include "var.h"
#include "loop.h"

namespace ve {

// Thread-safe signal/slot entity with per-connection Loop dispatch (nullptr = direct).
// Trigger args pack into Var (0 -> NONE, 1 -> Var, 2+ -> ListV); slots support
// partial-arg matching. Timers allocate ids >= TIMER_BASE and stop on ~Object().
struct VE_API Object : Entity
{
    // --- internal: Var → typed args dispatch (uses basic::FnTraits) ---
    //
    // Partial-arg matching:
    //   Slot may accept fewer parameters than trigger sends.
    //   - 0 args  → ignore data
    //   - 1 arg   → if data is a List (multi-arg trigger), unpack data[0];
    //                otherwise use data directly
    //   - N args   → unpack data[0]..data[N-1] from the List (extra args ignored)
    //
    template<typename Fn, typename... A, size_t... I>
    static void _call(const Fn& fn, const Var& v, std::tuple<A...>*, std::index_sequence<I...>) {
        if constexpr (sizeof...(A) == 0)
            fn();
        else if constexpr (sizeof...(A) == 1) {
            using T0 = std::tuple_element_t<0, std::tuple<A...>>;
            if (v.isList())
                fn(v[0].template as<T0>());
            else
                fn(v.template as<T0>());
        }
        else
            fn(v[I].template as<std::tuple_element_t<I, std::tuple<A...>>>()...);
    }

public:
    using SignalT = int64_t;
    using ActionT = std::function<void(const Var&)>;

    using MutexT = std::recursive_mutex;
    using LockT = std::lock_guard<MutexT>;

    explicit Object(const std::string& name = "");
    ~Object();

    MutexT& mutex() const;

    // Sender of the Object signal currently being delivered on this thread.
    // Null outside signal delivery.
    static Object* sender();

    enum ObjectFlag : int {
        SILENT = 0x01,  // suppress signal emission
    };

    bool isSilent() const { return flags::get(_flags, SILENT); }
    void silent(bool on) { flags::set(_flags, SILENT, on); }

    bool hasConnection(SignalT signal, const Object* observer = nullptr) const;
    template<SignalT S> bool hasConnection(Object* observer = nullptr) const { return hasConnection(S, observer); }

    // --- connect (compile-time signal) ---
    template<SignalT S> void connect(Object* observer, const ActionT& action, Loop* loop = nullptr)
    { connect(S, observer, action, loop); }

    // Typed connect (runtime signal): any callable → auto-wrap into ActionT
    //   connect(sig, obs, []() { ... })                   ignore data
    //   connect(sig, obs, [](int a) { ... })              single-arg unpack
    //   connect(sig, obs, [](int a, string b) { ... })    multi-arg unpack
    template<typename Fn,
        std::enable_if_t<!std::is_convertible_v<Fn, ActionT>, int> = 0>
    void connect(SignalT signal, Object* observer, Fn fn, Loop* loop = nullptr) {
        using Tuple = typename basic::FnTraits<std::decay_t<Fn>>::ArgsTuple;
        connect(signal, observer, [fn](const Var& data) {
            _call(fn, data, static_cast<Tuple*>(nullptr),
                  std::make_index_sequence<std::tuple_size_v<Tuple>>{});
        }, loop);
    }

    // Typed connect (compile-time signal): any callable → auto-wrap into ActionT
    //   connect<S>(obs, [](int a, string b) { ... })     multi-arg unpack
    //   connect<S>(obs, [](Data* p) { ... })              single-arg unpack
    //   connect<S>(obs, []() { ... })                     ignore data
    template<SignalT S, typename Fn,
        std::enable_if_t<!std::is_convertible_v<Fn, ActionT>, int> = 0>
    void connect(Object* observer, Fn fn, Loop* loop = nullptr) {
        using Tuple = typename basic::FnTraits<std::decay_t<Fn>>::ArgsTuple;
        connect(S, observer, [fn](const Var& data) {
            _call(fn, data, static_cast<Tuple*>(nullptr),
                  std::make_index_sequence<std::tuple_size_v<Tuple>>{});
        }, loop);
    }

    // --- trigger (compile-time signal, hasConnection check avoids Var construction) ---

    // 0-arg
    template<SignalT S> void trigger() {
        if (isSilent() || !hasConnection(S)) return;
        trigger(S);
    }

    // 1-arg (implicit Var conversion)
    template<SignalT S, typename Arg>
    void trigger(Arg&& arg) {
        if (isSilent() || !hasConnection(S)) return;
        trigger(S, Var(std::forward<Arg>(arg)));
    }

    // 2+ args → pack into Var list
    template<SignalT S, typename A1, typename A2, typename... Rest>
    void trigger(A1&& a1, A2&& a2, Rest&&... rest) {
        if (isSilent() || !hasConnection(S)) return;
        trigger(S, Var(Var::ListV{
            Var(std::forward<A1>(a1)),
            Var(std::forward<A2>(a2)),
            Var(std::forward<Rest>(rest))...
        }));
    }

    // --- once (single-shot connect, auto-disconnects after first trigger) ---

    template<SignalT S> void once(Object* observer, const ActionT& action, Loop* loop = nullptr)
    { once(S, observer, action, loop); }

    template<SignalT S, typename Fn,
        std::enable_if_t<!std::is_convertible_v<Fn, ActionT>, int> = 0>
    void once(Object* observer, Fn fn, Loop* loop = nullptr) {
        using Tuple = typename basic::FnTraits<std::decay_t<Fn>>::ArgsTuple;
        once(S, observer, [fn](const Var& data) {
            _call(fn, data, static_cast<Tuple*>(nullptr),
                  std::make_index_sequence<std::tuple_size_v<Tuple>>{});
        }, loop);
    }

    // --- disconnect ---
    void disconnect(SignalT signal, Object* observer);
    void disconnect(Object* observer);
    template<SignalT S> void disconnect(Object* observer) { disconnect(S, observer); }
    void disconnectAll(SignalT signal);   // drop every observer of one signal
    void disconnectAll();

    // --- timers (signal ids >= TIMER_BASE; 0 if loop has no scheduler) ---
    static constexpr SignalT TIMER_BASE = 0x1'0000'0000;

    SignalT startTimer(uint64_t ms, bool repeat = true, Loop* loop = nullptr);

    // Atomic startTimer: connects action before scheduling so short/single-shot
    // ticks on another Loop can never race ahead of connect().
    template<typename Fn,
        std::enable_if_t<!std::is_convertible_v<Fn, Loop*>
                      && !std::is_same_v<std::decay_t<Fn>, std::nullptr_t>, int> = 0>
    SignalT startTimer(uint64_t ms, bool repeat, Fn&& fn, Loop* loop = nullptr) {
        if constexpr (std::is_convertible_v<Fn, ActionT>) {
            return startTimerImpl(ms, repeat, ActionT(std::forward<Fn>(fn)), loop);
        } else {
            using Tuple = typename basic::FnTraits<std::decay_t<Fn>>::ArgsTuple;
            return startTimerImpl(ms, repeat, ActionT([fn = std::forward<Fn>(fn)](const Var& data) {
                _call(fn, data, static_cast<Tuple*>(nullptr),
                      std::make_index_sequence<std::tuple_size_v<Tuple>>{});
            }), loop);
        }
    }

    bool    killTimer(SignalT id);
    bool    hasTimer(SignalT id) const;
    void    killTimers();

protected:
    // Runtime-signal connect/trigger — prefer compile-time template versions above.
    // Protected so derived classes (e.g. Data::activate) can still use them directly.
    void connect(SignalT signal, const Object* observer, const ActionT& action, Loop* loop = nullptr);
    void once(SignalT signal, const Object* observer, const ActionT& action, Loop* loop = nullptr);
    void trigger(SignalT signal, const Var& data = {});

private:
    SignalT startTimerImpl(uint64_t ms, bool repeat, const ActionT& action, Loop* loop);
    VE_DECLARE_UNIQUE_PRIVATE
};

} // namespace ve
