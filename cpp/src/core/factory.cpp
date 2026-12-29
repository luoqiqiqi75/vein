// factory.cpp - ve::Factory, ve::factory::, ve::version::
#include "ve/core/factory.h"
#include "ve/core/data.h"

namespace ve {

struct Factory::Private
{
    std::string name;
    std::string asset_path;
};

Factory::Factory(const std::string& name)
    : DataRef(factory::root(), name)
    , _p(std::make_unique<Private>())
{
    _p->name = Data::normalize(name);
    _p->asset_path = _p->name.empty() ? "ve/factory" : "ve/factory/" + _p->name;
}

Factory::~Factory() = default;

const std::string& Factory::name() const { return _p->name; }
const std::string& Factory::assetPath() const { return _p->asset_path; }

std::string Factory::assetPath(std::string_view key, char sep) const
{
    std::string sub = Asset::normalize(key, sep);
    return sub.empty() ? assetPath() : assetPath() + "/" + sub;
}

bool Factory::mount(Asset::Pack&& pack)
{
    return asset::mount(assetPath(), std::move(pack));
}

bool Factory::mount(std::string_view key, Asset::Pack&& pack, char sep)
{
    return asset::mount(assetPath(key, sep), std::move(pack));
}

bool Factory::unmount()
{
    return asset::unmount(assetPath());
}

bool Factory::unmount(std::string_view key, char sep)
{
    return asset::unmount(assetPath(key, sep));
}

Strings Factory::keys() const { return keys(VE_FACTORY_KEY_SEP); }

Strings Factory::keys(char sep) const
{
    Strings result;
    std::string key;
    auto collect = [&](auto& visit, const Data* parent) -> void {
        const auto prefix = key.size();
        for (const auto& child : parent->childEntries()) {
            // A literal separator in a child name cannot round-trip through entry().
            if (child.key.find(sep) != std::string::npos) continue;
            if (prefix) key += sep;
            key += child.key;
            if (child.data->get().isCallable()) result.push_back(key);
            if (!child.data->empty()) visit(visit, child.data);
            key.resize(prefix);
        }
    };
    if (const auto* root = data()) collect(collect, root);
    return result;
}

Data* Factory::reg(const std::string&, Data* node, Var callable, Loop* lr)
{
    if (!node) return nullptr;

    if (lr) node->set("loop", Var::ptr(lr));
    else if (auto* binding = node->find("loop"); binding && binding->get().isPointer())
        binding->set(Var{});
    node->set(std::move(callable));
    return node;
}


// ============================================================================
// factory:: namespace
// ============================================================================

namespace factory {

Data* root() { return d("ve/factory"); }

Factory& at(const std::string& name)
{
    static auto& s_factories = *new Dict<Factory*>();
    const auto path = Data::normalize(name);
    auto* f = s_factories.value(path, nullptr);
    if (!f) {
        f = new Factory(path);
        s_factories[path] = f;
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
    if (auto* node = factory::at("version").at(Data::normalize(key, VE_FACTORY_KEY_SEP))) node->set(ver);
}

int number(const std::string& key)
{
    const auto* node = factory::at("version").entry(key);
    const auto value = node ? node->get() : Var{};
    return value.isInt() ? value.toInt() : 0;
}

bool check(const std::string& key, int min_api)
{
    return number(key) >= min_api;
}

} // namespace version

} // namespace ve
