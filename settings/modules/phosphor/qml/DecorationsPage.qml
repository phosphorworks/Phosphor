// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Controls as QQC2
import QtQuick.Dialogs
import QtQuick.Layouts
import org.kde.kirigami as Kirigami
import org.phosphor.control
import org.phosphor.compositor.controlmodule

SettingsFlickable {
    id: root

    required property QtObject controller
    required property ApplicationController settingsApp

    property string _activeColorProp: ""
    property QtObject _historyHoldWindow: null

    function _releaseHistoryHold() {
        const win = root._historyHoldWindow;
        root._historyHoldWindow = null;
        if (win && typeof win.releaseHistoryInput === "function") {
            win.releaseHistoryInput(root);
        }
    }

    function openColorPicker(propName, currentHex, dialogTitle) {
        if (colorDialog.visible) {
            return;
        }
        root._activeColorProp = propName;
        colorDialog.title = dialogTitle;
        colorDialog.selectedColor = currentHex;
        colorDialog.open();
    }

    function toHexArgb(c) {
        function byteHex(v) {
            const n = Math.max(0, Math.min(255, Math.round(v * 255)));
            return (n < 16 ? "0" : "") + n.toString(16);
        }
        return "#" + byteHex(c.a) + byteHex(c.r) + byteHex(c.g) + byteHex(c.b);
    }

    clip: true
    naturalContentHeight: column.implicitHeight
    onVisibleChanged: {
        if (!root.visible && colorDialog.visible) {
            colorDialog.reject();
        }
    }
    Component.onDestruction: root._releaseHistoryHold()

    ColorDialog {
        id: colorDialog

        options: ColorDialog.ShowAlphaChannel
        onVisibleChanged: {
            if (visible) {
                const win = root.Window.window;
                if (win && typeof win.holdHistoryInput === "function") {
                    root._historyHoldWindow = win;
                    win.holdHistoryInput(root);
                }
            } else {
                root._releaseHistoryHold();
            }
        }
        onAccepted: {
            if (root._activeColorProp.length > 0) {
                root.controller[root._activeColorProp] = root.toHexArgb(selectedColor);
                root._activeColorProp = "";
            }
        }
        onRejected: root._activeColorProp = ""
    }

    ColumnLayout {
        id: column

        width: parent.width
        spacing: Kirigami.Units.largeSpacing

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Window decorations")

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                SettingsRow {
                    title: PhosphorI18n.i18n("Decoration mode")
                    description: PhosphorI18n.i18n("Choose server-side, client-side, or automatic window decorations.")
                    searchAnchor: "decorationMode"

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("Decoration mode")
                        textRole: "text"
                        valueRole: "value"
                        model: [
                            {
                                text: PhosphorI18n.i18n("Server-side"),
                                value: "server"
                            },
                            {
                                text: PhosphorI18n.i18n("Client-side"),
                                value: "client"
                            },
                            {
                                text: PhosphorI18n.i18n("Auto"),
                                value: "auto"
                            }
                        ]
                        storedValue: root.controller.decorationMode
                        onActivated: root.controller.decorationMode = currentValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Enable server-side decorations")
                    description: PhosphorI18n.i18n("Draw titlebars and borders for windows that use server-side decorations.")
                    searchAnchor: "ssdEnabled"

                    SettingsSwitch {
                        checked: root.controller.ssdEnabled
                        accessibleName: PhosphorI18n.i18n("Enable server-side decorations")
                        onToggled: newValue => root.controller.ssdEnabled = newValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Compact titlebars")
                    description: PhosphorI18n.i18n("Use the compact 30 px titlebar density when titlebar height is at its default.")
                    searchAnchor: "compactTitlebar"

                    SettingsSwitch {
                        checked: root.controller.compact
                        accessibleName: PhosphorI18n.i18n("Compact titlebars")
                        onToggled: newValue => root.controller.compact = newValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Titlebar height")
                    description: PhosphorI18n.i18n("Height of the compositor titlebar in logical pixels.")
                    searchAnchor: "titleBarHeight"

                    SettingsSpinBox {
                        id: titleBarHeightSpin

                        from: root.controller.minTitleBarHeight
                        to: root.controller.maxTitleBarHeight
                        stepSize: 2
                        unitText: PhosphorI18n.i18nc("pixels unit suffix", "px")
                        accessibleName: PhosphorI18n.i18n("Titlebar height")
                        onValueModified: newValue => root.controller.titleBarHeight = newValue

                        Binding on value {
                            value: root.controller.titleBarHeight
                            when: !titleBarHeightSpin.editing
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Active border width")
                    description: PhosphorI18n.i18n("Width of the focused window border in logical pixels.")
                    searchAnchor: "borderWidth"

                    SettingsSpinBox {
                        id: borderWidthSpin

                        from: root.controller.minBorderWidth
                        to: root.controller.maxBorderWidth
                        stepSize: 1
                        unitText: PhosphorI18n.i18nc("pixels unit suffix", "px")
                        accessibleName: PhosphorI18n.i18n("Active border width")
                        onValueModified: newValue => root.controller.borderWidth = newValue

                        Binding on value {
                            value: root.controller.borderWidth
                            when: !borderWidthSpin.editing
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Inactive border width")
                    description: PhosphorI18n.i18n("Width of the unfocused window border in logical pixels.")

                    SettingsSpinBox {
                        id: inactiveBorderWidthSpin

                        from: root.controller.minBorderWidth
                        to: root.controller.maxBorderWidth
                        stepSize: 1
                        unitText: PhosphorI18n.i18nc("pixels unit suffix", "px")
                        accessibleName: PhosphorI18n.i18n("Inactive border width")
                        onValueModified: newValue => root.controller.inactiveBorderWidth = newValue

                        Binding on value {
                            value: root.controller.inactiveBorderWidth
                            when: !inactiveBorderWidthSpin.editing
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Corner radius")
                    description: PhosphorI18n.i18n("Corner radius for decorated windows in logical pixels.")
                    searchAnchor: "cornerRadius"

                    SettingsSpinBox {
                        id: cornerRadiusSpin

                        from: root.controller.minCornerRadius
                        to: root.controller.maxCornerRadius
                        stepSize: 1
                        unitText: PhosphorI18n.i18nc("pixels unit suffix", "px")
                        accessibleName: PhosphorI18n.i18n("Corner radius")
                        onValueModified: newValue => root.controller.cornerRadius = newValue

                        Binding on value {
                            value: root.controller.cornerRadius
                            when: !cornerRadiusSpin.editing
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }
            }
        }

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Decoration theme")
            searchAnchor: "decorationTheme"

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                SettingsRow {
                    title: PhosphorI18n.i18n("SVG decoration theme pack")
                    description: PhosphorI18n.i18n("Choose the built-in vector chrome or an installed 9-slice SVG decoration theme pack.")

                    RowLayout {
                        spacing: Kirigami.Units.smallSpacing

                        WideComboBox {
                            Layout.preferredWidth: Kirigami.Units.gridUnit * 14
                            Accessible.name: PhosphorI18n.i18n("SVG decoration theme pack")
                            textRole: "name"
                            valueRole: "id"
                            model: root.controller.availableDecorationThemes
                            storedValue: root.controller.decorationTheme
                            onActivated: root.controller.decorationTheme = currentValue
                        }

                        QQC2.Button {
                            icon.name: "view-refresh"
                            Accessible.name: PhosphorI18n.i18n("Rescan decoration theme packs")
                            QQC2.ToolTip.visible: hovered
                            QQC2.ToolTip.text: PhosphorI18n.i18n("Rescan theme folders")
                            onClicked: root.controller.refreshDecorationThemes()
                        }
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Follow active color palette")
                    description: PhosphorI18n.i18n("Substitute theme SVG color tokens with your active decoration palette.")

                    SettingsSwitch {
                        checked: root.controller.themeFollowsPalette
                        accessibleName: PhosphorI18n.i18n("Follow active color palette")
                        onToggled: newValue => root.controller.themeFollowsPalette = newValue
                    }
                }

                SettingsRow {
                    advancedOnly: true
                    advancedMode: root.settingsApp.registry.showAdvanced
                    title: PhosphorI18n.i18n("Extra decoration theme folder")
                    description: PhosphorI18n.i18n("Add a custom directory containing SVG decoration theme packs.")

                    RowLayout {
                        spacing: Kirigami.Units.smallSpacing

                        QQC2.TextField {
                            id: themePathField

                            Layout.preferredWidth: Kirigami.Units.gridUnit * 14
                            Accessible.name: PhosphorI18n.i18n("Extra decoration theme directory")
                            placeholderText: PhosphorI18n.i18n("/path/to/decorations")
                        }

                        QQC2.Button {
                            text: PhosphorI18n.i18n("Add")
                            icon.name: "list-add"
                            Accessible.name: PhosphorI18n.i18n("Add extra decoration theme directory")
                            enabled: themePathField.text.trim().length > 0
                            onClicked: {
                                root.holdContentHeight();
                                if (root.controller.addThemeSearchPath(themePathField.text)) {
                                    themePathField.text = "";
                                }
                            }
                        }
                    }
                }

                Repeater {
                    model: root.controller.themeSearchPaths

                    delegate: SettingsRow {
                        required property int index
                        required property string modelData

                        advancedOnly: true
                        advancedMode: root.settingsApp.registry.showAdvanced
                        title: modelData
                        description: PhosphorI18n.i18n("Additional decoration theme search directory")

                        QQC2.Button {
                            text: PhosphorI18n.i18n("Remove")
                            icon.name: "list-remove"
                            Accessible.name: PhosphorI18n.i18n("Remove decoration theme path %1", modelData)
                            onClicked: {
                                root.holdContentHeight();
                                root.controller.removeThemeSearchPath(index);
                            }
                        }
                    }
                }
            }
        }

        SettingsCard {
            id: titlebarButtonsCard

            readonly property var titlebarActionModel: [
                {
                    text: PhosphorI18n.i18n("None"),
                    value: "none"
                },
                {
                    text: PhosphorI18n.i18n("Maximize"),
                    value: "maximize"
                },
                {
                    text: PhosphorI18n.i18n("Shade / roll up"),
                    value: "shade"
                },
                {
                    text: PhosphorI18n.i18n("Minimize"),
                    value: "minimize"
                },
                {
                    text: PhosphorI18n.i18n("Close"),
                    value: "close"
                },
                {
                    text: PhosphorI18n.i18n("Pin on all workspaces"),
                    value: "pin"
                },
                {
                    text: PhosphorI18n.i18n("Lower window"),
                    value: "lower"
                },
                {
                    text: PhosphorI18n.i18n("Toggle fullscreen"),
                    value: "fullscreen"
                }
            ]

            function buttonLabel(id) {
                if (id === "minimize") {
                    return PhosphorI18n.i18n("Minimize");
                }
                if (id === "maximize") {
                    return PhosphorI18n.i18n("Maximize");
                }
                if (id === "close") {
                    return PhosphorI18n.i18n("Close");
                }
                if (id === "pin") {
                    return PhosphorI18n.i18n("Pin");
                }
                if (id === "shade") {
                    return PhosphorI18n.i18n("Shade");
                }
                return id;
            }

            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Titlebar buttons and actions")
            searchAnchor: "titlebarButtons"

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                Rectangle {
                    Layout.fillWidth: true
                    Layout.leftMargin: Kirigami.Units.largeSpacing
                    Layout.rightMargin: Kirigami.Units.largeSpacing
                    implicitHeight: titlebarPreviewRow.implicitHeight + Kirigami.Units.smallSpacing * 2
                    radius: Kirigami.Units.cornerRadius
                    clip: true
                    color: Qt.alpha(Kirigami.Theme.alternateBackgroundColor, 0.85)
                    border.width: 1
                    border.color: Qt.alpha(Kirigami.Theme.textColor, 0.18)

                    RowLayout {
                        id: titlebarPreviewRow

                        anchors.fill: parent
                        anchors.margins: Kirigami.Units.smallSpacing
                        spacing: Kirigami.Units.smallSpacing

                        Flow {
                            Layout.fillWidth: true
                            Layout.maximumWidth: titlebarPreviewRow.width * 0.42
                            spacing: Kirigami.Units.smallSpacing

                            Repeater {
                                model: root.controller.leftButtons

                                delegate: Rectangle {
                                    required property int index
                                    required property string modelData

                                    implicitWidth: leftChipRow.implicitWidth + Kirigami.Units.smallSpacing * 2
                                    implicitHeight: leftChipRow.implicitHeight + Kirigami.Units.smallSpacing
                                    radius: Kirigami.Units.cornerRadius
                                    color: Qt.alpha(Kirigami.Theme.highlightColor, 0.18)
                                    border.width: 1
                                    border.color: Qt.alpha(Kirigami.Theme.highlightColor, 0.45)

                                    RowLayout {
                                        id: leftChipRow

                                        anchors.centerIn: parent
                                        spacing: Kirigami.Units.smallSpacing / 2

                                        QQC2.ToolButton {
                                            visible: index > 0
                                            implicitWidth: Kirigami.Units.iconSizes.small + Kirigami.Units.smallSpacing
                                            implicitHeight: Kirigami.Units.iconSizes.small + Kirigami.Units.smallSpacing
                                            icon.name: "arrow-left"
                                            Accessible.name: PhosphorI18n.i18n("Move %1 left", titlebarButtonsCard.buttonLabel(modelData))
                                            onClicked: root.controller.moveTitlebarButton("left", index, -1)
                                        }

                                        QQC2.Label {
                                            text: titlebarButtonsCard.buttonLabel(modelData)
                                            font: Kirigami.Theme.smallFont
                                        }

                                        QQC2.ToolButton {
                                            visible: index + 1 < root.controller.leftButtons.length
                                            implicitWidth: Kirigami.Units.iconSizes.small + Kirigami.Units.smallSpacing
                                            implicitHeight: Kirigami.Units.iconSizes.small + Kirigami.Units.smallSpacing
                                            icon.name: "arrow-right"
                                            Accessible.name: PhosphorI18n.i18n("Move %1 right", titlebarButtonsCard.buttonLabel(modelData))
                                            onClicked: root.controller.moveTitlebarButton("left", index, 1)
                                        }

                                        QQC2.ToolButton {
                                            implicitWidth: Kirigami.Units.iconSizes.small + Kirigami.Units.smallSpacing
                                            implicitHeight: Kirigami.Units.iconSizes.small + Kirigami.Units.smallSpacing
                                            icon.name: "object-flip-horizontal"
                                            Accessible.name: PhosphorI18n.i18n("Move %1 to right side", titlebarButtonsCard.buttonLabel(modelData))
                                            onClicked: root.controller.moveTitlebarButtonToOtherSide("left", index)
                                        }

                                        QQC2.ToolButton {
                                            implicitWidth: Kirigami.Units.iconSizes.small + Kirigami.Units.smallSpacing
                                            implicitHeight: Kirigami.Units.iconSizes.small + Kirigami.Units.smallSpacing
                                            icon.name: "edit-delete-remove"
                                            Accessible.name: PhosphorI18n.i18n("Remove %1 from left side", titlebarButtonsCard.buttonLabel(modelData))
                                            onClicked: root.controller.removeTitlebarButton("left", index)
                                        }
                                    }
                                }
                            }
                        }

                        QQC2.Label {
                            Layout.fillWidth: true
                            horizontalAlignment: Text.AlignHCenter
                            elide: Text.ElideRight
                            opacity: 0.72
                            text: PhosphorI18n.i18n("Window Title")
                        }

                        Flow {
                            Layout.fillWidth: true
                            Layout.maximumWidth: titlebarPreviewRow.width * 0.42
                            spacing: Kirigami.Units.smallSpacing

                            Repeater {
                                model: root.controller.rightButtons

                                delegate: Rectangle {
                                    required property int index
                                    required property string modelData

                                    implicitWidth: rightChipRow.implicitWidth + Kirigami.Units.smallSpacing * 2
                                    implicitHeight: rightChipRow.implicitHeight + Kirigami.Units.smallSpacing
                                    radius: Kirigami.Units.cornerRadius
                                    color: Qt.alpha(Kirigami.Theme.highlightColor, 0.18)
                                    border.width: 1
                                    border.color: Qt.alpha(Kirigami.Theme.highlightColor, 0.45)

                                    RowLayout {
                                        id: rightChipRow

                                        anchors.centerIn: parent
                                        spacing: Kirigami.Units.smallSpacing / 2

                                        QQC2.ToolButton {
                                            visible: index > 0
                                            implicitWidth: Kirigami.Units.iconSizes.small + Kirigami.Units.smallSpacing
                                            implicitHeight: Kirigami.Units.iconSizes.small + Kirigami.Units.smallSpacing
                                            icon.name: "arrow-left"
                                            Accessible.name: PhosphorI18n.i18n("Move %1 left", titlebarButtonsCard.buttonLabel(modelData))
                                            onClicked: root.controller.moveTitlebarButton("right", index, -1)
                                        }

                                        QQC2.Label {
                                            text: titlebarButtonsCard.buttonLabel(modelData)
                                            font: Kirigami.Theme.smallFont
                                        }

                                        QQC2.ToolButton {
                                            visible: index + 1 < root.controller.rightButtons.length
                                            implicitWidth: Kirigami.Units.iconSizes.small + Kirigami.Units.smallSpacing
                                            implicitHeight: Kirigami.Units.iconSizes.small + Kirigami.Units.smallSpacing
                                            icon.name: "arrow-right"
                                            Accessible.name: PhosphorI18n.i18n("Move %1 right", titlebarButtonsCard.buttonLabel(modelData))
                                            onClicked: root.controller.moveTitlebarButton("right", index, 1)
                                        }

                                        QQC2.ToolButton {
                                            implicitWidth: Kirigami.Units.iconSizes.small + Kirigami.Units.smallSpacing
                                            implicitHeight: Kirigami.Units.iconSizes.small + Kirigami.Units.smallSpacing
                                            icon.name: "object-flip-horizontal"
                                            Accessible.name: PhosphorI18n.i18n("Move %1 to left side", titlebarButtonsCard.buttonLabel(modelData))
                                            onClicked: root.controller.moveTitlebarButtonToOtherSide("right", index)
                                        }

                                        QQC2.ToolButton {
                                            implicitWidth: Kirigami.Units.iconSizes.small + Kirigami.Units.smallSpacing
                                            implicitHeight: Kirigami.Units.iconSizes.small + Kirigami.Units.smallSpacing
                                            icon.name: "edit-delete-remove"
                                            Accessible.name: PhosphorI18n.i18n("Remove %1 from right side", titlebarButtonsCard.buttonLabel(modelData))
                                            onClicked: root.controller.removeTitlebarButton("right", index)
                                        }
                                    }
                                }
                            }
                        }
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Add titlebar button")
                    description: PhosphorI18n.i18n("Add minimize, maximize, close, pin, or shade buttons to either side.")

                    RowLayout {
                        spacing: Kirigami.Units.smallSpacing

                        WideComboBox {
                            id: addButtonSideCombo

                            Layout.preferredWidth: Kirigami.Units.gridUnit * 7
                            Accessible.name: PhosphorI18n.i18n("Titlebar button side")
                            textRole: "text"
                            valueRole: "value"
                            model: [
                                {
                                    text: PhosphorI18n.i18n("Left"),
                                    value: "left"
                                },
                                {
                                    text: PhosphorI18n.i18n("Right"),
                                    value: "right"
                                }
                            ]
                            storedValue: "right"
                        }

                        WideComboBox {
                            id: addButtonKindCombo

                            Layout.preferredWidth: Kirigami.Units.gridUnit * 9
                            Accessible.name: PhosphorI18n.i18n("Titlebar button type")
                            textRole: "text"
                            valueRole: "value"
                            model: [
                                {
                                    text: PhosphorI18n.i18n("Minimize"),
                                    value: "minimize"
                                },
                                {
                                    text: PhosphorI18n.i18n("Maximize"),
                                    value: "maximize"
                                },
                                {
                                    text: PhosphorI18n.i18n("Close"),
                                    value: "close"
                                },
                                {
                                    text: PhosphorI18n.i18n("Pin"),
                                    value: "pin"
                                },
                                {
                                    text: PhosphorI18n.i18n("Shade"),
                                    value: "shade"
                                }
                            ]
                            storedValue: "pin"
                        }

                        QQC2.Button {
                            text: PhosphorI18n.i18n("Add")
                            icon.name: "list-add"
                            Accessible.name: PhosphorI18n.i18n("Add selected titlebar button")
                            onClicked: root.controller.addTitlebarButton(addButtonSideCombo.currentValue, addButtonKindCombo.currentValue)
                        }
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Double-click titlebar")
                    description: PhosphorI18n.i18n("Action triggered when you double-click a window titlebar.")

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 13
                        Accessible.name: PhosphorI18n.i18n("Double-click titlebar action")
                        textRole: "text"
                        valueRole: "value"
                        model: titlebarButtonsCard.titlebarActionModel
                        storedValue: root.controller.titlebarDoubleClick
                        onActivated: root.controller.titlebarDoubleClick = currentValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Middle-click titlebar")
                    description: PhosphorI18n.i18n("Action triggered when you middle-click a window titlebar.")

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 13
                        Accessible.name: PhosphorI18n.i18n("Middle-click titlebar action")
                        textRole: "text"
                        valueRole: "value"
                        model: titlebarButtonsCard.titlebarActionModel
                        storedValue: root.controller.titlebarMiddleClick
                        onActivated: root.controller.titlebarMiddleClick = currentValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Scroll up on titlebar")
                    description: PhosphorI18n.i18n("Action triggered when you scroll up over a window titlebar.")

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 13
                        Accessible.name: PhosphorI18n.i18n("Scroll up titlebar action")
                        textRole: "text"
                        valueRole: "value"
                        model: titlebarButtonsCard.titlebarActionModel
                        storedValue: root.controller.titlebarWheelUp
                        onActivated: root.controller.titlebarWheelUp = currentValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Scroll down on titlebar")
                    description: PhosphorI18n.i18n("Action triggered when you scroll down over a window titlebar.")

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 13
                        Accessible.name: PhosphorI18n.i18n("Scroll down titlebar action")
                        textRole: "text"
                        valueRole: "value"
                        model: titlebarButtonsCard.titlebarActionModel
                        storedValue: root.controller.titlebarWheelDown
                        onActivated: root.controller.titlebarWheelDown = currentValue
                    }
                }
            }
        }

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Window behavior")
            searchAnchor: "windowBehavior"

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                SettingsRow {
                    title: PhosphorI18n.i18n("Floating window placement")
                    description: PhosphorI18n.i18n("Choose how Phosphor places newly opened floating windows.")

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 14
                        Accessible.name: PhosphorI18n.i18n("Floating window placement")
                        textRole: "text"
                        valueRole: "value"
                        model: [
                            {
                                text: PhosphorI18n.i18n("Cascade"),
                                value: "cascade"
                            },
                            {
                                text: PhosphorI18n.i18n("Smart (minimal overlap)"),
                                value: "smart"
                            },
                            {
                                text: PhosphorI18n.i18n("Centered"),
                                value: "centered"
                            },
                            {
                                text: PhosphorI18n.i18n("Under pointer"),
                                value: "under-cursor"
                            }
                        ]
                        storedValue: root.controller.floatingPlacement
                        onActivated: root.controller.floatingPlacement = currentValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Invisible resize border")
                    description: PhosphorI18n.i18n("Extra grab margin outside a decorated window edge for resizing.")

                    SettingsSlider {
                        from: root.controller.minResizeBorderPx
                        to: root.controller.maxResizeBorderPx
                        stepSize: 1
                        tickMarkStepSize: 8
                        labelWidth: Kirigami.Units.gridUnit * 4
                        value: root.controller.resizeBorderPx
                        formatValue: v => PhosphorI18n.i18n("%1 px", Math.round(v))
                        accessibleName: PhosphorI18n.i18n("Invisible resize border")
                        onMoved: newValue => root.controller.resizeBorderPx = Math.round(newValue)
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Snap resistance")
                    description: PhosphorI18n.i18n("Magnetic threshold when dragging floating windows near screen edges or other windows.")

                    SettingsSlider {
                        from: root.controller.minSnapResistancePx
                        to: root.controller.maxSnapResistancePx
                        stepSize: 2
                        tickMarkStepSize: 16
                        labelWidth: Kirigami.Units.gridUnit * 4
                        value: root.controller.snapResistancePx
                        formatValue: v => Math.round(v) === 0 ? PhosphorI18n.i18n("Off") : PhosphorI18n.i18n("%1 px", Math.round(v))
                        accessibleName: PhosphorI18n.i18n("Snap resistance")
                        onMoved: newValue => root.controller.snapResistancePx = Math.round(newValue)
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Dim unfocused windows")
                    description: PhosphorI18n.i18n("Darken inactive windows slightly so the focused window stands out.")

                    SettingsSlider {
                        from: root.controller.minInactiveDimPercent
                        to: root.controller.maxInactiveDimPercent
                        stepSize: 5
                        tickMarkStepSize: 20
                        value: Math.round(root.controller.inactiveDimStrength * 100)
                        formatValue: v => Math.round(v) === 0 ? PhosphorI18n.i18n("Off") : PhosphorI18n.i18n("%1%", Math.round(v))
                        accessibleName: PhosphorI18n.i18n("Dim unfocused windows")
                        onMoved: newValue => root.controller.inactiveDimStrength = Math.round(newValue) / 100.0
                    }
                }

                SettingsRow {
                    advancedOnly: true
                    advancedMode: root.settingsApp.registry.showAdvanced
                    title: PhosphorI18n.i18n("Dimming transition duration")
                    description: PhosphorI18n.i18n("Fade duration in milliseconds when window focus changes.")

                    SettingsSpinBox {
                        id: dimDurationSpin

                        from: root.controller.minInactiveDimDurationMs
                        to: root.controller.maxInactiveDimDurationMs
                        stepSize: 20
                        unitText: PhosphorI18n.i18nc("milliseconds unit suffix", "ms")
                        accessibleName: PhosphorI18n.i18n("Dimming transition duration")
                        onValueModified: newValue => root.controller.inactiveDimDurationMs = newValue

                        Binding on value {
                            value: root.controller.inactiveDimDurationMs
                            when: !dimDurationSpin.editing
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }
            }
        }

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Titlebar and border colors")
            searchAnchor: "decorationColors"

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                SettingsRow {
                    title: PhosphorI18n.i18n("Active titlebar color")
                    description: PhosphorI18n.i18n("Background color of the focused window titlebar.")

                    ColorButton {
                        color: root.controller.activeTitleColor
                        Accessible.name: PhosphorI18n.i18n("Active titlebar color")
                        onClicked: root.openColorPicker("activeTitleColor", root.controller.activeTitleColor, PhosphorI18n.i18n("Active titlebar color"))
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Inactive titlebar color")
                    description: PhosphorI18n.i18n("Background color of unfocused window titlebars.")

                    ColorButton {
                        color: root.controller.inactiveTitleColor
                        Accessible.name: PhosphorI18n.i18n("Inactive titlebar color")
                        onClicked: root.openColorPicker("inactiveTitleColor", root.controller.inactiveTitleColor, PhosphorI18n.i18n("Inactive titlebar color"))
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Active border color")
                    description: PhosphorI18n.i18n("Accent border color for the focused window.")

                    ColorButton {
                        color: root.controller.activeBorderColor
                        Accessible.name: PhosphorI18n.i18n("Active border color")
                        onClicked: root.openColorPicker("activeBorderColor", root.controller.activeBorderColor, PhosphorI18n.i18n("Active border color"))
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Inactive border color")
                    description: PhosphorI18n.i18n("Border color for unfocused windows.")

                    ColorButton {
                        color: root.controller.inactiveBorderColor
                        Accessible.name: PhosphorI18n.i18n("Inactive border color")
                        onClicked: root.openColorPicker("inactiveBorderColor", root.controller.inactiveBorderColor, PhosphorI18n.i18n("Inactive border color"))
                    }
                }
            }
        }

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Shadows and surface packs")

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                SettingsRow {
                    title: PhosphorI18n.i18n("Window shadows")
                    description: PhosphorI18n.i18n("Draw soft shadows behind decorated windows.")
                    searchAnchor: "shadowEnabled"

                    SettingsSwitch {
                        checked: root.controller.shadowEnabled
                        accessibleName: PhosphorI18n.i18n("Window shadows")
                        onToggled: newValue => root.controller.shadowEnabled = newValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Shadow radius")
                    description: PhosphorI18n.i18n("Blur radius of the window drop shadow.")

                    SettingsSpinBox {
                        id: shadowRadiusSpin

                        from: root.controller.minShadowRadius
                        to: root.controller.maxShadowRadius
                        stepSize: 2
                        unitText: PhosphorI18n.i18nc("pixels unit suffix", "px")
                        accessibleName: PhosphorI18n.i18n("Shadow radius")
                        onValueModified: newValue => root.controller.shadowRadius = newValue

                        Binding on value {
                            value: root.controller.shadowRadius
                            when: !shadowRadiusSpin.editing
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Shadow horizontal offset")
                    description: PhosphorI18n.i18n("Horizontal offset of the window drop shadow in pixels.")

                    SettingsSpinBox {
                        id: shadowOffsetXSpin

                        from: root.controller.minShadowOffset
                        to: root.controller.maxShadowOffset
                        stepSize: 1
                        unitText: PhosphorI18n.i18nc("pixels unit suffix", "px")
                        accessibleName: PhosphorI18n.i18n("Shadow horizontal offset")
                        onValueModified: newValue => root.controller.shadowOffsetX = newValue

                        Binding on value {
                            value: root.controller.shadowOffsetX
                            when: !shadowOffsetXSpin.editing
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Shadow vertical offset")
                    description: PhosphorI18n.i18n("Vertical offset of the window drop shadow in pixels.")

                    SettingsSpinBox {
                        id: shadowOffsetYSpin

                        from: root.controller.minShadowOffset
                        to: root.controller.maxShadowOffset
                        stepSize: 1
                        unitText: PhosphorI18n.i18nc("pixels unit suffix", "px")
                        accessibleName: PhosphorI18n.i18n("Shadow vertical offset")
                        onValueModified: newValue => root.controller.shadowOffsetY = newValue

                        Binding on value {
                            value: root.controller.shadowOffsetY
                            when: !shadowOffsetYSpin.editing
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Shadow color")
                    description: PhosphorI18n.i18n("Color and opacity of the window drop shadow.")

                    ColorButton {
                        color: root.controller.shadowColor
                        Accessible.name: PhosphorI18n.i18n("Shadow color")
                        onClicked: root.openColorPicker("shadowColor", root.controller.shadowColor, PhosphorI18n.i18n("Shadow color"))
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Border pack")
                    description: PhosphorI18n.i18n("Surface shader pack identifier for window borders.")

                    QQC2.TextField {
                        id: borderPackField

                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("Border pack")
                        onTextEdited: root.controller.borderPack = text

                        Binding on text {
                            value: root.controller.borderPack
                            when: !borderPackField.activeFocus
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Shadow pack")
                    description: PhosphorI18n.i18n("Surface shader pack identifier for window shadows.")

                    QQC2.TextField {
                        id: shadowPackField

                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("Shadow pack")
                        onTextEdited: root.controller.shadowPack = text

                        Binding on text {
                            value: root.controller.shadowPack
                            when: !shadowPackField.activeFocus
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                RowLayout {
                    Layout.fillWidth: true
                    Layout.leftMargin: Kirigami.Units.largeSpacing
                    Layout.rightMargin: Kirigami.Units.largeSpacing
                    spacing: Kirigami.Units.smallSpacing

                    QQC2.TextField {
                        id: packPathField

                        Layout.fillWidth: true
                        Accessible.name: PhosphorI18n.i18n("Extra surface pack directory")
                        placeholderText: PhosphorI18n.i18n("/path/to/surface-packs")
                    }

                    QQC2.Button {
                        text: PhosphorI18n.i18n("Add path")
                        icon.name: "list-add"
                        enabled: packPathField.text.trim().length > 0
                        onClicked: {
                            root.holdContentHeight();
                            if (root.controller.addSurfacePackPath(packPathField.text)) {
                                packPathField.text = "";
                            }
                        }
                    }
                }

                Repeater {
                    model: root.controller.surfacePackPaths

                    delegate: SettingsRow {
                        required property int index
                        required property string modelData

                        title: modelData
                        description: PhosphorI18n.i18n("Additional surface shader pack directory")

                        QQC2.Button {
                            text: PhosphorI18n.i18n("Remove")
                            icon.name: "list-remove"
                            Accessible.name: PhosphorI18n.i18n("Remove surface pack path %1", modelData)
                            onClicked: {
                                root.holdContentHeight();
                                root.controller.removeSurfacePackPath(index);
                            }
                        }
                    }
                }
            }
        }

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Scrolling tab indicator")
            searchAnchor: "tabIndicator"

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                SettingsRow {
                    title: PhosphorI18n.i18n("Show tab indicators")
                    description: PhosphorI18n.i18n("Draw compositor tab indicators on stacked scrolling columns.")

                    SettingsSwitch {
                        checked: root.controller.tabIndicatorEnabled
                        accessibleName: PhosphorI18n.i18n("Show tab indicators")
                        onToggled: newValue => root.controller.tabIndicatorEnabled = newValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Indicator style")
                    description: PhosphorI18n.i18n("Choose compact capsule bars or titled pill chips.")

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("Indicator style")
                        textRole: "text"
                        valueRole: "value"
                        model: [
                            {
                                text: PhosphorI18n.i18n("Bar"),
                                value: "bar"
                            },
                            {
                                text: PhosphorI18n.i18n("Chips"),
                                value: "chips"
                            }
                        ]
                        storedValue: root.controller.tabIndicatorStyle
                        onActivated: root.controller.tabIndicatorStyle = currentValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Indicator edge")
                    description: PhosphorI18n.i18n("Place the tab indicator along the left or top column edge.")

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("Indicator edge")
                        textRole: "text"
                        valueRole: "value"
                        model: [
                            {
                                text: PhosphorI18n.i18n("Left"),
                                value: "left"
                            },
                            {
                                text: PhosphorI18n.i18n("Top"),
                                value: "top"
                            }
                        ]
                        storedValue: root.controller.tabIndicatorEdge
                        onActivated: root.controller.tabIndicatorEdge = currentValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Edge span")
                    description: PhosphorI18n.i18n("Share of the column edge covered by the tab indicator.")

                    SettingsSlider {
                        from: root.controller.minTabIndicatorFractionPercent
                        to: root.controller.maxTabIndicatorFractionPercent
                        stepSize: 5
                        tickMarkStepSize: 25
                        value: Math.round(root.controller.tabIndicatorFraction * 100)
                        accessibleName: PhosphorI18n.i18n("Edge span")
                        onMoved: newValue => root.controller.tabIndicatorFraction = newValue / 100.0
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Segment spacing")
                    description: PhosphorI18n.i18n("Gap between adjacent tab indicator segments.")

                    SettingsSpinBox {
                        id: tabSpacingSpin

                        from: root.controller.minTabIndicatorSpacingPx
                        to: root.controller.maxTabIndicatorSpacingPx
                        stepSize: 1
                        unitText: PhosphorI18n.i18nc("pixels unit suffix", "px")
                        accessibleName: PhosphorI18n.i18n("Segment spacing")
                        onValueModified: newValue => root.controller.tabIndicatorSpacingPx = newValue

                        Binding on value {
                            value: root.controller.tabIndicatorSpacingPx
                            when: !tabSpacingSpin.editing
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Bar thickness")
                    description: PhosphorI18n.i18n("Thickness of capsule bar indicators in logical pixels.")

                    SettingsSpinBox {
                        id: tabBarThicknessSpin

                        from: root.controller.minTabIndicatorThicknessPx
                        to: root.controller.maxTabIndicatorThicknessPx
                        stepSize: 1
                        unitText: PhosphorI18n.i18nc("pixels unit suffix", "px")
                        accessibleName: PhosphorI18n.i18n("Bar thickness")
                        onValueModified: newValue => root.controller.tabIndicatorBarThicknessPx = newValue

                        Binding on value {
                            value: root.controller.tabIndicatorBarThicknessPx
                            when: !tabBarThicknessSpin.editing
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Chip thickness")
                    description: PhosphorI18n.i18n("Thickness of titled pill chips in logical pixels.")

                    SettingsSpinBox {
                        id: tabChipThicknessSpin

                        from: root.controller.minTabIndicatorThicknessPx
                        to: root.controller.maxTabIndicatorThicknessPx
                        stepSize: 2
                        unitText: PhosphorI18n.i18nc("pixels unit suffix", "px")
                        accessibleName: PhosphorI18n.i18n("Chip thickness")
                        onValueModified: newValue => root.controller.tabIndicatorChipThicknessPx = newValue

                        Binding on value {
                            value: root.controller.tabIndicatorChipThicknessPx
                            when: !tabChipThicknessSpin.editing
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Chip corner radius")
                    description: PhosphorI18n.i18n("Corner radius of titled pill chips in logical pixels.")

                    SettingsSpinBox {
                        id: tabChipRadiusSpin

                        from: root.controller.minTabIndicatorChipRadiusPx
                        to: root.controller.maxTabIndicatorChipRadiusPx
                        stepSize: 1
                        unitText: PhosphorI18n.i18nc("pixels unit suffix", "px")
                        accessibleName: PhosphorI18n.i18n("Chip corner radius")
                        onValueModified: newValue => root.controller.tabIndicatorChipRadiusPx = newValue

                        Binding on value {
                            value: root.controller.tabIndicatorChipRadiusPx
                            when: !tabChipRadiusSpin.editing
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }
            }
        }
    }
}
