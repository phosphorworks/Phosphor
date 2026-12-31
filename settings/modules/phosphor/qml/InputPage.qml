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

    property bool _syncingSpinBoxes: false
    property string _newOverrideDraft: ""

    readonly property var _focusPolicyOptions: [
        {
            "text": PhosphorI18n.i18n("Click"),
            "value": "click"
        },
        {
            "text": PhosphorI18n.i18n("Follow mouse"),
            "value": "follow-mouse"
        },
        {
            "text": PhosphorI18n.i18n("Sloppy"),
            "value": "sloppy"
        }
    ]

    readonly property var _focusStealingOptions: [
        {
            "text": PhosphorI18n.i18n("None"),
            "value": "none"
        },
        {
            "text": PhosphorI18n.i18n("Low"),
            "value": "low"
        },
        {
            "text": PhosphorI18n.i18n("Medium"),
            "value": "medium"
        },
        {
            "text": PhosphorI18n.i18n("High"),
            "value": "high"
        },
        {
            "text": PhosphorI18n.i18n("Extreme"),
            "value": "extreme"
        }
    ]

    readonly property var _accelProfileOptions: [
        {
            "text": PhosphorI18n.i18n("Adaptive"),
            "value": "adaptive"
        },
        {
            "text": PhosphorI18n.i18n("Flat"),
            "value": "flat"
        }
    ]

    readonly property var _touchpadScrollMethodOptions: [
        {
            "text": PhosphorI18n.i18n("Two fingers"),
            "value": "two-finger"
        },
        {
            "text": PhosphorI18n.i18n("Edge"),
            "value": "edge"
        },
        {
            "text": PhosphorI18n.i18n("On button down"),
            "value": "on-button-down"
        },
        {
            "text": PhosphorI18n.i18n("None"),
            "value": "none"
        }
    ]

    readonly property var _touchpadClickMethodOptions: [
        {
            "text": PhosphorI18n.i18n("Button areas"),
            "value": "button-areas"
        },
        {
            "text": PhosphorI18n.i18n("Clickfinger"),
            "value": "clickfinger"
        },
        {
            "text": PhosphorI18n.i18n("None"),
            "value": "none"
        }
    ]

    readonly property var _touchpadSendEventsOptions: [
        {
            "text": PhosphorI18n.i18n("Always enabled"),
            "value": "enabled"
        },
        {
            "text": PhosphorI18n.i18n("Disable with external mouse"),
            "value": "disabled-on-external-mouse"
        },
        {
            "text": PhosphorI18n.i18n("Disabled"),
            "value": "disabled"
        }
    ]

    readonly property var _tabletRotationOptions: [
        {
            "text": PhosphorI18n.i18n("0 degrees"),
            "value": 0
        },
        {
            "text": PhosphorI18n.i18n("90 degrees"),
            "value": 90
        },
        {
            "text": PhosphorI18n.i18n("180 degrees"),
            "value": 180
        },
        {
            "text": PhosphorI18n.i18n("270 degrees"),
            "value": 270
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

    function _indexForIntValue(options: var, value: int): int {
        if (!options || options.length === 0)
            return -1;
        for (let i = 0; i < options.length; ++i) {
            if (Number(options[i].value) === value)
                return i;
        }
        return 0;
    }

    function _syncSpinEditor(spin: Style.SpinBox, targetValue: int): void {
        const prev = root._syncingSpinBoxes;
        root._syncingSpinBoxes = true;
        try {
            spin.value = targetValue;
            const editor = spin.contentItem as TextInput;
            if (editor) {
                editor.text = spin.textFromValue(targetValue, spin.locale);
                editor.text = Qt.binding(() => spin.displayText);
            }
            spin.focus = false;
        } finally {
            root._syncingSpinBoxes = prev;
        }
    }

    function _rebindSpinEditor(spin: Style.SpinBox): void {
        const editor = spin.contentItem as TextInput;
        if (!editor)
            return;
        const expected = spin.textFromValue(spin.value, spin.locale);
        if (editor.text !== expected)
            editor.text = expected;
        editor.text = Qt.binding(() => spin.displayText);
    }

    function _syncAllSpinBoxes(forceSync: bool): void {
        const pairs = [
            {
                "spin": ffmDelaySpin,
                "target": root.controller.focusFollowsMouseDelayMs
            },
            {
                "spin": repeatRateSpin,
                "target": root.controller.repeatRate
            },
            {
                "spin": repeatDelaySpin,
                "target": root.controller.repeatDelayMs
            },
            {
                "spin": areaXSpin,
                "target": root.controller.tabletAreaX
            },
            {
                "spin": areaYSpin,
                "target": root.controller.tabletAreaY
            },
            {
                "spin": areaWidthSpin,
                "target": root.controller.tabletAreaWidth
            },
            {
                "spin": areaHeightSpin,
                "target": root.controller.tabletAreaHeight
            }
        ];
        for (let i = 0; i < pairs.length; ++i) {
            const spin = pairs[i].spin;
            const target = pairs[i].target;
            if (forceSync || (!spin._modifying && spin.value !== target))
                root._syncSpinEditor(spin, target);
        }
    }

    function _resyncField(field: Style.TextField, value: string, forceBlur: bool): void {
        if (!field._editing && field.activeFocus && (forceBlur || field.text !== value)) {
            field.text = value;
            if (forceBlur)
                field.focus = false;
        }
    }

    function _syncAllTextFields(forceBlur: bool): void {
        root._resyncField(xkbLayoutField, root.controller.xkbLayout, forceBlur);
        root._resyncField(xkbVariantField, root.controller.xkbVariant, forceBlur);
        root._resyncField(xkbOptionsField, root.controller.xkbOptions, forceBlur);
        root._resyncField(xkbModelField, root.controller.xkbModel, forceBlur);
        root._resyncField(xkbRulesField, root.controller.xkbRules, forceBlur);
        root._resyncField(tabletOutputField, root.controller.tabletOutputName, forceBlur);
        root._resyncField(touchOutputField, root.controller.touchOutputName, forceBlur);
    }

    function _submitNewOverride(): void {
        const trimmed = root._newOverrideDraft.trim();
        if (trimmed.length === 0)
            return;
        root.holdContentHeight();
        root.controller.addDeviceOverride(trimmed);
        root._newOverrideDraft = "";
        newOverrideNameField.text = "";
    }

    pageMargin: 0
    contentWidth: width
    naturalContentHeight: pageColumn.implicitHeight + Metrics.space16

    Connections {
        target: root.controller

        function onValuesChanged(): void {
            if (!root._syncingSpinBoxes)
                root._syncAllSpinBoxes(false);
            root._syncAllTextFields(false);
        }

        function onDiscardResult(ok: bool): void {
            if (!ok)
                return;
            root._syncAllSpinBoxes(true);
            root._syncAllTextFields(true);
            root._newOverrideDraft = "";
            if (newOverrideNameField.activeFocus) {
                newOverrideNameField.text = "";
                newOverrideNameField.focus = false;
            }
        }
    }

    Column {
        id: pageColumn

        objectName: "pageColumn"
        x: root.centeredContentX
        width: root.centeredContentWidth
        spacing: Metrics.gapSection

        SettingSection {
            id: focusSection

            objectName: "sectionFocus"
            text: PhosphorI18n.i18n("Window focus and pointer")

            SettingGroup {
                width: parent.width

                SettingRow {
                    id: focusPolicyRow

                    objectName: "rowFocusPolicy"
                    text: PhosphorI18n.i18n("Focus policy")
                    modified: root.controller.focusPolicy !== "click"
                    onReset: root.controller.focusPolicy = "click"

                    Component.onCompleted: root.registerSearchAnchor("focusPolicy", focusPolicyRow)
                    Component.onDestruction: root.unregisterSearchAnchor("focusPolicy", focusPolicyRow)

                    Segmented {
                        id: focusPolicySegmented

                        objectName: "focusPolicySegmented"
                        label: focusPolicyRow.text
                        options: root._focusPolicyOptions
                        onPicked: pickedValue => root.controller.focusPolicy = String(pickedValue)

                        Binding {
                            target: focusPolicySegmented
                            property: "value"
                            value: root.controller.focusPolicy
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: raiseOnClickRow

                    objectName: "rowRaiseOnClick"
                    text: PhosphorI18n.i18n("Raise on click")
                    modified: !root.controller.raiseOnClick
                    onReset: root.controller.raiseOnClick = true

                    Component.onCompleted: root.registerSearchAnchor("raiseOnClick", raiseOnClickRow)
                    Component.onDestruction: root.unregisterSearchAnchor("raiseOnClick", raiseOnClickRow)

                    Style.Switch {
                        id: raiseOnClickSwitch

                        objectName: "raiseOnClickSwitch"
                        Accessible.name: raiseOnClickRow.text
                        onToggled: root.controller.raiseOnClick = checked

                        Binding {
                            target: raiseOnClickSwitch
                            property: "checked"
                            value: root.controller.raiseOnClick
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: raiseOnFocusRow

                    objectName: "rowRaiseOnFocus"
                    text: PhosphorI18n.i18n("Raise on focus")
                    modified: root.controller.raiseOnFocus
                    onReset: root.controller.raiseOnFocus = false

                    Component.onCompleted: root.registerSearchAnchor("raiseOnFocus", raiseOnFocusRow)
                    Component.onDestruction: root.unregisterSearchAnchor("raiseOnFocus", raiseOnFocusRow)

                    Style.Switch {
                        id: raiseOnFocusSwitch

                        objectName: "raiseOnFocusSwitch"
                        Accessible.name: raiseOnFocusRow.text
                        onToggled: root.controller.raiseOnFocus = checked

                        Binding {
                            target: raiseOnFocusSwitch
                            property: "checked"
                            value: root.controller.raiseOnFocus
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: warpMouseToFocusRow

                    objectName: "rowWarpMouseToFocus"
                    text: PhosphorI18n.i18n("Warp pointer to focused window")
                    modified: root.controller.warpMouseToFocus
                    onReset: root.controller.warpMouseToFocus = false

                    Component.onCompleted: root.registerSearchAnchor("warpMouseToFocus", warpMouseToFocusRow)
                    Component.onDestruction: root.unregisterSearchAnchor("warpMouseToFocus", warpMouseToFocusRow)

                    Style.Switch {
                        id: warpMouseToFocusSwitch

                        objectName: "warpMouseToFocusSwitch"
                        Accessible.name: warpMouseToFocusRow.text
                        onToggled: root.controller.warpMouseToFocus = checked

                        Binding {
                            target: warpMouseToFocusSwitch
                            property: "checked"
                            value: root.controller.warpMouseToFocus
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: ffmDelayRow

                    objectName: "rowFocusFollowsMouseDelayMs"
                    text: PhosphorI18n.i18n("Focus-follows-mouse delay")
                    modified: root.controller.focusFollowsMouseDelayMs !== 0
                    onReset: {
                        root.controller.focusFollowsMouseDelayMs = 0;
                        root._syncSpinEditor(ffmDelaySpin, 0);
                    }

                    Component.onCompleted: root.registerSearchAnchor("focusFollowsMouseDelayMs", ffmDelayRow)
                    Component.onDestruction: root.unregisterSearchAnchor("focusFollowsMouseDelayMs", ffmDelayRow)

                    Style.SpinBox {
                        id: ffmDelaySpin

                        property bool _modifying: false

                        objectName: "ffmDelaySpin"
                        from: root.controller.minFfmDelayMs
                        to: root.controller.maxFfmDelayMs
                        stepSize: 25
                        editable: true
                        suffix: PhosphorI18n.i18nc("milliseconds unit suffix", "ms")
                        Accessible.name: ffmDelayRow.text
                        onValueModified: {
                            if (root._syncingSpinBoxes)
                                return;
                            ffmDelaySpin._modifying = true;
                            try {
                                root.controller.focusFollowsMouseDelayMs = value;
                            } finally {
                                ffmDelaySpin._modifying = false;
                            }
                        }

                        Connections {
                            target: ffmDelaySpin.contentItem

                            function onEditingFinished(): void {
                                root._rebindSpinEditor(ffmDelaySpin);
                            }
                        }

                        Binding {
                            target: ffmDelaySpin
                            property: "value"
                            value: root.controller.focusFollowsMouseDelayMs
                            when: !ffmDelaySpin.activeFocus
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: middleClickPasteRow

                    objectName: "rowMiddleClickPaste"
                    text: PhosphorI18n.i18n("Middle-click paste")
                    modified: !root.controller.middleClickPaste
                    onReset: root.controller.middleClickPaste = true

                    Component.onCompleted: root.registerSearchAnchor("middleClickPaste", middleClickPasteRow)
                    Component.onDestruction: root.unregisterSearchAnchor("middleClickPaste", middleClickPasteRow)

                    Style.Switch {
                        id: middleClickPasteSwitch

                        objectName: "middleClickPasteSwitch"
                        Accessible.name: middleClickPasteRow.text
                        onToggled: root.controller.middleClickPaste = checked

                        Binding {
                            target: middleClickPasteSwitch
                            property: "checked"
                            value: root.controller.middleClickPaste
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: focusStealingRow

                    objectName: "rowFocusStealingPrevention"
                    text: PhosphorI18n.i18n("Focus-stealing prevention")
                    modified: root.controller.focusStealingPrevention !== "low"
                    onReset: root.controller.focusStealingPrevention = "low"

                    Component.onCompleted: root.registerSearchAnchor("focusStealingPrevention", focusStealingRow)
                    Component.onDestruction: root.unregisterSearchAnchor("focusStealingPrevention", focusStealingRow)

                    Style.ComboBox {
                        id: focusStealingCombo

                        readonly property int _targetIndex: root._indexForValue(root._focusStealingOptions, root.controller.focusStealingPrevention)

                        objectName: "focusStealingCombo"
                        implicitWidth: 180
                        Accessible.name: focusStealingRow.text
                        model: root._focusStealingOptions.map(o => o.text)
                        onModelChanged: {
                            if (!popup.visible && count > 0)
                                currentIndex = _targetIndex;
                        }
                        onActivated: index => {
                            if (index >= 0 && index < root._focusStealingOptions.length)
                                root.controller.focusStealingPrevention = String(root._focusStealingOptions[index].value);
                        }

                        Binding {
                            target: focusStealingCombo
                            property: "currentIndex"
                            value: focusStealingCombo._targetIndex
                            when: !focusStealingCombo.popup.visible
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }
            }
        }

        SettingSection {
            id: keyboardSection

            objectName: "sectionKeyboard"
            text: PhosphorI18n.i18n("Keyboard")

            SettingGroup {
                width: parent.width

                SettingRow {
                    id: xkbLayoutRow

                    objectName: "rowXkbLayout"
                    text: PhosphorI18n.i18n("XKB layout")
                    modified: root.controller.xkbLayout !== "us"
                    onReset: {
                        root.controller.xkbLayout = "us";
                        root._resyncField(xkbLayoutField, "us", true);
                    }

                    Component.onCompleted: root.registerSearchAnchor("xkbLayout", xkbLayoutRow)
                    Component.onDestruction: root.unregisterSearchAnchor("xkbLayout", xkbLayoutRow)

                    Style.TextField {
                        id: xkbLayoutField

                        property bool _editing: false

                        objectName: "xkbLayoutField"
                        width: Math.min(220, Math.max(140, Math.round(pageColumn.width * 0.36)))
                        height: Metrics.controlHeight
                        font.family: Metrics.fontMono
                        font.pixelSize: Metrics.textBody
                        Accessible.name: xkbLayoutRow.text
                        placeholderText: "us"
                        onTextEdited: {
                            xkbLayoutField._editing = true;
                            try {
                                root.controller.xkbLayout = text;
                            } finally {
                                xkbLayoutField._editing = false;
                            }
                        }

                        Binding {
                            target: xkbLayoutField
                            property: "text"
                            value: root.controller.xkbLayout
                            when: !xkbLayoutField.activeFocus
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: xkbVariantRow

                    objectName: "rowXkbVariant"
                    text: PhosphorI18n.i18n("XKB variant")
                    modified: root.controller.xkbVariant !== ""
                    onReset: {
                        root.controller.xkbVariant = "";
                        root._resyncField(xkbVariantField, "", true);
                    }

                    Style.TextField {
                        id: xkbVariantField

                        property bool _editing: false

                        objectName: "xkbVariantField"
                        width: Math.min(220, Math.max(140, Math.round(pageColumn.width * 0.36)))
                        height: Metrics.controlHeight
                        font.family: Metrics.fontMono
                        font.pixelSize: Metrics.textBody
                        Accessible.name: xkbVariantRow.text
                        placeholderText: "colemak"
                        onTextEdited: {
                            xkbVariantField._editing = true;
                            try {
                                root.controller.xkbVariant = text;
                            } finally {
                                xkbVariantField._editing = false;
                            }
                        }

                        Binding {
                            target: xkbVariantField
                            property: "text"
                            value: root.controller.xkbVariant
                            when: !xkbVariantField.activeFocus
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: xkbOptionsRow

                    objectName: "rowXkbOptions"
                    text: PhosphorI18n.i18n("XKB options")
                    modified: root.controller.xkbOptions !== ""
                    onReset: {
                        root.controller.xkbOptions = "";
                        root._resyncField(xkbOptionsField, "", true);
                    }

                    Style.TextField {
                        id: xkbOptionsField

                        property bool _editing: false

                        objectName: "xkbOptionsField"
                        width: Math.min(220, Math.max(140, Math.round(pageColumn.width * 0.36)))
                        height: Metrics.controlHeight
                        font.family: Metrics.fontMono
                        font.pixelSize: Metrics.textBody
                        Accessible.name: xkbOptionsRow.text
                        placeholderText: "ctrl:nocaps"
                        onTextEdited: {
                            xkbOptionsField._editing = true;
                            try {
                                root.controller.xkbOptions = text;
                            } finally {
                                xkbOptionsField._editing = false;
                            }
                        }

                        Binding {
                            target: xkbOptionsField
                            property: "text"
                            value: root.controller.xkbOptions
                            when: !xkbOptionsField.activeFocus
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: xkbModelRow

                    objectName: "rowXkbModel"
                    text: PhosphorI18n.i18n("XKB model")
                    modified: root.controller.xkbModel !== ""
                    onReset: {
                        root.controller.xkbModel = "";
                        root._resyncField(xkbModelField, "", true);
                    }

                    Style.TextField {
                        id: xkbModelField

                        property bool _editing: false

                        objectName: "xkbModelField"
                        width: Math.min(220, Math.max(140, Math.round(pageColumn.width * 0.36)))
                        height: Metrics.controlHeight
                        font.family: Metrics.fontMono
                        font.pixelSize: Metrics.textBody
                        Accessible.name: xkbModelRow.text
                        placeholderText: "pc105"
                        onTextEdited: {
                            xkbModelField._editing = true;
                            try {
                                root.controller.xkbModel = text;
                            } finally {
                                xkbModelField._editing = false;
                            }
                        }

                        Binding {
                            target: xkbModelField
                            property: "text"
                            value: root.controller.xkbModel
                            when: !xkbModelField.activeFocus
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: xkbRulesRow

                    objectName: "rowXkbRules"
                    text: PhosphorI18n.i18n("XKB rules")
                    modified: root.controller.xkbRules !== ""
                    onReset: {
                        root.controller.xkbRules = "";
                        root._resyncField(xkbRulesField, "", true);
                    }

                    Style.TextField {
                        id: xkbRulesField

                        property bool _editing: false

                        objectName: "xkbRulesField"
                        width: Math.min(220, Math.max(140, Math.round(pageColumn.width * 0.36)))
                        height: Metrics.controlHeight
                        font.family: Metrics.fontMono
                        font.pixelSize: Metrics.textBody
                        Accessible.name: xkbRulesRow.text
                        placeholderText: "evdev"
                        onTextEdited: {
                            xkbRulesField._editing = true;
                            try {
                                root.controller.xkbRules = text;
                            } finally {
                                xkbRulesField._editing = false;
                            }
                        }

                        Binding {
                            target: xkbRulesField
                            property: "text"
                            value: root.controller.xkbRules
                            when: !xkbRulesField.activeFocus
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: layoutToggleRow

                    objectName: "rowLayoutToggleShortcut"
                    text: PhosphorI18n.i18n("Layout toggle shortcut")
                    modified: root.controller.layoutToggleShortcut !== ""
                    onReset: root.controller.layoutToggleShortcut = ""

                    Component.onCompleted: root.registerSearchAnchor("layoutToggleShortcut", layoutToggleRow)
                    Component.onDestruction: root.unregisterSearchAnchor("layoutToggleShortcut", layoutToggleRow)

                    Style.ComboBox {
                        id: layoutToggleCombo

                        readonly property var _options: root.controller.layoutToggleOptions
                        readonly property int _targetIndex: root._indexForValue(_options, root.controller.layoutToggleShortcut)

                        objectName: "layoutToggleCombo"
                        implicitWidth: Math.min(220, Math.max(160, Math.round(pageColumn.width * 0.38)))
                        Accessible.name: layoutToggleRow.text
                        model: _options.map(o => String(o.text ?? ""))
                        onModelChanged: {
                            if (!popup.visible && count > 0)
                                currentIndex = _targetIndex;
                        }
                        onActivated: index => {
                            if (index >= 0 && index < _options.length)
                                root.controller.layoutToggleShortcut = String(_options[index].value);
                        }

                        Binding {
                            target: layoutToggleCombo
                            property: "currentIndex"
                            value: layoutToggleCombo._targetIndex
                            when: !layoutToggleCombo.popup.visible
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: layoutToggleCombo.popup
                            property: "width"
                            value: Math.max(layoutToggleCombo.width, Math.min(280, pageColumn.width - 2 * Metrics.space8))
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: layoutToggleCombo.popup
                            property: "x"
                            value: layoutToggleCombo.width - layoutToggleCombo.popup.width
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: layoutToggleCombo.popup
                            property: "leftMargin"
                            value: Metrics.space8
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: layoutToggleCombo.popup
                            property: "rightMargin"
                            value: Metrics.space8
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: composeKeyRow

                    objectName: "rowComposeKey"
                    text: PhosphorI18n.i18n("Compose key")
                    modified: root.controller.composeKey !== ""
                    onReset: root.controller.composeKey = ""

                    Component.onCompleted: root.registerSearchAnchor("composeKey", composeKeyRow)
                    Component.onDestruction: root.unregisterSearchAnchor("composeKey", composeKeyRow)

                    Style.ComboBox {
                        id: composeKeyCombo

                        readonly property var _options: root.controller.composeKeyOptions
                        readonly property int _targetIndex: root._indexForValue(_options, root.controller.composeKey)

                        objectName: "composeKeyCombo"
                        implicitWidth: Math.min(220, Math.max(160, Math.round(pageColumn.width * 0.38)))
                        Accessible.name: composeKeyRow.text
                        model: _options.map(o => String(o.text ?? ""))
                        onModelChanged: {
                            if (!popup.visible && count > 0)
                                currentIndex = _targetIndex;
                        }
                        onActivated: index => {
                            if (index >= 0 && index < _options.length)
                                root.controller.composeKey = String(_options[index].value);
                        }

                        Binding {
                            target: composeKeyCombo
                            property: "currentIndex"
                            value: composeKeyCombo._targetIndex
                            when: !composeKeyCombo.popup.visible
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: composeKeyCombo.popup
                            property: "width"
                            value: Math.max(composeKeyCombo.width, Math.min(280, pageColumn.width - 2 * Metrics.space8))
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: composeKeyCombo.popup
                            property: "x"
                            value: composeKeyCombo.width - composeKeyCombo.popup.width
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: composeKeyCombo.popup
                            property: "leftMargin"
                            value: Metrics.space8
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: composeKeyCombo.popup
                            property: "rightMargin"
                            value: Metrics.space8
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: numlockOnStartupRow

                    objectName: "rowNumlockOnStartup"
                    text: PhosphorI18n.i18n("Enable NumLock on startup")
                    modified: root.controller.numlockOnStartup
                    onReset: root.controller.numlockOnStartup = false

                    Component.onCompleted: root.registerSearchAnchor("numlockOnStartup", numlockOnStartupRow)
                    Component.onDestruction: root.unregisterSearchAnchor("numlockOnStartup", numlockOnStartupRow)

                    Style.Switch {
                        id: numlockOnStartupSwitch

                        objectName: "numlockOnStartupSwitch"
                        Accessible.name: numlockOnStartupRow.text
                        onToggled: root.controller.numlockOnStartup = checked

                        Binding {
                            target: numlockOnStartupSwitch
                            property: "checked"
                            value: root.controller.numlockOnStartup
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: perWindowLayoutRow

                    objectName: "rowPerWindowLayout"
                    text: PhosphorI18n.i18n("Per-window keyboard layout")
                    modified: root.controller.perWindowLayout
                    onReset: root.controller.perWindowLayout = false

                    Component.onCompleted: root.registerSearchAnchor("perWindowLayout", perWindowLayoutRow)
                    Component.onDestruction: root.unregisterSearchAnchor("perWindowLayout", perWindowLayoutRow)

                    Style.Switch {
                        id: perWindowLayoutSwitch

                        objectName: "perWindowLayoutSwitch"
                        Accessible.name: perWindowLayoutRow.text
                        onToggled: root.controller.perWindowLayout = checked

                        Binding {
                            target: perWindowLayoutSwitch
                            property: "checked"
                            value: root.controller.perWindowLayout
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: repeatRateRow

                    objectName: "rowRepeatRate"
                    text: PhosphorI18n.i18n("Repeat rate")
                    modified: root.controller.repeatRate !== 25
                    onReset: {
                        root.controller.repeatRate = 25;
                        root._syncSpinEditor(repeatRateSpin, 25);
                    }

                    Component.onCompleted: root.registerSearchAnchor("repeatRate", repeatRateRow)
                    Component.onDestruction: root.unregisterSearchAnchor("repeatRate", repeatRateRow)

                    Style.SpinBox {
                        id: repeatRateSpin

                        property bool _modifying: false

                        objectName: "repeatRateSpin"
                        from: root.controller.minRepeatRate
                        to: root.controller.maxRepeatRate
                        stepSize: 5
                        editable: true
                        suffix: PhosphorI18n.i18nc("characters per second unit suffix", "/s")
                        Accessible.name: repeatRateRow.text
                        onValueModified: {
                            if (root._syncingSpinBoxes)
                                return;
                            repeatRateSpin._modifying = true;
                            try {
                                root.controller.repeatRate = value;
                            } finally {
                                repeatRateSpin._modifying = false;
                            }
                        }

                        Connections {
                            target: repeatRateSpin.contentItem

                            function onEditingFinished(): void {
                                root._rebindSpinEditor(repeatRateSpin);
                            }
                        }

                        Binding {
                            target: repeatRateSpin
                            property: "value"
                            value: root.controller.repeatRate
                            when: !repeatRateSpin.activeFocus
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: repeatDelayRow

                    objectName: "rowRepeatDelayMs"
                    text: PhosphorI18n.i18n("Repeat delay")
                    modified: root.controller.repeatDelayMs !== 600
                    onReset: {
                        root.controller.repeatDelayMs = 600;
                        root._syncSpinEditor(repeatDelaySpin, 600);
                    }

                    Component.onCompleted: root.registerSearchAnchor("repeatDelayMs", repeatDelayRow)
                    Component.onDestruction: root.unregisterSearchAnchor("repeatDelayMs", repeatDelayRow)

                    Style.SpinBox {
                        id: repeatDelaySpin

                        property bool _modifying: false

                        objectName: "repeatDelaySpin"
                        from: root.controller.minRepeatDelayMs
                        to: root.controller.maxRepeatDelayMs
                        stepSize: 25
                        editable: true
                        suffix: PhosphorI18n.i18nc("milliseconds unit suffix", "ms")
                        Accessible.name: repeatDelayRow.text
                        onValueModified: {
                            if (root._syncingSpinBoxes)
                                return;
                            repeatDelaySpin._modifying = true;
                            try {
                                root.controller.repeatDelayMs = value;
                            } finally {
                                repeatDelaySpin._modifying = false;
                            }
                        }

                        Connections {
                            target: repeatDelaySpin.contentItem

                            function onEditingFinished(): void {
                                root._rebindSpinEditor(repeatDelaySpin);
                            }
                        }

                        Binding {
                            target: repeatDelaySpin
                            property: "value"
                            value: root.controller.repeatDelayMs
                            when: !repeatDelaySpin.activeFocus
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }
            }
        }

        SettingSection {
            id: mouseSection

            objectName: "sectionMouse"
            text: PhosphorI18n.i18n("Mouse")

            SettingGroup {
                width: parent.width

                SettingRow {
                    id: mouseAccelSpeedRow

                    objectName: "rowMouseAccelSpeed"
                    text: PhosphorI18n.i18n("Pointer speed")
                    modified: Math.abs(root.controller.mouseAccelSpeed) >= 0.001
                    onReset: root.controller.mouseAccelSpeed = 0.0

                    Component.onCompleted: root.registerSearchAnchor("mouseAccelSpeed", mouseAccelSpeedRow)
                    Component.onDestruction: root.unregisterSearchAnchor("mouseAccelSpeed", mouseAccelSpeedRow)

                    Style.Slider {
                        id: mouseAccelSpeedSlider

                        objectName: "mouseAccelSpeedSlider"
                        from: root.controller.minAccelSpeedPercent
                        to: root.controller.maxAccelSpeedPercent
                        stepSize: 5
                        decimals: 0
                        suffix: "%"
                        Accessible.name: PhosphorI18n.i18n("Mouse pointer speed")
                        onMoved: root.controller.mouseAccelSpeed = Math.round(value) / 100.0

                        Binding {
                            target: mouseAccelSpeedSlider
                            property: "value"
                            value: Math.round(root.controller.mouseAccelSpeed * 100)
                            when: !mouseAccelSpeedSlider.pressed
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: mouseAccelProfileRow

                    objectName: "rowMouseAccelProfile"
                    text: PhosphorI18n.i18n("Acceleration profile")
                    modified: root.controller.mouseAccelProfile !== "adaptive"
                    onReset: root.controller.mouseAccelProfile = "adaptive"

                    Segmented {
                        id: mouseAccelProfileSegmented

                        objectName: "mouseAccelProfileSegmented"
                        label: PhosphorI18n.i18n("Mouse acceleration profile")
                        options: root._accelProfileOptions
                        onPicked: pickedValue => root.controller.mouseAccelProfile = String(pickedValue)

                        Binding {
                            target: mouseAccelProfileSegmented
                            property: "value"
                            value: root.controller.mouseAccelProfile
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: mouseNaturalScrollRow

                    objectName: "rowMouseNaturalScroll"
                    text: PhosphorI18n.i18n("Natural scrolling")
                    modified: root.controller.mouseNaturalScroll
                    onReset: root.controller.mouseNaturalScroll = false

                    Component.onCompleted: root.registerSearchAnchor("mouseNaturalScroll", mouseNaturalScrollRow)
                    Component.onDestruction: root.unregisterSearchAnchor("mouseNaturalScroll", mouseNaturalScrollRow)

                    Style.Switch {
                        id: mouseNaturalScrollSwitch

                        objectName: "mouseNaturalScrollSwitch"
                        Accessible.name: PhosphorI18n.i18n("Mouse natural scrolling")
                        onToggled: root.controller.mouseNaturalScroll = checked

                        Binding {
                            target: mouseNaturalScrollSwitch
                            property: "checked"
                            value: root.controller.mouseNaturalScroll
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: mouseLeftHandedRow

                    objectName: "rowMouseLeftHanded"
                    text: PhosphorI18n.i18n("Left-handed buttons")
                    modified: root.controller.mouseLeftHanded
                    onReset: root.controller.mouseLeftHanded = false

                    Style.Switch {
                        id: mouseLeftHandedSwitch

                        objectName: "mouseLeftHandedSwitch"
                        Accessible.name: PhosphorI18n.i18n("Mouse left-handed buttons")
                        onToggled: root.controller.mouseLeftHanded = checked

                        Binding {
                            target: mouseLeftHandedSwitch
                            property: "checked"
                            value: root.controller.mouseLeftHanded
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: mouseMiddleEmulationRow

                    objectName: "rowMouseMiddleEmulation"
                    text: PhosphorI18n.i18n("Middle-button emulation")
                    modified: root.controller.mouseMiddleEmulation
                    onReset: root.controller.mouseMiddleEmulation = false

                    Style.Switch {
                        id: mouseMiddleEmulationSwitch

                        objectName: "mouseMiddleEmulationSwitch"
                        Accessible.name: PhosphorI18n.i18n("Mouse middle-button emulation")
                        onToggled: root.controller.mouseMiddleEmulation = checked

                        Binding {
                            target: mouseMiddleEmulationSwitch
                            property: "checked"
                            value: root.controller.mouseMiddleEmulation
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: mouseScrollFactorRow

                    objectName: "rowMouseScrollFactor"
                    text: PhosphorI18n.i18n("Scroll speed multiplier")
                    modified: Math.abs(root.controller.mouseScrollFactor - 1.0) >= 0.001
                    onReset: root.controller.mouseScrollFactor = 1.0

                    Style.Slider {
                        id: mouseScrollFactorSlider

                        objectName: "mouseScrollFactorSlider"
                        from: root.controller.minScrollFactorPercent
                        to: root.controller.maxScrollFactorPercent
                        stepSize: 10
                        decimals: 0
                        suffix: "%"
                        Accessible.name: PhosphorI18n.i18n("Mouse scroll speed multiplier")
                        onMoved: root.controller.mouseScrollFactor = Math.round(value) / 100.0

                        Binding {
                            target: mouseScrollFactorSlider
                            property: "value"
                            value: Math.round(root.controller.mouseScrollFactor * 100)
                            when: !mouseScrollFactorSlider.pressed
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }
            }
        }

        SettingSection {
            id: touchpadSection

            objectName: "sectionTouchpad"
            text: PhosphorI18n.i18n("Touchpad")

            SettingGroup {
                width: parent.width

                SettingRow {
                    id: touchpadTapToClickRow

                    objectName: "rowTouchpadTapToClick"
                    text: PhosphorI18n.i18n("Tap to click")
                    modified: !root.controller.touchpadTapToClick
                    onReset: root.controller.touchpadTapToClick = true

                    Component.onCompleted: root.registerSearchAnchor("touchpadTapToClick", touchpadTapToClickRow)
                    Component.onDestruction: root.unregisterSearchAnchor("touchpadTapToClick", touchpadTapToClickRow)

                    Style.Switch {
                        id: touchpadTapToClickSwitch

                        objectName: "touchpadTapToClickSwitch"
                        Accessible.name: touchpadTapToClickRow.text
                        onToggled: root.controller.touchpadTapToClick = checked

                        Binding {
                            target: touchpadTapToClickSwitch
                            property: "checked"
                            value: root.controller.touchpadTapToClick
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: touchpadTapAndDragRow

                    objectName: "rowTouchpadTapAndDrag"
                    text: PhosphorI18n.i18n("Tap and drag")
                    modified: !root.controller.touchpadTapAndDrag
                    onReset: root.controller.touchpadTapAndDrag = true

                    Style.Switch {
                        id: touchpadTapAndDragSwitch

                        objectName: "touchpadTapAndDragSwitch"
                        Accessible.name: touchpadTapAndDragRow.text
                        onToggled: root.controller.touchpadTapAndDrag = checked

                        Binding {
                            target: touchpadTapAndDragSwitch
                            property: "checked"
                            value: root.controller.touchpadTapAndDrag
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: touchpadTapDragLockRow

                    objectName: "rowTouchpadTapDragLock"
                    text: PhosphorI18n.i18n("Tap drag lock")
                    modified: root.controller.touchpadTapDragLock
                    onReset: root.controller.touchpadTapDragLock = false

                    Style.Switch {
                        id: touchpadTapDragLockSwitch

                        objectName: "touchpadTapDragLockSwitch"
                        Accessible.name: touchpadTapDragLockRow.text
                        onToggled: root.controller.touchpadTapDragLock = checked

                        Binding {
                            target: touchpadTapDragLockSwitch
                            property: "checked"
                            value: root.controller.touchpadTapDragLock
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: touchpadNaturalScrollRow

                    objectName: "rowTouchpadNaturalScroll"
                    text: PhosphorI18n.i18n("Natural scrolling")
                    modified: root.controller.touchpadNaturalScroll
                    onReset: root.controller.touchpadNaturalScroll = false

                    Component.onCompleted: root.registerSearchAnchor("touchpadNaturalScroll", touchpadNaturalScrollRow)
                    Component.onDestruction: root.unregisterSearchAnchor("touchpadNaturalScroll", touchpadNaturalScrollRow)

                    Style.Switch {
                        id: touchpadNaturalScrollSwitch

                        objectName: "touchpadNaturalScrollSwitch"
                        Accessible.name: PhosphorI18n.i18n("Touchpad natural scrolling")
                        onToggled: root.controller.touchpadNaturalScroll = checked

                        Binding {
                            target: touchpadNaturalScrollSwitch
                            property: "checked"
                            value: root.controller.touchpadNaturalScroll
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: touchpadDisableWhileTypingRow

                    objectName: "rowTouchpadDisableWhileTyping"
                    text: PhosphorI18n.i18n("Disable while typing")
                    modified: !root.controller.touchpadDisableWhileTyping
                    onReset: root.controller.touchpadDisableWhileTyping = true

                    Component.onCompleted: root.registerSearchAnchor("touchpadDisableWhileTyping", touchpadDisableWhileTypingRow)
                    Component.onDestruction: root.unregisterSearchAnchor("touchpadDisableWhileTyping", touchpadDisableWhileTypingRow)

                    Style.Switch {
                        id: touchpadDisableWhileTypingSwitch

                        objectName: "touchpadDisableWhileTypingSwitch"
                        Accessible.name: PhosphorI18n.i18n("Disable touchpad while typing")
                        onToggled: root.controller.touchpadDisableWhileTyping = checked

                        Binding {
                            target: touchpadDisableWhileTypingSwitch
                            property: "checked"
                            value: root.controller.touchpadDisableWhileTyping
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: touchpadScrollMethodRow

                    objectName: "rowTouchpadScrollMethod"
                    text: PhosphorI18n.i18n("Scroll method")
                    modified: root.controller.touchpadScrollMethod !== "two-finger"
                    onReset: root.controller.touchpadScrollMethod = "two-finger"

                    Style.ComboBox {
                        id: touchpadScrollMethodCombo

                        readonly property int _targetIndex: root._indexForValue(root._touchpadScrollMethodOptions, root.controller.touchpadScrollMethod)

                        objectName: "touchpadScrollMethodCombo"
                        implicitWidth: 180
                        Accessible.name: PhosphorI18n.i18n("Touchpad scroll method")
                        model: root._touchpadScrollMethodOptions.map(o => o.text)
                        onModelChanged: {
                            if (!popup.visible && count > 0)
                                currentIndex = _targetIndex;
                        }
                        onActivated: index => {
                            if (index >= 0 && index < root._touchpadScrollMethodOptions.length)
                                root.controller.touchpadScrollMethod = String(root._touchpadScrollMethodOptions[index].value);
                        }

                        Binding {
                            target: touchpadScrollMethodCombo
                            property: "currentIndex"
                            value: touchpadScrollMethodCombo._targetIndex
                            when: !touchpadScrollMethodCombo.popup.visible
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: touchpadClickMethodRow

                    objectName: "rowTouchpadClickMethod"
                    text: PhosphorI18n.i18n("Click method")
                    modified: root.controller.touchpadClickMethod !== "button-areas"
                    onReset: root.controller.touchpadClickMethod = "button-areas"

                    Style.ComboBox {
                        id: touchpadClickMethodCombo

                        readonly property int _targetIndex: root._indexForValue(root._touchpadClickMethodOptions, root.controller.touchpadClickMethod)

                        objectName: "touchpadClickMethodCombo"
                        implicitWidth: 180
                        Accessible.name: PhosphorI18n.i18n("Touchpad click method")
                        model: root._touchpadClickMethodOptions.map(o => o.text)
                        onModelChanged: {
                            if (!popup.visible && count > 0)
                                currentIndex = _targetIndex;
                        }
                        onActivated: index => {
                            if (index >= 0 && index < root._touchpadClickMethodOptions.length)
                                root.controller.touchpadClickMethod = String(root._touchpadClickMethodOptions[index].value);
                        }

                        Binding {
                            target: touchpadClickMethodCombo
                            property: "currentIndex"
                            value: touchpadClickMethodCombo._targetIndex
                            when: !touchpadClickMethodCombo.popup.visible
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: touchpadAccelSpeedRow

                    objectName: "rowTouchpadAccelSpeed"
                    text: PhosphorI18n.i18n("Touchpad speed")
                    modified: Math.abs(root.controller.touchpadAccelSpeed) >= 0.001
                    onReset: root.controller.touchpadAccelSpeed = 0.0

                    Style.Slider {
                        id: touchpadAccelSpeedSlider

                        objectName: "touchpadAccelSpeedSlider"
                        from: root.controller.minAccelSpeedPercent
                        to: root.controller.maxAccelSpeedPercent
                        stepSize: 5
                        decimals: 0
                        suffix: "%"
                        Accessible.name: touchpadAccelSpeedRow.text
                        onMoved: root.controller.touchpadAccelSpeed = Math.round(value) / 100.0

                        Binding {
                            target: touchpadAccelSpeedSlider
                            property: "value"
                            value: Math.round(root.controller.touchpadAccelSpeed * 100)
                            when: !touchpadAccelSpeedSlider.pressed
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: touchpadSendEventsRow

                    objectName: "rowTouchpadSendEventsMode"
                    text: PhosphorI18n.i18n("Touchpad events")
                    modified: root.controller.touchpadSendEventsMode !== "enabled"
                    onReset: root.controller.touchpadSendEventsMode = "enabled"

                    Style.ComboBox {
                        id: touchpadSendEventsCombo

                        readonly property int _targetIndex: root._indexForValue(root._touchpadSendEventsOptions, root.controller.touchpadSendEventsMode)

                        objectName: "touchpadSendEventsCombo"
                        implicitWidth: Math.min(240, Math.max(170, Math.round(pageColumn.width * 0.42)))
                        Accessible.name: touchpadSendEventsRow.text
                        model: root._touchpadSendEventsOptions.map(o => o.text)
                        onModelChanged: {
                            if (!popup.visible && count > 0)
                                currentIndex = _targetIndex;
                        }
                        onActivated: index => {
                            if (index >= 0 && index < root._touchpadSendEventsOptions.length)
                                root.controller.touchpadSendEventsMode = String(root._touchpadSendEventsOptions[index].value);
                        }

                        Binding {
                            target: touchpadSendEventsCombo
                            property: "currentIndex"
                            value: touchpadSendEventsCombo._targetIndex
                            when: !touchpadSendEventsCombo.popup.visible
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: touchpadSendEventsCombo.popup
                            property: "width"
                            value: Math.max(touchpadSendEventsCombo.width, Math.min(300, pageColumn.width - 2 * Metrics.space8))
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: touchpadSendEventsCombo.popup
                            property: "x"
                            value: touchpadSendEventsCombo.width - touchpadSendEventsCombo.popup.width
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: touchpadSendEventsCombo.popup
                            property: "leftMargin"
                            value: Metrics.space8
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: touchpadSendEventsCombo.popup
                            property: "rightMargin"
                            value: Metrics.space8
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }
            }
        }

        SettingSection {
            id: trackpointTabletTouchSection

            objectName: "sectionTrackpointTabletTouch"
            text: PhosphorI18n.i18n("Trackpoint, tablet, and touch")

            SettingGroup {
                width: parent.width

                SettingRow {
                    id: trackpointAccelSpeedRow

                    objectName: "rowTrackpointAccelSpeed"
                    text: PhosphorI18n.i18n("Trackpoint speed")
                    modified: Math.abs(root.controller.trackpointAccelSpeed) >= 0.001
                    onReset: root.controller.trackpointAccelSpeed = 0.0

                    Style.Slider {
                        id: trackpointAccelSpeedSlider

                        objectName: "trackpointAccelSpeedSlider"
                        from: root.controller.minAccelSpeedPercent
                        to: root.controller.maxAccelSpeedPercent
                        stepSize: 5
                        decimals: 0
                        suffix: "%"
                        Accessible.name: trackpointAccelSpeedRow.text
                        onMoved: root.controller.trackpointAccelSpeed = Math.round(value) / 100.0

                        Binding {
                            target: trackpointAccelSpeedSlider
                            property: "value"
                            value: Math.round(root.controller.trackpointAccelSpeed * 100)
                            when: !trackpointAccelSpeedSlider.pressed
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: trackpointNaturalScrollRow

                    objectName: "rowTrackpointNaturalScroll"
                    text: PhosphorI18n.i18n("Trackpoint natural scrolling")
                    modified: root.controller.trackpointNaturalScroll
                    onReset: root.controller.trackpointNaturalScroll = false

                    Style.Switch {
                        id: trackpointNaturalScrollSwitch

                        objectName: "trackpointNaturalScrollSwitch"
                        Accessible.name: trackpointNaturalScrollRow.text
                        onToggled: root.controller.trackpointNaturalScroll = checked

                        Binding {
                            target: trackpointNaturalScrollSwitch
                            property: "checked"
                            value: root.controller.trackpointNaturalScroll
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: tabletOutputRow

                    objectName: "rowTabletOutputName"
                    text: PhosphorI18n.i18n("Tablet target output")
                    modified: root.controller.tabletOutputName !== ""
                    onReset: {
                        root.controller.tabletOutputName = "";
                        root._resyncField(tabletOutputField, "", true);
                    }

                    Component.onCompleted: root.registerSearchAnchor("tabletOutputName", tabletOutputRow)
                    Component.onDestruction: root.unregisterSearchAnchor("tabletOutputName", tabletOutputRow)

                    Style.TextField {
                        id: tabletOutputField

                        property bool _editing: false

                        objectName: "tabletOutputField"
                        width: Math.min(220, Math.max(140, Math.round(pageColumn.width * 0.36)))
                        height: Metrics.controlHeight
                        font.family: Metrics.fontMono
                        font.pixelSize: Metrics.textBody
                        Accessible.name: tabletOutputRow.text
                        placeholderText: PhosphorI18n.i18n("All outputs")
                        onTextEdited: {
                            tabletOutputField._editing = true;
                            try {
                                root.controller.tabletOutputName = text;
                            } finally {
                                tabletOutputField._editing = false;
                            }
                        }

                        Binding {
                            target: tabletOutputField
                            property: "text"
                            value: root.controller.tabletOutputName
                            when: !tabletOutputField.activeFocus
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: tabletRotationRow

                    objectName: "rowTabletRotation"
                    text: PhosphorI18n.i18n("Tablet rotation")
                    modified: root.controller.tabletRotationDegrees !== 0
                    onReset: root.controller.tabletRotationDegrees = 0

                    Style.ComboBox {
                        id: tabletRotationCombo

                        readonly property int _targetIndex: root._indexForIntValue(root._tabletRotationOptions, root.controller.tabletRotationDegrees)

                        objectName: "tabletRotationCombo"
                        implicitWidth: 160
                        Accessible.name: tabletRotationRow.text
                        model: root._tabletRotationOptions.map(o => o.text)
                        onModelChanged: {
                            if (!popup.visible && count > 0)
                                currentIndex = _targetIndex;
                        }
                        onActivated: index => {
                            if (index >= 0 && index < root._tabletRotationOptions.length)
                                root.controller.tabletRotationDegrees = Number(root._tabletRotationOptions[index].value);
                        }

                        Binding {
                            target: tabletRotationCombo
                            property: "currentIndex"
                            value: tabletRotationCombo._targetIndex
                            when: !tabletRotationCombo.popup.visible
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: tabletLeftHandedRow

                    objectName: "rowTabletLeftHanded"
                    text: PhosphorI18n.i18n("Tablet left-handed mode")
                    modified: root.controller.tabletLeftHanded
                    onReset: root.controller.tabletLeftHanded = false

                    Style.Switch {
                        id: tabletLeftHandedSwitch

                        objectName: "tabletLeftHandedSwitch"
                        Accessible.name: tabletLeftHandedRow.text
                        onToggled: root.controller.tabletLeftHanded = checked

                        Binding {
                            target: tabletLeftHandedSwitch
                            property: "checked"
                            value: root.controller.tabletLeftHanded
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: tabletRelativeModeRow

                    objectName: "rowTabletRelativeMode"
                    text: PhosphorI18n.i18n("Tablet relative mode")
                    modified: root.controller.tabletRelativeMode
                    onReset: root.controller.tabletRelativeMode = false

                    Style.Switch {
                        id: tabletRelativeModeSwitch

                        objectName: "tabletRelativeModeSwitch"
                        Accessible.name: tabletRelativeModeRow.text
                        onToggled: root.controller.tabletRelativeMode = checked

                        Binding {
                            target: tabletRelativeModeSwitch
                            property: "checked"
                            value: root.controller.tabletRelativeMode
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: tabletAreaXRow

                    objectName: "rowTabletAreaX"
                    visible: !root.controller.tabletRelativeMode
                    text: PhosphorI18n.i18n("Tablet area: left edge")
                    modified: root.controller.tabletAreaX !== 0
                    onReset: {
                        root.controller.tabletAreaX = 0;
                        root._syncSpinEditor(areaXSpin, 0);
                    }

                    Component.onCompleted: root.registerSearchAnchor("tabletArea", tabletAreaXRow)
                    Component.onDestruction: root.unregisterSearchAnchor("tabletArea", tabletAreaXRow)

                    Style.SpinBox {
                        id: areaXSpin

                        property bool _modifying: false

                        objectName: "tabletAreaXSpin"
                        from: 0
                        to: 90
                        stepSize: 5
                        editable: true
                        suffix: "%"
                        Accessible.name: tabletAreaXRow.text
                        onValueModified: {
                            if (root._syncingSpinBoxes)
                                return;
                            areaXSpin._modifying = true;
                            try {
                                root.controller.tabletAreaX = value;
                            } finally {
                                areaXSpin._modifying = false;
                            }
                        }

                        Connections {
                            target: areaXSpin.contentItem

                            function onEditingFinished(): void {
                                root._rebindSpinEditor(areaXSpin);
                            }
                        }

                        Binding {
                            target: areaXSpin
                            property: "value"
                            value: root.controller.tabletAreaX
                            when: !areaXSpin.activeFocus
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: tabletAreaYRow

                    objectName: "rowTabletAreaY"
                    visible: !root.controller.tabletRelativeMode
                    text: PhosphorI18n.i18n("Tablet area: top edge")
                    modified: root.controller.tabletAreaY !== 0
                    onReset: {
                        root.controller.tabletAreaY = 0;
                        root._syncSpinEditor(areaYSpin, 0);
                    }

                    Style.SpinBox {
                        id: areaYSpin

                        property bool _modifying: false

                        objectName: "tabletAreaYSpin"
                        from: 0
                        to: 90
                        stepSize: 5
                        editable: true
                        suffix: "%"
                        Accessible.name: tabletAreaYRow.text
                        onValueModified: {
                            if (root._syncingSpinBoxes)
                                return;
                            areaYSpin._modifying = true;
                            try {
                                root.controller.tabletAreaY = value;
                            } finally {
                                areaYSpin._modifying = false;
                            }
                        }

                        Connections {
                            target: areaYSpin.contentItem

                            function onEditingFinished(): void {
                                root._rebindSpinEditor(areaYSpin);
                            }
                        }

                        Binding {
                            target: areaYSpin
                            property: "value"
                            value: root.controller.tabletAreaY
                            when: !areaYSpin.activeFocus
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: tabletAreaWidthRow

                    objectName: "rowTabletAreaWidth"
                    visible: !root.controller.tabletRelativeMode
                    text: PhosphorI18n.i18n("Tablet area: width")
                    modified: root.controller.tabletAreaWidth !== (100 - root.controller.tabletAreaX)
                    onReset: {
                        const target = 100 - root.controller.tabletAreaX;
                        root.controller.tabletAreaWidth = target;
                        root._syncSpinEditor(areaWidthSpin, target);
                    }

                    Style.SpinBox {
                        id: areaWidthSpin

                        property bool _modifying: false

                        objectName: "tabletAreaWidthSpin"
                        from: 10
                        to: 100 - root.controller.tabletAreaX
                        stepSize: 5
                        editable: true
                        suffix: "%"
                        Accessible.name: tabletAreaWidthRow.text
                        onValueModified: {
                            if (root._syncingSpinBoxes)
                                return;
                            areaWidthSpin._modifying = true;
                            try {
                                root.controller.tabletAreaWidth = value;
                            } finally {
                                areaWidthSpin._modifying = false;
                            }
                        }

                        Connections {
                            target: areaWidthSpin.contentItem

                            function onEditingFinished(): void {
                                root._rebindSpinEditor(areaWidthSpin);
                            }
                        }

                        Binding {
                            target: areaWidthSpin
                            property: "value"
                            value: root.controller.tabletAreaWidth
                            when: !areaWidthSpin.activeFocus
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: tabletAreaHeightRow

                    objectName: "rowTabletAreaHeight"
                    visible: !root.controller.tabletRelativeMode
                    text: PhosphorI18n.i18n("Tablet area: height")
                    modified: root.controller.tabletAreaHeight !== (100 - root.controller.tabletAreaY)
                    onReset: {
                        const target = 100 - root.controller.tabletAreaY;
                        root.controller.tabletAreaHeight = target;
                        root._syncSpinEditor(areaHeightSpin, target);
                    }

                    Style.SpinBox {
                        id: areaHeightSpin

                        property bool _modifying: false

                        objectName: "tabletAreaHeightSpin"
                        from: 10
                        to: 100 - root.controller.tabletAreaY
                        stepSize: 5
                        editable: true
                        suffix: "%"
                        Accessible.name: tabletAreaHeightRow.text
                        onValueModified: {
                            if (root._syncingSpinBoxes)
                                return;
                            areaHeightSpin._modifying = true;
                            try {
                                root.controller.tabletAreaHeight = value;
                            } finally {
                                areaHeightSpin._modifying = false;
                            }
                        }

                        Connections {
                            target: areaHeightSpin.contentItem

                            function onEditingFinished(): void {
                                root._rebindSpinEditor(areaHeightSpin);
                            }
                        }

                        Binding {
                            target: areaHeightSpin
                            property: "value"
                            value: root.controller.tabletAreaHeight
                            when: !areaHeightSpin.activeFocus
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: tabletPressureGammaRow

                    objectName: "rowTabletPressureGamma"
                    text: PhosphorI18n.i18n("Tablet pressure gamma")
                    modified: Math.abs(root.controller.tabletPressureGamma - 1.0) >= 0.001
                    onReset: root.controller.tabletPressureGamma = 1.0

                    Style.Slider {
                        id: tabletPressureGammaSlider

                        objectName: "tabletPressureGammaSlider"
                        from: root.controller.minTabletPressureGammaPercent
                        to: root.controller.maxTabletPressureGammaPercent
                        stepSize: 5
                        decimals: 0
                        suffix: "%"
                        Accessible.name: tabletPressureGammaRow.text
                        onMoved: root.controller.tabletPressureGamma = Math.round(value) / 100.0

                        Binding {
                            target: tabletPressureGammaSlider
                            property: "value"
                            value: Math.round(root.controller.tabletPressureGamma * 100)
                            when: !tabletPressureGammaSlider.pressed
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: touchOutputRow

                    objectName: "rowTouchOutputName"
                    text: PhosphorI18n.i18n("Touchscreen target output")
                    modified: root.controller.touchOutputName !== ""
                    onReset: {
                        root.controller.touchOutputName = "";
                        root._resyncField(touchOutputField, "", true);
                    }

                    Style.TextField {
                        id: touchOutputField

                        property bool _editing: false

                        objectName: "touchOutputField"
                        width: Math.min(220, Math.max(140, Math.round(pageColumn.width * 0.36)))
                        height: Metrics.controlHeight
                        font.family: Metrics.fontMono
                        font.pixelSize: Metrics.textBody
                        Accessible.name: touchOutputRow.text
                        placeholderText: PhosphorI18n.i18n("Automatic")
                        onTextEdited: {
                            touchOutputField._editing = true;
                            try {
                                root.controller.touchOutputName = text;
                            } finally {
                                touchOutputField._editing = false;
                            }
                        }

                        Binding {
                            target: touchOutputField
                            property: "text"
                            value: root.controller.touchOutputName
                            when: !touchOutputField.activeFocus
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }
            }
        }

        SettingSection {
            id: deviceOverridesSection

            objectName: "sectionDeviceOverrides"
            text: PhosphorI18n.i18n("Per-device overrides")

            trailing: Style.Button {
                id: refreshDevicesButton

                objectName: "refreshDevicesButton"
                visible: root.controller.connectedDevices.length > 0
                text: PhosphorI18n.i18n("Refresh devices")
                icon.name: "restart"
                Accessible.name: PhosphorI18n.i18n("Refresh connected input devices")
                onClicked: root.controller.refreshDevices()
            }

            SettingGroup {
                width: parent.width

                Item {
                    id: connectedDevicesRow

                    objectName: "rowConnectedDevices"
                    visible: root.controller.connectedDevices.length > 0
                    width: parent.width
                    implicitHeight: Math.max(Metrics.rowHeight, connectedDevicesLayout.implicitHeight + 2 * Metrics.space10)

                    RowLayout {
                        id: connectedDevicesLayout

                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: Metrics.gap

                        Style.ComboBox {
                            id: connectedDeviceCombo

                            readonly property var _devices: root.controller.connectedDevices

                            objectName: "connectedDeviceCombo"
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            Accessible.name: PhosphorI18n.i18n("Connected libinput device")
                            model: _devices.map(d => String(d.name ?? ""))
                            onModelChanged: {
                                if (!popup.visible && count > 0)
                                    currentIndex = Math.max(0, Math.min(currentIndex, count - 1));
                            }

                            Binding {
                                target: connectedDeviceCombo.popup
                                property: "width"
                                value: Math.max(connectedDeviceCombo.width, Math.min(340, pageColumn.width - 2 * Metrics.space8))
                                restoreMode: Binding.RestoreNone
                            }

                            Binding {
                                target: connectedDeviceCombo.popup
                                property: "leftMargin"
                                value: Metrics.space8
                                restoreMode: Binding.RestoreNone
                            }

                            Binding {
                                target: connectedDeviceCombo.popup
                                property: "rightMargin"
                                value: Metrics.space8
                                restoreMode: Binding.RestoreNone
                            }
                        }

                        Style.Button {
                            id: overrideConnectedDeviceButton

                            objectName: "overrideConnectedDeviceButton"
                            text: PhosphorI18n.i18n("Override")
                            icon.name: "plus"
                            Accessible.name: PhosphorI18n.i18n("Add override for selected connected device")
                            enabled: connectedDeviceCombo.currentIndex >= 0 && connectedDeviceCombo.currentIndex < connectedDeviceCombo._devices.length && String(connectedDeviceCombo._devices[connectedDeviceCombo.currentIndex].name ?? "").trim().length > 0
                            onClicked: {
                                const dev = connectedDeviceCombo._devices[connectedDeviceCombo.currentIndex];
                                root.holdContentHeight();
                                root.controller.addDeviceOverride(String(dev.name ?? ""));
                            }
                        }
                    }
                }

                Item {
                    id: addDeviceOverrideRow

                    objectName: "rowDeviceOverrides"
                    width: parent.width
                    implicitHeight: Math.max(Metrics.rowHeight, addOverrideLayout.implicitHeight + 2 * Metrics.space10)

                    Component.onCompleted: root.registerSearchAnchor("deviceOverrides", addDeviceOverrideRow)
                    Component.onDestruction: root.unregisterSearchAnchor("deviceOverrides", addDeviceOverrideRow)

                    Rectangle {
                        width: parent.width
                        height: Metrics.lineWidth
                        color: Theme.line
                        visible: root.controller.connectedDevices.length > 0
                    }

                    RowLayout {
                        id: addOverrideLayout

                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: Metrics.gap

                        Style.TextField {
                            id: newOverrideNameField

                            objectName: "newOverrideNameField"
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            Layout.preferredHeight: Metrics.controlHeight
                            font.family: Metrics.fontMono
                            font.pixelSize: Metrics.textBody
                            Accessible.name: PhosphorI18n.i18n("Device name match")
                            placeholderText: PhosphorI18n.i18n("Match libinput device name...")
                            onTextEdited: root._newOverrideDraft = text
                            onAccepted: root._submitNewOverride()

                            Binding {
                                target: newOverrideNameField
                                property: "text"
                                value: root._newOverrideDraft
                                when: !newOverrideNameField.activeFocus
                                restoreMode: Binding.RestoreNone
                            }
                        }

                        Style.Button {
                            id: addDeviceOverrideButton

                            objectName: "addDeviceOverrideButton"
                            text: PhosphorI18n.i18n("Add")
                            icon.name: "plus"
                            Accessible.name: PhosphorI18n.i18n("Add device override")
                            enabled: root._newOverrideDraft.trim().length > 0
                            onClicked: root._submitNewOverride()
                        }
                    }
                }

                Repeater {
                    model: root.controller.deviceOverrides

                    delegate: Item {
                        id: overrideRow

                        required property int index
                        required property var modelData

                        readonly property string deviceLabel: modelData.matchName || PhosphorI18n.i18n("Unnamed device")

                        objectName: "deviceOverrideRow"
                        width: parent.width
                        implicitHeight: Math.max(Metrics.rowHeight, overrideTitle.implicitHeight + 2 * Metrics.space10)

                        Rectangle {
                            width: parent.width
                            height: Metrics.lineWidth
                            color: Theme.line
                        }

                        Text {
                            id: overrideTitle

                            anchors.left: parent.left
                            anchors.right: overrideActions.left
                            anchors.rightMargin: Metrics.space16
                            anchors.verticalCenter: parent.verticalCenter
                            text: overrideRow.deviceLabel
                            textFormat: Text.PlainText
                            elide: Text.ElideRight
                            color: Theme.text
                            font.family: Metrics.fontUi
                            font.pixelSize: Metrics.textBody
                            font.weight: Metrics.weightBody
                        }

                        Row {
                            id: overrideActions

                            anchors.right: parent.right
                            anchors.verticalCenter: parent.verticalCenter
                            spacing: Metrics.space12

                            Style.CheckBox {
                                id: overrideNaturalScrollCheck

                                objectName: "deviceOverrideNaturalScrollCheck"
                                anchors.verticalCenter: parent.verticalCenter
                                text: PhosphorI18n.i18n("Natural scroll")
                                Accessible.name: PhosphorI18n.i18n("Natural scrolling for %1", overrideRow.deviceLabel)
                                onToggled: {
                                    root.holdContentHeight();
                                    root.controller.updateDeviceOverride(overrideRow.index, {
                                        "naturalScroll": checked
                                    });
                                }

                                Binding {
                                    target: overrideNaturalScrollCheck
                                    property: "checked"
                                    value: Boolean(overrideRow.modelData.naturalScroll)
                                    restoreMode: Binding.RestoreNone
                                }
                            }

                            Style.Button {
                                objectName: "removeDeviceOverrideButton"
                                anchors.verticalCenter: parent.verticalCenter
                                text: PhosphorI18n.i18n("Remove")
                                icon.name: "minus"
                                Accessible.name: PhosphorI18n.i18n("Remove device override %1", overrideRow.deviceLabel)
                                onClicked: {
                                    root.holdContentHeight();
                                    root.controller.removeDeviceOverride(overrideRow.index);
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}
