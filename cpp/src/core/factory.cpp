// factory.cpp - ve::Factory, ve::factory::, ve::version::
#include "ve/core/factory.h"
#include "ve/core/data.h"
#include "ve/core/log.h"

namespace ve {

static std::string normalizeSubpath(std::string_view key, char sep)
{
    std::string out;
    out.reserve(key.size());
    bool prev_sep = true;
    for (char ch : key) {
        if (ch == sep || ch == VE_NODE_PATH_SEP) {
            if (!prev_sep) {
                out.push_back(VE_NODE_PATH_SEP);
                prev_sep = true;
            }
        } else {
            out.push_back(ch);
            prev_sep = false;
        }
    }
    if (!out.empty() && out.back() == VE_NODE_PATH_SEP) out.pop_back();
    return out;
}

struct Factory::Private
{
    std::string name;
    std::string asset_path;
    Strings     keys;  // registered keys (caller-form, for fast enumeration)
};

Factory::Factory(const std::string& name)
    : DataRef(data::root()->at("ve/factory/" + name))   // ensure-exists at /ve/factory/{name}
    , _p(std::make_unique<Private>())
{
    _p->name = normalizeSubpath(name, VE_NODE_PATH_SEP);
    _p->asset_path = _p->name.empty() ? std::string("ve/factory") : ("ve/factory/" + _p->name);
}

Factory::~Factory() = default;

const std::string& Factory::name() const { return _p->name; }
const std::string& Factory::assetPath() const { return _p->asset_path; }

std::string Factory::assetPath(std::string_view key, char sep) const
{
    std::string sub = normalizeSubpath(key, sep);
    return sub.empty() ? _p->asset_path : (_p->asset_path + "/" + sub);
}

bool Factory::mount(Asset::Pack&& pack)
{
    return asset::mount(_p->asset_path, std::move(pack));
}

bool Factory::mount(std::string_view key, Asset::Pack&& pack, char sep)
{
    return asset::mount(assetPath(key, sep), std::move(pack));
}

bool Factory::unmount()
{
    return asset::unmount(_p->asset_path);
}

bool Factory::unmount(std::string_view key, char sep)
{
    return asset::unmount(assetPath(key, sep));
}

Strings Factory::keys() const { return _p->keys; }

Data* Factory::reg(const std::string& key, Data* functor_d, Var callable, Loop* lr)
{
    if (!functor_d) return nullptr;

    // Track the caller-form key for enumeration.
    if (auto it = std::find(_p->keys.begin(), _p->keys.end(), key); it == _p->keys.end()) {
        _p->keys.push_back(key);
    } else {
        veLogE << "<ve/factory>" << _d->name() << ": duplicate registration for key: " << key;
        return functor_d;
    }

    functor_d->set(std::move(callable));
    if (lr) functor_d->at("loop")->set(Var(static_cast<void*>(lr)));
    return functor_d;
}


// ============================================================================
// factory:: namespace
// ============================================================================

namespace factory {

Data* root() { return d("ve/factory"); }

Factory& at(const std::string& name)
{
    static auto& s_factories = *new Dict<Factory*>();
    auto f = s_factories.value(name, nullptr);
    if (!f) {
        f = new Factory(name);
        s_factories[name] = f;
    }
    return *f;
}

} // namespace factory

// ============================================================================
// version:: namespace
// ============================================================================

namespace version {

void reg(const std::string& key, const int ver)
{
    factory::at("version").reg(key, [ver] () -> int { return ver; });
}

int number(const std::string& key)
{
    return factory::at("version").exec<int>(key);
}

bool check(const std::string& key, int min_api)
{
    return number(key) >= min_api;
}

} // namespace version

} // namespace ve
