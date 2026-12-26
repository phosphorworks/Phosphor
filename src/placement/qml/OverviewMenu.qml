// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import Phosphor.Design

// The menu of one window of the large workspace. The item covers the output, so a press beside the menu only closes it.
FocusScope {
    id: root

    required property QtObject overview
    // Stays while the menu fades out, when the model has no menu any more.
    property var _shown: ({})
    readonly property var _entries: {
        const entries = [
            {
                "section": true,
                "label": _shown.title ?? ""
            },
            {
                "id": "open",
                "label": qsTr("Open"),
                "icon": "window",
                "shortcut": qsTr("Enter")
            },
            {
                "id": "workspaces",
                "label": qsTr("Move to workspace"),
                "icon": "arrowRight",
                "submenu": (_shown.workspaces ?? []).map((name, index) => ({
                            "id": "workspace:" + index,
                            "label": name || qsTr("Workspace %1").arg(index + 1),
                            "checkable": true,
                            "checked": index === _shown.workspace
                        }))
            }
        ];
        const zones = _shown.zones ?? [];
        const rows = [];
        zones.forEach((zone, index) => {
            // A line is between the parts of a split output.
            if (index > 0 && zone.screen !== zones[index - 1].screen)
                rows.push({
                    "separator": true
                });
            rows.push({
                "id": "zone:" + index,
                "label": zone.part ? qsTr("Zone %1, %2").arg(zone.number).arg(zone.part) : qsTr("Zone %1").arg(zone.number),
                "checkable": true,
                "checked": zone.current
            });
        });
        if (rows.length > 0)
            entries.push({
                "id": "zones",
                "label": qsTr("Place in zone"),
                "icon": "zones",
                "submenu": rows
            });
        return entries;
    }
    // The compositor keeps the window of the menu while this is true.
    readonly property bool busy: menu.visible

    function _follow() {
        const next = overview.menu;
        if (next.title === undefined) {
            menu.close();
            return;
        }
        // New entries replace the rows, also below a button that the user holds. So a new title alone changes nothing.
        const listOf = entry => JSON.stringify([entry.workspaces, entry.workspace, entry.zones]);
        if (menu.shown && listOf(next) === listOf(_shown))
            return;
        _shown = next;
        if (!menu.shown)
            menu.open(next.x, next.y);
    }

    focus: true
    Component.onCompleted: _follow()

    Connections {
        target: root.overview

        function onMenuChanged() {
            root._follow();
        }
    }

    ContextMenu {
        id: menu

        anchors.fill: parent
        boundsMargin: Metrics.space8
        accessibleName: root._shown.title ?? ""
        items: root._entries
        onClosed: root.overview.closeMenu()
        onTriggered: id => {
            const [action, index] = id.split(":");
            if (action === "open")
                root.overview.openMenuWindow();
            else if (action === "workspace")
                root.overview.moveMenuWindow(Number(index));
            else if (action === "zone")
                root.overview.placeMenuWindow(Number(index));
        }
    }
}
