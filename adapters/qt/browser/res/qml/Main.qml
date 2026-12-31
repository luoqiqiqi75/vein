import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts
import Vein 1.0

ApplicationWindow {
    id: root
    property string basePath: "ve/qt/browser"
    property bool _ready: false

    function visibilityEnum(mode) {
        switch (String(mode || "windowed")) {
        case "maximized":  return Window.Maximized
        case "minimized":  return Window.Minimized
        case "fullscreen": return Window.FullScreen
        case "hidden":     return Window.Hidden
        default:           return Window.Windowed
        }
    }

    function applyVisibility(mode) {
        root.visibility = visibilityEnum(mode)
    }

    function visibilityName(v) {
        switch (v) {
        case Window.Maximized:  return "maximized"
        case Window.Minimized:  return "minimized"
        case Window.FullScreen: return "fullscreen"
        case Window.Hidden:     return "hidden"
        default:                return "windowed"
        }
    }

    width: Number(VENode.get(basePath + "/config/window/width", 1280)) || 1280
    height: Number(VENode.get(basePath + "/config/window/height", 800)) || 800
    minimumWidth: Number(VENode.get(basePath + "/config/window/min_width", 320)) || 320
    minimumHeight: Number(VENode.get(basePath + "/config/window/min_height", 240)) || 240
    visibility: visibilityEnum(VENode.get(basePath + "/config/window/visibility", "windowed"))
    title: winTitleNode.value ? String(winTitleNode.value) : "Vein Browser"
    flags: Qt.Window
           | (winFramelessNode.value ? Qt.FramelessWindowHint : 0)
           | (winAlwaysOnTopNode.value ? Qt.WindowStaysOnTopHint : 0)

    Material.theme: Material.Dark
    Material.accent: Material.Blue

    onXChanged: VENode.set(basePath + "/runtime/window/x", x)
    onYChanged: VENode.set(basePath + "/runtime/window/y", y)
    onWidthChanged: VENode.set(basePath + "/runtime/window/width", width)
    onHeightChanged: VENode.set(basePath + "/runtime/window/height", height)
    onVisibilityChanged: function(vis) { VENode.set(basePath + "/runtime/window/visibility", visibilityName(vis)) }

    VEData {
        id: winTitleNode
        path: root.basePath + "/config/window/title"
    }

    VEData {
        id: winWidthNode
        path: root.basePath + "/config/window/width"
        onChanged: function(value) {
            var w = Number(value)
            if (root._ready && w > 0) root.width = w
        }
    }

    VEData {
        id: winHeightNode
        path: root.basePath + "/config/window/height"
        onChanged: function(value) {
            var h = Number(value)
            if (root._ready && h > 0) root.height = h
        }
    }

    VEData {
        id: winMinWidthNode
        path: root.basePath + "/config/window/min_width"
        onChanged: function(value) {
            var w = Number(value)
            if (root._ready && w > 0) root.minimumWidth = w
        }
    }

    VEData {
        id: winMinHeightNode
        path: root.basePath + "/config/window/min_height"
        onChanged: function(value) {
            var h = Number(value)
            if (root._ready && h > 0) root.minimumHeight = h
        }
    }

    VEData {
        id: winVisibilityNode
        path: root.basePath + "/config/window/visibility"
        onChanged: function(value) {
            if (root._ready && value !== undefined && value !== null) {
                root.applyVisibility(value)
            }
        }
    }

    VEData {
        id: winFramelessNode
        path: root.basePath + "/config/window/frameless"
    }

    VEData {
        id: winAlwaysOnTopNode
        path: root.basePath + "/config/window/always_on_top"
    }

    VEData {
        id: toolbarVisibleNode
        path: root.basePath + "/config/toolbar/visible"
    }

    header: ToolBar {
        id: navbar
        visible: !!toolbarVisibleNode.value
        Material.elevation: 2
        height: visible ? implicitHeight : 0

        RowLayout {
            anchors.fill: parent
            spacing: 2

            ToolButton {
                text: "\u2190"
                font.pixelSize: 18
                enabled: browserView.canGoBack
                onClicked: VECmd.run("qt.browser.back")
                ToolTip.visible: hovered
                ToolTip.text: "Back"
            }

            ToolButton {
                text: "\u2192"
                font.pixelSize: 18
                enabled: browserView.canGoForward
                onClicked: VECmd.run("qt.browser.forward")
                ToolTip.visible: hovered
                ToolTip.text: "Forward"
            }

            ToolButton {
                text: browserView.loading ? "\u2715" : "\u21BB"
                font.pixelSize: 18
                onClicked: VECmd.run(browserView.loading ? "qt.browser.stop" : "qt.browser.reload")
                ToolTip.visible: hovered
                ToolTip.text: browserView.loading ? "Stop" : "Reload"
            }

            ToolButton {
                text: "\u2302"
                font.pixelSize: 18
                onClicked: VECmd.run("qt.browser.home")
                ToolTip.visible: hovered
                ToolTip.text: "Home"
            }

            TextField {
                id: urlField
                Layout.fillWidth: true
                placeholderText: "Enter URL..."
                font.pixelSize: 13
                selectByMouse: true
                text: browserView.currentUrl ? String(browserView.currentUrl) : ""

                onAccepted: {
                    var u = text.trim()
                    if (u.length > 0) {
                        if (u.indexOf("://") < 0 && u.indexOf("about:") !== 0 && u.indexOf("data:") !== 0) {
                            u = "http://" + u
                        }
                        VECmd.run("qt.browser.open", { url: u })
                    }
                }

                Connections {
                    target: browserView
                    function onCurrentUrlChanged() {
                        if (!urlField.activeFocus) {
                            urlField.text = browserView.currentUrl ? String(browserView.currentUrl) : ""
                        }
                    }
                }
            }
        }
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 0

        ProgressBar {
            id: loadProgressBar
            Layout.fillWidth: true
            Layout.preferredHeight: 2
            visible: browserView.loading
            from: 0
            to: 1
            value: browserView.loadProgress / 100.0
            padding: 0
        }

        BrowserView {
            id: browserView
            Layout.fillWidth: true
            Layout.fillHeight: true
            path: root.basePath
        }
    }

    Component.onCompleted: {
        root._ready = true
        VENode.set(basePath + "/runtime/window/x", x)
        VENode.set(basePath + "/runtime/window/y", y)
        VENode.set(basePath + "/runtime/window/width", width)
        VENode.set(basePath + "/runtime/window/height", height)
        VENode.set(basePath + "/runtime/window/visibility", visibilityName(visibility))
    }
}
