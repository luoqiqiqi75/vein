// ----------------------------------------------------------------------------
// bin_service.h — Binary TCP IPC server and client for the Data tree
// ----------------------------------------------------------------------------
// Copyright (c) 2023-present Thilo and VersatileEngine contributors.
// SPDX-License-Identifier: MIT
// See LICENSE file in the project root for full license information.
// ----------------------------------------------------------------------------

#pragma once

#include "ve/global.h"
#include "ve/core/var.h"

#include <cstdint>

namespace ve {

class Data;

namespace service {

// Wire frame: [flag:1][len:4 LE][bin::writeVar(payload)]; flag bits [7:6] = type.
namespace bin {

constexpr uint8_t FLAG_REQUEST   = 0x00;
constexpr uint8_t FLAG_RESPONSE  = 0x40;
constexpr uint8_t FLAG_NOTIFY    = 0x80;
constexpr uint8_t FLAG_ERROR     = 0xC0;
constexpr uint8_t FLAG_TYPE_MASK = 0xC0;

constexpr std::size_t FRAME_HEADER_SIZE = 5;

VE_API Bytes encodeFrame(uint8_t flag, const Var& payload);
VE_API bool  tryPopFrame(Bytes& buf, uint8_t& flag, Var& outVar);

} // namespace bin

class VE_API BinTcpServer
{
public:
    explicit BinTcpServer(const Data* config_d);
    ~BinTcpServer();

    bool start();
    void stop(bool wait = true);
    bool isRunning() const;
    int  connectionCount() const;
    uint16_t port() const;

private:
    VE_DECLARE_UNIQUE_PRIVATE
};

class VE_API BinTcpClient
{
public:
    BinTcpClient();
    ~BinTcpClient();

    BinTcpClient(const BinTcpClient&) = delete;
    BinTcpClient& operator=(const BinTcpClient&) = delete;

    bool connect(const std::string& host, uint16_t port);
    void disconnect();
    bool isConnected() const;

    bool call(Var request, Var& outResponse, int timeoutMs = 30000);

private:
    VE_DECLARE_UNIQUE_PRIVATE
};

} // namespace service
} // namespace ve
