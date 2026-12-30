#include "BrowserModule.h"

#include "ve/core/data.h"
#include "ve/core/log.h"

#include <QtWebView>

// ready() runs in reverse priority order. Read the bound ports after ve.service
// (50) and publish the URL before ve.qt.launch (6) loads the QML page.
VE_REGISTER_PRIORITY_MODULE(browser, BrowserModule, 30)

BrowserModule::BrowserModule()
{
    QtWebView::initialize();
}

void BrowserModule::ready()
{
    const auto* root = ve::data::root();
    const int http = root->get("ve/service/hosting/server/http/runtime/port").toInt();
    const int ws = root->get("ve/service/node/server/ws/runtime/port").toInt();
    if (http <= 0 || http > 65535 || ws <= 0 || ws > 65535) {
        veLogE << "[browser] HTTP hosting and WebSocket listeners are required";
        return;
    }

    // Only the port is dynamic. The page loads its client like any other script.
    const auto home = "http://127.0.0.1:" + std::to_string(http) + "/#ws=" + std::to_string(ws);
    data()->at("runtime/home_url")->set(ve::Var(home));
    data()->at("url")->set(ve::Var(home));
}
