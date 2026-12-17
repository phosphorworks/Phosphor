// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Controls as QQC2
import QtQuick.Layouts
import org.kde.kirigami as Kirigami
import org.phosphor.control
import org.phosphor.compositor.controlmodule

SettingsFlickable {
    id: root

    required property QtObject controller
    required property ApplicationController settingsApp

    clip: true
    contentHeight: column.implicitHeight

    ColumnLayout {
        id: column

        width: parent.width
        spacing: Kirigami.Units.largeSpacing

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Luau plugin host")

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                SettingsRow {
                    title: PhosphorI18n.i18n("Enable Luau plugins")
                    description: PhosphorI18n.i18n("Load sandboxed Luau compositor plugins from the configured search paths.")
                    searchAnchor: "pluginsEnabled"

                    SettingsSwitch {
                        checked: root.controller.enabled
                        accessibleName: PhosphorI18n.i18n("Enable Luau plugins")
                        onToggled: newValue => root.controller.enabled = newValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Watchdog timeout")
                    description: PhosphorI18n.i18n("Maximum execution time per plugin callback before termination.")
                    searchAnchor: "pluginTimeout"

                    SettingsSpinBox {
                        id: timeoutSpin

                        from: root.controller.minTimeoutMs
                        to: root.controller.maxTimeoutMs
                        stepSize: 10
                        editable: true
                        unitText: PhosphorI18n.i18nc("milliseconds unit suffix", "ms")
                        accessibleName: PhosphorI18n.i18n("Watchdog timeout")
                        onValueModified: newValue => root.controller.timeoutMs = newValue

                        Binding on value {
                            value: root.controller.timeoutMs
                            when: !timeoutSpin.editing
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Memory limit")
                    description: PhosphorI18n.i18n("Per-plugin Luau heap cap in MiB.")
                    searchAnchor: "pluginMemoryCap"

                    SettingsSpinBox {
                        id: memorySpin

                        from: root.controller.minMemoryCapMiB
                        to: root.controller.maxMemoryCapMiB
                        stepSize: 4
                        editable: true
                        unitText: PhosphorI18n.i18nc("mebibytes unit suffix", "MiB")
                        accessibleName: PhosphorI18n.i18n("Memory limit")
                        onValueModified: newValue => root.controller.memoryCapMiB = newValue

                        Binding on value {
                            value: root.controller.memoryCapMiB
                            when: !memorySpin.editing
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }
            }
        }

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Search paths")
            searchAnchor: "pluginPaths"

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                RowLayout {
                    Layout.fillWidth: true
                    Layout.leftMargin: Kirigami.Units.largeSpacing
                    Layout.rightMargin: Kirigami.Units.largeSpacing
                    spacing: Kirigami.Units.smallSpacing

                    QQC2.TextField {
                        id: pathField

                        Layout.fillWidth: true
                        Accessible.name: PhosphorI18n.i18n("Additional plugin directory")
                        placeholderText: PhosphorI18n.i18n("/path/to/phosphor/plugins")
                    }

                    QQC2.Button {
                        text: PhosphorI18n.i18n("Add")
                        icon.name: "list-add"
                        enabled: pathField.text.trim().length > 0
                        onClicked: {
                            if (root.controller.addSearchPath(pathField.text)) {
                                pathField.text = "";
                            }
                        }
                    }
                }

                SettingsRow {
                    visible: root.controller.paths.length === 0
                    title: PhosphorI18n.i18n("Default directory only")
                    description: PhosphorI18n.i18n("Phosphor always searches $XDG_CONFIG_HOME/phosphor/plugins first.")
                }

                Repeater {
                    model: root.controller.paths

                    delegate: SettingsRow {
                        required property int index
                        required property string modelData

                        title: modelData
                        description: PhosphorI18n.i18n("Additional Luau plugin directory")

                        QQC2.Button {
                            text: PhosphorI18n.i18n("Remove")
                            icon.name: "list-remove"
                            Accessible.name: PhosphorI18n.i18n("Remove plugin search path %1", modelData)
                            onClicked: root.controller.removeSearchPath(index)
                        }
                    }
                }
            }
        }

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Disabled plugins and live status")
            searchAnchor: "pluginsDisabled"

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                RowLayout {
                    Layout.fillWidth: true
                    Layout.leftMargin: Kirigami.Units.largeSpacing
                    Layout.rightMargin: Kirigami.Units.largeSpacing
                    spacing: Kirigami.Units.smallSpacing

                    QQC2.TextField {
                        id: disableIdField

                        Layout.fillWidth: true
                        Accessible.name: PhosphorI18n.i18n("Plugin identifier to disable")
                        placeholderText: PhosphorI18n.i18n("plugin-id")
                    }

                    QQC2.Button {
                        text: PhosphorI18n.i18n("Disable")
                        icon.name: "list-add"
                        enabled: disableIdField.text.trim().length > 0
                        onClicked: {
                            if (root.controller.addDisabledPlugin(disableIdField.text)) {
                                disableIdField.text = "";
                            }
                        }
                    }

                    QQC2.Button {
                        text: PhosphorI18n.i18n("Reload plugins")
                        icon.name: "view-refresh"
                        enabled: root.controller.ipcConnected
                        onClicked: root.controller.reloadPlugins()
                    }
                }

                Repeater {
                    model: root.controller.livePlugins

                    delegate: SettingsRow {
                        required property var modelData

                        readonly property string pluginId: modelData.id !== undefined ? String(modelData.id) : ""
                        readonly property string pluginName: modelData.name !== undefined && String(modelData.name).length > 0 ? String(modelData.name) : pluginId
                        readonly property string pluginError: modelData.lastError !== undefined ? String(modelData.lastError) : ""
                        readonly property bool pluginDisabledInConfig: root.controller.disabled.indexOf(pluginId) >= 0

                        title: pluginName
                        description: pluginError.length > 0 ? PhosphorI18n.i18n("%1 (error: %2)", pluginId, pluginError) : pluginId

                        SettingsSwitch {
                            checked: !pluginDisabledInConfig
                            accessibleName: PhosphorI18n.i18n("Enable plugin %1", pluginName)
                            onToggled: newValue => root.controller.setPluginDisabled(pluginId, !newValue)
                        }
                    }
                }

                Repeater {
                    model: root.controller.disabled

                    delegate: SettingsRow {
                        required property string modelData

                        readonly property bool shownInLiveList: {
                            const live = root.controller.livePlugins;
                            for (let i = 0; i < live.length; ++i) {
                                if (live[i].id !== undefined && String(live[i].id) === modelData) {
                                    return true;
                                }
                            }
                            return false;
                        }

                        visible: !shownInLiveList
                        title: modelData
                        description: PhosphorI18n.i18n("Disabled in configuration")

                        QQC2.Button {
                            text: PhosphorI18n.i18n("Re-enable")
                            icon.name: "list-remove"
                            Accessible.name: PhosphorI18n.i18n("Re-enable plugin %1", modelData)
                            onClicked: root.controller.removeDisabledPlugin(modelData)
                        }
                    }
                }
            }
        }
    }
}
