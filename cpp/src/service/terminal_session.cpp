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

#include <sstream>
#include <iomanip>
#include <fstream>
#include <algorithm>
#include <functional>
#include <future>
#include <map>
#include <unordered_map>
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

static std::pair<Data*, size_t> resolveFactoryCommand(const Factory& factory,
                                                      const std::vector<std::string>& args)
{
    for (size_t i = args.size(); i >= 1; --i) {
        std::string candidate;
        for (size_t j = 0; j < i; ++j) {
            if (j > 0) candidate += ".";
            candidate += args[j];
        }
        if (Data* n = factory.data(candidate, VE_FACTORY_KEY_SEP)) {
            if (n->get().isCallable()) return {n, i};
        }
    }
    return {nullptr, 0};
}

static void prepareContext(Data* ctx,
                           const std::vector<std::string>& args)
{
    if (!ctx) return;
    Data* argv = ctx->at("argv");
    for (const auto& arg : args) {
        argv->append()->set(arg);
    }
}

static void updateCurrentFromOut(Data*& current, Data* out)
{
    if (!out) return;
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
    if (!ctx) return args;
    if (auto* argv = ctx->find("argv")) {
        for (auto* arg : *argv)
            args.push_back(arg->getString());
    }
    return args;
}

static Data* targetFromArgs(Data* root, Data* cur, const std::vector<std::string>& args, int argIdx = 1)
{
    if ((int)args.size() > argIdx && !args[argIdx].empty() && args[argIdx][0] != '-') {
        auto* n = resolveNode(root, cur, args[argIdx]);
        if (n) return n;
    }
    return cur;
}

static void setCurrentOut(Data* out, Data* cur, Data* root)
{
    if (!out || !cur) return;
    out->at("current")->set(Var::ptr(cur));
    if (root) out->at("path")->set(cur->path(root));
}

static void setTextOut(Data* out, const std::string& text)
{
    if (out && !text.empty()) out->at("text")->set(text);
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

static Result assetStepNav(TerminalSession* s, const C& c, Data* out,
                           const std::function<Asset*(Asset*)>& nav,
                           const char* emptyMsg, bool failOnEmpty = false)
{
    std::string nextPath, summary;
    bool found = false;
    bool moved = false;
    found = asset::with(s->assetPath(), [&](Asset* cur) {
        if (Asset* target = nav(cur)) {
            std::string mp = assetMountPrefix(s->assetPath(), cur);
            nextPath = assetFullPath(mp, target);
            summary = detail::anyNodeSummary(target);
            moved = true;
        }
    });
    if (!found) return Result::fail("not inside a mounted asset");
    if (!moved) {
        if (failOnEmpty) return Result::fail(emptyMsg);
        setTextOut(out, std::string("  ") + emptyMsg + "\n");
        return Result::ok();
    }
    s->setAssetPath(std::move(nextPath));
    setTextOut(out, "-> " + c.cyan + summary + c.reset + "\n");
    return Result::ok();
}

static Result first(Data* ctx, Data*, Data* out)
{
    auto* s = sess(ctx);
    auto c = C::from(ctx);
    if (s->isAssetMode())
        return assetStepNav(s, c, out, [](Asset* a) { return a->first(); }, "(no children)");
    auto* f = s->current->first();
    if (!f) { setTextOut(out, "  (no children)\n"); return Result::ok(); }
    s->current = f;
    setTextOut(out, "-> " + c.cyan + nodeSummary(f) + c.reset + "\n");
    setCurrentOut(out, s->current, s->root);
    return Result::ok();
}

static Result last(Data* ctx, Data*, Data* out)
{
    auto* s = sess(ctx);
    auto c = C::from(ctx);
    if (s->isAssetMode())
        return assetStepNav(s, c, out, [](Asset* a) { return a->last(); }, "(no children)");
    auto* l = s->current->last();
    if (!l) { setTextOut(out, "  (no children)\n"); return Result::ok(); }
    s->current = l;
    setTextOut(out, "-> " + c.cyan + nodeSummary(l) + c.reset + "\n");
    setCurrentOut(out, s->current, s->root);
    return Result::ok();
}

static Result prev(Data* ctx, Data*, Data* out)
{
    auto* s = sess(ctx);
    auto c = C::from(ctx);
    if (s->isAssetMode())
        return assetStepNav(s, c, out, [](Asset* a) { return a->prev(); }, "(no prev sibling)");
    auto* p = s->current->prev();
    if (!p) { setTextOut(out, "  (no prev sibling)\n"); return Result::ok(); }
    s->current = p;
    setTextOut(out, "-> " + c.cyan + nodeSummary(p) + c.reset + "\n");
    setCurrentOut(out, s->current, s->root);
    return Result::ok();
}

static Result next(Data* ctx, Data*, Data* out)
{
    auto* s = sess(ctx);
    auto c = C::from(ctx);
    if (s->isAssetMode())
        return assetStepNav(s, c, out, [](Asset* a) { return a->next(); }, "(no next sibling)");
    auto* n = s->current->next();
    if (!n) { setTextOut(out, "  (no next sibling)\n"); return Result::ok(); }
    s->current = n;
    setTextOut(out, "-> " + c.cyan + nodeSummary(n) + c.reset + "\n");
    setCurrentOut(out, s->current, s->root);
    return Result::ok();
}

static Result sibling(Data* ctx, Data* in, Data* out)
{
    auto* s = sess(ctx);
    auto c = C::from(ctx);
    auto args = argvFromContext(ctx);
    if (args.size() < 2) return Result::fail("usage: sibling <offset>");
    int off = std::stoi(args[1]);
    if (s->isAssetMode()) {
        std::string msg = "no sibling at offset " + std::to_string(off);
        return assetStepNav(s, c, out, [off](Asset* a) { return a->sibling(off); }, msg.c_str(), true);
    }
    auto* sib = s->current->sibling(off);
    if (!sib) return Result::fail("no sibling at offset " + std::to_string(off));
    s->current = sib;
    setTextOut(out, "-> " + c.cyan + nodeSummary(sib) + c.reset + "\n");
    setCurrentOut(out, s->current, s->root);
    return Result::ok();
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
        Var value = t->get();
        t->trigger<Data::DATA_CHANGED>(value, value);
        if (t->isWatching()) t->activate(Data::DATA_CHANGED, t);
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
        auto* t = targetFromArgs(s->root, s->current, args);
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
    auto* t = targetFromArgs(s->root, s->current, args);
    if (f.has("clear", 'c')) {
        int n = t->count();
        t->clear();
        setTextOut(out, "cleared " + std::to_string(n) + " children\n");
        return Result::ok();
    }
    if (f.has("index", 'i')) {
        auto idxStr = f.get("index", 'i');
        if (!isInt(idxStr)) return Result::fail("usage: rm -i <index>");
        int idx = std::stoi(idxStr);
        if (t->remove(idx)) setTextOut(out, "removed " + c.dim + std::string("[") + std::to_string(idx) + "]" + c.reset + "\n");
        else return Result::fail("no child at index " + std::to_string(idx));
        return Result::ok();
    }
    if (f.has("name", 'n')) {
        auto nm = f.get("name", 'n');
        if (nm.empty()) return Result::fail("usage: rm -n <name> [-o N]");
        auto ovStr = f.get("overlap", 'o', "0");
        int overlap = isInt(ovStr) ? std::stoi(ovStr) : 0;
        if (t->remove(nm, overlap)) setTextOut(out, "removed " + c.cyan + std::string("'") + nm + "'" + c.reset + "\n");
        else return Result::fail("no child '" + nm + "' overlap " + std::to_string(overlap));
        return Result::ok();
    }
    if (f.has("all")) {
        auto nm = f.get("all");
        if (nm.empty()) return Result::fail("usage: rm --all <name>");
        int n = t->remove(nm);
        setTextOut(out, "removed " + std::to_string(n) + " children named " + c.cyan + "'" + nm + "'" + c.reset + "\n");
        return Result::ok();
    }
    auto childPath = f.pos(0);
    if (!childPath.empty()) {
        bool absolute = childPath[0] == '/';
        Data* base = absolute ? s->root : s->current;
        std::string relPath = absolute ? childPath.substr(1) : childPath;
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
    if (src == dest) return Result::fail("cannot move node into itself");
    auto atStr = f.get("at");
    if (f.has("at") && isInt(atStr)) {
        int idx = std::stoi(atStr);
        if (dest->insert(src, idx)) setTextOut(out, "moved to [" + std::to_string(idx) + "] " + c.cyan + src->path(s->root) + c.reset + "\n");
        else return Result::fail("insert failed");
        return Result::ok();
    }
    dest->insert(src);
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

struct HelpCategory {
    const char* id;
    const char* title;
};

static const HelpCategory kCategories[] = {
    {"nav",     "Navigation"},
    {"inspect", "Inspection"},
    {"mutate",  "Mutation"},
    {"session", "Session"},
};

static Result help(Data* ctx, Data* in, Data* out)
{
    auto args = argvFromContext(ctx);
    auto fl = parseFlags(args);
    bool jsonMode = fl.has("json");
    auto c = C::from(ctx);

    std::string topic;
    for (int pi = 0; ; ++pi) {
        auto w = fl.pos(pi);
        if (w.empty()) break;
        if (!topic.empty()) topic += ".";
        topic += w;
    }

    const Factory& replF = factory::at("service/repl");
    const Factory& cmdF  = command::factory();

    // --- Single command help ---
    if (!topic.empty()) {
        std::string rendered;
        auto renderInstr = [&](const Asset* instr, const Asset* root) {
            if (jsonMode) {
                Data wrapper;
                wrapper.set("name", topic);
                wrapper.fromAsset(instr);
                rendered = schema::fromData<schema::JsonS>(&wrapper) + "\n";
                return;
            }

            std::string desc = instr->get("description").toString();
            rendered += c.bold + topic + c.reset;
            if (!desc.empty()) rendered += " - " + desc;
            rendered += "\n";

            // Only emit Usage/Parameters when the instruction actually carries
            // structured info — a description-only entry stays a single line.
            // Resolve local $ref (#/definitions/...) so help matches bind.
            std::string explicitUsage = instr->get("usage").toString();
            const Asset* schema = command::inputSchema(instr, root);
            const Asset* props = schema ? schema->find("properties") : nullptr;
            bool hasProps = props && !props->empty();

            if (!explicitUsage.empty() || hasProps) {
                std::string usage = explicitUsage;
                if (usage.empty() && props) {
                    std::unordered_set<std::string> req;
                    if (const Asset* r = schema->find("required"))
                        for (const Asset* ch : *r) req.insert(ch->get().toString());
                    usage = topic;
                    for (const Asset* p : *props) {
                        std::string pname(p->name());
                        usage += req.count(pname) ? " <" + pname + ">" : " [" + pname + "]";
                    }
                }
                rendered += "\n" + c.dim + "Usage:" + c.reset + " " + usage + "\n";
            }

            if (hasProps) {
                std::unordered_set<std::string> req;
                if (const Asset* r = schema->find("required"))
                    for (const Asset* ch : *r) req.insert(ch->get().toString());

                bool hasParams = false;
                for (const Asset* p : *props) {
                    if (!hasParams) { rendered += "\n" + c.dim + "Parameters:" + c.reset + "\n"; hasParams = true; }
                    std::string pname(p->name());
                    std::string ptype = p->get("type").toString();
                    std::string pdesc = p->get("description").toString();
                    std::string pshort = p->get("short").toString();
                    bool isReq = req.count(pname) > 0;

                    rendered += "  ";
                    if (!pshort.empty()) rendered += c.cyan + std::string("-") + pshort + c.reset + ", ";
                    rendered += c.cyan + std::string("--") + pname + c.reset;
                    if (!ptype.empty()) rendered += " " + c.dim + "(" + ptype + ")" + c.reset;
                    if (isReq) rendered += " " + c.yellow + std::string("[required]") + c.reset;
                    if (!pdesc.empty()) rendered += "  " + pdesc;
                    rendered += "\n";
                }
            }
        };

        bool found = command::withInstruction(replF, topic, renderInstr);
        if (!found) found = command::withInstruction(cmdF, topic, renderInstr);
        if (found) {
            setTextOut(out, rendered);
            return Result::ok();
        }

        // No instruction subtree — but the command itself may still be a
        // registered callable. Treat that as an "(empty)" help entry.
        Data* cmd_d = replF.data(topic, VE_FACTORY_KEY_SEP);
        if (!cmd_d || !cmd_d->get().isCallable()) {
            cmd_d = cmdF.data(topic, VE_FACTORY_KEY_SEP);
        }
        if (!cmd_d || !cmd_d->get().isCallable()) {
            return Result::fail("unknown command: " + topic);
        }
        setTextOut(out, c.bold + topic + c.reset + "\n  " + c.dim + "(empty)" + c.reset + "\n");
        return Result::ok();
    }

    // --- Full command listing ---
    if (jsonMode) {
        Data listing;
        auto addCmds = [&](const Factory& f, const char* source) {
            for (auto& key : f.keys()) {
                Data* item = listing.at("commands")->append();
                item->set("name", key);
                item->set("source", source);
                command::withInstruction(f, key, [&](const Asset* instr, const Asset*) {
                    item->fromAsset(instr);
                });
            }
        };
        addCmds(replF, "repl");
        addCmds(cmdF, "cmd");
        setTextOut(out, schema::fromData<schema::JsonS>(&listing) + "\n");
        return Result::ok();
    }

    // Group repl commands by category
    std::unordered_map<std::string, std::vector<std::string>> groups;
    std::vector<std::string> uncategorized;

    for (auto& key : replF.keys()) {
        if (key == "g" || key == "s") continue;
        std::string cat;
        command::withInstruction(replF, key, [&](const Asset* instr, const Asset*) {
            cat = instr->get("category").toString();
        });
        if (cat.empty()) uncategorized.push_back(key);
        else groups[cat].push_back(key);
    }

    std::string text;
    for (auto& cat : kCategories) {
        auto it = groups.find(cat.id);
        if (it == groups.end() || it->second.empty()) continue;

        text += c.bold;
        text += c.yellow;
        text += "=== ";
        text += cat.title;
        text += " ===";
        text += c.reset;
        text += "\n";

        auto& keys = it->second;
        std::sort(keys.begin(), keys.end());
        for (auto& key : keys) {
            std::string usage;
            std::string desc;
            command::withInstruction(replF, key, [&](const Asset* instr, const Asset*) {
                usage = instr->get("usage").toString();
                desc  = instr->get("description").toString();
            });
            if (usage.empty()) usage = key;

            text += "  " + c.green + usage + c.reset;
            if (!desc.empty()) {
                int pad = 30 - (int)usage.size();
                text += std::string(pad > 0 ? pad : 2, ' ') + desc;
            }
            text += "\n";
        }
        text += "\n";
    }

    if (!uncategorized.empty()) {
        std::sort(uncategorized.begin(), uncategorized.end());
        text += c.bold + c.yellow + "=== Other ===" + c.reset + "\n";
        for (auto& key : uncategorized) {
            auto desc = command::description(replF, key);
            text += "  " + c.green + key + c.reset;
            if (!desc.empty()) { int pad = 30 - (int)key.size(); text += std::string(pad > 0 ? pad : 2, ' ') + desc; }
            text += "\n";
        }
        text += "\n";
    }

    auto userCmds = cmdF.keys();
    if (!userCmds.empty()) {
        // Group by top-level prefix (the registering module): "leo.controller.activate"
        // → "leo"; "save" → "" (no module, surfaced as a "general" bucket).
        std::map<std::string, std::vector<std::string>> userGroups;
        for (auto& k : userCmds) {
            auto dot = k.find('.');
            std::string mod = dot == std::string::npos ? std::string{} : k.substr(0, dot);
            userGroups[mod].push_back(k);
        }

        auto emitGroup = [&](const std::string& title, std::vector<std::string>& keys) {
            std::sort(keys.begin(), keys.end());
            text += c.bold + c.yellow + "=== User Commands :: " + title + " ===" + c.reset + "\n";
            for (auto& k : keys) {
                std::string usage = command::usage(cmdF, k);
                std::string desc  = command::description(cmdF, k);
                text += "  " + c.green + usage + c.reset;
                if (!desc.empty()) {
                    int pad = 30 - (int)usage.size();
                    text += std::string(pad > 0 ? pad : 2, ' ') + desc;
                }
                text += "\n";
            }
            text += "\n";
        };

        // No-prefix commands first as "general", then modules alphabetically.
        if (auto it = userGroups.find(""); it != userGroups.end()) {
            emitGroup("general", it->second);
            userGroups.erase(it);
        }
        for (auto& [mod, keys] : userGroups) emitGroup(mod, keys);
    }

    text += c.dim + "Type 'help <command>' for details. Use --json for machine-readable output." + c.reset + "\n";
    text += c.dim + "Use async <command> or a <command> to submit asynchronously." + c.reset + "\n";
    setTextOut(out, text);
    return Result::ok();
}

} // namespace repl

// ============================================================================
// Registration
// ============================================================================

VE_API void registerReplCommands(Factory& f)
{
    f.reg("cd",       Var::callable(Proc(repl::cd)));
    f.reg("pwd",      Var::callable(Proc(repl::pwd)));
    f.reg("root",     Var::callable(Proc(repl::root)));
    f.reg("up",       Var::callable(Proc(repl::up)));
    f.reg("first",    Var::callable(Proc(repl::first)));
    f.reg("last",     Var::callable(Proc(repl::last)));
    f.reg("prev",     Var::callable(Proc(repl::prev)));
    f.reg("next",     Var::callable(Proc(repl::next)));
    f.reg("sibling",  Var::callable(Proc(repl::sibling)));
    f.reg("ls",       Var::callable(Proc(repl::ls)));
    f.reg("get",      Var::callable(Proc(repl::get)));
    f.reg("set",      Var::callable(Proc(repl::set)));
    f.reg("mk",       Var::callable(Proc(repl::mk)));
    f.reg("rm",       Var::callable(Proc(repl::rm)));
    f.reg("mv",       Var::callable(Proc(repl::mv)));
    f.reg("reorder",  Var::callable(Proc(repl::reorder)));
    f.reg("cp",       Var::callable(Proc(repl::cp)));
    f.reg("schema",   Var::callable(Proc(repl::schema)));
    f.reg("take",     Var::callable(Proc(repl::take)));
    f.reg("orphans",  Var::callable(Proc(repl::orphans)));
    f.reg("adopt",    Var::callable(Proc(repl::adopt)));
    f.reg("asset",    Var::callable(Proc(repl::assetCmd)));
    f.reg("data",     Var::callable(Proc(repl::dataCmd)));
    f.reg("history",  Var::callable(Proc(repl::history)));
    f.reg("help",     Var::callable(Proc(repl::help)));

    // aliases
    f.reg("g", Var::callable(Proc(repl::get)));
    f.reg("s", Var::callable(Proc(repl::set)));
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

    auto [builtinNode, builtinWordCount] = resolveFactoryCommand(factory::at("service/repl"), args);
    auto [cmdNode, cmdWordCount] = resolveFactoryCommand(command::factory(), args);
    Data* resolvedNode = builtinNode ? builtinNode : cmdNode;
    size_t resolvedWordCount = builtinNode ? builtinWordCount : cmdWordCount;
    std::string resolvedName;
    for (size_t i = 0; i < resolvedWordCount; ++i) {
        if (i > 0) resolvedName += ".";
        resolvedName += args[i];
    }

    bool isCmdCmd = !builtinNode && cmdNode;

    std::string jsonBody;
    const size_t originalCommandWordCount = resolvedWordCount + (asyncMode ? 1 : 0);
    const bool fullJsonMode = isCmdCmd
        && extractJsonBody(line, originalCommandWordCount, jsonBody);

    auto fillCommand = [&](Data* in, Data* ctx) -> Result {
        if (isCmdCmd) {
            std::string bindError;
            bool bound = false;
            if (fullJsonMode) {
                bound = command::bindJson(jsonBody, in, &bindError);
            } else {
                Strings tokens(args.begin() + resolvedWordCount, args.end());
                bound = command::bind(command::factory(), resolvedName, tokens, in, &bindError);
            }
            if (!bound) {
                return Result::fail(bindError.empty() ? "invalid command arguments" : bindError);
            }
        }
        prepareContext(ctx, args);
        ctx->set("_session", Var::ptr(static_cast<Session*>(this)));
        return Result::ok();
    };

    bool color = useColor();
    auto render = [&](Data* out, const Result& r) {
        return isCmdCmd ? renderCmdResult(out, r, color) : renderCommandOutput(out, r);
    };

    if (resolvedNode) {
        if (asyncMode) {
            Pipeline pipe;
            Result bindResult = fillCommand(pipe.inputData(), pipe.contextData());
            if (bindResult.isError()) {
                return render(nullptr, bindResult);
            }
            Command* command = pipe.add(Command(resolvedNode));
            command->setContextDatas(pipe.contextData(), pipe.inputData(), pipe.outputData());
            if (!command->loop()) command->setLoop(loop::current());

            auto asyncOut = _p->asyncOutput;
            auto token = beginAsync();
            pipe.onFinished(nullptr, [token, asyncOut, resolvedName, isCmdCmd, color](Pipeline& pipe) {
                std::string text = isCmdCmd
                    ? renderCmdResult(pipe.outputData(), pipe.result(), color)
                    : renderCommandOutput(pipe.outputData(), pipe.result());
                if (asyncOut && !text.empty()) {
                    if (text.back() != '\n') text.push_back('\n');
                    const char* y = color ? "\x1b[33m" : "";
                    const char* r = color ? "\x1b[0m"  : "";
                    asyncOut(std::string(y) + "[" + resolvedName + "]" + r + " " + text);
                }
            });
            pipe.async();
            return "accepted\n";
        }

        Command command(resolvedNode);
        Result bindResult = fillCommand(command.inputData(), command.contextData());
        if (bindResult.isError()) {
            return render(nullptr, bindResult);
        }

        std::promise<Command> completed;
        auto finished = completed.get_future();
        auto finish = [&completed](Command& command) { completed.set_value(command); };

        // Posting to the loop currently executing this session would deadlock
        // while execute() waits. All other commands go through call() so their
        // registered loop affinity is honored.
        if (command.loop() && command.loop() == loop::current()) {
            command.run();
            finish(command);
        } else {
            command.call(finish);
        }

        Command finished_command = finished.get();
        updateCurrentFromOut(this->current, finished_command.outputData());
        return render(finished_command.outputData(), finished_command.result());
    }

    return "unknown: " + cmd + "  (type 'help')\n";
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

    auto [builtinNode, builtinWords] = resolveFactoryCommand(factory::at("service/repl"), tokens);
    auto [cmdNode, cmdWords] = resolveFactoryCommand(command::factory(), tokens);
    size_t matchedWords = builtinNode ? builtinWords : cmdWords;

    bool pastCmd = ((builtinNode || cmdNode) && (endsWithSpace || tokens.size() > matchedWords));

    if (pastCmd) {
        size_t cmdWordCount = (builtinNode || cmdNode) ? matchedWords : 1;
        std::string prefix;
        if (endsWithSpace)
            prefix = "";
        else if (tokens.size() > cmdWordCount)
            prefix = tokens.back();
        if (_p->asset_mode) return completeAssetPath(_p->asset_path, prefix);
        return completeNodePath(root, current, prefix);
    }

    std::string typedPrefix;
    for (size_t i = 0; i < tokens.size(); ++i) {
        if (i > 0) typedPrefix += ' ';
        typedPrefix += tokens[i];
    }
    if (endsWithSpace && !tokens.empty()) typedPrefix += ' ';

    std::vector<std::string> matches;

    if (typedPrefix.find(' ') == std::string::npos) {
        for (auto& key : factory::at("service/repl").keys())
            if (key.compare(0, typedPrefix.size(), typedPrefix) == 0)
                matches.push_back(key);
        for (auto* extra : {"quit", "exit"})
            if (std::string(extra).compare(0, typedPrefix.size(), typedPrefix) == 0)
                matches.push_back(extra);
    }

    for (auto& key : command::factory().keys()) {
        std::string keySpace = key;
        std::replace(keySpace.begin(), keySpace.end(), '.', ' ');
        if (keySpace.size() < typedPrefix.size()) continue;
        if (keySpace.compare(0, typedPrefix.size(), typedPrefix) != 0) continue;
        size_t next = keySpace.find(' ', typedPrefix.size());
        matches.push_back(next == std::string::npos ? keySpace : keySpace.substr(0, next));
    }

    std::sort(matches.begin(), matches.end());
    matches.erase(std::unique(matches.begin(), matches.end()), matches.end());
    return matches;
}

} // namespace service
} // namespace ve
