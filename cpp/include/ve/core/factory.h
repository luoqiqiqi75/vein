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

#ifndef VE_FACTORY_KEY_SEP
#define VE_FACTORY_KEY_SEP '.'
#endif

namespace ve {

// ============================================================================
// Factory - Data-based named callable registry
// ============================================================================
//
// Each Factory instance owns a mutable callable subtree under /ve/factory/{name}/
// and pairs with a matching read-only Asset namespace at asset:/ve/factory/{name}
// for immutable command metadata (e.g. instruction/, definitions/).
//
// Key format: caller-chosen separator (default '.', e.g. "net.http.get").
// Override the global default with -DVE_FACTORY_KEY_SEP="'/'" or pass sep at the
// call site (e.g. Factory::reg("net/info", ..., '/')).
//
class VE_API Factory : public DataRef
{
public:
    explicit Factory(const std::string& name);
    ~Factory();

    const std::string& name() const;

    Data* data() const { return node(); }
    Data* data(std::string_view key, char path_sep = VE_NODE_PATH_SEP, char key_sep = VE_NODE_KEY_SEP) const { return node(key, path_sep, key_sep); }
    Data* data(std::string_view key, char path_sep = VE_NODE_PATH_SEP, char key_sep = VE_NODE_KEY_SEP) { return node(key, path_sep, key_sep); }

    // Immutable Asset metadata namespace matching this factory ("ve/factory/{name}").
    const std::string& assetPath() const;
    std::string        assetPath(std::string_view key, char sep = VE_FACTORY_KEY_SEP) const;

    // Mount / unmount immutable metadata shards (e.g. command instructions JSON)
    // at asset:/ve/factory/{name} or at a sub-namespace asset:/ve/factory/{name}/{key}.
    bool mount(Asset::Pack&& pack);
    bool mount(std::string_view key, Asset::Pack&& pack, char sep = VE_FACTORY_KEY_SEP);
    bool unmount();
    bool unmount(std::string_view key, char sep = VE_FACTORY_KEY_SEP);

    // All registered keys in this factory.
    Strings keys() const;

    // Core registration: attach callable to an existing node, track key for enumeration.
    // Caller controls node placement explicitly.
    Data* reg(const std::string& key, Data* functor_d, Var callable, Loop* lr = nullptr);

    // Convenience: ensure node at path-resolved key, then register.
    Data* reg(const std::string& key, Var callable, Loop* lr = nullptr, char sep = VE_FACTORY_KEY_SEP)
    {
        return reg(key, data(key, sep), std::move(callable), lr);
    }

    // Typed call: Var::invoke owns argument packing, then unpack result.
    // Fallback: RetT{} when key not found or not callable.
    template<typename RetT = Var, typename... Params>
    static RetT exec(Var v, Params&&... params)
    {
        if (v.isNull() || !v.isCallable()) return RetT{};
        return v.invoke(std::forward<Params>(params)...).template as<RetT>();
    }

    template<typename RetT = Var, typename... Params>
    RetT exec(const std::string& key, Params&&... params) const
    {
        const auto* f_d = data(key, VE_FACTORY_KEY_SEP);
        return exec<RetT>(f_d ? f_d->get() : Var(), std::forward<Params>(params)...);
    }

    bool has(const std::string& key, char sep = VE_FACTORY_KEY_SEP) const
    {
        const auto* f_d = data(key, sep);
        return f_d ? f_d->get().isCallable() : false;
    }

private:
    VE_DECLARE_UNIQUE_PRIVATE
};

// ============================================================================
// ve::factory - global factory registry
// ============================================================================
//
// All factories live under /ve/factory/ in the global node tree.
// Each named factory (e.g. "cmd", "module") is a child node there.
//

namespace factory {

VE_API Data* root(); // factory root node accessor (for advanced use, e.g. custom registration patterns)

VE_API Factory& at(const std::string& name);

inline Strings keys(const std::string& name) { return at(name).keys(); }

} // namespace factory

// ============================================================================
// ve::version - named version registry (stored under /ve/factory/version/)
// ============================================================================

namespace version {

VE_API void reg(const std::string& key, const int ver);
VE_API int  number(const std::string& key);
VE_API bool check(const std::string& key, int min_api);

} // namespace version

}

#define VE_REGISTER_VERSION(Key, Ver) VE_AUTO_RUN(ve::version::reg(#Key, Ver);)
