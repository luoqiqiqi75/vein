// ----------------------------------------------------------------------------
// schema.cpp — Format export/import implementations and runtime registry
// ----------------------------------------------------------------------------
#include "ve/core/schema.h"
#include "ve/core/data.h"
#include "ve/core/impl/json.h"
#include "ve/core/impl/bin.h"
#include "ve/core/impl/xml.h"
#include "ve/core/impl/md.h"
#include "impl/export_children.h"

namespace ve {

// ============================================================================
// JsonS
// ============================================================================

namespace schema {

JsonS::ExportOptions JsonS::ExportOptions::fromData(const Data* opts)
{
    ExportOptions o;
    if (!opts) return o;
    o.indent         = opts->get("indent").toInt(o.indent);
    o.auto_ignore    = opts->get("auto_ignore").toBool(o.auto_ignore);
    o.newline        = opts->get("newline").toString(o.newline);
    o.tail           = opts->get("tail").toString(o.tail);
    o.depth          = opts->get("depth").toInt(o.depth);
    o.decimal_places = opts->get("decimal_places").toInt(o.decimal_places);
    o.zero_epsilon   = opts->get("zero_epsilon").toDouble(o.zero_epsilon);
    return o;
}

static impl::json::ExportOpts toJsonImplOpts(const JsonS::ExportOptions& options)
{
    impl::json::ExportOpts o;
    o.indent         = options.indent;
    o.auto_ignore    = options.auto_ignore;
    o.newline        = options.newline;
    o.tail           = options.tail;
    o.depth          = options.depth;
    o.decimal_places = options.decimal_places;
    o.zero_epsilon   = options.zero_epsilon;
    return o;
}

std::string JsonS::fromNode(const Data* d, int indent)
{
    ExportOptions o;
    o.indent = indent;
    return fromNode(d, o);
}

std::string JsonS::fromNode(const Data* d, const JsonS::ExportOptions& options)
{
    return impl::json::exportTree(d, toJsonImplOpts(options));
}

std::string JsonS::fromNode(const Asset* a, int indent)
{
    ExportOptions o;
    o.indent = indent;
    return fromNode(a, o);
}

std::string JsonS::fromNode(const Asset* a, const JsonS::ExportOptions& options)
{
    return impl::json::exportTree(a, toJsonImplOpts(options));
}

bool JsonS::toData(Data* d, const std::string& data)
{
    return impl::json::importTree(d, data);
}

bool JsonS::toData(Data* d, const std::string& data, int copy_flags)
{
    return impl::json::importTree(d, data, copy_flags);
}

Asset::Pack JsonS::toAsset(const std::string& data, bool with_checksum, bool auto_ignore)
{
    Data tmp;
    if (!impl::json::importTree(&tmp, data)) return {};
    return Asset::fromData(&tmp, with_checksum, auto_ignore);
}

// ============================================================================
// BinS
// ============================================================================

BinS::ExportOptions BinS::ExportOptions::fromData(const Data* opts)
{
    ExportOptions out;
    if (!opts) return out;
    if (auto* n = opts->find("auto_ignore")) out.auto_ignore = n->getBool(out.auto_ignore);
    if (auto* n = opts->find("compress"))    out.compress    = n->getBool(out.compress);
    if (auto* n = opts->find("checksum"))    out.checksum    = n->getBool(out.checksum);
    return out;
}

Bytes BinS::fromNode(const Data* d)
{
    return impl::bin::exportTree(d);
}

Bytes BinS::fromNode(const Data* d, const BinS::ExportOptions& options)
{
    return impl::bin::exportTree(d, options.auto_ignore, options.compress, options.checksum);
}

Bytes BinS::fromNode(const Asset* a)
{
    return impl::bin::exportTree(a);
}

Bytes BinS::fromNode(const Asset* a, const BinS::ExportOptions& options)
{
    return impl::bin::exportTree(a, options.auto_ignore, options.compress, options.checksum);
}

bool BinS::toData(Data* d, const uint8_t* data, size_t len)
{
    return impl::bin::importTree(d, data, len);
}

bool BinS::toData(Data* d, const uint8_t* data, size_t len, int copy_flags)
{
    return impl::bin::importTree(d, data, len, copy_flags);
}

Asset::Pack BinS::toAsset(const uint8_t* data, size_t len)
{
    return Asset::fromBytes(data, len);
}

// ============================================================================
// XmlS
// ============================================================================

XmlS::ExportOptions XmlS::ExportOptions::fromData(const Data* opts)
{
    ExportOptions o;
    if (!opts) return o;
    o.indent      = opts->get("indent").toInt(o.indent);
    o.auto_ignore = opts->get("auto_ignore").toBool(o.auto_ignore);
    o.newline     = opts->get("newline").toString(o.newline);
    o.tail        = opts->get("tail").toString(o.tail);
    o.depth       = opts->get("depth").toInt(o.depth);
    return o;
}

static impl::xml::ExportOpts toXmlImplOpts(const XmlS::ExportOptions& options)
{
    impl::xml::ExportOpts o;
    o.indent      = options.indent;
    o.auto_ignore = options.auto_ignore;
    o.newline     = options.newline;
    o.tail        = options.tail;
    o.depth       = options.depth;
    return o;
}

std::string XmlS::fromNode(const Data* d, int indent)
{
    ExportOptions o;
    o.indent = indent;
    return fromNode(d, o);
}

std::string XmlS::fromNode(const Data* d, const XmlS::ExportOptions& options)
{
    return impl::xml::exportTree(d, toXmlImplOpts(options));
}

std::string XmlS::fromNode(const Asset* a, int indent)
{
    ExportOptions o;
    o.indent = indent;
    return fromNode(a, o);
}

std::string XmlS::fromNode(const Asset* a, const XmlS::ExportOptions& options)
{
    return impl::xml::exportTree(a, toXmlImplOpts(options));
}

bool XmlS::toData(Data* d, const std::string& data)
{
    return impl::xml::importTree(d, data);
}

bool XmlS::toData(Data* d, const std::string& data, int copy_flags)
{
    return impl::xml::importTree(d, data, copy_flags);
}

Asset::Pack XmlS::toAsset(const std::string& data, bool with_checksum, bool auto_ignore)
{
    Data tmp;
    if (!impl::xml::importTree(&tmp, data)) return {};
    return Asset::fromData(&tmp, with_checksum, auto_ignore);
}

// ============================================================================
// VarS
// ============================================================================

Var::Type VarS::containerType(const Data* d)
{
    const auto [children, names] = d->capacity();
    if (names >= 0) return Var::DICT;
    return children >= 0 ? Var::LIST : Var::NONE;
}

template<typename NodeT>
static Var nodeToVarImpl(const NodeT* d, const VarS::ExportOptions& options, int current_depth = 0)
{
    if (!d) return Var();

    auto leafVar = [&](bool truncated) -> Var {
        const Var v = d->get();
        if (!v.isNull()) return v;
        if (truncated && !d->empty()) {
            for (const auto* c : impl::exportChildren(d)) {
                if (!c) continue;
                const auto nm = c->name();
                if (options.auto_ignore && !nm.empty() && nm[0] == '_') continue;
                return nm.empty() ? Var(Var::ListV{}) : Var(Var::DictV{});
            }
        }
        Var::Type t;
        if constexpr (std::is_same_v<NodeT, Data>) t = VarS::containerType(d);
        else t = d->type();
        if (t == Var::DICT) return Var(Var::DictV{});
        if (t == Var::LIST) return Var(Var::ListV{});
        return Var();
    };

    if (options.depth >= 0 && current_depth >= options.depth) {
        return leafVar(true);
    }

    const auto visible_children = impl::visibleChildren(d, options.auto_ignore);
    const int nch = visible_children.sizeAsInt();
    if (nch == 0) {
        return leafVar(false);
    }

    // First child has empty name => List
    if (visible_children[0]->name().empty()) {
        Var::ListV list;
        list.reserve(nch);
        for (auto* c : visible_children) {
            list.push_back(nodeToVarImpl(c, options, current_depth + 1));
        }
        return Var(std::move(list));
    }

    // Otherwise => Dict
    Var::DictV dict;
    const Var self_val = d->get();
    if (!self_val.isNull()) {
        dict["_value"] = self_val;
    }

    Strings names;
    Hash<const NodeT*> first_by_name;
    Vector<const NodeT*> anonymous_children;
    for (auto* child : visible_children) {
        auto nm_sv = child->name();
        if (nm_sv.empty()) {
            anonymous_children.push_back(child);
            continue;
        }
        std::string nm(nm_sv);
        if (!first_by_name.count(nm)) {
            first_by_name[nm] = child;
            names.push_back(std::move(nm));
        }
    }

    for (auto& nm : names) {
        dict[nm] = nodeToVarImpl(first_by_name[nm], options, current_depth + 1);
    }

    if (!anonymous_children.empty()) {
        Var::ListV list;
        list.reserve(anonymous_children.size());
        for (auto* c : anonymous_children) {
            list.push_back(nodeToVarImpl(c, options, current_depth + 1));
        }
        dict[""] = Var(std::move(list));
    }

    return Var(std::move(dict));
}

Var VarS::fromNode(const Data* d)
{
    return fromNode(d, VarS::ExportOptions{});
}

Var VarS::fromNode(const Data* d, const VarS::ExportOptions& options)
{
    return nodeToVarImpl(d, options);
}

Var VarS::fromNode(const Asset* a)
{
    return fromNode(a, VarS::ExportOptions{});
}

Var VarS::fromNode(const Asset* a, const VarS::ExportOptions& options)
{
    return nodeToVarImpl(a, options);
}

static void resetDataContent(Data* d)
{
    if (!d) return;
    d->clear();
    d->set(Var());
}

static void clearAnonymousChildren(Data* d)
{
    if (!d) return;
    for (int i = d->count() - 1; i >= 0; --i) {
        auto* child = d->child(i);
        if (child && child->name().empty())
            d->remove(child);
    }
}

static Data* ensureSchemaChild(Data* d, const std::string& key)
{
    if (!d) return nullptr;

    while (d->count(key) > 1)
        d->remove(key, d->count(key) - 1);

    if (auto* child = d->child(key)) {
        resetDataContent(child);
        return child;
    }
    return d->append(key);
}

static void varToDataImpl(const Var& var, Data* d)
{
    if (!d) return;

    if (var.type() == Var::DICT) {
        const auto& dict = var.toDict();
        d->reserve(static_cast<int>(dict.size()), static_cast<int>(dict.size()));
        for (auto& kv : dict) {
            if (kv.first == "_value") {
                d->set(kv.second);
            } else if (kv.first.empty()) {
                clearAnonymousChildren(d);
                if (kv.second.type() == Var::LIST) {
                    for (auto& elem : kv.second.toList()) {
                        varToDataImpl(elem, d->append());
                    }
                }
            } else {
                Data* c = ensureSchemaChild(d, kv.first);
                if (!c) continue;
                varToDataImpl(kv.second, c);
            }
        }
    } else if (var.type() == Var::LIST) {
        const auto& list = var.toList();
        d->reserve(static_cast<int>(list.size()));
        for (auto& elem : list) {
            varToDataImpl(elem, d->append());
        }
    } else {
        d->set(var);
    }
}

bool VarS::toData(Data* d, const Var& data)
{
    return toData(d, data, Data::COPY_DEFAULT);
}

bool VarS::toData(Data* d, const Var& data, int copy_flags)
{
    if (!d) return false;
    Data parsed("var_import");
    varToDataImpl(data, &parsed);
    d->copy(&parsed, copy_flags);
    return true;
}

Asset::Pack VarS::toAsset(const Var& data, bool with_checksum, bool auto_ignore)
{
    Data tmp;
    varToDataImpl(data, &tmp);
    return Asset::fromData(&tmp, with_checksum, auto_ignore);
}

// ============================================================================
// MdS
// ============================================================================

MdS::ExportOptions MdS::ExportOptions::fromData(const Data* opts)
{
    ExportOptions o;
    if (!opts) return o;
    o.auto_ignore = opts->get("auto_ignore").toBool(o.auto_ignore);
    o.depth       = opts->get("depth").toInt(o.depth);
    return o;
}

std::string MdS::fromNode(const Data* d)
{
    return fromNode(d, ExportOptions{});
}

std::string MdS::fromNode(const Data* d, const MdS::ExportOptions& options)
{
    return impl::md::exportTree(d, options.auto_ignore, options.depth);
}

std::string MdS::fromNode(const Asset* a)
{
    return fromNode(a, ExportOptions{});
}

std::string MdS::fromNode(const Asset* a, const MdS::ExportOptions& options)
{
    return impl::md::exportTree(a, options.auto_ignore, options.depth);
}

bool MdS::toData(Data* d, const std::string& data)
{
    return impl::md::importTree(d, data);
}

bool MdS::toData(Data* d, const std::string& data, int copy_flags)
{
    return impl::md::importTree(d, data, copy_flags);
}

Asset::Pack MdS::toAsset(const std::string& data, bool with_checksum, bool auto_ignore)
{
    Data tmp;
    if (!impl::md::importTree(&tmp, data)) return {};
    return Asset::fromData(&tmp, with_checksum, auto_ignore);
}

// ============================================================================
// Runtime format registry
// ============================================================================

static Hash<SchemaFormatHandler>& formatRegistry()
{
    static Hash<SchemaFormatHandler> registry;
    return registry;
}

// Auto-register built-in formats
static struct BuiltinFormatRegistrar {
    BuiltinFormatRegistrar() {
        // json
        registerSchemaFormat("json", {
            [](const Data* n, const Data* o) { return JsonS::fromData(n, JsonS::ExportOptions::fromData(o)); },
            [](Data* n, const std::string& d) { return impl::json::importTree(n, d); },
            [](const Asset* a, const Data* o) { return JsonS::fromAsset(a, JsonS::ExportOptions::fromData(o)); },
            [](const std::string& d) { return JsonS::toAsset(d); }
        });
        // xml
        registerSchemaFormat("xml", {
            [](const Data* n, const Data* o) { return XmlS::fromData(n, XmlS::ExportOptions::fromData(o)); },
            [](Data* n, const std::string& d) { return impl::xml::importTree(n, d); },
            [](const Asset* a, const Data* o) { return XmlS::fromAsset(a, XmlS::ExportOptions::fromData(o)); },
            [](const std::string& d) { return XmlS::toAsset(d); }
        });
        // md
        registerSchemaFormat("md", {
            [](const Data* n, const Data* o) { return MdS::fromData(n, MdS::ExportOptions::fromData(o)); },
            [](Data* n, const std::string& d) { return impl::md::importTree(n, d); },
            [](const Asset* a, const Data* o) { return MdS::fromAsset(a, MdS::ExportOptions::fromData(o)); },
            [](const std::string& d) { return MdS::toAsset(d); }
        });
        registerSchemaFormat("dump", {
            [](const Data* n, const Data* o) { return n->dump(o ? o->get("depth").toInt(-1) : -1); },
            {},
            [](const Asset* a, const Data* o) { return a->dump(o ? o->get("depth").toInt(-1) : -1); },
            {}
        });
        // bin: unified VEBN flat indexed binary (optional transparent gzip)
        registerSchemaFormat("bin", {
            [](const Data* n, const Data* o) {
                auto bytes = BinS::fromData(n, BinS::ExportOptions::fromData(o));
                return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
            },
            [](Data* n, const std::string& d) {
                return impl::bin::importTree(n, reinterpret_cast<const uint8_t*>(d.data()), d.size());
            },
            [](const Asset* a, const Data* o) {
                auto bytes = BinS::fromAsset(a, BinS::ExportOptions::fromData(o));
                return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
            },
            [](const std::string& d) {
                return BinS::toAsset(reinterpret_cast<const uint8_t*>(d.data()), d.size());
            }
        });
    }
} _builtinFormatRegistrar;

void registerSchemaFormat(const std::string& name, SchemaFormatHandler handler)
{
    formatRegistry()[name] = std::move(handler);
}

bool hasSchemaFormat(const std::string& name)
{
    return formatRegistry().count(name) > 0;
}

std::vector<std::string> schemaFormatNames()
{
    std::vector<std::string> names;
    for (auto& [k, _] : formatRegistry())
        names.push_back(k);
    return names;
}

std::string schemaFromNode(const std::string& name, const Data* d, const Data* opts)
{
    if (!d) return {};
    auto& reg = formatRegistry();
    auto it = reg.find(name);
    return (it == reg.end() || !it->second.fromDataFn) ? std::string() : it->second.fromDataFn(d, opts);
}

std::string schemaFromNode(const std::string& name, const Asset* a, const Data* opts)
{
    if (!a) return {};
    auto& reg = formatRegistry();
    auto it = reg.find(name);
    if (it == reg.end()) return {};
    if (it->second.fromAssetFn) return it->second.fromAssetFn(a, opts);
    if (!it->second.fromDataFn) return {};
    Data tmp;
    tmp.fromAsset(a);
    return it->second.fromDataFn(&tmp, opts);
}

bool schemaToData(const std::string& name, Data* d, const std::string& data)
{
    auto& reg = formatRegistry();
    auto it = reg.find(name);
    return it != reg.end() && it->second.toDataFn && it->second.toDataFn(d, data);
}

Asset::Pack schemaToAsset(const std::string& name, const std::string& data)
{
    auto& reg = formatRegistry();
    auto it = reg.find(name);
    if (it == reg.end()) return {};
    if (it->second.toAssetFn) return it->second.toAssetFn(data);
    if (!it->second.toDataFn) return {};
    Data tmp;
    if (!it->second.toDataFn(&tmp, data)) return {};
    return Asset::fromData(&tmp);
}

} // namespace schema
} // namespace ve
