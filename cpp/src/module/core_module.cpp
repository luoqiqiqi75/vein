// core_module.cpp - ve::CoreModule (ve.core)
//
// System module: crash handler (rescue), opt-in runtime plugin loading.
//   constructor: rescue setup, plugin command when config/plugin/fixed is false
//
// Log configuration lives on /ve/entry/log and is applied by ve::entry::setup()
// so the entry pipeline's own output honors it — not here.

#include "ve/core/module.h"
#include "ve/core/command.h"
#include "ve/core/log.h"
#include "ve/core/res.h"
#include "ve/core/schema.h"
#include "ve/entry.h"
#include "ve/service/rescue.h"

#include <cstdio>

namespace ve {

static Result loadPluginCmd(Data*, Data* in, Data* out)
{
    if (Data* args = in->find("args")) {
        Strings tokens;
        for (Data* token : args->children()) tokens.push_back(token->getString());
        std::string error;
        if (!command::bind(command::factory(), "plugin", tokens, in, &error)) return Result::fail(error);
    }
    const std::string path = in->get("path").toString();
    const std::string name = in->get("name").toString();
    const std::string target = !path.empty() ? path : name;
    if (target.empty()) return Result::fail("plugin name or path required");
    const bool ok = plugin::load(target, entry::verbose());
    if (ok && !plugin::loaded().empty()) {
        const auto& info = plugin::loaded().back();
        out->set("name", info.name);
        out->set("path", info.path);
        out->set("loaded", true);
        return Result::ok();
    }
    out->set("name", name);
    out->set("path", path);
    out->set("loaded", false);
    return Result::fail("failed to load plugin: " + target);
}

class CoreModule : public Module
{
public:
    CoreModule()
    {
        if (data()->get("config/rescue/enabled").toBool(true)) {
            if (!service::trySetupRescue()) {
                std::fputs("[VE] crash reporting could not be installed\n", stderr);
            }
        }
        // The plugin set is fixed at startup unless explicitly unlocked in config.
        if (!data()->get("config/plugin/fixed").toBool(true)) {
            auto& f = command::factory();
            f.mount("plugin", schema::toAsset<schema::JsonS>(std::string(res::read("ve/core/cmd.json"))));
            f.reg("plugin", Var::callable(Proc(loadPluginCmd)), loop::main());
        }
    }
};

} // namespace ve

VE_REGISTER_PRIORITY_MODULE(ve.core, ve::CoreModule, 0, 1)
