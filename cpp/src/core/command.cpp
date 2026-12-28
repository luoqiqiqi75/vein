// command.cpp - Command instance and command factory helpers

#include "ve/core/command.h"
#include "ve/core/schema.h"

#include "parse_util.h"

#include <algorithm>
#include <exception>
#include <unordered_set>

namespace ve {

struct Command::Private
{
    Loop* l = nullptr;

    Data* ctx_d = nullptr;
    Data* in_d = nullptr;
    Data* out_d = nullptr;

    Data internal_ctx_d;

    Result r;
};

Command::Command(Data* factory_d, Data* ctx_d, Data* in_d, Data* out_d) : DataRef(factory_d), _p(std::make_shared<Private>())
{
    _p->r = Result::fail(-0xff01, "command invalid");
    if (factory_d) {
        _p->l = factory_d->get("loop").as<Loop*>();
    }
    setContextDatas(ctx_d, in_d, out_d);
}

Command::~Command() = default;

Data* Command::contextData() const { return _p->ctx_d; }
Data* Command::inputData() const { return _p->in_d; }
Data* Command::outputData() const { return _p->out_d; }

Command& Command::setContextDatas(Data* ctx_d, Data* in_d, Data* out_d)
{
    _p->ctx_d = ctx_d ? ctx_d : &_p->internal_ctx_d;
    _p->in_d = in_d ? in_d : _p->ctx_d->at("in");
    _p->out_d = out_d ? out_d : _p->ctx_d->at("out");
    return *this;
}

bool Command::valid() const
{
    return data() != nullptr && data()->get().isCallable()
        && _p->ctx_d != nullptr && _p->in_d != nullptr && _p->out_d != nullptr;
}

Command& Command::run()
{
    if (!valid()) { _p->r = Result::fail("command invalid"); return *this; }
    try {
        _p->r = data()->get().invoke(_p->ctx_d, _p->in_d, _p->out_d).as<Result>();
    } catch (const std::exception& e) {
        _p->r = Result::fail(e.what());
    } catch (...) {
        _p->r = Result::fail("unknown exception");
    }
    return *this;
}

Loop* Command::loop() const { return _p->l; }
void Command::setLoop(Loop* l) { _p->l = l; }

Result Command::result() const { return _p->r; }

void Command::call(Callback cb, Loop* cb_loop) const
{
    auto task = [c = *this, cb, cb_l = cb_loop]() mutable {
        c.run(); // proc exec in l
        if (cb_l) {
            cb_l->post([cb, c]() mutable { if (cb) cb(c); }); // callback exec in loop
        } else if (cb) {
            cb(c); // callback exec in l
        }
    };
    _p->l ? _p->l->post(task) : task();
}

namespace command {

Factory& factory()
{
    return factory::at("cmd");
}

static Var::Type schemaVarType(const std::string& t)
{
    if (t == "string")  return Var::STRING;
    if (t == "integer") return Var::INT;
    if (t == "number")  return Var::DOUBLE;
    if (t == "boolean") return Var::BOOL;
    return Var::NONE;
}

static const Asset* shardRoot(const Asset* node)
{
    if (!node) return nullptr;
    while (const Asset* p = node->parent()) node = p;
    return node;
}

static std::string instructionAssetPath(const Factory& f, const std::string& key)
{
    std::string base = f.assetPath(key);
    if (base == f.assetPath()) return {};
    return base + "/instruction";
}

static const Data* dataInstruction(const Factory& f, const std::string& key)
{
    const Data* n = f.data(key, VE_FACTORY_KEY_SEP);
    return n ? n->find("instruction") : nullptr;
}

template<typename NodeT>
static std::string buildUsageFromSchema(const std::string& key, const NodeT* schema)
{
    const NodeT* props = schema ? schema->find("properties") : nullptr;
    if (!props) return {};

    std::unordered_set<std::string> required;
    if (const NodeT* req = schema->find("required"))
        for (const NodeT* c : *req) required.insert(c->get().toString());

    std::string built = key;
    for (const NodeT* p : *props) {
        std::string name(p->name());
        built += required.count(name) ? " <" + name + ">" : " [" + name + "]";
    }
    return built;
}

template<typename NodeT>
static bool bindFromSchema(const NodeT* schema, const Strings& tokens, Data* in, std::string* err)
{
    const NodeT* props = schema ? schema->find("properties") : nullptr;
    if (!props) return true;

    parse::Flags fl = parse::parseFlags(tokens, 0);

    std::unordered_set<std::string> required;
    if (const NodeT* req = schema->find("required"))
        for (const NodeT* c : *req) required.insert(c->get().toString());

    int posCursor = 0;
    for (const NodeT* p : *props) {
        std::string name(p->name());
        Var::Type vt = schemaVarType(p->get("type").toString());

        std::string raw;
        bool have = false;
        if (fl.has(name)) {
            have = true;
            raw = fl.get(name);
            if (vt == Var::BOOL && raw.empty()) raw = "true";
        } else if (posCursor < fl.posCount()) {
            have = true;
            raw = fl.pos(posCursor++);
        }
        if (have) in->set(name, parse::parseValueAs(raw, vt));
    }

    for (const auto& r : required) {
        if (!in->find(r)) {
            if (err) *err = "missing required argument: " + r;
            return false;
        }
    }
    return true;
}

bool hasInstruction(const Factory& f, const std::string& key)
{
    if (dataInstruction(f, key)) return true;
    std::string path = instructionAssetPath(f, key);
    if (path.empty()) return false;
    return asset::with(path, [](Asset*) {});
}

bool withInstruction(const Factory& f, const std::string& key,
                     const std::function<void(const Asset* instr, const Asset* root)>& fn)
{
    std::string path = instructionAssetPath(f, key);
    if (path.empty()) return false;
    return asset::with(path, [&](Asset* instr) {
        if (fn) fn(instr, shardRoot(instr));
    });
}

std::string description(const Factory& f, const std::string& key)
{
    if (const Data* di = dataInstruction(f, key)) {
        std::string desc = di->get("description").toString();
        if (!desc.empty()) return desc;
    }
    std::string desc;
    withInstruction(f, key, [&](const Asset* instr, const Asset*) {
        desc = instr->get("description").toString();
    });
    return desc;
}

std::string usage(const Factory& f, const std::string& key)
{
    const Data* di = dataInstruction(f, key);
    if (di) {
        std::string u = di->get("usage").toString();
        if (!u.empty()) return u;
        if (const Data* ds = di->find("input_schema")) {
            std::string built = buildUsageFromSchema(key, ds);
            if (!built.empty()) return built;
        }
    }
    std::string out = key;
    withInstruction(f, key, [&](const Asset* instr, const Asset* root) {
        std::string u = instr->get("usage").toString();
        if (!u.empty()) {
            out = std::move(u);
            return;
        }
        // Follow local $ref so usage matches terminal bind.
        std::string built = buildUsageFromSchema(key, inputSchema(instr, root));
        if (!built.empty()) out = std::move(built);
    });
    return out;
}

bool bind(const Factory& f, const std::string& key, const Strings& tokens, Data* in, std::string* err)
{
    if (!in) { if (err) *err = "no input node"; return false; }

    if (const Data* di = dataInstruction(f, key)) {
        if (const Data* ds = di->find("input_schema"); ds && ds->find("properties")) {
            return bindFromSchema(ds, tokens, in, err);
        }
    }

    bool ok = true;
    withInstruction(f, key, [&](const Asset* instr, const Asset* root) {
        // inputSchema() resolves #/definitions/... against the shard root so
        // instruction authors can keep JSON Schema $ref without breaking REPL bind.
        ok = bindFromSchema(inputSchema(instr, root), tokens, in, err);
    });
    return ok;
}

bool bindJson(const std::string& json, Data* in, std::string* err)
{
    if (!in) { if (err) *err = "no input node"; return false; }
    if (!schema::toData<schema::JsonS>(in, json)) {
        if (err) *err = "invalid JSON";
        return false;
    }
    return true;
}

const Asset* resolveSchema(const Asset* schema, const Asset* root, int depth)
{
    if (!schema) return nullptr;
    if (depth <= 0) return schema;

    // Prefer concrete schema when both exist.
    if (schema->find("properties")) return schema;

    const std::string ref = schema->get("$ref").toString();
    if (ref.empty()) return schema;

    // Only local document refs: #/path/to/def
    if (ref.size() < 2 || ref[0] != '#' || ref[1] != '/') return schema;
    if (!root) return schema;

    const std::string path = ref.substr(2); // definitions/foo
    const Asset* target = root->find(path);
    if (!target) return schema;

    return resolveSchema(target, root, depth - 1);
}

const Asset* inputSchema(const Asset* instr, const Asset* root, int depth)
{
    if (!instr) return nullptr;
    const Asset* schema = instr->find("input_schema");
    if (!schema) return nullptr;
    return resolveSchema(schema, root ? root : shardRoot(instr), depth);
}

const Asset* outputSchema(const Asset* instr, const Asset* root, int depth)
{
    if (!instr) return nullptr;
    const Asset* schema = instr->find("output_schema");
    if (!schema) return nullptr;
    return resolveSchema(schema, root ? root : shardRoot(instr), depth);
}

static void collectLocalRefs(const Data* node, std::vector<std::string>& queue,
                             std::unordered_set<std::string>& seen)
{
    if (!node) return;
    if (const Data* ref_d = node->find("$ref")) {
        const std::string ref = ref_d->get().toString();
        if (ref.size() > 2 && ref[0] == '#' && ref[1] == '/') {
            std::string p = ref.substr(2);
            if (seen.insert(p).second) queue.push_back(std::move(p));
        }
    }
    for (const Data* ch : *node) {
        if (ch && ch->name() != "$ref") collectLocalRefs(ch, queue, seen);
    }
}

void resolveSchemas(Data* d, const Asset* root, int depth)
{
    if (!d || !root || depth <= 0) return;

    // 1. Expand top-level $ref on input_schema / output_schema in place.
    auto expand = [&](const char* slot) {
        Data* slot_d = d->find(slot);
        if (!slot_d || slot_d->find("properties")) return;
        const std::string ref = slot_d->get("$ref").toString();
        if (ref.size() < 2 || ref[0] != '#' || ref[1] != '/') return;
        const Asset* target = root->find(ref.substr(2));
        const Asset* resolved = resolveSchema(target, root, depth - 1);
        if (!resolved) return;
        d->erase(slot);
        d->at(slot)->fromAsset(resolved);
    };
    expand("input_schema");
    expand("output_schema");

    // 2. Collect transitive nested local refs (e.g. #/definitions/... inside
    //    properties/items/oneOf) and attach them under d so describe output is
    //    self-contained without dangling pointers.
    std::vector<std::string> queue;
    std::unordered_set<std::string> seen;
    collectLocalRefs(d->find("input_schema"), queue, seen);
    collectLocalRefs(d->find("output_schema"), queue, seen);

    for (std::size_t i = 0; i < queue.size(); ++i) {
        const std::string& path = queue[i];
        const Asset* target = root->find(path);
        if (!target) continue;
        Data* dst = d->at(path);
        if (!dst) continue;
        dst->fromAsset(target);
        collectLocalRefs(dst, queue, seen);
    }
}

} // namespace command

} // namespace ve
