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
            objectName: "workspacesTabSlot"
            Layout.fillWidth: true
            Accessible.name: PhosphorI18n.i18n("Workspaces")
            settingsApp: root.settingsApp
            pageId: "phosphor:workspaces"
            slot: "tabs"
            builtInTabs: [
                {
                    "tabId": "behavior",
                    "title": PhosphorI18n.i18n("Behavior"),
                    "order": 0,
                    "tabComponent": behaviorTab
                },
                {
                    "tabId": "named",
                    "title": PhosphorI18n.i18n("Named workspaces"),
                    "order": 1,
                    "tabComponent": namedTab
                }
            ]
        }
    }

    Component {
        id: behaviorTab

        WorkspacesBehaviorTab {
            width: parent?.width ?? Metrics.pageWidth
            page: root
            controller: root.controller
        }
    }

    Component {
        id: namedTab

        WorkspacesNamedTab {
            width: parent?.width ?? Metrics.pageWidth
            page: root
            controller: root.controller
        }
    }
}
