// ----------------------------------------------------------------------------
// factory.h — Factory and version registry
// ----------------------------------------------------------------------------
// Copyright (c) 2023-present Thilo and VersatileEngine contributors.
// SPDX-License-Identifier: MIT
// See LICENSE file in the project root for full license information.
// ----------------------------------------------------------------------------

#pragma once

#include "data.h"
#include "loop.h"

#include <utility>

#ifndef VE_FACTORY_KEY_SEP
#define VE_FACTORY_KEY_SEP '.'
#endif

namespace ve {

// ============================================================================
// Factory - Data-based named callable registry
// ============================================================================
//
// A factory borrows the Data node at /ve/factory/{name}.
// Immutable Asset metadata uses the same path.
//
// Key format: caller-chosen separator (default '.', e.g. "net.http.get").
// Override the global default with -DVE_FACTORY_KEY_SEP="'/'" or pass sep at the
// call site (e.g. f.reg("net:info", fn, nullptr, ':')).
//
class VE_API Factory : public DataRef
{
public:
    explicit Factory(const std::string& name);
    ~Factory();

    const std::string& name() const;

    Data* entry(std::string_view key, char sep = VE_FACTORY_KEY_SEP) const { return find(Data::normalize(key, sep)); }

    // Immutable Asset metadata namespace matching this factory ("ve/factory/{name}").
    const std::string& assetPath() const;
    std::string        assetPath(std::string_view key, char sep = VE_FACTORY_KEY_SEP) const;

    // Mount / unmount immutable metadata shards (e.g. command instructions JSON)
    // at asset:/ve/factory/{name} or at a sub-namespace asset:/ve/factory/{name}/{key}.
    bool mount(Asset::Pack&& pack);
    bool mount(std::string_view key, Asset::Pack&& pack, char sep = VE_FACTORY_KEY_SEP);
    bool unmount();
    bool unmount(std::string_view key, char sep = VE_FACTORY_KEY_SEP);

    // Callable descendants in Data tree order. A callable can also be a namespace.
    Strings keys() const;
    Strings keys(char sep) const;

    // Within a factory, the latest registration at a given path takes effect.
    // Each dispatcher defines the lookup order across independent factories.
    Data* reg(const std::string& key, Data* functor_d, Var callable, Loop* lr = nullptr);

    Data* reg(const std::string& key, Var callable, Loop* lr = nullptr, char sep = VE_FACTORY_KEY_SEP)
    {
        return reg(key, at(Data::normalize(key, sep)), std::move(callable), lr);
    }

    // Unregister one callable entry and prune empty non-callable ancestors; Asset stays mounted.
    bool unreg(std::string_view key, char sep = VE_FACTORY_KEY_SEP);

    // Unregister an entire subtree (or whole factory when key is empty) and unmount its Asset shard.
    bool unregAll(std::string_view key = {}, char sep = VE_FACTORY_KEY_SEP);

    // Typed call: Var::invoke owns argument packing, then unpack result.
    // Fallback: RetT{} when key not found or not callable.
    template<typename RetT = Var, typename... Params>
    static RetT exec(Var v, Params&&... params)
    {
        if (!v.isCallable()) return RetT{};
        return v.invoke(std::forward<Params>(params)...).template as<RetT>();
    }

    // Match string literals directly so they cannot also convert to Var.
    template<typename RetT = Var, typename... Params, typename Key>
    std::enable_if_t<std::is_convertible_v<const Key&, std::string_view>, RetT>
    exec(const Key& key, Params&&... params) const
    {
        const auto* f_d = entry(key);
        return exec<RetT>(f_d ? f_d->get() : Var(), std::forward<Params>(params)...);
    }

    bool has(const std::string& key, char sep = VE_FACTORY_KEY_SEP) const
    {
        const auto* f_d = entry(key, sep);
        return f_d && f_d->get().isCallable();
    }

private:
    VE_DECLARE_UNIQUE_PRIVATE
};

// ============================================================================
// ve::factory - global factory registry
// ============================================================================
//
// All factories live under /ve/factory/ in the global node tree.
// Each name identifies a Data node, e.g. /ve/factory/cmd or /ve/factory/module.
//

namespace factory {

VE_API Data* root(); // factory root node accessor (for advanced use, e.g. custom registration patterns)

VE_API Factory& at(const std::string& name);

inline Strings keys(const std::string& name) { return at(name).keys(); }

} // namespace factory

// ============================================================================
// ve::version - integer values under /ve/factory/version/, shared by modules and plugins
// ============================================================================

namespace version {

VE_API void reg(const std::string& key, const int ver);
VE_API int  number(const std::string& key);
VE_API bool check(const std::string& key, int min_api);

} // namespace version

}

#define VE_REGISTER_VERSION(Key, Ver) VE_AUTO_RUN(ve::version::reg(#Key, Ver);)
