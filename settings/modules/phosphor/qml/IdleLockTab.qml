// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import Phosphor.Design
import Phosphor.Settings
import Phosphor.Style as Style
import org.phosphor.control as PhosphorControl
import org.phosphor.compositor.controlmodule

// When the session locks and the screens turn off. A desktop shell that runs the idle times shows its own rows for them
// in the slot `idle-lock`, and the rows of Phosphor are hidden.
Column {
    id: root

    required property SettingsFlickable page
    required property QtObject controller
    required property PhosphorControl.ApplicationController settingsApp

    component IdleTime: SliderRow {
        from: 0
        to: 240
        unitScale: 60
        suffix: PhosphorI18n.i18nc("unit, minutes", "min")
        fileSuffix: PhosphorI18n.i18nc("unit, seconds", "s")
        offText: PhosphorI18n.i18nc("an idle time that is off", "Never")
    }

    spacing: Metrics.gapSection

    Item {
        id: shellTimes

        // The search for a time of Phosphor finds the rows of the shell in its place.
        readonly property bool searchable: root.controller.idleTimesInShell && idleLockSlot.shownCount > 0

        function _syncAnchors(): void {
            for (const anchor of ["idleLockTimeout", "idleDpmsTimeout"]) {
                if (searchable)
                    root.page.registerSearchAnchor(anchor, shellTimes);
                else
                    root.page.unregisterSearchAnchor(anchor, shellTimes);
            }
        }

        objectName: "sessionIdleLockSlotContainer"
        onSearchableChanged: _syncAnchors()
        width: parent.width
        visible: searchable
        implicitHeight: visible ? idleLockSlot.implicitHeight : 0

        ExtensionSlot {
            id: idleLockSlot

            objectName: "sessionIdleLockSlot"
            width: parent.width
            settingsApp: root.settingsApp
            pageId: "phosphor:session"
            slot: "idle-lock"
        }
    }

    SettingSection {
        objectName: "sessionIdleTimeoutsSection"
        width: parent.width
        visible: !root.controller.idleTimesInShell
        text: PhosphorI18n.i18n("When idle")

        SettingGroup {
            width: parent.width

            IdleTime {
                page: root.page
                searchable: !root.controller.idleTimesInShell
                anchor: "idleLockTimeout"
                text: PhosphorI18n.i18n("Lock screen")
                value: root.controller.idleLockTimeoutSec
                modified: value !== root.controller.defaults.idleLockTimeoutSec
                onReset: root.controller.idleLockTimeoutSec = root.controller.defaults.idleLockTimeoutSec
                onEdited: seconds => root.controller.idleLockTimeoutSec = seconds
            }

            IdleTime {
                page: root.page
                searchable: !root.controller.idleTimesInShell
                anchor: "idleDpmsTimeout"
                text: PhosphorI18n.i18n("Turn off screens")
                value: root.controller.idleDpmsTimeoutSec
                modified: value !== root.controller.defaults.idleDpmsTimeoutSec
                onReset: root.controller.idleDpmsTimeoutSec = root.controller.defaults.idleDpmsTimeoutSec
                onEdited: seconds => root.controller.idleDpmsTimeoutSec = seconds
            }
        }
    }

    SettingSection {
        objectName: "sessionLockSection"
        width: parent.width
        text: PhosphorI18n.i18n("Lock")

        SettingGroup {
            width: parent.width

            SwitchRow {
                page: root.page
                anchor: "lockBeforeSleep"
                text: PhosphorI18n.i18n("Lock before suspend")
                value: root.controller.lockBeforeSleep
                modified: value !== root.controller.defaults.lockBeforeSleep
                onReset: root.controller.lockBeforeSleep = root.controller.defaults.lockBeforeSleep
                onEdited: locks => root.controller.lockBeforeSleep = locks
            }

            PageRow {
                page: root.page
                anchor: "lockCommand"
                text: PhosphorI18n.i18n("Lock program")
                modified: root.controller.lockCommand !== root.controller.defaults.lockCommand
                onReset: root.controller.lockCommand = root.controller.defaults.lockCommand

                Row {
                    spacing: Metrics.gap

                    OwnValueList {
                        objectName: "lockCommandControl"
                        label: PhosphorI18n.i18n("Lock program")
                        options: [
                            {
                                "value": root.controller.defaults.lockCommand,
                                "text": PhosphorI18n.i18n("Desktop shell")
                            }
                        ]
                        ownText: PhosphorI18n.i18n("Command…")
                        placeholder: PhosphorI18n.i18n("Program and options")
                        value: root.controller.lockCommand
                        problem: text => root.controller.isCommand(text) ? "" : PhosphorI18n.i18n("Enter a command")
                        onEdited: command => root.controller.lockCommand = command
                    }

                    Style.Button {
                        objectName: "lockNowButton"
                        text: PhosphorI18n.i18n("Lock now")
                        enabled: root.controller.ipcConnected
                        onClicked: root.controller.lockNow()
                    }
                }
            }
        }
    }
}
