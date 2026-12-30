// node_tcp_server.cpp - line-delimited JSON and length-prefixed binary messages
#include "ve/service/node_service.h"
#include "bin_frame.h"
#include "ve/core/log.h"
#include "node_server_util.h"

namespace ve {
namespace service {

namespace {
struct TcpConnection : NodeConnection
{
    std::string buffer;
};
} // namespace

struct NodeTcpServer::Private
{
    explicit Private(Data* endpoint) : protocol(endpoint) {}
    NodeProtocol protocol;
    Data* node = nullptr;
    Data* root = nullptr;
    std::string host = "0.0.0.0";
    uint16_t port = 12200;
    std::size_t maxPayload = 64u * 1024u * 1024u;
    transport::TcpServer server{serverRuntime().nextLoop()};
    ConnectionLoops<TcpConnection> connections{"node.tcp"};

    void send(const std::weak_ptr<hv::SocketChannel>& ch, uint8_t flag, std::string payload)
    {
        if (protocol.binary()) payload = bin::wrap(flag, payload);
        else payload.push_back('\n');
        server.send(ch, std::move(payload));
    }
};

NodeTcpServer::NodeTcpServer(Data* node) : _p(std::make_unique<Private>(node))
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
    if (!_p->protocol.valid()) return false;
    _p->server.onConnect = [this](const hv::SocketChannelPtr& ch) {
        auto state = std::make_shared<TcpConnection>();
        std::weak_ptr<NodeConnection> weak_state = state;
        std::weak_ptr<hv::SocketChannel> weak_ch = ch;
        state->session = std::make_shared<Session>(_p->root, _p->root,
            [this, weak_state, weak_ch](const Var& event) {
                sendIfConnected(weak_state, [&] {
                    _p->send(weak_ch, bin::FLAG_NOTIFY, _p->protocol.encode(event));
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
        auto post = [&](std::string payload) {
            state->loop->post([this, weak_state, weak_ch, payload = std::move(payload)] {
                auto st = weak_state.lock();
                if (!st || !st->connected.load(std::memory_order_acquire)) return;
                processNodeMessage(st, _p->protocol, [this, weak_ch](std::string msg, bool error) {
                    _p->send(weak_ch, error ? bin::FLAG_ERROR : bin::FLAG_RESPONSE, std::move(msg));
                }, payload);
            });
        };

        // Bound the incomplete message on the I/O thread even if a command is blocked.
        auto& buffer = state->buffer;
        buffer.append(data);
        std::size_t offset = 0;
        while (offset < buffer.size()) {
            const auto available = buffer.size() - offset;
            if (_p->protocol.binary()) {
                if (available < bin::FRAME_HEADER_SIZE) break;
                const auto* header = reinterpret_cast<const uint8_t*>(buffer.data() + offset);
                const auto length = bin::payloadSize(header);
                if (length > _p->maxPayload) { ch->close(false); return; }
                if (available - bin::FRAME_HEADER_SIZE < length) break;
                offset += bin::FRAME_HEADER_SIZE;
                if ((header[0] & bin::FLAG_TYPE_MASK) == bin::FLAG_REQUEST)
                    post(buffer.substr(offset, length));
                offset += length;
            } else {
                const auto end = buffer.find('\n', offset);
                auto length = end == std::string::npos ? available : end - offset;
                if (length > _p->maxPayload) { ch->close(false); return; }
                if (end == std::string::npos) break;
                if (length && buffer[end - 1] == '\r') --length;
                if (length) post(buffer.substr(offset, length));
                offset = end + 1;
            }
        }
        if (offset) buffer.erase(0, offset);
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
