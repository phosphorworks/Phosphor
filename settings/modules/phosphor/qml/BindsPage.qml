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

    property bool recordingKey: false
    property string selectedMode: "command"
    property string selectedAction: "close"
    property QtObject _historyHoldWindow: null

    function _releaseHistoryHold() {
        const win = root._historyHoldWindow;
        root._historyHoldWindow = null;
        if (win && typeof win.releaseHistoryInput === "function") {
            win.releaseHistoryInput(root);
        }
    }

    function _setRecording(active) {
        if (root.recordingKey === active) {
            return;
        }
        root.recordingKey = active;
        if (active) {
            const win = root.Window.window;
            if (win && typeof win.holdHistoryInput === "function") {
                root._historyHoldWindow = win;
                win.holdHistoryInput(root);
            }
            keyCapture.forceActiveFocus();
        } else {
            root._releaseHistoryHold();
        }
    }

    function _escapeRichText(str) {
        return String(str).replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;");
    }

    function _describeBind(item) {
        const parts = [];
        const act = item.action !== undefined ? String(item.action) : "";
        const cmd = item.command !== undefined ? String(item.command) : "";
        if (act.length > 0) {
            parts.push(PhosphorI18n.i18n("Action: %1", act));
        }
        if (cmd.length > 0) {
            parts.push(PhosphorI18n.i18n("Command: %1", cmd));
        }
        const flags = [];
        if (item.allowWhenLocked) {
            flags.push(PhosphorI18n.i18n("locked"));
        }
        if (item.repeat) {
            flags.push(PhosphorI18n.i18n("repeat"));
        }
        if (item.onRelease) {
            flags.push(PhosphorI18n.i18n("release"));
        }
        if (item.inhibitBypass) {
            flags.push(PhosphorI18n.i18n("bypass inhibit"));
        }
        if (flags.length > 0) {
            parts.push("[" + flags.join(", ") + "]");
        }
        return parts.join(" · ");
    }

    clip: true
    naturalContentHeight: column.implicitHeight

    onVisibleChanged: {
        if (!root.visible && root.recordingKey) {
            root._setRecording(false);
        }
    }
    Component.onDestruction: root._releaseHistoryHold()

    Item {
        id: keyCapture

        width: 0
        height: 0
        focus: root.recordingKey

        onActiveFocusChanged: {
            if (!activeFocus && root.recordingKey && !recordButton.pressed) {
                root._setRecording(false);
            }
        }

        Keys.onShortcutOverride: event => {
            if (root.recordingKey) {
                event.accepted = true;
            }
        }

        Keys.onPressed: event => {
            if (!root.recordingKey) {
                return;
            }
            if (event.key === Qt.Key_Escape && event.modifiers === Qt.NoModifier) {
                event.accepted = true;
                root._setRecording(false);
                comboField.forceActiveFocus();
                return;
            }
            const formatted = root.controller.formatRecordedKey(event.key, event.modifiers);
            event.accepted = true;
            if (formatted.length > 0) {
                comboField.text = formatted;
                addError.text = "";
                addError.visible = false;
                root._setRecording(false);
                comboField.forceActiveFocus();
            }
        }
    }

    ColumnLayout {
        id: column

        width: parent.width
        spacing: Kirigami.Units.largeSpacing

        Kirigami.InlineMessage {
            Layout.fillWidth: true
            type: Kirigami.MessageType.Information
            visible: root.controller.activeSubmap.length > 0
            text: "<qt>" + root._escapeRichText(PhosphorI18n.i18n("Active submap: %1", root.controller.activeSubmap)) + "</qt>"

            actions: [
                Kirigami.Action {
                    text: PhosphorI18n.i18n("Reset")
                    onTriggered: root.controller.resetActiveSubmap()
                }
            ]
        }

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Add binding")
            searchAnchor: "addBind"

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                RowLayout {
                    Layout.fillWidth: true
                    Layout.leftMargin: Kirigami.Units.largeSpacing
                    Layout.rightMargin: Kirigami.Units.largeSpacing
                    spacing: Kirigami.Units.smallSpacing

                    QQC2.TextField {
                        id: comboField

                        Layout.fillWidth: true
                        Layout.minimumWidth: Kirigami.Units.gridUnit * 8
                        Accessible.name: PhosphorI18n.i18n("Trigger combination")
                        placeholderText: "Super+Return"
                        readOnly: root.recordingKey
                        onTextEdited: {
                            addError.text = "";
                            addError.visible = false;
                        }
                    }

                    QQC2.Button {
                        id: recordButton

                        text: root.recordingKey ? PhosphorI18n.i18n("Press keys...") : PhosphorI18n.i18n("Record")
                        icon.name: root.recordingKey ? "process-stop" : "media-record"
                        checkable: true
                        checked: root.recordingKey
                        Accessible.name: PhosphorI18n.i18n("Record key combination")
                        onClicked: root._setRecording(!root.recordingKey)
                        onCanceled: {
                            if (root.recordingKey && !keyCapture.activeFocus) {
                                root._setRecording(false);
                            }
                        }
                    }

                    QQC2.TextField {
                        id: scopeSubmapField

                        Layout.preferredWidth: Kirigami.Units.gridUnit * 9
                        Accessible.name: PhosphorI18n.i18n("Submap scope")
                        placeholderText: PhosphorI18n.i18n("Submap (optional)")
                        onTextEdited: {
                            addError.text = "";
                            addError.visible = false;
                        }
                    }
                }

                RowLayout {
                    Layout.fillWidth: true
                    Layout.leftMargin: Kirigami.Units.largeSpacing
                    Layout.rightMargin: Kirigami.Units.largeSpacing
                    spacing: Kirigami.Units.smallSpacing

                    WideComboBox {
                        id: modeCombo

                        Layout.preferredWidth: Kirigami.Units.gridUnit * 10
                        Accessible.name: PhosphorI18n.i18n("Binding target type")
                        textRole: "text"
                        valueRole: "value"
                        model: [
                            {
                                text: PhosphorI18n.i18n("Command"),
                                value: "command"
                            },
                            {
                                text: PhosphorI18n.i18n("Compositor action"),
                                value: "action"
                            }
                        ]
                        storedValue: root.selectedMode
                        onActivated: {
                            root.selectedMode = String(currentValue);
                            addError.text = "";
                            addError.visible = false;
                        }
                    }

                    QQC2.TextField {
                        id: commandField

                        Layout.fillWidth: true
                        visible: root.selectedMode === "command"
                        Accessible.name: PhosphorI18n.i18n("Command")
                        placeholderText: "afterglow"
                        onTextEdited: {
                            addError.text = "";
                            addError.visible = false;
                        }
                    }

                    WideComboBox {
                        id: actionCombo

                        Layout.fillWidth: true
                        visible: root.selectedMode === "action"
                        Accessible.name: PhosphorI18n.i18n("Compositor action")
                        textRole: "text"
                        valueRole: "value"
                        model: {
                            const items = [];
                            const src = root.controller.availableActions;
                            for (let i = 0; i < src.length; ++i) {
                                items.push(src[i]);
                            }
                            items.push({
                                text: PhosphorI18n.i18n("Enter submap..."),
                                value: "__submap__"
                            });
                            return items;
                        }
                        storedValue: root.selectedAction
                        onActivated: {
                            root.selectedAction = String(currentValue);
                            addError.text = "";
                            addError.visible = false;
                        }
                    }

                    QQC2.TextField {
                        id: targetSubmapField

                        Layout.preferredWidth: Kirigami.Units.gridUnit * 7
                        visible: root.selectedMode === "action" && root.selectedAction === "__submap__"
                        Accessible.name: PhosphorI18n.i18n("Target submap name")
                        placeholderText: "resize"
                        onTextEdited: {
                            addError.text = "";
                            addError.visible = false;
                        }
                    }

                    QQC2.Button {
                        text: PhosphorI18n.i18n("Add")
                        icon.name: "list-add"
                        enabled: {
                            if (comboField.text.trim().length === 0) {
                                return false;
                            }
                            if (root.selectedMode === "command") {
                                return commandField.text.trim().length > 0;
                            }
                            if (root.selectedAction === "__submap__") {
                                return targetSubmapField.text.trim().length > 0;
                            }
                            return root.selectedAction.length > 0;
                        }
                        onClicked: {
                            root._setRecording(false);
                            let actionSpec = "";
                            let commandSpec = "";
                            if (root.selectedMode === "command") {
                                commandSpec = commandField.text.trim();
                            } else if (root.selectedAction === "__submap__") {
                                actionSpec = "submap " + targetSubmapField.text.trim();
                            } else {
                                actionSpec = root.selectedAction;
                            }
                            root.holdContentHeight();
                            const ok = root.controller.addBindEx({
                                combo: comboField.text.trim(),
                                action: actionSpec,
                                command: commandSpec,
                                submap: scopeSubmapField.text.trim(),
                                allowWhenLocked: allowLockedCheck.checked,
                                repeat: repeatCheck.checked,
                                onRelease: onReleaseCheck.checked,
                                inhibitBypass: inhibitBypassCheck.checked
                            });
                            if (ok) {
                                comboField.text = "";
                                commandField.text = "";
                                targetSubmapField.text = "";
                                scopeSubmapField.text = "";
                                allowLockedCheck.checked = false;
                                repeatCheck.checked = false;
                                onReleaseCheck.checked = false;
                                inhibitBypassCheck.checked = false;
                                addError.text = "";
                                addError.visible = false;
                            } else {
                                addError.text = PhosphorI18n.i18n("Enter a valid trigger, target, and submap name.");
                                addError.visible = true;
                            }
                        }
                    }
                }

                Flow {
                    Layout.fillWidth: true
                    Layout.leftMargin: Kirigami.Units.largeSpacing
                    Layout.rightMargin: Kirigami.Units.largeSpacing
                    spacing: Kirigami.Units.largeSpacing

                    QQC2.CheckBox {
                        id: allowLockedCheck

                        text: PhosphorI18n.i18n("Allow when locked")
                    }

                    QQC2.CheckBox {
                        id: repeatCheck

                        text: PhosphorI18n.i18n("Repeat")
                    }

                    QQC2.CheckBox {
                        id: onReleaseCheck

                        text: PhosphorI18n.i18n("On release")
                    }

                    QQC2.CheckBox {
                        id: inhibitBypassCheck

                        text: PhosphorI18n.i18n("Bypass inhibit")
                    }
                }

                QQC2.Label {
                    Layout.fillWidth: true
                    Layout.leftMargin: Kirigami.Units.largeSpacing
                    Layout.rightMargin: Kirigami.Units.largeSpacing
                    Layout.bottomMargin: Kirigami.Units.smallSpacing
                    font: Kirigami.Theme.smallFont
                    color: Kirigami.Theme.disabledTextColor
                    wrapMode: Text.WordWrap
                    text: PhosphorI18n.i18n("Triggers accept keys (Super+Return), mouse buttons (Super+MouseLeft), wheel (Super+WheelUp), or switches (lid-close, tablet-mode-on).")
                }

                Kirigami.InlineMessage {
                    id: addError

                    Layout.fillWidth: true
                    Layout.leftMargin: Kirigami.Units.largeSpacing
                    Layout.rightMargin: Kirigami.Units.largeSpacing
                    type: Kirigami.MessageType.Error
                    showCloseButton: true
                    visible: false
                }
            }
        }

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Configured bindings")
            searchAnchor: "bindsList"

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                SettingsRow {
                    visible: root.controller.binds.length === 0
                    title: PhosphorI18n.i18n("No user bindings configured")
                    description: PhosphorI18n.i18n("Add a trigger and command or compositor action above, then apply changes.")
                }

                Repeater {
                    model: root.controller.binds

                    delegate: SettingsRow {
                        required property int index
                        required property var modelData

                        readonly property string comboText: modelData.combo !== undefined ? String(modelData.combo) : ""
                        readonly property string submapText: modelData.submap !== undefined ? String(modelData.submap) : ""

                        title: submapText.length > 0 ? PhosphorI18n.i18n("%1 (%2)", comboText, submapText) : comboText
                        description: root._describeBind(modelData)

                        QQC2.Button {
                            text: PhosphorI18n.i18n("Remove")
                            icon.name: "list-remove"
                            Accessible.name: PhosphorI18n.i18n("Remove binding %1 (%2)", comboText, index + 1)
                            onClicked: {
                                root.holdContentHeight();
                                root.controller.removeBind(index);
                            }
                        }
                    }
                }
            }
        }
    }
}
