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
    Data* node = nullptr;
    Data* root = nullptr;
    std::string host = "0.0.0.0";
    uint16_t port = 12300;
    transport::UdpServer server{serverRuntime().nextLoop()};
    ConnectionLoops<NodeConnection> connections{"node.udp"};
};

NodeUdpServer::NodeUdpServer(Data* node) : _p(std::make_unique<Private>())
{
    _p->node = node;
    _p->root = ve::d(node->get("config/root").toString("/"));
    _p->host = node->get("config/host").toString("0.0.0.0");
    if (_p->host.empty()) _p->host = "0.0.0.0";
    _p->port = static_cast<uint16_t>(node->get("config/port").toInt(0));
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
    if (!_p->server.start(_p->host, _p->port)) {
        _p->node->set("runtime/listening", false);
        return false;
    }
    const uint16_t bound = _p->server.localPort();
    _p->node->set("runtime/host", _p->host);
    _p->node->set("runtime/port", static_cast<int>(bound ? bound : _p->port));
    _p->node->set("runtime/listening", true);
    return true;
}

void NodeUdpServer::stop(bool wait)
{
    const bool was_running = _p->server.isRunning();
    _p->server.stop();
    _p->connections.stop(wait);
    if (was_running) _p->node->set("runtime/listening", false);
}

} // namespace service
} // namespace ve
