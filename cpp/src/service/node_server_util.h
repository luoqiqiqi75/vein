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

    void bindLoop() { if (session) session->event_loop = loop; }
    void waitAsync() { session->waitAsync(); }
};

template<typename SendMessageFn>
inline void processNodeJson(const std::shared_ptr<NodeConnection>& state,
                            SendMessageFn sendMsg,
                            const std::string& data,
                            const std::string& delimiter = {},
                            bool enable_reply = true)
{
    std::weak_ptr<NodeConnection> weak_state = state;
    auto make_reply = [&]() -> NodeReply {
        return [weak_state, sendMsg = std::move(sendMsg), delimiter](const Data& out) {
            sendIfConnected(weak_state, [&] {
                sendMsg(schema::fromData<schema::JsonS>(&out, schema::JsonS::compact()) + delimiter);
            });
        };
    };
    Pipeline pipe;
    if (!schema::toData<schema::JsonS>(pipe.contextData(), data)) {
        if (enable_reply) {
            Data error;
            error.set("code", int64_t(ERR_INVALID));
            error.set("message", "invalid JSON");
            make_reply()(error);
        }
        return;
    }
    const bool want_reply = enable_reply && pipe.contextData()->get("reply").toBool(true);
    executeNodeRequest(std::move(pipe), state->session, want_reply ? make_reply() : NodeReply{});
}

} // namespace service
} // namespace ve
