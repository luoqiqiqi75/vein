#include "ve/core/module.h"
#include "ve/core/command.h"
#include "ve/core/res.h"
#include "ve/core/schema.h"
#include "ve/entry.h"
#include "ve/service/rescue.h"
#include "../util/file_io.h"
#include "../util/session.h"
#include "platform/os.h"

#include <cstdio>
#include <filesystem>

namespace ve {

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
    }

private:
    void init() override
    {
        auto& cmd = command::factory();
        cmd.mount(schema::toAsset<schema::JsonS>(std::string(res::read("ve/core/cmd.json"))));
        command::reg(cmd, "save", save);
        command::reg(cmd, "load", load);
        command::reg(cmd, "search", search);
        if (!data()->get("config/plugin/fixed").toBool(true)) {
            cmd.mount("plugin", schema::toAsset<schema::JsonS>(std::string(res::read("ve/core/plugin.json"))));
            _plugin = command::reg(cmd, "plugin", loadPlugin);
        }
    }

    void prepare() override
    {
        // Hosts such as Qt install their main loop during init().
        if (_plugin) _plugin->set("_loop", Var::ptr(loop::main()));
    }

    Data* _plugin = nullptr;

    static Result save(Data* ctx, Data* in, Data* out);
    static Result load(Data* ctx, Data* in, Data* out);
    static Result search(Data* ctx, Data* in, Data* out);
    static Result loadPlugin(Data* ctx, Data* in, Data* out);
};

namespace {

struct SearchOpts {
    std::string pattern;
    std::string root;
    enum Mode { Contains, Glob, Exact };
    enum Target { Key, Value };
    Mode mode = Contains;
    Target target = Key;
    bool case_sensitive = false;
    int top = 100;
};

char lc(char c) { return (c >= 'A' && c <= 'Z') ? char(c - 'A' + 'a') : c; }

bool containsMatch(std::string_view needle, std::string_view hay, bool cs)
{
    if (needle.empty()) return true;
    if (needle.size() > hay.size()) return false;
    const auto n = needle.size(), m = hay.size();
    for (std::size_t i = 0; i + n <= m; ++i) {
        std::size_t k = 0;
        for (; k < n; ++k) {
            char a = hay[i + k], b = needle[k];
            if (!cs) { a = lc(a); b = lc(b); }
            if (a != b) break;
        }
        if (k == n) return true;
    }
    return false;
}

bool globMatch(std::string_view pat, std::string_view text, bool cs)
{
    // Iterative backtracking: on mismatch, jump back to last '*'.
    std::size_t p = 0, t = 0, star = std::string_view::npos, ts = 0;
    const auto pn = pat.size(), tn = text.size();
    auto eq = [&](char a, char b) {
        if (!cs) { a = lc(a); b = lc(b); }
        return a == b;
    };
    while (t < tn) {
        if (p < pn && (pat[p] == '?' || eq(pat[p], text[t]))) { ++p; ++t; }
        else if (p < pn && pat[p] == '*')                     { star = p++; ts = t; }
        else if (star != std::string_view::npos)              { p = star + 1; t = ++ts; }
        else                                                   return false;
    }
    while (p < pn && pat[p] == '*') ++p;
    return p == pn;
}

bool exactMatch(std::string_view pat, std::string_view text, bool cs)
{
    if (pat.size() != text.size()) return false;
    for (std::size_t i = 0; i < pat.size(); ++i) {
        char a = pat[i], b = text[i];
        if (!cs) { a = lc(a); b = lc(b); }
        if (a != b) return false;
    }
    return true;
}

bool matchStr(const SearchOpts& o, std::string_view s)
{
    switch (o.mode) {
        case SearchOpts::Contains: return containsMatch(o.pattern, s, o.case_sensitive);
        case SearchOpts::Glob:     return globMatch(o.pattern, s, o.case_sensitive);
        case SearchOpts::Exact:    return exactMatch(o.pattern, s, o.case_sensitive);
    }
    return false;
}

Result parseSearchOpts(Data* in, SearchOpts& o)
{
    o.pattern        = in->get("pattern").toString();
    o.root           = in->get("root").toString();
    o.case_sensitive = in->get("case_sensitive").toBool(false);
    o.top            = in->get("top").toInt(100);

    std::string mode = in->get("mode").toString();
    if      (mode.empty() || mode == "contains") o.mode = SearchOpts::Contains;
    else if (mode == "glob")                     o.mode = SearchOpts::Glob;
    else if (mode == "exact")                    o.mode = SearchOpts::Exact;
    else return Result::fail(service::ERR_INVALID, "unknown mode: " + mode);

    std::string tgt = in->get("target").toString();
    if      (tgt.empty() || tgt == "key") o.target = SearchOpts::Key;
    else if (tgt == "value")              o.target = SearchOpts::Value;
    else return Result::fail(service::ERR_INVALID, "unknown target: " + tgt);

    if (o.pattern.empty()) return Result::fail(service::ERR_INVALID, "pattern required");
    if (o.top <= 0)        return Result::fail(service::ERR_INVALID, "top must be > 0");

    if (!o.case_sensitive) {
        for (auto& c : o.pattern) c = lc(c);
    }
    return Result::ok();
}

// Iterative DFS from `start` (excluded), collect matches into `out`.
// Stops early when out.size() == o.top.
void collect(Data* start, const SearchOpts& o, std::vector<std::string>& out)
{
    // next: index of *it, so the current child sits at next - 1
    struct Frame { Data* n; Data::ChildIterator it, end; int next; };
    std::vector<Frame> stack;
    stack.reserve(16);
    stack.push_back({start, start->begin(), start->end(), 0});

    // path from the stack: each key resolved with its known index (no sibling scan)
    auto pathOf = [&stack](Data* child) {
        std::string p;
        for (std::size_t j = 0; j < stack.size(); ++j) {
            Data* c = j + 1 < stack.size() ? stack[j + 1].n : child;
            if (!p.empty()) p += VE_NODE_PATH_SEP;
            p += stack[j].n->keyOf(c, stack[j].next - 1);
        }
        return p;
    };

    while (!stack.empty() && (int)out.size() < o.top) {
        auto& top = stack.back();
        if (top.it == top.end) { stack.pop_back(); continue; }
        Data* child = *top.it;
        ++top.it;
        ++top.next;

        bool hit = false;
        if (o.target == SearchOpts::Key) {
            hit = matchStr(o, child->name());
        } else {
            auto v = child->get();
            if (!v.isNull()) hit = matchStr(o, v.toString());
        }
        if (hit) out.push_back(pathOf(child));

        if ((int)out.size() >= o.top) break;
        stack.push_back({child, child->begin(), child->end(), 0});
    }
}

// format: explicit > file extension > json; file: explicit or <name>.<format>
Result fileFormat(Data* in, const std::string& name, std::string& file, std::string& format)
{
    file = platform::expandHome(in->get("file").toString());
    format = in->get("format").toString();
    if (format.empty() && !file.empty()) {
        auto ext = std::filesystem::path(file).extension().string();
        if (ext.size() > 1) format = ext.substr(1);
        for (auto& c : format) { c = lc(c); }
    }
    if (format.empty()) format = "json";
    if (!schema::hasSchemaFormat(format)) return Result::fail(service::ERR_INVALID, "unknown format: " + format);
    if (file.empty()) file = (name.empty() ? "root" : name) + "." + format;
    return Result::ok();
}

void fileOutput(Data* out, const std::string& file, const std::string& path,
                const std::string& format, std::size_t size)
{
    out->set("file", file);
    out->set("path", path);
    out->set("format", format);
    out->set("size", static_cast<int64_t>(size));
}

} // namespace

Result CoreModule::save(Data* ctx, Data* in, Data* out)
{
    auto* s = ctx->get("_session").as<service::Session*>();
    std::string path = in->get("path").toString();
    if (!s && path.empty()) return Result::fail(service::ERR_INVALID, "path required without session");
    Data* root = s ? s->root : data::root();
    const bool abs = !path.empty() && path[0] == '/';
    Data* target = (abs ? root : (s ? s->current : root))->cd(abs ? path.substr(1) : path);
    if (!target) return Result::fail(service::ERR_NOT_FOUND, "not found: " + path);

    std::string file, format;
    if (auto r = fileFormat(in, target->name(), file, format); r.isError()) return r;

    const std::string data = schema::schemaFromData(format, target);
    if (auto r = file_io::writeBytes(file, data); r.isError()) return r;
    fileOutput(out, file, target->path(root), format, data.size());
    return Result::ok();
}

Result CoreModule::load(Data* ctx, Data* in, Data* out)
{
    auto* s = ctx->get("_session").as<service::Session*>();
    std::string path = in->get("path").toString();
    if (!s && path.empty()) return Result::fail(service::ERR_INVALID, "path required without session");
    Data* root = s ? s->root : data::root();
    const bool abs = !path.empty() && path[0] == '/';
    Data* base = abs ? root : (s ? s->current : root);
    std::string rel = abs ? path.substr(1) : path;
    Data* target = base->cd(rel);

    // target may not exist yet: default file name comes from the last path key
    std::string name;
    if (target) {
        name = target->name();
    } else {
        std::string_view key;
        int index;
        if (!Data::parseKey(std::string_view(path).substr(path.rfind('/') + 1), key, index))
            return Result::fail(service::ERR_INVALID, "invalid path: " + path);
        name = key;
    }
    std::string file, format;
    if (auto r = fileFormat(in, name, file, format); r.isError()) return r;

    std::string data;
    if (auto r = file_io::readBytes(file, data); r.isError()) return r;

    if (!target) {
        auto slash = rel.rfind('/');
        if (slash != std::string::npos) {
            if (Data* p = base->cd(rel.substr(0, slash))) target = p->at(rel.substr(slash + 1));
        }
        if (!target) target = base->at(rel);
    }
    if (!target) return Result::fail(service::ERR_INVALID, "invalid path: " + path);
    if (!schema::schemaToData(format, target, data))
        return Result::fail("import failed (" + format + ")");

    fileOutput(out, file, target->path(root), format, data.size());
    return Result::ok();
}

Result CoreModule::search(Data* ctx, Data* in, Data* out)
{
    SearchOpts o;
    if (auto r = parseSearchOpts(in, o); r.isError()) return r;

    auto* s = ctx->get("_session").as<service::Session*>();
    Data* root = s ? s->root : data::root();
    Data* start = o.root.empty() ? root : root->find(o.root);
    if (!start) return Result::fail(service::ERR_NOT_FOUND, "not found: " + o.root);

    std::vector<std::string> paths;
    paths.reserve(std::min(o.top, 64));
    collect(start, o, paths);

    Data* matches = out->at("matches");
    matches->reserve(static_cast<int>(paths.size()));
    for (auto& p : paths) matches->append()->set(p);
    out->set("count", static_cast<int64_t>(paths.size()));
    return Result::ok();
}

Result CoreModule::loadPlugin(Data*, Data* in, Data* out)
{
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

} // namespace ve

VE_REGISTER_PRIORITY_MODULE(ve.core, ve::CoreModule, 0, 1)
