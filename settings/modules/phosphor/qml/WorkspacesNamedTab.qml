// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import Phosphor.Design
import Phosphor.Settings
import Phosphor.Style as Style
import org.phosphor.compositor.controlmodule

// The workspaces that have a name. The user moves a row by its handle.
Column {
    id: root

    required property SettingsFlickable page
    required property QtObject controller
    readonly property var _names: controller.names

    // Makes `places` the same as the names. A row goes with its name, so it stays open and the user holds it while it
    // moves. A new name at a place renames the row.
    function _follow(): void {
        for (let i = 0; i < _names.length; ++i) {
            let from = i;
            while (from < places.count && places.get(from).name !== _names[i])
                ++from;
            if (from < places.count) {
                if (from > i)
                    places.move(from, i, 1);
            } else if (i < places.count && !_names.includes(places.get(i).name)) {
                places.setProperty(i, "name", _names[i]);
            } else {
                places.insert(i, {
                    "name": _names[i]
                });
            }
        }
        if (places.count > _names.length)
            places.remove(_names.length, places.count - _names.length);
    }

    // The keys go to the row that is at this place now, or else to the field for a new name.
    function _focusRow(index: int): void {
        const row = rows.itemAt(Math.min(index, rows.count - 1)) as NamedRow;
        (row?.removeButton ?? newName).forceActiveFocus(Qt.TabFocusReason);
    }

    function _refusalOfNew(name: string, names: var): string {
        return controller.refusal(name, -1);
    }

    spacing: Metrics.gapSection
    on_NamesChanged: _follow()
    Component.onCompleted: _follow()

    ListModel {
        id: places
    }

    component NamedRow: ExpandRow {
        id: row

        required property int index
        required property string name
        readonly property alias removeButton: removeButton

        objectName: "namedWorkspace" + index
        text: name
        movable: places.count > 1
        onMoved: delta => {
            root.page.holdContentHeight();
            root.controller.move(index, Math.max(0, Math.min(places.count - 1, index + delta)));
        }

        trailing: IconButton {
            id: removeButton

            objectName: "namedWorkspaceRemove" + row.index
            iconName: "close"
            text: PhosphorI18n.i18n("Remove %1", row.name)
            onClicked: {
                const index = row.index;
                const hadFocus = activeFocus;
                root.page.holdContentHeight();
                root.controller.removeAt(index);
                if (hadFocus)
                    Qt.callLater(root._focusRow, index);
            }
        }

        SettingRow {
            text: PhosphorI18n.i18n("Name")

            Style.TextField {
                id: field

                objectName: "namedWorkspaceName" + row.index
                width: 200
                height: Metrics.controlHeight
                text: row.name
                Accessible.name: PhosphorI18n.i18n("Name of workspace %1", row.index + 1)
                onTextEdited: errorText = ""
                onEditingFinished: {
                    // A removed row still gets this signal.
                    if (row.index < 0)
                        return;
                    errorText = root.controller.refusal(text, row.index);
                    if (errorText === "")
                        root.controller.renameAt(row.index, text);
                    text = Qt.binding(() => row.name);
                }
                Keys.onEscapePressed: {
                    errorText = "";
                    text = Qt.binding(() => row.name);
                }
            }
        }
    }

    Column {
        id: list

        width: parent.width
        spacing: Metrics.gapSection
        Component.onCompleted: root.page.registerSearchAnchor("namedWorkspaces", list)

        SettingGroup {
            objectName: "namedWorkspaces"
            width: parent.width
            visible: places.count > 0

            Repeater {
                id: rows

                model: places
                delegate: NamedRow {}
            }
        }

        SettingSection {
            width: parent.width
            text: PhosphorI18n.i18n("New workspace")

            SettingGroup {
                width: parent.width

                SettingRow {
                    text: PhosphorI18n.i18n("Name")

                    Row {
                        spacing: Metrics.space8

                        Style.TextField {
                            id: newName

                            objectName: "newWorkspaceName"
                            anchors.verticalCenter: parent.verticalCenter
                            width: 200
                            height: Metrics.controlHeight
                            Accessible.name: PhosphorI18n.i18n("New workspace name")
                            Accessible.description: refusal.text
                            onAccepted: addButton.click()
                        }

                        Style.Button {
                            id: addButton

                            objectName: "newWorkspaceAdd"
                            anchors.verticalCenter: parent.verticalCenter
                            enabled: newName.text.trim() !== "" && refusal.text === ""
                            text: PhosphorI18n.i18n("Add")
                            Accessible.name: PhosphorI18n.i18n("Add workspace")
                            onClicked: {
                                root.page.holdContentHeight();
                                if (root.controller.addName(newName.text)) {
                                    newName.clear();
                                    newName.forceActiveFocus(Qt.TabFocusReason);
                                }
                            }
                        }
                    }
                }
            }

            InlineMessage {
                id: refusal

                objectName: "newWorkspaceRefusal"
                width: parent.width
                visible: text !== ""
                kind: "error"
                // The names are an argument, so the text follows them.
                text: newName.text.trim() === "" ? "" : root._refusalOfNew(newName.text, root._names)
            }
        }

        EmptyState {
            objectName: "noNamedWorkspaces"
            width: parent.width
            height: 200
            visible: places.count === 0
            iconName: "scrolling"
            text: PhosphorI18n.i18n("No named workspaces")
        }
    }
}
