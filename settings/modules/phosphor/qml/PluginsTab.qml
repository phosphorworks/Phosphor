// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Dialogs
import Phosphor.Design
import Phosphor.Style as Style
import org.phosphor.compositor.controlmodule

// The tab "Plugins" of the page Compatibility
Column {
    id: root

    required property QtObject domain
    readonly property var _plugins: domain?.plugins ?? []
    readonly property var _paths: domain?.paths ?? []
    readonly property bool _isEnabled: domain?.enabled ?? true

    spacing: Metrics.gapSection
    onVisibleChanged: {
        if (!visible && folderDialog.visible)
            folderDialog.reject();
    }

    ExtensionPage {
        id: place

        tab: root
    }

    FolderDialog {
        id: folderDialog

        title: PhosphorI18n.i18n("Add folder")
        onAccepted: {
            place.holdContentHeight();
            root.domain.addFolder(selectedFolder);
        }
    }

    HistoryHold {
        item: root
        active: folderDialog.visible
    }

    SettingSection {
        id: plugins

        objectName: "sectionPlugins"
        width: parent.width
        text: PhosphorI18n.i18n("Plugins")
        active: root._isEnabled
        Component.onCompleted: place.registerSearchAnchor("pluginsEnabled", plugins)

        trailing: Style.Switch {
            id: enabledSwitch

            objectName: "pluginsEnabledControl"
            checked: root._isEnabled
            Accessible.name: plugins.text
            onToggled: {
                root.domain.enabled = checked;
                checked = Qt.binding(() => root._isEnabled);
            }
        }

        SettingGroup {
            id: list

            width: parent.width
            Component.onCompleted: place.registerSearchAnchor("pluginsDisabled", list)

            Repeater {
                model: RowPlaces {
                    rows: root._plugins.length
                }

                SettingRow {
                    id: plugin

                    required property int index
                    readonly property string pluginId: root._plugins[index]?.id ?? ""
                    readonly property bool isOn: !(root.domain?.disabled.includes(pluginId) ?? false)

                    objectName: "plugin" + index
                    text: root._plugins[index]?.name ?? ""

                    Style.Switch {
                        objectName: "pluginControl" + plugin.index
                        checked: plugin.isOn
                        Accessible.name: plugin.text
                        onToggled: {
                            root.domain.setPluginDisabled(plugin.pluginId, !checked);
                            checked = Qt.binding(() => plugin.isOn);
                        }
                    }
                }
            }

            ExpandRow {
                objectName: "pluginLimits"
                text: PhosphorI18n.i18n("Plugin limits")

                SliderRow {
                    page: place
                    anchor: "pluginTimeout"
                    text: PhosphorI18n.i18n("Time limit")
                    from: root.domain?.minTimeoutMs ?? 10
                    to: root.domain?.maxTimeoutMs ?? 5000
                    stepSize: 10
                    suffix: PhosphorI18n.i18nc("unit, milliseconds", "ms")
                    value: root.domain?.timeoutMs ?? 100
                    modified: value !== (root.domain?.defaults.timeoutMs ?? value)
                    onReset: root.domain.timeoutMs = root.domain.defaults.timeoutMs
                    onEdited: time => root.domain.timeoutMs = time
                }

                SliderRow {
                    page: place
                    anchor: "pluginMemoryCap"
                    text: PhosphorI18n.i18n("Memory limit")
                    from: root.domain?.minMemoryCapMiB ?? 1
                    to: root.domain?.maxMemoryCapMiB ?? 256
                    suffix: PhosphorI18n.i18nc("unit, mebibytes", "MiB")
                    value: root.domain?.memoryCapMiB ?? 16
                    modified: value !== (root.domain?.defaults.memoryCapMiB ?? value)
                    onReset: root.domain.memoryCapMiB = root.domain.defaults.memoryCapMiB
                    onEdited: memory => root.domain.memoryCapMiB = memory
                }
            }
        }

        Repeater {
            model: root._plugins.filter(plugin => plugin.error !== "")

            InlineMessage {
                required property var modelData

                objectName: "pluginError"
                width: parent?.width ?? 0
                kind: "error"
                text: PhosphorI18n.i18nc("a plugin and its error", "%1: %2", modelData.name, modelData.error)
            }
        }
    }

    SettingSection {
        id: folders

        width: parent.width
        text: PhosphorI18n.i18n("Folders")
        Component.onCompleted: place.registerSearchAnchor("pluginPaths", folders)

        trailing: Style.Button {
            objectName: "pluginsReload"
            text: PhosphorI18n.i18n("Reload plugins")
            enabled: root.domain?.ipcConnected ?? false
            onClicked: root.domain.reloadPlugins()
        }

        SettingGroup {
            width: parent.width

            Repeater {
                model: RowPlaces {
                    rows: root._paths.length
                }
                // The rows after a removed one move up, and the last row goes.
                onItemRemoved: (index, item) => {
                    if (root && item?.removeButton.activeFocus)
                        Qt.callLater(() => addButton.forceActiveFocus(Qt.TabFocusReason));
                }

                SettingRow {
                    id: folder

                    required property int index
                    readonly property alias removeButton: removeButton

                    objectName: "pluginFolder" + index
                    text: root._paths[index] ?? ""

                    IconButton {
                        id: removeButton

                        objectName: "pluginFolderRemove" + folder.index
                        iconName: "close"
                        text: PhosphorI18n.i18n("Remove %1", folder.text)
                        onClicked: {
                            place.holdContentHeight();
                            root.domain.removeSearchPath(folder.index);
                        }
                    }
                }
            }

            SettingRow {
                id: addRow

                text: PhosphorI18n.i18n("Add folder")

                Style.Button {
                    id: addButton

                    objectName: "pluginFolderAdd"
                    text: PhosphorI18n.i18n("Add")
                    Accessible.name: addRow.text
                    onClicked: folderDialog.open()
                }
            }
        }
    }
}
