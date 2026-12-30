#include "../util/server_util.h"
#include "ve/core/res.h"
#include "ve/core/schema.h"

namespace ve::service {

class ServiceModule : public Module
{
public:
    std::shared_ptr<ServerRuntime> runtime()
    {
        // A console or outbound client alone needs no listening threads.
        std::call_once(_start, [this] { _runtime = std::make_shared<ServerRuntime>(); });
        return _runtime;
    }

private:
    void init() override
    {
        if (!find("customize")) data()->set("customize", false);
        if (data()->get("customize").toBool()) {
            data()->remove("default");
            return;
        }
        if (find("default")) return;

        Data reference;
        schema::JsonS::toData(&reference, std::string(res::read("ve/ve_full.json")));
        auto* defaults = reference.find("modules/ve/service/default");
        if (!defaults) {
            veLogE << "[ve/service] Missing service defaults in ve_full.json";
            entry::requestQuit(2);
            return;
        }
        data()->insert(defaults);
    }

    void prepare() override
    {
        auto* defaults = find("default");
        if (!defaults) return;

        // Child modules have applied their options. Keep explicit listeners
        // when a remote console omits the default ones.
        if (auto* terminal = module::instance("ve.service.terminal")) {
            auto* config = terminal->data();
            const bool enabled = config->get("enable").toBool(defaults->get("terminal/enable").toBool(true));
            const auto mode = config->get("client/mode").toString(defaults->get("terminal/client/mode").toString());
            if (enabled && mode == "tcp") {
                defaults->erase("node/server");
                defaults->erase("terminal/server");
            }
        }
        for (auto* branch : *defaults) {
            if (auto* service = module::instance(name() + VE_FACTORY_KEY_SEP + branch->name()))
                service->data()->copy(branch, Data::COPY_INSERT);
        }
        data()->remove("default");
    }

    void deinit() override
    {
        if (_runtime) {
            _runtime->shutdown();
            _runtime.reset();
        }
    }

    std::once_flag _start;
    std::shared_ptr<ServerRuntime> _runtime;
};

std::shared_ptr<ServerRuntime> serverRuntime()
{
    if (auto* mod = module::instance<ServiceModule>("ve.service")) {
        if (auto rt = mod->runtime()) return rt;
    }
    static std::mutex mtx;
    static std::weak_ptr<ServerRuntime> fallback;
    std::lock_guard<std::mutex> lock(mtx);
    auto rt = fallback.lock();
    if (!rt) {
        rt = std::make_shared<ServerRuntime>();
        fallback = rt;
    }
    return rt;
}

} // namespace ve::service

VE_REGISTER_PRIORITY_MODULE(ve.service, ve::service::ServiceModule, 50)
