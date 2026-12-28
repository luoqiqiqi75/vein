// node_commands.cpp — envelope v2: op|cmd/params → code/message/data
//
// Command implementations registered in factory::at("service/op").
// resolveCmd() reads "op" (std factory) or "cmd" (command factory) from ctx.
// formatReply() mutates a Pipeline's contextData into reply format.

#include "node_commands.h"

#include "ve/core/data.h"
#include "ve/core/command.h"
#include "ve/core/schema.h"
#include "ve/core/pipeline.h"
#include "ve/core/res.h"

#include <future>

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
    Data* target = path.empty() ? r : r->find(path);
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
    // Schema import expands arrays into anonymous children (or reserves LIST).
    // A set writes the array as one value, while a push keeps its elements as tree nodes.
    const auto [vn_cc, vn_nc] = vn->capacity();
    const bool is_list = vn->get().isList()
        || (vn->get().isNull() && vn_cc >= 0 && vn_nc < 0);
    if (is_list)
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
    Data* target = path.empty() ? r : r->find(path);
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
    Data* target = path.empty() ? r : r->find(path);
    if (!target) return Result::fail(ERR_NOT_FOUND, "not found: " + path);
    setMeta(data, target);
    return Result::ok();
}

static Result children(Data* ctx, Data* params, Data* out)
{
    Data* r = root(ctx);
    std::string path = normalizePath(params->get("path").toString());
    Data* target = path.empty() ? r : r->find(path);
    if (!target) return Result::fail(ERR_NOT_FOUND, "not found: " + path);
    const int offset = params->get("offset").toInt(0);
    const int limit = params->get("limit").toInt(-1);
    const bool with_value = params->get("value").toBool(false);
    const bool with_meta  = params->get("meta").toBool(false);
    Data* list = out->at("children");
    auto entries = target->childEntries(offset, limit);
    list->reserve(entries.sizeAsInt());
    if (entries.empty()) return Result::ok();
    for (const auto& entry : entries) {
        Data* item = list->append();
        item->set("key", entry.key);
        if (with_value && entry.data) item->at("value")->set(entry.data->get());
        if (with_meta && entry.data) setMeta(item, entry.data);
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
    Data* target = path.empty() ? r : r->find(path);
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
        Data::Datas picked;
        if (!orderNode->empty()) {
            if (!orderNode->child(0)->name().empty()) {
                return Result::fail(ERR_INVALID, "order must be an array");
            }
            picked.reserve(static_cast<size_t>(orderNode->count()));
            for (auto* item : *orderNode) {
                const Var v = item->get();
                if (v.isInt()) {
                    if (auto* c = target->child(v.toInt())) picked.push_back(c);
                } else if (v.isString()) {
                    const std::string k = v.toString();
                    if (!k.empty()) {
                        if (auto* c = static_cast<const Data*>(target)->atKey(k)) picked.push_back(c);
                    }
                } else {
                    return Result::fail(ERR_INVALID, "order items must be keys or indices");
                }
            }
        } else if (const auto list = orderNode->get().toList(); !list.empty()) {
            picked.reserve(list.size());
            for (const auto& v : list) {
                if (v.isInt()) {
                    if (auto* c = target->child(v.toInt())) picked.push_back(c);
                } else if (v.isString()) {
                    const std::string k = v.toString();
                    if (!k.empty()) {
                        if (auto* c = static_cast<const Data*>(target)->atKey(k)) picked.push_back(c);
                    }
                } else {
                    return Result::fail(ERR_INVALID, "order items must be keys or indices");
                }
            }
        } else {
            return Result::fail(ERR_INVALID, "order must be a non-empty array");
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
    Var value = target->get();
    target->trigger<Data::DATA_CHANGED>(value, value);
    return Result::ok();
}

static Result subscribe(Data* ctx, Data* params, Data* data)
{
    Session* s = session(ctx);
    if (!s || !s->send) return Result::fail(ERR_UNSUPPORTED, "subscribe not supported");
    Data* r = s->root;
    std::string path = normalizePath(params->get("path").toString());
    Data* target = path.empty() ? r : r->find(path);
    if (!target) return Result::fail(ERR_NOT_FOUND, "not found: " + path);
    const int depth = params->get("depth").toInt(-1);
    const std::string target_path = target->path(r);
    if (path != target_path && !ctx->find("batch")) ctx->set("path", target_path);
    target->disconnect(s);
    auto alive = s->aliveToken();
    std::weak_ptr<Loop> notify_loop = s->event_loop;
    auto send_fn = s->send;

    auto deliver = [r, target, target_path, depth, alive, send_fn = std::move(send_fn)](const Var& new_v) {
        if (!alive->load(std::memory_order_acquire)) return;
        Data* cur = target_path.empty() ? r : r->find(target_path);
        // A queued signal from a moved node cannot describe the new occupant of this path.
        if (cur != target) return;
        Var::DictV ev;
        ev["event"] = Var("data.changed");
        ev["path"]  = Var(target_path);
        if (depth == 0 || cur->capacity().first < 0) {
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
    Data* target = path.empty() ? r : r->find(path);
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
    const Factory* owner = nullptr;
    if (Data* n = sf.data(name, VE_FACTORY_KEY_SEP); n && n->get().isCallable()) {
        owner = &sf;
    } else if (Data* n = cf.data(name, VE_FACTORY_KEY_SEP); n && n->get().isCallable()) {
        owner = &cf;
    }
    if (!owner) return Result::fail(ERR_NOT_FOUND, "not found: " + name);

    data->set("name", name);
    command::withInstruction(*owner, name, [&](const Asset* instr, const Asset* root) {
        data->fromAsset(instr);
        // Expand local #/definitions $ref against this shard's root so clients see concrete schemas.
        command::resolveSchemas(data, root);
    });
    if (const Data* cmd_d = owner->data(name, VE_FACTORY_KEY_SEP)) {
        if (const Data* di = cmd_d->find("instruction")) {
            data->copy(di);
        }
    }
    return Result::ok();
}

} // namespace op

// ============================================================================
// Registration + helpers
// ============================================================================

// Command docs (description / usage / input_schema / output_schema) are embedded
// via ve_embed_files and mounted as immutable Asset shards at asset:/ve/factory/{name}.
VE_API void registerNodeCommands(Factory& op_f)
{
    auto R = [&](const char* key, auto callable) { op_f.reg(key, std::move(Var::callable(callable))); };

    R("get",         op::get);
    R("set",         op::set);
    R("pull",        op::pull);
    R("push",        op::push);
    R("meta",        op::meta);
    R("children",    op::children);
    R("erase",       op::erase);
    R("reorder",     op::reorder);
    R("trigger",     op::trigger);
    R("subscribe",   op::subscribe);
    R("unsubscribe", op::unsubscribe);
    R("commands",    op::commandList);
    R("describe",    op::describe);
}

void runForeground(Command& command)
{
    if (!command.loop() || command.loop() == loop::current()) {
        command.run();
        return;
    }
    std::promise<void> completed;
    auto finished = completed.get_future();
    command.call([&completed](Command&) { completed.set_value(); });
    finished.get();
}

CmdRef resolveCmd(Data* ctx)
{
    std::string op = ctx->get("op").toString();
    if (!op.empty()) {
        Factory& f = factory::at("service/op");
        return {f.has(op) ? &f : nullptr, op};
    }
    std::string cmd = ctx->get("cmd").toString();
    if (!cmd.empty()) {
        Factory& f = command::factory();
        return {f.has(cmd) ? &f : nullptr, cmd};
    }
    return {nullptr, {}};
}

// Stop at the failing step. Only that step's output belongs to the error.
static Result stepResult(const Command& step)
{
    auto result = step.result();
    if (result.isError() && step.contextData()->find("batch")) {
        auto* out = step.contextData()->find("data");
        if (out) {
            std::unique_ptr<Data> detail(out->take(step.outputData()));
            out->clear();
            if (detail) out->copy(detail.get(), Data::COPY_STRICT);
        }
    }
    return result;
}

static void formatReply(Data* ctx, const Result& result)
{
    ctx->erase("op");
    ctx->erase("cmd");
    ctx->erase("batch");
    ctx->erase("params");
    ctx->erase("async");
    ctx->erase("reply");
    ctx->set("code", static_cast<std::int64_t>(result.code()));
    if (result.isError()) {
        // The dispatcher preallocates data even when the failed command writes nothing.
        if (Data* d = ctx->find("data"); d && d->capacity().first < 0 && d->get().isNull())
            ctx->erase("data");
    }
    if (!result.message().empty()) ctx->set("message", result.message());
}

Result executeNodeRequest(Pipeline pipe, const std::shared_ptr<Session>& session, NodeReply reply,
                          bool push_async_result)
{
    Data* ctx = pipe.contextData();
    ctx->set("_session", Var::ptr(session.get()));
    const bool background = ctx->get("async").toBool(false);
    std::vector<Command> commands;
    auto reject = [&](Result error) {
        if (reply) {
            Data response;
            if (auto id = ctx->find("id")) response.at("id")->copy(id);
            response.set("code", error.code());
            response.set("message", error.message());
            reply(response);
        }
        return error;
    };
    auto add = [&](Data* item, Data* out) {
        auto ref = resolveCmd(item);
        if (!ref.factory) {
            return ref.key.empty() ? Result::fail(ERR_INVALID, "op or cmd required")
                                   : Result::fail(ERR_NOT_FOUND, "unknown: " + ref.key);
        }
        auto command = command::create(*ref.factory, ref.key, ctx, item->at("params"), out);
        if (!background) {
            commands.push_back(std::move(command));
        } else if (item == ctx) {
            if (!command.loop()) command.setLoop(loop::current());
            pipe.add(std::move(command));
        } else {
            auto* target = command.loop() ? command.loop() : loop::current();
            pipe.addProc([step = std::move(command)](Data*, Data*, Data*) mutable {
                return stepResult(step.run());
            }, target);
        }
        return Result::ok();
    };
    ctx->erase("data");
    if (Data* batch = ctx->find("batch")) {
        // Native callers may construct lists directly with append() or reserve(0).
        const auto items = batch->children();
        const auto [b_cc, b_nc] = batch->capacity();
        const bool is_list = batch->get().isList()
            || (batch->get().isNull() && ((b_cc >= 0 && b_nc < 0) || !items.empty()));
        if (!is_list)
            return reject(Result::fail(ERR_INVALID, "batch must be a list"));
        Data* out = ctx->at("data");
        out->reserve(items.sizeAsInt());
        for (auto* item : items) {
            if (!item->name().empty()) return reject(Result::fail(ERR_INVALID, "batch must be a list"));
            auto result = add(item, out->append());
            if (!result) return reject(result);
        }
    } else {
        auto result = add(ctx, ctx->at("data"));
        if (!result) return reject(result);
    }

    if (!background) {
        Result result = Result::ok();
        // Advance on the connection thread so an unbound batch step cannot
        // inherit the registered loop of the preceding step.
        for (auto& command : commands) {
            runForeground(command);
            result = stepResult(command);
            if (!result.isSuccess()) break;
        }
        if (reply) {
            formatReply(ctx, result);
            reply(*ctx);
        }
        return result;
    }

    // HTTP has a single acknowledgement response. Its response callback must
    // not be retained by the background command after the handler returns.
    NodeReply result_reply = (push_async_result && reply) ? reply : NodeReply{};
    auto token = session->beginAsync();
    pipe.onFinished(nullptr, [session, token, result_reply](Pipeline& pipe) {
        if (result_reply) {
            formatReply(pipe.contextData(), pipe.result());
            result_reply(*pipe.contextData());
        }
    });
    if (reply) {
        Data accepted;
        if (auto id = ctx->find("id")) accepted.at("id")->copy(id);
        accepted.set("code", 0);
        accepted.set("accepted", true);
        reply(accepted);
    }
    pipe.async();
    return Result::accept();
}

} // namespace service
} // namespace ve
