// Per-peer execution and transport adapters for the native node protocol.
#pragma once

#include "node_commands.h"
#include "server_util.h"
#include "ve/core/pipeline.h"
#include "ve/core/schema.h"

namespace ve {
namespace service {

struct NodeConnection : ExecutionConnection
{
    std::shared_ptr<Session> session;
    std::string recvBuf;
    Bytes binBuf;

    void bindLoop() { if (session) session->event_loop = loop.get(); }
    void waitAsync() { session->waitAsync(); }
};

template<typename SendMessageFn>
inline void processNodeJson(const std::shared_ptr<NodeConnection>& state,
                            SendMessageFn sendMsg,
                            const std::string& data,
                            const std::string& delimiter = {})
{
    std::weak_ptr<NodeConnection> weak_state = state;
    auto reply = [weak_state, sendMsg = std::move(sendMsg), delimiter](const Data& out) {
        sendIfConnected(weak_state, [&] {
            sendMsg(schema::fromData<schema::JsonS>(&out, schema::JsonS::compact()) + delimiter);
        });
    };
    Pipeline pipe;
    if (!schema::toData<schema::JsonS>(pipe.contextData(), data)) {
        Data error;
        error.set("code", int64_t(ERR_INVALID));
        error.set("message", "invalid JSON");
        reply(error);
        return;
    }
    executeNodeRequest(std::move(pipe), state->session, std::move(reply));
}

} // namespace service
} // namespace ve
