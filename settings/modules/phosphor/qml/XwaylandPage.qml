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
            headerText: PhosphorI18n.i18n("XWayland compatibility")

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                Kirigami.InlineMessage {
                    Layout.fillWidth: true
                    Layout.leftMargin: Kirigami.Units.largeSpacing
                    Layout.rightMargin: Kirigami.Units.largeSpacing
                    type: Kirigami.MessageType.Information
                    visible: root.controller.restartRequired
                    text: PhosphorI18n.i18n("Restart the Phosphor session to start or stop XWayland.")
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Enable rootless XWayland")
                    description: PhosphorI18n.i18n("Start an integrated XWayland server for X11 applications on session startup.")
                    searchAnchor: "xwaylandEnabled"

                    SettingsSwitch {
                        checked: root.controller.enabled
                        accessibleName: PhosphorI18n.i18n("Enable rootless XWayland")
                        onToggled: newValue => root.controller.enabled = newValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("X11 scaling mode")
                    description: PhosphorI18n.i18n("Choose whether X11 apps scale themselves, scale in the compositor, or run unscaled at 1:1 physical pixels.")
                    searchAnchor: "xwaylandScaleMode"

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 14
                        Accessible.name: PhosphorI18n.i18n("X11 scaling mode")
                        textRole: "text"
                        valueRole: "value"
                        model: [
                            {
                                text: PhosphorI18n.i18n("App-scaled (HiDPI)"),
                                value: "app"
                            },
                            {
                                text: PhosphorI18n.i18n("Compositor-scaled"),
                                value: "compositor"
                            },
                            {
                                text: PhosphorI18n.i18n("Unscaled (zero-scaling)"),
                                value: "unscaled"
                            }
                        ]
                        storedValue: root.controller.scaleMode
                        onActivated: root.controller.scaleMode = currentValue
                    }
                }
            }
        }
    }
}
