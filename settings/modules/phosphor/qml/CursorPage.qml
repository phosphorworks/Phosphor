// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import Phosphor.Design
import Phosphor.Settings
import Phosphor.Style as Style
import org.phosphor.control as PhosphorControl
import org.phosphor.compositor.controlmodule

SettingsFlickable {
    id: root

    required property QtObject controller
    required property PhosphorControl.ApplicationController settingsApp

    readonly property var _hardwarePolicyOptions: [
        {
            "text": PhosphorI18n.i18n("Automatic (hardware when available)"),
            "value": "auto"
        },
        {
            "text": PhosphorI18n.i18n("Force software cursor"),
            "value": "software"
        }
    ]

    function _indexForValue(options: var, value: string): int {
        if (!options || options.length === 0)
            return -1;
        for (let i = 0; i < options.length; ++i) {
            if (String(options[i].value ?? "") === value)
                return i;
        }
        return 0;
    }

    function _syncSpinEditor(spin: Style.SpinBox): void {
        const editor = spin.contentItem as TextInput;
        if (!editor)
            return;
        const expected = spin.textFromValue(spin.value, spin.locale);
        if (editor.text !== expected)
            editor.text = expected;
        editor.text = Qt.binding(() => spin.displayText);
    }

    pageMargin: 0
    contentWidth: width
    naturalContentHeight: pageColumn.implicitHeight + Metrics.space16

    Connections {
        target: root.controller

        function onValuesChanged(): void {
            root._syncSpinEditor(cursorSizeSpin);
            root._syncSpinEditor(hideInactiveSpin);
        }

        function onDiscardResult(ok: bool): void {
            if (!ok)
                return;
            root._syncSpinEditor(cursorSizeSpin);
            root._syncSpinEditor(hideInactiveSpin);
        }
    }

    TextMetrics {
        id: hideInactiveMaxMetrics

        font: hideInactiveSpin.font
        text: Number(root.controller.maxHideAfterInactiveMs).toLocaleString(hideInactiveSpin.locale, "f", 0)
    }

    TextMetrics {
        id: hideInactiveOffMetrics

        font: hideInactiveSpin.font
        text: hideInactiveSpin._offText
    }

    TextMetrics {
        id: hideInactiveUnitMetrics

        font: hideInactiveSpin.font
        text: hideInactiveSpin._unitText
    }

    Column {
        id: pageColumn

        objectName: "pageColumn"
        x: root.centeredContentX
        width: root.centeredContentWidth
        spacing: Metrics.gapSection

        SettingSection {
            id: cursorAppearanceSection

            objectName: "sectionCursorAppearance"
            text: PhosphorI18n.i18n("Cursor appearance")

            SettingGroup {
                width: parent.width

                SettingRow {
                    id: cursorThemeRow

                    objectName: "rowCursorTheme"
                    text: PhosphorI18n.i18n("Cursor theme")
                    modified: root.controller.theme !== ""
                    onReset: root.controller.theme = ""

                    Component.onCompleted: root.registerSearchAnchor("cursorTheme", cursorThemeRow)
                    Component.onDestruction: root.unregisterSearchAnchor("cursorTheme", cursorThemeRow)

                    Style.ComboBox {
                        id: cursorThemeCombo

                        readonly property var _options: root.controller.themeModel
                        readonly property int _targetIndex: root._indexForValue(_options, root.controller.theme)

                        objectName: "cursorThemeCombo"
                        implicitWidth: Math.min(240, Math.max(160, Math.round(pageColumn.width * 0.42)))
                        Accessible.name: cursorThemeRow.text
                        model: _options.map(o => String(o.text ?? ""))
                        onModelChanged: {
                            if (!popup.visible)
                                currentIndex = _targetIndex;
                        }
                        onActivated: index => {
                            if (index >= 0 && index < _options.length)
                                root.controller.theme = String(_options[index].value);
                        }

                        Binding {
                            target: cursorThemeCombo
                            property: "currentIndex"
                            value: cursorThemeCombo._targetIndex
                            when: !cursorThemeCombo.popup.visible
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: cursorThemeCombo.popup
                            property: "width"
                            value: Math.max(cursorThemeCombo.width, Math.min(300, pageColumn.width - 2 * Metrics.space8))
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: cursorThemeCombo.popup
                            property: "x"
                            value: cursorThemeCombo.width - cursorThemeCombo.popup.width
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: cursorThemeCombo.popup
                            property: "leftMargin"
                            value: Metrics.space8
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: cursorThemeCombo.popup
                            property: "rightMargin"
                            value: Metrics.space8
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: cursorSizeRow

                    objectName: "rowCursorSize"
                    text: PhosphorI18n.i18n("Cursor size")
                    modified: root.controller.size !== 24
                    onReset: {
                        root.controller.size = 24;
                        root._syncSpinEditor(cursorSizeSpin);
                    }

                    Component.onCompleted: root.registerSearchAnchor("cursorSize", cursorSizeRow)
                    Component.onDestruction: root.unregisterSearchAnchor("cursorSize", cursorSizeRow)

                    Style.SpinBox {
                        id: cursorSizeSpin

                        objectName: "cursorSizeSpin"
                        from: root.controller.minSize
                        to: root.controller.maxSize
                        stepSize: 4
                        editable: true
                        suffix: PhosphorI18n.i18nc("pixels unit suffix", "px")
                        Accessible.name: cursorSizeRow.text
                        onValueModified: root.controller.size = value

                        Binding {
                            target: cursorSizeSpin
                            property: "value"
                            value: root.controller.size
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }
            }
        }

        SettingSection {
            id: cursorBehaviorSection

            objectName: "sectionCursorBehavior"
            text: PhosphorI18n.i18n("Visibility and rendering")

            SettingGroup {
                width: parent.width

                SettingRow {
                    id: hideWhenTypingRow

                    objectName: "rowHideWhenTyping"
                    text: PhosphorI18n.i18n("Hide cursor while typing")
                    modified: root.controller.hideWhenTyping
                    onReset: root.controller.hideWhenTyping = false

                    Component.onCompleted: root.registerSearchAnchor("hideWhenTyping", hideWhenTypingRow)
                    Component.onDestruction: root.unregisterSearchAnchor("hideWhenTyping", hideWhenTypingRow)

                    Style.Switch {
                        id: hideWhenTypingSwitch

                        objectName: "hideWhenTypingSwitch"
                        Accessible.name: hideWhenTypingRow.text
                        onToggled: root.controller.hideWhenTyping = checked

                        Binding {
                            target: hideWhenTypingSwitch
                            property: "checked"
                            value: root.controller.hideWhenTyping
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: hideAfterInactiveRow

                    objectName: "rowHideAfterInactiveMs"
                    text: PhosphorI18n.i18n("Hide after inactivity")
                    modified: root.controller.hideAfterInactiveMs !== 0
                    onReset: {
                        root.controller.hideAfterInactiveMs = 0;
                        root._syncSpinEditor(hideInactiveSpin);
                    }

                    Component.onCompleted: root.registerSearchAnchor("hideAfterInactiveMs", hideAfterInactiveRow)
                    Component.onDestruction: root.unregisterSearchAnchor("hideAfterInactiveMs", hideAfterInactiveRow)

                    Style.SpinBox {
                        id: hideInactiveSpin

                        readonly property string _offText: PhosphorI18n.i18n("Off")
                        readonly property string _unitText: PhosphorI18n.i18nc("milliseconds unit suffix", "ms")

                        objectName: "hideInactiveSpin"
                        from: root.controller.minHideAfterInactiveMs
                        to: root.controller.maxHideAfterInactiveMs
                        stepSize: 500
                        editable: true
                        validator: null
                        suffix: value === 0 ? "" : _unitText
                        implicitWidth: Math.max(96, Math.max(hideInactiveMaxMetrics.width + hideInactiveUnitMetrics.width + Metrics.unitGap(_unitText, locale.name), hideInactiveOffMetrics.width) + leftPadding + rightPadding + Metrics.space12)
                        Accessible.name: hideAfterInactiveRow.text
                        textFromValue: (val, loc) => val === 0 ? hideInactiveSpin._offText : Number(val).toLocaleString(loc, "f", 0)
                        valueFromText: (text, loc) => {
                            const trimmed = String(text ?? "").trim();
                            if (trimmed.length === 0 || trimmed.toLowerCase() === hideInactiveSpin._offText.toLowerCase())
                                return 0;
                            const unit = hideInactiveSpin._unitText;
                            const stripped = unit.length > 0 && trimmed.toLowerCase().endsWith(unit.toLowerCase()) ? trimmed.slice(0, trimmed.length - unit.length).trim() : trimmed;
                            try {
                                const parsed = Number.fromLocaleString(loc, stripped);
                                if (Number.isFinite(parsed))
                                    return Math.max(hideInactiveSpin.from, Math.min(hideInactiveSpin.to, Math.round(parsed)));
                            } catch (e) {
                                // Keep the current value when the text cannot be parsed.
                            }
                            return hideInactiveSpin.value;
                        }
                        onValueModified: root.controller.hideAfterInactiveMs = value

                        Connections {
                            target: hideInactiveSpin.contentItem

                            function onEditingFinished(): void {
                                root._syncSpinEditor(hideInactiveSpin);
                            }
                        }

                        Binding {
                            target: hideInactiveSpin
                            property: "value"
                            value: root.controller.hideAfterInactiveMs
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: hardwarePolicyRow

                    objectName: "rowCursorHardwarePolicy"
                    text: PhosphorI18n.i18n("Cursor rendering policy")
                    modified: root.controller.hardwarePolicy !== "auto"
                    onReset: root.controller.hardwarePolicy = "auto"

                    Component.onCompleted: root.registerSearchAnchor("cursorHardwarePolicy", hardwarePolicyRow)
                    Component.onDestruction: root.unregisterSearchAnchor("cursorHardwarePolicy", hardwarePolicyRow)

                    Style.ComboBox {
                        id: hardwarePolicyCombo

                        readonly property int _targetIndex: root._indexForValue(root._hardwarePolicyOptions, root.controller.hardwarePolicy)

                        objectName: "hardwarePolicyCombo"
                        implicitWidth: Math.min(310, Math.max(200, Math.round(pageColumn.width * 0.5)))
                        Accessible.name: hardwarePolicyRow.text
                        model: root._hardwarePolicyOptions.map(o => o.text)
                        onModelChanged: {
                            if (!popup.visible)
                                currentIndex = _targetIndex;
                        }
                        onActivated: index => {
                            if (index >= 0 && index < root._hardwarePolicyOptions.length)
                                root.controller.hardwarePolicy = String(root._hardwarePolicyOptions[index].value);
                        }

                        Binding {
                            target: hardwarePolicyCombo
                            property: "currentIndex"
                            value: hardwarePolicyCombo._targetIndex
                            when: !hardwarePolicyCombo.popup.visible
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: hardwarePolicyCombo.popup
                            property: "width"
                            value: Math.max(hardwarePolicyCombo.width, Math.min(320, pageColumn.width - 2 * Metrics.space8))
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: hardwarePolicyCombo.popup
                            property: "x"
                            value: hardwarePolicyCombo.width - hardwarePolicyCombo.popup.width
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: hardwarePolicyCombo.popup
                            property: "leftMargin"
                            value: Metrics.space8
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: hardwarePolicyCombo.popup
                            property: "rightMargin"
                            value: Metrics.space8
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: shakeToFindRow

                    objectName: "rowShakeToFind"
                    text: PhosphorI18n.i18n("Shake pointer to find")
                    modified: root.controller.shakeToFind
                    onReset: root.controller.shakeToFind = false

                    Component.onCompleted: root.registerSearchAnchor("shakeToFind", shakeToFindRow)
                    Component.onDestruction: root.unregisterSearchAnchor("shakeToFind", shakeToFindRow)

                    Style.Switch {
                        id: shakeToFindSwitch

                        objectName: "shakeToFindSwitch"
                        Accessible.name: shakeToFindRow.text
                        onToggled: root.controller.shakeToFind = checked

                        Binding {
                            target: shakeToFindSwitch
                            property: "checked"
                            value: root.controller.shakeToFind
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }
            }
        }
    }
}
