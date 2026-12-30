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
        if (_server) bindProxyTargets();
    }

    void deinit() override { _server.reset(); }
    void bindProxyTargets();

    std::shared_ptr<HostingServer> _server;
};

void HostingModule::bindProxyTargets()
{
    Data* mounts_d = find("server/http/config/mounts");
    if (!mounts_d) return;

    for (Data* mount : mounts_d->children()) {
        std::string prefix = mount->get("prefix").toString("/");
        Data* proxy_d = mount->find("proxy");
        if (!proxy_d) continue;

        for (Data* rule : proxy_d->children()) {
            std::string pfx = rule->get("prefix").toString();
            if (pfx.empty()) continue;

            Data* target_d = rule->find("target");
            if (!target_d) continue;

            target_d->onChanged(this, [this, prefix, pfx](const Var& newVal, const Var&) {
                if (_server) {
                    _server->updateMountProxy(prefix, pfx, newVal.toString());
                }
            });
        }
    }
}

} // namespace ve::service

VE_REGISTER_PRIORITY_MODULE(ve.service.hosting, ve::service::HostingModule, 50)
