// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import Phosphor.Design

// The placement mode of the selected workspace, and the actions that change its windows in that mode. The controls have
// one size in each mode, so the mode control does not move when the actions change.
//
// Tab comes here from the windows. After the last control, and before the first one, it goes back to them. The keys
// that move in the overview also work here, when no control uses them. Return does nothing here.
FocusScope {
    id: root

    required property QtObject overview
    // The focus ring is outside a control, and the window cuts what is outside of it.
    readonly property int ringRoom: Math.ceil(Metrics.focusOffset)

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
        overview.measureControls(mode.implicitWidth, _actionsWidth, implicitHeight - 2 * ringRoom);
    }

    function _takeFocus() {
        // A control that has the focus from a press does not take the reason of the key.
        idle.forceActiveFocus();
        const entry = overview.controlsFromEnd ? after : before;
        entry.nextItemInFocusChain(!overview.controlsFromEnd).forceActiveFocus(overview.controlsFromEnd ? Qt.BacktabFocusReason : Qt.TabFocusReason);
    }

    opacity: overview.progress
    implicitWidth: mode.implicitWidth + Metrics.gapSection + _actionsWidth + 2 * ringRoom
    implicitHeight: Math.max(mode.implicitHeight, Metrics.controlHeight) + 2 * ringRoom
    focus: true
    onImplicitWidthChanged: _measure()
    onImplicitHeightChanged: _measure()
    Component.onCompleted: _measure()
    Keys.onPressed: event => event.accepted = overview.passKey(event.key, event.modifiers)

    // The window gets the keyboard after the control has the focus, and that takes the reason away. The ring needs it.
    Window.onActiveChanged: {
        const item = Window.activeFocusItem;
        if (Window.active && overview.controlsFocused && item && item.focusReason !== undefined)
            item.focusReason = Qt.TabFocusReason;
    }

    Connections {
        target: root.overview

        function onControlsFocusChanged() {
            if (root.overview.controlsFocused)
                root._takeFocus();
            else
                idle.forceActiveFocus();
        }
    }

    // Has the focus while the windows have the keyboard, so that no control shows a ring.
    Item {
        id: idle

        focus: true
    }

    Item {
        id: before

        activeFocusOnTab: true
        onActiveFocusChanged: if (activeFocus)
            root.overview.leaveControls()
    }

    Segmented {
        id: mode

        x: root.ringRoom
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

            x: mode.x + mode.implicitWidth + Metrics.gapSection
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
                    // The row of a different mode takes the place of this one.
                    onActiveFocusChanged: if (!activeFocus && !actionRow.enabled && root.overview.controlsFocused)
                        mode.forceActiveFocus(Qt.TabFocusReason)
                }
            }
        }
    }

    Item {
        id: after

        activeFocusOnTab: true
        onActiveFocusChanged: if (activeFocus)
            root.overview.leaveControls()
    }
}
