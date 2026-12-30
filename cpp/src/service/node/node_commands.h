// node_commands.h — node-protocol command family + envelope helpers
#pragma once

#include "../../util/session.h"

namespace ve {

class Data;
class Factory;
class Pipeline;
struct Result;

namespace service {

void registerNodeCommands(Factory& f);

using NodeReply = std::function<void(const Data&)>;
// Executes an already parsed envelope. Foreground requests stay serial on the
// caller's connection loop; async requests acknowledge and dispatch to VE loops.
VE_API Result executeNodeRequest(Pipeline pipe, const std::shared_ptr<Session>& session,
                                 NodeReply reply, bool push_async_result = true);

} // namespace service
} // namespace ve
