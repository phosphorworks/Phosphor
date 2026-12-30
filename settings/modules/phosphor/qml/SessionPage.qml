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
            headerText: PhosphorI18n.i18n("Screen lock and sleep")

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                SettingsRow {
                    title: PhosphorI18n.i18n("Lock command")
                    description: PhosphorI18n.i18n("Command launched to lock the session via ext_session_lock_v1.")
                    searchAnchor: "lockCommand"

                    RowLayout {
                        spacing: Kirigami.Units.smallSpacing

                        QQC2.TextField {
                            id: lockCommandField

                            Layout.preferredWidth: Kirigami.Units.gridUnit * 14
                            Accessible.name: PhosphorI18n.i18n("Lock command")
                            placeholderText: "lambentctl call lock.lock"
                            onTextEdited: root.controller.lockCommand = text

                            Binding on text {
                                value: root.controller.lockCommand
                                when: !lockCommandField.activeFocus
                                restoreMode: Binding.RestoreNone
                            }
                        }

                        QQC2.Button {
                            text: PhosphorI18n.i18n("Lock now")
                            icon.name: "system-lock-screen"
                            enabled: root.controller.ipcConnected
                            onClicked: root.controller.lockNow()
                        }
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Lock before sleep")
                    description: PhosphorI18n.i18n("Hold the logind sleep inhibitor until the screen locker confirms lock.")
                    searchAnchor: "lockBeforeSleep"

                    SettingsSwitch {
                        checked: root.controller.lockBeforeSleep
                        accessibleName: PhosphorI18n.i18n("Lock before sleep")
                        onToggled: newValue => root.controller.lockBeforeSleep = newValue
                    }
                }
            }
        }

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Idle timeouts")

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                // The search still finds the two hidden times, and shows this card.
                SettingsRow {
                    title: PhosphorI18n.i18n("Lambent sets these times")
                    description: PhosphorI18n.i18n("Change them on the pages of Lambent.")
                    enabled: root.controller.idleTimesInShell
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Lock after idle")
                    description: PhosphorI18n.i18n("Seconds of inactivity before locking the session (0 disables idle lock).")
                    searchAnchor: "idleLockTimeout"
                    enabled: !root.controller.idleTimesInShell

                    SettingsSpinBox {
                        id: idleLockSpin

                        from: root.controller.minIdleTimeoutSec
                        to: root.controller.maxIdleTimeoutSec
                        stepSize: 30
                        editable: true
                        unitText: PhosphorI18n.i18nc("seconds unit suffix", "s")
                        accessibleName: PhosphorI18n.i18n("Lock after idle")
                        onValueModified: newValue => root.controller.idleLockTimeoutSec = newValue

                        Binding on value {
                            value: root.controller.idleLockTimeoutSec
                            when: !idleLockSpin.editing
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Turn screens off after idle")
                    description: PhosphorI18n.i18n("Seconds of inactivity before powering displays off via DPMS (0 disables idle DPMS).")
                    searchAnchor: "idleDpmsTimeout"
                    enabled: !root.controller.idleTimesInShell

                    SettingsSpinBox {
                        id: idleDpmsSpin

                        from: root.controller.minIdleTimeoutSec
                        to: root.controller.maxIdleTimeoutSec
                        stepSize: 30
                        editable: true
                        unitText: PhosphorI18n.i18nc("seconds unit suffix", "s")
                        accessibleName: PhosphorI18n.i18n("Turn screens off after idle")
                        onValueModified: newValue => root.controller.idleDpmsTimeoutSec = newValue

                        Binding on value {
                            value: root.controller.idleDpmsTimeoutSec
                            when: !idleDpmsSpin.editing
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }
            }
        }
    }
}
