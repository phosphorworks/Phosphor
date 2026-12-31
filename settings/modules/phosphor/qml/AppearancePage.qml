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

    property var fontFamilyOptions: []
    property var _cachedFontSet: ({})

    readonly property var _fixedWidthOptions: [
        {
            "text": PhosphorI18n.i18n("Default (%1)", "JetBrains Mono"),
            "value": ""
        }
    ].concat(root.fontFamilyOptions)

    readonly property var _subpixelOptions: [
        {
            "text": PhosphorI18n.i18n("RGB"),
            "value": "rgb"
        },
        {
            "text": PhosphorI18n.i18n("BGR"),
            "value": "bgr"
        },
        {
            "text": PhosphorI18n.i18n("Grayscale"),
            "value": "grayscale"
        },
        {
            "text": PhosphorI18n.i18n("Off"),
            "value": "off"
        }
    ]

    readonly property var _hintingOptions: [
        {
            "text": PhosphorI18n.i18n("None"),
            "value": "none"
        },
        {
            "text": PhosphorI18n.i18n("Slight"),
            "value": "slight"
        },
        {
            "text": PhosphorI18n.i18n("Medium"),
            "value": "medium"
        },
        {
            "text": PhosphorI18n.i18n("Full"),
            "value": "full"
        }
    ]

    readonly property var _portalSchemeOptions: [
        {
            "text": PhosphorI18n.i18n("Follow dark mode"),
            "value": "follow"
        },
        {
            "text": PhosphorI18n.i18n("Dark"),
            "value": "dark"
        },
        {
            "text": PhosphorI18n.i18n("Light"),
            "value": "light"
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

    function ensureStagedFontsInModel(): void {
        const extras = [root.controller.fixedWidthFont];
        let changed = false;
        const next = root.fontFamilyOptions.slice();
        const nextSet = Object.assign({}, root._cachedFontSet);
        for (let i = 0; i < extras.length; ++i) {
            const name = String(extras[i] || "").trim();
            if (name.length > 0 && !nextSet[name]) {
                nextSet[name] = true;
                next.push({
                    "text": name,
                    "value": name
                });
                changed = true;
            }
        }
        if (changed) {
            root._cachedFontSet = nextSet;
            root.fontFamilyOptions = next;
        }
    }

    pageMargin: 0
    contentWidth: width
    naturalContentHeight: pageColumn.implicitHeight + Metrics.space16

    Component.onCompleted: {
        const installed = Qt.fontFamilies();
        const opts = [];
        const seen = {};
        const addFont = function (name) {
            if (!name || seen[name])
                return;
            seen[name] = true;
            opts.push({
                "text": name,
                "value": name
            });
        };
        const preferred = ["Manrope", "Inter", "Noto Sans", "IBM Plex Sans", "JetBrains Mono", "Fira Code", "Iosevka", "Noto Sans Mono"];
        for (let i = 0; i < preferred.length; ++i) {
            if (installed.indexOf(preferred[i]) >= 0)
                addFont(preferred[i]);
        }
        for (let i = 0; i < installed.length; ++i)
            addFont(installed[i]);
        root._cachedFontSet = seen;
        root.fontFamilyOptions = opts;
        root.ensureStagedFontsInModel();
    }

    Connections {
        target: root.controller

        function onStateChanged(): void {
            root.ensureStagedFontsInModel();
            root._syncSpinEditor(monoFontSizeSpin);
        }

        function onDiscardResult(ok: bool): void {
            if (!ok)
                return;
            root._syncSpinEditor(monoFontSizeSpin);
        }
    }

    Column {
        id: pageColumn

        objectName: "pageColumn"
        x: root.centeredContentX
        width: root.centeredContentWidth
        spacing: Metrics.gapSection

        SettingSection {
            id: fontsSection

            objectName: "sectionFonts"
            text: PhosphorI18n.i18n("Fonts")

            SettingGroup {
                width: parent.width

                SettingRow {
                    id: fixedWidthFontRow

                    objectName: "rowFixedWidthFont"
                    text: PhosphorI18n.i18n("Fixed-width font")
                    modified: root.controller.fixedWidthFont !== ""
                    onReset: root.controller.fixedWidthFont = ""

                    Component.onCompleted: root.registerSearchAnchor("fixedWidthFont", fixedWidthFontRow)
                    Component.onDestruction: root.unregisterSearchAnchor("fixedWidthFont", fixedWidthFontRow)

                    Style.ComboBox {
                        id: fixedWidthFontCombo

                        readonly property int _targetIndex: root._indexForValue(root._fixedWidthOptions, root.controller.fixedWidthFont)

                        objectName: "fixedWidthFontCombo"
                        implicitWidth: Math.min(240, Math.max(160, Math.round(pageColumn.width * 0.42)))
                        Accessible.name: fixedWidthFontRow.text
                        model: root._fixedWidthOptions.map(o => o.text)
                        onModelChanged: {
                            if (!popup.visible)
                                currentIndex = _targetIndex;
                        }
                        onActivated: index => {
                            if (index >= 0 && index < root._fixedWidthOptions.length)
                                root.controller.fixedWidthFont = String(root._fixedWidthOptions[index].value);
                        }

                        Binding {
                            target: fixedWidthFontCombo
                            property: "currentIndex"
                            value: fixedWidthFontCombo._targetIndex
                            when: !fixedWidthFontCombo.popup.visible
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: fixedWidthFontCombo.popup
                            property: "width"
                            value: Math.max(fixedWidthFontCombo.width, Math.min(300, pageColumn.width - 2 * Metrics.space8))
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: fixedWidthFontCombo.popup
                            property: "x"
                            value: fixedWidthFontCombo.width - fixedWidthFontCombo.popup.width
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: fixedWidthFontCombo.popup
                            property: "leftMargin"
                            value: Metrics.space8
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: fixedWidthFontCombo.popup
                            property: "rightMargin"
                            value: Metrics.space8
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: monoFontSizeRow

                    objectName: "rowFixedWidthFontSize"
                    text: PhosphorI18n.i18n("Fixed-width size")
                    modified: root.controller.fixedWidthFontSize !== 10
                    onReset: {
                        root.controller.fixedWidthFontSize = 10;
                        root._syncSpinEditor(monoFontSizeSpin);
                    }

                    Style.SpinBox {
                        id: monoFontSizeSpin

                        objectName: "monoFontSizeSpin"
                        from: root.controller.minFontSizePt
                        to: root.controller.maxFontSizePt
                        stepSize: 1
                        editable: true
                        suffix: PhosphorI18n.i18nc("points unit suffix", "pt")
                        Accessible.name: PhosphorI18n.i18n("Fixed-width font size")
                        onValueModified: root.controller.fixedWidthFontSize = value

                        Binding {
                            target: monoFontSizeSpin
                            property: "value"
                            value: root.controller.fixedWidthFontSize
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: subpixelRenderingRow

                    objectName: "rowFontRendering"
                    text: PhosphorI18n.i18n("Subpixel rendering")
                    modified: root.controller.subpixelRendering !== "rgb"
                    onReset: root.controller.subpixelRendering = "rgb"

                    Component.onCompleted: root.registerSearchAnchor("fontRendering", subpixelRenderingRow)
                    Component.onDestruction: root.unregisterSearchAnchor("fontRendering", subpixelRenderingRow)

                    Style.ComboBox {
                        id: subpixelCombo

                        readonly property int _targetIndex: root._indexForValue(root._subpixelOptions, root.controller.subpixelRendering)

                        objectName: "subpixelRenderingCombo"
                        implicitWidth: 180
                        Accessible.name: subpixelRenderingRow.text
                        model: root._subpixelOptions.map(o => o.text)
                        onModelChanged: {
                            if (!popup.visible)
                                currentIndex = _targetIndex;
                        }
                        onActivated: index => {
                            if (index >= 0 && index < root._subpixelOptions.length)
                                root.controller.subpixelRendering = String(root._subpixelOptions[index].value);
                        }

                        Binding {
                            target: subpixelCombo
                            property: "currentIndex"
                            value: subpixelCombo._targetIndex
                            when: !subpixelCombo.popup.visible
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: fontHintingRow

                    objectName: "rowFontHinting"
                    text: PhosphorI18n.i18n("Hinting")
                    modified: root.controller.fontHinting !== "slight"
                    onReset: root.controller.fontHinting = "slight"

                    Style.ComboBox {
                        id: hintingCombo

                        readonly property int _targetIndex: root._indexForValue(root._hintingOptions, root.controller.fontHinting)

                        objectName: "fontHintingCombo"
                        implicitWidth: 180
                        Accessible.name: PhosphorI18n.i18n("Font hinting")
                        model: root._hintingOptions.map(o => o.text)
                        onModelChanged: {
                            if (!popup.visible)
                                currentIndex = _targetIndex;
                        }
                        onActivated: index => {
                            if (index >= 0 && index < root._hintingOptions.length)
                                root.controller.fontHinting = String(root._hintingOptions[index].value);
                        }

                        Binding {
                            target: hintingCombo
                            property: "currentIndex"
                            value: hintingCombo._targetIndex
                            when: !hintingCombo.popup.visible
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }
            }
        }

        SettingSection {
            id: iconsSection

            objectName: "sectionIconsAndPortal"
            text: PhosphorI18n.i18n("Icons and portal")

            SettingGroup {
                width: parent.width

                SettingRow {
                    id: iconThemeRow

                    objectName: "rowIconTheme"
                    text: PhosphorI18n.i18n("Icon theme")
                    modified: root.controller.iconTheme !== "breeze-dark"
                    onReset: root.controller.iconTheme = "breeze-dark"

                    Component.onCompleted: root.registerSearchAnchor("iconTheme", iconThemeRow)
                    Component.onDestruction: root.unregisterSearchAnchor("iconTheme", iconThemeRow)

                    Style.ComboBox {
                        id: iconThemeCombo

                        readonly property var _options: root.controller.iconThemeModel
                        readonly property int _targetIndex: root._indexForValue(_options, root.controller.iconTheme)

                        objectName: "iconThemeCombo"
                        implicitWidth: Math.min(240, Math.max(160, Math.round(pageColumn.width * 0.42)))
                        Accessible.name: iconThemeRow.text
                        model: _options.map(o => String(o.text ?? ""))
                        onModelChanged: {
                            if (!popup.visible)
                                currentIndex = _targetIndex;
                        }
                        onActivated: index => {
                            if (index >= 0 && index < _options.length)
                                root.controller.iconTheme = String(_options[index].value);
                        }

                        Binding {
                            target: iconThemeCombo
                            property: "currentIndex"
                            value: iconThemeCombo._targetIndex
                            when: !iconThemeCombo.popup.visible
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: iconThemeCombo.popup
                            property: "width"
                            value: Math.max(iconThemeCombo.width, Math.min(300, pageColumn.width - 2 * Metrics.space8))
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: iconThemeCombo.popup
                            property: "x"
                            value: iconThemeCombo.width - iconThemeCombo.popup.width
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: iconThemeCombo.popup
                            property: "leftMargin"
                            value: Metrics.space8
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: iconThemeCombo.popup
                            property: "rightMargin"
                            value: Metrics.space8
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: portalColorSchemeRow

                    objectName: "rowPortalColorScheme"
                    text: PhosphorI18n.i18n("Portal color scheme")
                    enabled: !root.controller.portalColorSchemeInShell
                    modified: !root.controller.portalColorSchemeInShell && root.controller.portalColorScheme !== "follow"
                    onReset: root.controller.portalColorScheme = "follow"

                    Component.onCompleted: root.registerSearchAnchor("portalColorScheme", portalColorSchemeRow)
                    Component.onDestruction: root.unregisterSearchAnchor("portalColorScheme", portalColorSchemeRow)

                    Style.ComboBox {
                        id: portalColorSchemeCombo

                        readonly property int _targetIndex: root._indexForValue(root._portalSchemeOptions, root.controller.portalColorScheme)

                        objectName: "portalColorSchemeCombo"
                        implicitWidth: 200
                        Accessible.name: portalColorSchemeRow.text
                        model: root._portalSchemeOptions.map(o => o.text)
                        onModelChanged: {
                            if (!popup.visible)
                                currentIndex = _targetIndex;
                        }
                        onActivated: index => {
                            if (index >= 0 && index < root._portalSchemeOptions.length)
                                root.controller.portalColorScheme = String(root._portalSchemeOptions[index].value);
                        }

                        Binding {
                            target: portalColorSchemeCombo
                            property: "currentIndex"
                            value: portalColorSchemeCombo._targetIndex
                            when: !portalColorSchemeCombo.popup.visible
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }
            }
        }
    }
}
