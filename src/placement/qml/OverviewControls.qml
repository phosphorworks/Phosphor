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

    readonly property var _loadedModes: root.overview.modes ?? []
    readonly property var _enabledModes: _loadedModes.filter(entry => entry && entry.enabled)
    readonly property var _modeOptions: {
        const result = [];
        for (let i = 0; i < _enabledModes.length; ++i) {
            const entry = _enabledModes[i];
            result.push({
                "value": entry.id,
                "text": entry.name
            });
        }
        if (result.length > 0) {
            result.push({
                "value": "off",
                "text": qsTr("Off")
            });
        }
        return result;
    }
    readonly property bool _showControls: _modeOptions.length > 0
    property int _rowsVersion: 0
    readonly property real _actionsWidth: {
        void _rowsVersion;
        if (!_showControls)
            return 0;
        let widest = 0;
        for (let at = 0; at < rows.count; ++at)
            widest = Math.max(widest, rows.itemAt(at)?.implicitWidth ?? 0);
        return widest;
    }

    readonly property bool _isRefused: overview.refusal !== ""
    readonly property real _rowWidth: _showControls ? mode.implicitWidth + (_actionsWidth > 0 ? Metrics.gapSection + _actionsWidth : 0) : 0
    // The message of a refused mode with two lines of text.
    readonly property int _messageHeight: 2 * Metrics.lineBody + 2 * Metrics.space12
    // Of the small workspaces.
    readonly property int _nameHeight: Metrics.lineCaption
    readonly property real _rowHeight: _showControls ? Math.max(mode.implicitHeight, Metrics.controlHeight) : 0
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
        if (_showControls && (mode.implicitWidth <= 0 || _rowHeight <= 0))
            return;
        overview.measureControls(_showControls ? mode.implicitWidth : 0, _actionsWidth, _rowHeight, _messageHeight, _nameHeight);
    }

    function _takeFocus() {
        if (!_showControls && !_isRefused) {
            root.overview.leaveControls();
            return;
        }
        // A control that has the focus from a press does not take the reason of the key.
        idle.forceActiveFocus();
        const entry = overview.controlsFromEnd ? after : before;
        entry.nextItemInFocusChain(!overview.controlsFromEnd).forceActiveFocus(overview.controlsFromEnd ? Qt.BacktabFocusReason : Qt.TabFocusReason);
    }

    opacity: overview.progress
    implicitWidth: _showControls || _isRefused ? Math.max(controlsAt.x + _rowWidth, _isRefused ? message.x + message.width : 0) + ringRoom : 0
    implicitHeight: _showControls || _isRefused ? Math.max(controlsAt.y + _rowHeight, _isRefused ? message.y + message.height : 0) + ringRoom : 0
    focus: true
    // The button of the message can have the focus when the message goes.
    on_IsRefusedChanged: {
        if (!_isRefused && overview.controlsFocused) {
            if (_showControls) {
                if (message.activeFocus)
                    mode.forceActiveFocus(Qt.TabFocusReason);
            } else {
                idle.forceActiveFocus();
                root.overview.leaveControls();
            }
        } else if (!_isRefused && message.activeFocus) {
            idle.forceActiveFocus();
        }
    }
    on_ShowControlsChanged: {
        if (!_showControls && overview.controlsFocused) {
            if (_isRefused) {
                if (!message.activeFocus)
                    _takeFocus();
            } else {
                idle.forceActiveFocus();
                root.overview.leaveControls();
            }
        }
        _measure();
    }
    on_ActionsWidthChanged: _measure()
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

        activeFocusOnTab: root._showControls || root._isRefused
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
        enabled: root._isRefused && root._showControls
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
        visible: root._showControls
        activeFocusOnTab: root._showControls
        label: qsTr("Placement")
        options: root._modeOptions
        onImplicitWidthChanged: root._measure()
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

        model: root._enabledModes
        onItemAdded: ++root._rowsVersion
        onItemRemoved: (index, item) => {
            if (item && item.activeFocus && root.overview.controlsFocused && root._showControls)
                mode.forceActiveFocus(Qt.TabFocusReason);
            ++root._rowsVersion;
        }

        Row {
            id: actionRow

            required property var modelData
            readonly property string modeId: modelData?.id ?? ""
            readonly property var modeActions: modelData?.overviewActions ?? []

            x: mode.x + mode.implicitWidth + Metrics.gapSection
            y: root.controlsAt.y + (root._rowHeight - height) / 2
            visible: root._showControls
            // An item with `visible` false gets no width, so the row of a different mode is only transparent.
            opacity: enabled ? 1 : 0
            enabled: root._showControls && modeId === root.overview.mode
            spacing: Metrics.space4

            Repeater {
                model: actionRow.modeActions
                onItemRemoved: (index, item) => {
                    if (item && item.activeFocus && root.overview.controlsFocused && root._showControls)
                        mode.forceActiveFocus(Qt.TabFocusReason);
                }

                PushButton {
                    required property var modelData

                    flat: true
                    icon.name: modelData?.icon ?? ""
                    text: modelData?.label ?? ""
                    onClicked: root.overview.runAction(modelData?.id ?? "")

                    Accessible.ignored: !actionRow.enabled
                    // The row of a different mode takes the place of this one.
                    onActiveFocusChanged: if (!activeFocus && !actionRow.enabled && root.overview.controlsFocused && root._showControls)
                        mode.forceActiveFocus(Qt.TabFocusReason)
                }
            }
        }
    }

    Item {
        id: after

        activeFocusOnTab: root._showControls || root._isRefused
        onActiveFocusChanged: if (activeFocus)
            root.overview.leaveControls()
    }
}
