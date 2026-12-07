import QtQuick
import Components

FocusScope {
    id: moduleSettingsRoot

    signal navigateTo(string path, var params, var listState)
    signal goBack()

    property var navParams: ({})
    property var navListState: ({})
    property string moduleId: navParams.moduleId || ""
    property string moduleName: ""

    property var schemaItems: []    // filtered schema entries from JSON
    property var currentValues: ({}) // config.modules[moduleId]
    property var dynamicOptions: ({}) // key -> [{id, label}] loaded from backend
    property string authState: ""

    property string actionStatus: ""

    Connections {
        target: appCore
        function onModuleActionStatus(moduleId, message) {
            if (moduleId !== moduleSettingsRoot.moduleId) return
            moduleSettingsRoot.actionStatus = message
        }
    }

    function loadSettings() {
        var allSettings = appCore.get_settings()
        currentValues = (allSettings.modules && allSettings.modules[moduleId]) ? allSettings.modules[moduleId] : {}

        var mods = appCore.get_installed_modules()
        for (var i = 0; i < mods.length; i++) {
            if (mods[i].id === moduleId) { moduleName = mods[i].name; break }
        }

        buildModel()
    }

    function buildModel() {
        var schema = appCore.get_module_settings_schema(moduleId)
        var needsAuthState = false
        for (var n = 0; n < schema.length; n++) {
            if (schema[n].requires_auth) {
                needsAuthState = true
                break
            }
        }
        authState = needsAuthState ? appCore.get_module_auth_state(moduleId) : ""
        var caps = dynamicOptions["_capabilities"] || []
        var filtered = []
        for (var i = 0; i < schema.length; i++) {
            var item = schema[i]
            if (item.requires_auth && (authState === "none" || authState === "")) continue
            if (item.requires_capability && caps.indexOf(item.requires_capability) < 0) continue
            filtered.push(item)
        }
        schemaItems = filtered

        if (filtered.length > 0) {
            var restore = (navListState.currentIndex !== undefined) ? navListState.currentIndex : 0
            settingsList.currentIndex = Math.min(restore, filtered.length - 1)
            settingsList.positionViewAtIndex(settingsList.currentIndex, ListView.Contain)
        }
    }

    function storedValue(key) {
        if (key === undefined || key === null) return undefined
        var parts = String(key).split(".")
        var cur = currentValues
        for (var i = 0; i < parts.length; i++) {
            if (cur === undefined || cur === null) return undefined
            cur = cur[parts[i]]
        }
        return cur
    }

    function setStoredValue(key, value) {
        if (key === undefined || key === null) return
        var parts = String(key).split(".")
        var root = Object.assign({}, currentValues)
        var cur = root
        for (var i = 0; i < parts.length - 1; i++) {
            var childName = parts[i]
            var child = (cur[childName] && typeof cur[childName] === "object")
                        ? Object.assign({}, cur[childName]) : ({})
            cur[childName] = child
            cur = child
        }
        cur[parts[parts.length - 1]] = value
        currentValues = root
    }

    function currentDisplayValue(item) {
        var key = item.key
        var type = item.type

        if (type === "toggle") {
            var raw = storedValue(key)
            if (raw === undefined || raw === null) raw = (item.default === "ON")
            return (raw === true || raw === "ON") ? "ON" : "OFF"
        }

        if (type === "list_single") {
            if (item.options_source === "dynamic") {
                var opts = dynamicOptions[key] || []
                var storedId = storedValue(key)
                if (storedId === undefined || storedId === null || storedId === "")
                    storedId = (item.default !== undefined) ? item.default : null
                for (var i = 0; i < opts.length; i++) {
                    if (opts[i].id === storedId || (storedId !== null && opts[i].old === storedId)) return opts[i].label
                }
                return opts.length > 0 ? opts[0].label : "---"
            }
            return storedValue(key) || (item.default || "---")
        }

        if (type === "directory_browser") {
            var saved = storedValue(key) || ""
            return saved !== "" ? saved : "Default"
        }

        return ""
    }

    function cycleValue(index, direction) {
        var item = schemaItems[index]
        if (!item) return

        if (item.type === "toggle") {
            var cur = currentDisplayValue(item)
            var newVal = (cur === "ON") ? false : true
            setStoredValue(item.key, newVal)
            appCore.save_setting(moduleId, item.key, newVal)
            settingsList.forceLayout()
        } else if (item.type === "list_single") {
            var opts
            if (item.options_source === "dynamic") {
                opts = dynamicOptions[item.key] || []
                if (opts.length === 0) return
                var storedId = storedValue(item.key) || null
                var curIdx = 0
                for (var i = 0; i < opts.length; i++) {
                    if (opts[i].id === storedId) { curIdx = i; break }
                }
                var newIdx = (curIdx + direction + opts.length) % opts.length
                var newId = opts[newIdx].id
                setStoredValue(item.key, newId)
                appCore.save_setting(moduleId, item.key, newId)
                if (item.apply_slot) {
                    appCore.invoke_module_action(moduleId, item.apply_slot)
                }
            } else {
                opts = item.options || []
                if (opts.length === 0) return
                var curVal = storedValue(item.key) || opts[0]
                var ci = opts.indexOf(curVal)
                if (ci < 0) ci = 0
                var ni = (ci + direction + opts.length) % opts.length
                setStoredValue(item.key, opts[ni])
                appCore.save_setting(moduleId, item.key, opts[ni])
            }
            settingsList.forceLayout()
        }
    }

    // Forward dynamicOptionsReady from appCore into our local cache
    Connections {
        target: appCore
        function onDynamicOptionsReady(mid, key, items) {
            if (mid !== moduleSettingsRoot.moduleId) return
            var updated = Object.assign({}, moduleSettingsRoot.dynamicOptions)
            updated[key] = items
            moduleSettingsRoot.dynamicOptions = updated
            // Capability changes affect schema filtering — rebuild the model so
            // settings with requires_capability appear/disappear immediately.
            if (key === "_capabilities") {
                buildModel()
                // Gated settings were filtered out when Component.onCompleted
                // kicked the option slots, so a dynamic one that has just become
                // visible would otherwise show "---" and refuse to cycle. Option
                // slots only emit their own key, so this cannot loop.
                for (var i = 0; i < schemaItems.length; i++) {
                    var it = schemaItems[i]
                    if (it.requires_capability && it.options_source === "dynamic" && it.options_slot)
                        appCore.invoke_module_action(moduleSettingsRoot.moduleId, it.options_slot)
                }
            } else {
                settingsList.forceLayout()
            }
        }
        function onModuleAuthStateChanged(mid) {
            if (mid !== moduleSettingsRoot.moduleId) return
            buildModel()
            for (var i = 0; i < schemaItems.length; i++) {
                var item = schemaItems[i]
                if (item.options_source === "dynamic" && item.options_slot) {
                    appCore.invoke_module_action(moduleId, item.options_slot)
                }
            }
        }
    }

    Component.onCompleted: {
        loadSettings()
        // Kick off loading dynamic option lists for any dynamic settings
        for (var i = 0; i < schemaItems.length; i++) {
            var item = schemaItems[i]
            if (item.options_source === "dynamic" && item.options_slot) {
                appCore.invoke_module_action(moduleId, item.options_slot)
            }
        }
    }

    // Header
    AppBar {
        iconSource: "../../assets/images/settings.svg"
        title: "Settings"
        subtitle: moduleName
        anchors.top: parent.top
        anchors.left: parent.left
        anchors.topMargin: root.sh * 0.125 //60
        anchors.leftMargin: root.sw * 0.125 //80
    }

    ListView {
        id: settingsList
        model: schemaItems
        onCurrentIndexChanged: moduleSettingsRoot.actionStatus = ""
        anchors.top: parent.top
        anchors.left: parent.left
        anchors.topMargin: root.sh * 0.25 //120
        anchors.leftMargin: root.sw * 0.115625 //74
        width: root.sw * 0.76875 //492
        height: root.sh * 0.525 //252
        clip: true
        focus: true

        Keys.onUpPressed: {
            if (currentIndex > 0) currentIndex--
            else {
                currentIndex = schemaItems.length-1
            }
            settingsList.positionViewAtIndex(currentIndex, ListView.Contain)
        }
        Keys.onDownPressed: {
            if (currentIndex < count - 1) currentIndex++
            else currentIndex = 0
            settingsList.positionViewAtIndex(currentIndex, ListView.Contain)
        }

        Keys.onLeftPressed: {
            moduleSettingsRoot.cycleValue(currentIndex, -1)
        }
        Keys.onRightPressed: {
            moduleSettingsRoot.cycleValue(currentIndex, 1)
        }

        Keys.onReturnPressed: {
            var item = schemaItems[currentIndex]
            if (!item) return
            if (item.type === "toggle") {
                moduleSettingsRoot.cycleValue(currentIndex, 1)
            } else if (item.type === "submenu") {
                if (item.view) {
                    moduleSettingsRoot.navigateTo(item.view, {
                        moduleId: moduleSettingsRoot.moduleId,
                        settingLabel: item.label
                    }, { currentIndex: settingsList.currentIndex })
                }
            } else if (item.type === "multiselect_submenu") {
                moduleSettingsRoot.navigateTo("views/MultiSelectSettings.qml", {
                    moduleId: moduleSettingsRoot.moduleId,
                    settingKey: item.key,
                    settingLabel: item.label
                }, { currentIndex: settingsList.currentIndex })
            } else if (item.type === "action") {
                appCore.invoke_module_action(moduleSettingsRoot.moduleId, item.action_slot)
            } else if (item.type === "directory_browser") {
                var savedPath = storedValue(item.key) || ""
                moduleSettingsRoot.navigateTo("views/DirectoryBrowser.qml", {
                    moduleId: moduleSettingsRoot.moduleId,
                    settingKey: item.key,
                    currentPath: savedPath !== "" ? savedPath : appCore.homePath()
                }, { currentIndex: settingsList.currentIndex })
            }
        }

        Keys.onPressed: function(event) {
            if (event.key === Qt.Key_Escape || event.key === Qt.Key_Backspace || event.key === Qt.Key_Back) {
                moduleSettingsRoot.goBack()
                event.accepted = true
            }
        }

        delegate: Item {
            width: settingsList.width
            height: root.sh * 0.0583333 //28

            Rectangle {
                anchors.fill: parent
                color: settingsList.currentIndex === index ? root.accentColor : "transparent"

                // Label
                Text {
                    text: modelData.label || ""
                    color: settingsList.currentIndex === index ? root.surfaceColor : root.primaryColor
                    font.family: root.globalFont
                    font.capitalization: Font.AllUppercase
                    anchors.verticalCenter: parent.verticalCenter
                    x: 0
                    width: Math.max(root.sw * 0.15, parent.width - valueRow.width - root.sw * 0.0125)
                    elide: Text.ElideRight
                    topPadding: root.sh * 0.0041667 //2
                    leftPadding: root.sw * 0.009375 //6
                    rightPadding: root.sw * 0.009375 //6
                    bottomPadding: root.sh * 0.00625 //3
                    font.pixelSize: root.sh * 0.05 //24
                }

                // Right-side value/arrow
                Row {
                    id: valueRow
                    anchors.verticalCenter: parent.verticalCenter
                    anchors.right: parent.right
                    anchors.rightMargin: root.sw * 0.009375 //6
                    spacing: root.sw * 0.00625 //4

                    // Left arrow for cycled types
                    Text {
                        visible: modelData.type === "toggle" || modelData.type === "list_single"
                        text: "\u25C4"
                        color: settingsList.currentIndex === index ? root.surfaceColor : root.tertiaryColor
                        font.family: root.globalFont
                        anchors.verticalCenter: parent.verticalCenter
                        topPadding: root.sh * 0.0041667 //2
                        bottomPadding: root.sh * 0.00625 //3
                        font.pixelSize: root.sh * 0.0375 //18
                    }

                    // Current value text (cycled types + directory_browser) with marquee scroll
                    Item {
                        id: valueClip
                        visible: modelData.type === "toggle" || modelData.type === "list_single" || modelData.type === "directory_browser"
                        width: Math.min(valueText.implicitWidth, root.sw * 0.35)
                        height: parent.height
                        clip: true

                        Text {
                            id: valueText
                            text: moduleSettingsRoot.currentDisplayValue(modelData)
                            color: settingsList.currentIndex === index ? root.surfaceColor : root.primaryColor
                            font.family: root.globalFont
                            font.capitalization: Font.AllUppercase
                            anchors.verticalCenter: parent.verticalCenter
                            x: 0
                            topPadding: root.sh * 0.0041667 //2
                            leftPadding: root.sw * 0.009375 //6
                            rightPadding: root.sw * 0.009375 //6
                            bottomPadding: root.sh * 0.00625 //3
                            font.pixelSize: root.sh * 0.05 //24
                        }

                        SequentialAnimation {
                            running: settingsList.currentIndex === index && valueText.implicitWidth > valueClip.width
                            loops: Animation.Infinite
                            onRunningChanged: if (!running) valueText.x = 0

                            PauseAnimation { duration: 1500 }
                            NumberAnimation {
                                target: valueText
                                property: "x"
                                to: valueClip.width - valueText.implicitWidth
                                duration: Math.abs(to) * 20
                            }
                            PauseAnimation { duration: 2000 }
                            PropertyAction { target: valueText; property: "x"; value: 0 }
                        }
                    }

                    // Right arrow (always shown)
                    Text {
                        text: "\u25BA"
                        color: settingsList.currentIndex === index ? root.surfaceColor : root.tertiaryColor
                        font.family: root.globalFont
                        anchors.verticalCenter: parent.verticalCenter
                        topPadding: root.sh * 0.0041667 //2
                        bottomPadding: root.sh * 0.00625 //3
                        font.pixelSize: root.sh * 0.0375 //18
                    }
                }
            }
        }
    }

    // --- HELP TEXT --- (shown when a focused row has a description)
    Rectangle {
        id: rowHelpBackground
        property var currentRow: moduleSettingsRoot.schemaItems[settingsList.currentIndex]
        visible: moduleSettingsRoot.actionStatus !== ""
                 || !!(currentRow && currentRow.description)
        property color baseColor: root.primaryColor
        color: Qt.rgba(baseColor.r, baseColor.g, baseColor.b, 0.2)
        anchors.bottom: parent.bottom
        anchors.left: parent.left
        anchors.bottomMargin: root.sh * 0.1583333 //76
        anchors.leftMargin: root.sw * 0.125 //80
        width: root.sw * 0.75 //480
        height: root.sh * 0.0583333 //28
        clip: true
        Text {
            id: rowHelp
            text: moduleSettingsRoot.actionStatus !== ""
                  ? moduleSettingsRoot.actionStatus
                  : ((rowHelpBackground.currentRow && rowHelpBackground.currentRow.description) || "")
            color: root.primaryColor
            font.family: root.globalFont
            font.pixelSize: root.sh * 0.0291667 //14
            wrapMode: Text.WordWrap
            anchors.fill: parent
            anchors.margins: root.sw * 0.0125 //6
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
        }
    }

    // --- FOOTER ---
    Text {
        id: footer
        text: root.hints.back + ":BACK " + root.hints.navigate + ":NAVIGATE " + root.hints.change + ":CHANGE " + root.hints.select + ":SELECT"
        color: root.tertiaryColor
        font.family: root.globalFont
        anchors.bottom: parent.bottom
        anchors.left: parent.left
        anchors.bottomMargin: root.sh * 0.1041667 //50
        anchors.leftMargin: root.sw * 0.125 //80
        font.pixelSize: root.sh * 0.0333333 //16
    }
}
