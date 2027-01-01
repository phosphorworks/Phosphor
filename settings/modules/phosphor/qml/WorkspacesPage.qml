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
    property string _newNameError: ""

    function _syncSpinEditor(spin: Style.SpinBox): void {
        const editor = spin.contentItem as TextInput;
        if (!editor)
            return;
        editor.text = spin.textFromValue(spin.value, spin.locale);
        editor.text = Qt.binding(() => spin.displayText);
    }

    function _syncNameFields(): void {
        for (let i = 0; i < nameRows.count; ++i) {
            const row = nameRows.itemAt(i);
            if (row && typeof row.syncFromModel === "function")
                row.syncFromModel();
        }
    }

    // Moves a name and keeps focus on the move button so repeated presses continue moving it.
    function moveName(index: int, step: int): void {
        if (!root.controller.move(index, index + step))
            return;
        const row = nameRows.itemAt(index + step);
        if (!row)
            return;
        const primary = step < 0 ? row.upButton : row.downButton;
        const fallback = step < 0 ? row.downButton : row.upButton;
        (primary.enabled ? primary : fallback).forceActiveFocus();
    }

    pageMargin: 0
    implicitWidth: Metrics.pageWidth
    implicitHeight: contentColumn.implicitHeight + Metrics.space24
    contentWidth: width
    naturalContentHeight: contentColumn.implicitHeight + Metrics.space24

    Component.onCompleted: {
        root.registerSearchAnchor("dynamicWorkspaces", dynamicRow);
        root.registerSearchAnchor("workspaceCount", countRow);
        root.registerSearchAnchor("workspacesPerScreen", perOutputRow);
        root.registerSearchAnchor("workspaceWrap", wrapRow);
        root.registerSearchAnchor("namedWorkspaces", namedSection);
    }
    Component.onDestruction: {
        root.unregisterSearchAnchor("dynamicWorkspaces", dynamicRow);
        root.unregisterSearchAnchor("workspaceCount", countRow);
        root.unregisterSearchAnchor("workspacesPerScreen", perOutputRow);
        root.unregisterSearchAnchor("workspaceWrap", wrapRow);
        root.unregisterSearchAnchor("namedWorkspaces", namedSection);
    }

    Connections {
        target: root.controller

        function onStateChanged(): void {
            if (!countSpin._modifying)
                root._syncSpinEditor(countSpin);
            root._syncNameFields();
            if (root._newNameError.length > 0 && root.controller.names.length === 0)
                root._newNameError = "";
        }

        function onApplyResult(ok: bool): void {
            if (!ok)
                return;
            root._newNameError = "";
        }

        function onDiscardResult(ok: bool): void {
            if (!ok)
                return;
            root._syncSpinEditor(countSpin);
            root._syncNameFields();
            root._newNameError = "";
        }
    }

    ColumnLayout {
        id: contentColumn

        objectName: "workspacesContentColumn"
        x: root.centeredContentX
        width: root.centeredContentWidth
        spacing: Metrics.gapSection

        SettingSection {
            Layout.fillWidth: true
            text: PhosphorI18n.i18n("Workspaces")

            SettingGroup {
                width: parent.width

                SettingRow {
                    id: dynamicRow

                    objectName: "workspacesDynamicRow"
                    text: PhosphorI18n.i18n("Create workspaces dynamically")

                    Style.Switch {
                        id: dynamicSwitch

                        objectName: "workspacesDynamicSwitch"
                        Accessible.name: PhosphorI18n.i18n("Create workspaces dynamically")
                        onToggled: root.controller.dynamic = dynamicSwitch.checked

                        Binding {
                            target: dynamicSwitch
                            property: "checked"
                            value: root.controller.dynamic
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: countRow

                    objectName: "workspacesCountRow"
                    visible: !root.controller.dynamic
                    text: PhosphorI18n.i18n("Number of workspaces")

                    Style.SpinBox {
                        id: countSpin

                        property bool _modifying: false

                        objectName: "workspacesCountSpin"
                        from: 1
                        to: root.controller.maxCount
                        editable: true
                        Accessible.name: PhosphorI18n.i18n("Number of workspaces")
                        onValueModified: {
                            countSpin._modifying = true;
                            try {
                                root.controller.count = countSpin.value;
                            } finally {
                                countSpin._modifying = false;
                            }
                        }

                        Binding {
                            target: countSpin
                            property: "value"
                            value: root.controller.count
                            restoreMode: Binding.RestoreNone
                        }

                        Connections {
                            target: countSpin.contentItem

                            function onEditingFinished(): void {
                                root._syncSpinEditor(countSpin);
                            }
                        }
                    }
                }

                SettingRow {
                    id: perOutputRow

                    objectName: "workspacesPerScreenRow"
                    text: PhosphorI18n.i18n("Each screen has its own workspaces")

                    Style.Switch {
                        id: perOutputSwitch

                        objectName: "workspacesPerScreenSwitch"
                        Accessible.name: PhosphorI18n.i18n("Each screen has its own workspaces")
                        onToggled: root.controller.perOutput = perOutputSwitch.checked

                        Binding {
                            target: perOutputSwitch
                            property: "checked"
                            value: root.controller.perOutput
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: wrapRow

                    objectName: "workspacesWrapRow"
                    text: PhosphorI18n.i18n("After the last workspace")

                    Segmented {
                        id: wrapSegmented

                        objectName: "workspacesWrapSegmented"
                        label: PhosphorI18n.i18n("After the last workspace")
                        options: [
                            {
                                "value": false,
                                "text": PhosphorI18n.i18n("Stop")
                            },
                            {
                                "value": true,
                                "text": PhosphorI18n.i18n("Go to first")
                            }
                        ]
                        onPicked: pickedValue => root.controller.wrap = Boolean(pickedValue)

                        Binding {
                            target: wrapSegmented
                            property: "value"
                            value: root.controller.wrap
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }
            }
        }

        SettingSection {
            id: namedSection

            objectName: "workspacesNamedSection"
            Layout.fillWidth: true
            text: PhosphorI18n.i18n("Named workspaces")

            SettingGroup {
                width: parent.width

                Item {
                    width: parent.width
                    implicitHeight: addRowColumn.implicitHeight + 2 * Metrics.space10

                    ColumnLayout {
                        id: addRowColumn

                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: Metrics.gap

                        RowLayout {
                            id: addRowLayout

                            Layout.fillWidth: true
                            spacing: Metrics.gap

                            Style.TextField {
                                id: newNameField

                                objectName: "workspacesNewNameField"
                                Layout.fillWidth: true
                                Layout.preferredHeight: Metrics.controlHeight
                                Accessible.name: PhosphorI18n.i18n("Name of the new workspace")
                                Accessible.description: root._newNameError
                                placeholderText: PhosphorI18n.i18n("Add a named workspace")
                                onTextEdited: root._newNameError = ""
                                onAccepted: {
                                    if (addWorkspaceButton.enabled)
                                        addWorkspaceButton.clicked();
                                }
                            }

                            Style.Button {
                                id: addWorkspaceButton

                                objectName: "workspacesAddButton"
                                text: PhosphorI18n.i18n("Add")
                                icon.name: "plus"
                                enabled: newNameField.text.trim().length > 0
                                Accessible.name: PhosphorI18n.i18n("Add a workspace")
                                onClicked: {
                                    root.holdContentHeight();
                                    if (root.controller.addName(newNameField.text)) {
                                        newNameField.text = "";
                                        root._newNameError = "";
                                    } else {
                                        root._newNameError = PhosphorI18n.i18n("Enter a unique workspace name.");
                                    }
                                }
                            }
                        }

                        InlineMessage {
                            id: newNameError

                            objectName: "workspacesNewNameError"
                            Layout.fillWidth: true
                            visible: root._newNameError.length > 0
                            kind: "error"
                            text: root._newNameError
                            dismissable: true
                            onDismissed: {
                                root._newNameError = "";
                                newNameField.forceActiveFocus();
                            }
                        }
                    }
                }

                Item {
                    objectName: "workspacesEmptyRow"
                    width: parent.width
                    visible: root.controller.names.length === 0
                    implicitHeight: visible ? emptyText.implicitHeight + 2 * Metrics.space12 : 0

                    Rectangle {
                        width: parent.width
                        height: Metrics.lineWidth
                        color: Theme.line
                    }

                    Text {
                        id: emptyText

                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        text: PhosphorI18n.i18n("No named workspaces yet. A named workspace stays open when empty.")
                        textFormat: Text.PlainText
                        wrapMode: Text.Wrap
                        color: Theme.muted
                        font.family: Metrics.fontUi
                        font.pixelSize: Metrics.textBody
                        font.weight: Metrics.weightBody
                    }
                }

                // A row shows the name at its place, so the rows and the focus stay while the names change.
                Repeater {
                    id: nameRows

                    model: RowPlaces {
                        rows: root.controller.names.length
                    }
                    // The rows after a removed one move up, and the last row goes.
                    onItemRemoved: (index, item) => {
                        if (root && item?.holdsFocus)
                            newNameField.forceActiveFocus(Qt.TabFocusReason);
                    }

                    delegate: Item {
                        id: entry

                        required property int index
                        readonly property string name: root.controller.names[index] ?? ""
                        readonly property alias upButton: upBtn
                        readonly property alias downButton: downBtn
                        readonly property bool holdsFocus: nameField.activeFocus || upBtn.activeFocus || downBtn.activeFocus || removeBtn.activeFocus

                        function syncFromModel(): void {
                            if (!nameField._editing && nameField.activeFocus)
                                nameField.text = root.controller.names[entry.index] ?? "";
                        }

                        objectName: "workspacesNameRow:" + entry.index
                        width: parent ? parent.width : Metrics.pageWidth
                        implicitHeight: Metrics.rowHeight

                        Rectangle {
                            width: parent.width
                            height: Metrics.lineWidth
                            color: Theme.line
                        }

                        RowLayout {
                            anchors.left: parent.left
                            anchors.right: parent.right
                            anchors.verticalCenter: parent.verticalCenter
                            spacing: Metrics.gap

                            Style.TextField {
                                id: nameField

                                property bool _editing: false

                                objectName: "workspacesNameField:" + entry.index
                                Layout.fillWidth: true
                                Layout.preferredHeight: Metrics.controlHeight
                                Accessible.name: PhosphorI18n.i18n("Name of workspace %1", entry.index + 1)
                                onEditingFinished: {
                                    nameField._editing = true;
                                    try {
                                        if (root.controller.renameAt(entry.index, nameField.text))
                                            root._newNameError = "";
                                        else
                                            nameField.text = entry.name;
                                    } finally {
                                        nameField._editing = false;
                                    }
                                }

                                Binding {
                                    target: nameField
                                    property: "text"
                                    value: entry.name
                                    when: !nameField.activeFocus
                                    restoreMode: Binding.RestoreNone
                                }
                            }

                            IconButton {
                                id: upBtn

                                objectName: "workspacesMoveUpButton:" + entry.index
                                iconName: "arrowUp"
                                enabled: entry.index > 0
                                text: PhosphorI18n.i18n("Move %1 up", entry.name)
                                onClicked: root.moveName(entry.index, -1)

                                Style.ToolTip {
                                    visible: upBtn.hovered
                                    text: upBtn.text
                                }
                            }

                            IconButton {
                                id: downBtn

                                objectName: "workspacesMoveDownButton:" + entry.index
                                iconName: "arrowDown"
                                enabled: entry.index < root.controller.names.length - 1
                                text: PhosphorI18n.i18n("Move %1 down", entry.name)
                                onClicked: root.moveName(entry.index, 1)

                                Style.ToolTip {
                                    visible: downBtn.hovered
                                    text: downBtn.text
                                }
                            }

                            IconButton {
                                id: removeBtn

                                objectName: "workspacesRemoveButton:" + entry.index
                                iconName: "trash"
                                text: PhosphorI18n.i18n("Remove %1", entry.name)
                                onClicked: {
                                    root.holdContentHeight();
                                    if (root.controller.removeAt(entry.index))
                                        root._newNameError = "";
                                }

                                Style.ToolTip {
                                    visible: removeBtn.hovered
                                    text: removeBtn.text
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}
