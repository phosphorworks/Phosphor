// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import Phosphor.Design

// The placement mode of the selected workspace, and the actions that change its windows in that mode. The controls have
// one size in each mode, so the mode control does not move when the actions change.
//
// Tab comes here from the windows. After the last control, and before the first one, it goes back to them. The keys
// that move in the overview also work here, when no control uses them. Return does nothing here.
//
// The message of a refused mode has a place of its own beside the controls, or above them on a narrow output. It is in
// this window, so that Tab comes to its button.
FocusScope {
    id: root

    required property QtObject overview
    // The focus ring is outside a control, and the window cuts what is outside of it.
    readonly property int ringRoom: Math.ceil(Metrics.focusOffset)

    readonly property var actions: ({
            "snapping": [["zones", qsTr("Snap all"), "snap-all"], ["edit", qsTr("Edit the layout"), "edit-layout"]],
            "tiling": [["sync", qsTr("Arrange again"), "retile"], ["star", qsTr("Make it the main window"), "promote"]],
            "scrolling": [["fullscreen", qsTr("Fill the column"), "expand-column"], ["scrolling", qsTr("Same width"), "equalize-columns"], ["edit", qsTr("Edit the layout"), "edit-layout"]]
        })
    readonly property real _actionsWidth: {
        let widest = 0;
        for (let at = 0; at < rows.count; ++at)
            widest = Math.max(widest, rows.itemAt(at)?.implicitWidth ?? 0);
        return widest;
    }

    readonly property bool _isRefused: overview.refusal !== ""
    readonly property real _rowWidth: mode.implicitWidth + Metrics.gapSection + _actionsWidth
    // The message of a refused mode with two lines of text.
    readonly property int _messageHeight: 2 * Metrics.lineBody + 2 * Metrics.space12
    // Of the small workspaces.
    readonly property int _nameHeight: Metrics.lineCaption
    readonly property real _rowHeight: Math.max(mode.implicitHeight, Metrics.controlHeight)
    // The top left corner of the controls. The compositor puts it at the same place with a message and without one.
    readonly property point controlsAt: {
        if (!_isRefused)
            return Qt.point(ringRoom, ringRoom);
        if (overview.messageBeside)
            return Qt.point(ringRoom + message.width + Metrics.gapSection, ringRoom + Math.max(0, Math.round((message.height - _rowHeight) / 2)));
        return Qt.point(ringRoom + Math.max(0, Math.round((message.width - _rowWidth) / 2)), ringRoom + message.height + Metrics.gapLoose);
    }

    // The compositor places the large workspace above the controls, so it asks for their size.
    function _measure() {
        overview.measureControls(mode.implicitWidth, _actionsWidth, _rowHeight, _messageHeight, _nameHeight);
    }

    function _takeFocus() {
        // A control that has the focus from a press does not take the reason of the key.
        idle.forceActiveFocus();
        const entry = overview.controlsFromEnd ? after : before;
        entry.nextItemInFocusChain(!overview.controlsFromEnd).forceActiveFocus(overview.controlsFromEnd ? Qt.BacktabFocusReason : Qt.TabFocusReason);
    }

    opacity: overview.progress
    implicitWidth: Math.max(controlsAt.x + _rowWidth, _isRefused ? message.x + message.width : 0) + ringRoom
    implicitHeight: Math.max(controlsAt.y + _rowHeight, _isRefused ? message.y + message.height : 0) + ringRoom
    focus: true
    // The button of the message can have the focus when the message goes.
    on_IsRefusedChanged: if (!_isRefused && message.activeFocus)
        (overview.controlsFocused ? mode : idle).forceActiveFocus(Qt.TabFocusReason)
    on_RowWidthChanged: _measure()
    on_RowHeightChanged: _measure()
    on_MessageHeightChanged: _measure()
    on_NameHeightChanged: _measure()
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

        // The message does not get the focus, so a screen reader does not find it by itself.
        function onRefused(text) {
            messageText.Accessible.announce(text, Accessible.Assertive);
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

    // With a message, the window has empty parts. A press there is a press beside the workspaces.
    MouseArea {
        anchors.fill: parent
        enabled: root._isRefused
        onClicked: root.overview.dismiss()
    }

    // A press on the text of the message or between two controls does nothing.
    MouseArea {
        anchors.fill: message
        enabled: root._isRefused
    }

    MouseArea {
        x: root.controlsAt.x
        y: root.controlsAt.y
        width: root._rowWidth
        height: root._rowHeight
        enabled: root._isRefused
    }

    FocusScope {
        id: message

        x: root.overview.messageBeside ? root.ringRoom : root.controlsAt.x + Math.round((root._rowWidth - width) / 2)
        y: root.overview.messageBeside ? root.controlsAt.y + Math.round((root._rowHeight - height) / 2) : root.ringRoom
        width: root.overview.messageWidth
        height: messageText.implicitHeight
        visible: root._isRefused

        InlineMessage {
            id: messageText

            anchors.fill: parent
            kind: "error"
            text: root.overview.refusal
            dismissable: true
            onDismissed: root.overview.dismissRefusal()
        }
    }

    Segmented {
        id: mode

        x: root.controlsAt.x
        y: root.controlsAt.y + (root._rowHeight - height) / 2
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
            y: root.controlsAt.y + (root._rowHeight - height) / 2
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
