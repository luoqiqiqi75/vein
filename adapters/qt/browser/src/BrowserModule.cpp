#include "BrowserModule.h"

#include "ve/core/command.h"
#include "ve/core/log.h"
#include "ve/core/res.h"
#include "ve/core/schema.h"

#include <QtWebView>

namespace ve::qt {

namespace {

bool isValidVisibility(std::string_view mode)
{
    return mode == "windowed"
        || mode == "maximized"
        || mode == "minimized"
        || mode == "fullscreen"
        || mode == "hidden";
}

std::string readStringArg(const Data* in, const char* key, int pos = 0)
{
    if (const Data* n = in->find(key)) {
        return n->get().toString();
    }
    if (pos == 0 && !in->get().isNull()) {
        return in->get().toString();
    }
    if (const Data* c = in->child(pos); c && c->name().empty()) {
        return c->get().toString();
    }
    return {};
}

} // namespace

BrowserModule::BrowserModule()
{
    QtWebView::initialize();
}

void BrowserModule::init()
{
    auto seed = [](Data* base, const std::string& path, const Var& val) {
        Data* node = base->at(path);
        if (node->get().isNull()) node->set(val);
    };

    Data* cfg = data()->at("config");
    seed(cfg, "url", "");
    seed(cfg, "qml", "qrc:/qml/Main.qml");
    seed(cfg, "user_agent", "");
    seed(cfg, "toolbar/visible", false);
    seed(cfg, "window/title", "Vein Browser");
    seed(cfg, "window/width", 1280);
    seed(cfg, "window/height", 800);
    seed(cfg, "window/min_width", 320);
    seed(cfg, "window/min_height", 240);
    seed(cfg, "window/visibility", "windowed");
    seed(cfg, "window/frameless", false);
    seed(cfg, "window/always_on_top", false);

    Data* rt = data()->at("runtime");
    seed(rt, "home_url", "");
    seed(rt, "current_url", "");
    seed(rt, "page_title", "");
    seed(rt, "loading", false);
    seed(rt, "load_progress", 0);
    seed(rt, "can_go_back", false);
    seed(rt, "can_go_forward", false);
    seed(rt, "last_error", "");
    rt->at("eval_result");
    seed(rt, "window/x", 0);
    seed(rt, "window/y", 0);
    seed(rt, "window/width", 0);
    seed(rt, "window/height", 0);
    seed(rt, "window/visibility", "windowed");

    Data* act = data()->at("action");
    act->at("reload");
    act->at("stop");
    act->at("back");
    act->at("forward");
    act->at("load_html");
    act->at("eval");

    auto& cmd = command::factory();
    cmd.mount("qt.browser", schema::toAsset<schema::JsonS>(std::string(res::read("ve/qt/browser/cmd.json"))));

    command::reg(cmd, "qt.browser.open", [this](Data* in) -> Result {
        const std::string url = readStringArg(in, "url");
        if (url.empty()) return Result::fail(-2, "url is required");
        data()->set("config/url", url);
        return Result::ok();
    });

    command::reg(cmd, "qt.browser.load_html", [this](Data* in) -> Result {
        const std::string html = readStringArg(in, "html", 0);
        if (html.empty()) return Result::fail(-2, "html is required");
        const std::string base_url = readStringArg(in, "base_url", 1);
        Data* node = data()->at("action/load_html");
        node->set("html", html);
        node->set("base_url", base_url);
        node->trigger();
        return Result::ok();
    });

    command::reg(cmd, "qt.browser.home", [this]() -> Result {
        const std::string home = data()->get("runtime/home_url").toString();
        if (home.empty()) return Result::fail(-3, "home url is not set");
        data()->set("config/url", home);
        return Result::ok();
    });

    command::reg(cmd, "qt.browser.reload", [this]() -> Result {
        data()->at("action/reload")->trigger();
        return Result::ok();
    });

    command::reg(cmd, "qt.browser.stop", [this]() -> Result {
        data()->at("action/stop")->trigger();
        return Result::ok();
    });

    command::reg(cmd, "qt.browser.back", [this]() -> Result {
        data()->at("action/back")->trigger();
        return Result::ok();
    });

    command::reg(cmd, "qt.browser.forward", [this]() -> Result {
        data()->at("action/forward")->trigger();
        return Result::ok();
    });

    command::reg(cmd, "qt.browser.eval", [this](Data* in) -> Result {
        const std::string script = readStringArg(in, "script");
        if (script.empty()) return Result::fail(-2, "script is required");
        data()->set("action/eval", script);
        return Result::ok();
    });

    command::reg(cmd, "qt.browser.toolbar", [this](Data* in, Data* out) -> Result {
        Data* node = data()->at("config/toolbar/visible");
        bool next = !node->getBool(false);
        if (const Data* v = in->find("visible")) {
            next = v->getBool(next);
        } else if (!in->get().isNull()) {
            next = in->get().toBool(next);
        } else if (const Data* c = in->child(0); c && c->name().empty() && !c->get().isNull()) {
            next = c->getBool(next);
        }
        node->set(next);
        out->set("visible", next);
        return Result::ok();
    });

    command::reg(cmd, "qt.browser.window", [this](Data* in, Data* out) -> Result {
        std::string visibility;
        const Data* vis_in = in->find("visibility");
        if (vis_in) {
            visibility = vis_in->getString();
            if (!isValidVisibility(visibility)) {
                return Result::fail(-2, "invalid visibility: " + visibility);
            }
        }

        for (const char* dim : { "width", "height", "min_width", "min_height" }) {
            if (const Data* dim_in = in->find(dim)) {
                if (dim_in->getInt(0) <= 0) {
                    return Result::fail(-2, std::string(dim) + " must be > 0");
                }
            }
        }

        Data* win = data()->at("config/window");
        if (const Data* n = in->find("title"))         win->set("title", n->getString());
        if (const Data* n = in->find("width"))         win->set("width", n->getInt(0));
        if (const Data* n = in->find("height"))        win->set("height", n->getInt(0));
        if (const Data* n = in->find("min_width"))     win->set("min_width", n->getInt(0));
        if (const Data* n = in->find("min_height"))    win->set("min_height", n->getInt(0));
        if (vis_in)                                    win->set("visibility", visibility);
        if (const Data* n = in->find("frameless"))     win->set("frameless", n->getBool(false));
        if (const Data* n = in->find("always_on_top")) win->set("always_on_top", n->getBool(false));

        out->copy(win, Data::COPY_STRICT);
        return Result::ok();
    });
}

void BrowserModule::ready()
{
    const std::string qml_url = data()->get("config/qml").toString("qrc:/qml/Main.qml");
    if (!qml_url.empty()) {
        bool registered = false;
        if (const Data* qml_cfg = data::root()->find("ve/qt/qml/config")) {
            registered = (qml_cfg->get("main_qml").toString() == qml_url);
            if (!registered) {
                if (const Data* urls = qml_cfg->find("urls")) {
                    for (const Data* item : *urls) {
                        if (item->get().toString() == qml_url) {
                            registered = true;
                            break;
                        }
                    }
                }
            }
        }
        if (!registered) {
            d("ve/qt/qml/config/urls")->append("")->set(qml_url);
        }
    }

    std::string home = data()->get("config/url").toString();
    if (home.empty()) {
        const Data* root = data::root();
        const int http = root->get("ve/service/hosting/server/http/runtime/port").toInt();
        const int ws = root->get("ve/service/node/server/ws/runtime/port").toInt();
        if (http <= 0 || http > 65535 || ws <= 0 || ws > 65535) {
            veLogE << "[ve.qt.browser] config/url or HTTP hosting and WebSocket listeners are required";
            return;
        }
        home = "http://127.0.0.1:" + std::to_string(http) + "/#ws=" + std::to_string(ws);
        data()->set("runtime/home_url", home);
        data()->set("config/url", home);
        return;
    }

    data()->set("runtime/home_url", home);
}

void BrowserModule::deinit()
{
    command::unregAll("qt.browser");
}

} // namespace ve::qt

// ready() runs in reverse priority order: ve.service (50) -> ve.qt.browser (30) -> ve.qt.qml (6) -> ve.qt (5).
VE_REGISTER_PRIORITY_MODULE(ve.qt.browser, ve::qt::BrowserModule, 30)
