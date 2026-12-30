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
    options.set("modules/ve/service/customize", true);
    auto* server = options.at("modules/ve/service/node/server");
    auto listen = [server](const char* name, const char* transport, const char* schema, int port) {
        auto* config = server->at(name)->at("config");
        config->set("transport", transport);
        config->set("schema", schema);
        config->set("host", "127.0.0.1");
        config->set("port", port);
        config->set("max_retry", 0);
    };
    listen("http", "http", "json", 12199);
    listen("ws", "ws", "json", 12198);
    if (binary) listen("bin", "tcp", "msgpack", 11000);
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
    if (ve::d("ve/service/node/server/http/runtime/listening")->getBool() &&
        ve::d("ve/service/node/server/ws/runtime/listening")->getBool() &&
        (!binary || ve::d("ve/service/node/server/bin/runtime/listening")->getBool())) {
        if (binary) std::cout << "Binary TCP msgpack://127.0.0.1:11000" << std::endl;
        std::cout << "HTTP http://127.0.0.1:12199  WebSocket ws://127.0.0.1:12198/ws" << std::endl;
        code = ve::entry::run();
    } else {
        std::cerr << "Could not open all requested ports. Stop any other example server.\n";
    }
    ve::entry::deinit();
    return code;
}
