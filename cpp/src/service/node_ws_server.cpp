// node_ws_server.cpp - per-connection JSON WebSocket execution
#include "ve/service/node_service.h"
#include "node_server_util.h"
#include "src/transport/ws_server.h"

namespace ve {
namespace service {

struct NodeWsServer::Private
{
    Data* root = nullptr;
    std::string host;
    uint16_t port = 12100;
    transport::WsServer server{serverRuntime().nextLoop()};
    ConnectionLoops<NodeConnection> connections{"node.ws"};
};

NodeWsServer::NodeWsServer(const Data* config_d) : _p(std::make_unique<Private>())
{
    _p->root = ve::d(config_d->get("root").toString("/"));
    _p->host = config_d->get("host").toString("0.0.0.0");
    _p->port = config_d->get("port").toInt(0);
}

NodeWsServer::~NodeWsServer() { stop(); }

bool NodeWsServer::start()
{
    _p->server.onOpen = [this](const hv::SocketChannelPtr& ch) {
        auto state = std::make_shared<NodeConnection>();
        std::weak_ptr<NodeConnection> weak_state = state;
        std::weak_ptr<hv::SocketChannel> weak_ch = ch;
        state->session = std::make_shared<Session>(_p->root, _p->root,
            [this, weak_state, weak_ch](std::string message) {
                sendIfConnected(weak_state, [&] {
                    _p->server.sendText(weak_ch, message);
                });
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
        state->loop->post([this, weak_state, weak_ch, message = std::string(data)] {
            auto st = weak_state.lock();
            if (!st || !st->connected.load(std::memory_order_acquire)) return;
            processNodeJson(st, [this, weak_ch](std::string msg) {
                _p->server.sendText(weak_ch, msg);
            }, message);
        });
    };
    _p->server.onClose = [this](const hv::SocketChannelPtr& ch) {
        _p->connections.remove(connectionKey(ch));
    };
    return _p->server.start(_p->host, _p->port);
}

void NodeWsServer::stop(bool wait)
{
    _p->server.stop();
    _p->connections.stop(wait);
}

bool NodeWsServer::isRunning() const { return _p->server.isRunning(); }
int NodeWsServer::connectionCount() const { return _p->connections.count(); }

} // namespace service
} // namespace ve
