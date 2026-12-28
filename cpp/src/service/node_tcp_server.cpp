// node_tcp_server.cpp - per-connection line-delimited JSON execution
#include "ve/service/node_service.h"
#include "ve/core/impl/json.h"
#include "ve/core/log.h"
#include "node_server_util.h"

namespace ve {
namespace service {

struct NodeTcpServer::Private
{
    Data* node = nullptr;
    Data* root = nullptr;
    std::string host = "0.0.0.0";
    uint16_t port = 12200;
    std::size_t maxPayload = 64u * 1024u * 1024u;
    transport::TcpServer server{serverRuntime().nextLoop()};
    ConnectionLoops<NodeConnection> connections{"node.tcp"};
};

NodeTcpServer::NodeTcpServer(Data* node) : _p(std::make_unique<Private>())
{
    _p->node = node;
    const int limit = node->get("config/max_payload").toInt(0);
    if (limit > 0) _p->maxPayload = static_cast<std::size_t>(limit);
    _p->root = ve::d(node->get("config/root").toString("/"));
    _p->host = node->get("config/host").toString("0.0.0.0");
    if (_p->host.empty()) _p->host = "0.0.0.0";
    _p->port = static_cast<uint16_t>(node->get("config/port").toInt(0));
}

NodeTcpServer::~NodeTcpServer() { stop(); }

bool NodeTcpServer::start()
{
    _p->server.onConnect = [this](const hv::SocketChannelPtr& ch) {
        auto state = std::make_shared<NodeConnection>();
        std::weak_ptr<NodeConnection> weak_state = state;
        std::weak_ptr<hv::SocketChannel> weak_ch = ch;
        state->session = std::make_shared<Session>(_p->root, _p->root,
            [this, weak_state, weak_ch](const Var& event) {
                sendIfConnected(weak_state, [&] {
                    _p->server.send(weak_ch, impl::json::stringify(event) + "\n");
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
        // Assemble lines on the I/O thread so an unterminated request never
        // grows the execution queue. A read may contain several complete lines.
        auto& buffer = state->recvBuf;
        while (!data.empty()) {
            const auto end = data.find('\n');
            const auto part = data.substr(0, end);
            if (part.size() > _p->maxPayload - buffer.size()) {
                ch->close(false);
                return;
            }
            buffer.append(part);
            if (end == std::string_view::npos) return;
            data.remove_prefix(end + 1);
            std::string line;
            line.swap(buffer);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) continue;
            state->loop->post([this, weak_state, weak_ch, line = std::move(line)] {
                auto st = weak_state.lock();
                if (!st || !st->connected.load(std::memory_order_acquire)) return;
                processNodeJson(st, [this, weak_ch](std::string msg) {
                    _p->server.send(weak_ch, std::move(msg));
                }, line, "\n");
            });
        }
    };
    _p->server.onClose = [this](const hv::SocketChannelPtr& ch) {
        const int err = ch->error();
        veLogDs("[node/tcp] client disconnected:", ch->peeraddr(),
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

void NodeTcpServer::stop(bool wait)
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
