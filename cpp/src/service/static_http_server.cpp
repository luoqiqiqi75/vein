// static_http_server.cpp — ve::service::StaticServer
#include "ve/service/static_service.h"
#include "ve/core/log.h"
#include "ve/core/data.h"
#include "server_util.h"
#include "src/transport/http_proxy_server.h"

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
#include <hv/hurl.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ve {
namespace service {

// ============================================================================
// Helpers
// ============================================================================

static const std::unordered_map<std::string, std::string>& mimeTypes()
{
    static const std::unordered_map<std::string, std::string> m = {
        {".html",  "text/html"},
        {".htm",   "text/html"},
        {".css",   "text/css"},
        {".js",    "application/javascript"},
        {".json",  "application/json"},
        {".xml",   "application/xml"},
        {".txt",   "text/plain"},
        {".csv",   "text/csv"},
        {".png",   "image/png"},
        {".jpg",   "image/jpeg"},
        {".jpeg",  "image/jpeg"},
        {".gif",   "image/gif"},
        {".svg",   "image/svg+xml"},
        {".ico",   "image/x-icon"},
        {".webp",  "image/webp"},
        {".woff",  "font/woff"},
        {".woff2", "font/woff2"},
        {".ttf",   "font/ttf"},
        {".otf",   "font/otf"},
        {".eot",   "application/vnd.ms-fontobject"},
        {".mp3",   "audio/mpeg"},
        {".mp4",   "video/mp4"},
        {".webm",  "video/webm"},
        {".wasm",  "application/wasm"},
        {".pdf",   "application/pdf"},
        {".zip",   "application/zip"},
        {".map",   "application/json"},
    };
    return m;
}

static std::string mimeForPath(const std::string& path)
{
    auto dot = path.rfind('.');
    if (dot != std::string::npos) {
        std::string ext = path.substr(dot);
        for (auto& c : ext) { c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); }
        auto it = mimeTypes().find(ext);
        if (it != mimeTypes().end()) return it->second;
    }
    return "application/octet-stream";
}

static bool isBrowserOptionalProbe(const std::string& rel)
{
    std::string s = rel;
    for (char& c : s) { c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); }
    if (s == "favicon.ico" || s == "robots.txt") return true;
    if (s.rfind("apple-touch-icon", 0) == 0) return true;
    if (s.rfind("android-chrome", 0) == 0) return true;
    return false;
}

static bool isPathSafe(const std::string& relPath)
{
    if (relPath.find("..") != std::string::npos) return false;
    if (relPath.find('\\') != std::string::npos) return false;
    if (!relPath.empty() && relPath[0] == '/') return false;
    return true;
}

static std::string readFileBytes(const std::filesystem::path& filepath)
{
    std::ifstream f(filepath, std::ios::binary);
    if (!f.is_open()) return {};
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

// ============================================================================
// Private
// ============================================================================

struct StaticServer::Private
{
    Data* node = nullptr;
    std::string host = "0.0.0.0";
    uint16_t port = 12400;
    transport::HttpProxyServer server{serverRuntime().nextLoop()};
    uint64_t maxRequestBodyBytes = 64ull * 1024 * 1024;
    ConnectionLoops<ExecutionConnection> connections{"static.http"};
    std::mutex mountsMutex;

    struct ProxyRule {
        std::string prefix;
        std::string targetHost;
        std::string targetPort;
        std::string targetPath;
        bool        isHttps   = false;
        uint32_t    timeoutMs = 30000;
    };

    struct Mount {
        std::string prefix;
        std::string root;
        std::string defaultFile = "index.html";
        bool spaFallback = false;
        std::vector<ProxyRule> proxyRules;
    };

    std::vector<Mount> mounts; // sorted by prefix length descending (longest first)

    static void fillRuleFromUrl(ProxyRule& rule, const std::string& target)
    {
        HUrl u;
        u.parse(target);
        rule.isHttps    = transport::iequals(u.scheme, "https");
        rule.targetHost = u.host;
        int port = u.port > 0 ? u.port : (rule.isHttps ? 443 : 80);
        rule.targetPort = std::to_string(port);
        rule.targetPath = u.path;
        while (!rule.targetPath.empty() && rule.targetPath.back() == '/')
            rule.targetPath.pop_back();
    }

    Mount* findMount(const std::string& reqPath);
    void addMountProxy(const std::string& mountPrefix, const std::string& proxyPrefix,
                       const std::string& target, uint32_t timeoutMs);
    std::optional<transport::ProxyTarget> resolveProxy(std::string_view target);
    bool tryServeFile(const Mount& mount, const std::string& relPath,
                      transport::HttpResponse& rep);
};

StaticServer::Private::Mount* StaticServer::Private::findMount(const std::string& reqPath)
{
    for (auto& m : mounts) {
        if (m.prefix == "/" || m.prefix.empty()) continue; // root mount checked last
        if (reqPath.size() >= m.prefix.size() &&
            reqPath.substr(0, m.prefix.size()) == m.prefix &&
            (reqPath.size() == m.prefix.size() || reqPath[m.prefix.size()] == '/')) {
            return &m;
        }
    }
    for (auto& m : mounts) {
        if (m.prefix == "/" || m.prefix.empty()) return &m;
    }
    return nullptr;
}

std::optional<transport::ProxyTarget> StaticServer::Private::resolveProxy(std::string_view target)
{
    std::string reqTarget(target);
    std::string reqPath = reqTarget.substr(0, reqTarget.find_first_of("?#"));
    std::lock_guard<std::mutex> lock(mountsMutex);
    auto mount = findMount(reqPath);
    if (!mount) return std::nullopt;
    std::string relPath = reqPath;
    if (mount->prefix != "/" && !mount->prefix.empty())
        relPath = reqPath.substr(mount->prefix.size());
    for (const auto& rule : mount->proxyRules) {
        if (relPath.size() < rule.prefix.size()) continue;
        if (relPath.substr(0, rule.prefix.size()) != rule.prefix) continue;
        if (relPath.size() > rule.prefix.size() && relPath[rule.prefix.size()] != '/') continue;

        if (rule.targetHost.empty()) continue;

        std::string afterMount = reqTarget.substr(mount->prefix == "/" ? 0 : mount->prefix.size());
        std::string remaining = afterMount.substr(rule.prefix.size());
        std::string upstreamTarget = rule.targetPath + remaining;
        if (upstreamTarget.empty() || upstreamTarget[0] != '/') upstreamTarget = "/" + upstreamTarget;

        return transport::ProxyTarget{
            rule.targetHost, rule.targetPort, upstreamTarget,
            rule.isHttps, rule.timeoutMs
        };
    }
    return std::nullopt;
}

bool StaticServer::Private::tryServeFile(const Mount& mount, const std::string& relPath,
                                         transport::HttpResponse& rep)
{
    if (mount.root.empty()) return false;

    std::string rel = relPath;
    {
        const auto cut = rel.find_first_of("?#");
        if (cut != std::string::npos) rel.erase(cut);
    }
    while (!rel.empty() && rel[0] == '/') rel.erase(rel.begin());
    if (rel.empty()) rel = mount.defaultFile;

    if (!isPathSafe(rel)) return false;

    namespace fs = std::filesystem;
    const fs::path full = (fs::path(mount.root) / rel).lexically_normal();

    std::error_code ec;
    if (!fs::is_regular_file(full, ec)) {
        if (!isBrowserOptionalProbe(rel)) {
            veLogWs("[static] file missing:", full.string(), ec ? ec.message().c_str() : "");
        }
        return false;
    }

    std::string content = readFileBytes(full);
    if (content.empty()) {
        const auto sz = fs::file_size(full, ec);
        if (!ec && sz > 0) {
            veLogWs("[static] file read failed:", full.string());
            return false;
        }
    }

    rep.fillText(std::move(content), HTTP_STATUS_OK, mimeForPath(rel));
    return true;
}

// ============================================================================
// StaticServer
// ============================================================================

StaticServer::StaticServer(Data* node)
    : _p(std::make_unique<Private>())
{
    _p->node = node;
    _p->host = node->get("config/host").toString("0.0.0.0");
    if (_p->host.empty()) _p->host = "0.0.0.0";
    _p->port = static_cast<uint16_t>(node->get("config/port").toInt(12400));
    const auto max_body = node->get("config/max_request_body_bytes").toInt64(64ll * 1024 * 1024);
    _p->maxRequestBodyBytes = static_cast<uint64_t>((std::max)(int64_t{0}, max_body));
    if (const Data* mounts = node->find("config/mounts")) {
        for (const Data* mount : mounts->children()) {
            const auto prefix = mount->get("prefix").toString("/");
            addMount(prefix, mount->get("root").toString(),
                     mount->get("default_file").toString("index.html"),
                     mount->get("spa_fallback").toBool(false));
            if (const Data* proxy = mount->find("proxy")) {
                for (const Data* rule : proxy->children()) {
                    const auto proxyPrefix = rule->get("prefix").toString();
                    const auto target = rule->get("target").toString();
                    if (proxyPrefix.empty() || target.empty()) continue;
                    const int timeoutMs = rule->get("timeout_ms").toInt(30000);
                    _p->addMountProxy(prefix, proxyPrefix, target,
                                      static_cast<uint32_t>((std::max)(1, timeoutMs)));
                }
            }
        }
    }
}

StaticServer::~StaticServer()
{
    stop();
}

void StaticServer::addMount(const std::string& prefix, const std::string& root,
                            const std::string& defaultFile, bool spaFallback)
{
    std::lock_guard<std::mutex> lock(_p->mountsMutex);
    Private::Mount m;
    m.prefix      = prefix;
    m.root        = root;
    m.defaultFile = defaultFile.empty() ? "index.html" : defaultFile;
    m.spaFallback = spaFallback;
    _p->mounts.push_back(std::move(m));
    std::stable_sort(_p->mounts.begin(), _p->mounts.end(),
        [](const Private::Mount& a, const Private::Mount& b) {
            if (a.prefix == "/" || a.prefix.empty()) return false;
            if (b.prefix == "/" || b.prefix.empty()) return true;
            return a.prefix.size() > b.prefix.size();
        });
    veLogDs("[static] mount:", prefix, "->", root);
}

void StaticServer::addMountProxy(const std::string& mountPrefix,
                                 const std::string& proxyPrefix,
                                 const std::string& target)
{
    _p->addMountProxy(mountPrefix, proxyPrefix, target, 30000);
}

void StaticServer::Private::addMountProxy(const std::string& mountPrefix,
                                          const std::string& proxyPrefix,
                                          const std::string& target, uint32_t timeoutMs)
{
    std::lock_guard<std::mutex> lock(mountsMutex);
    for (auto& m : mounts) {
        if (m.prefix != mountPrefix) continue;
        Private::ProxyRule rule;
        rule.prefix    = proxyPrefix;
        rule.timeoutMs = (std::max)(uint32_t{1}, timeoutMs);
        fillRuleFromUrl(rule, target);
        veLogDs("[static proxy] mount", mountPrefix, ":", proxyPrefix, "->", target);
        m.proxyRules.push_back(std::move(rule));
        return;
    }
    veLogWs("[static proxy] mount not found:", mountPrefix);
}

bool StaticServer::updateMountProxy(const std::string& mountPrefix,
                                    const std::string& proxyPrefix,
                                    const std::string& target)
{
    std::lock_guard<std::mutex> lock(_p->mountsMutex);
    for (auto& m : _p->mounts) {
        if (m.prefix != mountPrefix) continue;
        for (auto& rule : m.proxyRules) {
            if (rule.prefix != proxyPrefix) continue;
            if (target.empty()) {
                rule.targetHost.clear();
                rule.targetPort.clear();
                rule.targetPath.clear();
                rule.isHttps = false;
            } else {
                Private::fillRuleFromUrl(rule, target);
            }
            veLogDs("[static proxy] target updated:", proxyPrefix, "->", target);
            return true;
        }
        return false;
    }
    return false;
}

bool StaticServer::start()
{
    _p->server.maxRequestBodyBytes = _p->maxRequestBodyBytes;
    _p->server.resolveProxy = [this](std::string_view target) {
        return _p->resolveProxy(target);
    };
    _p->server.onConnect = [this](const hv::SocketChannelPtr& ch) {
        if (!_p->connections.add(connectionKey(ch), std::make_shared<ExecutionConnection>())) {
            ch->close(false);
        }
    };
    _p->server.onClose = [this](const hv::SocketChannelPtr& ch) {
        _p->connections.remove(connectionKey(ch));
    };
    _p->server.onStaticRequest = [this](const hv::SocketChannelPtr& ch, transport::HttpRequest&& req) {
        postHttpRequest(_p->server, _p->connections.get(connectionKey(ch)), ch, std::move(req),
            [this](const transport::HttpRequest& r, transport::HttpResponse& rep, const auto&) {
                std::string reqPath(r.path());

                Private::Mount snapshot;
                {
                    std::lock_guard<std::mutex> lock(_p->mountsMutex);
                    auto mount = _p->findMount(reqPath);
                    if (!mount) {
                        rep.fillText("Not Found", HTTP_STATUS_NOT_FOUND);
                        return;
                    }
                    snapshot = *mount;
                }
                auto mount = &snapshot;

                std::string relPath = reqPath;
                if (mount->prefix != "/" && !mount->prefix.empty()) {
                    relPath = reqPath.substr(mount->prefix.size());
                }

                if (_p->tryServeFile(*mount, relPath, rep)) return;
                if (mount->spaFallback && !mount->root.empty()) {
                    namespace fs = std::filesystem;
                    const fs::path full = (fs::path(mount->root) / mount->defaultFile).lexically_normal();
                    std::error_code ec;
                    if (fs::is_regular_file(full, ec)) {
                        std::string content = readFileBytes(full);
                        rep.fillText(std::move(content), HTTP_STATUS_OK,
                                     mimeForPath(mount->defaultFile));
                        return;
                    }
                }
                rep.fillText("Not Found", HTTP_STATUS_NOT_FOUND);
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

void StaticServer::stop(bool wait)
{
    const bool was_running = _p->server.isRunning();
    _p->server.stop();
    _p->connections.stop(wait);
    if (was_running) _p->node->set("runtime/listening", false);
}

} // namespace service
} // namespace ve
