// tcp_bin_server.cpp - per-connection native binary protocol execution
#include "ve/service/bin_service.h"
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

    void processFrames(const std::shared_ptr<NodeConnection>& state,
                       const std::weak_ptr<hv::SocketChannel>& weak_ch)
    {
        Var message;
        uint8_t flag;
        std::weak_ptr<NodeConnection> weak_state = state;
        auto reply = [this, weak_state, weak_ch](const Data& data) {
            sendFrame(weak_state, weak_ch,
                data.get("code").toInt() < 0 ? bin::FLAG_ERROR : bin::FLAG_RESPONSE, data);
        };
        while (state->connected.load(std::memory_order_acquire)
               && bin::tryPopFrame(state->binBuf, flag, message)) {
            if ((flag & bin::FLAG_TYPE_MASK) != bin::FLAG_REQUEST) continue;
            Pipeline pipe;
            if (!schema::toData<schema::VarS>(pipe.contextData(), message)) {
                Data error;
                error.set("code", int64_t(ERR_INVALID));
                error.set("message", "invalid binary request");
                reply(error);
                continue;
            }
            executeNodeRequest(std::move(pipe), state->session, reply);
        }
    }
};

BinTcpServer::BinTcpServer(Data* node) : _p(std::make_unique<Private>())
{
    _p->node = node;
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
        state->loop->post([this, weak_state, weak_ch, chunk = std::string(data)] {
            auto st = weak_state.lock();
            if (!st || !st->connected.load(std::memory_order_acquire)) return;
            st->binBuf.insert(st->binBuf.end(), chunk.begin(), chunk.end());
            _p->processFrames(st, weak_ch);
        });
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
