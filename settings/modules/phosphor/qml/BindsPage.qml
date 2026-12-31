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

    property bool recordingKey: false
    property string selectedMode: "command"
    property string selectedAction: "close"
    property string _comboDraft: ""
    property string _commandDraft: ""
    property string _scopeSubmapDraft: ""
    property string _targetSubmapDraft: ""
    property string _addErrorText: ""
    property QtObject _historyHoldWindow: null

    readonly property var _modeOptions: [
        {
            "text": PhosphorI18n.i18n("Command"),
            "value": "command"
        },
        {
            "text": PhosphorI18n.i18n("Compositor action"),
            "value": "action"
        }
    ]

    readonly property var _actionOptions: {
        const items = [];
        const src = root.controller.availableActions;
        for (let i = 0; i < src.length; ++i)
            items.push(src[i]);
        items.push({
            "text": PhosphorI18n.i18n("Enter submap..."),
            "value": "__submap__"
        });
        return items;
    }

    function _indexForValue(options: var, value: string): int {
        if (!options || options.length === 0)
            return -1;
        for (let i = 0; i < options.length; ++i) {
            if (String(options[i].value ?? "") === value)
                return i;
        }
        return 0;
    }

    function _releaseHistoryHold(): void {
        const win = root._historyHoldWindow;
        root._historyHoldWindow = null;
        if (win && typeof win.releaseHistoryInput === "function")
            win.releaseHistoryInput(root);
    }

    function _setRecording(active: bool): void {
        if (root.recordingKey === active)
            return;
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

    function _resyncField(field: Style.TextField, value: string): void {
        if (field.activeFocus) {
            field.text = value;
            field.focus = false;
        }
    }

    function _resetDrafts(): void {
        root._setRecording(false);
        root._comboDraft = "";
        root._commandDraft = "";
        root._scopeSubmapDraft = "";
        root._targetSubmapDraft = "";
        root._addErrorText = "";
        allowLockedCheck.checked = false;
        repeatCheck.checked = false;
        onReleaseCheck.checked = false;
        inhibitBypassCheck.checked = false;
        root._resyncField(comboField, "");
        root._resyncField(scopeSubmapField, "");
        root._resyncField(commandField, "");
        root._resyncField(targetSubmapField, "");
    }

    function _canSubmitBind(): bool {
        if (root._comboDraft.trim().length === 0)
            return false;
        if (root.selectedMode === "command")
            return root._commandDraft.trim().length > 0;
        if (root.selectedAction === "__submap__")
            return root._targetSubmapDraft.trim().length > 0;
        return root.selectedAction.length > 0;
    }

    function _submitBind(): void {
        root._setRecording(false);
        let actionSpec = "";
        let commandSpec = "";
        if (root.selectedMode === "command")
            commandSpec = root._commandDraft.trim();
        else if (root.selectedAction === "__submap__")
            actionSpec = "submap " + root._targetSubmapDraft.trim();
        else
            actionSpec = root.selectedAction;

        root.holdContentHeight();
        const ok = root.controller.addBindEx({
            "combo": root._comboDraft.trim(),
            "action": actionSpec,
            "command": commandSpec,
            "submap": root._scopeSubmapDraft.trim(),
            "allowWhenLocked": allowLockedCheck.checked,
            "repeat": repeatCheck.checked,
            "onRelease": onReleaseCheck.checked,
            "inhibitBypass": inhibitBypassCheck.checked
        });
        if (ok) {
            root._resetDrafts();
        } else {
            root._addErrorText = PhosphorI18n.i18n("Enter a valid trigger, target, and submap name.");
        }
    }

    function _bindTargetText(item: var): string {
        const parts = [];
        const act = item.action !== undefined ? String(item.action) : "";
        const cmd = item.command !== undefined ? String(item.command) : "";
        if (act.length > 0)
            parts.push(PhosphorI18n.i18n("Action: %1", act));
        if (cmd.length > 0)
            parts.push(PhosphorI18n.i18n("Command: %1", cmd));
        return parts.join(" · ");
    }

    function _bindFlags(item: var): var {
        const flags = [];
        if (item.allowWhenLocked)
            flags.push(PhosphorI18n.i18n("Locked"));
        if (item.repeat)
            flags.push(PhosphorI18n.i18n("Repeat"));
        if (item.onRelease)
            flags.push(PhosphorI18n.i18n("Release"));
        if (item.inhibitBypass)
            flags.push(PhosphorI18n.i18n("Bypass inhibit"));
        return flags;
    }

    pageMargin: 0
    contentWidth: width
    naturalContentHeight: pageColumn.implicitHeight + Metrics.space16

    onVisibleChanged: {
        if (!root.visible && root.recordingKey)
            root._setRecording(false);
    }
    Component.onDestruction: root._releaseHistoryHold()

    Connections {
        target: root.controller

        function onDiscardResult(ok: bool): void {
            if (!ok)
                return;
            root._resetDrafts();
        }
    }

    Item {
        id: keyCapture

        objectName: "bindKeyCapture"
        width: 0
        height: 0
        focus: root.recordingKey

        onActiveFocusChanged: {
            if (!activeFocus && root.recordingKey && !recordButton.pressed)
                root._setRecording(false);
        }

        Keys.onShortcutOverride: event => {
            if (root.recordingKey)
                event.accepted = true;
        }

        Keys.onPressed: event => {
            if (!root.recordingKey)
                return;
            if (event.key === Qt.Key_Escape && event.modifiers === Qt.NoModifier) {
                event.accepted = true;
                root._setRecording(false);
                comboField.forceActiveFocus();
                return;
            }
            const formatted = root.controller.formatRecordedKey(event.key, event.modifiers);
            event.accepted = true;
            if (formatted.length > 0) {
                root._comboDraft = formatted;
                comboField.text = formatted;
                root._addErrorText = "";
                root._setRecording(false);
                comboField.forceActiveFocus();
            }
        }
    }

    Column {
        id: pageColumn

        objectName: "pageColumn"
        x: root.centeredContentX
        width: root.centeredContentWidth
        spacing: Metrics.gapSection

        InlineMessage {
            id: activeSubmapBanner

            objectName: "activeSubmapBanner"
            width: parent.width
            kind: "info"
            visible: root.controller.activeSubmap.length > 0
            text: PhosphorI18n.i18n("Active submap: %1", root.controller.activeSubmap)

            Style.Button {
                id: resetSubmapButton

                objectName: "resetSubmapButton"
                text: PhosphorI18n.i18n("Reset")
                icon.name: "restart"
                onClicked: root.controller.resetActiveSubmap()
            }
        }

        SettingSection {
            id: addBindSection

            objectName: "sectionAddBind"
            text: PhosphorI18n.i18n("Add binding")

            Component.onCompleted: root.registerSearchAnchor("addBind", addBindSection)
            Component.onDestruction: root.unregisterSearchAnchor("addBind", addBindSection)

            SettingGroup {
                width: parent.width

                Item {
                    width: parent.width
                    implicitHeight: Math.max(Metrics.rowHeight, triggerRow.implicitHeight + 2 * Metrics.space10)

                    RowLayout {
                        id: triggerRow

                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: Metrics.gap

                        Style.TextField {
                            id: comboField

                            objectName: "bindComboField"
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            Layout.preferredHeight: Metrics.controlHeight
                            font.family: Metrics.fontMono
                            font.pixelSize: Metrics.textBody
                            Accessible.name: PhosphorI18n.i18n("Trigger combination")
                            placeholderText: "Super+Return"
                            readOnly: root.recordingKey
                            onTextEdited: {
                                root._comboDraft = text;
                                root._addErrorText = "";
                            }

                            Binding {
                                target: comboField
                                property: "text"
                                value: root._comboDraft
                                when: !comboField.activeFocus
                                restoreMode: Binding.RestoreNone
                            }
                        }

                        Style.Button {
                            id: recordButton

                            objectName: "recordBindButton"
                            text: root.recordingKey ? PhosphorI18n.i18n("Press keys...") : PhosphorI18n.i18n("Record")
                            icon.name: root.recordingKey ? "close" : "record"
                            highlighted: root.recordingKey
                            checkable: true
                            checked: root.recordingKey
                            Accessible.name: PhosphorI18n.i18n("Record key combination")
                            onClicked: root._setRecording(!root.recordingKey)
                            onCanceled: {
                                if (root.recordingKey && !keyCapture.activeFocus)
                                    root._setRecording(false);
                            }
                        }

                        Style.TextField {
                            id: scopeSubmapField

                            objectName: "scopeSubmapField"
                            Layout.preferredWidth: Math.min(168, Math.max(110, Math.round(pageColumn.width * 0.28)))
                            Layout.minimumWidth: 0
                            Layout.preferredHeight: Metrics.controlHeight
                            font.family: Metrics.fontMono
                            font.pixelSize: Metrics.textBody
                            Accessible.name: PhosphorI18n.i18n("Submap scope")
                            placeholderText: PhosphorI18n.i18n("Submap (optional)")
                            onTextEdited: {
                                root._scopeSubmapDraft = text;
                                root._addErrorText = "";
                            }

                            Binding {
                                target: scopeSubmapField
                                property: "text"
                                value: root._scopeSubmapDraft
                                when: !scopeSubmapField.activeFocus
                                restoreMode: Binding.RestoreNone
                            }
                        }
                    }
                }

                SettingRow {
                    id: targetTypeRow

                    objectName: "rowBindTargetType"
                    text: PhosphorI18n.i18n("Target type")

                    Segmented {
                        id: modeSegmented

                        objectName: "bindModeSegmented"
                        label: targetTypeRow.text
                        options: root._modeOptions
                        onPicked: pickedValue => {
                            root.selectedMode = String(pickedValue);
                            root._addErrorText = "";
                        }

                        Binding {
                            target: modeSegmented
                            property: "value"
                            value: root.selectedMode
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                Item {
                    width: parent.width
                    implicitHeight: Math.max(Metrics.rowHeight, targetInputRow.implicitHeight + 2 * Metrics.space10)

                    Rectangle {
                        width: parent.width
                        height: Metrics.lineWidth
                        color: Theme.line
                    }

                    RowLayout {
                        id: targetInputRow

                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: Metrics.gap

                        Style.TextField {
                            id: commandField

                            objectName: "bindCommandField"
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            Layout.preferredHeight: Metrics.controlHeight
                            visible: root.selectedMode === "command"
                            font.family: Metrics.fontMono
                            font.pixelSize: Metrics.textBody
                            Accessible.name: PhosphorI18n.i18n("Command")
                            placeholderText: "afterglow"
                            onTextEdited: {
                                root._commandDraft = text;
                                root._addErrorText = "";
                            }
                            onAccepted: {
                                if (root._canSubmitBind())
                                    root._submitBind();
                            }

                            Binding {
                                target: commandField
                                property: "text"
                                value: root._commandDraft
                                when: !commandField.activeFocus
                                restoreMode: Binding.RestoreNone
                            }
                        }

                        Style.ComboBox {
                            id: actionCombo

                            readonly property int _targetIndex: root._indexForValue(root._actionOptions, root.selectedAction)

                            objectName: "bindActionCombo"
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            visible: root.selectedMode === "action"
                            Accessible.name: PhosphorI18n.i18n("Compositor action")
                            model: root._actionOptions.map(o => String(o.text ?? ""))
                            onModelChanged: {
                                if (!popup.visible && count > 0)
                                    currentIndex = _targetIndex;
                            }
                            onActivated: index => {
                                if (index >= 0 && index < root._actionOptions.length) {
                                    root.selectedAction = String(root._actionOptions[index].value);
                                    root._addErrorText = "";
                                }
                            }

                            Binding {
                                target: actionCombo
                                property: "currentIndex"
                                value: actionCombo._targetIndex
                                when: !actionCombo.popup.visible
                                restoreMode: Binding.RestoreNone
                            }

                            Binding {
                                target: actionCombo.popup
                                property: "width"
                                value: Math.max(actionCombo.width, Math.min(340, pageColumn.width - 2 * Metrics.space8))
                                restoreMode: Binding.RestoreNone
                            }

                            Binding {
                                target: actionCombo.popup
                                property: "leftMargin"
                                value: Metrics.space8
                                restoreMode: Binding.RestoreNone
                            }

                            Binding {
                                target: actionCombo.popup
                                property: "rightMargin"
                                value: Metrics.space8
                                restoreMode: Binding.RestoreNone
                            }
                        }

                        Style.TextField {
                            id: targetSubmapField

                            objectName: "targetSubmapField"
                            Layout.preferredWidth: Math.min(148, Math.max(96, Math.round(pageColumn.width * 0.25)))
                            Layout.minimumWidth: 0
                            Layout.preferredHeight: Metrics.controlHeight
                            visible: root.selectedMode === "action" && root.selectedAction === "__submap__"
                            font.family: Metrics.fontMono
                            font.pixelSize: Metrics.textBody
                            Accessible.name: PhosphorI18n.i18n("Target submap name")
                            placeholderText: "resize"
                            onTextEdited: {
                                root._targetSubmapDraft = text;
                                root._addErrorText = "";
                            }
                            onAccepted: {
                                if (root._canSubmitBind())
                                    root._submitBind();
                            }

                            Binding {
                                target: targetSubmapField
                                property: "text"
                                value: root._targetSubmapDraft
                                when: !targetSubmapField.activeFocus
                                restoreMode: Binding.RestoreNone
                            }
                        }

                        Style.Button {
                            id: addBindButton

                            objectName: "addBindButton"
                            text: PhosphorI18n.i18n("Add")
                            icon.name: "plus"
                            highlighted: enabled
                            enabled: root._canSubmitBind()
                            onClicked: root._submitBind()
                        }
                    }
                }

                Item {
                    width: parent.width
                    implicitHeight: flagsColumn.implicitHeight + 2 * Metrics.space12

                    Rectangle {
                        width: parent.width
                        height: Metrics.lineWidth
                        color: Theme.line
                    }

                    Column {
                        id: flagsColumn

                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: Metrics.space10

                        Flow {
                            width: parent.width
                            spacing: Metrics.space16

                            Style.CheckBox {
                                id: allowLockedCheck

                                objectName: "allowLockedCheck"
                                text: PhosphorI18n.i18n("Allow when locked")
                            }

                            Style.CheckBox {
                                id: repeatCheck

                                objectName: "repeatCheck"
                                text: PhosphorI18n.i18n("Repeat")
                            }

                            Style.CheckBox {
                                id: onReleaseCheck

                                objectName: "onReleaseCheck"
                                text: PhosphorI18n.i18n("On release")
                            }

                            Style.CheckBox {
                                id: inhibitBypassCheck

                                objectName: "inhibitBypassCheck"
                                text: PhosphorI18n.i18n("Bypass inhibit")
                            }
                        }

                        Text {
                            width: parent.width
                            text: PhosphorI18n.i18n("Triggers accept keys (Super+Return), mouse buttons (Super+MouseLeft), wheel (Super+WheelUp), or switches (lid-close, tablet-mode-on).")
                            textFormat: Text.PlainText
                            wrapMode: Text.Wrap
                            color: Theme.muted
                            font.family: Metrics.fontUi
                            font.pixelSize: Metrics.textLabel
                            font.weight: Metrics.weightBody
                        }
                    }
                }
            }

            InlineMessage {
                id: addError

                objectName: "bindAddError"
                width: parent.width
                kind: "error"
                dismissable: true
                visible: root._addErrorText.length > 0
                text: root._addErrorText
                onDismissed: root._addErrorText = ""
            }
        }

        SettingSection {
            id: bindsListSection

            objectName: "sectionBindsList"
            text: PhosphorI18n.i18n("Configured bindings")

            Component.onCompleted: root.registerSearchAnchor("bindsList", bindsListSection)
            Component.onDestruction: root.unregisterSearchAnchor("bindsList", bindsListSection)

            SettingGroup {
                width: parent.width

                SettingRow {
                    id: useDefaultBindsRow

                    objectName: "rowUseDefaultBinds"
                    text: PhosphorI18n.i18n("Use built-in default bindings")
                    modified: !root.controller.useDefaultBinds
                    onReset: root.controller.useDefaultBinds = true

                    Style.Switch {
                        id: useDefaultBindsSwitch

                        objectName: "useDefaultBindsSwitch"
                        Accessible.name: useDefaultBindsRow.text
                        onToggled: root.controller.useDefaultBinds = checked

                        Binding {
                            target: useDefaultBindsSwitch
                            property: "checked"
                            value: root.controller.useDefaultBinds
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                Item {
                    objectName: "bindsEmptyStateRow"
                    visible: root.controller.binds.length === 0
                    width: parent.width
                    implicitHeight: emptyState.implicitHeight

                    Rectangle {
                        width: parent.width
                        height: Metrics.lineWidth
                        color: Theme.line
                    }

                    EmptyState {
                        id: emptyState

                        objectName: "bindsEmptyState"
                        width: parent.width
                        iconName: "keyboard"
                        text: PhosphorI18n.i18n("No user bindings configured. Add a trigger and target above, then apply changes.")
                    }
                }

                Repeater {
                    model: root.controller.binds

                    delegate: Item {
                        id: bindRow

                        required property int index
                        required property var modelData

                        readonly property string comboText: modelData.combo !== undefined ? String(modelData.combo) : ""
                        readonly property string submapText: modelData.submap !== undefined ? String(modelData.submap) : ""
                        readonly property string targetText: root._bindTargetText(modelData)
                        readonly property var flagLabels: root._bindFlags(modelData)

                        objectName: "configuredBindRow"
                        width: parent.width
                        implicitHeight: Math.max(Metrics.rowHeight, bindInfoCol.implicitHeight + 2 * Metrics.space10)

                        Rectangle {
                            width: parent.width
                            height: Metrics.lineWidth
                            color: Theme.line
                        }

                        Column {
                            id: bindInfoCol

                            anchors.left: parent.left
                            anchors.right: removeBindButton.left
                            anchors.rightMargin: Metrics.space16
                            anchors.verticalCenter: parent.verticalCenter
                            spacing: Metrics.space6

                            Flow {
                                width: parent.width
                                spacing: Metrics.space6

                                Keycap {
                                    text: bindRow.comboText
                                }

                                Chip {
                                    visible: bindRow.submapText.length > 0
                                    text: bindRow.submapText
                                    tone: "accent"
                                }

                                Repeater {
                                    model: bindRow.flagLabels

                                    delegate: Chip {
                                        required property string modelData

                                        text: modelData
                                    }
                                }
                            }

                            Text {
                                width: parent.width
                                text: bindRow.targetText
                                textFormat: Text.PlainText
                                wrapMode: Text.Wrap
                                color: Theme.muted
                                font.family: Metrics.fontMono
                                font.pixelSize: Metrics.textLabel
                                font.weight: Metrics.weightBody
                            }
                        }

                        Style.Button {
                            id: removeBindButton

                            objectName: "removeBindButton"
                            anchors.right: parent.right
                            anchors.verticalCenter: parent.verticalCenter
                            text: PhosphorI18n.i18n("Remove")
                            icon.name: "minus"
                            Accessible.name: PhosphorI18n.i18n("Remove binding %1 (%2)", bindRow.comboText, bindRow.index + 1)
                            onClicked: {
                                root.holdContentHeight();
                                root.controller.removeBind(bindRow.index);
                            }
                        }
                    }
                }
            }
        }
    }
}
