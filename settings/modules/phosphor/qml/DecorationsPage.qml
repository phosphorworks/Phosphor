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
                    title: PhosphorI18n.i18n("Border width")
                    description: PhosphorI18n.i18n("Width of the window border in logical pixels.")
                    searchAnchor: "borderWidth"

                    SettingsSpinBox {
                        id: borderWidthSpin

                        from: root.controller.minBorderWidth
                        to: root.controller.maxBorderWidth
                        stepSize: 1
                        unitText: PhosphorI18n.i18nc("pixels unit suffix", "px")
                        accessibleName: PhosphorI18n.i18n("Border width")
                        onValueModified: newValue => root.controller.borderWidth = newValue

                        Binding on value {
                            value: root.controller.borderWidth
                            when: !borderWidthSpin.editing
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
            headerText: PhosphorI18n.i18n("Shadows and packs")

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
            }
        }
    }
}
