// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import Phosphor.Design

// The placement mode of the selected workspace, and the actions that change its windows in that mode. The controls have
// one size in each mode, so the mode control does not move when the actions change.
Item {
    id: root

    required property QtObject overview

    readonly property var actions: ({
            "snapping": [["zones", qsTr("Snap all"), "snap-all"]],
            "tiling": [["sync", qsTr("Arrange again"), "retile"], ["star", qsTr("Make it the main window"), "promote"]],
            "scrolling": [["fullscreen", qsTr("Fill the column"), "expand-column"], ["scrolling", qsTr("Same width"), "equalize-columns"]]
        })
    readonly property real _actionsWidth: {
        let widest = 0;
        for (let at = 0; at < rows.count; ++at)
            widest = Math.max(widest, rows.itemAt(at)?.implicitWidth ?? 0);
        return widest;
    }

    // The compositor places the large workspace above the controls, so it asks for their size.
    function _measure() {
        overview.measureControls(mode.implicitWidth, _actionsWidth, implicitHeight);
    }

    opacity: overview.progress
    implicitWidth: mode.implicitWidth + Metrics.gapSection + _actionsWidth
    implicitHeight: Math.max(mode.implicitHeight, Metrics.controlHeight)
    onImplicitWidthChanged: _measure()
    onImplicitHeightChanged: _measure()
    Component.onCompleted: _measure()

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

    Repeater {
        id: rows

        model: Object.keys(root.actions)

        Row {
            id: actionRow

            required property string modelData

            x: mode.implicitWidth + Metrics.gapSection
            anchors.verticalCenter: parent.verticalCenter
            // An item with `visible` false gets no width, so the row of a different mode is only transparent.
            opacity: enabled ? 1 : 0
            enabled: modelData === root.overview.mode
            spacing: Metrics.space4

            Repeater {
                model: root.actions[actionRow.modelData]

                PushButton {
                    required property var modelData

                    flat: true
                    icon.name: modelData[0]
                    text: modelData[1]
                    onClicked: root.overview.runAction(modelData[2])

                    Accessible.ignored: !actionRow.enabled
                }
            }
        }
    }
}
