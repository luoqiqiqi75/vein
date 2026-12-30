// node_http_server.cpp - ve::service::NodeHttpServer
//
// Short routes (GET only, read-only, never auto-create): /d, /a, /cmd
// Long routes  (GET + POST / PUT / DELETE):              /data, /asset, /command
// Envelope & health:                                     POST /ve, GET /health
#include "ve/service/node_service.h"

#include "ve/core/asset.h"
#include "ve/core/command.h"
#include "ve/core/pipeline.h"
#include "ve/core/schema.h"

#include "node_commands.h"
#include "node_server_util.h"
#include "../../util/transport/http_server.h"
#include "../../util/transport/origin.h"

#include <cstring>

namespace ve {
namespace service {

static bool decodeUrlPath(std::string_view raw, std::string& out)
{
    out.clear();
    out.reserve(raw.size());
    auto hexVal = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (std::size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '%') {
            if (i + 2 >= raw.size()) return false;
            int hi = hexVal(raw[i + 1]);
            int lo = hexVal(raw[i + 2]);
            if (hi < 0 || lo < 0) return false;
            char ch = static_cast<char>((hi << 4) | lo);
            if (ch == '\0') return false;
            out.push_back(ch);
            i += 2;
        } else {
            out.push_back(raw[i]);
        }
    }
    return true;
}

static bool matchPrefix(std::string_view path, std::string_view prefix)
{
    if (path.size() < prefix.size()) return false;
    if (path.substr(0, prefix.size()) != prefix) return false;
    return path.size() == prefix.size() || path[prefix.size()] == '/';
}

static std::string_view subPath(std::string_view full, std::size_t prefixLen)
{
    full.remove_prefix((std::min)(prefixLen, full.size()));
    while (!full.empty() && full.front() == '/') full.remove_prefix(1);
    return full;
}

static std::string_view queryParam(std::string_view query, std::string_view key)
{
    while (!query.empty()) {
        auto amp = query.find('&');
        auto part = query.substr(0, amp);
        query = (amp == std::string_view::npos) ? std::string_view{} : query.substr(amp + 1);
        auto eq = part.find('=');
        if (eq != std::string_view::npos && part.substr(0, eq) == key) return part.substr(eq + 1);
    }
    return {};
}

static bool queryFlag(std::string_view query, std::string_view key)
{
    auto v = queryParam(query, key);
    return v == "1" || v == "true";
}

struct NodeHttpServer::Private
{
    explicit Private(Data* endpoint) : protocol(endpoint) {}
    NodeProtocol protocol;
    Data*       node = nullptr;
    Data*       root = nullptr;
    std::string host;
    uint16_t    port = 12000;
    std::vector<std::string> origins;

    transport::HttpServer server{serverRuntime().nextLoop()};
    std::chrono::steady_clock::time_point startTime;
    ConnectionLoops<NodeConnection> connections{"node.http"};

    void replyResult(const Result& r, Data* payload, transport::HttpResponse& rep)
    {
        Data proto_d;
        convert::parse(r, proto_d);
        proto_d.at("data")->copy(payload);
        int status = r.isAccepted() ? HTTP_STATUS_ACCEPTED : HTTP_STATUS_OK;
        rep.fillText(protocol.encode(proto_d), status, protocol.contentType());
    }

    void execute(Pipeline pipe, const std::shared_ptr<Session>& session,
                        transport::HttpResponse& rep, bool notFoundAs404 = false)
    {
        executeNodeRequest(pipe, session, [this, &rep, notFoundAs404](const Data& data) {
            int st = (data.get("accepted").toBool(false) || data.get("code").toInt(0) > 0) ? HTTP_STATUS_ACCEPTED
                : (notFoundAs404 && data.get("code").toInt() == ERR_NOT_FOUND) ? HTTP_STATUS_NOT_FOUND
                : HTTP_STATUS_OK;
            rep.fillText(protocol.encode(data), st, protocol.contentType());
        }, false);
    }

    void handleRequest(const transport::HttpRequest& req, transport::HttpResponse& rep,
                       const std::shared_ptr<NodeConnection>& state)
    {
        std::string decoded_path;
        if (!decodeUrlPath(req.path(), decoded_path)) {
            rep.fillJson("{\"error\":\"invalid url\"}", HTTP_STATUS_BAD_REQUEST);
            return;
        }
        const std::string_view path = decoded_path;
        const auto method = req.method;

        const auto host_header = req.header("Host");
        const auto origin = transport::trimWs(req.header("Origin"));
        const bool origin_matched = !origin.empty() && transport::matchOrigin(origins, origin);
        if ((transport::isLoopbackHost(host) && !host_header.empty() && !transport::isLoopbackHost(host_header)) ||
            (!origin.empty() && !origin_matched && !transport::sameOrigin(host_header, origin))) {
            rep.fillJson("{\"error\":\"origin not allowed\"}", HTTP_STATUS_FORBIDDEN);
            return;
        }
        if (!origin.empty() && !origins.empty()) {
            const bool wildcard = std::find(origins.begin(), origins.end(), "*") != origins.end();
            if (wildcard) {
                rep.headers.emplace_back("Access-Control-Allow-Origin", "*");
            } else {
                rep.headers.emplace_back("Vary", "Origin");
                rep.headers.emplace_back("Access-Control-Allow-Origin", std::string(origin));
            }
            if (method == HTTP_OPTIONS) {
                rep.headers.emplace_back("Access-Control-Allow-Methods", "GET, POST, PUT, DELETE, OPTIONS");
                rep.headers.emplace_back("Access-Control-Allow-Headers", "Content-Type, Authorization");
                rep.fillText("", HTTP_STATUS_NO_CONTENT, "");
                return;
            }
        }

        // 1. Health
        if (method == HTTP_GET && path == "/health") {
            auto elapsed = std::chrono::steady_clock::now() - startTime;
            auto seconds = std::chrono::duration_cast<std::chrono::seconds>(elapsed).count();
            rep.fillJson("{\"status\":\"ok\",\"uptime_s\":" + std::to_string(seconds) + "}");
            return;
        }

        // 2. Data: /d (GET read-only) & /data (GET / PUT / POST / DELETE)
        // '#' is the canonical key separator (URL-encoded as %23); GET falls back to ':' for curl convenience.
        if (method == HTTP_GET && (matchPrefix(path, "/d") || matchPrefix(path, "/data"))) {
            const std::size_t pfx = matchPrefix(path, "/data") ? 5 : 2;
            auto sv = subPath(path, pfx);
            const Data* tar = sv.empty() ? root : root->find(sv, VE_NODE_PATH_SEP, VE_NODE_KEY_SEP);
            if (!tar && !sv.empty() && sv.find(':') != std::string_view::npos && sv.find(VE_NODE_KEY_SEP) == std::string_view::npos) {
                tar = root->find(sv, VE_NODE_PATH_SEP, ':');
            }
            if (!tar) {
                rep.fillJson("{\"error\":\"data not found\"}", HTTP_STATUS_NOT_FOUND);
                return;
            }
            rep.fillJson(schema::fromData<schema::JsonS>(tar, schema::JsonS::compact()));
            return;
        }
        if ((method == HTTP_PUT || method == HTTP_POST) && matchPrefix(path, "/data")) {
            Data tmp;
            if (!schema::toData<schema::JsonS>(&tmp, req.body)) {
                rep.fillJson("{\"error\":\"invalid json\"}", HTTP_STATUS_BAD_REQUEST);
                return;
            }
            auto sv = subPath(path, 5);
            Data* tar = sv.empty() ? root : root->atPath(sv, VE_NODE_PATH_SEP, VE_NODE_KEY_SEP);
            if (!tar) {
                rep.fillJson("{\"error\":\"invalid path\"}", HTTP_STATUS_BAD_REQUEST);
                return;
            }
            tar->copy(&tmp, method == HTTP_PUT ? Data::COPY_DEFAULT : Data::COPY_STRICT);
            rep.fillJson("");
            return;
        }
        if (method == HTTP_DELETE && matchPrefix(path, "/data")) {
            auto sv = subPath(path, 5);
            if (sv.empty()) {
                rep.fillJson("{\"error\":\"cannot delete root\"}", HTTP_STATUS_FORBIDDEN);
                return;
            }
            Data* tar = root->find(sv, VE_NODE_PATH_SEP, VE_NODE_KEY_SEP);
            if (tar == root) {
                rep.fillJson("{\"error\":\"cannot delete root\"}", HTTP_STATUS_FORBIDDEN);
                return;
            }
            if (!tar || !tar->parent() || !tar->parent()->remove(tar)) {
                rep.fillJson("{\"error\":\"data not found\"}", HTTP_STATUS_NOT_FOUND);
                return;
            }
            rep.fillJson("");
            return;
        }

        // 3. Asset: /a (GET read-only, default JSON) & /asset (GET default .bin / PUT / POST / DELETE)
        if (method == HTTP_GET && (matchPrefix(path, "/a") || matchPrefix(path, "/asset"))) {
            const bool isLong = matchPrefix(path, "/asset");
            auto sv = subPath(path, isLong ? 6 : 2);
            if (sv.empty()) {
                Data list;
                auto ms = asset::mounts();
                list.reserve(ms.sizeAsInt());
                for (const auto& m : ms) list.append()->set(m);
                rep.fillJson(schema::fromData<schema::JsonS>(&list, schema::JsonS::compact()));
                return;
            }
            auto fmt = queryParam(req.query(), "format");
            const std::string fmtStr(fmt);
            const bool asBin = fmt.empty() ? isLong : (fmt == "bin");
            const bool gz = queryFlag(req.query(), "compress");
            auto writeAsset = [&](Asset* a) {
                if (asBin) {
                    auto raw = schema::fromAsset<schema::BinS>(a, schema::BinS::ExportOptions{false, gz, false});
                    rep.fillText(std::string(reinterpret_cast<const char*>(raw.data()), raw.size()),
                                 HTTP_STATUS_OK, "application/octet-stream");
                } else if (!fmtStr.empty() && fmtStr != "json" && schema::hasSchemaFormat(fmtStr)) {
                    rep.fillText(schema::schemaFromAsset(fmtStr, a), HTTP_STATUS_OK, "text/plain; charset=utf-8");
                } else {
                    rep.fillJson(schema::fromAsset<schema::JsonS>(a, schema::JsonS::compact()));
                }
            };
            bool found = asset::with(sv, writeAsset, VE_NODE_PATH_SEP, VE_NODE_KEY_SEP);
            if (!found && sv.find(':') != std::string_view::npos && sv.find(VE_NODE_KEY_SEP) == std::string_view::npos) {
                found = asset::with(sv, writeAsset, VE_NODE_PATH_SEP, ':');
            }
            if (!found) rep.fillJson("{\"error\":\"asset not found\"}", HTTP_STATUS_NOT_FOUND);
            return;
        }
        if ((method == HTTP_PUT || method == HTTP_POST) && matchPrefix(path, "/asset") && path.size() > 6) {
            auto sv = subPath(path, 6);
            const auto& body = req.body;
            const bool isBin = (body.size() >= 4 && std::memcmp(body.data(), "VEBN", 4) == 0)
                            || (body.size() >= 2 && static_cast<uint8_t>(body[0]) == 0x1F && static_cast<uint8_t>(body[1]) == 0x8B);
            auto fmt = queryParam(req.query(), "format");
            const std::string fmtStr(fmt);
            Asset::Pack pack;
            if (isBin || fmtStr == "bin")
                pack = schema::toAsset<schema::BinS>(reinterpret_cast<const uint8_t*>(body.data()), body.size());
            else if (!fmtStr.empty() && schema::hasSchemaFormat(fmtStr))
                pack = schema::schemaToAsset(fmtStr, body);
            else
                pack = schema::toAsset<schema::JsonS>(body);
            if (!sv.empty() && pack && asset::mount(sv, std::move(pack)))
                rep.fillJson("");
            else
                rep.fillJson("{\"error\":\"invalid asset\"}", HTTP_STATUS_BAD_REQUEST);
            return;
        }
        if (method == HTTP_DELETE && matchPrefix(path, "/asset") && path.size() > 6) {
            auto sv = subPath(path, 6);
            if (!sv.empty() && asset::unmount(sv)) rep.fillJson("");
            else rep.fillJson("{\"error\":\"asset not found\"}", HTTP_STATUS_NOT_FOUND);
            return;
        }

        // 4. Command: /cmd (GET read-only) & /command (GET + POST execute)
        if (method == HTTP_GET && (matchPrefix(path, "/cmd") || matchPrefix(path, "/command"))) {
            const std::size_t pfx = matchPrefix(path, "/command") ? 8 : 4;
            auto name = subPath(path, pfx);
            Pipeline pipe;
            pipe.contextData()->set("op", name.empty() ? "commands" : "describe");
            if (!name.empty()) pipe.contextData()->at("params")->set("name", std::string(name));
            execute(std::move(pipe), state->session, rep, !name.empty());
            return;
        }
        if (method == HTTP_POST && matchPrefix(path, "/command") && path.size() > 8) {
            Pipeline pipe;
            pipe.contextData()->set("cmd", std::string(subPath(path, 8)));
            if (!req.body.empty() && !protocol.decode(pipe.contextData()->at("params"), req.body)) {
                replyResult(Result::fail(ERR_INVALID, "bad request"), nullptr, rep);
                return;
            }
            pipe.contextData()->set("async", queryFlag(req.query(), "async"));
            execute(std::move(pipe), state->session, rep);
            return;
        }

        // 5. Envelope: POST /ve
        if (method == HTTP_POST && path == "/ve") {
            Pipeline pipe;
            if (!protocol.decode(pipe.contextData(), req.body)) {
                replyResult(Result::fail(ERR_INVALID, protocol.binary() ? "invalid binary request" : "invalid JSON"), nullptr, rep);
                return;
            }
            execute(std::move(pipe), state->session, rep);
            return;
        }

        rep.fillJson("{\"error\":\"not found\"}", HTTP_STATUS_NOT_FOUND);
    }
};

NodeHttpServer::NodeHttpServer(Data* node) : _p(std::make_unique<Private>(node))
{
    _p->node = node;
    _p->root = ve::d(node->get("config/root").toString("/"));
    _p->host = node->get("config/host").toString("0.0.0.0");
    if (_p->host.empty()) _p->host = "0.0.0.0";
    _p->port = static_cast<uint16_t>(node->get("config/port").toInt(0));
    const int limit = node->get("config/max_payload").toInt(0);
    if (limit > 0) _p->server.maxPayload = static_cast<std::size_t>(limit);
    _p->origins = readOrigins(node);
}

NodeHttpServer::~NodeHttpServer()
{
    stop();
}

bool NodeHttpServer::start()
{
    if (!_p->protocol.valid()) return false;
    _p->startTime = std::chrono::steady_clock::now();

    _p->server.onConnect = [this](const hv::SocketChannelPtr& ch) {
        auto state = std::make_shared<NodeConnection>();
        state->session = std::make_shared<Session>(_p->root, _p->root);
        if (!_p->connections.add(connectionKey(ch), std::move(state))) {
            ch->close(false);
        }
    };
    _p->server.onClose = [this](const hv::SocketChannelPtr& ch) {
        _p->connections.remove(connectionKey(ch));
    };
    _p->server.onRequest = [this](const hv::SocketChannelPtr& ch, transport::HttpRequest&& req) {
        postHttpRequest(_p->server, _p->connections.get(connectionKey(ch)), ch, std::move(req),
            [this](const transport::HttpRequest& r, transport::HttpResponse& rep,
                   const std::shared_ptr<NodeConnection>& state) {
                _p->handleRequest(r, rep, state);
            });
    };

    if (!_p->server.start(_p->host, _p->port)) {
        _p->node->set("runtime/listening", false);
        return false;
    }
    const uint16_t bound = _p->server.localPort();
    _p->node->set("runtime/host", _p->host);
    _p->node->set("runtime/port", static_cast<int>(bound ? bound : _p->port));
    _p->node->set("runtime/listening", true);
    return true;
}

void NodeHttpServer::stop(bool wait)
{
    const bool was_running = _p->server.isRunning();
    _p->server.stop();
    _p->connections.stop(wait);
    if (was_running) _p->node->set("runtime/listening", false);
}

} // namespace service
} // namespace ve
