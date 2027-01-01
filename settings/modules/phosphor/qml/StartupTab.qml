// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import Phosphor.Design
import Phosphor.Settings
import Phosphor.Style as Style
import org.phosphor.compositor.controlmodule

// The apps and the commands that start with the session.
Column {
    id: root

    required property SettingsFlickable page
    required property QtObject startup
    readonly property int _count: startup.commandCount
    property bool _adding: false

    function _open(): void {
        _adding = true;
        field.forceActiveFocus(Qt.TabFocusReason);
    }

    function _add(): void {
        if (field.text.trim() === "") {
            _close();
            return;
        }
        page.holdContentHeight();
        if (!startup.addCommand(field.text)) {
            field.errorText = PhosphorI18n.i18n("Enter a command");
            field.forceActiveFocus(Qt.TabFocusReason);
            return;
        }
        _close();
    }

    function _close(): void {
        _adding = false;
        field.clear();
        field.errorText = "";
        _focusAdd();
    }

    function _focusAdd(): void {
        (_count > 0 ? addButton : firstButton).forceActiveFocus(Qt.TabFocusReason);
    }

    spacing: Metrics.gapSection

    SettingSection {
        width: parent.width
        text: PhosphorI18n.i18n("Apps")

        SettingGroup {
            width: parent.width

            SwitchRow {
                page: root.page
                anchor: "xdgAutostart"
                text: PhosphorI18n.i18n("Autostart apps")
                value: root.startup.xdgAutostart
                modified: !value
                onReset: root.startup.xdgAutostart = true
                onEdited: starts => root.startup.xdgAutostart = starts
            }
        }
    }

    SettingSection {
        id: commands

        width: parent.width
        text: PhosphorI18n.i18n("Commands")
        Component.onCompleted: root.page.registerSearchAnchor("startupCommands", commands)

        EmptyState {
            objectName: "startupNoCommands"
            width: parent.width
            visible: root._count === 0 && !root._adding
            iconName: "commands"
            text: PhosphorI18n.i18n("No commands")

            Style.Button {
                id: firstButton

                objectName: "startupAddFirstCommand"
                text: PhosphorI18n.i18n("Add")
                Accessible.name: PhosphorI18n.i18n("Add command")
                onClicked: root._open()
            }
        }

        SettingGroup {
            width: parent.width
            visible: root._count > 0 || root._adding

            Repeater {
                id: rows

                model: RowPlaces {
                    rows: root._count
                }
                // The rows after a removed one move up, and the last row goes.
                onItemRemoved: (index, item) => {
                    if (root && item?.removeButton.activeFocus)
                        Qt.callLater(root._focusAdd);
                }

                SettingRow {
                    id: row

                    required property int index
                    readonly property var entry: root.startup.commands[index]
                    readonly property alias removeButton: removeButton

                    objectName: "startupCommand" + index
                    text: entry?.command ?? ""

                    Row {
                        spacing: Metrics.gap

                        ValueList {
                            objectName: "startupCommandRuns" + row.index
                            options: [
                                {
                                    "value": false,
                                    "text": PhosphorI18n.i18nc("when a command runs", "Once")
                                },
                                {
                                    "value": true,
                                    "text": PhosphorI18n.i18nc("when a command runs", "On every reload")
                                }
                            ]
                            value: row.entry?.everyReload ?? false
                            Accessible.name: row.text
                            onPicked: everyReload => root.startup.setEveryReload(row.index, everyReload)
                        }

                        Style.Button {
                            id: removeButton

                            objectName: "startupCommandRemove" + row.index
                            text: PhosphorI18n.i18n("Remove")
                            Accessible.name: PhosphorI18n.i18n("Remove %1", row.text)
                            onClicked: {
                                root.page.holdContentHeight();
                                root.startup.removeCommand(row.index);
                            }
                        }
                    }
                }
            }

            SettingRow {
                id: last

                text: PhosphorI18n.i18n("Add command")

                Row {
                    spacing: Metrics.space8

                    Style.TextField {
                        id: field

                        objectName: "startupCommandField"
                        anchors.verticalCenter: parent.verticalCenter
                        // The label keeps some room in a narrow window.
                        width: Math.max(80, Math.min(320, last.width - 120 - cancelButton.width - addButton.width - 2 * parent.spacing - Metrics.space16))
                        visible: root._adding
                        placeholderText: PhosphorI18n.i18n("Program and options")
                        Accessible.name: last.text
                        onTextEdited: errorText = ""
                        onAccepted: root._add()
                        Keys.onEscapePressed: root._close()
                    }

                    IconButton {
                        id: cancelButton

                        objectName: "startupCommandCancel"
                        anchors.verticalCenter: parent.verticalCenter
                        visible: root._adding
                        iconName: "close"
                        text: PhosphorI18n.i18n("Cancel")
                        onClicked: root._close()
                    }

                    Style.Button {
                        id: addButton

                        objectName: "startupCommandAdd"
                        anchors.verticalCenter: parent.verticalCenter
                        text: PhosphorI18n.i18n("Add")
                        Accessible.name: last.text
                        onClicked: root._adding ? root._add() : root._open()
                    }
                }
            }
        }
    }
}
