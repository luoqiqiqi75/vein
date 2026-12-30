#include "ve/service/node_service.h"
#include "ve/core/res.h"
#include "ve/core/schema.h"
#include "node_commands.h"
#include "node_protocol.h"
#include "../../util/server_util.h"

namespace ve::service {

class NodeModule : public Module
{
public:
    BinTcpClient* binTcpClient(const std::string& name) const
    {
        auto it = _clients.find(name);
        return it == _clients.end() ? nullptr : it->second.get();
    }

private:
    void init() override
    {
        auto& op = factory::at("service/op");
        op.mount(schema::toAsset<schema::JsonS>(std::string(res::read("ve/service/node/op.json"))));
        registerNodeCommands(op);
    }

    void ready() override
    {
        if (auto* servers = find("server")) {
            for (auto* endpoint : *servers) startServer(endpoint);
        }
        if (auto* clients = find("client")) {
            for (auto* endpoint : *clients) connectClient(endpoint);
        }
    }

    static void startServer(Data* endpoint)
    {
        const auto transport = endpoint->get("config/transport").toString();
        const auto port = endpoint->get("config/port");
        const auto name = endpoint->path();
        if (!port.isInt() || port.toInt64() < 0 || port.toInt64() > 65535) {
            reject(endpoint, "expected a port from 0 to 65535");
        } else if (!endpoint->get("config/schema").isString() || !NodeProtocol(endpoint).valid()) {
            reject(endpoint, "unknown or missing schema");
        } else if (transport == "http") {
            openServer<NodeHttpServer>(endpoint, port.toInt(), name.c_str());
        } else if (transport == "ws") {
            openServer<NodeWsServer>(endpoint, port.toInt(), name.c_str());
        } else if (transport == "tcp") {
            openServer<NodeTcpServer>(endpoint, port.toInt(), name.c_str());
        } else if (transport == "udp") {
            openServer<NodeUdpServer>(endpoint, port.toInt(), name.c_str());
        } else {
            reject(endpoint, "unknown or missing transport");
        }
    }

    void connectClient(Data* endpoint)
    {
        if (endpoint->get("config/transport").toString() != "tcp" ||
            endpoint->get("config/schema").toString() != "msgpack") {
            reject(endpoint, "the native client requires TCP and MessagePack", "connected");
            return;
        }
        const auto port = endpoint->get("config/port");
        if (!port.isInt() || port.toInt64() < 1 || port.toInt64() > 65535) {
            reject(endpoint, "expected a port from 1 to 65535", "connected");
            return;
        }
        auto& client = _clients[endpoint->name()];
        client = std::make_unique<BinTcpClient>(endpoint);
        client->connect(endpoint->get("config/host").toString("127.0.0.1"),
                        static_cast<uint16_t>(port.toInt()));
    }

    static void reject(Data* endpoint, const char* error, const char* state = "listening")
    {
        auto* runtime = endpoint->at("runtime");
        runtime->set(state, false);
        runtime->set("last_error", error);
        veLogE << endpoint->path() << " " << error;
    }

    void deinit() override { _clients.clear(); }

    std::unordered_map<std::string, std::unique_ptr<BinTcpClient>> _clients;
};

BinTcpClient* binTcpClient(const std::string& name)
{
    auto* node = module::instance<NodeModule>("ve.service.node");
    return node ? node->binTcpClient(name) : nullptr;
}

} // namespace ve::service

VE_REGISTER_PRIORITY_MODULE(ve.service.node, ve::service::NodeModule, 50)
