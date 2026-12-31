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

static constexpr std::size_t STATIC_CHUNK_BYTES = 64 * 1024;
static constexpr std::size_t STATIC_HIGH_WATER  = 512 * 1024;
static constexpr std::size_t STATIC_LOW_WATER   = 256 * 1024;

static std::string normalizePrefix(std::string p)
{
    while (p.size() > 1 && p.back() == '/') p.pop_back();
    return p;
}

struct StaticFileStream
{
    std::ifstream file;
    uint64_t      remaining = 0;
    bool          keep_alive = false;
};

struct HostingConnection : ExecutionConnection
{
    std::unique_ptr<StaticFileStream> stream;
};

// ============================================================================
// Private
// ============================================================================

struct HostingServer::Private
{
    struct MatchedMount {
        const Data* node = nullptr;
        std::string prefix;
    };

    Data* node = nullptr;
    std::shared_ptr<ServerRuntime> runtime{serverRuntime()};
    transport::HttpProxyServer server{runtime->nextLoop()};
    ConnectionLoops<HostingConnection> connections{"hosting.http"};

    MatchedMount matchMount(const std::string& req_path) const;
    std::optional<transport::ProxyTarget> resolveProxy(std::string_view target);
    bool resolveStaticFile(const std::string& root, const std::string& default_file,
                           const std::string& raw_rel,
                           std::filesystem::path& out_path, std::string& out_mime);
    bool streamStaticFile(const std::filesystem::path& file_path, const std::string& mime,
                          const std::weak_ptr<hv::SocketChannel>& weak_ch,
                          const std::shared_ptr<HostingConnection>& st,
                          bool keep_alive, bool head_only);
    void scheduleStaticPump(const std::weak_ptr<HostingConnection>& weak_state,
                            const std::weak_ptr<hv::SocketChannel>& weak_ch);
    void pumpStaticStream(const std::shared_ptr<HostingConnection>& st,
                          const std::weak_ptr<hv::SocketChannel>& weak_ch);
};

HostingServer::Private::MatchedMount HostingServer::Private::matchMount(const std::string& req_path) const
{
    const Data* mounts = node->find("config/mounts");
    if (!mounts) return {};

    MatchedMount best;
    MatchedMount root_fallback;
    for (const Data* mount : mounts->children()) {
        std::string prefix = normalizePrefix(mount->get("prefix").toString("/"));
        if (prefix == "/" || prefix.empty()) {
            if (!root_fallback.node) {
                root_fallback = {mount, std::move(prefix)};
            }
            continue;
        }
        if (req_path.size() >= prefix.size() &&
            req_path.compare(0, prefix.size(), prefix) == 0 &&
            (req_path.size() == prefix.size() || req_path[prefix.size()] == '/')) {
            if (!best.node || prefix.size() > best.prefix.size()) {
                best = {mount, std::move(prefix)};
            }
        }
    }
    return best.node ? best : root_fallback;
}

std::optional<transport::ProxyTarget> HostingServer::Private::resolveProxy(std::string_view target)
{
    std::string req_target(target);
    std::string req_path = req_target.substr(0, req_target.find_first_of("?#"));
    auto matched = matchMount(req_path);
    if (!matched.node) return std::nullopt;

    const Data* proxy = matched.node->find("proxy");
    if (!proxy) return std::nullopt;

    const bool is_root_mount = (matched.prefix == "/" || matched.prefix.empty());
    const std::string rel_path = is_root_mount ? req_path : req_path.substr(matched.prefix.size());

    for (const Data* rule : proxy->children()) {
        const std::string rule_prefix = normalizePrefix(rule->get("prefix").toString());
        if (rule_prefix.empty()) continue;
        if (rule_prefix != "/") {
            if (rel_path.size() < rule_prefix.size()) continue;
            if (rel_path.compare(0, rule_prefix.size(), rule_prefix) != 0) continue;
            if (rel_path.size() > rule_prefix.size() && rel_path[rule_prefix.size()] != '/') continue;
        }

        const std::string target_url = rule->get("target").toString();
        if (target_url.empty()) continue;

        HUrl u;
        u.parse(target_url);
        if (u.host.empty()) continue;

        const bool is_https = transport::iequals(u.scheme, "https");
        const int port = u.port > 0 ? u.port : (is_https ? 443 : 80);
        std::string target_path = u.path;
        while (!target_path.empty() && target_path.back() == '/') {
            target_path.pop_back();
        }

        const std::string after_mount = is_root_mount ? req_target : req_target.substr(matched.prefix.size());
        const std::string remaining = (rule_prefix == "/") ? after_mount : after_mount.substr(rule_prefix.size());
        std::string upstream_target = target_path + remaining;
        if (upstream_target.empty() || upstream_target[0] != '/') {
            upstream_target.insert(upstream_target.begin(), '/');
        }

        const int timeout_ms = rule->get("timeout_ms").toInt(30000);
        return transport::ProxyTarget{
            u.host, std::to_string(port), std::move(upstream_target),
            is_https, static_cast<uint32_t>((std::max)(1, timeout_ms))
        };
    }
    return std::nullopt;
}

bool HostingServer::Private::resolveStaticFile(const std::string& root, const std::string& default_file,
                                               const std::string& raw_rel,
                                               std::filesystem::path& out_path, std::string& out_mime)
{
    if (root.empty()) return false;

    std::string_view sv(raw_rel);
    if (auto cut = sv.find_first_of("?#"); cut != std::string_view::npos) {
        sv = sv.substr(0, cut);
    }
    std::string rel;
    if (!percentDecode(sv, rel)) return false;
    while (!rel.empty() && rel[0] == '/') rel.erase(rel.begin());
    if (rel.empty()) rel = default_file;
    if (!isPathSafe(rel)) return false;

    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path root_canon = fs::canonical(fs::u8path(root), ec);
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
                                              const std::shared_ptr<HostingConnection>& st,
                                              bool keep_alive, bool head_only)
{
    namespace fs = std::filesystem;
    std::error_code ec;
    const uint64_t file_size = fs::file_size(file_path, ec);
    if (ec) return false;

    std::ifstream file(file_path, std::ios::binary);
    if (!file.is_open()) return false;

    std::string hdr;
    hdr.reserve(160 + (head_only ? 0 : (std::min)(file_size, static_cast<uint64_t>(STATIC_CHUNK_BYTES))));
    hdr += "HTTP/1.1 200 OK\r\nContent-Type: ";
    hdr += mime;
    hdr += "\r\nContent-Length: ";
    hdr += std::to_string(file_size);
    hdr += "\r\nConnection: ";
    hdr += keep_alive ? "keep-alive" : "close";
    hdr += "\r\n\r\n";

    if (head_only || file_size == 0) {
        server.sendStaticChunk(weak_ch, std::move(hdr), true, keep_alive);
        return true;
    }

    const std::size_t hdr_len = hdr.size();
    const std::size_t first_read = static_cast<std::size_t>(
        (std::min)(file_size, static_cast<uint64_t>(STATIC_CHUNK_BYTES)));
    hdr.resize(hdr_len + first_read);
    file.read(hdr.data() + hdr_len, static_cast<std::streamsize>(first_read));
    const std::size_t got = static_cast<std::size_t>(file.gcount());
    if (got == 0 || (file_size <= STATIC_CHUNK_BYTES && got != first_read)) return false;
    hdr.resize(hdr_len + got);

    const uint64_t remaining = file_size - got;
    if (remaining == 0) {
        server.sendStaticChunk(weak_ch, std::move(hdr), true, keep_alive);
        return true;
    }

    auto stream = std::make_unique<StaticFileStream>();
    stream->file = std::move(file);
    stream->remaining = remaining;
    stream->keep_alive = keep_alive;
    st->stream = std::move(stream);

    std::weak_ptr<HostingConnection> weak_state = st;
    server.sendStaticChunk(weak_ch, std::move(hdr), false, keep_alive,
                           STATIC_HIGH_WATER, STATIC_LOW_WATER,
                           [this, weak_state, weak_ch]() {
                               scheduleStaticPump(weak_state, weak_ch);
                           });
    return true;
}

void HostingServer::Private::scheduleStaticPump(const std::weak_ptr<HostingConnection>& weak_state,
                                                const std::weak_ptr<hv::SocketChannel>& weak_ch)
{
    auto st = weak_state.lock();
    if (!st || !st->connected.load(std::memory_order_acquire)) return;
    st->loop->post([this, weak_state, weak_ch]() {
        auto conn = weak_state.lock();
        if (!conn || !conn->connected.load(std::memory_order_acquire)) return;
        pumpStaticStream(conn, weak_ch);
    });
}

void HostingServer::Private::pumpStaticStream(const std::shared_ptr<HostingConnection>& st,
                                              const std::weak_ptr<hv::SocketChannel>& weak_ch)
{
    if (!st->stream) return;

    auto& stream = *st->stream;
    const std::size_t to_read = static_cast<std::size_t>(
        (std::min)(stream.remaining, static_cast<uint64_t>(STATIC_CHUNK_BYTES)));
    std::string chunk(to_read, '\0');
    stream.file.read(chunk.data(), static_cast<std::streamsize>(to_read));
    const std::size_t got = static_cast<std::size_t>(stream.file.gcount());
    if (got == 0) {
        st->stream.reset();
        server.closeChannel(weak_ch);
        return;
    }
    chunk.resize(got);
    stream.remaining -= got;

    const bool keep_alive = stream.keep_alive;
    if (stream.remaining == 0) {
        st->stream.reset();
        server.sendStaticChunk(weak_ch, std::move(chunk), true, keep_alive);
        return;
    }

    std::weak_ptr<HostingConnection> weak_state = st;
    server.sendStaticChunk(weak_ch, std::move(chunk), false, keep_alive,
                           STATIC_HIGH_WATER, STATIC_LOW_WATER,
                           [this, weak_state, weak_ch]() {
                               scheduleStaticPump(weak_state, weak_ch);
                           });
}

// ============================================================================
// HostingServer
// ============================================================================

HostingServer::HostingServer(Data* node)
    : _p(std::make_unique<Private>())
{
    _p->node = node;
}

HostingServer::~HostingServer()
{
    stop();
}

bool HostingServer::start()
{
    if (_p->server.isRunning()) return false;
    std::string host = _p->node->get("config/host").toString("0.0.0.0");
    if (host.empty()) host = "0.0.0.0";
    const auto max_body = _p->node->get("config/max_request_body_bytes").toInt64(64ll * 1024 * 1024);
    _p->server.maxRequestBodyBytes = static_cast<uint64_t>((std::max)(int64_t{0}, max_body));
    _p->server.resolveProxy = [this](std::string_view target) {
        return _p->resolveProxy(target);
    };
    _p->server.onConnect = [this](const hv::SocketChannelPtr& ch) {
        if (!_p->connections.add(connectionKey(ch), std::make_shared<HostingConnection>())) {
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
        std::weak_ptr<HostingConnection> weak_state = state;
        state->loop->post([this, weak_state, weak_ch, req = std::move(req), keep_alive, head_only]() {
            auto st = weak_state.lock();
            if (!st || !st->connected.load(std::memory_order_acquire)) return;

            std::string req_path(req.path());
            auto matched = _p->matchMount(req_path);
            if (!matched.node) {
                transport::HttpResponse rep;
                rep.fillText("Not Found", HTTP_STATUS_NOT_FOUND);
                _p->server.sendResponse(weak_ch, rep, keep_alive, head_only);
                return;
            }

            const std::string root = matched.node->get("root").toString();
            std::string default_file = matched.node->get("default_file").toString("index.html");
            if (default_file.empty()) default_file = "index.html";
            const bool spa_fallback = matched.node->get("spa_fallback").toBool(false);

            const bool is_root_mount = (matched.prefix == "/" || matched.prefix.empty());
            std::string rel_path = is_root_mount ? req_path : req_path.substr(matched.prefix.size());

            std::filesystem::path resolved;
            std::string mime;
            bool found = _p->resolveStaticFile(root, default_file, rel_path, resolved, mime);
            if (!found && spa_fallback && !root.empty()) {
                found = _p->resolveStaticFile(root, default_file, default_file, resolved, mime);
            }
            if (found && _p->streamStaticFile(resolved, mime, weak_ch, st, keep_alive, head_only)) {
                return;
            }

            transport::HttpResponse rep;
            rep.fillText("Not Found", HTTP_STATUS_NOT_FOUND);
            _p->server.sendResponse(weak_ch, rep, keep_alive, head_only);
        });
    };

    return bindServer(_p->server, _p->node, host, "HostingServer", 10);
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
