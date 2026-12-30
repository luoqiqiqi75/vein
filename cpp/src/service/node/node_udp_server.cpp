// node_udp_server.cpp - one node request per datagram, no subscriptions
#include "ve/service/node_service.h"
#include "node_server_util.h"

namespace ve {
namespace service {

namespace {

struct DatagramWorker : NodeConnection {
    std::string peer;
    std::atomic<unsigned> pending{0};
};

} // namespace

struct NodeUdpServer::Private
{
    explicit Private(Data* endpoint) : protocol(endpoint) {}
    NodeProtocol protocol;
    Data* node = nullptr;
    Data* root = nullptr;
    std::string host = "0.0.0.0";
    uint16_t port = 12300;
    bool reply = true;
    transport::UdpServer server{serverRuntime().nextLoop()};
    ConnectionLoops<DatagramWorker> workers{"node.udp"};

    // Only the I/O loop assigns peers. Keep consecutive datagrams ordered
    // without retaining a thread for every source address ever seen.
    std::shared_ptr<DatagramWorker> workerFor(const sockaddr_u& addr)
    {
        char peer[SOCKADDR_STRLEN] = {};
        sockaddr_str(const_cast<sockaddr_u*>(&addr), peer, sizeof(peer));
        constexpr std::size_t maxWorkers = 16;
        std::shared_ptr<DatagramWorker> idle;
        for (std::size_t i = 0; i < maxWorkers; ++i) {
            auto worker = workers.get(i);
            if (!worker) {
                if (idle) break;
                idle = std::make_shared<DatagramWorker>();
                idle->session = std::make_shared<Session>(root, root);
                if (!workers.add(i, idle)) return {};
                break;
            }
            if (worker->peer == peer) return worker;
            if (!idle && worker->pending.load() == 0 && !worker->session->hasPendingAsync()) idle = worker;
        }
        if (idle) idle->peer = peer;
        return idle;
    }
};

NodeUdpServer::NodeUdpServer(Data* node) : _p(std::make_unique<Private>(node))
{
    _p->node = node;
    _p->root = ve::d(node->get("config/root").toString("/"));
    _p->host = node->get("config/host").toString("0.0.0.0");
    if (_p->host.empty()) _p->host = "0.0.0.0";
    _p->port = static_cast<uint16_t>(node->get("config/port").toInt(0));
    _p->reply = node->get("config/reply").toBool(true);
}

NodeUdpServer::~NodeUdpServer() { stop(); }

bool NodeUdpServer::start()
{
    if (!_p->protocol.valid()) return false;
    const bool enable_reply = _p->reply;
    _p->server.onDatagram = [this, enable_reply](const sockaddr_u& peer, std::string_view data) {
        if (data.empty()) return;
        auto state = _p->workerFor(peer);
        if (!state || state->pending.load() >= 64) return;
        ++state->pending;
        state->loop->post([this, state, peer, enable_reply, message = std::string(data)] {
            if (state->connected.load(std::memory_order_acquire)) {
                processNodeMessage(state, _p->protocol, [this, peer](std::string msg, bool) {
                    _p->server.sendTo(peer, std::move(msg));
                }, message, enable_reply);
            }
            --state->pending;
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
    _p->workers.stop(wait);
    if (was_running) _p->node->set("runtime/listening", false);
}

} // namespace service
} // namespace ve
