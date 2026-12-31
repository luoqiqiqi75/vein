// ----------------------------------------------------------------------------
// backend.cpp — ROS backend base methods, Factory registry helpers, env info
// ----------------------------------------------------------------------------
#include "ve/ros/backend.h"

#include <cstdlib>

namespace ve::ros {

Backend::~Backend() = default;

void Backend::info(Data* out) const
{
    out->set("key", key());
    out->set("display_name", displayName());
    out->set("transport", transport());
    out->set("available", isAvailable());
    out->set("started", isStarted());
    out->set("priority", priority());
    out->set("summary", summary());
    schema::VarS::toData(out->at("details"), Var(details()), Data::COPY_STRICT);
}

Factory& backendFactory()
{
    return ve::factory::at("ros.backend");
}

Data* registerBackend(const std::string& key, BackendFactoryFn creator, const BackendMeta& meta)
{
    if (key.empty() || !creator) return nullptr;
    Data* node = backendFactory().reg(key, Var::callable(std::move(creator)));
    if (!node) return nullptr;
    node->set("display_name", meta.display_name.empty() ? key : meta.display_name);
    node->set("transport", meta.transport);
    node->set("priority", meta.priority);
    node->set("summary", meta.summary);
    return node;
}

bool unregisterBackend(const std::string& key)
{
    if (key.empty()) return false;
    return backendFactory().unregAll(key);
}

BackendPtr createBackend(const std::string& key)
{
    if (key.empty()) return {};
    return BackendPtr(backendFactory().exec<Backend*>(key));
}

std::string env(const std::string& name, const std::string& def)
{
    if (name.empty()) return def;
#if defined(_WIN32)
    char* value = nullptr;
    std::size_t len = 0;
    if (_dupenv_s(&value, &len, name.c_str()) != 0 || !value) return def;
    std::string out(value);
    std::free(value);
    return out;
#else
    const char* value = std::getenv(name.c_str());
    return value ? std::string(value) : def;
#endif
}

void envInfo(Data* out)
{
    out->set("ROS_DOMAIN_ID", env("ROS_DOMAIN_ID", "0"));
    out->set("RMW_IMPLEMENTATION", env("RMW_IMPLEMENTATION"));
    out->set("FASTRTPS_DEFAULT_PROFILES_FILE", env("FASTRTPS_DEFAULT_PROFILES_FILE"));
    out->set("CYCLONEDDS_URI", env("CYCLONEDDS_URI"));
    out->set("ROS_AUTOMATIC_DISCOVERY_RANGE", env("ROS_AUTOMATIC_DISCOVERY_RANGE"));
    out->set("VE_ROS_BACKEND", env("VE_ROS_BACKEND"));
}

} // namespace ve::ros
