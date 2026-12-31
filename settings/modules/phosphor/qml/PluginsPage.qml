// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import Phosphor.Design
import Phosphor.Settings
import Phosphor.Style as Style
import org.phosphor.control as PhosphorControl
import org.phosphor.compositor.controlmodule

SettingsFlickable {
    id: root

    required property QtObject controller
    required property PhosphorControl.ApplicationController settingsApp

    property string _pathDraft: ""
    property string _disableDraft: ""

    function _syncSpinEditor(spin: Style.SpinBox): void {
        const editor = spin.contentItem as TextInput;
        if (!editor)
            return;
        const expected = spin.textFromValue(spin.value, spin.locale);
        if (editor.text !== expected)
            editor.text = expected;
        editor.text = Qt.binding(() => spin.displayText);
    }

    function _resyncField(field: Style.TextField, value: string): void {
        if (!field._editing && field.activeFocus)
            field.text = value;
    }

    function _submitSearchPath(): void {
        if (root.controller.addSearchPath(root._pathDraft)) {
            root._pathDraft = "";
            pathField.text = "";
        }
    }

    function _submitDisabledPlugin(): void {
        if (root.controller.addDisabledPlugin(root._disableDraft)) {
            root._disableDraft = "";
            disableIdField.text = "";
        }
    }

    pageMargin: 0
    contentWidth: width
    naturalContentHeight: pageColumn.implicitHeight + Metrics.space16

    Connections {
        target: root.controller

        function onValuesChanged(): void {
            root._syncSpinEditor(timeoutSpin);
            root._syncSpinEditor(memorySpin);
            root._resyncField(pathField, root._pathDraft);
            root._resyncField(disableIdField, root._disableDraft);
        }

        function onDiscardResult(ok: bool): void {
            if (!ok)
                return;
            root._pathDraft = "";
            root._disableDraft = "";
            root._syncSpinEditor(timeoutSpin);
            root._syncSpinEditor(memorySpin);
            root._resyncField(pathField, root._pathDraft);
            root._resyncField(disableIdField, root._disableDraft);
        }
    }

    Column {
        id: pageColumn

        objectName: "pageColumn"
        x: root.centeredContentX
        width: root.centeredContentWidth
        spacing: Metrics.gapSection

        SettingSection {
            id: pluginHostSection

            objectName: "sectionPluginHost"
            text: PhosphorI18n.i18n("Luau plugin host")

            SettingGroup {
                width: parent.width

                SettingRow {
                    id: pluginsEnabledRow

                    objectName: "rowPluginsEnabled"
                    text: PhosphorI18n.i18n("Enable Luau plugins")
                    modified: !root.controller.enabled
                    onReset: root.controller.enabled = true

                    Component.onCompleted: root.registerSearchAnchor("pluginsEnabled", pluginsEnabledRow)
                    Component.onDestruction: root.unregisterSearchAnchor("pluginsEnabled", pluginsEnabledRow)

                    Style.Switch {
                        id: pluginsEnabledSwitch

                        objectName: "pluginsEnabledSwitch"
                        Accessible.name: pluginsEnabledRow.text
                        onToggled: root.controller.enabled = checked

                        Binding {
                            target: pluginsEnabledSwitch
                            property: "checked"
                            value: root.controller.enabled
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: pluginTimeoutRow

                    objectName: "rowPluginTimeout"
                    text: PhosphorI18n.i18n("Watchdog timeout")
                    modified: root.controller.timeoutMs !== 100
                    onReset: {
                        root.controller.timeoutMs = 100;
                        root._syncSpinEditor(timeoutSpin);
                    }

                    Component.onCompleted: root.registerSearchAnchor("pluginTimeout", pluginTimeoutRow)
                    Component.onDestruction: root.unregisterSearchAnchor("pluginTimeout", pluginTimeoutRow)

                    Style.SpinBox {
                        id: timeoutSpin

                        objectName: "pluginTimeoutSpin"
                        from: root.controller.minTimeoutMs
                        to: root.controller.maxTimeoutMs
                        stepSize: 10
                        editable: true
                        suffix: PhosphorI18n.i18nc("milliseconds unit suffix", "ms")
                        Accessible.name: pluginTimeoutRow.text
                        onValueModified: root.controller.timeoutMs = value

                        Binding {
                            target: timeoutSpin
                            property: "value"
                            value: root.controller.timeoutMs
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: pluginMemoryCapRow

                    objectName: "rowPluginMemoryCap"
                    text: PhosphorI18n.i18n("Memory limit")
                    modified: root.controller.memoryCapMiB !== 16
                    onReset: {
                        root.controller.memoryCapMiB = 16;
                        root._syncSpinEditor(memorySpin);
                    }

                    Component.onCompleted: root.registerSearchAnchor("pluginMemoryCap", pluginMemoryCapRow)
                    Component.onDestruction: root.unregisterSearchAnchor("pluginMemoryCap", pluginMemoryCapRow)

                    Style.SpinBox {
                        id: memorySpin

                        objectName: "pluginMemorySpin"
                        from: root.controller.minMemoryCapMiB
                        to: root.controller.maxMemoryCapMiB
                        stepSize: 4
                        editable: true
                        suffix: PhosphorI18n.i18nc("mebibytes unit suffix", "MiB")
                        Accessible.name: pluginMemoryCapRow.text
                        onValueModified: root.controller.memoryCapMiB = value

                        Binding {
                            target: memorySpin
                            property: "value"
                            value: root.controller.memoryCapMiB
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }
            }
        }

        SettingSection {
            id: searchPathsSection

            objectName: "sectionPluginPaths"
            text: PhosphorI18n.i18n("Search paths")

            Component.onCompleted: root.registerSearchAnchor("pluginPaths", searchPathsSection)
            Component.onDestruction: root.unregisterSearchAnchor("pluginPaths", searchPathsSection)

            SettingGroup {
                width: parent.width

                Item {
                    width: parent.width
                    implicitHeight: Math.max(Metrics.rowHeight, pathAddRow.implicitHeight + 2 * Metrics.space8)

                    RowLayout {
                        id: pathAddRow

                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: Metrics.gap

                        Style.TextField {
                            id: pathField

                            property bool _editing: false

                            objectName: "pluginPathField"
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            Layout.preferredHeight: Metrics.controlHeight
                            font.family: Metrics.fontMono
                            font.pixelSize: Metrics.textBody
                            Accessible.name: PhosphorI18n.i18n("Additional plugin directory")
                            placeholderText: PhosphorI18n.i18n("/path/to/phosphor/plugins")
                            onTextEdited: {
                                pathField._editing = true;
                                root._pathDraft = text;
                                pathField._editing = false;
                            }
                            onAccepted: root._submitSearchPath()

                            Binding {
                                target: pathField
                                property: "text"
                                value: root._pathDraft
                                when: !pathField.activeFocus
                                restoreMode: Binding.RestoreNone
                            }
                        }

                        Style.Button {
                            id: addPathButton

                            objectName: "addPluginPathButton"
                            text: PhosphorI18n.i18n("Add")
                            icon.name: "plus"
                            enabled: root._pathDraft.trim().length > 0
                            onClicked: root._submitSearchPath()
                        }
                    }
                }

                Item {
                    objectName: "defaultPathsNote"
                    visible: root.controller.paths.length === 0
                    width: parent.width
                    implicitHeight: Math.max(Metrics.rowHeight, defaultPathsText.implicitHeight + 2 * Metrics.space12)

                    Rectangle {
                        width: parent.width
                        height: Metrics.lineWidth
                        color: Theme.line
                    }

                    Text {
                        id: defaultPathsText

                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        text: PhosphorI18n.i18n("Default directory only. Phosphor always searches $XDG_CONFIG_HOME/phosphor/plugins first.")
                        textFormat: Text.PlainText
                        wrapMode: Text.Wrap
                        color: Theme.muted
                        font.family: Metrics.fontUi
                        font.pixelSize: Metrics.textBody
                        font.weight: Metrics.weightBody
                    }
                }

                Repeater {
                    model: root.controller.paths

                    delegate: SettingRow {
                        id: pathRow

                        required property int index
                        required property string modelData

                        objectName: "pluginPathRow"
                        text: pathRow.modelData

                        Style.Button {
                            objectName: "removePluginPathButton"
                            text: PhosphorI18n.i18n("Remove")
                            icon.name: "minus"
                            Accessible.name: PhosphorI18n.i18n("Remove plugin search path %1", pathRow.modelData)
                            onClicked: root.controller.removeSearchPath(pathRow.index)
                        }
                    }
                }
            }
        }

        SettingSection {
            id: disabledPluginsSection

            objectName: "sectionPluginsDisabled"
            text: PhosphorI18n.i18n("Disabled plugins and live status")

            trailing: Style.Button {
                id: reloadPluginsButton

                objectName: "reloadPluginsButton"
                text: PhosphorI18n.i18n("Reload plugins")
                icon.name: "restart"
                enabled: root.controller.ipcConnected
                onClicked: root.controller.reloadPlugins()
            }

            Component.onCompleted: root.registerSearchAnchor("pluginsDisabled", disabledPluginsSection)
            Component.onDestruction: root.unregisterSearchAnchor("pluginsDisabled", disabledPluginsSection)

            SettingGroup {
                width: parent.width

                Item {
                    width: parent.width
                    implicitHeight: Math.max(Metrics.rowHeight, disableAddRow.implicitHeight + 2 * Metrics.space8)

                    RowLayout {
                        id: disableAddRow

                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: Metrics.gap

                        Style.TextField {
                            id: disableIdField

                            property bool _editing: false

                            objectName: "disablePluginIdField"
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            Layout.preferredHeight: Metrics.controlHeight
                            font.family: Metrics.fontMono
                            font.pixelSize: Metrics.textBody
                            Accessible.name: PhosphorI18n.i18n("Plugin identifier to disable")
                            placeholderText: PhosphorI18n.i18n("plugin-id")
                            onTextEdited: {
                                disableIdField._editing = true;
                                root._disableDraft = text;
                                disableIdField._editing = false;
                            }
                            onAccepted: root._submitDisabledPlugin()

                            Binding {
                                target: disableIdField
                                property: "text"
                                value: root._disableDraft
                                when: !disableIdField.activeFocus
                                restoreMode: Binding.RestoreNone
                            }
                        }

                        Style.Button {
                            id: disablePluginButton

                            objectName: "disablePluginButton"
                            text: PhosphorI18n.i18n("Disable")
                            icon.name: "plus"
                            enabled: root._disableDraft.trim().length > 0
                            onClicked: root._submitDisabledPlugin()
                        }
                    }
                }

                Repeater {
                    model: root.controller.livePlugins

                    delegate: Item {
                        id: livePluginRow

                        required property var modelData

                        readonly property string pluginId: modelData.id !== undefined ? String(modelData.id) : ""
                        readonly property string pluginName: modelData.name !== undefined && String(modelData.name).length > 0 ? String(modelData.name) : pluginId
                        readonly property string pluginError: modelData.lastError !== undefined ? String(modelData.lastError) : ""
                        readonly property bool pluginDisabledInConfig: root.controller.disabled.indexOf(pluginId) >= 0

                        objectName: "livePluginRow"
                        width: parent.width
                        implicitHeight: Math.max(Metrics.rowHeight, livePluginTextCol.implicitHeight + 2 * Metrics.space10)

                        Rectangle {
                            width: parent.width
                            height: Metrics.lineWidth
                            color: Theme.line
                        }

                        Column {
                            id: livePluginTextCol

                            anchors.left: parent.left
                            anchors.right: livePluginSwitch.left
                            anchors.rightMargin: Metrics.space16
                            anchors.verticalCenter: parent.verticalCenter
                            spacing: Metrics.space2

                            Text {
                                width: parent.width
                                text: livePluginRow.pluginName
                                textFormat: Text.PlainText
                                elide: Text.ElideRight
                                color: Theme.text
                                font.family: Metrics.fontUi
                                font.pixelSize: Metrics.textBody
                                font.weight: Metrics.weightBody
                            }

                            Text {
                                width: parent.width
                                text: livePluginRow.pluginError.length > 0 ? PhosphorI18n.i18n("%1 (error: %2)", livePluginRow.pluginId, livePluginRow.pluginError) : livePluginRow.pluginId
                                textFormat: Text.PlainText
                                wrapMode: Text.Wrap
                                color: livePluginRow.pluginError.length > 0 ? Theme.danger : Theme.muted
                                font.family: Metrics.fontMono
                                font.pixelSize: Metrics.textLabel
                                font.weight: Metrics.weightBody
                            }
                        }

                        Style.Switch {
                            id: livePluginSwitch

                            objectName: "livePluginSwitch"
                            anchors.right: parent.right
                            anchors.verticalCenter: parent.verticalCenter
                            Accessible.name: PhosphorI18n.i18n("Enable plugin %1", livePluginRow.pluginName)
                            onToggled: root.controller.setPluginDisabled(livePluginRow.pluginId, !checked)

                            Binding {
                                target: livePluginSwitch
                                property: "checked"
                                value: !livePluginRow.pluginDisabledInConfig
                                restoreMode: Binding.RestoreNone
                            }
                        }
                    }
                }

                Repeater {
                    model: root.controller.disabled

                    delegate: SettingRow {
                        id: disabledPluginRow

                        required property string modelData

                        readonly property bool shownInLiveList: {
                            const live = root.controller.livePlugins;
                            for (let i = 0; i < live.length; ++i) {
                                if (live[i].id !== undefined && String(live[i].id) === disabledPluginRow.modelData)
                                    return true;
                            }
                            return false;
                        }

                        objectName: "disabledPluginRow"
                        visible: !disabledPluginRow.shownInLiveList
                        text: disabledPluginRow.modelData

                        Style.Button {
                            objectName: "reenablePluginButton"
                            text: PhosphorI18n.i18n("Re-enable")
                            icon.name: "minus"
                            Accessible.name: PhosphorI18n.i18n("Re-enable plugin %1", disabledPluginRow.modelData)
                            onClicked: root.controller.removeDisabledPlugin(disabledPluginRow.modelData)
                        }
                    }
                }
            }
        }
    }
}
