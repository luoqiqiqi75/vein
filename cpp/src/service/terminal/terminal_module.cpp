#include "terminal_client.h"
#include "terminal_server.h"
#include "terminal_session.h"
#include "../../util/server_util.h"
#include "ve/entry.h"
#include "ve/core/res.h"
#include "ve/core/schema.h"

namespace ve::service {

namespace {

bool setRemote(Data* repl, std::string_view endpoint)
{
    if (endpoint.empty()) return false;
    // IPv6 literals with a port use [address]:port.
    auto host = endpoint;
    std::string_view suffix;
    if (host.front() == '[') {
        const auto end = host.find(']');
        if (end == std::string_view::npos) return false;
        suffix = host.substr(end + 1);
        host = host.substr(1, end - 1);
    } else {
        const auto colon = host.find(':');
        if (colon != std::string_view::npos && colon == host.rfind(':')) {
            suffix = host.substr(colon);
            host = host.substr(0, colon);
        }
    }
    if (host.empty() || host.find_first_of(" /\\\t") != std::string_view::npos) return false;
    if (!suffix.empty()) {
        if (suffix.front() != ':') return false;
        suffix.remove_prefix(1);
        int port = 0;
        const auto* end = suffix.data() + suffix.size();
        auto parsed = std::from_chars(suffix.data(), end, port);
        if (parsed.ec != std::errc{} || parsed.ptr != end || port < 1 || port > 65535) return false;
        repl->set("config/port", port);
    }
    repl->set("mode", "tcp");
    repl->set("config/host", std::string(host));
    return true;
}

} // namespace

class TerminalModule : public Module
{
    void init() override
    {
        auto& repl = factory::at("service/repl");
        repl.mount(schema::toAsset<schema::JsonS>(std::string(res::read("ve/service/terminal/repl.json"))));
        registerReplCommands(repl);

        const auto* options = data::root()->find("ve/entry/options");
        if (options && !applyOptions(*options)) {
            data()->set("enable", false);
            entry::requestQuit(2);
        }
    }

    void ready() override
    {
        if (!data()->get("enable").toBool(true)) return;
        auto listen = [&](const char* path, int port, const char* name, bool interactive) {
            auto* endpoint = find(path);
            if (!endpoint || !endpoint->get("enable").toBool()) return;
            auto* config = endpoint->at("config");
            for (auto setting : {"banner", "title", "prompt_color"})
                if (!config->find(setting)) config->set(setting, interactive);
            openServer<TerminalReplServer>(endpoint, port, name);
        };
        listen("server/repl", 10000, "TerminalReplServer", true);
        listen("server/ai", 10100, "TerminalAiServer", false);

        auto* client = find("client");
        if (!client || client->get("mode").toString().empty()) return;
        // Read input only after READY, on the first main-loop dispatch.
        once<MODULE_STATE_CHANGED>(this, [this, client] { startClient(client); }, loop::main());
    }

    bool applyOptions(const Data& options);
    void startClient(Data* client);
    void deinit() override;

    std::unique_ptr<TerminalStdioClient> _stdio;
    std::unique_ptr<TerminalTcpClient> _tcp;
    std::future<void> _worker;
    std::atomic<bool> _stopping{false};
};

bool TerminalModule::applyOptions(const Data& options)
{
    const auto local = options.count("t") + options.count("terminal");
    const auto remote = options.count("r") + options.count("remote");
    if (local + remote == 0) return true;
    if (local + remote > 1) {
        std::cerr << "Specify one terminal mode, --terminal or --remote HOST[:PORT]\n";
        return false;
    }

    if (local) {
        if (!options.get(options.has("t") ? "t" : "terminal").isBool()) {
            std::cerr << "--terminal takes no value\n";
            return false;
        }
        data()->set("client/mode", "stdio");
    } else {
        const auto endpoint = options.get(options.has("r") ? "r" : "remote");
        if (!endpoint.isString() || !setRemote(data()->at("client"), endpoint.toString())) {
            std::cerr << "--remote requires HOST[:PORT]\n";
            return false;
        }
    }
    data()->set("enable", true);
    return true;
}

void TerminalModule::startClient(Data* client)
{
    if (_stopping) return;
    const auto mode = client->get("mode").toString();
    if (mode == "stdio") {
        _stdio = std::make_unique<TerminalStdioClient>(data::root(), client->find("config"));
    } else if (mode == "tcp") {
        _tcp = std::make_unique<TerminalTcpClient>(client);
    } else {
        veLogE << "[ve/service/terminal/client] Unknown REPL mode: " << mode;
        entry::requestQuit(2);
        return;
    }

    client->set("runtime/active", true);
    _worker = std::async(std::launch::async, [this, client] {
        int code = 1;
        try {
            code = _stdio ? _stdio->run() : _tcp->run();
        } catch (const std::exception& e) {
            veLogE << "[ve/service/terminal/client] " << e.what();
        }
        client->set("runtime/active", false);
        if (!_stopping) entry::requestQuit(code < 0 ? 1 : code);
    });
}

void TerminalModule::deinit()
{
    _stopping = true;
    if (!_worker.valid()) return;
    if (_stdio) _stdio->requestStop();
    if (_tcp) _tcp->requestStop();

    // The input thread may still be waiting for a command on the main loop.
    using namespace std::chrono_literals;
    while (_worker.wait_for(1ms) != std::future_status::ready)
        loop::main()->processEvents();
    _worker.get();
}

} // namespace ve::service

VE_REGISTER_PRIORITY_MODULE(ve.service.terminal, ve::service::TerminalModule, 30)
