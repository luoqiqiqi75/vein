import QtQuick
import QtWebView
import Vein 1.0

Item {
    id: root

    property string path: "ve/qt/browser"
    property bool _ready: false
    property alias canGoBack: webView.canGoBack
    property alias canGoForward: webView.canGoForward
    property alias currentUrl: webView.url
    property alias pageTitle: webView.title
    property alias loading: webView.loading
    property alias loadProgress: webView.loadProgress

    function applyUrl(value) {
        if (value === undefined || value === null) return
        var s = String(value)
        if (s.length > 0) webView.url = s
    }

    function applyUserAgent(value) {
        if (value === undefined || value === null) return
        var s = String(value)
        if (s.length > 0) webView.httpUserAgent = s
    }

    VEData {
        id: userAgentNode
        path: root.path + "/config/user_agent"
        onChanged: function(value) { applyUserAgent(value) }
    }

    VEData {
        id: urlNode
        path: root.path + "/config/url"
        onChanged: function(value) { applyUrl(value) }
    }

    VEData {
        id: reloadNode
        path: root.path + "/action/reload"
        onChanged: { if (root._ready) webView.reload() }
    }

    VEData {
        id: stopNode
        path: root.path + "/action/stop"
        onChanged: { if (root._ready) webView.stop() }
    }

    VEData {
        id: backNode
        path: root.path + "/action/back"
        onChanged: { if (root._ready && webView.canGoBack) webView.goBack() }
    }

    VEData {
        id: forwardNode
        path: root.path + "/action/forward"
        onChanged: { if (root._ready && webView.canGoForward) webView.goForward() }
    }

    VEData {
        id: loadHtmlNode
        path: root.path + "/action/load_html"
        onChanged: {
            if (!root._ready) return
            var html = loadHtmlNode.get("html", "")
            var baseUrl = loadHtmlNode.get("base_url", "")
            var baseStr = (baseUrl !== undefined && baseUrl !== null) ? String(baseUrl) : ""
            if (baseStr.length > 0) {
                webView.loadHtml(String(html), baseStr)
            } else {
                webView.loadHtml(String(html))
            }
        }
    }

    VEData {
        id: evalNode
        path: root.path + "/action/eval"
        onChanged: function(script) {
            if (!root._ready || script === undefined || script === null) return
            var s = String(script)
            if (s.length === 0) return
            webView.runJavaScript(s, function(res) {
                VENode.set(root.path + "/runtime/eval_result", res === undefined ? null : res)
            })
        }
    }

    WebView {
        id: webView
        anchors.fill: parent

        onUrlChanged: {
            VENode.set(root.path + "/runtime/current_url", url ? String(url) : "")
        }

        onTitleChanged: {
            VENode.set(root.path + "/runtime/page_title", title ? String(title) : "")
        }

        onLoadProgressChanged: {
            VENode.set(root.path + "/runtime/load_progress", loadProgress)
        }

        onLoadingChanged: function(loadRequest) {
            var isLoading = (loadRequest.status === WebView.LoadStartedStatus)
            VENode.set(root.path + "/runtime/loading", isLoading)
            VENode.set(root.path + "/runtime/can_go_back", webView.canGoBack)
            VENode.set(root.path + "/runtime/can_go_forward", webView.canGoForward)
            if (loadRequest.status === WebView.LoadStartedStatus ||
                loadRequest.status === WebView.LoadSucceededStatus ||
                loadRequest.status === WebView.LoadStoppedStatus) {
                VENode.set(root.path + "/runtime/last_error", "")
            } else if (loadRequest.status === WebView.LoadFailedStatus) {
                var err = loadRequest.errorString || "load failed"
                VENode.set(root.path + "/runtime/last_error", err)
                console.warn("[BrowserView] load failed:", err)
            }
        }
    }

    Component.onCompleted: {
        root._ready = true
        applyUserAgent(userAgentNode.value)
        if (String(webView.url).length === 0) {
            applyUrl(urlNode.value)
        }
    }
}
