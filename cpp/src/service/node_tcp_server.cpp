// node_tcp_server.cpp - per-connection line-delimited JSON execution
#include "ve/service/node_service.h"
#include "ve/core/log.h"
#include "node_server_util.h"

namespace ve {
namespace service {

struct NodeTcpServer::Private
{
    Data* root = nullptr;
    uint16_t port = 12200;
    transport::TcpServer server{serverRuntime().nextLoop()};
    ConnectionLoops<NodeConnection> connections{"node.tcp"};
};

NodeTcpServer::NodeTcpServer(const Data* config_d) : _p(std::make_unique<Private>())
{
    _p->root = ve::d(config_d->get("root").toString("/"));
    _p->port = config_d->get("port").toInt(0);
}

NodeTcpServer::~NodeTcpServer() { stop(); }

bool NodeTcpServer::start()
{
    _p->server.onConnect = [this](const hv::SocketChannelPtr& ch) {
        auto state = std::make_shared<NodeConnection>();
        std::weak_ptr<NodeConnection> weak_state = state;
        std::weak_ptr<hv::SocketChannel> weak_ch = ch;
        state->session = std::make_shared<Session>(_p->root, _p->root,
            [this, weak_state, weak_ch](std::string message) {
                sendIfConnected(weak_state, [&] {
                    _p->server.send(weak_ch, message + "\n");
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
        state->loop->post([this, weak_state, weak_ch, chunk = std::string(data)] {
            auto st = weak_state.lock();
            if (!st || !st->connected.load(std::memory_order_acquire)) return;
            auto& buffer = st->recvBuf;
            buffer.append(chunk);
            std::string::size_type pos;
            while (st->connected.load(std::memory_order_acquire)
                   && (pos = buffer.find('\n')) != std::string::npos) {
                std::string line = buffer.substr(0, pos);
                buffer.erase(0, pos + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (!line.empty()) {
                    processNodeJson(st, [this, weak_ch](std::string msg) {
                        _p->server.send(weak_ch, std::move(msg));
                    }, line, "\n");
                }
            }
        });
    };
    _p->server.onClose = [this](const hv::SocketChannelPtr& ch) {
        const int err = ch->error();
        veLogDs("[node/tcp] client disconnected:", ch->peeraddr(),
                "reason:", err, err ? socket_strerror(err) : "closed");
        _p->connections.remove(connectionKey(ch));
    };
    return _p->server.start("0.0.0.0", _p->port);
}

void NodeTcpServer::stop(bool wait)
{
    _p->server.stop();
    _p->connections.stop(wait);
}

bool NodeTcpServer::isRunning() const { return _p->server.isRunning(); }
int NodeTcpServer::connectionCount() const { return _p->connections.count(); }

} // namespace service
} // namespace ve
