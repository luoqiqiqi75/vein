// TCP listener for interactive and automation REPL sessions.
#pragma once

#include "ve/global.h"

namespace ve {

class Data;

namespace service {

class TerminalReplServer
{
public:
    explicit TerminalReplServer(Data* node);
    ~TerminalReplServer();

    bool start();
    void stop(bool wait = true);

private:
    VE_DECLARE_UNIQUE_PRIVATE
};

} // namespace service
} // namespace ve
