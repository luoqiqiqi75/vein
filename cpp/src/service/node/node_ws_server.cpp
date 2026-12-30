// node_ws_server.cpp - one node request per WebSocket message
#include "ve/service/node_service.h"
#include "node_server_util.h"
#include "../../util/transport/ws_server.h"

namespace ve {
namespace service {

struct NodeWsServer::Private
{
    explicit Private(Data* endpoint) : protocol(endpoint) {}
    NodeProtocol protocol;
    Data* node = nullptr;
    Data* root = nullptr;
    std::string host;
    uint16_t port = 12100;
    transport::WsServer server{serverRuntime().nextLoop()};
    ConnectionLoops<NodeConnection> connections{"node.ws"};
};

NodeWsServer::NodeWsServer(Data* node) : _p(std::make_unique<Private>(node))
{
    _p->node = node;
    _p->root = ve::d(node->get("config/root").toString("/"));
    _p->host = node->get("config/host").toString("0.0.0.0");
    if (_p->host.empty()) _p->host = "0.0.0.0";
    _p->port = static_cast<uint16_t>(node->get("config/port").toInt(0));
    _p->server.ping_interval_ms = node->get("config/ping_interval_ms").toInt(0);
    const int64_t limit = node->get("config/max_payload").toInt64(0);
    if (limit > 0) _p->server.max_payload = static_cast<std::size_t>(limit);
    _p->server.origins = readOrigins(node);
}

NodeWsServer::~NodeWsServer() { stop(); }

bool NodeWsServer::start()
{
    if (!_p->protocol.valid()) return false;
    _p->server.onOpen = [this](const hv::SocketChannelPtr& ch) {
        auto state = std::make_shared<NodeConnection>();
        std::weak_ptr<NodeConnection> weak_state = state;
        std::weak_ptr<hv::SocketChannel> weak_ch = ch;
        state->session = std::make_shared<Session>(_p->root, _p->root,
            [this, weak_state, weak_ch](const Var& event) {
                sendIfConnected(weak_state, [&] {
                    _p->server.send(weak_ch, _p->protocol.encode(event), _p->protocol.binary());
                });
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
        state->loop->post([this, weak_state, weak_ch, message = std::string(data)] {
            auto st = weak_state.lock();
            if (!st || !st->connected.load(std::memory_order_acquire)) return;
            processNodeMessage(st, _p->protocol, [this, weak_ch](std::string msg, bool) {
                _p->server.send(weak_ch, msg, _p->protocol.binary());
            }, message);
        });
    };
    _p->server.onClose = [this](const hv::SocketChannelPtr& ch) {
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

void NodeWsServer::stop(bool wait)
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
