// tcp_bin_server.cpp - per-connection native binary protocol execution
#include "tcp_bin_frame.h"
#include "ve/core/log.h"
#include "node_server_util.h"

namespace ve {
namespace service {

struct BinTcpServer::Private
{
    Data* node = nullptr;
    Data* root = nullptr;
    std::string host = "0.0.0.0";
    uint16_t port = 11000;
    std::size_t maxPayload = bin::MAX_PAYLOAD;
    transport::TcpServer server{serverRuntime().nextLoop()};
    ConnectionLoops<NodeConnection> connections{"bin.tcp"};

    void sendVarFrame(const std::weak_ptr<NodeConnection>& state,
                      const std::weak_ptr<hv::SocketChannel>& weak_ch,
                      uint8_t flag, const Var& payload)
    {
        auto frame = bin::encodeFrame(flag, payload);
        sendIfConnected(state, [&] {
            server.send(weak_ch, std::string(frame.begin(), frame.end()));
        });
    }

    void sendFrame(const std::weak_ptr<NodeConnection>& state,
                   const std::weak_ptr<hv::SocketChannel>& weak_ch,
                   uint8_t flag, const Data& data)
    {
        sendVarFrame(state, weak_ch, flag, schema::fromData<schema::VarS>(&data));
    }

    void processFrame(const std::shared_ptr<NodeConnection>& state,
                      const std::weak_ptr<hv::SocketChannel>& weak_ch, Bytes& frame)
    {
        Var message;
        uint8_t flag;
        std::weak_ptr<NodeConnection> weak_state = state;
        auto reply = [this, weak_state, weak_ch](const Data& data) {
            sendFrame(weak_state, weak_ch,
                data.get("code").toInt() < 0 ? bin::FLAG_ERROR : bin::FLAG_RESPONSE, data);
        };
        if (!bin::tryPopFrame(frame, flag, message) || (flag & bin::FLAG_TYPE_MASK) != bin::FLAG_REQUEST) return;
        Pipeline pipe;
        if (!message.isDict() || !schema::toData<schema::VarS>(pipe.contextData(), message)) {
            Data error;
            error.set("code", int64_t(ERR_INVALID));
            error.set("message", "invalid binary request");
            reply(error);
            return;
        }
        const bool want_reply = pipe.contextData()->get("reply").toBool(true);
        executeNodeRequest(std::move(pipe), state->session, want_reply ? reply : NodeReply{});
    }
};

BinTcpServer::BinTcpServer(Data* node) : _p(std::make_unique<Private>())
{
    _p->node = node;
    const int limit = node->get("config/max_payload").toInt(0);
    if (limit > 0) _p->maxPayload = static_cast<std::size_t>(limit);
    _p->root = ve::d(node->get("config/root").toString("/"));
    _p->host = node->get("config/host").toString("0.0.0.0");
    if (_p->host.empty()) _p->host = "0.0.0.0";
    _p->port = static_cast<uint16_t>(node->get("config/port").toInt(0));
}

BinTcpServer::~BinTcpServer() { stop(); }

bool BinTcpServer::start()
{
    _p->server.onConnect = [this](const hv::SocketChannelPtr& ch) {
        auto state = std::make_shared<NodeConnection>();
        std::weak_ptr<NodeConnection> weak_state = state;
        std::weak_ptr<hv::SocketChannel> weak_ch = ch;
        state->session = std::make_shared<Session>(_p->root, _p->root,
            [this, weak_state, weak_ch](const Var& event) {
                _p->sendVarFrame(weak_state, weak_ch, bin::FLAG_NOTIFY, event);
            });
        if (!_p->connections.add(connectionKey(ch), std::move(state))) {
            ch->close(false);
            return;
        }
        _p->node->set("runtime/connections", _p->connections.count());
    };
    _p->server.onMessage = [this](const hv::SocketChannelPtr& ch, std::string_view data) {
        auto state = _p->connections.get(connectionKey(ch));
        if (!state) return;
        std::weak_ptr<NodeConnection> weak_state = state;
        std::weak_ptr<hv::SocketChannel> weak_ch = ch;
        // Check the header on the I/O thread, even while a foreground command is blocked.
        auto& buffer = state->binBuf;
        buffer.insert(buffer.end(), data.begin(), data.end());
        std::size_t offset = 0;
        while (buffer.size() - offset >= bin::FRAME_HEADER_SIZE) {
            const auto length = bin::payloadSize(buffer.data() + offset);
            if (length > _p->maxPayload) {
                ch->close(false);
                return;
            }
            const std::size_t size = bin::FRAME_HEADER_SIZE + length;
            if (buffer.size() - offset < size) break;
            Bytes frame;
            if (size == buffer.size()) {
                frame.swap(buffer);
            } else {
                frame.assign(buffer.begin() + offset, buffer.begin() + offset + size);
                offset += size;
            }
            state->loop->post([this, weak_state, weak_ch, frame = std::move(frame)]() mutable {
                auto st = weak_state.lock();
                if (st && st->connected.load(std::memory_order_acquire)) _p->processFrame(st, weak_ch, frame);
            });
        }
        if (offset) buffer.erase(buffer.begin(), buffer.begin() + offset);
    };
    _p->server.onClose = [this](const hv::SocketChannelPtr& ch) {
        const int err = ch->error();
        veLogDs("[bin/tcp] client disconnected:", ch->peeraddr(),
                "reason:", err, err ? socket_strerror(err) : "closed");
        _p->connections.remove(connectionKey(ch));
        _p->node->set("runtime/connections", _p->connections.count());
    };
    if (!_p->server.start(_p->host, _p->port)) {
        _p->node->set("runtime/listening", false);
        _p->node->set("runtime/connections", 0);
        return false;
    }
    const uint16_t bound = _p->server.localPort();
    _p->node->set("runtime/host", _p->host);
    _p->node->set("runtime/port", static_cast<int>(bound ? bound : _p->port));
    _p->node->set("runtime/listening", true);
    _p->node->set("runtime/connections", 0);
    return true;
}

void BinTcpServer::stop(bool wait)
{
    const bool was_running = _p->server.isRunning();
    _p->server.stop();
    _p->connections.stop(wait);
    if (was_running) {
        _p->node->set("runtime/listening", false);
        _p->node->set("runtime/connections", 0);
    }
}

} // namespace service
} // namespace ve
