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
    contentWidth: width
    naturalContentHeight: pageColumn.implicitHeight + Metrics.space16

    ColumnLayout {
        id: pageColumn

        objectName: "pageColumn"
        x: root.centeredContentX
        width: root.centeredContentWidth

        TabExtensionSlot {
            objectName: "pointerTabSlot"
            Layout.fillWidth: true
            Accessible.name: PhosphorI18n.i18n("Pointer")
            settingsApp: root.settingsApp
            pageId: "phosphor:pointer"
            slot: "tabs"
            builtInTabs: [
                {
                    "tabId": "devices",
                    "title": PhosphorI18n.i18n("Devices"),
                    "order": 0,
                    "tabComponent": devicesTab
                },
                {
                    "tabId": "tablet",
                    "title": PhosphorI18n.i18n("Tablet and touch"),
                    "order": 1,
                    "tabComponent": tabletTab
                },
                {
                    "tabId": "look",
                    "title": PhosphorI18n.i18nc("the look of the pointer", "Look"),
                    "order": 2,
                    "tabComponent": lookTab
                }
            ]
        }
    }

    Component {
        id: devicesTab

        PointerDevicesTab {
            width: parent?.width ?? Metrics.pageWidth
            page: root
            controller: root.controller
        }
    }

    Component {
        id: tabletTab

        PointerTabletTab {
            width: parent?.width ?? Metrics.pageWidth
            page: root
            controller: root.controller
        }
    }

    Component {
        id: lookTab

        PointerLookTab {
            width: parent?.width ?? Metrics.pageWidth
            page: root
            controller: root.controller
        }
    }
}
