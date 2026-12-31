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

    pageMargin: 0
    implicitWidth: Metrics.pageWidth
    implicitHeight: contentColumn.implicitHeight + Metrics.space24
    contentWidth: width
    naturalContentHeight: contentColumn.implicitHeight + Metrics.space24

    component TimeoutSpinBox: Style.SpinBox {
        id: spin

        readonly property string offLabel: PhosphorI18n.i18nc("idle timeout disabled", "Off")
        readonly property string unitSuffix: PhosphorI18n.i18nc("seconds unit suffix", "s")
        property bool _modifying: false

        function syncEditorText(): void {
            const editor = spin.contentItem as TextInput;
            if (!editor)
                return;
            const expected = spin.textFromValue(spin.value, spin.locale);
            if (editor.text !== expected)
                editor.text = expected;
            editor.text = Qt.binding(() => spin.displayText);
        }

        implicitWidth: Math.max(implicitBackgroundWidth + leftInset + rightInset, Math.ceil(Math.max(maxValueMetrics.advanceWidth, offLabelMetrics.advanceWidth) + unitMetrics.advanceWidth) + leftPadding + rightPadding + Metrics.space12)
        stepSize: 30
        editable: true
        suffix: spin.value === 0 ? "" : spin.unitSuffix
        validator: null
        Accessible.description: spin.value === 0 ? PhosphorI18n.i18n("Disabled. Enter a value in seconds.") : PhosphorI18n.i18n("Seconds. Set to 0 to disable.")
        textFromValue: function (val, loc) {
            if (val === 0)
                return spin.offLabel;
            return Number(val).toLocaleString(loc, "f", 0);
        }
        valueFromText: function (text, loc) {
            const trimmed = String(text).trim();
            if (trimmed.length === 0 || trimmed.toLowerCase() === spin.offLabel.toLowerCase())
                return 0;
            try {
                const parsed = Number.fromLocaleString(loc, trimmed);
                if (isFinite(parsed))
                    return Math.max(spin.from, Math.min(spin.to, Math.round(parsed)));
            } catch (e) {
                // Invalid text keeps the current value.
            }
            return spin.value;
        }

        Connections {
            target: spin.contentItem

            function onEditingFinished(): void {
                const editor = spin.contentItem as TextInput;
                if (editor) {
                    const parsed = spin.valueFromText(editor.text, spin.locale);
                    if (parsed !== spin.value) {
                        spin.value = parsed;
                        spin.valueModified();
                    }
                }
                spin.syncEditorText();
            }
        }

        TextMetrics {
            id: maxValueMetrics

            font: spin.font
            text: spin.textFromValue(Math.abs(spin.to) > Math.abs(spin.from) ? spin.to : spin.from, spin.locale)
        }

        TextMetrics {
            id: offLabelMetrics

            font: spin.font
            text: spin.offLabel
        }

        TextMetrics {
            id: unitMetrics

            font: spin.font
            text: spin.unitSuffix
        }
    }

    ColumnLayout {
        id: contentColumn

        objectName: "sessionContentColumn"
        x: root.centeredContentX
        width: root.centeredContentWidth
        spacing: Metrics.gapSection

        TabExtensionSlot {
            id: tabSlot

            objectName: "sessionTabSlot"
            Layout.fillWidth: true
            Accessible.name: PhosphorI18n.i18n("Session and power")
            settingsApp: root.settingsApp
            pageId: "phosphor:session"
            slot: "tabs"
            hideTabBarWhenSingle: true
            builtInTabs: [
                {
                    "tabId": "session",
                    "title": PhosphorI18n.i18n("Idle and lock"),
                    "order": 0,
                    "tabComponent": sessionTabComponent
                }
            ]
        }
    }

    Component {
        id: sessionTabComponent

        Column {
            id: sessionTab

            property bool _syncingSpinBoxes: false
            property string _syncedLockCommand: ""

            function _syncIdleAnchors(): void {
                if (root.controller.idleTimesInShell) {
                    root.unregisterSearchAnchor("idleLockTimeout", idleLockRow);
                    root.unregisterSearchAnchor("idleDpmsTimeout", idleDpmsRow);
                } else {
                    root.registerSearchAnchor("idleLockTimeout", idleLockRow);
                    root.registerSearchAnchor("idleDpmsTimeout", idleDpmsRow);
                }
            }

            function _syncSpinEditor(spin: TimeoutSpinBox, targetValue: int): void {
                const prev = sessionTab._syncingSpinBoxes;
                sessionTab._syncingSpinBoxes = true;
                try {
                    spin.value = targetValue;
                    const editor = spin.contentItem as TextInput;
                    if (editor) {
                        editor.text = spin.textFromValue(targetValue, spin.locale);
                        editor.text = Qt.binding(() => spin.displayText);
                    }
                    spin.focus = false;
                } finally {
                    sessionTab._syncingSpinBoxes = prev;
                }
            }

            function _syncAllSpinBoxes(forceSync: bool): void {
                const lockTarget = root.controller.idleLockTimeoutSec;
                if (forceSync || (!idleLockSpin._modifying && idleLockSpin.value !== lockTarget))
                    sessionTab._syncSpinEditor(idleLockSpin, lockTarget);
                const dpmsTarget = root.controller.idleDpmsTimeoutSec;
                if (forceSync || (!idleDpmsSpin._modifying && idleDpmsSpin.value !== dpmsTarget))
                    sessionTab._syncSpinEditor(idleDpmsSpin, dpmsTarget);
            }

            function _syncLockCommandField(forceSync: bool): void {
                const target = root.controller ? root.controller.lockCommand : "";
                if (forceSync) {
                    sessionTab._syncedLockCommand = target;
                    if (lockCommandField.text !== target)
                        lockCommandField.text = target;
                    if (lockCommandField.activeFocus)
                        lockCommandField.focus = false;
                    return;
                }
                if (!lockCommandField._editing && target !== sessionTab._syncedLockCommand) {
                    sessionTab._syncedLockCommand = target;
                    if (lockCommandField.activeFocus && lockCommandField.text !== target)
                        lockCommandField.text = target;
                }
            }

            width: parent ? parent.width : Metrics.pageWidth
            spacing: Metrics.gapSection

            Component.onCompleted: {
                sessionTab._syncedLockCommand = root.controller ? root.controller.lockCommand : "";
                root.registerSearchAnchor("lockCommand", lockCommandRow);
                root.registerSearchAnchor("lockBeforeSleep", lockBeforeSleepRow);
                sessionTab._syncIdleAnchors();
            }
            Component.onDestruction: {
                root.unregisterSearchAnchor("lockCommand", lockCommandRow);
                root.unregisterSearchAnchor("lockBeforeSleep", lockBeforeSleepRow);
                root.unregisterSearchAnchor("idleLockTimeout", idleLockRow);
                root.unregisterSearchAnchor("idleDpmsTimeout", idleDpmsRow);
            }

            Connections {
                target: root.controller

                function onValuesChanged(): void {
                    if (!sessionTab._syncingSpinBoxes)
                        sessionTab._syncAllSpinBoxes(false);
                    sessionTab._syncLockCommandField(false);
                }

                function onDiscardResult(ok: bool): void {
                    if (!ok)
                        return;
                    sessionTab._syncAllSpinBoxes(true);
                    sessionTab._syncLockCommandField(true);
                }

                function onLiveStatusChanged(): void {
                    sessionTab._syncIdleAnchors();
                }
            }

            Item {
                id: idleLockSlotContainer

                objectName: "sessionIdleLockSlotContainer"
                width: parent.width
                visible: root.controller.idleTimesInShell && idleLockSlot.shownCount > 0
                implicitHeight: visible ? idleLockSlot.implicitHeight : 0

                ExtensionSlot {
                    id: idleLockSlot

                    objectName: "sessionIdleLockSlot"
                    width: parent.width
                    settingsApp: root.settingsApp
                    pageId: "phosphor:session"
                    slot: "idle-lock"
                }
            }

            SettingSection {
                id: idleTimeoutsSection

                objectName: "sessionIdleTimeoutsSection"
                width: parent.width
                visible: !root.controller.idleTimesInShell
                text: PhosphorI18n.i18n("When idle")

                SettingGroup {
                    width: parent.width

                    SettingRow {
                        id: idleLockRow

                        objectName: "sessionIdleLockRow"
                        text: PhosphorI18n.i18n("Lock screen")

                        TimeoutSpinBox {
                            id: idleLockSpin

                            objectName: "sessionIdleLockSpin"
                            from: root.controller.minIdleTimeoutSec
                            to: root.controller.maxIdleTimeoutSec
                            Accessible.name: idleLockRow.text
                            onValueModified: {
                                if (sessionTab._syncingSpinBoxes)
                                    return;
                                idleLockSpin._modifying = true;
                                try {
                                    root.controller.idleLockTimeoutSec = idleLockSpin.value;
                                } finally {
                                    idleLockSpin._modifying = false;
                                }
                            }

                            Binding {
                                target: idleLockSpin
                                property: "value"
                                value: root.controller.idleLockTimeoutSec
                                when: !idleLockSpin.activeFocus
                                restoreMode: Binding.RestoreNone
                            }
                        }
                    }

                    SettingRow {
                        id: idleDpmsRow

                        objectName: "sessionIdleDpmsRow"
                        text: PhosphorI18n.i18n("Turn off screens")

                        TimeoutSpinBox {
                            id: idleDpmsSpin

                            objectName: "sessionIdleDpmsSpin"
                            from: root.controller.minIdleTimeoutSec
                            to: root.controller.maxIdleTimeoutSec
                            Accessible.name: idleDpmsRow.text
                            onValueModified: {
                                if (sessionTab._syncingSpinBoxes)
                                    return;
                                idleDpmsSpin._modifying = true;
                                try {
                                    root.controller.idleDpmsTimeoutSec = idleDpmsSpin.value;
                                } finally {
                                    idleDpmsSpin._modifying = false;
                                }
                            }

                            Binding {
                                target: idleDpmsSpin
                                property: "value"
                                value: root.controller.idleDpmsTimeoutSec
                                when: !idleDpmsSpin.activeFocus
                                restoreMode: Binding.RestoreNone
                            }
                        }
                    }
                }
            }

            SettingSection {
                id: lockSection

                objectName: "sessionLockSection"
                width: parent.width
                text: PhosphorI18n.i18n("Lock")

                SettingGroup {
                    width: parent.width

                    SettingRow {
                        id: lockBeforeSleepRow

                        objectName: "sessionLockBeforeSleepRow"
                        text: PhosphorI18n.i18n("Lock before suspend")

                        Style.Switch {
                            id: lockBeforeSleepSwitch

                            objectName: "sessionLockBeforeSleepSwitch"
                            Accessible.name: lockBeforeSleepRow.text
                            onToggled: root.controller.lockBeforeSleep = checked

                            Binding {
                                target: lockBeforeSleepSwitch
                                property: "checked"
                                value: root.controller.lockBeforeSleep
                                restoreMode: Binding.RestoreNone
                            }
                        }
                    }

                    SettingRow {
                        id: lockCommandRow

                        objectName: "sessionLockCommandRow"
                        text: PhosphorI18n.i18n("Lock program")

                        Row {
                            spacing: Metrics.gap

                            Style.TextField {
                                id: lockCommandField

                                property bool _editing: false

                                objectName: "sessionLockCommandField"
                                width: Math.max(120, Math.min(240, lockCommandRow.width - lockNowButton.implicitWidth - Metrics.gap - 120))
                                height: Metrics.controlHeight
                                anchors.verticalCenter: parent.verticalCenter
                                Accessible.name: lockCommandRow.text
                                placeholderText: "lambentctl call lock.lock"
                                onTextEdited: {
                                    lockCommandField._editing = true;
                                    try {
                                        root.controller.lockCommand = text;
                                        sessionTab._syncedLockCommand = root.controller.lockCommand;
                                    } finally {
                                        lockCommandField._editing = false;
                                    }
                                }

                                Binding {
                                    target: lockCommandField
                                    property: "text"
                                    value: root.controller.lockCommand
                                    when: !lockCommandField.activeFocus
                                    restoreMode: Binding.RestoreNone
                                }
                            }

                            Style.Button {
                                id: lockNowButton

                                objectName: "sessionLockNowButton"
                                anchors.verticalCenter: parent.verticalCenter
                                text: PhosphorI18n.i18n("Lock now")
                                icon.name: "lock"
                                enabled: root.controller.ipcConnected
                                onClicked: root.controller.lockNow()
                            }
                        }
                    }
                }
            }
        }
    }
}
