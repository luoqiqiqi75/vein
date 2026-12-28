// ----------------------------------------------------------------------------
// module.h — Module lifecycle and registration
// ----------------------------------------------------------------------------
// Copyright (c) 2023-present Thilo and VersatileEngine contributors.
// SPDX-License-Identifier: MIT
// See LICENSE file in the project root for full license information.
// ----------------------------------------------------------------------------

#pragma once

#include "factory.h"

namespace ve {

enum ModuleSignal : Object::SignalT {
    MODULE_STATE_ABOUT_TO_CHANGE    = 0xFFFF'FFE0,
    MODULE_STATE_CHANGED            = 0xFFFF'FFE1
};

// Lifecycle (driven by ve::entry):
//   parents first:  ctor -> init() -> prepare()
//   children first: ready() -> deinit() -> dtor
// Module key "a.b" maps to /a/b; siblings load by ascending priority (default 100).
class VE_API Module : public Object, public DataRef
{
public:
    enum State : int {
        NONE    = 0x0f00 | 0x00,
        INIT    = 0x0f00 | 0x10,
        PREPARE = 0x0f00 | 0x40,
        READY   = 0x0f00 | 0x80,
        DEINIT  = 0x0f00 | 0xf0
    };

public:
    Module(const std::string& name, Data* module_d);
    Module(const std::string& name);
    Module();
    ~Module();

    Data* data() const { return node(); }
    Data* data(std::string_view key, char path_sep = VE_NODE_PATH_SEP, char key_sep = VE_NODE_KEY_SEP) const { return node(key, path_sep, key_sep); }
    Data* data(std::string_view key, char path_sep = VE_NODE_PATH_SEP, char key_sep = VE_NODE_KEY_SEP) { return node(key, path_sep, key_sep); }

    State state() const;

    template<State s> void exeState();

protected:
    // Hook conventions:
    //   ctor:    read data() config, allocate own resources (no cross-module deps)
    //   init:    set up Data subtrees, register commands (parent before child)
    //   prepare: resolve peer modules, connect signals (parent before child)
    //   ready:   start services/timers, subscribe (child before parent)
    //   deinit:  stop services/timers, disconnect (child before parent)
    virtual void init();
    virtual void prepare();
    virtual void ready();
    virtual void deinit();

private:
    VE_DECLARE_PRIVATE
};

template<> VE_API void Module::exeState<Module::INIT>();
template<> VE_API void Module::exeState<Module::PREPARE>();
template<> VE_API void Module::exeState<Module::READY>();
template<> VE_API void Module::exeState<Module::DEINIT>();

namespace module {

// Global module factory (ve/factory/module). The single source of truth for
// module registration and instance lookup.
VE_API Factory& factory();

inline Module* instance(const std::string& key)
{
    auto* nd = factory().data(key, VE_FACTORY_KEY_SEP);
    if (!nd) return nullptr;
    if (auto* inst = nd->find("instance"))
        return static_cast<Module*>(inst->get().toPointer());
    return nullptr;
}

template<typename T>
inline std::enable_if_t<std::is_base_of_v<Module, T>, T*> instance(const std::string& key)
{
    return static_cast<T*>(instance(key));
}

namespace impl {
VE_API void setConstructingKey(const std::string& key);
}

template<class C>
inline std::enable_if_t<std::is_base_of_v<Module, C>> reg(
    const std::string& key, int priority = 100, int ver = 0)
{
    auto& f = factory();
    f.reg(key, Var::callable([=]() -> Module* {
        impl::setConstructingKey(key);
        return new C();
    }));
    if (priority != 100) {
        auto* nd = f.data(key, VE_FACTORY_KEY_SEP);
        if (nd) nd->at("priority")->set(Var(priority));
    }
    if (ver > 0) {
        auto* nd = f.data(key, VE_FACTORY_KEY_SEP);
        if (nd) nd->at("version")->set(Var(ver));
        version::reg(key, ver);
    }
}

}

}

VE_API std::ostream& operator<< (std::ostream& os, ve::Module::State s);

#define VE_REGISTER_MODULE(Key, Class, ...) \
    namespace { int PRIVATE_VE_AUTO_RUN_FUNC() { \
        ve::module::reg<Class>(#Key, 100, ## __VA_ARGS__); \
        return 0; \
    } int PRIVATE_VE_AUTO_RUN_VAR = PRIVATE_VE_AUTO_RUN_FUNC(); /* NOLINT */ }

#define VE_REGISTER_PRIORITY_MODULE(Key, Class, ...) \
    namespace { int PRIVATE_VE_AUTO_RUN_FUNC() { \
        ve::module::reg<Class>(#Key, __VA_ARGS__); \
        return 0; \
    } int PRIVATE_VE_AUTO_RUN_VAR = PRIVATE_VE_AUTO_RUN_FUNC(); /* NOLINT */ }
