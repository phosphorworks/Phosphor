// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import Phosphor.Design
import Phosphor.Settings
import org.phosphor.compositor.controlmodule

// How the pointer looks, and when it hides.
Column {
    id: root

    required property SettingsFlickable page
    required property QtObject controller
    readonly property QtObject _look: controller.look

    // The user can install a theme while the window is open, and the window keeps its pages.
    function _refreshThemes(): void {
        if (visible)
            _look.refreshThemes();
    }

    onVisibleChanged: _refreshThemes()
    Component.onCompleted: _refreshThemes()

    SettingSection {
        width: parent.width
        text: PhosphorI18n.i18n("Pointer")

        SettingGroup {
            width: parent.width

            PageRow {
                id: theme

                page: root.page
                anchor: "cursorTheme"
                text: PhosphorI18n.i18n("Theme")
                modified: root._look.theme !== ""
                onReset: root._look.theme = ""

                Row {
                    spacing: Metrics.space8

                    Chip {
                        objectName: "cursorThemeMissing"
                        anchors.verticalCenter: parent.verticalCenter
                        visible: root._look.isThemeMissing
                        text: PhosphorI18n.i18n("Not installed")
                        tone: "warning"
                    }

                    ValueList {
                        objectName: "cursorThemeControl"
                        anchors.verticalCenter: parent.verticalCenter
                        options: [
                            {
                                "value": "",
                                "text": PhosphorI18n.i18n("System default")
                            }
                        ].concat(root._look.availableThemes.map(name => ({
                                    "value": name,
                                    "text": name
                                })))
                        value: root._look.theme
                        Accessible.name: theme.text
                        onPicked: name => root._look.theme = name
                    }
                }
            }

            SliderRow {
                page: root.page
                anchor: "cursorSize"
                text: PhosphorI18n.i18n("Size")
                from: root._look.minSize
                to: root._look.maxSize
                stepSize: 4
                suffix: PhosphorI18n.i18nc("unit, pixels", "px")
                value: root._look.size
                modified: value !== 24
                onReset: root._look.size = 24
                onEdited: size => root._look.size = size
            }

            SwitchRow {
                page: root.page
                anchor: "hideWhenTyping"
                text: PhosphorI18n.i18n("Hide while typing")
                value: root._look.hideWhenTyping
                modified: value
                onReset: root._look.hideWhenTyping = false
                onEdited: hides => root._look.hideWhenTyping = hides
            }

            SliderRow {
                page: root.page
                anchor: "hideAfterInactiveMs"
                text: PhosphorI18n.i18n("Hide after inactivity")
                from: 0
                to: root._look.maxHideAfterInactiveMs / unitScale
                stepSize: 5
                unitScale: 1000
                suffix: PhosphorI18n.i18nc("unit, seconds", "s")
                fileSuffix: PhosphorI18n.i18nc("unit, milliseconds", "ms")
                offText: PhosphorI18n.i18n("Off")
                value: root._look.hideAfterInactiveMs
                modified: value !== 0
                onReset: root._look.hideAfterInactiveMs = 0
                onEdited: time => root._look.hideAfterInactiveMs = time
            }

            SwitchRow {
                page: root.page
                anchor: "shakeToFind"
                text: PhosphorI18n.i18n("Shake to find")
                value: root._look.shakeToFind
                modified: value
                onReset: root._look.shakeToFind = false
                onEdited: on => root._look.shakeToFind = on
            }

            SwitchRow {
                page: root.page
                anchor: "middleClickPaste"
                text: PhosphorI18n.i18n("Middle-click paste")
                value: root.controller.middleClickPaste
                modified: !value
                onReset: root.controller.middleClickPaste = true
                onEdited: on => root.controller.middleClickPaste = on
            }

            PageRow {
                id: policy

                page: root.page
                anchor: "cursorHardwarePolicy"
                text: PhosphorI18n.i18n("Cursor rendering policy")
                modified: root._look.hardwarePolicy !== "auto"
                onReset: root._look.hardwarePolicy = "auto"

                ValueList {
                    objectName: "cursorHardwarePolicyControl"
                    options: [
                        {
                            "value": "auto",
                            "text": PhosphorI18n.i18n("Automatic (hardware when available)")
                        },
                        {
                            "value": "software",
                            "text": PhosphorI18n.i18n("Force software cursor")
                        }
                    ]
                    value: root._look.hardwarePolicy
                    Accessible.name: policy.text
                    onPicked: picked => root._look.hardwarePolicy = picked
                }
            }
        }
    }
}
