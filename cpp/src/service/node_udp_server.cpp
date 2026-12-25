// node_udp_server.cpp - per-peer JSON datagram execution, no subscriptions
#include "ve/service/node_service.h"
#include "node_server_util.h"

#include <functional>

namespace ve {
namespace service {

namespace {

std::size_t peerKey(const sockaddr_u& addr)
{
    char buf[SOCKADDR_STRLEN] = {0};
    sockaddr_str(const_cast<sockaddr_u*>(&addr), buf, sizeof(buf));
    return std::hash<std::string_view>{}(buf);
}

} // namespace

struct NodeUdpServer::Private
{
    Data* root = nullptr;
    uint16_t port = 12300;
    transport::UdpServer server{serverRuntime().nextLoop()};
    ConnectionLoops<NodeConnection> connections{"node.udp"};
};

NodeUdpServer::NodeUdpServer(const Data* config_d) : _p(std::make_unique<Private>())
{
    _p->root = ve::d(config_d->get("root").toString("/"));
    _p->port = config_d->get("port").toInt(0);
}

NodeUdpServer::~NodeUdpServer() { stop(); }

bool NodeUdpServer::start()
{
    _p->server.onDatagram = [this](const sockaddr_u& peer, std::string_view data) {
        if (data.empty()) return;
        const std::size_t key = peerKey(peer);
        auto state = _p->connections.getOrAdd(key, [this]() {
            auto s = std::make_shared<NodeConnection>();
            s->session = std::make_shared<Session>(_p->root, _p->root);
            return s;
        });
        if (!state) return;
        std::weak_ptr<NodeConnection> weak_state = state;
        state->loop->post([this, weak_state, peer, message = std::string(data)] {
            auto st = weak_state.lock();
            if (!st || !st->connected.load(std::memory_order_acquire)) return;
            processNodeJson(st, [this, peer](std::string msg) {
                _p->server.sendTo(peer, std::move(msg));
            }, message);
        });
    };
    return _p->server.start("0.0.0.0", _p->port);
}

void NodeUdpServer::stop(bool wait)
{
    _p->server.stop();
    _p->connections.stop(wait);
}

bool NodeUdpServer::isRunning() const { return _p->server.isRunning(); }

} // namespace service
} // namespace ve
