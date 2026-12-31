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

    readonly property var titlebarActionModel: [
        {
            "text": PhosphorI18n.i18n("None"),
            "value": "none"
        },
        {
            "text": PhosphorI18n.i18n("Maximize"),
            "value": "maximize"
        },
        {
            "text": PhosphorI18n.i18n("Shade / roll up"),
            "value": "shade"
        },
        {
            "text": PhosphorI18n.i18n("Minimize"),
            "value": "minimize"
        },
        {
            "text": PhosphorI18n.i18n("Close"),
            "value": "close"
        },
        {
            "text": PhosphorI18n.i18n("Pin on all workspaces"),
            "value": "pin"
        },
        {
            "text": PhosphorI18n.i18n("Lower window"),
            "value": "lower"
        },
        {
            "text": PhosphorI18n.i18n("Toggle fullscreen"),
            "value": "fullscreen"
        }
    ]

    readonly property var floatingPlacementModel: [
        {
            "text": PhosphorI18n.i18n("Cascade"),
            "value": "cascade"
        },
        {
            "text": PhosphorI18n.i18n("Smart (minimal overlap)"),
            "value": "smart"
        },
        {
            "text": PhosphorI18n.i18n("Centered"),
            "value": "centered"
        },
        {
            "text": PhosphorI18n.i18n("Under pointer"),
            "value": "under-cursor"
        }
    ]

    readonly property var titlebarButtonKinds: [
        {
            "text": PhosphorI18n.i18n("Minimize"),
            "value": "minimize"
        },
        {
            "text": PhosphorI18n.i18n("Maximize"),
            "value": "maximize"
        },
        {
            "text": PhosphorI18n.i18n("Close"),
            "value": "close"
        },
        {
            "text": PhosphorI18n.i18n("Pin"),
            "value": "pin"
        },
        {
            "text": PhosphorI18n.i18n("Shade"),
            "value": "shade"
        }
    ]

    property string _addButtonSide: "right"

    function optionIndex(options: var, role: string, targetValue: string): int {
        if (!options)
            return -1;
        for (let i = 0; i < options.length; ++i) {
            const entry = options[i];
            if (entry && String(entry[role]) === targetValue)
                return i;
        }
        return -1;
    }

    function _byteHex(v: real): string {
        const n = Math.max(0, Math.min(255, Math.round(v * 255)));
        return (n < 16 ? "0" : "") + n.toString(16);
    }

    function toHexArgb(c: color): string {
        return "#" + root._byteHex(c.a) + root._byteHex(c.r) + root._byteHex(c.g) + root._byteHex(c.b);
    }

    function buttonLabel(buttonId: string): string {
        if (buttonId === "minimize")
            return PhosphorI18n.i18n("Minimize");
        if (buttonId === "maximize")
            return PhosphorI18n.i18n("Maximize");
        if (buttonId === "close")
            return PhosphorI18n.i18n("Close");
        if (buttonId === "pin")
            return PhosphorI18n.i18n("Pin");
        if (buttonId === "shade")
            return PhosphorI18n.i18n("Shade");
        return buttonId;
    }

    function _syncSpinEditor(spin: Style.SpinBox): void {
        const editor = spin.contentItem as TextInput;
        if (!editor)
            return;
        editor.text = spin.textFromValue(spin.value, spin.locale);
        editor.text = Qt.binding(() => spin.displayText);
    }

    function _syncSpinBoxes(force: bool): void {
        const spins = [titleBarHeightSpin, borderWidthSpin, inactiveBorderWidthSpin, cornerRadiusSpin, dimDurationSpin, shadowRadiusSpin, shadowOffsetXSpin, shadowOffsetYSpin];
        for (let i = 0; i < spins.length; ++i) {
            const spin = spins[i];
            if (force || !spin._modifying)
                root._syncSpinEditor(spin);
        }
    }

    pageMargin: 0
    implicitWidth: Metrics.pageWidth
    implicitHeight: contentColumn.implicitHeight + Metrics.space24
    contentWidth: width
    naturalContentHeight: contentColumn.implicitHeight + Metrics.space24

    Component.onCompleted: {
        root.registerSearchAnchor("decorationMode", decorationModeRow);
        root.registerSearchAnchor("ssdEnabled", ssdEnabledRow);
        root.registerSearchAnchor("compactTitlebar", compactTitlebarRow);
        root.registerSearchAnchor("titleBarHeight", titleBarHeightRow);
        root.registerSearchAnchor("borderWidth", borderWidthRow);
        root.registerSearchAnchor("cornerRadius", cornerRadiusRow);
        root.registerSearchAnchor("decorationTheme", decorationThemeSection);
        root.registerSearchAnchor("titlebarButtons", titlebarButtonsSection);
        root.registerSearchAnchor("windowBehavior", windowBehaviorSection);
        root.registerSearchAnchor("decorationColors", decorationColorsSection);
        root.registerSearchAnchor("shadowEnabled", shadowEnabledRow);
    }
    Component.onDestruction: {
        root.unregisterSearchAnchor("decorationMode", decorationModeRow);
        root.unregisterSearchAnchor("ssdEnabled", ssdEnabledRow);
        root.unregisterSearchAnchor("compactTitlebar", compactTitlebarRow);
        root.unregisterSearchAnchor("titleBarHeight", titleBarHeightRow);
        root.unregisterSearchAnchor("borderWidth", borderWidthRow);
        root.unregisterSearchAnchor("cornerRadius", cornerRadiusRow);
        root.unregisterSearchAnchor("decorationTheme", decorationThemeSection);
        root.unregisterSearchAnchor("titlebarButtons", titlebarButtonsSection);
        root.unregisterSearchAnchor("windowBehavior", windowBehaviorSection);
        root.unregisterSearchAnchor("decorationColors", decorationColorsSection);
        root.unregisterSearchAnchor("shadowEnabled", shadowEnabledRow);
    }

    Connections {
        target: root.controller

        function onValuesChanged(): void {
            root._syncSpinBoxes(false);
            if (!borderPackField._editing && borderPackField.activeFocus)
                borderPackField.text = root.controller.borderPack;
            if (!shadowPackField._editing && shadowPackField.activeFocus)
                shadowPackField.text = root.controller.shadowPack;
        }

        function onDiscardResult(ok: bool): void {
            if (!ok)
                return;
            root._syncSpinBoxes(true);
            if (borderPackField.activeFocus)
                borderPackField.text = root.controller.borderPack;
            if (shadowPackField.activeFocus)
                shadowPackField.text = root.controller.shadowPack;
        }
    }

    component DecorSpinBox: Style.SpinBox {
        id: spin

        property bool _modifying: false

        editable: true

        Connections {
            target: spin.contentItem

            function onEditingFinished(): void {
                root._syncSpinEditor(spin);
            }
        }
    }

    component OptionComboBox: Style.ComboBox {
        id: combo

        property string storedValue: ""
        property real popupMinWidth: 220

        textRole: "text"
        valueRole: "value"
        implicitWidth: Math.min(200, Math.max(150, Math.round(root.centeredContentWidth * 0.34)))
        onModelChanged: {
            if (!combo.popup.visible)
                combo.currentIndex = root.optionIndex(combo.model, combo.valueRole, combo.storedValue);
        }

        Binding {
            target: combo
            property: "currentIndex"
            value: root.optionIndex(combo.model, combo.valueRole, combo.storedValue)
            when: !combo.popup.visible
            restoreMode: Binding.RestoreNone
        }

        Binding {
            target: combo.popup
            property: "width"
            value: Math.max(combo.width, combo.popupMinWidth)
            restoreMode: Binding.RestoreNone
        }

        Binding {
            target: combo.popup
            property: "x"
            value: combo.width - combo.popup.width
            restoreMode: Binding.RestoreNone
        }

        Binding {
            target: combo.popup
            property: "leftMargin"
            value: Metrics.space8
            restoreMode: Binding.RestoreNone
        }

        Binding {
            target: combo.popup
            property: "rightMargin"
            value: Metrics.space8
            restoreMode: Binding.RestoreNone
        }
    }

    component TitlebarChip: Rectangle {
        id: chip

        required property string side
        required property int buttonIndex
        required property int siblingCount
        required property string buttonId

        readonly property string labelText: root.buttonLabel(chip.buttonId)

        objectName: "decorationsTitlebarChip:" + chip.side + ":" + chip.buttonIndex
        implicitWidth: chipRow.implicitWidth + 2 * Metrics.space8
        implicitHeight: chipRow.implicitHeight + Metrics.space6
        radius: Metrics.radiusControl
        color: Theme.tint(Theme.accent, 0.16)
        border.width: Metrics.lineWidth
        border.color: Theme.tint(Theme.accent, 0.4)

        RowLayout {
            id: chipRow

            anchors.centerIn: parent
            spacing: Metrics.space2

            IconButton {
                id: moveLeftBtn

                objectName: "decorationsChipLeft:" + chip.side + ":" + chip.buttonIndex
                visible: chip.buttonIndex > 0
                implicitWidth: Metrics.space24
                implicitHeight: Metrics.space24
                iconSize: Metrics.iconSmall
                iconName: "arrowLeft"
                text: PhosphorI18n.i18n("Move %1 left", chip.labelText)
                onClicked: root.controller.moveTitlebarButton(chip.side, chip.buttonIndex, -1)

                Style.ToolTip {
                    visible: moveLeftBtn.hovered
                    text: moveLeftBtn.text
                }
            }

            Text {
                text: chip.labelText
                textFormat: Text.PlainText
                color: Theme.text
                font.family: Metrics.fontUi
                font.pixelSize: Metrics.textLabel
                font.weight: Metrics.weightStrong
            }

            IconButton {
                id: moveRightBtn

                objectName: "decorationsChipRight:" + chip.side + ":" + chip.buttonIndex
                visible: chip.buttonIndex + 1 < chip.siblingCount
                implicitWidth: Metrics.space24
                implicitHeight: Metrics.space24
                iconSize: Metrics.iconSmall
                iconName: "arrowRight"
                text: PhosphorI18n.i18n("Move %1 right", chip.labelText)
                onClicked: root.controller.moveTitlebarButton(chip.side, chip.buttonIndex, 1)

                Style.ToolTip {
                    visible: moveRightBtn.hovered
                    text: moveRightBtn.text
                }
            }

            IconButton {
                id: flipSideBtn

                objectName: "decorationsChipFlip:" + chip.side + ":" + chip.buttonIndex
                implicitWidth: Metrics.space24
                implicitHeight: Metrics.space24
                iconSize: Metrics.iconSmall
                iconName: "swap"
                text: chip.side === "left" ? PhosphorI18n.i18n("Move %1 to right side", chip.labelText) : PhosphorI18n.i18n("Move %1 to left side", chip.labelText)
                onClicked: root.controller.moveTitlebarButtonToOtherSide(chip.side, chip.buttonIndex)

                Style.ToolTip {
                    visible: flipSideBtn.hovered
                    text: flipSideBtn.text
                }
            }

            IconButton {
                id: removeChipBtn

                objectName: "decorationsChipRemove:" + chip.side + ":" + chip.buttonIndex
                implicitWidth: Metrics.space24
                implicitHeight: Metrics.space24
                iconSize: Metrics.iconSmall
                iconName: "close"
                text: chip.side === "left" ? PhosphorI18n.i18n("Remove %1 from left side", chip.labelText) : PhosphorI18n.i18n("Remove %1 from right side", chip.labelText)
                onClicked: root.controller.removeTitlebarButton(chip.side, chip.buttonIndex)

                Style.ToolTip {
                    visible: removeChipBtn.hovered
                    text: removeChipBtn.text
                }
            }
        }
    }

    ColumnLayout {
        id: contentColumn

        objectName: "decorationsContentColumn"
        x: root.centeredContentX
        width: root.centeredContentWidth
        spacing: Metrics.gapSection

        SettingSection {
            Layout.fillWidth: true
            text: PhosphorI18n.i18n("Window decorations")

            SettingGroup {
                width: parent.width

                SettingRow {
                    id: decorationModeRow

                    objectName: "decorationsModeRow"
                    text: PhosphorI18n.i18n("Decoration mode")

                    Segmented {
                        id: decorationModeSegmented

                        objectName: "decorationsModeSegmented"
                        label: PhosphorI18n.i18n("Decoration mode")
                        options: [
                            {
                                "value": "server",
                                "text": PhosphorI18n.i18n("Server-side")
                            },
                            {
                                "value": "client",
                                "text": PhosphorI18n.i18n("Client-side")
                            },
                            {
                                "value": "auto",
                                "text": PhosphorI18n.i18n("Auto")
                            }
                        ]
                        onPicked: pickedValue => root.controller.decorationMode = String(pickedValue)

                        Binding {
                            target: decorationModeSegmented
                            property: "value"
                            value: root.controller.decorationMode
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: ssdEnabledRow

                    objectName: "decorationsSsdEnabledRow"
                    text: PhosphorI18n.i18n("Enable server-side decorations")

                    Style.Switch {
                        id: ssdEnabledSwitch

                        objectName: "decorationsSsdEnabledSwitch"
                        Accessible.name: PhosphorI18n.i18n("Enable server-side decorations")
                        onToggled: root.controller.ssdEnabled = ssdEnabledSwitch.checked

                        Binding {
                            target: ssdEnabledSwitch
                            property: "checked"
                            value: root.controller.ssdEnabled
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: compactTitlebarRow

                    objectName: "decorationsCompactRow"
                    text: PhosphorI18n.i18n("Compact titlebars")

                    Style.Switch {
                        id: compactTitlebarSwitch

                        objectName: "decorationsCompactSwitch"
                        Accessible.name: PhosphorI18n.i18n("Compact titlebars")
                        onToggled: root.controller.compact = compactTitlebarSwitch.checked

                        Binding {
                            target: compactTitlebarSwitch
                            property: "checked"
                            value: root.controller.compact
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: titleBarHeightRow

                    objectName: "decorationsTitleBarHeightRow"
                    text: PhosphorI18n.i18n("Titlebar height")

                    DecorSpinBox {
                        id: titleBarHeightSpin

                        objectName: "decorationsTitleBarHeightSpin"
                        from: root.controller.minTitleBarHeight
                        to: root.controller.maxTitleBarHeight
                        stepSize: 2
                        suffix: PhosphorI18n.i18nc("pixels unit suffix", "px")
                        Accessible.name: PhosphorI18n.i18n("Titlebar height")
                        onValueModified: {
                            titleBarHeightSpin._modifying = true;
                            try {
                                root.controller.titleBarHeight = titleBarHeightSpin.value;
                            } finally {
                                titleBarHeightSpin._modifying = false;
                            }
                        }

                        Binding {
                            target: titleBarHeightSpin
                            property: "value"
                            value: root.controller.titleBarHeight
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: borderWidthRow

                    objectName: "decorationsBorderWidthRow"
                    text: PhosphorI18n.i18n("Active border width")

                    DecorSpinBox {
                        id: borderWidthSpin

                        objectName: "decorationsBorderWidthSpin"
                        from: root.controller.minBorderWidth
                        to: root.controller.maxBorderWidth
                        stepSize: 1
                        suffix: PhosphorI18n.i18nc("pixels unit suffix", "px")
                        Accessible.name: PhosphorI18n.i18n("Active border width")
                        onValueModified: {
                            borderWidthSpin._modifying = true;
                            try {
                                root.controller.borderWidth = borderWidthSpin.value;
                            } finally {
                                borderWidthSpin._modifying = false;
                            }
                        }

                        Binding {
                            target: borderWidthSpin
                            property: "value"
                            value: root.controller.borderWidth
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: inactiveBorderWidthRow

                    objectName: "decorationsInactiveBorderWidthRow"
                    text: PhosphorI18n.i18n("Inactive border width")

                    DecorSpinBox {
                        id: inactiveBorderWidthSpin

                        objectName: "decorationsInactiveBorderWidthSpin"
                        from: root.controller.minBorderWidth
                        to: root.controller.maxBorderWidth
                        stepSize: 1
                        suffix: PhosphorI18n.i18nc("pixels unit suffix", "px")
                        Accessible.name: PhosphorI18n.i18n("Inactive border width")
                        onValueModified: {
                            inactiveBorderWidthSpin._modifying = true;
                            try {
                                root.controller.inactiveBorderWidth = inactiveBorderWidthSpin.value;
                            } finally {
                                inactiveBorderWidthSpin._modifying = false;
                            }
                        }

                        Binding {
                            target: inactiveBorderWidthSpin
                            property: "value"
                            value: root.controller.inactiveBorderWidth
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: cornerRadiusRow

                    objectName: "decorationsCornerRadiusRow"
                    text: PhosphorI18n.i18n("Corner radius")

                    DecorSpinBox {
                        id: cornerRadiusSpin

                        objectName: "decorationsCornerRadiusSpin"
                        from: root.controller.minCornerRadius
                        to: root.controller.maxCornerRadius
                        stepSize: 1
                        suffix: PhosphorI18n.i18nc("pixels unit suffix", "px")
                        Accessible.name: PhosphorI18n.i18n("Corner radius")
                        onValueModified: {
                            cornerRadiusSpin._modifying = true;
                            try {
                                root.controller.cornerRadius = cornerRadiusSpin.value;
                            } finally {
                                cornerRadiusSpin._modifying = false;
                            }
                        }

                        Binding {
                            target: cornerRadiusSpin
                            property: "value"
                            value: root.controller.cornerRadius
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }
            }
        }

        SettingSection {
            id: decorationThemeSection

            objectName: "decorationsThemeSection"
            Layout.fillWidth: true
            text: PhosphorI18n.i18n("Decoration theme")

            SettingGroup {
                width: parent.width

                SettingRow {
                    id: themePackRow

                    objectName: "decorationsThemePackRow"
                    text: PhosphorI18n.i18n("SVG decoration theme pack")

                    Row {
                        spacing: Metrics.gap

                        OptionComboBox {
                            id: themeCombo

                            objectName: "decorationsThemeCombo"
                            anchors.verticalCenter: parent.verticalCenter
                            textRole: "name"
                            valueRole: "id"
                            popupMinWidth: 240
                            Accessible.name: PhosphorI18n.i18n("SVG decoration theme pack")
                            model: root.controller.availableDecorationThemes
                            storedValue: root.controller.decorationTheme
                            onActivated: root.controller.decorationTheme = String(themeCombo.currentValue)
                        }

                        IconButton {
                            id: refreshThemesButton

                            objectName: "decorationsRefreshThemesButton"
                            anchors.verticalCenter: parent.verticalCenter
                            iconName: "sync"
                            text: PhosphorI18n.i18n("Rescan decoration theme packs")
                            onClicked: root.controller.refreshDecorationThemes()

                            Style.ToolTip {
                                visible: refreshThemesButton.hovered
                                text: PhosphorI18n.i18n("Rescan theme folders")
                            }
                        }
                    }
                }

                SettingRow {
                    id: themePaletteRow

                    objectName: "decorationsThemeFollowsPaletteRow"
                    text: PhosphorI18n.i18n("Follow active color palette")

                    Style.Switch {
                        id: themeFollowsPaletteSwitch

                        objectName: "decorationsThemeFollowsPaletteSwitch"
                        Accessible.name: PhosphorI18n.i18n("Follow active color palette")
                        onToggled: root.controller.themeFollowsPalette = themeFollowsPaletteSwitch.checked

                        Binding {
                            target: themeFollowsPaletteSwitch
                            property: "checked"
                            value: root.controller.themeFollowsPalette
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                Item {
                    objectName: "decorationsThemePathAddRow"
                    width: parent.width
                    visible: root.settingsApp.registry.showAdvanced
                    implicitHeight: visible ? themePathBar.implicitHeight + 2 * Metrics.space10 : 0

                    Rectangle {
                        width: parent.width
                        height: Metrics.lineWidth
                        color: Theme.line
                    }

                    RowLayout {
                        id: themePathBar

                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: Metrics.gap

                        Style.TextField {
                            id: themePathField

                            objectName: "decorationsThemePathField"
                            Layout.fillWidth: true
                            Layout.preferredHeight: Metrics.controlHeight
                            Accessible.name: PhosphorI18n.i18n("Extra decoration theme directory")
                            placeholderText: PhosphorI18n.i18n("/path/to/decorations")
                            onAccepted: {
                                if (addThemePathButton.enabled)
                                    addThemePathButton.clicked();
                            }
                        }

                        Style.Button {
                            id: addThemePathButton

                            objectName: "decorationsAddThemePathButton"
                            text: PhosphorI18n.i18n("Add")
                            icon.name: "plus"
                            Accessible.name: PhosphorI18n.i18n("Add extra decoration theme directory")
                            enabled: themePathField.text.trim().length > 0
                            onClicked: {
                                root.holdContentHeight();
                                if (root.controller.addThemeSearchPath(themePathField.text))
                                    themePathField.text = "";
                            }
                        }
                    }
                }

                Repeater {
                    model: root.controller.themeSearchPaths

                    delegate: SettingRow {
                        id: themePathEntry

                        required property int index
                        required property string modelData

                        objectName: "decorationsThemePathRow:" + themePathEntry.index
                        visible: root.settingsApp.registry.showAdvanced
                        text: themePathEntry.modelData

                        IconButton {
                            id: removeThemePathBtn

                            objectName: "decorationsRemoveThemePathButton:" + themePathEntry.index
                            iconName: "trash"
                            text: PhosphorI18n.i18n("Remove decoration theme path %1", themePathEntry.modelData)
                            onClicked: {
                                root.holdContentHeight();
                                root.controller.removeThemeSearchPath(themePathEntry.index);
                            }

                            Style.ToolTip {
                                visible: removeThemePathBtn.hovered
                                text: removeThemePathBtn.text
                            }
                        }
                    }
                }
            }
        }

        SettingSection {
            id: titlebarButtonsSection

            objectName: "decorationsTitlebarButtonsSection"
            Layout.fillWidth: true
            text: PhosphorI18n.i18n("Titlebar buttons and actions")

            Rectangle {
                id: titlebarPreviewCard

                objectName: "decorationsTitlebarPreview"
                width: parent.width
                implicitHeight: titlebarPreviewRow.implicitHeight + 2 * Metrics.space10
                radius: Metrics.radiusCard
                color: Theme.card
                border.width: Metrics.lineWidth
                border.color: Theme.line
                clip: true

                RowLayout {
                    id: titlebarPreviewRow

                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.verticalCenter: parent.verticalCenter
                    anchors.leftMargin: Metrics.padCard
                    anchors.rightMargin: Metrics.padCard
                    spacing: Metrics.gap

                    Flow {
                        id: leftButtonsFlow

                        readonly property int _leftCount: root.controller.leftButtons.length
                        readonly property int _rightCount: root.controller.rightButtons.length
                        readonly property real _availWidth: Math.max(0, titlebarPreviewRow.width - 96 - 2 * Metrics.gap)

                        visible: _leftCount > 0
                        Layout.maximumWidth: _rightCount > 0 ? Math.max(Metrics.space24 * 4, _availWidth * (_leftCount / Math.max(1, _leftCount + _rightCount))) : Math.max(0, titlebarPreviewRow.width * 0.78)
                        spacing: Metrics.space6

                        Repeater {
                            model: root.controller.leftButtons

                            delegate: TitlebarChip {
                                required property int index
                                required property string modelData

                                side: "left"
                                buttonIndex: index
                                siblingCount: root.controller.leftButtons.length
                                buttonId: modelData
                            }
                        }
                    }

                    Text {
                        Layout.fillWidth: true
                        horizontalAlignment: root.controller.leftButtons.length === 0 && root.controller.rightButtons.length > 0 ? Text.AlignLeft : root.controller.rightButtons.length === 0 && root.controller.leftButtons.length > 0 ? Text.AlignRight : Text.AlignHCenter
                        elide: Text.ElideRight
                        text: PhosphorI18n.i18n("Window Title")
                        textFormat: Text.PlainText
                        color: Theme.muted
                        font.family: Metrics.fontUi
                        font.pixelSize: Metrics.textBody
                        font.weight: Metrics.weightStrong
                    }

                    Flow {
                        id: rightButtonsFlow

                        readonly property int _leftCount: root.controller.leftButtons.length
                        readonly property int _rightCount: root.controller.rightButtons.length
                        readonly property real _availWidth: Math.max(0, titlebarPreviewRow.width - 96 - 2 * Metrics.gap)

                        visible: _rightCount > 0
                        Layout.alignment: Qt.AlignRight
                        Layout.maximumWidth: _leftCount > 0 ? Math.max(Metrics.space24 * 4, _availWidth * (_rightCount / Math.max(1, _leftCount + _rightCount))) : Math.max(0, titlebarPreviewRow.width * 0.78)
                        spacing: Metrics.space6

                        Repeater {
                            model: root.controller.rightButtons

                            delegate: TitlebarChip {
                                required property int index
                                required property string modelData

                                side: "right"
                                buttonIndex: index
                                siblingCount: root.controller.rightButtons.length
                                buttonId: modelData
                            }
                        }
                    }
                }
            }

            SettingGroup {
                width: parent.width

                SettingRow {
                    id: addTitlebarButtonRow

                    objectName: "decorationsAddTitlebarButtonRow"
                    text: PhosphorI18n.i18n("Add titlebar button")

                    Row {
                        spacing: Metrics.gap

                        Segmented {
                            id: addButtonSideSegmented

                            objectName: "decorationsAddButtonSideSegmented"
                            anchors.verticalCenter: parent.verticalCenter
                            label: PhosphorI18n.i18n("Titlebar button side")
                            options: [
                                {
                                    "value": "left",
                                    "text": PhosphorI18n.i18n("Left")
                                },
                                {
                                    "value": "right",
                                    "text": PhosphorI18n.i18n("Right")
                                }
                            ]
                            onPicked: pickedValue => root._addButtonSide = String(pickedValue)

                            Binding {
                                target: addButtonSideSegmented
                                property: "value"
                                value: root._addButtonSide
                                restoreMode: Binding.RestoreNone
                            }
                        }

                        Style.ComboBox {
                            id: addButtonKindCombo

                            objectName: "decorationsAddButtonKindCombo"
                            anchors.verticalCenter: parent.verticalCenter
                            implicitWidth: 120
                            Accessible.name: PhosphorI18n.i18n("Titlebar button type")
                            textRole: "text"
                            valueRole: "value"
                            model: root.titlebarButtonKinds
                            currentIndex: 3
                        }

                        Style.Button {
                            id: addTitlebarBtn

                            objectName: "decorationsAddTitlebarButton"
                            anchors.verticalCenter: parent.verticalCenter
                            text: PhosphorI18n.i18n("Add")
                            icon.name: "plus"
                            Accessible.name: PhosphorI18n.i18n("Add selected titlebar button")
                            onClicked: root.controller.addTitlebarButton(root._addButtonSide, String(addButtonKindCombo.currentValue))
                        }
                    }
                }

                SettingRow {
                    id: doubleClickRow

                    objectName: "decorationsDoubleClickRow"
                    text: PhosphorI18n.i18n("Double-click titlebar")

                    OptionComboBox {
                        id: doubleClickCombo

                        objectName: "decorationsDoubleClickCombo"
                        Accessible.name: PhosphorI18n.i18n("Double-click titlebar action")
                        model: root.titlebarActionModel
                        storedValue: root.controller.titlebarDoubleClick
                        onActivated: root.controller.titlebarDoubleClick = String(doubleClickCombo.currentValue)
                    }
                }

                SettingRow {
                    id: middleClickRow

                    objectName: "decorationsMiddleClickRow"
                    text: PhosphorI18n.i18n("Middle-click titlebar")

                    OptionComboBox {
                        id: middleClickCombo

                        objectName: "decorationsMiddleClickCombo"
                        Accessible.name: PhosphorI18n.i18n("Middle-click titlebar action")
                        model: root.titlebarActionModel
                        storedValue: root.controller.titlebarMiddleClick
                        onActivated: root.controller.titlebarMiddleClick = String(middleClickCombo.currentValue)
                    }
                }

                SettingRow {
                    id: wheelUpRow

                    objectName: "decorationsWheelUpRow"
                    text: PhosphorI18n.i18n("Scroll up on titlebar")

                    OptionComboBox {
                        id: wheelUpCombo

                        objectName: "decorationsWheelUpCombo"
                        Accessible.name: PhosphorI18n.i18n("Scroll up titlebar action")
                        model: root.titlebarActionModel
                        storedValue: root.controller.titlebarWheelUp
                        onActivated: root.controller.titlebarWheelUp = String(wheelUpCombo.currentValue)
                    }
                }

                SettingRow {
                    id: wheelDownRow

                    objectName: "decorationsWheelDownRow"
                    text: PhosphorI18n.i18n("Scroll down on titlebar")

                    OptionComboBox {
                        id: wheelDownCombo

                        objectName: "decorationsWheelDownCombo"
                        Accessible.name: PhosphorI18n.i18n("Scroll down titlebar action")
                        model: root.titlebarActionModel
                        storedValue: root.controller.titlebarWheelDown
                        onActivated: root.controller.titlebarWheelDown = String(wheelDownCombo.currentValue)
                    }
                }
            }
        }

        SettingSection {
            id: windowBehaviorSection

            objectName: "decorationsWindowBehaviorSection"
            Layout.fillWidth: true
            text: PhosphorI18n.i18n("Window behavior")

            SettingGroup {
                width: parent.width

                SettingRow {
                    id: floatingPlacementRow

                    objectName: "decorationsFloatingPlacementRow"
                    text: PhosphorI18n.i18n("Floating window placement")

                    OptionComboBox {
                        id: floatingPlacementCombo

                        objectName: "decorationsFloatingPlacementCombo"
                        popupMinWidth: 230
                        Accessible.name: PhosphorI18n.i18n("Floating window placement")
                        model: root.floatingPlacementModel
                        storedValue: root.controller.floatingPlacement
                        onActivated: root.controller.floatingPlacement = String(floatingPlacementCombo.currentValue)
                    }
                }

                SettingRow {
                    id: resizeBorderRow

                    objectName: "decorationsResizeBorderRow"
                    text: PhosphorI18n.i18n("Invisible resize border")

                    Style.Slider {
                        id: resizeBorderSlider

                        objectName: "decorationsResizeBorderSlider"
                        from: root.controller.minResizeBorderPx
                        to: root.controller.maxResizeBorderPx
                        stepSize: 1
                        suffix: PhosphorI18n.i18nc("pixels unit suffix", "px")
                        Accessible.name: PhosphorI18n.i18n("Invisible resize border")
                        onMoved: root.controller.resizeBorderPx = Math.round(resizeBorderSlider.value)

                        Binding {
                            target: resizeBorderSlider
                            property: "value"
                            value: root.controller.resizeBorderPx
                            when: !resizeBorderSlider.pressed
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: snapResistanceRow

                    objectName: "decorationsSnapResistanceRow"
                    text: PhosphorI18n.i18n("Snap resistance")

                    Style.Slider {
                        id: snapResistanceSlider

                        objectName: "decorationsSnapResistanceSlider"
                        from: root.controller.minSnapResistancePx
                        to: root.controller.maxSnapResistancePx
                        stepSize: 2
                        format: v => Math.round(v) === 0 ? PhosphorI18n.i18n("Off") : PhosphorI18n.i18n("%1 px", Math.round(v))
                        Accessible.name: PhosphorI18n.i18n("Snap resistance")
                        onMoved: root.controller.snapResistancePx = Math.round(snapResistanceSlider.value)

                        Binding {
                            target: snapResistanceSlider
                            property: "value"
                            value: root.controller.snapResistancePx
                            when: !snapResistanceSlider.pressed
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: inactiveDimRow

                    objectName: "decorationsInactiveDimRow"
                    text: PhosphorI18n.i18n("Dim unfocused windows")

                    Style.Slider {
                        id: inactiveDimSlider

                        objectName: "decorationsInactiveDimSlider"
                        from: root.controller.minInactiveDimPercent
                        to: root.controller.maxInactiveDimPercent
                        stepSize: 5
                        format: v => Math.round(v) === 0 ? PhosphorI18n.i18n("Off") : PhosphorI18n.i18n("%1%", Math.round(v))
                        Accessible.name: PhosphorI18n.i18n("Dim unfocused windows")
                        onMoved: root.controller.inactiveDimStrength = Math.round(inactiveDimSlider.value) / 100.0

                        Binding {
                            target: inactiveDimSlider
                            property: "value"
                            value: Math.round(root.controller.inactiveDimStrength * 100)
                            when: !inactiveDimSlider.pressed
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: dimDurationRow

                    objectName: "decorationsDimDurationRow"
                    visible: root.settingsApp.registry.showAdvanced
                    text: PhosphorI18n.i18n("Dimming transition duration")

                    DecorSpinBox {
                        id: dimDurationSpin

                        objectName: "decorationsDimDurationSpin"
                        from: root.controller.minInactiveDimDurationMs
                        to: root.controller.maxInactiveDimDurationMs
                        stepSize: 20
                        suffix: PhosphorI18n.i18nc("milliseconds unit suffix", "ms")
                        Accessible.name: PhosphorI18n.i18n("Dimming transition duration")
                        onValueModified: {
                            dimDurationSpin._modifying = true;
                            try {
                                root.controller.inactiveDimDurationMs = dimDurationSpin.value;
                            } finally {
                                dimDurationSpin._modifying = false;
                            }
                        }

                        Binding {
                            target: dimDurationSpin
                            property: "value"
                            value: root.controller.inactiveDimDurationMs
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }
            }
        }

        SettingSection {
            id: decorationColorsSection

            objectName: "decorationsColorsSection"
            Layout.fillWidth: true
            text: PhosphorI18n.i18n("Titlebar and border colors")

            SettingGroup {
                width: parent.width

                SettingRow {
                    id: activeTitleColorRow

                    objectName: "decorationsActiveTitleColorRow"
                    text: PhosphorI18n.i18n("Active titlebar color")

                    ColorButton {
                        id: activeTitleColorButton

                        objectName: "decorationsActiveTitleColorButton"
                        text: PhosphorI18n.i18n("Active titlebar color")
                        alpha: true
                        onEdited: root.controller.activeTitleColor = root.toHexArgb(activeTitleColorButton.color)

                        Binding {
                            target: activeTitleColorButton
                            property: "color"
                            value: root.controller.activeTitleColor
                            when: !activeTitleColorButton.open
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: inactiveTitleColorRow

                    objectName: "decorationsInactiveTitleColorRow"
                    text: PhosphorI18n.i18n("Inactive titlebar color")

                    ColorButton {
                        id: inactiveTitleColorButton

                        objectName: "decorationsInactiveTitleColorButton"
                        text: PhosphorI18n.i18n("Inactive titlebar color")
                        alpha: true
                        onEdited: root.controller.inactiveTitleColor = root.toHexArgb(inactiveTitleColorButton.color)

                        Binding {
                            target: inactiveTitleColorButton
                            property: "color"
                            value: root.controller.inactiveTitleColor
                            when: !inactiveTitleColorButton.open
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: activeBorderColorRow

                    objectName: "decorationsActiveBorderColorRow"
                    text: PhosphorI18n.i18n("Active border color")

                    ColorButton {
                        id: activeBorderColorButton

                        objectName: "decorationsActiveBorderColorButton"
                        text: PhosphorI18n.i18n("Active border color")
                        alpha: true
                        onEdited: root.controller.activeBorderColor = root.toHexArgb(activeBorderColorButton.color)

                        Binding {
                            target: activeBorderColorButton
                            property: "color"
                            value: root.controller.activeBorderColor
                            when: !activeBorderColorButton.open
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: inactiveBorderColorRow

                    objectName: "decorationsInactiveBorderColorRow"
                    text: PhosphorI18n.i18n("Inactive border color")

                    ColorButton {
                        id: inactiveBorderColorButton

                        objectName: "decorationsInactiveBorderColorButton"
                        text: PhosphorI18n.i18n("Inactive border color")
                        alpha: true
                        onEdited: root.controller.inactiveBorderColor = root.toHexArgb(inactiveBorderColorButton.color)

                        Binding {
                            target: inactiveBorderColorButton
                            property: "color"
                            value: root.controller.inactiveBorderColor
                            when: !inactiveBorderColorButton.open
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }
            }
        }

        SettingSection {
            Layout.fillWidth: true
            text: PhosphorI18n.i18n("Shadows and surface packs")

            SettingGroup {
                width: parent.width

                SettingRow {
                    id: shadowEnabledRow

                    objectName: "decorationsShadowEnabledRow"
                    text: PhosphorI18n.i18n("Window shadows")

                    Style.Switch {
                        id: shadowEnabledSwitch

                        objectName: "decorationsShadowEnabledSwitch"
                        Accessible.name: PhosphorI18n.i18n("Window shadows")
                        onToggled: root.controller.shadowEnabled = shadowEnabledSwitch.checked

                        Binding {
                            target: shadowEnabledSwitch
                            property: "checked"
                            value: root.controller.shadowEnabled
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: shadowRadiusRow

                    objectName: "decorationsShadowRadiusRow"
                    enabled: root.controller.shadowEnabled
                    text: PhosphorI18n.i18n("Shadow radius")

                    DecorSpinBox {
                        id: shadowRadiusSpin

                        objectName: "decorationsShadowRadiusSpin"
                        from: root.controller.minShadowRadius
                        to: root.controller.maxShadowRadius
                        stepSize: 2
                        suffix: PhosphorI18n.i18nc("pixels unit suffix", "px")
                        Accessible.name: PhosphorI18n.i18n("Shadow radius")
                        onValueModified: {
                            shadowRadiusSpin._modifying = true;
                            try {
                                root.controller.shadowRadius = shadowRadiusSpin.value;
                            } finally {
                                shadowRadiusSpin._modifying = false;
                            }
                        }

                        Binding {
                            target: shadowRadiusSpin
                            property: "value"
                            value: root.controller.shadowRadius
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: shadowOffsetXRow

                    objectName: "decorationsShadowOffsetXRow"
                    enabled: root.controller.shadowEnabled
                    text: PhosphorI18n.i18n("Shadow horizontal offset")

                    DecorSpinBox {
                        id: shadowOffsetXSpin

                        objectName: "decorationsShadowOffsetXSpin"
                        from: root.controller.minShadowOffset
                        to: root.controller.maxShadowOffset
                        stepSize: 1
                        suffix: PhosphorI18n.i18nc("pixels unit suffix", "px")
                        Accessible.name: PhosphorI18n.i18n("Shadow horizontal offset")
                        onValueModified: {
                            shadowOffsetXSpin._modifying = true;
                            try {
                                root.controller.shadowOffsetX = shadowOffsetXSpin.value;
                            } finally {
                                shadowOffsetXSpin._modifying = false;
                            }
                        }

                        Binding {
                            target: shadowOffsetXSpin
                            property: "value"
                            value: root.controller.shadowOffsetX
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: shadowOffsetYRow

                    objectName: "decorationsShadowOffsetYRow"
                    enabled: root.controller.shadowEnabled
                    text: PhosphorI18n.i18n("Shadow vertical offset")

                    DecorSpinBox {
                        id: shadowOffsetYSpin

                        objectName: "decorationsShadowOffsetYSpin"
                        from: root.controller.minShadowOffset
                        to: root.controller.maxShadowOffset
                        stepSize: 1
                        suffix: PhosphorI18n.i18nc("pixels unit suffix", "px")
                        Accessible.name: PhosphorI18n.i18n("Shadow vertical offset")
                        onValueModified: {
                            shadowOffsetYSpin._modifying = true;
                            try {
                                root.controller.shadowOffsetY = shadowOffsetYSpin.value;
                            } finally {
                                shadowOffsetYSpin._modifying = false;
                            }
                        }

                        Binding {
                            target: shadowOffsetYSpin
                            property: "value"
                            value: root.controller.shadowOffsetY
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: shadowColorRow

                    objectName: "decorationsShadowColorRow"
                    enabled: root.controller.shadowEnabled
                    text: PhosphorI18n.i18n("Shadow color")

                    ColorButton {
                        id: shadowColorButton

                        objectName: "decorationsShadowColorButton"
                        text: PhosphorI18n.i18n("Shadow color")
                        alpha: true
                        onEdited: root.controller.shadowColor = root.toHexArgb(shadowColorButton.color)

                        Binding {
                            target: shadowColorButton
                            property: "color"
                            value: root.controller.shadowColor
                            when: !shadowColorButton.open
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }
            }

            SettingGroup {
                width: parent.width

                SettingRow {
                    id: borderPackRow

                    objectName: "decorationsBorderPackRow"
                    text: PhosphorI18n.i18n("Border pack")

                    Style.TextField {
                        id: borderPackField

                        property bool _editing: false

                        objectName: "decorationsBorderPackField"
                        width: Math.max(120, Math.min(200, Math.round(root.centeredContentWidth * 0.34)))
                        height: Metrics.controlHeight
                        Accessible.name: PhosphorI18n.i18n("Border pack")
                        onTextEdited: {
                            borderPackField._editing = true;
                            try {
                                root.controller.borderPack = borderPackField.text;
                            } finally {
                                borderPackField._editing = false;
                            }
                        }

                        Binding {
                            target: borderPackField
                            property: "text"
                            value: root.controller.borderPack
                            when: !borderPackField.activeFocus
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: shadowPackRow

                    objectName: "decorationsShadowPackRow"
                    text: PhosphorI18n.i18n("Shadow pack")

                    Style.TextField {
                        id: shadowPackField

                        property bool _editing: false

                        objectName: "decorationsShadowPackField"
                        width: Math.max(120, Math.min(200, Math.round(root.centeredContentWidth * 0.34)))
                        height: Metrics.controlHeight
                        Accessible.name: PhosphorI18n.i18n("Shadow pack")
                        onTextEdited: {
                            shadowPackField._editing = true;
                            try {
                                root.controller.shadowPack = shadowPackField.text;
                            } finally {
                                shadowPackField._editing = false;
                            }
                        }

                        Binding {
                            target: shadowPackField
                            property: "text"
                            value: root.controller.shadowPack
                            when: !shadowPackField.activeFocus
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                Item {
                    width: parent.width
                    implicitHeight: packPathBar.implicitHeight + 2 * Metrics.space10

                    Rectangle {
                        width: parent.width
                        height: Metrics.lineWidth
                        color: Theme.line
                    }

                    RowLayout {
                        id: packPathBar

                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: Metrics.gap

                        Style.TextField {
                            id: packPathField

                            objectName: "decorationsPackPathField"
                            Layout.fillWidth: true
                            Layout.preferredHeight: Metrics.controlHeight
                            Accessible.name: PhosphorI18n.i18n("Extra surface pack directory")
                            placeholderText: PhosphorI18n.i18n("/path/to/surface-packs")
                            onAccepted: {
                                if (addPackPathButton.enabled)
                                    addPackPathButton.clicked();
                            }
                        }

                        Style.Button {
                            id: addPackPathButton

                            objectName: "decorationsAddPackPathButton"
                            text: PhosphorI18n.i18n("Add path")
                            icon.name: "plus"
                            enabled: packPathField.text.trim().length > 0
                            onClicked: {
                                root.holdContentHeight();
                                if (root.controller.addSurfacePackPath(packPathField.text))
                                    packPathField.text = "";
                            }
                        }
                    }
                }

                Repeater {
                    model: root.controller.surfacePackPaths

                    delegate: SettingRow {
                        id: packPathEntry

                        required property int index
                        required property string modelData

                        objectName: "decorationsPackPathRow:" + packPathEntry.index
                        text: packPathEntry.modelData

                        IconButton {
                            id: removePackPathBtn

                            objectName: "decorationsRemovePackPathButton:" + packPathEntry.index
                            iconName: "trash"
                            text: PhosphorI18n.i18n("Remove surface pack path %1", packPathEntry.modelData)
                            onClicked: {
                                root.holdContentHeight();
                                root.controller.removeSurfacePackPath(packPathEntry.index);
                            }

                            Style.ToolTip {
                                visible: removePackPathBtn.hovered
                                text: removePackPathBtn.text
                            }
                        }
                    }
                }
            }
        }
    }
}
