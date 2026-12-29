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
#include "terminal_util.h"
#include "../core/impl/factory_keys.h"

#include <sstream>
#include <iomanip>
#include <fstream>
#include <algorithm>
#include <optional>
#include <map>
#include <unordered_set>

namespace ve {
namespace service {

using detail::isInt;
using detail::isDouble;
using detail::nodeSummary;
using detail::varPreview;
using detail::parseVar;
using detail::Flags;
using detail::parseFlags;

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
    if (start == std::string::npos) return false;

    const auto prefixTokens = split(line.substr(0, start));
    if (prefixTokens.size() != commandWordCount) return false;

    body = line.substr(start);
    while (!body.empty() && std::isspace(static_cast<unsigned char>(body.back())))
        body.pop_back();
    return !body.empty();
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
        std::string key;
        for (size_t i = 0; i < args.size(); ++i) {
            if (i) key += VE_FACTORY_KEY_SEP;
            key += args[i];
            Data* node = owner->entry(key);
            if (!node) break;
            if (node->get().isCallable()) match = {owner, node, i + 1, key};
        }
        if (match.entry) return match;
    }
    return {};
}

static void prepareContext(Data* ctx,
                           const std::vector<std::string>& args)
{
    Data* argv = ctx->at("argv");
    for (const auto& arg : args) {
        argv->append()->set(arg);
    }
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

static std::vector<std::string> argvFromContext(Data* ctx)
{
    std::vector<std::string> args;
    if (auto* argv = ctx->find("argv")) {
        for (auto* arg : *argv)
            args.push_back(arg->getString());
    }
    return args;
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
    auto args = argvFromContext(ctx);
    if (args.size() < 2) return Result::fail("usage: cd <path>");
    auto& path = args[1];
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
    auto args = argvFromContext(ctx);
    int n = (args.size() > 1 && isInt(args[1])) ? std::stoi(args[1]) : 1;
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
                summary = detail::anyNodeSummary(target);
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

static Result sibling(Data* ctx, Data*, Data* out)
{
    auto args = argvFromContext(ctx);
    if (args.size() < 2) return Result::fail("usage: sibling <offset>");
    const int off = std::stoi(args[1]);
    if (auto result = tryStep(ctx, out, [off](auto* n) { return n->sibling(off); })) return *result;
    return Result::fail("no sibling at offset " + std::to_string(off));
}

static Result ls(Data* ctx, Data* in, Data* out)
{
    auto* s = sess(ctx);
    auto c = C::from(ctx);
    auto args = argvFromContext(ctx);
    auto f = parseFlags(args);
    const int lp = f.posCount();
    if (lp > 1) return Result::fail("usage: ls [path] [-t] [-l] [-n]");

    if (s->isAssetMode()) {
        std::string target = (lp == 0) ? s->assetPath() : joinAssetPath(s->assetPath(), f.pos(0));
        if (target.empty() && !asset::mounted("")) {
            setTextOut(out, formatAssetMountList(c));
            return Result::ok();
        }
        std::string text;
        bool found = asset::with(target, [&](Asset* t) {
            if (f.has("tree", 't')) {
                text = t->dump(-1, 2, 2, s->useColor());
                return;
            }
            if (f.has("names", 'n')) {
                auto names = t->childNames();
                int anonCnt = 0;
                for (auto* ch : *t) if (ch->name().empty()) ++anonCnt;
                if (anonCnt > 0) text += "  " + c.dim + "(anon) x" + std::to_string(anonCnt) + c.reset + "\n";
                for (auto& nm : names) text += "  " + c.cyan + nm + c.reset + "\n";
                return;
            }
            if (f.has("long", 'l')) {
                std::string nm = t->name().empty() ? "(anon)" : std::string(t->name());
                text += "  " + c.dim + "name:" + c.reset + "      " + c.cyan + nm + c.reset + "\n";
                text += "  " + c.dim + "path:" + c.reset + "      " + c.cyan + "asset:/" + target + c.reset + "\n";
                text += "  " + c.dim + "mode:" + c.reset + "      asset (read-only)\n";
                text += "  " + c.dim + "parent:" + c.reset + "    " + (t->parent() ? detail::anyNodeSummary(t->parent()) : "(none)") + "\n";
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
        if (!found) return Result::fail("asset not found: " + (lp == 0 ? ("asset:/" + target) : f.pos(0)));
        setTextOut(out, text);
        return Result::ok();
    }

    Data* t = (lp == 0) ? s->current : resolveNode(s->root, s->current, f.pos(0));
    if (!t) return Result::fail("not found: " + f.pos(0));

    if (f.has("tree", 't')) {
        setTextOut(out, t->dump(-1, 2, 2, sess(ctx)->useColor())); return Result::ok();
    }
    if (f.has("names", 'n')) {
        std::string text;
        auto names = t->childNames();
        int anonCnt = 0;
        for (auto* ch : *t) if (ch->name().empty()) ++anonCnt;
        if (anonCnt > 0) text += "  " + c.dim + "(anon) x" + std::to_string(anonCnt) + c.reset + "\n";
        for (auto& nm : names) text += "  " + c.cyan + nm + c.reset + "\n";
        setTextOut(out, text); return Result::ok();
    }
    if (f.has("long", 'l')) {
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
    auto args = argvFromContext(ctx);
    auto f = parseFlags(args);
    const int pc = f.posCount();
    if (pc > 1) return Result::fail("usage: get [path] [-t]");

    if (s->isAssetMode()) {
        std::string target = (pc == 0) ? s->assetPath() : joinAssetPath(s->assetPath(), f.pos(0));
        std::string text;
        bool found = asset::with(target, [&](Asset* t) {
            const Var v = t->get();
            if (f.has("type", 't')) {
                text = c.yellow + std::string(Var::typeName(v.type())) + c.reset + "\n";
            } else if (v.isNull()) {
                text = "(none)\n";
            } else {
                text = c.green + varPreview(v, 256) + c.reset + "  " + c.dim + "(" + Var::typeName(v.type()) + ")" + c.reset + "\n";
            }
        });
        if (!found) return Result::fail("asset not found: " + (pc == 0 ? ("asset:/" + target) : f.pos(0)));
        setTextOut(out, text);
        return Result::ok();
    }

    Data* t = (pc == 0) ? s->current : resolveNode(s->root, s->current, f.pos(0));
    if (!t) return Result::fail("not found: " + f.pos(0));
    if (f.has("type", 't')) {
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
    auto args = argvFromContext(ctx);
    auto f = parseFlags(args);
    const int pc = f.posCount();

    if (f.has("null")) {
        Data* t = nullptr;
        if (pc == 0) t = s->current;
        else if (pc == 1) {
            t = resolveNode(s->root, s->current, f.pos(0));
            if (!t) return Result::fail("not found: " + f.pos(0));
        } else return Result::fail("usage: set [path] --null");
        t->set(Var());
        setTextOut(out, "value cleared\n");
        return Result::ok();
    }

    if (f.has("trigger", 't')) {
        Data* t = nullptr;
        if (pc == 0) t = s->current;
        else if (pc == 1) {
            t = resolveNode(s->root, s->current, f.pos(0));
            if (!t) return Result::fail("not found: " + f.pos(0));
        } else return Result::fail("usage: set [path] --trigger");
        t->trigger();
        setTextOut(out, "triggered: " + c.cyan + nodeSummary(t) + c.reset + "\n");
        return Result::ok();
    }

    Data* t = nullptr;
    std::string valueRaw;
    if (pc == 0) {
        t = s->current;
        valueRaw = "";
    } else if (pc == 1) {
        t = s->current;
        valueRaw = f.pos(0);
    } else if (pc == 2) {
        t = resolveNode(s->root, s->current, f.pos(0));
        if (!t) return Result::fail("not found: " + f.pos(0));
        valueRaw = f.pos(1);
    } else {
        return Result::fail("usage: set [path] [value] [--null] [--trigger/-t]");
    }

    Var v = parseVar(valueRaw);
    t->set(std::move(v));
    setTextOut(out, "set: " + c.green + varPreview(t->get()) + c.reset + "  " + c.dim + "(" + Var::typeName(t->get().type()) + ")" + c.reset + "\n");
    return Result::ok();
}

static Result mk(Data* ctx, Data* in, Data* out)
{
    auto* s = sess(ctx);
    if (s->isAssetMode()) return assetReadOnlyError();
    auto c = C::from(ctx);
    auto args = argvFromContext(ctx);
    auto f = parseFlags(args);
    auto name = f.get("name", 'n');
    if (!name.empty() || f.has("anon", 'a')) {
        auto path = f.pos(0);
        auto* t = resolveNode(s->root, s->current, path);
        if (!t) return Result::fail("not found: " + path);
        auto ovStr = f.get("overlap", 'o', "0");
        int overlap = isInt(ovStr) ? std::stoi(ovStr) : 0;
        auto atStr = f.get("at");
        bool hasAt = f.has("at") && isInt(atStr);
        if (f.has("anon", 'a')) {
            auto* n = t->append(overlap);
            if (n) setTextOut(out, "appended " + std::to_string(1 + overlap) + " anon -> index: " + c.cyan + std::to_string(t->indexOf(n)) + c.reset + "\n");
            else return Result::fail("append failed");
            return Result::ok();
        }
        if (hasAt) {
            int idx = std::stoi(atStr);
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
    auto path = f.pos(0);
    if (path.empty()) return Result::fail("usage: mk <path> | mk -n <name> [-o N] [-a] [--at IDX]");
    bool absolute = path[0] == '/';
    Data* base = absolute ? s->root : s->current;
    std::string relPath = absolute ? path.substr(1) : path;
    auto* n = base->at(relPath);
    if (n) setTextOut(out, "created: " + c.cyan + "/" + n->path(s->root) + c.reset + "\n");
    else return Result::fail("create failed");
    return Result::ok();
}

static Result rm(Data* ctx, Data* in, Data* out)
{
    auto* s = sess(ctx);
    if (s->isAssetMode()) return assetReadOnlyError();
    auto c = C::from(ctx);
    auto args = argvFromContext(ctx);
    auto f = parseFlags(args);
    auto path = f.pos(0);
    if (path.empty()) path = f.get("clear", 'c');
    auto* t = resolveNode(s->root, s->current, path);
    if (!t) return Result::fail("not found: " + path);
    auto resetCurrentIfDeleted = [&](Data* victim) {
        if (!victim) return;
        if (s->current == victim || victim->isAncestorOf(s->current)) {
            s->current = victim->parent() ? victim->parent() : s->root;
        }
    };
    if (f.has("clear", 'c')) {
        if (t->isAncestorOf(s->current)) s->current = t;
        int n = t->count();
        t->clear();
        setTextOut(out, "cleared " + std::to_string(n) + " children\n");
        return Result::ok();
    }
    if (f.has("index", 'i')) {
        auto idxStr = f.get("index", 'i');
        if (!isInt(idxStr)) return Result::fail("usage: rm -i <index>");
        int idx = 0;
        if (!Convert<int>::fromString(idxStr, idx)) return Result::fail("usage: rm -i <index>");
        Data* victim = t->child(idx);
        resetCurrentIfDeleted(victim);
        if (t->remove(victim)) setTextOut(out, "removed " + c.dim + std::string("[") + std::to_string(idx) + "]" + c.reset + "\n");
        else return Result::fail("no child at index " + std::to_string(idx));
        return Result::ok();
    }
    if (f.has("name", 'n')) {
        auto nm = f.get("name", 'n');
        if (nm.empty()) return Result::fail("usage: rm -n <name> [-o N]");
        auto ovStr = f.get("overlap", 'o', "0");
        int overlap = 0;
        if (isInt(ovStr)) Convert<int>::fromString(ovStr, overlap);
        Data* victim = t->child(nm, overlap);
        resetCurrentIfDeleted(victim);
        if (t->remove(victim)) setTextOut(out, "removed " + c.cyan + std::string("'") + nm + "'" + c.reset + "\n");
        else return Result::fail("no child '" + nm + "' overlap " + std::to_string(overlap));
        return Result::ok();
    }
    if (f.has("all")) {
        auto nm = f.get("all");
        if (nm.empty()) return Result::fail("usage: rm --all <name>");
        int n = 0;
        for (Data* victim : t->children(nm)) {
            resetCurrentIfDeleted(victim);
            if (t->remove(victim)) ++n;
        }
        setTextOut(out, "removed " + std::to_string(n) + " children named " + c.cyan + "'" + nm + "'" + c.reset + "\n");
        return Result::ok();
    }
    auto childPath = f.pos(0);
    if (!childPath.empty()) {
        bool absolute = childPath[0] == '/';
        Data* base = absolute ? s->root : s->current;
        std::string relPath = absolute ? childPath.substr(1) : childPath;
        Data* victim = base->find(relPath);
        if (victim && victim != base) resetCurrentIfDeleted(victim);
        if (base->erase(relPath)) setTextOut(out, "removed\n");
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
    auto args = argvFromContext(ctx);
    auto f = parseFlags(args);
    auto srcPath = f.pos(0);
    if (srcPath.empty()) return Result::fail("usage: mv <src> [dest] [--at INDEX]");
    auto* src = resolveNode(s->root, s->current, srcPath);
    if (!src) return Result::fail("not found: " + srcPath);
    auto destPath = f.pos(1);
    auto* dest = destPath.empty() ? s->current : resolveNode(s->root, s->current, destPath);
    if (!dest) return Result::fail("dest not found: " + destPath);
    if (src == dest || src->isAncestorOf(dest)) return Result::fail("cannot move node into itself or its descendant");
    auto atStr = f.get("at");
    if (f.has("at") && isInt(atStr)) {
        int idx = 0;
        if (!Convert<int>::fromString(atStr, idx)) return Result::fail("invalid index");
        if (dest->insert(src, idx)) setTextOut(out, "moved to [" + std::to_string(idx) + "] " + c.cyan + src->path(s->root) + c.reset + "\n");
        else return Result::fail("insert failed");
        return Result::ok();
    }
    if (!dest->insert(src)) return Result::fail("insert failed");
    setTextOut(out, "moved to " + c.cyan + src->path(s->root) + c.reset + "\n");
    return Result::ok();
}

static Result reorder(Data* ctx, Data*, Data* out)
{
    auto* s = sess(ctx);
    if (s->isAssetMode()) return assetReadOnlyError();
    auto c = C::from(ctx);
    auto args = argvFromContext(ctx);
    auto f = parseFlags(args);
    auto pathStr = f.get("path", 'p');
    Data* target = pathStr.empty() ? s->current : resolveNode(s->root, s->current, pathStr);
    if (!target) return Result::fail("not found: " + pathStr);

    const bool hasFrom = f.has("from", 'f');
    const bool hasTo   = f.has("to", 't');
    if (hasFrom || hasTo) {
        if (!hasFrom || !hasTo) return Result::fail("usage: reorder [-p PATH] -f FROM -t TO | reorder [-p PATH] <key|idx>...");
        auto fromStr = f.get("from", 'f');
        auto toStr   = f.get("to", 't');
        if (!isInt(fromStr) || !isInt(toStr)) return Result::fail("from and to must be integers");
        const int sz = target->count();
        int from = std::stoi(fromStr);
        int to   = std::stoi(toStr);
        if (from < 0) from += sz;
        if (to < 0) to += sz;
        if (sz == 0 || from < 0 || from >= sz || to < 0 || to >= sz) return Result::fail("index out of range");
        bool changed = target->reorder(from, to);
        setTextOut(out, changed ? ("reordered " + c.cyan + "/" + target->path(s->root) + c.reset + "\n") : "unchanged\n");
        return Result::ok();
    }

    if (f.posCount() == 0) {
        return Result::fail("usage: reorder [-p PATH] -f FROM -t TO | reorder [-p PATH] <key|idx>...");
    }

    Data::Datas picked;
    picked.reserve(static_cast<size_t>(f.posCount()));
    for (int i = 0; i < f.posCount(); ++i) {
        const std::string& tok = f.pos(i);
        if (isInt(tok)) {
            if (auto* ch = target->child(std::stoi(tok))) picked.push_back(ch);
        } else {
            if (auto* ch = static_cast<const Data*>(target)->atKey(tok)) picked.push_back(ch);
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
    auto args = argvFromContext(ctx);
    auto f = parseFlags(args);
    auto srcPath = f.pos(0);
    if (srcPath.empty()) return Result::fail("usage: cp <src> [dest] [-r] [-u] [-I] [-R]");
    auto* src = resolveNode(s->root, s->current, srcPath);
    if (!src) return Result::fail("not found: " + srcPath);
    auto destPath = f.pos(1);
    auto* dest = destPath.empty() ? s->current : resolveNode(s->root, s->current, destPath);
    if (!dest) return Result::fail("dest not found: " + destPath);
    if (src == dest) return Result::fail("cannot copy node onto itself");
    if (src->isAncestorOf(dest) || dest->isAncestorOf(src))
        return Result::fail("cannot copy between overlapping subtrees");
    bool ai = !f.has("no-insert", 'I'), ar = f.has("remove", 'r'), au = f.has("update", 'u'), arp = !f.has("no-replace", 'R');
    int copy_flags = (ai ? Data::COPY_INSERT : 0) | (ar ? Data::COPY_REMOVE : 0)
                   | (au ? Data::COPY_UPDATE : 0) | (arp ? Data::COPY_REPLACE : 0);
    dest->copy(src, copy_flags);
    setTextOut(out, "copied " + c.cyan + "/" + src->path(s->root) + c.reset + " -> " + c.cyan + "/" + dest->path(s->root) + c.reset
        + "  " + c.dim + "(insert:" + std::string(ai?"on":"off") + ", remove:" + std::string(ar?"on":"off")
        + ", update:" + std::string(au?"on":"off") + ", replace:" + std::string(arp?"on":"off") + ")" + c.reset + "\n");
    return Result::ok();
}

static Result schema(Data* ctx, Data* in, Data* out)
{
    auto* s = sess(ctx);
    auto args = argvFromContext(ctx);
    auto f = parseFlags(args);
    auto format = f.pos(0);
    if (format.empty()) {
        setTextOut(out, availableSchemaFormatsText() + "\n");
        return Result::ok();
    }
    auto pathStr = f.pos(1);
    bool isInput = f.has("input", 'i');
    auto file = f.get("file", 'f');
    auto inputContent = f.get("input", 'i');

    if (s->isAssetMode()) {
        std::string target = pathStr.empty() ? s->assetPath() : joinAssetPath(s->assetPath(), pathStr);
        if (isInput) {
            Asset::Pack pack;
            if (!file.empty()) {
                if (format == "bin") {
                    pack = Asset::open(file);
                    if (!pack) return Result::fail("cannot open bin asset: " + file);
                } else {
                    std::ifstream ifs(file, std::ios::binary);
                    if (!ifs.is_open()) return Result::fail("cannot read: " + file);
                    std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
                    pack = schema::schemaToAsset(format, content);
                }
            } else if (!inputContent.empty()) {
                pack = schema::schemaToAsset(format, inputContent);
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
        opts.set("depth", parse::parseValueAs(f.get("depth", 'd', "-1"), Var::INT).toInt(-1));
        std::string result;
        bool found = asset::with(target, [&](Asset* t) {
            result = schema::schemaFromAsset(format, t, &opts);
        });
        if (!found) return Result::fail("asset not found: " + (pathStr.empty() ? ("asset:/" + target) : pathStr));

        if (!file.empty()) {
            std::ofstream ofs(file, std::ios::binary);
            if (!ofs.is_open()) return Result::fail("cannot write: " + file);
            ofs.write(result.data(), static_cast<std::streamsize>(result.size()));
            setTextOut(out, "saved to " + file + " (" + std::to_string(result.size()) + " bytes)\n");
        } else if (format == "bin") {
            std::ostringstream oss;
            oss << std::hex << std::setfill('0');
            for (size_t i = 0; i < result.size(); ++i) {
                if (i > 0) oss << (i % 16 == 0 ? "\n" : " ");
                oss << std::setw(2) << static_cast<int>(static_cast<uint8_t>(result[i]));
            }
            oss << "\n(" << std::dec << result.size() << " bytes)\n";
            setTextOut(out, oss.str());
        } else {
            setTextOut(out, result);
        }
        return Result::ok();
    }

    auto* t = pathStr.empty() ? s->current : resolveNode(s->root, s->current, pathStr);
    if (!t) return Result::fail("not found: " + pathStr);

    if (isInput) {
        std::string content;
        if (!file.empty()) {
            std::ifstream ifs(file, std::ios::binary);
            if (!ifs.is_open()) return Result::fail("cannot read: " + file);
            content.assign((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        } else if (!inputContent.empty()) {
            content = inputContent;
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
    opts.set("depth", parse::parseValueAs(f.get("depth", 'd', "-1"), Var::INT).toInt(-1));
    std::string result = schema::schemaFromData(format, t, &opts);

    if (!file.empty()) {
        std::ofstream ofs(file, std::ios::binary);
        if (!ofs.is_open()) return Result::fail("cannot write: " + file);
        ofs.write(result.data(), static_cast<std::streamsize>(result.size()));
        setTextOut(out, "saved to " + file + " (" + std::to_string(result.size()) + " bytes)\n");
    } else if (format == "bin") {
        // terminal shows raw bytes as a hex dump
        std::ostringstream oss;
        oss << std::hex << std::setfill('0');
        for (size_t i = 0; i < result.size(); ++i) {
            if (i > 0) oss << (i % 16 == 0 ? "\n" : " ");
            oss << std::setw(2) << static_cast<int>(static_cast<uint8_t>(result[i]));
        }
        oss << "\n(" << std::dec << result.size() << " bytes)\n";
        setTextOut(out, oss.str());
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
    auto args = argvFromContext(ctx);
    if (args.size() < 2) return Result::fail("usage: take <index|path>");
    Data* taken = nullptr;
    if (isInt(args[1])) {
        taken = s->current->take(std::stoi(args[1]));
    } else {
        auto* ch = s->current->find(args[1]);
        if (ch && ch->parent() == s->current) taken = s->current->take(ch);
        else if (ch) return Result::fail("not a direct child");
        else return Result::fail("not found: " + args[1]);
    }
    if (taken) {
        auto& pool = static_cast<TerminalSession*>(s)->orphans();
        pool.push_back(taken);
        setTextOut(out, "taken: " + c.cyan + nodeSummary(taken) + c.reset + " -> orphan pool " + c.dim + "[" + std::to_string(pool.size() - 1) + "]" + c.reset + "\n");
    } else if (isInt(args[1])) {
        return Result::fail("no child at index " + args[1]);
    }
    return Result::ok();
}

static Result orphans(Data* ctx, Data*, Data* out)
{
    auto* s = sess(ctx);
    auto c = C::from(ctx);
    auto& pool = static_cast<TerminalSession*>(s)->orphans();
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
    auto args = argvFromContext(ctx);
    if (args.size() < 2) return Result::fail("usage: adopt <orphan_index>");
    int idx = std::stoi(args[1]);
    auto& pool = static_cast<TerminalSession*>(s)->orphans();
    if (idx < 0 || idx >= (int)pool.size()) return Result::fail("invalid orphan index");
    auto* n = pool[idx];
    pool.erase(pool.begin() + idx);
    s->current->insert(n);
    setTextOut(out, "adopted: " + c.cyan + n->path(s->root) + c.reset + "\n");
    return Result::ok();
}

static Result assetCmd(Data* ctx, Data*, Data* out)
{
    auto* s = sess(ctx);
    auto c = C::from(ctx);
    auto args = argvFromContext(ctx);

    if (args.size() == 1) {
        s->setAssetMode(true);
        if (!s->assetPath().empty() && !asset::with(s->assetPath(), [](Asset*) {}))
            s->setAssetPath("");
        setTextOut(out, "asset mode: " + c.cyan + "asset:/" + s->assetPath() + c.reset + "\n");
        return Result::ok();
    }

    const std::string& sub = args[1];
    if (sub == "ls") {
        setTextOut(out, formatAssetMountList(c));
        return Result::ok();
    }
    if (sub == "mount") {
        if (args.size() < 4) return Result::fail("usage: asset mount <mount_path> <file> [format]");
        std::string mp = joinAssetPath("", args[2]);
        const std::string& file = args[3];
        std::string fmt = (args.size() >= 5) ? args[4] : inferSchemaFormat(file);
        if (fmt.empty()) fmt = "bin";
        Asset::Pack pack;
        if (fmt == "bin") {
            pack = Asset::open(file);
            if (!pack) return Result::fail("cannot open bin asset: " + file);
        } else {
            if (!schema::hasSchemaFormat(fmt)) return Result::fail("unknown format: " + fmt);
            std::ifstream ifs(file, std::ios::binary);
            if (!ifs.is_open()) return Result::fail("cannot read: " + file);
            std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
            pack = schema::schemaToAsset(fmt, content);
            if (!pack) return Result::fail("parse failed (" + fmt + "): " + file);
        }
        uint32_t nodes = pack.nodeCount();
        if (!asset::mount(mp, std::move(pack))) return Result::fail("mount failed: " + mp);
        setTextOut(out, "mounted " + c.cyan + "asset:/" + mp + c.reset +
                   "  " + c.dim + "(" + std::to_string(nodes) + " nodes)" + c.reset + "\n");
        return Result::ok();
    }
    if (sub == "unmount") {
        if (args.size() < 3) return Result::fail("usage: asset unmount <mount_path>");
        std::string mp = joinAssetPath("", args[2]);
        if (!asset::unmount(mp)) return Result::fail("not mounted: " + mp);
        if (!s->assetPath().empty() && !asset::with(s->assetPath(), [](Asset*) {}))
            s->setAssetPath("");
        setTextOut(out, "unmounted " + c.cyan + "asset:/" + mp + c.reset + "\n");
        return Result::ok();
    }
    if (sub == "from") {
        if (args.size() < 4) return Result::fail("usage: asset from <data_path> <mount_path>");
        Data* src = resolveNode(s->root, s->current, args[2]);
        if (!src) return Result::fail("data not found: " + args[2]);
        std::string mp = joinAssetPath("", args[3]);
        Asset::Pack pack = Asset::fromData(src);
        if (!pack) return Result::fail("failed to build asset from: " + args[2]);
        uint32_t nodes = pack.nodeCount();
        if (!asset::mount(mp, std::move(pack))) return Result::fail("mount failed: " + mp);
        setTextOut(out, "mounted " + c.cyan + "asset:/" + mp + c.reset +
                   "  " + c.dim + "(" + std::to_string(nodes) + " nodes)" + c.reset + "\n");
        return Result::ok();
    }
    if (sub == "to") {
        if (args.size() < 3) return Result::fail("usage: asset to <asset_path> [data_path]");
        std::string ap = joinAssetPath(s->isAssetMode() ? s->assetPath() : "", args[2]);
        Data* dst = (args.size() >= 4)
            ? (args[3][0] == '/' ? s->root->at(args[3].substr(1)) : s->current->at(args[3]))
            : s->current;
        if (!dst) return Result::fail("invalid destination data path");
        bool found = asset::with(ap, [&](Asset* a) {
            dst->fromAsset(a);
        });
        if (!found) return Result::fail("asset not found: " + args[2]);
        setTextOut(out, "copied " + c.cyan + "asset:/" + ap + c.reset +
                   " -> " + c.cyan + "/" + dst->path(s->root) + c.reset + "\n");
        return Result::ok();
    }

    // `asset <path>`: switch to Asset mode and jump to <path>
    std::string target = joinAssetPath("", sub);
    if (!target.empty() && !asset::with(target, [](Asset*) {}))
        return Result::fail("asset not found: " + sub);
    s->setAssetMode(true);
    s->setAssetPath(std::move(target));
    setTextOut(out, "asset mode: " + c.cyan + "asset:/" + s->assetPath() + c.reset + "\n");
    return Result::ok();
}

static Result dataCmd(Data* ctx, Data*, Data* out)
{
    auto* s = sess(ctx);
    auto c = C::from(ctx);
    auto args = argvFromContext(ctx);
    if (args.size() >= 2) {
        Data* target = resolveNode(s->root, s->current, args[1]);
        if (!target) return Result::fail("not found: " + args[1]);
        s->current = target;
        setCurrentOut(out, s->current, s->root);
    }
    s->setAssetMode(false);
    setTextOut(out, "data mode: " + c.cyan + "/" + s->current->path(s->root) + c.reset + "\n");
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
        const Factory* owner;
        bool group;
    };

    const Factory* owner = nullptr;
    std::map<std::string, Item> items;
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
    if (!topic.empty()) {
        page.owner = repl.has(topic) ? &repl : cmd.has(topic) ? &cmd : nullptr;
        for (const auto* owner : {&repl, &cmd}) {
            for (const auto& item : impl::factoryItems(owner->entry(topic))) {
                const bool group = hasSubcommands(item.data);
                if (!group && !item.data->get().isCallable()) continue;
                if (!page.owner) page.owner = owner;
                const auto key = topic + VE_FACTORY_KEY_SEP + item.key;
                page.items.try_emplace(key, HelpPage::Item{owner, group});
            }
        }
        if (page.owner || topic.find(VE_FACTORY_KEY_SEP) != std::string::npos) return page;
    }

    // Standalone commands use help categories. Real paths take precedence.
    for (const auto* owner : {&repl, &cmd}) {
        for (const auto& item : impl::factoryItems(owner->data())) {
            const auto& key = item.key;
            if (owner == &repl && (key == "g" || key == "s")) continue;
            if (owner == &cmd && repl.has(key)) continue;
            if (hasSubcommands(item.data)) {
                if (topic.empty()) page.items[key] = {owner, true};
                continue;
            }
            if (!item.data->get().isCallable()) continue;
            std::string category;
            if (owner == &repl) {
                Data instruction;
                command::instruction(repl, key, &instruction);
                category = instruction.get("category").toString();
            }
            if (category.empty()) category = "general";
            if (topic.empty()) {
                page.items.try_emplace(category, HelpPage::Item{&repl, true});
            } else if (category == topic) {
                page.owner = &repl;
                page.items.emplace(key, HelpPage::Item{owner, false});
            }
        }
    }
    return page;
}

static std::string commandWords(std::string key)
{
    std::replace(key.begin(), key.end(), VE_FACTORY_KEY_SEP, ' ');
    return key;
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
        const bool hasParams = props && !props->empty();
        if (hasParams || !instruction.get("usage").toString().empty())
            text += "\n" + c.dim + "Usage:" + c.reset + " " + command::usage(instruction, title) + "\n";

        if (hasParams) {
            std::unordered_set<std::string> required;
            if (auto* r = instruction.find("input_schema/required"))
                for (auto* ch : *r) required.insert(ch->getString());

            text += "\n" + c.dim + "Parameters:" + c.reset + "\n";
            for (auto* p : *props) {
                const auto type = p->get("type").toString();
                const auto description = p->get("description").toString();
                const auto alias = p->get("short").toString();
                text += "  ";
                if (!alias.empty()) text += c.cyan + "-" + alias + c.reset + ", ";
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

    text += c.bold + c.yellow + (topic.empty() ? "Command groups" : "Commands") + c.reset + "\n";
    for (const auto& [key, item] : page.items) {
        auto label = commandWords(key);
        if (item.group && !topic.empty()) label += " ...";
        auto desc = command::description(*item.owner, key);
        auto lineEnd = desc.find_first_of("\r\n");
        auto sentenceEnd = desc.find(". ");
        if (sentenceEnd != std::string::npos) lineEnd = std::min(lineEnd, sentenceEnd + 1);
        if (lineEnd != std::string::npos) desc.resize(lineEnd);
        if (desc.empty() && item.group) desc = "Show subcommands with 'help " + commandWords(key) + "'.";
        text += "  " + c.green + label + c.reset;
        if (!desc.empty()) text += std::string(label.size() < 24 ? 24 - label.size() : 2, ' ') + desc;
        text += "\n";
    }
    text += "\n" + c.dim + "Use 'help <group>' or 'help <command>' for details." + c.reset + "\n";
    return text;
}

static Result help(Data* ctx, Data*, Data* out)
{
    const auto args = argvFromContext(ctx);
    bool json = false;
    std::string topic;
    for (size_t i = 1; i < args.size(); ++i) {
        if (args[i] == "--json") { json = true; continue; }
        if (!topic.empty()) topic += VE_FACTORY_KEY_SEP;
        topic += args[i];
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
        for (const auto& [name, item] : page.items) {
            auto* row = info.at("commands")->append();
            row->set("name", name);
            row->set("group", item.group);
            row->set("callable", item.owner->has(name));
            row->set("source", item.owner == &repl ? "repl" : "cmd");
            row->set("description", command::description(*item.owner, name));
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

VE_API void registerReplCommands(Factory& f)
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
    command::reg(f, "take",     repl::take);
    command::reg(f, "orphans",  repl::orphans);
    command::reg(f, "adopt",    repl::adopt);
    command::reg(f, "asset",    repl::assetCmd);
    command::reg(f, "data",     repl::dataCmd);
    command::reg(f, "history",  repl::history);
    command::reg(f, "help",     repl::help);

    // aliases
    command::reg(f, "g", repl::get);
    command::reg(f, "s", repl::set);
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

    ~Private() { for (auto* o : orphan_pool) delete o; }
};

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

std::string TerminalSession::execute(const std::string& line)
{
    if (line.empty()) return {};

    auto args = split(line);
    if (args.empty()) return {};

    _p->hist.push_back(line);
    std::string cmd = args[0];

    if (cmd == "quit" || cmd == "exit") return "\x04";

    bool asyncMode = false;
    if ((cmd == "async" || cmd == "a") && args.size() > 1) {
        asyncMode = true;
        args.erase(args.begin());
        cmd = args[0];
    }

    const auto match = resolveCommand(args);
    if (!match.entry) return "unknown: " + cmd + "  (type 'help')\n";

    const bool isCommand = match.owner == &command::factory();
    const bool color = useColor();
    auto render = [isCommand, color](Data* out, const Result& result) {
        return isCommand ? renderCmdResult(out, result, color) : renderCommandOutput(out, result);
    };

    Pipeline pipe;
    if (isCommand) {
        std::string json, error;
        auto* in = pipe.inputData();
        bool bound = extractJsonBody(line, match.words + (asyncMode ? 1 : 0), json)
            ? command::bindJson(json, in, &error)
            : command::bind(*match.owner, match.key, Strings(args.begin() + match.words, args.end()), in, &error);
        if (!bound) return render(nullptr, Result::fail(error.empty() ? "invalid command arguments" : error));
    }

    prepareContext(pipe.contextData(), args);
    pipe.contextData()->set("_session", Var::ptr(static_cast<Session*>(this)));
    pipe.add(match.entry);
    if (!asyncMode) {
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
    bool use_color = _p->opts.prompt_color;
    std::string path_color = "\x1b[36m";
    std::string prompt_color = "\x1b[32m";

    if (_p->opts.prompt_color) {
        if (Data* cfg = this->root->find("ve/server/terminal/repl/config")) {
            use_color = cfg->get("prompt_color").toBool(true);
            auto pc = cfg->get("prompt_path_color").toString();
            if (!pc.empty()) path_color = pc;
            auto sc = cfg->get("prompt_symbol_color").toString();
            if (!sc.empty()) prompt_color = sc;
        }
    }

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
    bool endsWithSpace = !partial.empty() && std::isspace(static_cast<unsigned char>(partial.back()));

    const auto match = resolveCommand(tokens);
    const bool pastCmd = match.entry && (endsWithSpace || tokens.size() > match.words);

    std::string typedPrefix;
    for (size_t i = 0; i < tokens.size(); ++i) {
        if (i > 0) typedPrefix += ' ';
        typedPrefix += tokens[i];
    }
    if (endsWithSpace && !tokens.empty()) typedPrefix += ' ';

    std::vector<std::string> matches;

    if (pastCmd && tokens.front() == "help") {
        auto query = typedPrefix.substr(tokens.front().size() + 1);
        auto space = query.rfind(' ');
        auto topic = space == std::string::npos ? std::string{} : query.substr(0, space);
        std::replace(topic.begin(), topic.end(), ' ', VE_FACTORY_KEY_SEP);
        const auto page = repl::helpPage(topic);
        for (const auto& [key, item] : page.items) {
            auto words = repl::commandWords(key);
            if (words.compare(0, query.size(), query) == 0) matches.push_back("help " + words);
        }
        return matches;
    }

    const auto space = typedPrefix.rfind(' ');
    const auto base = space == std::string::npos ? std::string{} : typedPrefix.substr(0, space + 1);
    auto keyPrefix = base;
    std::replace(keyPrefix.begin(), keyPrefix.end(), ' ', VE_FACTORY_KEY_SEP);
    for (const auto* owner : {&factory::at("service/repl"), &command::factory()}) {
        if (pastCmd && match.owner != owner) continue;
        for (const auto& item : impl::factoryItems(owner->entry(keyPrefix))) {
            auto candidate = base + item.key;
            if (candidate.compare(0, typedPrefix.size(), typedPrefix) != 0) continue;
            if (item.data->get().isCallable() || repl::hasSubcommands(item.data))
                matches.push_back(std::move(candidate));
        }
    }
    if (base.empty()) {
        for (const char* extra : {"quit", "exit"})
            if (std::string(extra).compare(0, typedPrefix.size(), typedPrefix) == 0)
                matches.push_back(extra);
    }
    if (pastCmd && matches.empty()) {
        const std::string prefix = endsWithSpace ? "" : tokens.back();
        if (_p->asset_mode) return completeAssetPath(_p->asset_path, prefix);
        return completeNodePath(root, current, prefix);
    }

    std::sort(matches.begin(), matches.end());
    matches.erase(std::unique(matches.begin(), matches.end()), matches.end());
    return matches;
}

} // namespace service
} // namespace ve
