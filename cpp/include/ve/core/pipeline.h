// ----------------------------------------------------------------------------
// pipeline.h — Transient command/proc execution graph
// ----------------------------------------------------------------------------
// Copyright (c) 2023-present Thilo and VersatileEngine contributors.
// SPDX-License-Identifier: MIT
// See LICENSE file in the project root for full license information.
// ----------------------------------------------------------------------------

#pragma once

#include "command.h"

#include <functional>
#include <memory>

namespace ve {

// Copies share the same command queue, context and result.
class VE_API Pipeline
{
public:
    using Callback = std::function<void(Pipeline&)>;

    enum StateCode : int
    {
        CANCELED    =   0x10,
    };

    enum StateSignal : int
    {
        STARTED     =   0x10,
        FINISHED    =   0x20
    };

public:
    explicit Pipeline(const Data* ctx = nullptr);
    ~Pipeline();

    Data* contextData() const;
    Data* inputData() const;
    Data* outputData() const;
    const Data* errorData() const;  // output of the failed step, valid until the next run

    // A prebuilt Command keeps its input/output bindings. A factory entry defaults to the pipeline's.
    Command* add(Command command);
    Command* add(Data* entry, Data* in = nullptr, Data* out = nullptr);
    Command* addProc(Proc proc, Loop* loop = nullptr);

    // state control
    void cancel() const;

    template<StateSignal SS> void on(Object* observer, Callback cb, Loop* loop = nullptr)
    {
        object()->connect<SS>(observer, [self = *this, cb = std::move(cb)] {
            Pipeline pipe = self;
            cb(pipe);
        }, loop);
    }

    void onStarted(Object* observer, Callback cb, Loop* loop = nullptr);
    void onFinished(Object* observer, Callback cb, Loop* loop = nullptr);

    // exec
    void async() const;
    void sync(Loop* caller = nullptr) const;
    // The deadline applies to queueing on another loop. A running step completes before return.
    void sync(Loop* caller, int queueTimeoutMs) const;

    const Result& result() const;

protected:
    Object* object() const;

private:
    void resume(Loop* caller) const;
    VE_DECLARE_SHARED_PRIVATE
};

} // namespace ve
