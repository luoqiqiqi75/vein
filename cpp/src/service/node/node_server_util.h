// Per-peer execution and transport adapters for the native node protocol.
#pragma once

#include "node_commands.h"
#include "node_protocol.h"
#include "../../util/server_util.h"
#include "ve/core/pipeline.h"
#include "ve/core/schema.h"

namespace ve {
namespace service {

struct NodeConnection : ExecutionConnection
{
    std::shared_ptr<Session> session;

    void bindLoop() { if (session) session->event_loop = loop; }
    void waitAsync() { session->waitAsync(); }
};

inline std::vector<std::string> readOrigins(const Data* node)
{
    std::vector<std::string> out;
    const Data* origins = node ? node->find("config/origins") : nullptr;
    if (!origins) return out;
    for (const Data* item : origins->children()) {
        std::string s = item->getString();
        if (!s.empty()) out.push_back(std::move(s));
    }
    if (origins->empty()) {
        const Var& val = origins->get();
        if (val.isList()) {
            for (const Var& v : val.toList()) {
                std::string s = v.toString();
                if (!s.empty()) out.push_back(std::move(s));
            }
        } else if (val.isString()) {
            std::string s = val.toString();
            if (!s.empty()) out.push_back(std::move(s));
        }
    }
    return out;
}

template<typename SendMessageFn>
inline void processNodeMessage(const std::shared_ptr<NodeConnection>& state,
                               NodeProtocol protocol, SendMessageFn send,
                               const std::string& payload, bool enableReply = true)
{
    Pipeline pipe;
    const bool valid = protocol.decode(pipe.contextData(), payload);
    const bool wantReply = enableReply && (!valid || pipe.contextData()->get("reply").toBool(true));
    NodeReply reply;
    if (wantReply) {
        std::weak_ptr<NodeConnection> weak = state;
        reply = [weak, send = std::move(send), protocol](const Data& out) {
            sendIfConnected(weak, [&] { send(protocol.encode(out), out.get("code").toInt() < 0); });
        };
    }
    if (!valid) {
        if (reply) {
            Data error;
            error.set("code", int64_t(ERR_INVALID));
            error.set("message", protocol.binary() ? "invalid binary request" : "invalid JSON");
            reply(error);
        }
        return;
    }
    executeNodeRequest(std::move(pipe), state->session, std::move(reply));
}

} // namespace service
} // namespace ve
