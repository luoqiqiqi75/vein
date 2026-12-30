// command.cpp - Command instance and command factory helpers

#include "ve/core/command.h"
#include "ve/core/schema.h"

#include "../util/parse.h"

#include <exception>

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
        _p->l = factory_d->get("_loop").as<Loop*>();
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
    return data() && data()->get().isCallable();
}

Command& Command::run()
{
    try {
        const Var proc = data() ? data()->get() : Var{};
        _p->r = proc.isCallable()
            ? proc.invoke(_p->ctx_d, _p->in_d, _p->out_d).as<Result>()
            : Result::fail("command invalid");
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
    const Data* n = f.entry(key);
    return n ? n->find("_instruction") : nullptr;
}

static std::string buildUsageFromSchema(const std::string& key, const Data* schema)
{
    const Data* props = schema ? schema->find("properties") : nullptr;
    if (!props) return {};

    std::unordered_set<std::string> required;
    if (const Data* req = schema->find("required"))
        for (const Data* c : *req) required.insert(c->get().toString());

    std::string built = key;
    for (const Data* p : *props) {
        std::string name(p->name());
        built += required.count(name) ? " <" + name + ">" : " [" + name + "]";
    }
    return built;
}

static bool bindFromInstruction(const Data& instr, const Strings& tokens, Data* in, std::string* err)
{
    const Data* schema = instr.find("input_schema");
    const Data* props = schema ? schema->find("properties") : nullptr;
    if (!props) return true;
    const Data* shorts = instr.find("short");

    auto find_short = [&](char c) -> const Data* {
        const std::string_view key(&c, 1);
        if (shorts) {
            if (const Data* mapped = shorts->find(key))
                if (const Data* p = props->find(mapped->getString())) return p;
        }
        return props->find(key);
    };

    auto set_prop = [&](const Data* p, const std::string& raw) {
        const std::string type_str = p->get("type").toString();
        if (type_str == "array") {
            const Var::Type item_type = schemaVarType(p->get("items/type").toString());
            in->at(p->name())->append()->set(parse::parseValueAs(raw, item_type));
            return;
        }
        const Var::Type vt = schemaVarType(type_str);
        in->set(p->name(), parse::parseValueAs(vt == Var::BOOL && raw.empty() ? "true" : raw, vt));
    };

    auto takes_value = [&](const Data* p, size_t i) -> bool {
        if (!p || i + 1 >= tokens.size() || p->get("type").toString() == "boolean") return false;
        const auto& next = tokens[i + 1];
        return next.empty() || next[0] != '-' || parse::isInt(next) || parse::isDouble(next);
    };

    Strings positional;
    std::unordered_set<std::string> bound;
    bool end_of_flags = false;
    for (size_t i = 0; i < tokens.size(); ++i) {
        const auto& a = tokens[i];
        if (end_of_flags) {
            positional.push_back(a);
            continue;
        }
        if (a == "--") {
            end_of_flags = true;
            continue;
        }
        if (a.size() > 2 && a[0] == '-' && a[1] == '-') {
            const auto eq = a.find('=', 2);
            const std::string key = (eq == std::string::npos) ? a.substr(2) : a.substr(2, eq - 2);
            const Data* p = props->find(key);
            std::string val;
            if (eq != std::string::npos) val = a.substr(eq + 1);
            else if (takes_value(p, i))  val = tokens[++i];
            if (p) {
                if (bound.insert(p->name()).second && p->get("type").toString() == "array")
                    in->at(p->name())->clear();
                set_prop(p, val);
            }
        } else if (a.size() > 1 && a[0] == '-' && !parse::isInt(a) && !parse::isDouble(a)) {
            for (size_t j = 1; j < a.size(); ++j) {
                const Data* p = find_short(a[j]);
                std::string val;
                if (j + 1 == a.size() && takes_value(p, i)) val = tokens[++i];
                if (p) {
                    if (bound.insert(p->name()).second && p->get("type").toString() == "array")
                        in->at(p->name())->clear();
                    set_prop(p, val);
                }
            }
        } else {
            positional.push_back(a);
        }
    }

    size_t pos_cursor = 0;
    for (const Data* p : *props) {
        if (pos_cursor >= positional.size()) break;
        const std::string type_str = p->get("type").toString();
        if (type_str == "boolean") continue;
        if (type_str == "array") {
            if (bound.insert(p->name()).second) in->at(p->name())->clear();
            while (pos_cursor < positional.size()) set_prop(p, positional[pos_cursor++]);
            continue;
        }
        if (bound.count(p->name())) continue;
        set_prop(p, positional[pos_cursor++]);
    }

    if (pos_cursor < positional.size()) {
        if (err) *err = "too many arguments";
        return false;
    }

    if (const Data* req = schema->find("required")) {
        for (const Data* c : *req) {
            const std::string r = c->get().toString();
            if (!in->find(r)) {
                if (err) *err = "missing required argument: " + r;
                return false;
            }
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

bool instruction(const Factory& f, const std::string& key, Data* out)
{
    bool loaded = withInstruction(f, key, [&](const Asset* instr, const Asset* root) {
        out->fromAsset(instr);
        resolveSchemas(out, root);
    });
    if (const Data* overlay = dataInstruction(f, key)) {
        out->copy(overlay);
        loaded = true;
    }
    return loaded;
}

std::string description(const Factory& f, const std::string& key)
{
    Data instr;
    instruction(f, key, &instr);
    return instr.get("description").toString();
}

std::string usage(const Data& instr, const std::string& key)
{
    std::string text = instr.get("usage").toString();
    if (text.empty()) text = buildUsageFromSchema(key, instr.find("input_schema"));
    return text.empty() ? key : text;
}

std::string usage(const Factory& f, const std::string& key)
{
    Data instr;
    instruction(f, key, &instr);
    return usage(instr, key);
}

bool bind(const Factory& f, const std::string& key, const Strings& tokens, Data* in, std::string* err)
{
    Data instr;
    instruction(f, key, &instr);
    return bindFromInstruction(instr, tokens, in, err);
}

bool bindJson(const std::string& json, Data* in, std::string* err)
{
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
