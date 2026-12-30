// node_commands.cpp — Node protocol operations and request dispatch

#include "node_commands.h"

#include "ve/core/data.h"
#include "ve/core/command.h"
#include "ve/core/schema.h"
#include "ve/core/pipeline.h"

namespace ve {
namespace service {

static std::string normalizePath(std::string path)
{
    while (!path.empty() && path.front() == VE_NODE_PATH_SEP) path.erase(path.begin());
    return path;
}

// ============================================================================
// Command implementations — Proc(ctx, params, data)
// ============================================================================
namespace op {

static Session* session(Data* ctx) { return ctx->get("_session").as<Session*>(); }
static Data*    root(Data* ctx)    { return session(ctx)->root; }

static Result get(Data* ctx, Data* params, Data* data)
{
    Data* r = root(ctx);
    std::string path = normalizePath(params->get("path").toString());
    Data* target = r->find(path);
    if (!target) return Result::fail(ERR_NOT_FOUND, "not found: " + path);
    data->at("value")->set(target->get());
    return Result::ok();
}

static Result set(Data* ctx, Data* params, Data* data)
{
    Data* r = root(ctx);
    Data* vn = params->find("value");
    if (!vn) return Result::fail(ERR_INVALID, "value required");
    Data* target = r->at(params->get("path").toString());
    if (!target) return Result::fail(ERR_INVALID, "invalid path");
    if (schema::VarS::containerType(vn) == Var::LIST)
        target->set(schema::VarS::fromNode(vn, {false}));
    else
        target->copy(vn);
    data->set("path", target->path(r));
    return Result::ok();
}

static Result push(Data* ctx, Data* params, Data* data)
{
    Data* r = root(ctx);
    Data* tree = params->find("tree");
    if (!tree) return Result::fail(ERR_INVALID, "tree required");
    int flags = (params->get("insert").toBool(true)   ? Data::COPY_INSERT  : 0)
              | (params->get("replace").toBool(true)  ? Data::COPY_REPLACE : 0)
              | (params->get("remove").toBool(false)  ? Data::COPY_REMOVE  : 0)
              | (params->get("update").toBool(false)  ? Data::COPY_UPDATE  : 0);
    if (params->find("flags")) flags = params->get("flags").toInt(flags);
    Data* target = r->at(params->get("path").toString());
    if (!target) return Result::fail(ERR_INVALID, "invalid path");
    target->copy(tree, flags);
    data->set("path", target->path(r));
    return Result::ok();
}

static Result pull(Data* ctx, Data* params, Data* data)
{
    Data* r = root(ctx);
    std::string path = normalizePath(params->get("path").toString());
    Data* target = r->find(path);
    if (!target) return Result::fail(ERR_NOT_FOUND, "not found: " + path);
    std::string format = params->get("format").toString();
    if (!format.empty()) {
        if (!schema::hasSchemaFormat(format)) return Result::fail(ERR_INVALID, "unknown format: " + format);
        if (format == "bin") return Result::fail(ERR_UNSUPPORTED, "bin is not a text format");
        data->set("format", format);
        data->set("text", schema::schemaFromData(format, target, params));
        return Result::ok();
    }
    data->at("tree")->copy(target, Data::COPY_DEFAULT, params->get("depth").toInt(-1));
    return Result::ok();
}

// meta fields, shared by meta and children(meta:true)
static void setMeta(Data* out, const Data* n)
{
    out->set("type", Var::typeName(n->get().type()));
    out->set("count", n->count());
}

static Result meta(Data* ctx, Data* params, Data* data)
{
    Data* r = root(ctx);
    std::string path = normalizePath(params->get("path").toString());
    Data* target = r->find(path);
    if (!target) return Result::fail(ERR_NOT_FOUND, "not found: " + path);
    setMeta(data, target);
    return Result::ok();
}

static Result children(Data* ctx, Data* params, Data* out)
{
    Data* r = root(ctx);
    std::string path = normalizePath(params->get("path").toString());
    Data* target = r->find(path);
    if (!target) return Result::fail(ERR_NOT_FOUND, "not found: " + path);
    const int offset = params->get("offset").toInt(0);
    const int limit = params->get("limit").toInt(-1);
    const bool with_value = params->get("value").toBool(false);
    const bool with_meta  = params->get("meta").toBool(false);
    Data* list = out->at("children");
    auto entries = target->childEntries(offset, limit);
    list->reserve(entries.sizeAsInt());
    for (const auto& entry : entries) {
        Data* item = list->append();
        item->set("key", entry.key);
        if (with_value) item->at("value")->set(entry.data->get());
        if (with_meta) setMeta(item, entry.data);
    }
    return Result::ok();
}

static Result erase(Data* ctx, Data* params, Data* data)
{
    Data* r = root(ctx);
    std::string path = normalizePath(params->get("path").toString());
    if (path.empty()) return Result::fail(ERR_INVALID, "cannot erase root");
    if (!r->erase(path)) return Result::fail(ERR_NOT_FOUND, "not found: " + path);
    data->set("path", path);
    return Result::ok();
}

static Result reorder(Data* ctx, Data* params, Data* data)
{
    Data* r = root(ctx);
    std::string path = normalizePath(params->get("path").toString());
    Data* target = r->find(path);
    if (!target) return Result::fail(ERR_NOT_FOUND, "not found: " + path);

    const bool hasFrom = params->find("from") != nullptr;
    const bool hasTo   = params->find("to") != nullptr;
    Data* orderNode    = params->find("order");

    bool changed = false;
    if (hasFrom || hasTo) {
        if (!hasFrom || !hasTo) return Result::fail(ERR_INVALID, "both from and to required");
        const Var fv = params->get("from");
        const Var tv = params->get("to");
        if (!fv.isInt() || !tv.isInt()) return Result::fail(ERR_INVALID, "from and to must be integers");
        const int sz = target->count();
        int from = fv.toInt();
        int to   = tv.toInt();
        if (from < 0) from += sz;
        if (to < 0) to += sz;
        if (sz == 0 || from < 0 || from >= sz || to < 0 || to >= sz) {
            return Result::fail(ERR_INVALID, "index out of range");
        }
        changed = target->reorder(from, to);
    } else if (orderNode) {
        const auto order = schema::VarS::fromNode(orderNode, {false}).toList();
        if (order.empty()) return Result::fail(ERR_INVALID, "order must be a non-empty array");
        Data::Datas picked;
        picked.reserve(order.size());
        const Data* parent = target;
        for (const auto& value : order) {
            if (value.isInt()) {
                if (auto* child = parent->child(value.toInt())) picked.push_back(child);
            } else if (value.isString()) {
                const auto key = value.toString();
                if (key.empty()) continue;
                if (auto* child = parent->atKey(key)) picked.push_back(child);
            } else {
                return Result::fail(ERR_INVALID, "order items must be keys or indices");
            }
        }
        changed = target->reorder(picked);
    } else {
        return Result::fail(ERR_INVALID, "from/to or order required");
    }

    data->set("path", target->path(r));
    data->set("changed", changed);
    return Result::ok();
}

static Result trigger(Data* ctx, Data* params, Data*)
{
    Data* r = root(ctx);
    std::string path = params->get("path").toString();
    Data* target = r->find(path);
    if (!target) return Result::fail(ERR_NOT_FOUND, "not found: " + path);
    target->trigger();
    return Result::ok();
}

static Result subscribe(Data* ctx, Data* params, Data* data)
{
    Session* s = session(ctx);
    if (!s || !s->send) return Result::fail(ERR_UNSUPPORTED, "subscribe not supported");
    Data* r = s->root;
    std::string path = normalizePath(params->get("path").toString());
    Data* target = r->find(path);
    if (!target) return Result::fail(ERR_NOT_FOUND, "not found: " + path);
    const int depth = params->get("depth").toInt(-1);
    const std::string target_path = target->path(r);
    if (path != target_path && data->name() == "data" && data->parent())
        data->parent()->set("path", target_path);
    target->disconnect(s);
    auto alive = s->aliveToken();
    std::weak_ptr<Loop> notify_loop = s->event_loop;
    auto send_fn = s->send;

    auto deliver = [r, target, target_path, depth, alive, send_fn = std::move(send_fn)](const Var& new_v) {
        if (!alive->load(std::memory_order_acquire)) return;
        Data* cur = r->find(target_path);
        // A queued signal from a moved node cannot describe the new occupant of this path.
        if (cur != target) return;
        Var::DictV ev;
        ev["event"] = Var("data.changed");
        ev["path"]  = Var(target_path);
        if (depth == 0 || schema::VarS::containerType(cur) == Var::NONE) {
            ev["data"] = new_v;
        } else {
            ev["data"] = schema::fromNode<schema::VarS>(cur, schema::VarS::ExportOptions{true, depth});
        }
        send_fn(Var(std::move(ev)));
    };

    auto emit = [notify_loop, alive, deliver](const Var& new_v, const Var&) {
        // Hold the loop throughout post, even if disconnect retires the session.
        auto destination = notify_loop.lock();
        if (!alive->load(std::memory_order_acquire)) return;
        if (destination && loop::current() != destination.get()) {
            // Keep RT/publisher threads free of tree copies, serialization, and socket I/O.
            destination->post([deliver, v = new_v]() { deliver(v); });
            return;
        }
        deliver(new_v);
    };

    if (params->get("once").toBool(false)) {
        target->once<Data::DATA_CHANGED>(s, emit);
    } else {
        target->onChanged(s, emit);
    }

    if (params->get("immediate").toBool(false))
        data->copy(target, Data::COPY_DEFAULT, depth);

    return Result::ok();
}

static Result unsubscribe(Data* ctx, Data* params, Data*)
{
    Session* s = session(ctx);
    if (!s) return Result::fail(ERR_UNSUPPORTED, "unsubscribe not supported");
    Data* r = s->root;
    std::string path = normalizePath(params->get("path").toString());
    Data* target = r->find(path);
    if (!target) return Result::fail(ERR_NOT_FOUND, "not found: " + path);
    target->disconnect(s);
    return Result::ok();
}

static Result commandList(Data*, Data*, Data* data)
{
    Data* commands = data->at("commands");
    auto keys = command::factory().keys();
    commands->reserve(keys.sizeAsInt());
    for (const auto& key : keys) {
        Data* item = commands->append();
        item->set("name", key);
        item->set("help", command::description(key));
    }
    return Result::ok();
}

// Self-description: the command's instruction subtree (description / usage /
// input_schema / output_schema). Looks up service/op factory first, then cmd factory.
static Result describe(Data*, Data* params, Data* data)
{
    std::string name = params->get("name").toString();
    if (name.empty()) return Result::fail(ERR_INVALID, "name required");

    const Factory& sf = factory::at("service/op");
    const Factory& cf = command::factory();
    const Factory* owner = sf.has(name) ? &sf : cf.has(name) ? &cf : nullptr;
    if (!owner) return Result::fail(ERR_NOT_FOUND, "not found: " + name);

    command::instruction(*owner, name, data);
    data->set("name", name);
    return Result::ok();
}

} // namespace op

// ============================================================================
// Registration + helpers
// ============================================================================

// Command docs (description / usage / input_schema / output_schema) are embedded
// via ve_embed_files and mounted as immutable Asset shards at asset:/ve/factory/{name}.
void registerNodeCommands(Factory& op_f)
{
    command::reg(op_f, "get",         op::get);
    command::reg(op_f, "set",         op::set);
    command::reg(op_f, "pull",        op::pull);
    command::reg(op_f, "push",        op::push);
    command::reg(op_f, "meta",        op::meta);
    command::reg(op_f, "children",    op::children);
    command::reg(op_f, "erase",       op::erase);
    command::reg(op_f, "reorder",     op::reorder);
    command::reg(op_f, "trigger",     op::trigger);
    command::reg(op_f, "subscribe",   op::subscribe);
    command::reg(op_f, "unsubscribe", op::unsubscribe);
    command::reg(op_f, "commands",    op::commandList);
    command::reg(op_f, "describe",    op::describe);
}

static Result addCommand(Pipeline& pipe, Data* item, Data* out)
{
    const auto op = item->get("op").toString();
    const auto key = op.empty() ? item->get("cmd").toString() : op;
    if (key.empty()) return Result::fail(ERR_INVALID, "op or cmd required");

    const Factory& registry = op.empty() ? command::factory() : factory::at("service/op");
    auto command = command::create(registry, key, pipe.contextData(), item->at("params"), out);
    if (!command.valid()) return Result::fail(ERR_NOT_FOUND, "unknown: " + key);
    pipe.add(std::move(command));
    return Result::ok();
}

static Result prepareRequest(Pipeline& pipe)
{
    auto* ctx = pipe.contextData();
    auto* out = pipe.outputData()->at("data");
    auto* batch = ctx->find("batch");
    if (!batch) return addCommand(pipe, ctx, out);

    const auto value = batch->get();
    if (value.isList()) schema::VarS::toData(batch, value, Data::COPY_STRICT);
    else if (!value.isNull() || schema::VarS::containerType(batch) != Var::LIST)
        return Result::fail(ERR_INVALID, "batch must be a list");

    out->reserve(batch->count());
    for (auto* item : *batch) {
        auto result = addCommand(pipe, item, out->append());
        if (!result) return result;
    }
    return Result::ok();
}

static void sendResult(Pipeline& pipe, const NodeReply& reply)
{
    if (!reply) return;
    const auto* ctx = pipe.contextData();
    const Result& result = pipe.result();
    Data response;
    if (const auto* id = ctx->find("id")) response.at("id")->copy(id);
    response.set("code", result.code());
    if (!result.message().empty()) response.set("message", result.message());

    if (result.isError()) {
        const auto* detail = pipe.errorData();
        if (detail && (!detail->get().isNull() || schema::VarS::containerType(detail) != Var::NONE))
            response.at("data")->copy(detail);
    } else {
        if (auto* path = pipe.outputData()->take("path")) response.insert(path);
        if (auto* out = pipe.outputData()->take("data")) response.insert(out);
    }
    reply(response);
}

Result executeNodeRequest(Pipeline pipe, const std::shared_ptr<Session>& session, NodeReply reply,
                          bool push_async_result)
{
    auto* ctx = pipe.contextData();
    ctx->set("_session", Var::ptr(session.get()));
    const auto prepared = prepareRequest(pipe);
    if (!prepared) {
        if (reply) {
            Data error;
            if (auto* id = ctx->find("id")) error.at("id")->copy(id);
            error.set("code", prepared.code());
            error.set("message", prepared.message());
            reply(error);
        }
        return prepared;
    }

    if (!ctx->get("async").toBool(false)) {
        pipe.sync();
        sendResult(pipe, reply);
        return pipe.result();
    }

    auto token = session->beginAsync();
    if (reply) {
        Data accepted;
        if (auto* id = ctx->find("id")) accepted.at("id")->copy(id);
        accepted.set("code", 0);
        accepted.set("accepted", true);
        reply(accepted);
    }
    if (!push_async_result) reply = {};
    pipe.onFinished(nullptr, [session, token, reply = std::move(reply)](Pipeline& done) {
        sendResult(done, reply);
    });
    pipe.async();
    return Result::accept();
}

} // namespace service
} // namespace ve
