// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import Phosphor.Design

// The placement mode of the selected workspace, and the actions that change its windows in that mode.
Row {
    id: root

    required property QtObject overview

    readonly property var actions: ({
            "snapping": [[qsTr("Snap all"), "snap-all"]],
            "tiling": [[qsTr("Arrange again"), "retile"], [qsTr("Make it the main window"), "promote"]],
            "scrolling": [[qsTr("Fill the column"), "expand-column"], [qsTr("Same width"), "equalize-columns"]],
            "off": []
        })

    opacity: overview.progress
    spacing: Metrics.gapSection

    Segmented {
        id: mode

        anchors.verticalCenter: parent.verticalCenter
        label: qsTr("Placement")
        options: [
            {
                "value": "snapping",
                "text": qsTr("Snapping")
            },
            {
                "value": "tiling",
                "text": qsTr("Tiling")
            },
            {
                "value": "scrolling",
                "text": qsTr("Scrolling")
            },
            {
                "value": "off",
                "text": qsTr("Off")
            }
        ].filter(option => root.overview.modes.includes(option.value))
        onPicked: value => root.overview.pickMode(value)

        // The control sets its own value on a press, so a binding on `value` would end there.
        Binding {
            target: mode
            property: "value"
            value: root.overview.mode
        }
    }

    Row {
        anchors.verticalCenter: parent.verticalCenter
        spacing: Metrics.space4
        visible: actionButtons.count > 0

        Repeater {
            id: actionButtons

            model: root.actions[root.overview.mode] ?? []

            PushButton {
                required property var modelData

                flat: true
                text: modelData[0]
                onClicked: root.overview.runAction(modelData[1])
            }
        }
    }
}
