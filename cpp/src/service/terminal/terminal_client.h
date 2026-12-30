// ----------------------------------------------------------------------------
// terminal_client.h — Local stdio and remote TCP REPL services
// ----------------------------------------------------------------------------
// Copyright (c) 2023-present Thilo and VersatileEngine contributors.
// SPDX-License-Identifier: MIT
// See LICENSE file in the project root for full license information.
// ----------------------------------------------------------------------------

#pragma once

#include "ve/global.h"

namespace ve {

class Data;

namespace service {

class TerminalStdioClient
{
public:
    explicit TerminalStdioClient(Data* root = nullptr, const Data* config = nullptr);
    ~TerminalStdioClient();

    // Run until quit, EOF or requestStop. Returns zero on success, -1 on I/O error.
    int  run();
    void requestStop();

private:
    VE_DECLARE_UNIQUE_PRIVATE
};

class TerminalTcpClient
{
public:
    explicit TerminalTcpClient(Data* node);
    ~TerminalTcpClient();

    // Connect to the remote terminal, forward local console input, and block
    // until disconnect / EOF / requestStop. Returns a process-style exit code.
    int  run();
    void requestStop();

private:
    VE_DECLARE_UNIQUE_PRIVATE
};

} // namespace service
} // namespace ve
