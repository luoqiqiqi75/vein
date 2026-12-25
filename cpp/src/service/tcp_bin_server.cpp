// tcp_bin_server.cpp - per-connection native binary protocol execution
#include "ve/service/bin_service.h"
#include "ve/core/log.h"
#include "node_server_util.h"

namespace ve {
namespace service {

struct BinTcpServer::Private
{
    Data* root = nullptr;
    uint16_t port = 11000;
    transport::TcpServer server{serverRuntime().nextLoop()};
    ConnectionLoops<NodeConnection> connections{"bin.tcp"};

    void sendFrame(const std::weak_ptr<NodeConnection>& state,
                   const std::weak_ptr<hv::SocketChannel>& weak_ch,
                   uint8_t flag, const Data& data)
    {
        auto frame = bin::encodeFrame(flag, schema::fromData<schema::VarS>(&data));
        sendIfConnected(state, [&] {
            server.send(weak_ch, std::string(frame.begin(), frame.end()));
        });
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

BinTcpServer::BinTcpServer(const Data* config_d) : _p(std::make_unique<Private>())
{
    _p->root = ve::d(config_d->get("root").toString("/"));
    _p->port = config_d->get("port").toInt(0);
}

BinTcpServer::~BinTcpServer() { stop(); }

bool BinTcpServer::start()
{
    _p->server.onConnect = [this](const hv::SocketChannelPtr& ch) {
        auto state = std::make_shared<NodeConnection>();
        std::weak_ptr<NodeConnection> weak_state = state;
        std::weak_ptr<hv::SocketChannel> weak_ch = ch;
        state->session = std::make_shared<Session>(_p->root, _p->root,
            [this, weak_state, weak_ch](std::string message) {
                Data event;
                if (schema::toData<schema::JsonS>(&event, message))
                    _p->sendFrame(weak_state, weak_ch, bin::FLAG_NOTIFY, event);
            });
        if (!_p->connections.add(connectionKey(ch), std::move(state))) {
            ch->close(false);
        }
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
    };
    return _p->server.start("0.0.0.0", _p->port);
}

void BinTcpServer::stop(bool wait)
{
    _p->server.stop();
    _p->connections.stop(wait);
}

bool BinTcpServer::isRunning() const { return _p->server.isRunning(); }
int BinTcpServer::connectionCount() const { return _p->connections.count(); }
uint16_t BinTcpServer::port() const { return _p->port; }

} // namespace service
} // namespace ve
