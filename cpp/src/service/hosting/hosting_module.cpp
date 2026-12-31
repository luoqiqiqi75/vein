#include "ve/service/hosting_service.h"
#include "../../util/server_util.h"

namespace ve::service {

class HostingModule : public Module
{
    void ready() override
    {
        if (!data()->get("enable").toBool(true)) return;
        auto* http = find("server/http");
        if (!http || !http->get("enable").toBool()) return;
        if (!http->find("config/port")) http->set("config/port", 12400);
        _server = openServer<HostingServer>(http);
    }

    void deinit() override { _server.reset(); }

    std::shared_ptr<HostingServer> _server;
};

} // namespace ve::service

VE_REGISTER_PRIORITY_MODULE(ve.service.hosting, ve::service::HostingModule, 50)
