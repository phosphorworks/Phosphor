// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import Phosphor.Design
import Phosphor.Settings
import org.phosphor.compositor.controlmodule

// How many workspaces there are, and how the user goes from one to the next.
Column {
    id: root

    required property SettingsFlickable page
    required property QtObject controller

    // A search for the number goes to the switch that shows its row.
    function _placeCountAnchor(): void {
        if (controller.dynamic)
            page.registerSearchAnchor("workspaceCount", dynamicRow);
        else
            page.unregisterSearchAnchor("workspaceCount", dynamicRow);
    }

    spacing: Metrics.gapSection
    Component.onCompleted: _placeCountAnchor()

    Connections {
        function onStateChanged(): void {
            root._placeCountAnchor();
        }

        target: root.controller
    }

    SettingSection {
        width: parent.width
        text: PhosphorI18n.i18n("Workspaces")

        SettingGroup {
            width: parent.width

            SwitchRow {
                id: dynamicRow

                page: root.page
                anchor: "dynamicWorkspaces"
                text: PhosphorI18n.i18n("Dynamic workspaces")
                value: root.controller.dynamic
                modified: !value
                onReset: root.controller.dynamic = true
                onEdited: on => root.controller.dynamic = on
            }

            PageRow {
                id: countRow

                page: root.page
                anchor: "workspaceCount"
                visible: !root.controller.dynamic
                searchable: !root.controller.dynamic
                text: PhosphorI18n.i18n("Number of workspaces")
                modified: root.controller.count !== 4
                onReset: root.controller.count = 4

                NumberField {
                    objectName: "workspaceCountControl"
                    from: 1
                    to: root.controller.maxCount
                    number: root.controller.count
                    Accessible.name: countRow.text
                    onEdited: count => root.controller.count = count
                }
            }

            ChoiceRow {
                page: root.page
                anchor: "workspacesPerScreen"
                text: PhosphorI18n.i18n("Workspaces across screens")
                options: [
                    {
                        "value": false,
                        "text": PhosphorI18n.i18nc("all screens have the same workspaces", "Shared")
                    },
                    {
                        "value": true,
                        "text": PhosphorI18n.i18nc("each screen has its own workspaces", "Separate")
                    }
                ]
                value: root.controller.perOutput
                modified: value
                onReset: root.controller.perOutput = false
                onEdited: separate => root.controller.perOutput = separate
            }

            ChoiceRow {
                page: root.page
                anchor: "workspaceWrap"
                text: PhosphorI18n.i18n("After the last workspace")
                options: [
                    {
                        "value": false,
                        "text": PhosphorI18n.i18nc("after the last workspace", "Stop")
                    },
                    {
                        "value": true,
                        "text": PhosphorI18n.i18nc("after the last workspace", "Go to first")
                    }
                ]
                value: root.controller.wrap
                modified: value
                onReset: root.controller.wrap = false
                onEdited: wraps => root.controller.wrap = wraps
            }
        }
    }
}
