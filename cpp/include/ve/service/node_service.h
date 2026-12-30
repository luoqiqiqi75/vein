// ----------------------------------------------------------------------------
// node_service.h — Node access over HTTP, WebSocket, TCP and UDP
// ----------------------------------------------------------------------------
// Copyright (c) 2023-present Thilo and VersatileEngine contributors.
// SPDX-License-Identifier: MIT
// See LICENSE file in the project root for full license information.
// ----------------------------------------------------------------------------

#pragma once

#include "ve/core/command.h"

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

// MessagePack TCP frames use a flag byte, a little-endian 32-bit length and one value.
// Flag bits [7:6] select the message type.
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

class VE_API BinTcpClient
{
public:
    using Callback = std::function<void(const Var&)>;

    BinTcpClient();
    // The optional endpoint owns the settings and runtime state of this connection.
    explicit BinTcpClient(Data* endpoint);
    ~BinTcpClient();

    BinTcpClient(const BinTcpClient&) = delete;
    BinTcpClient& operator=(const BinTcpClient&) = delete;

    bool connect(const std::string& host, uint16_t port);
    void disconnect();
    bool isConnected() const;

    // Handler for incoming FLAG_NOTIFY push frames (dispatched on loop if set).
    void onNotify(Callback cb, Loop* loop = nullptr);

    // Synchronous RPC (thread-safe; supports concurrent in-flight requests routed by `id`).
    // Returns false without sending on this client's IO thread. Use callAsync there.
    bool call(Var request, Var& outResponse, int timeoutMs = 30000);

    // Non-blocking async RPC: routes reply by `id` and dispatches cb on loop (or IO thread if null).
    // On timeout or disconnect, invokes cb(Var{}). Returns false if not connected or invalid request.
    bool callAsync(Var request, Callback cb, int timeoutMs = 30000, Loop* loop = nullptr);

    // Unpack standard Vein reply dict ({code, message?, data?}) into Result and optional data Var.
    static Result unpackReply(const Var& response, Var* outData = nullptr);

private:
    VE_DECLARE_UNIQUE_PRIVATE
};

// Borrow a TCP MessagePack client configured under ve/service/node/client.
VE_API BinTcpClient* binTcpClient(const std::string& name);

} // namespace service
} // namespace ve
