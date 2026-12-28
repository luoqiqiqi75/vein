// The C++ runtime uses separate listeners for HTTP and WebSocket.
#include <ve/entry.h>
#include <ve/core/asset.h>
#include <ve/core/command.h>
#include <iostream>
#include <string_view>

int main(int argc, char** argv)
{
    const bool binary = argc > 1 && std::string_view(argv[1]) == "--bin";
    ve::Data options;
    auto* server = options.at("modules/ve/server");
    for (auto name : {"terminal/repl", "terminal/ai", "node/tcp", "node/udp", "static"}) {
        server->at(name)->set("enable", false);
    }
    for (auto name : {"node/http", "node/ws"}) {
        server->at(name)->set("config/host", "127.0.0.1");
        server->at(name)->set("config/max_retry", 0);
    }
    server->set("bin/tcp/enable", binary);
    server->set("bin/tcp/config/host", "127.0.0.1");
    server->set("bin/tcp/config/port", 11000);
    server->set("bin/tcp/config/max_retry", 0);
    server->set("node/http/config/port", 12199);
    server->set("node/ws/config/port", 12198);
    if (!ve::entry::setup(&options)) return 1;

    ve::d("system/status")->set("running");
    ve::d("system/tick")->set(0);
    ve::Data catalog;
    catalog.set("models/arm6/dof", 6);
    ve::asset::mount("catalog", ve::Asset::fromData(&catalog));

    // The statically linked module in plugin/job.cpp registers job.compute.
    ve::command::reg("system.advance", [](ve::Data*, ve::Data*, ve::Data* out) {
        auto* tick = ve::d("system/tick");
        tick->set(tick->getInt() + 1);
        out->set("tick", tick->get());
        return ve::Result::ok();
    });

    ve::entry::init();
    int code = 1;
    if (ve::d("ve/server/node/http/runtime/listening")->getBool() &&
        ve::d("ve/server/node/ws/runtime/listening")->getBool() &&
        (!binary || ve::d("ve/server/bin/tcp/runtime/listening")->getBool())) {
        if (binary) std::cout << "Binary TCP msgpack://127.0.0.1:11000" << std::endl;
        std::cout << "HTTP http://127.0.0.1:12199  WebSocket ws://127.0.0.1:12198/ws" << std::endl;
        code = ve::entry::run();
    } else {
        std::cerr << "Could not open all requested ports. Stop any other example server.\n";
    }
    ve::entry::deinit();
    return code;
}
