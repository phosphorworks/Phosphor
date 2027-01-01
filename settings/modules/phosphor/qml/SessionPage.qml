// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import Phosphor.Design
import Phosphor.Settings
import org.phosphor.control as PhosphorControl
import org.phosphor.compositor.controlmodule

SettingsFlickable {
    id: root

    required property QtObject controller
    required property PhosphorControl.ApplicationController settingsApp

    pageMargin: 0
    implicitWidth: Metrics.pageWidth
    implicitHeight: contentColumn.implicitHeight + Metrics.space24
    contentWidth: width
    naturalContentHeight: contentColumn.implicitHeight + Metrics.space24

    ColumnLayout {
        id: contentColumn

        objectName: "sessionContentColumn"
        x: root.centeredContentX
        width: root.centeredContentWidth
        spacing: Metrics.gapSection

        // The tab of the battery comes from the desktop shell, with the order 1.
        TabExtensionSlot {
            objectName: "sessionTabSlot"
            Layout.fillWidth: true
            Accessible.name: PhosphorI18n.i18n("Session and power")
            settingsApp: root.settingsApp
            pageId: "phosphor:session"
            slot: "tabs"
            builtInTabs: [
                {
                    "tabId": "session",
                    "title": PhosphorI18n.i18n("Idle and lock"),
                    "order": 0,
                    "tabComponent": idleLockTab
                },
                {
                    "tabId": "startup",
                    "title": PhosphorI18n.i18n("Startup"),
                    "order": 2,
                    "tabComponent": startupTab
                },
                {
                    "tabId": "environment",
                    "title": PhosphorI18n.i18n("Environment"),
                    "order": 3,
                    "tabComponent": environmentTab
                }
            ]
        }
    }

    Component {
        id: idleLockTab

        IdleLockTab {
            width: parent?.width ?? Metrics.pageWidth
            page: root
            controller: root.controller
            settingsApp: root.settingsApp
        }
    }

    Component {
        id: startupTab

        StartupTab {
            width: parent?.width ?? Metrics.pageWidth
            page: root
            startup: root.controller.startup
        }
    }

    Component {
        id: environmentTab

        EnvironmentTab {
            width: parent?.width ?? Metrics.pageWidth
            page: root
            startup: root.controller.startup
        }
    }
}
