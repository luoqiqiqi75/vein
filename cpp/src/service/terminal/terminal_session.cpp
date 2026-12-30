// terminal_session.cpp — TerminalSession REPL logic
//
// All commands (builtins + session) registered in factory::at("service/repl").
// User commands fall through to command::factory().
// Commands receive TerminalSession* via ctx->get("_session").

#include "terminal_session.h"
#include "ve/core/asset.h"
#include "ve/core/command.h"
#include "ve/core/pipeline.h"
#include "ve/core/impl/json.h"
#include "ve/core/impl/xml.h"
#include "ve/core/impl/md.h"
#include "ve/core/schema.h"
#include "ve/core/res.h"
#include "../../util/factory_keys.h"
#include "../../util/file_io.h"
#include "../../util/parse.h"
#include "../../util/preview.h"

#include <iomanip>
#include <optional>

namespace ve {
namespace service {

using detail::nodeSummary;
using detail::varPreview;
using parse::isInt;

// ============================================================================
// Helpers
// ============================================================================

static std::vector<std::string> split(const std::string& line)
{
    std::vector<std::string> tokens;
    std::string current;
    bool in_quote = false;
    char quote_char = '\0';
    bool escaped = false;

    for (size_t i = 0; i < line.size(); ++i) {
        char ch = line[i];

        if (escaped) {
            current.push_back(ch);
            escaped = false;
            continue;
        }

        if (ch == '\\') {
            escaped = true;
            continue;
        }

        if (!in_quote && (ch == '"' || ch == '\'')) {
            in_quote = true;
            quote_char = ch;
            continue;
        }

        if (in_quote && ch == quote_char) {
            in_quote = false;
            quote_char = '\0';
            continue;
        }

        if (!in_quote && std::isspace(static_cast<unsigned char>(ch))) {
            if (!current.empty()) {
                tokens.push_back(current);
                current.clear();
            }
            continue;
        }

        current.push_back(ch);
    }

    if (!current.empty()) {
        tokens.push_back(current);
    }

    return tokens;
}

// Full-JSON command mode deliberately reads from the untouched input line.
// split() is still used for command discovery and ordinary CLI arguments, but
// it removes quote delimiters and consumes backslashes, which would corrupt a
// JSON body.  A body is eligible only when it starts immediately after the
// resolved command words (and optional "async" prefix).
static bool extractJsonBody(const std::string& line, size_t commandWordCount,
                            std::string& body)
{
    const size_t start = line.find_first_of("{[");
    if (start == std::string::npos || start == 0 ||
        !std::isspace(static_cast<unsigned char>(line[start - 1]))) return false;

    const auto prefixTokens = split(line.substr(0, start));
    if (prefixTokens.size() != commandWordCount) return false;

    body = line.substr(start);
    while (!body.empty() && std::isspace(static_cast<unsigned char>(body.back())))
        body.pop_back();
    return !body.empty();
}

static bool stripTrailingAsync(std::string& line)
{
    size_t end = line.size();
    while (end > 0 && std::isspace(static_cast<unsigned char>(line[end - 1]))) --end;
    if (end < 2 || line[end - 1] != '&' || !std::isspace(static_cast<unsigned char>(line[end - 2])))
        return false;
    size_t cut = end - 1;
    while (cut > 0 && std::isspace(static_cast<unsigned char>(line[cut - 1]))) --cut;
    if (cut == 0) return false;
    line.resize(cut);
    return true;
}

static std::string joinAssetPath(std::string_view cur, std::string_view input)
{
    std::vector<std::string> segs;
    auto pushAll = [&](std::string_view sv) {
        while (!sv.empty()) {
            auto slash = sv.find('/');
            auto seg = (slash == std::string_view::npos) ? sv : sv.substr(0, slash);
            sv = (slash == std::string_view::npos) ? std::string_view{} : sv.substr(slash + 1);
            if (seg.empty() || seg == ".") continue;
            if (seg == "..") {
                if (!segs.empty()) segs.pop_back();
            } else {
                segs.emplace_back(seg);
            }
        }
    };
    if (input.empty() || input[0] != '/') pushAll(cur);
    pushAll(input);
    std::string out;
    for (size_t i = 0; i < segs.size(); ++i) {
        if (i > 0) out.push_back('/');
        out += segs[i];
    }
    return out;
}

static std::string assetMountPrefix(const std::string& full_path, const Asset* node)
{
    if (!node) return {};
    const std::string rel = node->path();
    if (rel.empty()) return full_path;
    if (full_path.size() == rel.size()) return {};
    if (full_path.size() > rel.size() + 1 &&
        full_path.compare(full_path.size() - rel.size(), rel.size(), rel) == 0 &&
        full_path[full_path.size() - rel.size() - 1] == '/') {
        return full_path.substr(0, full_path.size() - rel.size() - 1);
    }
    return {};
}

static std::string assetFullPath(const std::string& mount_prefix, const Asset* node)
{
    if (!node) return mount_prefix;
    const std::string rel = node->path();
    if (mount_prefix.empty()) return rel;
    if (rel.empty()) return mount_prefix;
    return mount_prefix + "/" + rel;
}

static std::string inferSchemaFormat(const std::string& file)
{
    auto dot = file.find_last_of('.');
    if (dot == std::string::npos || dot + 1 >= file.size()) return {};
    std::string ext = file.substr(dot + 1);
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    if (ext == "bin" || ext == "vebn" || ext == "gz") return "bin";
    if (schema::hasSchemaFormat(ext)) return ext;
    return {};
}

static std::vector<std::string> completeAssetPath(const std::string& cur_path, const std::string& token)
{
    bool absolute = !token.empty() && token[0] == '/';
    size_t slash = token.find_last_of('/');
    std::string parentPart, leafPrefix;
    if (slash == std::string::npos) leafPrefix = token;
    else { parentPart = token.substr(0, slash); leafPrefix = token.substr(slash + 1); }

    std::string basePath = absolute
        ? joinAssetPath("", parentPart)
        : joinAssetPath(cur_path, parentPart);
    std::string pathPrefix = (slash == std::string::npos) ? "" : token.substr(0, slash + 1);

    std::vector<std::string> matches;
    bool resolved = asset::with(basePath, [&](Asset* base) {
        for (auto* c : *base) {
            auto nm = c->name();
            if (!nm.empty() && nm.size() >= leafPrefix.size() &&
                nm.compare(0, leafPrefix.size(), leafPrefix) == 0) {
                matches.push_back(pathPrefix + std::string(nm));
            }
        }
    });
    if (!resolved && basePath.empty()) {
        for (const auto& mp : asset::mounts()) {
            if (!mp.empty() && mp.size() >= leafPrefix.size() &&
                mp.compare(0, leafPrefix.size(), leafPrefix) == 0) {
                matches.push_back(pathPrefix + mp);
            }
        }
    }
    return matches;
}

static std::vector<std::string> completeNodePath(Data* root, Data* cur, const std::string& token)
{
    if (!root || !cur) return {};
    bool absolute = !token.empty() && token[0] == '/';
    size_t slash = token.find_last_of('/');
    std::string parentPath, leafPrefix;
    if (slash == std::string::npos) leafPrefix = token;
    else { parentPath = token.substr(0, slash); leafPrefix = token.substr(slash + 1); }
    Data* base = absolute ? root : cur;
    if (!parentPath.empty()) {
        base = absolute ? root->cd(parentPath.substr(1)) : cur->cd(parentPath);
    }
    if (!base) return {};
    std::string pathPrefix = (slash == std::string::npos) ? "" : token.substr(0, slash + 1);
    std::vector<std::string> matches;
    for (auto* c : *base) {
        auto nm = c->name();
        if (!nm.empty() && nm.size() >= leafPrefix.size() && nm.compare(0, leafPrefix.size(), leafPrefix) == 0)
            matches.push_back(pathPrefix + nm);
    }
    return matches;
}

struct CommandMatch
{
    const Factory* owner = nullptr;
    Data* entry = nullptr;
    size_t words = 0;
    std::string key;
};

// Prefer the REPL factory. Within a factory, use the longest callable prefix.
static CommandMatch resolveCommand(const std::vector<std::string>& args)
{
    for (const auto* owner : {&factory::at("service/repl"), &command::factory()}) {
        CommandMatch match;
        Data* cur = owner->data();
        std::string key;
        for (size_t i = 0; i < args.size() && cur; ++i) {
            if (args[i].empty() || args[i][0] == '.' || args[i].find(VE_NODE_PATH_SEP) != std::string::npos)
                break;
            const std::string seg = Data::normalize(args[i], VE_FACTORY_KEY_SEP);
            if (seg.empty()) break;
            cur = cur->find(seg);
            if (!cur) break;
            if (i) key += VE_FACTORY_KEY_SEP;
            key += args[i];
            if (cur->get().isCallable()) match = {owner, cur, i + 1, key};
        }
        if (match.entry) return match;
    }
    return {};
}

static void updateCurrentFromOut(Data*& current, Data* out)
{
    if (auto* cd = out->find("current")) {
        if (auto* p = cd->get().toPointer()) {
            current = static_cast<Data*>(p);
        }
    }
}

static std::string renderCommandOutput(Data* out, const Result& r)
{
    if (r.isError()) {
        return r.message().empty() ? std::string("command failed\n") : r.message() + "\n";
    }
    if (out) {
        if (auto* text = out->find("text")) {
            return text->getString();
        }
        if (!out->get().isNull()) {
            return out->get().toString();
        }
    }
    return {};
}

static std::string renderCmdResult(Data* out, const Result& r, bool color = true)
{
    const char* red   = color ? "\x1b[31m" : "";
    const char* green = color ? "\x1b[32m" : "";
    const char* cyan  = color ? "\x1b[36m" : "";
    const char* reset = color ? "\x1b[0m"  : "";

    std::string s;
    if (r.isError()) {
        s += red; s += "error"; s += reset;
        if (!r.message().empty()) s += ": " + r.message();
        s += "\n";
        return s;
    }
    s += green; s += "ok"; s += reset;
    if (!r.message().empty()) s += ": " + r.message();
    s += "\n";
    if (out) {
        for (auto* c : *out) {
            s += "  "; s += cyan; s += c->name(); s += reset;
            s += " " + c->dump(-1, 2, 2, color);
        }
    }
    return s;
}

static std::string availableSchemaFormatsText()
{
    std::vector<std::string> formats = schema::schemaFormatNames();
    if (std::find(formats.begin(), formats.end(), "var") == formats.end()) {
        formats.push_back("var");
    }
    std::string out = "available formats:";
    for (size_t i = 0; i < formats.size(); ++i) {
        out += (i == 0 ? " " : ", ");
        out += formats[i];
    }
    return out;
}

// ============================================================================
// Repl command helpers
// ============================================================================

static TerminalSession* sess(Data* ctx)
{
    return static_cast<TerminalSession*>(ctx->get("_session").as<Session*>());
}

struct C {
    std::string reset;
    std::string dim;
    std::string cyan;
    std::string green;
    std::string yellow;
    std::string bold;
    static C from(Data* ctx) {
        if (!sess(ctx)->useColor()) return {};
        return {"\x1b[0m","\x1b[2m","\x1b[36m","\x1b[32m","\x1b[33m","\x1b[1m"};
    }
};

static Data* resolveNode(Data* root, Data* cur, const std::string& path)
{
    if (path.empty() || path == ".") return cur;
    return path[0] == '/' ? root->cd(path.substr(1)) : cur->cd(path);
}

static void setCurrentOut(Data* out, Data* cur, Data* root)
{
    out->at("current")->set(Var::ptr(cur));
    if (root) out->at("path")->set(cur->path(root));
}

static void setTextOut(Data* out, const std::string& text)
{
    if (!text.empty()) out->at("text")->set(text);
}

static Result assetReadOnlyError()
{
    return Result::fail("asset mode is read-only (use 'data' to switch, or 'asset mount/unmount/from/to')");
}

static std::string formatAssetMountList(const C& c)
{
    Strings mps = asset::mounts();
    if (mps.empty()) return "  (no mounted assets)\n";
    std::sort(mps.begin(), mps.end());
    std::string text;
    for (int i = 0; i < mps.sizeAsInt(); ++i) {
        const std::string& mp = mps[i];
        std::string label = mp.empty() ? "/" : mp;
        int children = 0;
        Var val;
        asset::with(mp, [&](Asset* a) {
            children = a->count();
            val = a->get();
        });
        text += "  " + c.dim + "[" + std::to_string(i) + "]" + c.reset + " " + c.cyan + label + c.reset;
        text += "  " + c.dim + "(" + std::to_string(children) + " children)" + c.reset;
        if (!val.isNull()) text += "  = " + c.green + varPreview(val) + c.reset;
        text += "\n";
    }
    text += "  " + c.dim + "(" + std::to_string(mps.size()) + " mounted)" + c.reset + "\n";
    return text;
}

// ============================================================================
// repl:: command implementations — Proc(ctx, in, out)
// ============================================================================

namespace repl {

static Result cd(Data* ctx, Data* in, Data* out)
{
    auto* s = sess(ctx);
    const std::string path = in->get("path").toString();
    if (path.empty()) return Result::fail("usage: cd <path>");
    if (s->isAssetMode()) {
        std::string target = joinAssetPath(s->assetPath(), path);
        if (target.empty()) {
            s->setAssetPath("");
            return Result::ok();
        }
        if (asset::with(target, [](Asset*) {})) {
            s->setAssetPath(target);
            return Result::ok();
        }
        // Climbing out of a multi-segment mount root (e.g. "wiki/en" + "..") lands at asset:/
        if (path == ".." && !s->assetPath().empty()) {
            bool atMountRoot = false;
            asset::with(s->assetPath(), [&](Asset* cur) { atMountRoot = (cur->parent() == nullptr); });
            if (atMountRoot) {
                s->setAssetPath("");
                return Result::ok();
            }
        }
        return Result::fail("asset not found: " + path);
    }
    auto* n = resolveNode(s->root, s->current, path);
    if (!n) return Result::fail("not found: " + path);
    s->current = n;
    setCurrentOut(out, s->current, s->root);
    return Result::ok();
}

static Result pwd(Data* ctx, Data*, Data* out)
{
    auto* s = sess(ctx);
    auto c = C::from(ctx);
    if (s->isAssetMode()) {
        setTextOut(out, c.cyan + ("asset:/" + s->assetPath()) + c.reset + "\n");
        return Result::ok();
    }
    setTextOut(out, c.cyan + ("/" + s->current->path(s->root)) + c.reset + "\n");
    return Result::ok();
}

static Result root(Data* ctx, Data*, Data* out)
{
    auto* s = sess(ctx);
    if (s->isAssetMode()) {
        s->setAssetPath("");
        return Result::ok();
    }
    s->current = s->root;
    setCurrentOut(out, s->current, s->root);
    return Result::ok();
}

static Result up(Data* ctx, Data* in, Data* out)
{
    auto* s = sess(ctx);
    const int n = in->get("levels").toInt(1);
    if (s->isAssetMode()) {
        if (n <= 0) return Result::ok();
        if (s->assetPath().empty()) return Result::fail("cannot go up " + std::to_string(n) + " levels");
        std::string nextPath;
        bool ok = false;
        asset::with(s->assetPath(), [&](Asset* cur) {
            std::string mp = assetMountPrefix(s->assetPath(), cur);
            if (Asset* p = cur->parent(n)) {
                nextPath = assetFullPath(mp, p);
                ok = true;
            } else {
                int depth = 0;
                for (Asset* t = cur; t->parent(); t = t->parent()) ++depth;
                if (n == depth + 1) {
                    nextPath.clear();
                    ok = true;
                }
            }
        });
        if (!ok) return Result::fail("cannot go up " + std::to_string(n) + " levels");
        s->setAssetPath(std::move(nextPath));
        return Result::ok();
    }
    auto* p = s->current->parent(n);
    if (!p) return Result::fail("cannot go up " + std::to_string(n) + " levels");
    s->current = p;
    setCurrentOut(out, s->current, s->root);
    return Result::ok();
}

// A missing neighbor leaves the cursor in place. The command decides how to report it.
template<typename Navigate>
static std::optional<Result> tryStep(Data* ctx, Data* out, Navigate navigate)
{
    auto* s = sess(ctx);
    const auto c = C::from(ctx);
    std::string summary;
    if (s->isAssetMode()) {
        std::optional<std::string> nextPath;
        const bool found = asset::with(s->assetPath(), [&](Asset* cur) {
            if (auto* target = navigate(cur)) {
                nextPath = assetFullPath(assetMountPrefix(s->assetPath(), cur), target);
                summary = nodeSummary(target);
            }
        });
        if (!found) return Result::fail("not inside a mounted asset");
        if (!nextPath) return std::nullopt;
        s->setAssetPath(std::move(*nextPath));
    } else {
        auto* target = navigate(s->current);
        if (!target) return std::nullopt;
        s->current = target;
        summary = nodeSummary(target);
        setCurrentOut(out, target, s->root);
    }
    setTextOut(out, "-> " + c.cyan + summary + c.reset + "\n");
    return Result::ok();
}

static Result first(Data* ctx, Data*, Data* out)
{
    if (auto result = tryStep(ctx, out, [](auto* n) { return n->first(); })) return *result;
    setTextOut(out, "  (no children)\n");
    return Result::ok();
}

static Result last(Data* ctx, Data*, Data* out)
{
    if (auto result = tryStep(ctx, out, [](auto* n) { return n->last(); })) return *result;
    setTextOut(out, "  (no children)\n");
    return Result::ok();
}

static Result prev(Data* ctx, Data*, Data* out)
{
    if (auto result = tryStep(ctx, out, [](auto* n) { return n->prev(); })) return *result;
    setTextOut(out, "  (no prev sibling)\n");
    return Result::ok();
}

static Result next(Data* ctx, Data*, Data* out)
{
    if (auto result = tryStep(ctx, out, [](auto* n) { return n->next(); })) return *result;
    setTextOut(out, "  (no next sibling)\n");
    return Result::ok();
}

static Result sibling(Data* ctx, Data* in, Data* out)
{
    const Var off_v = in->get("offset");
    if (!off_v.isInt()) return Result::fail("usage: sibling <offset>");
    const int off = off_v.toInt();
    if (auto result = tryStep(ctx, out, [off](auto* n) { return n->sibling(off); })) return *result;
    return Result::fail("no sibling at offset " + std::to_string(off));
}

static Result ls(Data* ctx, Data* in, Data* out)
{
    auto* s = sess(ctx);
    auto c = C::from(ctx);
    const std::string path_str = in->get("path").toString();
    const bool show_tree = in->get("tree").toBool(false);
    const bool show_names = in->get("names").toBool(false);
    const bool show_long = in->get("long").toBool(false);

    if (s->isAssetMode()) {
        std::string target = path_str.empty() ? s->assetPath() : joinAssetPath(s->assetPath(), path_str);
        if (target.empty() && !asset::mounted("")) {
            setTextOut(out, formatAssetMountList(c));
            return Result::ok();
        }
        std::string text;
        bool found = asset::with(target, [&](Asset* t) {
            if (show_tree) {
                text = t->dump(-1, 2, 2, s->useColor());
                return;
            }
            if (show_names) {
                auto names = t->childNames();
                int anon_cnt = 0;
                for (auto* ch : *t) if (ch->name().empty()) ++anon_cnt;
                if (anon_cnt > 0) text += "  " + c.dim + "(anon) x" + std::to_string(anon_cnt) + c.reset + "\n";
                for (auto& nm : names) text += "  " + c.cyan + nm + c.reset + "\n";
                return;
            }
            if (show_long) {
                std::string nm = t->name().empty() ? "(anon)" : std::string(t->name());
                text += "  " + c.dim + "name:" + c.reset + "      " + c.cyan + nm + c.reset + "\n";
                text += "  " + c.dim + "path:" + c.reset + "      " + c.cyan + "asset:/" + target + c.reset + "\n";
                text += "  " + c.dim + "mode:" + c.reset + "      asset (read-only)\n";
                text += "  " + c.dim + "parent:" + c.reset + "    " + (t->parent() ? nodeSummary(t->parent()) : "(none)") + "\n";
                text += "  " + c.dim + "children:" + c.reset + "  " + std::to_string(t->count()) + "\n";
                text += "  " + c.dim + "empty:" + c.reset + "     " + std::string(t->empty() ? "yes" : "no") + "\n";
                const Var v = t->get();
                if (!v.isNull()) {
                    text += "  " + c.dim + "value:" + c.reset + "     " + c.green + varPreview(v) + c.reset + "\n";
                    text += "  " + c.dim + "type:" + c.reset + "      " + c.yellow + Var::typeName(v.type()) + c.reset + "\n";
                } else {
                    text += "  " + c.dim + "value:" + c.reset + "     (none)\n";
                }
                return;
            }
            int total = t->count();
            if (total == 0) { text = "  (empty)\n"; return; }
            for (int i = 0; i < total; ++i) {
                auto* ch = t->child(i);
                std::string nm = ch->name().empty() ? "(anon)" : std::string(ch->name());
                text += "  " + c.dim + "[" + std::to_string(i) + "]" + c.reset + " " + c.cyan + nm + c.reset;
                auto k = t->keyOf(ch, i);
                if (k != nm && k != "(anon)") text += "  " + c.dim + "(key: " + k + ")" + c.reset;
                const Var cv = ch->get();
                if (!cv.isNull()) text += "  = " + c.green + varPreview(cv) + c.reset;
                text += "\n";
            }
            text += "  " + c.dim + "(" + std::to_string(total) + " total)" + c.reset + "\n";
        });
        if (!found) return Result::fail("asset not found: " + (path_str.empty() ? ("asset:/" + target) : path_str));
        setTextOut(out, text);
        return Result::ok();
    }

    Data* t = path_str.empty() ? s->current : resolveNode(s->root, s->current, path_str);
    if (!t) return Result::fail("not found: " + path_str);

    if (show_tree) {
        setTextOut(out, t->dump(-1, 2, 2, s->useColor())); return Result::ok();
    }
    if (show_names) {
        std::string text;
        auto names = t->childNames();
        int anon_cnt = 0;
        for (auto* ch : *t) if (ch->name().empty()) ++anon_cnt;
        if (anon_cnt > 0) text += "  " + c.dim + "(anon) x" + std::to_string(anon_cnt) + c.reset + "\n";
        for (auto& nm : names) text += "  " + c.cyan + nm + c.reset + "\n";
        setTextOut(out, text); return Result::ok();
    }
    if (show_long) {
        std::string text;
        auto nm = t->name().empty() ? "(anon)" : t->name();
        text += "  " + c.dim + "name:" + c.reset + "      " + c.cyan + nm + c.reset + "\n";
        text += "  " + c.dim + "path:" + c.reset + "      " + c.cyan + "/" + t->path(s->root) + c.reset + "\n";
        text += "  " + c.dim + "parent:" + c.reset + "    " + std::string(t->parent() ? nodeSummary(t->parent()) : "(none)") + "\n";
        text += "  " + c.dim + "children:" + c.reset + "  " + std::to_string(t->count()) + "\n";
        text += "  " + c.dim + "empty:" + c.reset + "     " + std::string(t->empty() ? "yes" : "no") + "\n";
        if (!t->get().isNull()) {
            const auto& v = t->get();
            text += "  " + c.dim + "value:" + c.reset + "     " + c.green + varPreview(v) + c.reset + "\n";
            text += "  " + c.dim + "type:" + c.reset + "      " + c.yellow + Var::typeName(v.type()) + c.reset + "\n";
        } else { text += "  " + c.dim + "value:" + c.reset + "     (none)\n"; }
        text += "  " + c.dim + "watching:" + c.reset + "  " + std::string(t->isWatching() ? "yes" : "no") + "\n";
        text += "  " + c.dim + "silent:" + c.reset + "    " + std::string(t->isSilent() ? "yes" : "no") + "\n";
        setTextOut(out, text); return Result::ok();
    }

    int total = t->count();
    if (total == 0) { setTextOut(out, "  (empty)\n"); return Result::ok(); }
    std::string text;
    for (int i = 0; i < total; ++i) {
        auto* ch = t->child(i);
        auto nm = ch->name().empty() ? "(anon)" : ch->name();
        text += "  " + c.dim + "[" + std::to_string(i) + "]" + c.reset + " " + c.cyan + nm + c.reset;
        auto k = t->keyOf(ch, i);
        if (k != nm && k != "(anon)") text += "  " + c.dim + "(key: " + k + ")" + c.reset;
        if (!ch->get().isNull()) text += "  = " + c.green + varPreview(ch->get()) + c.reset;
        text += "\n";
    }
    text += "  " + c.dim + "(" + std::to_string(total) + " total)" + c.reset + "\n";
    setTextOut(out, text);
    return Result::ok();
}

static Result get(Data* ctx, Data* in, Data* out)
{
    auto* s = sess(ctx);
    auto c = C::from(ctx);
    const std::string path_str = in->get("path").toString();
    const bool show_type = in->get("type").toBool(false);

    if (s->isAssetMode()) {
        std::string target = path_str.empty() ? s->assetPath() : joinAssetPath(s->assetPath(), path_str);
        std::string text;
        bool found = asset::with(target, [&](Asset* t) {
            const Var v = t->get();
            if (show_type) {
                text = c.yellow + std::string(Var::typeName(v.type())) + c.reset + "\n";
            } else if (v.isNull()) {
                text = "(none)\n";
            } else {
                text = c.green + varPreview(v, 256) + c.reset + "  " + c.dim + "(" + Var::typeName(v.type()) + ")" + c.reset + "\n";
            }
        });
        if (!found) return Result::fail("asset not found: " + (path_str.empty() ? ("asset:/" + target) : path_str));
        setTextOut(out, text);
        return Result::ok();
    }

    Data* t = path_str.empty() ? s->current : resolveNode(s->root, s->current, path_str);
    if (!t) return Result::fail("not found: " + path_str);
    if (show_type) {
        setTextOut(out, c.yellow + std::string(Var::typeName(t->get().type())) + c.reset + "\n");
        return Result::ok();
    }
    if (t->get().isNull()) { setTextOut(out, "(none)\n"); return Result::ok(); }
    const auto& v = t->get();
    setTextOut(out, c.green + varPreview(v, 256) + c.reset + "  " + c.dim + "(" + Var::typeName(v.type()) + ")" + c.reset + "\n");
    return Result::ok();
}

static Result set(Data* ctx, Data* in, Data* out)
{
    auto* s = sess(ctx);
    if (s->isAssetMode()) return assetReadOnlyError();
    auto c = C::from(ctx);
    const Data* path_node = in->find("path");
    const Data* val_node = in->find("value");

    if (in->get("null").toBool(false)) {
        if (val_node) return Result::fail("usage: set [path] --null");
        Data* t = path_node ? resolveNode(s->root, s->current, path_node->getString()) : s->current;
        if (!t) return Result::fail("not found: " + path_node->getString());
        t->set(Var());
        setTextOut(out, "value cleared\n");
        return Result::ok();
    }

    if (in->get("trigger").toBool(false)) {
        if (val_node) return Result::fail("usage: set [path] --trigger");
        Data* t = path_node ? resolveNode(s->root, s->current, path_node->getString()) : s->current;
        if (!t) return Result::fail("not found: " + path_node->getString());
        t->trigger();
        setTextOut(out, "triggered: " + c.cyan + nodeSummary(t) + c.reset + "\n");
        return Result::ok();
    }

    Data* t = s->current;
    Var v;
    if (val_node) {
        if (path_node) {
            t = resolveNode(s->root, s->current, path_node->getString());
            if (!t) return Result::fail("not found: " + path_node->getString());
        }
        const Var raw = val_node->get();
        v = raw.isString() ? parse::parseValue(raw.toString()) : raw;
    } else if (path_node) {
        const Var raw = path_node->get();
        v = raw.isString() ? parse::parseValue(raw.toString()) : raw;
    } else {
        v = parse::parseValue("");
    }

    t->set(std::move(v));
    setTextOut(out, "set: " + c.green + varPreview(t->get()) + c.reset + "  " + c.dim + "(" + Var::typeName(t->get().type()) + ")" + c.reset + "\n");
    return Result::ok();
}

static Result mk(Data* ctx, Data* in, Data* out)
{
    auto* s = sess(ctx);
    if (s->isAssetMode()) return assetReadOnlyError();
    auto c = C::from(ctx);
    const std::string path = in->get("path").toString();
    const std::string name = in->get("name").toString();
    const bool anon = in->get("anon").toBool(false);
    if (!name.empty() || anon) {
        auto* t = resolveNode(s->root, s->current, path);
        if (!t) return Result::fail("not found: " + path);
        const int overlap = in->get("overlap").toInt(0);
        const Data* at_node = in->find("at");
        const bool has_at = at_node && at_node->get().isInt();
        if (anon) {
            auto* n = t->append(overlap);
            if (n) setTextOut(out, "appended " + std::to_string(1 + overlap) + " anon -> index: " + c.cyan + std::to_string(t->indexOf(n)) + c.reset + "\n");
            else return Result::fail("append failed");
            return Result::ok();
        }
        if (has_at) {
            const int idx = at_node->getInt();
            auto* ch = new Data(name);
            if (t->insert(ch, idx)) setTextOut(out, "inserted " + c.cyan + "'" + name + "'" + c.reset + " at [" + std::to_string(idx) + "]\n");
            else { delete ch; return Result::fail("insert failed"); }
            return Result::ok();
        }
        auto* n = t->append(name, overlap);
        if (n) setTextOut(out, "appended " + std::to_string(1 + overlap) + " " + c.cyan + "'" + name + "'" + c.reset + " -> last: " + t->keyOf(n) + "\n");
        else return Result::fail("append failed");
        return Result::ok();
    }
    if (path.empty()) return Result::fail("usage: mk <path> | mk -n <name> [-o N] [-a] [--at IDX]");
    bool absolute = path[0] == '/';
    Data* base = absolute ? s->root : s->current;
    std::string rel_path = absolute ? path.substr(1) : path;
    auto* n = base->at(rel_path);
    if (n) setTextOut(out, "created: " + c.cyan + "/" + n->path(s->root) + c.reset + "\n");
    else return Result::fail("create failed");
    return Result::ok();
}

static Result rm(Data* ctx, Data* in, Data* out)
{
    auto* s = sess(ctx);
    if (s->isAssetMode()) return assetReadOnlyError();
    auto c = C::from(ctx);
    const std::string path = in->get("path").toString();
    auto* t = resolveNode(s->root, s->current, path);
    if (!t) return Result::fail("not found: " + path);
    auto reset_current_if_deleted = [&](Data* victim) {
        if (!victim) return;
        if (s->current == victim || victim->isAncestorOf(s->current)) {
            s->current = victim->parent() ? victim->parent() : s->root;
        }
    };
    if (in->get("clear").toBool(false)) {
        if (t->isAncestorOf(s->current)) s->current = t;
        int n = t->count();
        t->clear();
        setTextOut(out, "cleared " + std::to_string(n) + " children\n");
        return Result::ok();
    }
    if (const Data* idx_node = in->find("index")) {
        if (!idx_node->get().isInt()) return Result::fail("usage: rm -i <index>");
        const int idx = idx_node->getInt();
        Data* victim = t->child(idx);
        reset_current_if_deleted(victim);
        if (t->remove(victim)) setTextOut(out, "removed " + c.dim + std::string("[") + std::to_string(idx) + "]" + c.reset + "\n");
        else return Result::fail("no child at index " + std::to_string(idx));
        return Result::ok();
    }
    if (in->find("name")) {
        const std::string nm = in->get("name").toString();
        if (nm.empty()) return Result::fail("usage: rm -n <name> [-o N]");
        const int overlap = in->get("overlap").toInt(0);
        Data* victim = t->child(nm, overlap);
        reset_current_if_deleted(victim);
        if (t->remove(victim)) setTextOut(out, "removed " + c.cyan + std::string("'") + nm + "'" + c.reset + "\n");
        else return Result::fail("no child '" + nm + "' overlap " + std::to_string(overlap));
        return Result::ok();
    }
    if (in->find("all")) {
        const std::string nm = in->get("all").toString();
        if (nm.empty()) return Result::fail("usage: rm --all <name>");
        int n = 0;
        for (Data* victim : t->children(nm)) {
            reset_current_if_deleted(victim);
            if (t->remove(victim)) ++n;
        }
        setTextOut(out, "removed " + std::to_string(n) + " children named " + c.cyan + "'" + nm + "'" + c.reset + "\n");
        return Result::ok();
    }
    if (!path.empty()) {
        bool absolute = path[0] == '/';
        Data* base = absolute ? s->root : s->current;
        std::string rel_path = absolute ? path.substr(1) : path;
        Data* victim = base->find(rel_path);
        if (victim && victim != base) reset_current_if_deleted(victim);
        if (base->erase(rel_path)) setTextOut(out, "removed\n");
        else return Result::fail("not found or is root");
        return Result::ok();
    }
    return Result::fail("usage: rm [path] | rm -i IDX | rm -n NAME [-o N] | rm --all NAME | rm -c");
}

static Result mv(Data* ctx, Data* in, Data* out)
{
    auto* s = sess(ctx);
    if (s->isAssetMode()) return assetReadOnlyError();
    auto c = C::from(ctx);
    const std::string src_path = in->get("src").toString();
    if (src_path.empty()) return Result::fail("usage: mv <src> [dest] [--at INDEX]");
    auto* src = resolveNode(s->root, s->current, src_path);
    if (!src) return Result::fail("not found: " + src_path);
    const std::string dest_path = in->get("dest").toString();
    auto* dest = dest_path.empty() ? s->current : resolveNode(s->root, s->current, dest_path);
    if (!dest) return Result::fail("dest not found: " + dest_path);
    if (src == dest || src->isAncestorOf(dest)) return Result::fail("cannot move node into itself or its descendant");
    if (const Data* at_node = in->find("at")) {
        if (!at_node->get().isInt()) return Result::fail("invalid index");
        const int idx = at_node->getInt();
        if (dest->insert(src, idx)) setTextOut(out, "moved to [" + std::to_string(idx) + "] " + c.cyan + src->path(s->root) + c.reset + "\n");
        else return Result::fail("insert failed");
        return Result::ok();
    }
    if (!dest->insert(src)) return Result::fail("insert failed");
    setTextOut(out, "moved to " + c.cyan + src->path(s->root) + c.reset + "\n");
    return Result::ok();
}

static Result reorder(Data* ctx, Data* in, Data* out)
{
    auto* s = sess(ctx);
    if (s->isAssetMode()) return assetReadOnlyError();
    auto c = C::from(ctx);
    const std::string path_str = in->get("path").toString();
    Data* target = path_str.empty() ? s->current : resolveNode(s->root, s->current, path_str);
    if (!target) return Result::fail("not found: " + path_str);

    const Data* from_node = in->find("from");
    const Data* to_node = in->find("to");
    if (from_node || to_node) {
        if (!from_node || !to_node) return Result::fail("usage: reorder [-p PATH] -f FROM -t TO | reorder [-p PATH] <key|idx>...");
        if (!from_node->get().isInt() || !to_node->get().isInt()) return Result::fail("from and to must be integers");
        const int sz = target->count();
        int from = from_node->getInt();
        int to = to_node->getInt();
        if (from < 0) from += sz;
        if (to < 0) to += sz;
        if (sz == 0 || from < 0 || from >= sz || to < 0 || to >= sz) return Result::fail("index out of range");
        bool changed = target->reorder(from, to);
        setTextOut(out, changed ? ("reordered " + c.cyan + "/" + target->path(s->root) + c.reset + "\n") : "unchanged\n");
        return Result::ok();
    }

    const Data* order_node = in->find("order");
    if (!order_node || order_node->empty()) {
        return Result::fail("usage: reorder [-p PATH] -f FROM -t TO | reorder [-p PATH] <key|idx>...");
    }

    Data::Datas picked;
    picked.reserve(static_cast<size_t>(order_node->count()));
    for (const Data* item : *order_node) {
        if (item->get().isInt()) {
            if (auto* ch = target->child(item->getInt())) picked.push_back(ch);
        } else {
            const std::string tok = item->getString();
            if (isInt(tok)) {
                if (auto* ch = target->child(std::stoi(tok))) picked.push_back(ch);
            } else if (auto* ch = static_cast<const Data*>(target)->atKey(tok)) {
                picked.push_back(ch);
            }
        }
    }
    bool changed = target->reorder(picked);
    setTextOut(out, changed ? ("reordered " + c.cyan + "/" + target->path(s->root) + c.reset + "\n") : "unchanged\n");
    return Result::ok();
}

static Result cp(Data* ctx, Data* in, Data* out)
{
    auto* s = sess(ctx);
    if (s->isAssetMode()) return assetReadOnlyError();
    auto c = C::from(ctx);
    const std::string src_path = in->get("src").toString();
    if (src_path.empty()) return Result::fail("usage: cp <src> [dest] [-r] [-u] [-I] [-R]");
    auto* src = resolveNode(s->root, s->current, src_path);
    if (!src) return Result::fail("not found: " + src_path);
    const std::string dest_path = in->get("dest").toString();
    auto* dest = dest_path.empty() ? s->current : resolveNode(s->root, s->current, dest_path);
    if (!dest) return Result::fail("dest not found: " + dest_path);
    if (src == dest) return Result::fail("cannot copy node onto itself");
    if (src->isAncestorOf(dest) || dest->isAncestorOf(src))
        return Result::fail("cannot copy between overlapping subtrees");
    const bool ai = !in->get("no-insert").toBool(false);
    const bool ar = in->get("remove").toBool(false);
    const bool au = in->get("update").toBool(false);
    const bool arp = !in->get("no-replace").toBool(false);
    int copy_flags = (ai ? Data::COPY_INSERT : 0) | (ar ? Data::COPY_REMOVE : 0)
                   | (au ? Data::COPY_UPDATE : 0) | (arp ? Data::COPY_REPLACE : 0);
    dest->copy(src, copy_flags);
    setTextOut(out, "copied " + c.cyan + "/" + src->path(s->root) + c.reset + " -> " + c.cyan + "/" + dest->path(s->root) + c.reset
        + "  " + c.dim + "(insert:" + std::string(ai?"on":"off") + ", remove:" + std::string(ar?"on":"off")
        + ", update:" + std::string(au?"on":"off") + ", replace:" + std::string(arp?"on":"off") + ")" + c.reset + "\n");
    return Result::ok();
}

static std::string formatHexDump(std::string_view bytes)
{
    std::ostringstream oss;
    oss << std::hex << std::setfill('0');
    for (size_t i = 0; i < bytes.size(); ++i) {
        if (i > 0) oss << (i % 16 == 0 ? "\n" : " ");
        oss << std::setw(2) << static_cast<int>(static_cast<uint8_t>(bytes[i]));
    }
    oss << "\n(" << std::dec << bytes.size() << " bytes)\n";
    return oss.str();
}

static Result schema(Data* ctx, Data* in, Data* out)
{
    auto* s = sess(ctx);
    const std::string format = in->get("format").toString();
    if (format.empty()) {
        setTextOut(out, availableSchemaFormatsText() + "\n");
        return Result::ok();
    }
    const std::string path_str = in->get("path").toString();
    const Data* input_node = in->find("input");
    const bool is_input = (input_node != nullptr);
    const std::string input_content = input_node ? input_node->getString() : std::string{};
    const std::string file = in->get("file").toString();
    const int depth = in->get("depth").toInt(-1);

    if (s->isAssetMode()) {
        std::string target = path_str.empty() ? s->assetPath() : joinAssetPath(s->assetPath(), path_str);
        if (is_input) {
            Asset::Pack pack;
            if (!file.empty()) {
                if (format == "bin") {
                    std::filesystem::path src;
                    if (auto r = file_io::resolve(file, false, src); r.isError()) return r;
                    pack = Asset::open(src.u8string());
                    if (!pack) return Result::fail("cannot open bin asset: " + file);
                } else {
                    std::string content;
                    if (auto r = file_io::readBytes(file, content); r.isError()) return r;
                    pack = schema::schemaToAsset(format, content);
                }
            } else if (!input_content.empty()) {
                pack = schema::schemaToAsset(format, input_content);
            } else {
                return Result::fail("usage: schema " + format + " [mount_path] -i <content> | -i -f <file>");
            }
            if (!pack) return Result::fail("parse failed: " + format);
            if (!asset::mount(target, std::move(pack))) return Result::fail("mount failed: " + target);
            setTextOut(out, "mounted asset:/" + target + "\n");
            return Result::ok();
        }

        if (!schema::hasSchemaFormat(format)) return Result::fail("unknown format: " + format);
        Data opts;
        opts.set("depth", depth);
        std::string result;
        bool found = asset::with(target, [&](Asset* t) {
            result = schema::schemaFromAsset(format, t, &opts);
        });
        if (!found) return Result::fail("asset not found: " + (path_str.empty() ? ("asset:/" + target) : path_str));

        if (!file.empty()) {
            if (auto r = file_io::writeBytes(file, result); r.isError()) return r;
            setTextOut(out, "saved to " + file + " (" + std::to_string(result.size()) + " bytes)\n");
        } else if (format == "bin") {
            setTextOut(out, formatHexDump(result));
        } else {
            setTextOut(out, result);
        }
        return Result::ok();
    }

    auto* t = path_str.empty() ? s->current : resolveNode(s->root, s->current, path_str);
    if (!t) return Result::fail("not found: " + path_str);

    if (is_input) {
        std::string content;
        if (!file.empty()) {
            if (auto r = file_io::readBytes(file, content); r.isError()) return r;
        } else if (!input_content.empty()) {
            content = input_content;
        } else {
            return Result::fail("usage: schema " + format + " -i <content> | -i -f <file>");
        }
        bool ok = schema::schemaToData(format, t, content);
        if (ok) setTextOut(out, file.empty() ? "loaded\n" : "loaded from " + file + "\n");
        else return Result::fail("parse failed: " + format);
        return Result::ok();
    }

    if (!schema::hasSchemaFormat(format)) return Result::fail("unknown format: " + format);
    Data opts;
    opts.set("depth", depth);
    std::string result = schema::schemaFromData(format, t, &opts);

    if (!file.empty()) {
        if (auto r = file_io::writeBytes(file, result); r.isError()) return r;
        setTextOut(out, "saved to " + file + " (" + std::to_string(result.size()) + " bytes)\n");
    } else if (format == "bin") {
        setTextOut(out, formatHexDump(result));
    } else {
        setTextOut(out, result);
    }
    return Result::ok();
}

// --- session commands ---

static Result take(Data* ctx, Data* in, Data* out)
{
    auto* s = sess(ctx);
    if (s->isAssetMode()) return assetReadOnlyError();
    auto c = C::from(ctx);
    const std::string target = in->get("target").toString();
    if (target.empty()) return Result::fail("usage: take <index|path>");
    Data* taken = nullptr;
    if (isInt(target)) {
        taken = s->current->take(std::stoi(target));
    } else {
        auto* ch = s->current->find(target);
        if (ch && ch->parent() == s->current) taken = s->current->take(ch);
        else if (ch) return Result::fail("not a direct child");
        else return Result::fail("not found: " + target);
    }
    if (taken) {
        auto& pool = s->orphans();
        pool.push_back(taken);
        setTextOut(out, "taken: " + c.cyan + nodeSummary(taken) + c.reset + " -> orphan pool " + c.dim + "[" + std::to_string(pool.size() - 1) + "]" + c.reset + "\n");
    } else if (isInt(target)) {
        return Result::fail("no child at index " + target);
    }
    return Result::ok();
}

static Result orphans(Data* ctx, Data*, Data* out)
{
    auto* s = sess(ctx);
    auto c = C::from(ctx);
    auto& pool = s->orphans();
    if (pool.empty()) { setTextOut(out, "  (empty)\n"); return Result::ok(); }
    std::string text;
    for (size_t i = 0; i < pool.size(); ++i)
        text += "  " + c.dim + "[" + std::to_string(i) + "]" + c.reset + " " + c.cyan + nodeSummary(pool[i]) + c.reset +
                " " + c.dim + "(" + std::to_string(pool[i]->count()) + " children)" + c.reset + "\n";
    setTextOut(out, text);
    return Result::ok();
}

static Result adopt(Data* ctx, Data* in, Data* out)
{
    auto* s = sess(ctx);
    if (s->isAssetMode()) return assetReadOnlyError();
    auto c = C::from(ctx);
    const Var idx_v = in->get("index");
    if (!idx_v.isInt()) return Result::fail("usage: adopt <orphan_index>");
    const int idx = idx_v.toInt();
    auto& pool = s->orphans();
    if (idx < 0 || idx >= (int)pool.size()) return Result::fail("invalid orphan index");
    auto* n = pool[idx];
    pool.erase(pool.begin() + idx);
    s->current->insert(n);
    setTextOut(out, "adopted: " + c.cyan + n->path(s->root) + c.reset + "\n");
    return Result::ok();
}

static Result assetMode(Data* ctx, Data* in, Data* out)
{
    auto* s = sess(ctx);
    auto c = C::from(ctx);
    const std::string path = in->get("path").toString();
    if (path.empty()) {
        s->setAssetMode(true);
        if (!s->assetPath().empty() && !asset::with(s->assetPath(), [](Asset*) {}))
            s->setAssetPath("");
        setTextOut(out, "asset mode: " + c.cyan + "asset:/" + s->assetPath() + c.reset + "\n");
        return Result::ok();
    }
    std::string target = joinAssetPath("", path);
    if (!target.empty() && !asset::with(target, [](Asset*) {}))
        return Result::fail("asset not found: " + path);
    s->setAssetMode(true);
    s->setAssetPath(std::move(target));
    setTextOut(out, "asset mode: " + c.cyan + "asset:/" + s->assetPath() + c.reset + "\n");
    return Result::ok();
}

static Result assetLs(Data* ctx, Data*, Data* out)
{
    setTextOut(out, formatAssetMountList(C::from(ctx)));
    return Result::ok();
}

static Result assetMount(Data* ctx, Data* in, Data* out)
{
    auto c = C::from(ctx);
    const std::string raw_mount = in->get("mount_path").toString();
    const std::string file = in->get("file").toString();
    if (raw_mount.empty() || file.empty())
        return Result::fail("usage: asset mount <mount_path> <file> [format]");
    std::string mp = joinAssetPath("", raw_mount);
    std::string fmt = in->get("format").toString();
    if (fmt.empty()) fmt = inferSchemaFormat(file);
    if (fmt.empty()) fmt = "bin";
    Asset::Pack pack;
    if (fmt == "bin") {
        std::filesystem::path src;
        if (auto r = file_io::resolve(file, false, src); r.isError()) return r;
        pack = Asset::open(src.u8string());
        if (!pack) return Result::fail("cannot open bin asset: " + file);
    } else {
        if (!schema::hasSchemaFormat(fmt)) return Result::fail("unknown format: " + fmt);
        std::string content;
        if (auto r = file_io::readBytes(file, content); r.isError()) return r;
        pack = schema::schemaToAsset(fmt, content);
        if (!pack) return Result::fail("parse failed (" + fmt + "): " + file);
    }
    uint32_t nodes = pack.nodeCount();
    if (!asset::mount(mp, std::move(pack))) return Result::fail("mount failed: " + mp);
    setTextOut(out, "mounted " + c.cyan + "asset:/" + mp + c.reset +
               "  " + c.dim + "(" + std::to_string(nodes) + " nodes)" + c.reset + "\n");
    return Result::ok();
}

static Result assetUnmount(Data* ctx, Data* in, Data* out)
{
    auto* s = sess(ctx);
    auto c = C::from(ctx);
    const std::string raw_mount = in->get("mount_path").toString();
    if (raw_mount.empty()) return Result::fail("usage: asset unmount <mount_path>");
    std::string mp = joinAssetPath("", raw_mount);
    if (!asset::unmount(mp)) return Result::fail("not mounted: " + mp);
    if (!s->assetPath().empty() && !asset::with(s->assetPath(), [](Asset*) {}))
        s->setAssetPath("");
    setTextOut(out, "unmounted " + c.cyan + "asset:/" + mp + c.reset + "\n");
    return Result::ok();
}

static Result assetFrom(Data* ctx, Data* in, Data* out)
{
    auto* s = sess(ctx);
    auto c = C::from(ctx);
    const std::string data_path = in->get("data_path").toString();
    const std::string raw_mount = in->get("mount_path").toString();
    if (data_path.empty() || raw_mount.empty())
        return Result::fail("usage: asset from <data_path> <mount_path>");
    Data* src = resolveNode(s->root, s->current, data_path);
    if (!src) return Result::fail("data not found: " + data_path);
    std::string mp = joinAssetPath("", raw_mount);
    Asset::Pack pack = Asset::fromData(src);
    if (!pack) return Result::fail("failed to build asset from: " + data_path);
    uint32_t nodes = pack.nodeCount();
    if (!asset::mount(mp, std::move(pack))) return Result::fail("mount failed: " + mp);
    setTextOut(out, "mounted " + c.cyan + "asset:/" + mp + c.reset +
               "  " + c.dim + "(" + std::to_string(nodes) + " nodes)" + c.reset + "\n");
    return Result::ok();
}

static Result assetTo(Data* ctx, Data* in, Data* out)
{
    auto* s = sess(ctx);
    auto c = C::from(ctx);
    const std::string asset_path = in->get("asset_path").toString();
    const std::string data_path = in->get("data_path").toString();
    if (asset_path.empty()) return Result::fail("usage: asset to <asset_path> [data_path]");
    std::string ap = joinAssetPath(s->isAssetMode() ? s->assetPath() : "", asset_path);
    Data* dst = !data_path.empty()
        ? (data_path[0] == '/' ? s->root->at(data_path.substr(1)) : s->current->at(data_path))
        : s->current;
    if (!dst) return Result::fail("invalid destination data path");
    bool found = asset::with(ap, [&](Asset* a) {
        dst->fromAsset(a);
    });
    if (!found) return Result::fail("asset not found: " + asset_path);
    setTextOut(out, "copied " + c.cyan + "asset:/" + ap + c.reset +
               " -> " + c.cyan + "/" + dst->path(s->root) + c.reset + "\n");
    return Result::ok();
}

static Result dataCmd(Data* ctx, Data* in, Data* out)
{
    auto* s = sess(ctx);
    auto c = C::from(ctx);
    const std::string path = in->get("path").toString();
    if (!path.empty()) {
        Data* target = resolveNode(s->root, s->current, path);
        if (!target) return Result::fail("not found: " + path);
        s->current = target;
        setCurrentOut(out, s->current, s->root);
    }
    s->setAssetMode(false);
    setTextOut(out, "data mode: " + c.cyan + "/" + s->current->path(s->root) + c.reset + "\n");
    return Result::ok();
}

static Result quit(Data* ctx, Data*, Data* out)
{
    sess(ctx)->requestQuit();
    setTextOut(out, "bye\n");
    return Result::ok();
}

static Result history(Data* ctx, Data* in, Data* out)
{
    auto* s = sess(ctx);
    auto c = C::from(ctx);
    auto& hist = static_cast<TerminalSession*>(s)->history();
    std::string text;
    for (size_t i = 0; i < hist.size(); ++i)
        text += c.dim + std::to_string(i) + c.reset + "  " + hist[i] + "\n";
    setTextOut(out, text);
    return Result::ok();
}

// --- help ---

struct HelpPage {
    struct Item {
        std::string key;
        const Factory* owner;
        bool group;
    };

    const Factory* owner = nullptr;
    std::vector<Item> items;
};

static bool hasSubcommands(const Data* node)
{
    for (const auto& item : impl::factoryItems(node)) {
        if (item.data->get().isCallable() || hasSubcommands(item.data)) return true;
    }
    return false;
}

static HelpPage helpPage(const std::string& topic)
{
    HelpPage page;
    const auto& repl = factory::at("service/repl");
    const auto& cmd = command::factory();
    std::unordered_set<std::string> seen;

    if (topic.empty()) {
        for (const auto* owner : {&repl, &cmd}) {
            for (const auto& item : impl::factoryItems(owner->data())) {
                const auto& key = item.key;
                if (owner == &repl && (key == "g" || key == "s" || key == "exit")) continue;
                const bool group = hasSubcommands(item.data);
                if (!group && !item.data->get().isCallable()) continue;
                if (seen.insert(key).second) page.items.push_back({key, owner, group});
            }
        }
        return page;
    }

    page.owner = repl.has(topic) ? &repl : cmd.has(topic) ? &cmd : nullptr;
    for (const auto* owner : {&repl, &cmd}) {
        for (const auto& item : impl::factoryItems(owner->entry(topic))) {
            const bool group = hasSubcommands(item.data);
            if (!group && !item.data->get().isCallable()) continue;
            if (!page.owner) page.owner = owner;
            const auto key = topic + VE_FACTORY_KEY_SEP + item.key;
            if (seen.insert(key).second) page.items.push_back({key, owner, group});
        }
    }
    return page;
}

static std::string commandWords(std::string key)
{
    std::replace(key.begin(), key.end(), VE_FACTORY_KEY_SEP, ' ');
    return key;
}

static std::string firstSentence(std::string desc)
{
    auto line_end = desc.find_first_of("\r\n");
    auto sentence_end = desc.find(". ");
    if (sentence_end != std::string::npos) line_end = std::min(line_end, sentence_end + 1);
    if (line_end != std::string::npos) desc.resize(line_end);
    return desc;
}

static std::string renderHelp(const std::string& topic, const Data& instruction,
                              const HelpPage& page, const C& c)
{
    std::string text;
    if (!topic.empty()) {
        const auto title = commandWords(topic);
        text = c.bold + title + c.reset;
        const auto desc = instruction.get("description").toString();
        if (!desc.empty()) text += " - " + desc;
        text += "\n";

        const auto* props = instruction.find("input_schema/properties");
        const bool has_params = props && !props->empty();
        if (has_params || !instruction.get("usage").toString().empty())
            text += "\n" + c.dim + "Usage:" + c.reset + " " + command::usage(instruction, title) + "\n";

        if (has_params) {
            std::unordered_set<std::string> required;
            if (auto* r = instruction.find("input_schema/required"))
                for (auto* ch : *r) required.insert(ch->getString());
            std::unordered_map<std::string, std::string> short_of;
            if (auto* s = instruction.find("short"))
                for (auto* ch : *s) short_of[ch->getString()] = ch->name();

            text += "\n" + c.dim + "Parameters:" + c.reset + "\n";
            for (auto* p : *props) {
                const auto type = p->get("type").toString();
                const auto description = p->get("description").toString();
                auto it = short_of.find(p->name());
                text += "  ";
                if (it != short_of.end() && !it->second.empty()) text += c.cyan + "-" + it->second + c.reset + ", ";
                text += c.cyan + "--" + p->name() + c.reset;
                if (!type.empty()) text += " " + c.dim + "(" + type + ")" + c.reset;
                if (required.count(p->name())) text += " " + c.yellow + "[required]" + c.reset;
                if (!description.empty()) text += "  " + description;
                text += "\n";
            }
        }
        if (page.items.empty()) return text;
        text += "\n";
    }

    auto append_row = [&](const std::string& label, const std::string& desc) {
        text += "  " + c.green + label + c.reset;
        if (!desc.empty()) text += std::string(label.size() < 24 ? 24 - label.size() : 2, ' ') + desc;
        text += "\n";
    };

    auto append_item = [&](const HelpPage::Item& item, const char* alias = nullptr) {
        auto label = commandWords(item.key);
        if (alias) label += std::string(" (") + alias + ")";
        if (item.group) label += " ...";
        auto desc = firstSentence(command::description(*item.owner, item.key));
        if (desc.empty() && item.group) desc = "Show subcommands with 'help " + commandWords(item.key) + "'.";
        append_row(label, desc);
    };

    if (!topic.empty()) {
        for (const auto& item : page.items) append_item(item);
        return text;
    }

    const auto& repl = factory::at("service/repl");
    std::unordered_map<std::string, const HelpPage::Item*> repl_map;
    std::vector<const HelpPage::Item*> repl_items;
    std::vector<const HelpPage::Item*> cmd_items;
    for (const auto& item : page.items) {
        if (item.owner == &repl) {
            repl_map[item.key] = &item;
            repl_items.push_back(&item);
        } else {
            cmd_items.push_back(&item);
        }
    }

    static const std::initializer_list<const char*> k_repl_groups[] = {
        {"cd", "pwd", "root", "up", "first", "last", "prev", "next", "sibling"},
        {"ls", "get", "schema"},
        {"set", "mk", "rm", "mv", "cp", "reorder"},
        {"take", "orphans", "adopt", "asset", "data", "history", "help", "quit"},
    };
    auto alias_of = [&](const std::string& key) -> const char* {
        if (key == "get"  && repl.has("g"))    return "g";
        if (key == "set"  && repl.has("s"))    return "s";
        if (key == "quit" && repl.has("exit")) return "exit";
        return nullptr;
    };

    std::unordered_set<std::string> emitted;
    for (const auto& grp : k_repl_groups) {
        bool started = false;
        for (const char* name : grp) {
            auto it = repl_map.find(name);
            if (it == repl_map.end()) continue;
            if (!started) {
                if (!text.empty()) text += "\n";
                started = true;
            }
            append_item(*it->second, alias_of(it->first));
            emitted.insert(it->first);
        }
    }
    if (!text.empty()) append_row("async / ... &", "Run a command in the background.");

    for (const auto* item : repl_items) {
        if (!emitted.count(item->key)) append_item(*item);
    }

    if (!cmd_items.empty()) {
        if (!text.empty())
            text += c.dim + "  ------------------------------------------------------------" + c.reset + "\n";
        for (const auto* item : cmd_items) append_item(*item);
    }
    return text;
}

static Result help(Data* ctx, Data* in, Data* out)
{
    const bool json = in->get("json").toBool(false);
    std::string topic;
    if (const Data* cmd_node = in->find("command")) {
        if (!cmd_node->empty()) {
            for (const Data* part : *cmd_node) {
                if (!topic.empty()) topic += VE_FACTORY_KEY_SEP;
                topic += part->getString();
            }
        } else {
            topic = cmd_node->getString();
        }
    }

    const auto& repl = factory::at("service/repl");
    const auto& cmd = command::factory();
    Data info;
    // The machine-readable inventory retains all registered commands.
    if (json && topic.empty()) {
        for (const auto* owner : {&repl, &cmd}) {
            for (const auto& key : owner->keys()) {
                auto* item = info.at("commands")->append();
                command::instruction(*owner, key, item);
                item->set("name", key);
                item->set("source", owner == &repl ? "repl" : "cmd");
            }
        }
        setTextOut(out, schema::fromData<schema::JsonS>(&info) + "\n");
        return Result::ok();
    }

    const auto page = helpPage(topic);
    if (!topic.empty()) {
        if (!page.owner) return Result::fail("unknown command: " + topic);
        command::instruction(*page.owner, topic, &info);
    }

    if (json) {
        info.set("name", topic);
        for (const auto& item : page.items) {
            auto* row = info.at("commands")->append();
            row->set("name", item.key);
            row->set("group", item.group);
            row->set("callable", item.owner->has(item.key));
            row->set("source", item.owner == &repl ? "repl" : "cmd");
            row->set("description", command::description(*item.owner, item.key));
        }
        setTextOut(out, schema::fromData<schema::JsonS>(&info) + "\n");
    } else {
        setTextOut(out, renderHelp(topic, info, page, C::from(ctx)));
    }
    return Result::ok();
}

} // namespace repl

// ============================================================================
// Registration
// ============================================================================

void registerReplCommands(Factory& f)
{
    command::reg(f, "cd",       repl::cd);
    command::reg(f, "pwd",      repl::pwd);
    command::reg(f, "root",     repl::root);
    command::reg(f, "up",       repl::up);
    command::reg(f, "first",    repl::first);
    command::reg(f, "last",     repl::last);
    command::reg(f, "prev",     repl::prev);
    command::reg(f, "next",     repl::next);
    command::reg(f, "sibling",  repl::sibling);
    command::reg(f, "ls",       repl::ls);
    command::reg(f, "get",      repl::get);
    command::reg(f, "set",      repl::set);
    command::reg(f, "mk",       repl::mk);
    command::reg(f, "rm",       repl::rm);
    command::reg(f, "mv",       repl::mv);
    command::reg(f, "reorder",  repl::reorder);
    command::reg(f, "cp",       repl::cp);
    command::reg(f, "schema",   repl::schema);
    command::reg(f, "asset",         repl::assetMode);
    command::reg(f, "asset.ls",      repl::assetLs);
    command::reg(f, "asset.mount",   repl::assetMount);
    command::reg(f, "asset.unmount", repl::assetUnmount);
    command::reg(f, "asset.from",    repl::assetFrom);
    command::reg(f, "asset.to",      repl::assetTo);
    command::reg(f, "data",     repl::dataCmd);
    command::reg(f, "take",     repl::take);
    command::reg(f, "orphans",  repl::orphans);
    command::reg(f, "adopt",    repl::adopt);
    command::reg(f, "history",  repl::history);
    command::reg(f, "help",     repl::help);
    command::reg(f, "quit",     repl::quit);

    // aliases
    command::reg(f, "exit",     repl::quit);
    command::reg(f, "g",        repl::get);
    command::reg(f, "s",        repl::set);
}

// ============================================================================
// TerminalSession
// ============================================================================

struct TerminalSession::Private
{
    std::vector<std::string> hist;
    std::vector<Data*> orphan_pool;
    TerminalSession::AsyncOutputFn asyncOutput;
    TerminalSession::Options opts;
    bool asset_mode = false;
    std::string asset_path;
    bool quit = false;

    ~Private() { for (auto* o : orphan_pool) delete o; }
};

TerminalSession::Options::Options(const Data* config)
{
    if (!config) return;
    banner = config->get("banner").toBool(banner);
    title = config->get("title").toBool(title);
    prompt_color = config->get("prompt_color").toBool(prompt_color);
    prompt_path_color = config->get("prompt_path_color").toString(prompt_path_color);
    prompt_symbol_color = config->get("prompt_symbol_color").toString(prompt_symbol_color);
}

TerminalSession::TerminalSession(Data* root, const Options& opts)
    : Session(root, root)
    , _p(std::make_unique<Private>())
{
    _p->opts = opts;
}

TerminalSession::~TerminalSession() { waitAsync(); }

void TerminalSession::setAsyncOutput(AsyncOutputFn fn)
{
    _p->asyncOutput = std::move(fn);
}

std::vector<Data*>& TerminalSession::orphans() { return _p->orphan_pool; }
const std::vector<std::string>& TerminalSession::history() const { return _p->hist; }
bool TerminalSession::useColor() const { return _p->opts.prompt_color; }
bool TerminalSession::isAssetMode() const { return _p->asset_mode; }
const std::string& TerminalSession::assetPath() const { return _p->asset_path; }
void TerminalSession::setAssetMode(bool on) { _p->asset_mode = on; }
void TerminalSession::setAssetPath(std::string path) { _p->asset_path = std::move(path); }
bool TerminalSession::shouldQuit() const { return _p->quit; }
void TerminalSession::requestQuit() { _p->quit = true; }

std::string TerminalSession::execute(const std::string& line)
{
    if (line.empty()) return {};

    std::string exec_line = line;
    const bool trailing_async = stripTrailingAsync(exec_line);
    auto args = split(exec_line);
    if (args.empty()) return {};

    _p->hist.push_back(line);
    std::string cmd = args[0];

    bool async_prefix = false;
    if (cmd == "async" && args.size() > 1) {
        async_prefix = true;
        args.erase(args.begin());
        cmd = args[0];
    }
    const bool async_mode = trailing_async || async_prefix;

    const auto match = resolveCommand(args);
    if (!match.entry) return "unknown: " + cmd + "  (type 'help')\n";

    const bool is_command = match.owner == &command::factory();
    const bool color = useColor();
    auto render = [is_command, color](Data* out, const Result& result) {
        return is_command ? renderCmdResult(out, result, color) : renderCommandOutput(out, result);
    };

    Pipeline pipe;
    {
        std::string json, error;
        auto* in = pipe.inputData();
        bool bound = extractJsonBody(exec_line, match.words + (async_prefix ? 1 : 0), json)
            ? command::bindJson(json, in, &error)
            : command::bind(*match.owner, match.key, Strings(args.begin() + match.words, args.end()), in, &error);
        if (!bound) return render(nullptr, Result::fail(error.empty() ? "invalid command arguments" : error));
    }

    pipe.contextData()->set("_session", Var::ptr(static_cast<Session*>(this)));
    pipe.add(match.entry);
    if (!async_mode) {
        pipe.sync();
        updateCurrentFromOut(current, pipe.outputData());
        return render(pipe.outputData(), pipe.result());
    }

    pipe.onFinished(nullptr, [token = beginAsync(), send = _p->asyncOutput, name = match.key, render, color](Pipeline& done) {
        auto text = render(done.outputData(), done.result());
        if (!send || text.empty()) return;
        if (text.back() != '\n') text.push_back('\n');
        const char* yellow = color ? "\x1b[33m" : "";
        const char* reset = color ? "\x1b[0m" : "";
        send(std::string(yellow) + "[" + name + "]" + reset + " " + text);
    });
    pipe.async();
    return "accepted\n";
}

std::string TerminalSession::prompt() const
{
    const bool use_color = _p->opts.prompt_color;
    const auto& path_color = _p->opts.prompt_path_color;
    const auto& prompt_color = _p->opts.prompt_symbol_color;

    if (_p->asset_mode) {
        if (!use_color) {
            return "asset:/" + _p->asset_path + "> ";
        }
        return "\x1b[35masset:\x1b[0m" + path_color + "/" + _p->asset_path + "\x1b[0m" + prompt_color + "> \x1b[0m";
    }

    if (!use_color) {
        if (current == root) return "/> ";
        return "/" + current->path(root) + "> ";
    }

    if (current == root) {
        return path_color + "/" + "\x1b[0m" + prompt_color + "> \x1b[0m";
    }
    return path_color + "/" + current->path(root) + "\x1b[0m" + prompt_color + "> \x1b[0m";
}

std::vector<std::string> TerminalSession::complete(const std::string& partial)
{
    auto tokens = split(partial);
    const bool ends_with_space = !partial.empty() && std::isspace(static_cast<unsigned char>(partial.back()));
    const std::string cur_prefix = (ends_with_space || tokens.empty()) ? std::string{} : tokens.back();
    size_t prior_count = (ends_with_space || tokens.empty()) ? tokens.size() : (tokens.size() - 1);

    if (prior_count >= 1 && tokens[0] == "async") {
        tokens.erase(tokens.begin());
        --prior_count;
    }

    std::vector<std::string> matches;

    // `help <topic...>` completes real command/group names for the current token.
    if (prior_count >= 1 && tokens[0] == "help") {
        std::string topic;
        for (size_t i = 1; i < prior_count; ++i) {
            if (tokens[i].empty() || tokens[i][0] == '-') continue;
            if (!topic.empty()) topic += VE_FACTORY_KEY_SEP;
            topic += tokens[i];
        }
        std::string dot_prefix;
        std::string leaf_prefix = cur_prefix;
        if (const auto dot = cur_prefix.rfind(VE_FACTORY_KEY_SEP); dot != std::string::npos) {
            const std::string head = cur_prefix.substr(0, dot);
            if (!head.empty()) {
                if (!topic.empty()) topic += VE_FACTORY_KEY_SEP;
                topic += head;
            }
            dot_prefix = cur_prefix.substr(0, dot + 1);
            leaf_prefix = cur_prefix.substr(dot + 1);
        }
        const auto page = repl::helpPage(topic);
        for (const auto& item : page.items) {
            const auto dot = item.key.rfind(VE_FACTORY_KEY_SEP);
            const std::string leaf = (dot == std::string::npos) ? item.key : item.key.substr(dot + 1);
            if (leaf.compare(0, leaf_prefix.size(), leaf_prefix) == 0)
                matches.push_back(dot_prefix + leaf);
        }
        std::sort(matches.begin(), matches.end());
        matches.erase(std::unique(matches.begin(), matches.end()), matches.end());
        return matches;
    }

    const auto match = resolveCommand(tokens);
    const bool past_cmd = match.entry && (prior_count >= match.words);

    bool can_be_cmd = true;
    std::string parent_key;
    for (size_t i = 0; i < prior_count; ++i) {
        if (tokens[i].empty() || tokens[i][0] == '.' || tokens[i][0] == '-'
            || tokens[i].find(VE_NODE_PATH_SEP) != std::string::npos) {
            can_be_cmd = false;
            break;
        }
        if (i) parent_key += VE_FACTORY_KEY_SEP;
        parent_key += tokens[i];
    }

    if (can_be_cmd) {
        for (const auto* owner : {&factory::at("service/repl"), &command::factory()}) {
            if (past_cmd && match.owner != owner) continue;
            const Data* parent_node = parent_key.empty() ? owner->data() : owner->entry(parent_key);
            for (const auto& item : impl::factoryItems(parent_node)) {
                if (item.key.compare(0, cur_prefix.size(), cur_prefix) != 0) continue;
                if (item.data->get().isCallable() || repl::hasSubcommands(item.data))
                    matches.push_back(item.key);
            }
        }
    }

    if (past_cmd && matches.empty()) {
        if (_p->asset_mode) return completeAssetPath(_p->asset_path, cur_prefix);
        return completeNodePath(root, current, cur_prefix);
    }

    std::sort(matches.begin(), matches.end());
    matches.erase(std::unique(matches.begin(), matches.end()), matches.end());
    return matches;
}

} // namespace service
} // namespace ve
