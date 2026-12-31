// ----------------------------------------------------------------------------
// ros_module.cpp — ve.ros module (canonical /ve/ros tree + ROS commands)
// ----------------------------------------------------------------------------
#include "ve/ros/backend.h"
#include "ve/ros/schema.h"

#include "ve/core/log.h"
#include "ve/core/module.h"
#include "ve/core/res.h"

namespace ve::ros {

namespace {

void seedConfig(Data* cfg, const std::string& key, const Var& def)
{
    Data* node = cfg->at(key);
    if (node->get().isNull()) node->set(def);
}

std::string payloadFormat(const Data* in, const std::string& def)
{
    const std::string fmt = in->get("payload_format").toString();
    return fmt.empty() ? def : fmt;
}

QosProfile parseQos(const Data* in)
{
    QosProfile qos;
    if (const std::string v = in->get("qos_reliability").toString(); !v.empty()) qos.reliability = v;
    if (const std::string v = in->get("qos_durability").toString(); !v.empty())  qos.durability = v;
    if (const std::string v = in->get("qos_history").toString(); !v.empty())     qos.history = v;
    if (const int depth = in->get("qos_depth").toInt(0); depth > 0)              qos.depth = depth;
    return qos;
}

std::string stripLeadingSlashes(std::string_view name)
{
    std::size_t i = 0;
    while (i < name.size() && name[i] == '/') ++i;
    return i < name.size() ? std::string(name.substr(i)) : std::string("node");
}

int parseDomainIdFallback(const Data* cfg)
{
    const int configured = cfg->get("domain_id").toInt(-1);
    if (configured >= 0) return configured;

    const std::string raw = env("ROS_DOMAIN_ID", "0");
    int parsed = 0;
    auto [ptr, ec] = std::from_chars(raw.data(), raw.data() + raw.size(), parsed);
    return (ec == std::errc{} && ptr == raw.data() + raw.size() && parsed >= 0) ? parsed : 0;
}

Strings sortedBackendKeys()
{
    struct Entry
    {
        std::string key;
        int         priority;
    };

    Factory& fac = backendFactory();
    const Strings raw_keys = fac.keys();
    Vector<Entry> entries;
    entries.reserve(raw_keys.size());
    for (const auto& k : raw_keys) {
        const Data* nd = fac.entry(k);
        entries.push_back({k, nd ? nd->get("priority").toInt(100) : 100});
    }
    std::stable_sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
        return a.priority < b.priority;
    });

    Strings out;
    out.reserve(entries.size());
    for (auto& e : entries) out.push_back(std::move(e.key));
    return out;
}

} // namespace

class RosModule;

static RosModule* s_current = nullptr;

class RosModule : public Module
{
    BackendPtr _active;
    bool       _commands_registered = false;

public:
    RosModule() = default;
    ~RosModule() override { cleanup(); }

    BackendPtr active() const { return _active; }

protected:
    void init() override
    {
        Data* cfg = data()->at("config");
        seedConfig(cfg, "backend", "");
        seedConfig(cfg, "domain_id", -1);
        seedConfig(cfg, "node_name", "");
        seedConfig(cfg, "node_namespace", "/ve");

        Data* rt = data()->at("runtime");
        rt->set("state", "init");
        rt->set("backend", "");
        rt->set("domain_id", -1);
        rt->set("node_full_name", "");
        rt->set("last_error", "");
        envInfo(rt->at("env"));
        populateBackends(rt->at("backends"));
        rt->at("nodes")->reserve(0);
        rt->at("topics")->reserve(0);
        rt->at("services")->reserve(0);
        rt->at("params")->reserve(0, 0);
        rt->at("subscriptions")->reserve(0, 0);
        rt->at("messages")->reserve(0, 0);
        rt->at("last_publish")->reserve(0, 0);
        rt->at("last_once")->reserve(0, 0);
        rt->at("last_service_call")->reserve(0, 0);

        registerCommands();
    }

    void prepare() override
    {
        if (_active) {
            _active->stop();
            _active.reset();
        }

        const Data* cfg = data()->find("config");
        Data* rt = data()->at("runtime");

        std::string requested = cfg ? cfg->get("backend").toString() : std::string();
        if (requested.empty()) requested = env("VE_ROS_BACKEND");

        BackendPtr candidate;
        std::string error;

        if (!requested.empty()) {
            candidate = createBackend(requested);
            if (!candidate) {
                error = "ros backend not found: " + requested;
            } else if (!candidate->isAvailable()) {
                error = "ros backend unavailable: " + requested;
                candidate.reset();
            }
        } else {
            const Strings keys = sortedBackendKeys();
            if (keys.empty()) {
                error = "no ros backend registered";
            } else {
                for (const auto& k : keys) {
                    BackendPtr b = createBackend(k);
                    if (b && b->isAvailable()) {
                        candidate = std::move(b);
                        break;
                    }
                }
                if (!candidate) {
                    error = "no available ros backend";
                }
            }
        }

        if (!candidate) {
            failPrepare(rt, error);
            return;
        }

        if (!candidate->start(cfg, rt, error)) {
            if (error.empty()) error = "failed to start ros backend: " + candidate->key();
            failPrepare(rt, error);
            return;
        }

        _active = std::move(candidate);
        s_current = this;
        rt->set("state", "ready");
        rt->set("backend", _active->key());
        rt->set("last_error", "");
        if (rt->get("domain_id").toInt(-1) < 0 && cfg) {
            rt->set("domain_id", parseDomainIdFallback(cfg));
        }

        refreshRuntime();
        veLogI << "[ve.ros] ready (" << _active->key() << ")";
    }

    void deinit() override
    {
        cleanup();
        Data* rt = data()->at("runtime");
        rt->set("state", "stopped");
        rt->set("backend", "");
        populateBackends(rt->at("backends"));
    }

private:
    void cleanup()
    {
        if (_active) {
            _active->stop();
            _active.reset();
        }
        if (s_current == this) {
            s_current = nullptr;
        }
        if (_commands_registered) {
            command::unregAll("ros");
            _commands_registered = false;
        }
    }

    void failPrepare(Data* rt, const std::string& error)
    {
        _active.reset();
        if (s_current == this) s_current = nullptr;
        rt->set("state", "error");
        rt->set("backend", "");
        rt->set("last_error", error);
        envInfo(rt->at("env"));
        populateBackends(rt->at("backends"));
        veLogW << "[ve.ros] backend failed: " << error;
    }

    Backend* requireActive(Result& fail_out) const
    {
        if (!_active || !_active->isStarted()) {
            fail_out = Result::fail("no active ros backend");
            return nullptr;
        }
        return _active.get();
    }

    bool writeBackendInfo(const std::string& key, Data* dst) const
    {
        if (_active && _active->key() == key) {
            _active->info(dst);
            return true;
        }
        const Data* entry = backendFactory().entry(key);
        if (!entry || !entry->get().isCallable()) return false;

        if (BackendPtr probe = createBackend(key)) {
            probe->info(dst);
            const std::string dn = entry->get("display_name").toString();
            if (!dn.empty() && (dst->get("display_name").toString().empty() || dst->get("display_name").toString() == key)) {
                dst->set("display_name", dn);
            }
            const std::string tr = entry->get("transport").toString();
            if (!tr.empty() && dst->get("transport").toString().empty()) {
                dst->set("transport", tr);
            }
            const std::string sm = entry->get("summary").toString();
            if (!sm.empty() && dst->get("summary").toString().empty()) {
                dst->set("summary", sm);
            }
            if (const Data* pr = entry->find("priority")) {
                dst->set("priority", pr->get().toInt(probe->priority()));
            }
            return true;
        }

        dst->set("key", key);
        dst->set("display_name", entry->get("display_name").toString(key));
        dst->set("transport", entry->get("transport").toString());
        dst->set("available", false);
        dst->set("started", false);
        dst->set("priority", entry->get("priority").toInt(100));
        dst->set("summary", entry->get("summary").toString());
        dst->at("details")->reserve(0, 0);
        return true;
    }

    void populateBackends(Data* dst) const
    {
        dst->clear();
        dst->reserve(0, 0);
        for (const auto& k : backendFactory().keys()) {
            writeBackendInfo(k, dst->at(k));
        }
    }

    void refreshRuntime()
    {
        Data* rt = data()->at("runtime");
        envInfo(rt->at("env"));
        populateBackends(rt->at("backends"));
        if (!_active || !_active->isStarted()) return;

        schema::VarS::toData(rt->at("nodes"), Var(_active->listNodes("")), Data::COPY_STRICT);
        schema::VarS::toData(rt->at("topics"), Var(_active->listTopics("")), Data::COPY_STRICT);
        schema::VarS::toData(rt->at("services"), Var(_active->listServices("")), Data::COPY_STRICT);
    }

    void buildInfo(Data* out) const
    {
        Data* rt = data()->at("runtime");
        envInfo(rt->at("env"));
        populateBackends(rt->at("backends"));

        out->set("state", rt->get("state"));
        out->set("backend", rt->get("backend"));
        out->set("domain_id", rt->get("domain_id"));
        out->set("node_full_name", rt->get("node_full_name"));
        out->set("last_error", rt->get("last_error"));
        out->at("env")->copy(rt->at("env"), Data::COPY_STRICT);
        out->at("backends")->copy(rt->at("backends"), Data::COPY_STRICT);
        out->set("node_count", rt->at("nodes")->count());
        out->set("topic_count", rt->at("topics")->count());
        out->set("service_count", rt->at("services")->count());
        out->set("subscription_count", rt->at("subscriptions")->count());
    }

    void registerCommands()
    {
        if (_commands_registered) return;
        _commands_registered = true;

        Factory& cmd = command::factory();
        if (!cmd.mount("ros", schema::toAsset<schema::JsonS>(std::string(res::read("ve/ros/cmd.json"))))) {
            veLogW << "[ve.ros] failed to mount ve/ros/cmd.json";
        }

        command::reg(cmd, "ros.info", [this](Data*, Data* out) -> Result {
            buildInfo(out);
            return Result::ok();
        });

        command::reg(cmd, "ros.env", [this](Data*, Data* out) -> Result {
            Data* env_d = data()->at("runtime/env");
            envInfo(env_d);
            out->copy(env_d, Data::COPY_STRICT);
            return Result::ok();
        });

        command::reg(cmd, "ros.backend.list", [this](Data*, Data* out) -> Result {
            Data* backends_d = data()->at("runtime/backends");
            populateBackends(backends_d);
            out->copy(backends_d, Data::COPY_STRICT);
            return Result::ok();
        });

        command::reg(cmd, "ros.backend.info", [this](Data* in, Data* out) -> Result {
            std::string key = in->get("key").toString();
            if (key.empty() && _active) {
                key = _active->key();
            }
            if (key.empty()) {
                const Strings sorted = sortedBackendKeys();
                if (!sorted.empty()) key = sorted.front();
            }
            if (key.empty()) return Result::fail("no ros backend registered");
            if (!writeBackendInfo(key, out)) return Result::fail("ros backend not found: " + key);
            return Result::ok();
        });

        command::reg(cmd, "ros.runtime.refresh", [this](Data*, Data* out) -> Result {
            Result err;
            if (!requireActive(err)) return err;
            refreshRuntime();
            buildInfo(out);
            return Result::ok();
        });

        command::reg(cmd, "ros.node.list", [this](Data* in, Data* out) -> Result {
            Result err;
            Backend* b = requireActive(err);
            if (!b) return err;

            const std::string filter = in->get("filter").toString();
            const Var::ListV result = b->listNodes(filter);
            if (filter.empty()) {
                schema::VarS::toData(data()->at("runtime/nodes"), Var(result), Data::COPY_STRICT);
            }

            Var::ListV names;
            names.reserve(result.size());
            for (const auto& item : result) {
                if (item.isDict()) {
                    const auto& dict = item.toDict();
                    const Var full = dict.value("full_name");
                    names.push_back(!full.isNull() ? full : dict.value("name"));
                } else {
                    names.push_back(item);
                }
            }
            schema::VarS::toData(out, Var(std::move(names)), Data::COPY_STRICT);
            return Result::ok();
        });

        command::reg(cmd, "ros.topic.list", [this](Data* in, Data* out) -> Result {
            Result err;
            Backend* b = requireActive(err);
            if (!b) return err;

            const std::string filter = in->get("filter").toString();
            const Var::ListV result = b->listTopics(filter);
            if (filter.empty()) {
                schema::VarS::toData(data()->at("runtime/topics"), Var(result), Data::COPY_STRICT);
            }

            Var::ListV names;
            names.reserve(result.size());
            for (const auto& item : result) {
                names.push_back(item.isDict() ? item.toDict().value("name") : item);
            }
            schema::VarS::toData(out, Var(std::move(names)), Data::COPY_STRICT);
            return Result::ok();
        });

        command::reg(cmd, "ros.topic.info", [this](Data* in, Data* out) -> Result {
            Result err;
            Backend* b = requireActive(err);
            if (!b) return err;

            const std::string name = in->get("name").toString();
            if (name.empty()) return Result::fail("topic name required");
            return b->topicInfo(name, out);
        });

        command::reg(cmd, "ros.topic.subscribe", [this](Data* in, Data* out) -> Result {
            Result err;
            Backend* b = requireActive(err);
            if (!b) return err;

            TopicSubscriptionConfig cfg;
            cfg.name           = in->get("name").toString();
            cfg.topic          = in->get("topic").toString();
            cfg.type           = in->get("type").toString();
            cfg.target_node    = in->get("target_node").toString();
            cfg.payload_format = payloadFormat(in, "yaml");
            cfg.qos            = parseQos(in);

            if (cfg.name.empty() || cfg.topic.empty()) {
                return Result::fail("name and topic required");
            }
            return b->subscribeTopic(cfg, out);
        });

        command::reg(cmd, "ros.topic.unsubscribe", [this](Data* in, Data* out) -> Result {
            Result err;
            Backend* b = requireActive(err);
            if (!b) return err;

            const std::string name = in->get("name").toString();
            if (name.empty()) return Result::fail("name required");
            return b->unsubscribeTopic(name, out);
        });

        command::reg(cmd, "ros.topic.publish", [this](Data* in, Data* out) -> Result {
            Result err;
            Backend* b = requireActive(err);
            if (!b) return err;

            TopicPublishRequest req;
            req.topic = in->get("topic").toString();
            req.type  = in->get("type").toString();
            req.qos   = parseQos(in);

            if (const Data* p = in->find("payload")) {
                if (!p->empty() || schema::VarS::containerType(p) != Var::NONE) {
                    req.value          = schema::fromData<schema::VarS>(p);
                    req.has_value      = true;
                    req.payload_format = payloadFormat(in, "var");
                } else if (p->get().isDict() || p->get().isList()) {
                    req.value          = p->get();
                    req.has_value      = true;
                    req.payload_format = payloadFormat(in, "var");
                } else if (!p->get().isNull()) {
                    req.payload        = p->get().toString();
                    req.payload_format = payloadFormat(in, "yaml");
                }
            } else if (const Data* v = in->find("value")) {
                if (!v->empty() || !v->get().isNull() || schema::VarS::containerType(v) != Var::NONE) {
                    req.value          = schema::fromData<schema::VarS>(v);
                    req.has_value      = true;
                    req.payload_format = payloadFormat(in, "var");
                }
            }

            if (req.topic.empty()) return Result::fail("topic required");
            if (!req.has_value && req.payload.empty()) return Result::fail("payload required");

            Result r = b->publishTopic(req, out);
            if (!r) return r;
            data()->at("runtime/last_publish")->copy(out, Data::COPY_STRICT);
            return Result::ok();
        });

        command::reg(cmd, "ros.topic.once", [this](Data* in, Data* out) -> Result {
            Result err;
            Backend* b = requireActive(err);
            if (!b) return err;

            TopicOnceRequest req;
            req.topic          = in->get("topic").toString();
            req.type           = in->get("type").toString();
            req.target_node    = in->get("target_node").toString();
            req.payload_format = payloadFormat(in, "yaml");
            req.qos            = parseQos(in);

            if (req.topic.empty()) return Result::fail("topic required");

            if (const Data* t = in->find("timeout_ms"); t && !t->get().isNull()) {
                const int ms = t->get().toInt(-1);
                if (ms <= 0) return Result::fail("timeout_ms must be > 0");
                req.timeout_ms = ms;
            }

            Result r = b->onceTopic(req, out);
            if (!r) return r;
            data()->at("runtime/last_once")->copy(out, Data::COPY_STRICT);
            return Result::ok();
        });

        command::reg(cmd, "ros.service.list", [this](Data* in, Data* out) -> Result {
            Result err;
            Backend* b = requireActive(err);
            if (!b) return err;

            const std::string filter = in->get("filter").toString();
            const Var::ListV result = b->listServices(filter);
            if (filter.empty()) {
                schema::VarS::toData(data()->at("runtime/services"), Var(result), Data::COPY_STRICT);
            }

            Var::ListV names;
            names.reserve(result.size());
            for (const auto& item : result) {
                names.push_back(item.isDict() ? item.toDict().value("name") : item);
            }
            schema::VarS::toData(out, Var(std::move(names)), Data::COPY_STRICT);
            return Result::ok();
        });

        command::reg(cmd, "ros.service.info", [this](Data* in, Data* out) -> Result {
            Result err;
            Backend* b = requireActive(err);
            if (!b) return err;

            const std::string name = in->get("name").toString();
            if (name.empty()) return Result::fail("service name required");
            return b->serviceInfo(name, out);
        });

        command::reg(cmd, "ros.service.call", [this](Data* in, Data* out) -> Result {
            Result err;
            Backend* b = requireActive(err);
            if (!b) return err;

            ServiceCallRequest req;
            req.service        = in->get("service").toString();
            req.type           = in->get("type").toString();
            req.payload_format = payloadFormat(in, "yaml");

            if (req.service.empty()) return Result::fail("service required");

            if (const Data* tw = in->find("timeout_wait_ms"); tw && !tw->get().isNull()) {
                const int ms = tw->get().toInt(-1);
                if (ms <= 0) return Result::fail("timeout_wait_ms must be > 0");
                req.timeout_wait_ms = ms;
            }
            if (const Data* tr = in->find("timeout_response_ms"); tr && !tr->get().isNull()) {
                const int ms = tr->get().toInt(-1);
                if (ms <= 0) return Result::fail("timeout_response_ms must be > 0");
                req.timeout_response_ms = ms;
            }

            if (const Data* r = in->find("request")) {
                if (!r->empty() || schema::VarS::containerType(r) != Var::NONE) {
                    req.value          = schema::fromData<schema::VarS>(r);
                    req.has_value      = true;
                    req.payload_format = payloadFormat(in, "var");
                } else if (r->get().isDict() || r->get().isList()) {
                    req.value          = r->get();
                    req.has_value      = true;
                    req.payload_format = payloadFormat(in, "var");
                } else if (!r->get().isNull()) {
                    req.request = r->get().toString();
                }
            } else if (const Data* v = in->find("value")) {
                if (!v->empty() || !v->get().isNull() || schema::VarS::containerType(v) != Var::NONE) {
                    req.value          = schema::fromData<schema::VarS>(v);
                    req.has_value      = true;
                    req.payload_format = payloadFormat(in, "var");
                }
            }

            if (!req.has_value && req.request.empty()) {
                req.request = "{}";
            }

            Result res = b->callService(req, out);
            if (!res) return res;
            data()->at("runtime/last_service_call")->copy(out, Data::COPY_STRICT);
            return Result::ok();
        });

        command::reg(cmd, "ros.param.list", [this](Data* in, Data* out) -> Result {
            Result err;
            Backend* b = requireActive(err);
            if (!b) return err;

            const std::string node_filter = in->get("node").toString();
            Data temp("temp");
            Result r = b->listParams(node_filter, &temp);
            if (!r) return r;

            Data* params_root = data()->at("runtime/params");
            if (node_filter.empty()) {
                Var::ListV out_list;
                if (const Data* nodes = temp.find("nodes")) {
                    const Strings list = nodes->toStrings();
                    out_list.reserve(list.size());
                    for (const auto& s : list) {
                        params_root->at(stripLeadingSlashes(s));
                        out_list.push_back(Var(s));
                    }
                }
                schema::VarS::toData(out, Var(std::move(out_list)), Data::COPY_STRICT);
                return Result::ok();
            }

            std::string nn = temp.get("node").toString();
            if (nn.empty()) nn = node_filter;
            Data* node_d = params_root->at(stripLeadingSlashes(nn));
            if (const Data* values = temp.find("values")) {
                node_d->copy(values, Data::COPY_STRICT);
            }

            Var::ListV names;
            if (const Data* params = temp.find("params")) {
                const Strings list = params->toStrings();
                names.reserve(list.size());
                for (const auto& pname : list) {
                    names.push_back(Var(nn + "/" + pname));
                }
            }
            schema::VarS::toData(out, Var(std::move(names)), Data::COPY_STRICT);
            return Result::ok();
        });

        command::reg(cmd, "ros.param.get", [this](Data* in, Data* out) -> Result {
            Result err;
            Backend* b = requireActive(err);
            if (!b) return err;

            const std::string node_name = in->get("node").toString();
            const std::string param_name = in->get("name").toString();
            if (node_name.empty() || param_name.empty()) {
                return Result::fail("node and name required");
            }

            Result r = b->getParam(node_name, param_name, out);
            if (!r) return r;

            std::string nn = out->get("node").toString();
            if (nn.empty()) nn = node_name;
            if (const Data* val_d = out->find("value")) {
                data()->at("runtime/params")->at(stripLeadingSlashes(nn))->at(param_name)->copy(val_d, Data::COPY_STRICT);
            }
            return Result::ok();
        });

        command::reg(cmd, "ros.param.set", [this](Data* in, Data* out) -> Result {
            Result err;
            Backend* b = requireActive(err);
            if (!b) return err;

            const std::string node_name = in->get("node").toString();
            const std::string param_name = in->get("name").toString();
            const Data* val_d = in->find("value");
            if (node_name.empty() || param_name.empty() || !val_d) {
                return Result::fail("node, name, and value required");
            }

            Var value;
            if (!val_d->empty() || schema::VarS::containerType(val_d) != Var::NONE) {
                value = schema::fromData<schema::VarS>(val_d);
            } else {
                value = val_d->get();
                if (value.isNull()) return Result::fail("node, name, and value required");
                if (value.isString()) {
                    Var decoded;
                    std::string decode_err;
                    if (yaml::decode(value.toString(), decoded, decode_err) && !decoded.isNull()) {
                        value = std::move(decoded);
                    }
                }
            }

            Result r = b->setParam(node_name, param_name, value, out);
            if (!r) return r;

            std::string nn = out->get("node").toString();
            if (nn.empty()) nn = node_name;
            schema::VarS::toData(
                data()->at("runtime/params")->at(stripLeadingSlashes(nn))->at(param_name),
                value,
                Data::COPY_STRICT);
            return Result::ok();
        });
    }
};

BackendPtr activeBackend()
{
    return s_current ? s_current->active() : BackendPtr{};
}

} // namespace ve::ros

VE_REGISTER_PRIORITY_MODULE(ve.ros, ve::ros::RosModule, 40, 1)
