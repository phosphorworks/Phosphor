// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Controls as QQC2
import QtQuick.Layouts
import org.phosphor.control
import org.phosphor.compositor.controlmodule

SettingsFlickable {
    id: root

    required property QtObject controller
    required property ApplicationController settingsApp

    readonly property int gap: 8

    // Moves a name and keeps the focus on it, so that the next press moves it again.
    function moveName(index: int, step: int): void {
        if (!controller.move(index, index + step))
            return;
        const row = nameRows.itemAt(index + step);
        const button = step < 0 ? row.upButton : row.downButton;
        (button.enabled ? button : step < 0 ? row.downButton : row.upButton).forceActiveFocus();
    }

    clip: true
    naturalContentHeight: column.implicitHeight

    ColumnLayout {
        id: column

        width: parent.width
        spacing: root.gap

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Workspaces")

            contentItem: ColumnLayout {
                spacing: root.gap / 2

                SettingsRow {
                    title: PhosphorI18n.i18n("Make a workspace when the last one has a window")
                    description: PhosphorI18n.i18n("An empty workspace goes away when you leave it.")
                    searchAnchor: "dynamicWorkspaces"

                    SettingsSwitch {
                        checked: root.controller.dynamic
                        accessibleName: PhosphorI18n.i18n("Make a workspace when the last one has a window")
                        onToggled: newValue => root.controller.dynamic = newValue
                    }
                }

                SettingsRow {
                    visible: !root.controller.dynamic
                    title: PhosphorI18n.i18n("Number of workspaces")
                    searchAnchor: "workspaceCount"

                    SettingsSpinBox {
                        id: countSpin

                        from: 1
                        to: root.controller.maxCount
                        unitText: ""
                        accessibleName: PhosphorI18n.i18n("Number of workspaces")
                        onValueModified: newValue => root.controller.count = newValue

                        Binding on value {
                            value: root.controller.count
                            when: !countSpin.editing
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Each screen has its own workspaces")
                    searchAnchor: "workspacesPerScreen"

                    SettingsSwitch {
                        checked: root.controller.perOutput
                        accessibleName: PhosphorI18n.i18n("Each screen has its own workspaces")
                        onToggled: newValue => root.controller.perOutput = newValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("After the last workspace")
                    searchAnchor: "workspaceWrap"

                    SettingsButtonGroup {
                        model: [PhosphorI18n.i18n("Stop"), PhosphorI18n.i18n("Go to the first")]
                        currentIndex: root.controller.wrap ? 1 : 0
                        Accessible.name: PhosphorI18n.i18n("After the last workspace")
                        onIndexChanged: index => root.controller.wrap = index === 1
                    }
                }
            }
        }

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Named workspaces")
            searchAnchor: "namedWorkspaces"

            contentItem: ColumnLayout {
                spacing: root.gap / 2

                SettingsRow {
                    visible: root.controller.names.length === 0
                    title: PhosphorI18n.i18n("No workspace has a name")
                    description: PhosphorI18n.i18n("A workspace with a name stays when it is empty.")
                }

                // The model is the count, so an edit or a move keeps the rows and the focus.
                Repeater {
                    id: nameRows

                    model: root.controller.names.length

                    delegate: RowLayout {
                        id: entry

                        required property int index
                        readonly property string name: root.controller.names[index] ?? ""
                        property alias upButton: upButton
                        property alias downButton: downButton

                        Layout.fillWidth: true
                        Layout.leftMargin: root.gap
                        Layout.rightMargin: root.gap
                        spacing: root.gap

                        QQC2.TextField {
                            id: nameField

                            Layout.fillWidth: true
                            Accessible.name: PhosphorI18n.i18n("Name of workspace %1", entry.index + 1)
                            onEditingFinished: {
                                if (!root.controller.renameAt(entry.index, text)) {
                                    text = entry.name;
                                }
                            }

                            Binding on text {
                                value: entry.name
                                when: !nameField.activeFocus
                                restoreMode: Binding.RestoreNone
                            }
                        }

                        QQC2.Button {
                            id: upButton

                            icon.name: "go-up"
                            enabled: entry.index > 0
                            Accessible.name: PhosphorI18n.i18n("Move %1 up", entry.name)
                            QQC2.ToolTip.visible: hovered
                            QQC2.ToolTip.text: Accessible.name
                            onClicked: root.moveName(entry.index, -1)
                        }

                        QQC2.Button {
                            id: downButton

                            icon.name: "go-down"
                            enabled: entry.index < root.controller.names.length - 1
                            Accessible.name: PhosphorI18n.i18n("Move %1 down", entry.name)
                            QQC2.ToolTip.visible: hovered
                            QQC2.ToolTip.text: Accessible.name
                            onClicked: root.moveName(entry.index, 1)
                        }

                        QQC2.Button {
                            icon.name: "list-remove"
                            Accessible.name: PhosphorI18n.i18n("Remove %1", entry.name)
                            QQC2.ToolTip.visible: hovered
                            QQC2.ToolTip.text: Accessible.name
                            onClicked: {
                                root.holdContentHeight();
                                root.controller.removeAt(entry.index);
                            }
                        }
                    }
                }

                RowLayout {
                    Layout.fillWidth: true
                    Layout.leftMargin: root.gap
                    Layout.rightMargin: root.gap
                    spacing: root.gap

                    QQC2.TextField {
                        id: newName

                        Layout.fillWidth: true
                        Accessible.name: PhosphorI18n.i18n("Name of the new workspace")
                        placeholderText: PhosphorI18n.i18n("Name")
                        onAccepted: addButton.clicked()
                    }

                    QQC2.Button {
                        id: addButton

                        text: PhosphorI18n.i18n("Add a workspace")
                        icon.name: "list-add"
                        enabled: newName.text.trim().length > 0
                        onClicked: {
                            root.holdContentHeight();
                            if (root.controller.addName(newName.text)) {
                                newName.text = "";
                            }
                        }
                    }
                }
            }
        }
    }
}
