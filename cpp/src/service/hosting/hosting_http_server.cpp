// hosting_http_server.cpp — ve::service::HostingServer
#include "ve/service/hosting_service.h"
#include "ve/core/log.h"
#include "ve/core/data.h"
#include "../../util/server_util.h"
#include "../../util/transport/http_proxy_server.h"

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
#include <hv/hurl.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

#include <cctype>
#include <filesystem>
#include <fstream>
#include <optional>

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
        {".mjs",   "application/javascript"},
        {".json",  "application/json"},
        {".xml",   "application/xml"},
        {".urdf",  "application/xml"},
        {".glb",   "model/gltf-binary"},
        {".gltf",  "model/gltf+json"},
        {".dae",   "model/vnd.collada+xml"},
        {".stl",   "model/stl"},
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

static int hexVal(char c) noexcept
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool percentDecode(std::string_view in, std::string& out)
{
    out.clear();
    out.reserve(in.size());
    for (std::size_t i = 0; i < in.size(); ++i) {
        char c = in[i];
        if (c == '%') {
            if (i + 2 >= in.size()) return false;
            int hi = hexVal(in[i + 1]);
            int lo = hexVal(in[i + 2]);
            if (hi < 0 || lo < 0) return false;
            c = static_cast<char>((hi << 4) | lo);
            i += 2;
        }
        if (static_cast<unsigned char>(c) < 0x20 || c == '\\') return false;
        out.push_back(c);
    }
    return true;
}

static bool isPathSafe(const std::string& rel_path)
{
    if (rel_path.find("..") != std::string::npos) return false;
    if (rel_path.find('\\') != std::string::npos) return false;
    if (!rel_path.empty() && rel_path[0] == '/') return false;
    return true;
}

static bool isWithinRoot(const std::filesystem::path& root_canon,
                         const std::filesystem::path& full_canon)
{
    auto rit = root_canon.begin();
    auto fit = full_canon.begin();
    for (; rit != root_canon.end(); ++rit, ++fit) {
        if (rit->empty()) break;
        if (fit == full_canon.end() || *fit != *rit) return false;
    }
    return true;
}

// ============================================================================
// Private
// ============================================================================

struct HostingServer::Private
{
    Data* node = nullptr;
    std::string host = "0.0.0.0";
    uint16_t port = 12400;
    transport::HttpProxyServer server{serverRuntime().nextLoop()};
    uint64_t maxRequestBodyBytes = 64ull * 1024 * 1024;
    ConnectionLoops<ExecutionConnection> connections{"hosting.http"};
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
    bool resolveStaticFile(const Mount& mount, const std::string& raw_rel,
                           std::filesystem::path& out_path, std::string& out_mime);
    bool streamStaticFile(const std::filesystem::path& file_path, const std::string& mime,
                          const std::weak_ptr<hv::SocketChannel>& weak_ch,
                          const std::shared_ptr<ExecutionConnection>& st,
                          bool keep_alive, bool head_only);
};

static std::string normalizePrefix(std::string p)
{
    while (p.size() > 1 && p.back() == '/') p.pop_back();
    return p;
}

HostingServer::Private::Mount* HostingServer::Private::findMount(const std::string& reqPath)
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

std::optional<transport::ProxyTarget> HostingServer::Private::resolveProxy(std::string_view target)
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
        if (rule.prefix != "/") {
            if (relPath.size() < rule.prefix.size()) continue;
            if (relPath.substr(0, rule.prefix.size()) != rule.prefix) continue;
            if (relPath.size() > rule.prefix.size() && relPath[rule.prefix.size()] != '/') continue;
        }

        if (rule.targetHost.empty()) continue;

        std::string afterMount = reqTarget.substr(mount->prefix == "/" ? 0 : mount->prefix.size());
        std::string remaining;
        if (rule.prefix == "/") {
            if (!rule.targetPath.empty() && rule.targetPath.back() == '/' && !afterMount.empty() && afterMount[0] == '/')
                remaining = afterMount.substr(1);
            else
                remaining = afterMount;
        } else {
            remaining = afterMount.substr(rule.prefix.size());
        }
        std::string upstreamTarget = rule.targetPath + remaining;
        if (upstreamTarget.empty() || upstreamTarget[0] != '/') upstreamTarget = "/" + upstreamTarget;

        return transport::ProxyTarget{
            rule.targetHost, rule.targetPort, upstreamTarget,
            rule.isHttps, rule.timeoutMs
        };
    }
    return std::nullopt;
}

bool HostingServer::Private::resolveStaticFile(const Mount& mount, const std::string& raw_rel,
                                              std::filesystem::path& out_path, std::string& out_mime)
{
    if (mount.root.empty()) return false;

    std::string_view sv(raw_rel);
    if (auto cut = sv.find_first_of("?#"); cut != std::string_view::npos) {
        sv = sv.substr(0, cut);
    }
    std::string rel;
    if (!percentDecode(sv, rel)) return false;
    while (!rel.empty() && rel[0] == '/') rel.erase(rel.begin());
    if (rel.empty()) rel = mount.defaultFile;
    if (!isPathSafe(rel)) return false;

    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path root_canon = fs::canonical(fs::u8path(mount.root), ec);
    if (ec) return false;

    const fs::path full_canon = fs::canonical(root_canon / fs::u8path(rel), ec);
    if (ec || !isWithinRoot(root_canon, full_canon) || !fs::is_regular_file(full_canon, ec)) {
        if (!isBrowserOptionalProbe(rel)) {
            veLogWs("[hosting] file missing or blocked:", (root_canon / rel).string(),
                    ec ? ec.message().c_str() : "");
        }
        return false;
    }

    out_path = full_canon;
    out_mime = mimeForPath(full_canon.filename().string());
    return true;
}

bool HostingServer::Private::streamStaticFile(const std::filesystem::path& file_path,
                                             const std::string& mime,
                                             const std::weak_ptr<hv::SocketChannel>& weak_ch,
                                             const std::shared_ptr<ExecutionConnection>& st,
                                             bool keep_alive, bool head_only)
{
    namespace fs = std::filesystem;
    std::error_code ec;
    const uint64_t file_size = fs::file_size(file_path, ec);
    if (ec) return false;

    std::ifstream f(file_path, std::ios::binary);
    if (!f.is_open()) return false;

    static constexpr std::size_t kChunkBytes = 64 * 1024;
    static constexpr std::size_t kHighWater  = 512 * 1024;
    static constexpr std::size_t kLowWater   = 256 * 1024;
    constexpr std::size_t kClosed = (std::numeric_limits<std::size_t>::max)();

    std::string hdr;
    hdr.reserve(160 + (head_only ? 0 : (std::min)(file_size, static_cast<uint64_t>(kChunkBytes))));
    hdr += "HTTP/1.1 200 OK\r\nContent-Type: ";
    hdr += mime;
    hdr += "\r\nContent-Length: ";
    hdr += std::to_string(file_size);
    hdr += "\r\nConnection: ";
    hdr += keep_alive ? "keep-alive" : "close";
    hdr += "\r\n\r\n";

    if (head_only || file_size == 0) {
        server.sendChunkSync(weak_ch, std::move(hdr), !keep_alive);
        return true;
    }

    if (file_size <= kChunkBytes) {
        const std::size_t hlen = hdr.size();
        hdr.resize(hlen + static_cast<std::size_t>(file_size));
        f.read(hdr.data() + hlen, static_cast<std::streamsize>(file_size));
        if (static_cast<uint64_t>(f.gcount()) != file_size) return false;
        server.sendChunkSync(weak_ch, std::move(hdr), !keep_alive);
        return true;
    }

    if (server.sendChunkSync(weak_ch, std::move(hdr), false) == kClosed) return true;

    uint64_t remaining = file_size;
    while (remaining > 0 && st->connected.load(std::memory_order_acquire)) {
        const std::size_t to_read = static_cast<std::size_t>(
            (std::min)(remaining, static_cast<uint64_t>(kChunkBytes)));
        std::string chunk(to_read, '\0');
        f.read(chunk.data(), static_cast<std::streamsize>(to_read));
        const std::size_t got = static_cast<std::size_t>(f.gcount());
        if (got == 0) {
            server.closeChannel(weak_ch);
            return true;
        }
        chunk.resize(got);
        remaining -= got;

        std::size_t queued = server.sendChunkSync(weak_ch, std::move(chunk),
                                                  remaining == 0 && !keep_alive);
        if (queued == kClosed) return true;
        while (remaining > 0 && queued > kHighWater && st->connected.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            queued = server.writeBufSize(weak_ch);
            if (queued == kClosed || queued <= kLowWater) break;
        }
    }
    return true;
}

// ============================================================================
// HostingServer
// ============================================================================

HostingServer::HostingServer(Data* node)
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

HostingServer::~HostingServer()
{
    stop();
}

void HostingServer::addMount(const std::string& prefix, const std::string& root,
                            const std::string& defaultFile, bool spaFallback)
{
    std::lock_guard<std::mutex> lock(_p->mountsMutex);
    Private::Mount m;
    m.prefix      = normalizePrefix(prefix);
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
    veLogDs("[hosting] mount:", prefix, "->", root);
}

void HostingServer::addMountProxy(const std::string& mountPrefix,
                                 const std::string& proxyPrefix,
                                 const std::string& target)
{
    _p->addMountProxy(mountPrefix, proxyPrefix, target, 30000);
}

void HostingServer::Private::addMountProxy(const std::string& mountPrefix,
                                          const std::string& proxyPrefix,
                                          const std::string& target, uint32_t timeoutMs)
{
    std::lock_guard<std::mutex> lock(mountsMutex);
    const std::string normMount = normalizePrefix(mountPrefix);
    const std::string normProxy = normalizePrefix(proxyPrefix);
    for (auto& m : mounts) {
        if (m.prefix != normMount) continue;
        Private::ProxyRule rule;
        rule.prefix    = normProxy;
        rule.timeoutMs = (std::max)(uint32_t{1}, timeoutMs);
        fillRuleFromUrl(rule, target);
        veLogDs("[hosting proxy] mount", normMount, ":", normProxy, "->", target);
        m.proxyRules.push_back(std::move(rule));
        return;
    }
    veLogWs("[hosting proxy] mount not found:", normMount);
}

bool HostingServer::updateMountProxy(const std::string& mountPrefix,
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
            veLogDs("[hosting proxy] target updated:", proxyPrefix, "->", target);
            return true;
        }
        return false;
    }
    return false;
}

bool HostingServer::start()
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
        const bool keep_alive = req.keepAlive;
        const bool head_only  = (req.method == HTTP_HEAD);
        std::weak_ptr<hv::SocketChannel> weak_ch = ch;
        auto state = _p->connections.get(connectionKey(ch));
        if (!state) {
            transport::HttpResponse rep;
            rep.fillText("connection closed", HTTP_STATUS_SERVICE_UNAVAILABLE);
            _p->server.sendResponse(weak_ch, rep, false, head_only);
            return;
        }
        std::weak_ptr<ExecutionConnection> weak_state = state;
        state->loop->post([this, weak_state, weak_ch, req = std::move(req), keep_alive, head_only]() {
            auto st = weak_state.lock();
            if (!st || !st->connected.load(std::memory_order_acquire)) return;

            std::string req_path(req.path());
            Private::Mount snapshot;
            {
                std::lock_guard<std::mutex> lock(_p->mountsMutex);
                auto mount = _p->findMount(req_path);
                if (!mount) {
                    transport::HttpResponse rep;
                    rep.fillText("Not Found", HTTP_STATUS_NOT_FOUND);
                    _p->server.sendResponse(weak_ch, rep, keep_alive, head_only);
                    return;
                }
                snapshot = *mount;
            }

            std::string rel_path = req_path;
            if (snapshot.prefix != "/" && !snapshot.prefix.empty()) {
                rel_path = req_path.substr(snapshot.prefix.size());
            }

            std::filesystem::path resolved;
            std::string mime;
            bool found = _p->resolveStaticFile(snapshot, rel_path, resolved, mime);
            if (!found && snapshot.spaFallback && !snapshot.root.empty()) {
                found = _p->resolveStaticFile(snapshot, snapshot.defaultFile, resolved, mime);
            }
            if (found && _p->streamStaticFile(resolved, mime, weak_ch, st, keep_alive, head_only)) {
                return;
            }

            transport::HttpResponse rep;
            rep.fillText("Not Found", HTTP_STATUS_NOT_FOUND);
            _p->server.sendResponse(weak_ch, rep, keep_alive, head_only);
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

void HostingServer::stop(bool wait)
{
    const bool was_running = _p->server.isRunning();
    _p->server.stop();
    _p->connections.stop(wait);
    if (was_running) _p->node->set("runtime/listening", false);
}

} // namespace service
} // namespace ve
