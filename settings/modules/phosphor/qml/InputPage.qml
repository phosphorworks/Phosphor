// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Controls as QQC2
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
            headerText: PhosphorI18n.i18n("Window focus")

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                SettingsRow {
                    title: PhosphorI18n.i18n("Focus policy")
                    description: PhosphorI18n.i18n("Choose how pointer movement and clicks move keyboard focus.")
                    searchAnchor: "focusPolicy"

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("Focus policy")
                        textRole: "text"
                        valueRole: "value"
                        model: [
                            {
                                text: PhosphorI18n.i18n("Click to focus"),
                                value: "click"
                            },
                            {
                                text: PhosphorI18n.i18n("Follow mouse"),
                                value: "follow-mouse"
                            },
                            {
                                text: PhosphorI18n.i18n("Sloppy focus"),
                                value: "sloppy"
                            }
                        ]
                        storedValue: root.controller.focusPolicy
                        onActivated: root.controller.focusPolicy = currentValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Raise on click")
                    description: PhosphorI18n.i18n("Raise a window when you click inside it.")
                    searchAnchor: "raiseOnClick"

                    SettingsSwitch {
                        checked: root.controller.raiseOnClick
                        accessibleName: PhosphorI18n.i18n("Raise on click")
                        onToggled: newValue => root.controller.raiseOnClick = newValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Raise on focus")
                    description: PhosphorI18n.i18n("Raise a window when it receives keyboard focus.")
                    searchAnchor: "raiseOnFocus"

                    SettingsSwitch {
                        checked: root.controller.raiseOnFocus
                        accessibleName: PhosphorI18n.i18n("Raise on focus")
                        onToggled: newValue => root.controller.raiseOnFocus = newValue
                    }
                }
            }
        }

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Keyboard")

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                SettingsRow {
                    title: PhosphorI18n.i18n("XKB layout")
                    description: PhosphorI18n.i18n("Comma-separated XKB layout codes such as us or de.")
                    searchAnchor: "xkbLayout"

                    QQC2.TextField {
                        id: xkbLayoutField

                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("XKB layout")
                        placeholderText: "us"
                        onTextEdited: root.controller.xkbLayout = text

                        Binding on text {
                            value: root.controller.xkbLayout
                            when: !xkbLayoutField.activeFocus
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("XKB variant")
                    description: PhosphorI18n.i18n("Optional layout variant such as colemak or intl.")

                    QQC2.TextField {
                        id: xkbVariantField

                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("XKB variant")
                        onTextEdited: root.controller.xkbVariant = text

                        Binding on text {
                            value: root.controller.xkbVariant
                            when: !xkbVariantField.activeFocus
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("XKB options")
                    description: PhosphorI18n.i18n("Optional XKB options such as ctrl:nocaps.")

                    QQC2.TextField {
                        id: xkbOptionsField

                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("XKB options")
                        onTextEdited: root.controller.xkbOptions = text

                        Binding on text {
                            value: root.controller.xkbOptions
                            when: !xkbOptionsField.activeFocus
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Repeat rate")
                    description: PhosphorI18n.i18n("Repeated characters per second while a key stays pressed.")
                    searchAnchor: "repeatRate"

                    SettingsSpinBox {
                        id: repeatRateSpin

                        from: root.controller.minRepeatRate
                        to: root.controller.maxRepeatRate
                        stepSize: 5
                        unitText: PhosphorI18n.i18nc("characters per second unit suffix", "/s")
                        accessibleName: PhosphorI18n.i18n("Repeat rate")
                        onValueModified: newValue => root.controller.repeatRate = newValue

                        Binding on value {
                            value: root.controller.repeatRate
                            when: !repeatRateSpin.editing
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Repeat delay")
                    description: PhosphorI18n.i18n("Milliseconds before a held key starts repeating.")
                    searchAnchor: "repeatDelayMs"

                    SettingsSpinBox {
                        id: repeatDelaySpin

                        from: root.controller.minRepeatDelayMs
                        to: root.controller.maxRepeatDelayMs
                        stepSize: 25
                        editable: true
                        unitText: PhosphorI18n.i18nc("milliseconds unit suffix", "ms")
                        accessibleName: PhosphorI18n.i18n("Repeat delay")
                        onValueModified: newValue => root.controller.repeatDelayMs = newValue

                        Binding on value {
                            value: root.controller.repeatDelayMs
                            when: !repeatDelaySpin.editing
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }
            }
        }
    }
}
