// Exercise the real client with stdin open, including a partially typed line.
#include <ve/entry.h>
#include <ve/core/command.h>
#include "../../src/util/transport/runtime.h"

#include <iostream>
#include <thread>

#ifdef _WIN32
#  include <windows.h>
#else
#  include <unistd.h>
#endif

namespace {

using namespace ve;

// Mirror a host such as Qt installing its main loop during INIT.
EventLoop host("host");
class HostModule : public Module
{
    void init() override
    {
        data()->set("plugin_registered", command::factory().has("plugin"));
        loop::setMain(&host);
    }
    void deinit() override { loop::setMain(nullptr); }
};

void configureProbe(Data* config)
{
    config->set("transport", "tcp");
    config->set("schema", "json");
    config->set("host", "127.0.0.1");
    config->set("port", 0);
}

// Wait for the client's negotiation bytes, then ask a main-loop timer to
// close the peer. Stdin stays open without a line terminator throughout.
int remoteClient(bool configured)
{
    hv::EventLoopThread thread;
    thread.start(true);
    transport::TcpServer server(thread.loop());
    Object timer;
    bool remoteReady = false;
    bool timedOutPeer = false;
    server.onMessage = [&](const auto& ch, std::string_view) {
        loop::main()->post([&, ch] {
            const auto* servers = data::root()->find("ve/service/node/server");
            const bool listeners = configured
                ? servers && servers->count() == 1 && servers->get("probe/runtime/listening").toBool()
                : !servers;
            remoteReady = listeners && module::instance("ve.service.terminal") && module::instance("ve.service")
                && module::instance("ve.service.node") && module::instance("ve.service.hosting")
                && data::root()->get("ve/service/terminal/client/mode").toString() == "tcp"
                && !data::root()->find("ve/service/default")
                && !data::root()->find("ve/service/terminal/server") && factory::at("service/repl").has("help");
            timer.startTimer(40, false, [&, ch] {
                timedOutPeer = true;
                server.closeChannel(ch);
            });
        });
    };
    if (!server.start("127.0.0.1", 0)) return 1;
    int code;
    if (configured) {
        Data options;
        options.set("config_file", "__no_terminal_test_config__");
        options.set("log/file/enabled", false);
        options.set("modules/ve/core/config/rescue/enabled", false);
        auto* service = options.at("modules/ve/service");
        service->set("terminal/client/mode", "tcp");
        service->set("terminal/client/config/port", static_cast<int>(server.localPort()));
        configureProbe(service->at("node/server/probe/config"));
        if (!entry::setup(&options)) return 1;
        entry::init();
        code = entry::run();
        entry::deinit();
    } else {
        char program[] = "client", config[] = "-c", path[] = "__no_terminal_test_config__", remote[] = "-r";
        auto endpoint = "127.0.0.1:" + std::to_string(server.localPort());
        char* argv[] = {program, config, path, remote, endpoint.data(), nullptr};
        code = entry::exec(5, argv);
    }
    server.stop();
    thread.stop(true);
    return remoteReady && timedOutPeer && code == 0 ? 0 : 1;
}

// A filtered module never reads its options, even for a conflicting or incomplete CLI.
int terminalOptions(bool excluded)
{
    char program[] = "client", config[] = "-c", path[] = "__no_terminal_test_config__";
    char local[] = "-t", remote[] = "-r";
    char* argv[] = {program, config, path, local, remote, nullptr};
    if (!entry::setup(5, argv)) return 1;
    auto* settings = d("ve/entry");
    settings->at("whitelist")->append()->set("ve.service");
    if (excluded) {
        settings->at("blacklist")->append()->set("ve.service.terminal");
        // The unused -r must not suppress the node service's default listener.
        configureProbe(settings->at("modules/ve/service/default/node/server/probe/config"));
    } else {
        settings->set("modules/ve/service/customize", true);
    }
    entry::init();
    bool initialized = module::instance("ve.service.node") && !data::root()->find("ve/entry");
    if (excluded) {
        initialized = initialized && !module::instance("ve.service.terminal")
            && !data::root()->find("ve/service/terminal")
            && data::root()->get("ve/service/node/server/probe/runtime/listening").toBool();
        entry::requestQuit(7);
    } else {
        initialized = initialized && module::instance("ve.service.terminal")
            && !data::root()->find("ve/service/terminal/client/runtime");
    }
    const int code = entry::run();
    entry::deinit();
    return initialized && code == (excluded ? 7 : 2) ? 0 : 1;
}

int localClient()
{
    Data options;
    options.set("config_file", "__no_terminal_test_config__");
    options.set("log/file/enabled", false);
    options.set("modules/ve/service/node/server/unused/config/port", 0);
    options.set("modules/ve/core/config/rescue/enabled", false);
    options.set("modules/ve/service/customize", true);
    for (auto key : {"ve.core", "ve.service.terminal"})
        options.at("whitelist")->append()->set(key);
    module::reg<HostModule>("host", 5);
    options.set("modules/ve/core/config/plugin/fixed", false);
    options.set("modules/ve/service/terminal/client/mode", "stdio");
    options.at("whitelist")->append()->set("host");
    if (!entry::setup(&options)) return 2;

    const auto mainThread = std::this_thread::get_id();
    Object timer;
    bool commandOnMain = false;
    bool timerOnMain = false;
    command::reg("finish", [&] {
        commandOnMain = loop::current() == &host && std::this_thread::get_id() == mainThread;
        if (!timer.startTimer(10, false, [&] {
            timerOnMain = loop::current() == &host && std::this_thread::get_id() == mainThread;
            entry::requestQuit(7);
        })) entry::requestQuit(1);
    }, {}, &host);

    entry::init();
    const bool initialized = module::instance("ve.service") && !data::root()->find("ve/service/node")
        && module::instance("ve.service.terminal") && !module::instance("ve.service.node")
        && module::instance("ve.service.terminal")->data() == data::root()->find("ve/service/terminal")
        && factory::at("service/repl").has("help") && command::factory().has("save")
        && !factory::at("service/op").has("get")
        && data::root()->get("host/plugin_registered").toBool()
        && loop::main() == &host && command::create("plugin").loop() == &host;
    const int code = entry::run();
    entry::deinit();
    if (!initialized || !commandOnMain || !timerOnMain || code != 7) {
        std::cerr << "terminal lifecycle failed: initialized=" << initialized
                  << " command=" << commandOnMain << " timer=" << timerOnMain << " code=" << code << '\n';
        return 1;
    }
    return 0;
}

} // namespace

int main(int argc, char** argv)
{
    const std::string_view mode = argc == 2 ? argv[1] : "stdio";
    if (mode == "excluded" || mode == "conflict") return terminalOptions(mode == "excluded");
    const bool remote = mode == "tcp" || mode == "configured";
    const std::string input = remote ? "unfinished" : "help\nplugin\nfinish\nunfinished";
#ifdef _WIN32
    HANDLE reader, writer;
    DWORD sent = 0;
    if (!CreatePipe(&reader, &writer, nullptr, 0) ||
        !SetStdHandle(STD_INPUT_HANDLE, reader) ||
        !WriteFile(writer, input.data(), static_cast<DWORD>(input.size()), &sent, nullptr)) return 1;
#else
    int fds[2];
    if (pipe(fds) || dup2(fds[0], STDIN_FILENO) < 0 ||
        write(fds[1], input.data(), input.size()) != static_cast<ssize_t>(input.size())) return 1;
#endif

    const int result = remote ? remoteClient(mode == "configured") : localClient();

#ifdef _WIN32
    CloseHandle(writer);
    CloseHandle(reader);
#else
    close(fds[1]);
    close(fds[0]);
#endif
    return result;
}
