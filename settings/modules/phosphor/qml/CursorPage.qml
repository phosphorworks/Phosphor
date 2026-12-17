// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Layouts
import org.kde.kirigami as Kirigami
import org.phosphor.control
import org.phosphor.compositor.controlmodule

SettingsFlickable {
    id: root

    required property QtObject controller
    required property ApplicationController settingsApp

    clip: true
    contentHeight: column.implicitHeight

    ColumnLayout {
        id: column

        width: parent.width
        spacing: Kirigami.Units.largeSpacing

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Cursor appearance")

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                SettingsRow {
                    title: PhosphorI18n.i18n("Cursor theme")
                    description: PhosphorI18n.i18n("Select an installed XCursor theme or keep the system default.")
                    searchAnchor: "cursorTheme"

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 14
                        Accessible.name: PhosphorI18n.i18n("Cursor theme")
                        textRole: "text"
                        valueRole: "value"
                        model: root.controller.themeModel
                        storedValue: root.controller.theme
                        onActivated: root.controller.theme = currentValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Cursor size")
                    description: PhosphorI18n.i18n("Nominal pointer size in logical pixels exported to XCURSOR_SIZE.")
                    searchAnchor: "cursorSize"

                    SettingsSpinBox {
                        id: cursorSizeSpin

                        from: root.controller.minSize
                        to: root.controller.maxSize
                        stepSize: 4
                        editable: true
                        unitText: PhosphorI18n.i18nc("pixels unit suffix", "px")
                        accessibleName: PhosphorI18n.i18n("Cursor size")
                        onValueModified: newValue => root.controller.size = newValue

                        Binding on value {
                            value: root.controller.size
                            when: !cursorSizeSpin.editing
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }
            }
        }

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Visibility and rendering")

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                SettingsRow {
                    title: PhosphorI18n.i18n("Hide cursor while typing")
                    description: PhosphorI18n.i18n("Hide the pointer when you press non-modifier keys until the pointer moves.")
                    searchAnchor: "hideWhenTyping"

                    SettingsSwitch {
                        checked: root.controller.hideWhenTyping
                        accessibleName: PhosphorI18n.i18n("Hide cursor while typing")
                        onToggled: newValue => root.controller.hideWhenTyping = newValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Hide after inactivity")
                    description: PhosphorI18n.i18n("Milliseconds of pointer inactivity before hiding the cursor (0 disables).")
                    searchAnchor: "hideAfterInactiveMs"

                    SettingsSpinBox {
                        id: hideInactiveSpin

                        from: root.controller.minHideAfterInactiveMs
                        to: root.controller.maxHideAfterInactiveMs
                        stepSize: 500
                        editable: true
                        unitText: PhosphorI18n.i18nc("milliseconds unit suffix", "ms")
                        accessibleName: PhosphorI18n.i18n("Hide after inactivity")
                        onValueModified: newValue => root.controller.hideAfterInactiveMs = newValue

                        Binding on value {
                            value: root.controller.hideAfterInactiveMs
                            when: !hideInactiveSpin.editing
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Cursor rendering policy")
                    description: PhosphorI18n.i18n("Use the hardware cursor plane automatically or always render in software.")
                    searchAnchor: "cursorHardwarePolicy"

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 14
                        Accessible.name: PhosphorI18n.i18n("Cursor rendering policy")
                        textRole: "text"
                        valueRole: "value"
                        model: [
                            {
                                text: PhosphorI18n.i18n("Automatic (hardware when available)"),
                                value: "auto"
                            },
                            {
                                text: PhosphorI18n.i18n("Force software cursor"),
                                value: "software"
                            }
                        ]
                        storedValue: root.controller.hardwarePolicy
                        onActivated: root.controller.hardwarePolicy = currentValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Shake pointer to find")
                    description: PhosphorI18n.i18n("Temporarily enlarge the cursor when you shake the pointer quickly.")
                    searchAnchor: "shakeToFind"

                    SettingsSwitch {
                        checked: root.controller.shakeToFind
                        accessibleName: PhosphorI18n.i18n("Shake pointer to find")
                        onToggled: newValue => root.controller.shakeToFind = newValue
                    }
                }
            }
        }
    }
}
