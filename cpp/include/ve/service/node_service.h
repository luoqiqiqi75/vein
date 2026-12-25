// ----------------------------------------------------------------------------
// node_service.h — Node access servers (HTTP, WebSocket, TCP, UDP)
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

class VE_API NodeHttpServer
{
public:
    explicit NodeHttpServer(Data* node);
    ~NodeHttpServer();

    bool start();
    void stop(bool wait = true);

private:
    VE_DECLARE_UNIQUE_PRIVATE
};

class VE_API NodeWsServer
{
public:
    explicit NodeWsServer(Data* node);
    ~NodeWsServer();

    bool start();
    void stop(bool wait = true);

private:
    VE_DECLARE_UNIQUE_PRIVATE
};

class VE_API NodeTcpServer
{
public:
    explicit NodeTcpServer(Data* node);
    ~NodeTcpServer();

    bool start();
    void stop(bool wait = true);

private:
    VE_DECLARE_UNIQUE_PRIVATE
};

class VE_API NodeUdpServer
{
public:
    explicit NodeUdpServer(Data* node);
    ~NodeUdpServer();

    bool start();
    void stop(bool wait = true);

private:
    VE_DECLARE_UNIQUE_PRIVATE
};

} // namespace service
} // namespace ve
