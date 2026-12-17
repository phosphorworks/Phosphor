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
    contentHeight: column.implicitHeight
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
                    description: PhosphorI18n.i18n("Use the compact 38 px titlebar density when titlebar height is at its default.")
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
                            onClicked: root.controller.removeSurfacePackPath(index)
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
