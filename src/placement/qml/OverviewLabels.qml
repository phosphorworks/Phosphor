// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import Phosphor.Design

// The parts of the overview that take no input: the chips, the titles of the windows in the large workspace, its empty
// zones, the small workspaces and the scroll bars. The compositor draws the windows of the large workspace, and it gives
// the place of each part.
Item {
    id: root

    required property QtObject overview
    // Each list has a number as its model and not the list itself, so an item stays and moves when a value changes.
    // These stand in for an entry that is gone, until its item goes too.
    readonly property var _noWindow: ({
            "x": 0,
            "y": 0,
            "width": 0,
            "height": 0,
            "title": "",
            "spokenTitle": "",
            "icon": "",
            "selected": false,
            "urgent": false,
            "onStrip": false,
            "header": [],
            "tabs": []
        })
    readonly property var _noWorkspace: ({
            "name": "",
            "urgent": false,
            "windows": []
        })

    function _nameOf(index: int): string {
        if (index < 0)
            return "";
        const name = overview.workspaces[index]?.name || qsTr("Workspace %1").arg(index + 1);
        // The name comes last, because it can have a "%1" of its own.
        return qsTr("%3, %1 of %2").arg(index + 1).arg(overview.workspaces.length).arg(name);
    }

    // The windows have no keyboard focus here, so a screen reader does not follow the selection by itself.
    function _announce(isOtherWorkspace: bool) {
        const window = overview.windows.find(entry => entry.selected);
        const parts = isOtherWorkspace && overview.selected >= 0 ? [_nameOf(overview.selected)] : [];
        if (window)
            parts.push(window.urgent || window.tabs.some(tab => tab.urgent) ? qsTr("%1, needs attention").arg(window.spokenTitle) : window.spokenTitle);
        else if (overview.windows.length === 0)
            parts.push(qsTr("no windows"));
        if (parts.length > 0)
            Accessible.announce(parts.join(", "), Accessible.Assertive);
    }

    opacity: overview.progress
    Accessible.role: Accessible.Grouping
    Accessible.name: qsTr("Overview")
    Component.onCompleted: if (overview.keyOutput)
        _announce(true)

    Connections {
        function onSelectionChanged(isOtherWorkspace) {
            root._announce(isOtherWorkspace);
        }

        target: root.overview
    }

    Repeater {
        model: root.overview.chips

        Item {
            id: place

            required property var modelData

            x: modelData.x
            y: modelData.y
            width: modelData.width
            height: modelData.height

            // The compositor asks for the width of the whole text and gives a long one less.
            Chip {
                id: whole

                visible: false
                Accessible.ignored: true
                iconName: place.modelData.icon
                text: place.modelData.text
                onImplicitWidthChanged: root.overview.measureChip(text, implicitWidth)
                Component.onCompleted: root.overview.measureChip(text, implicitWidth)
            }

            Chip {
                anchors.fill: parent
                iconName: place.modelData.icon
                text: place.modelData.text
                tone: place.modelData.active ? "accent" : "neutral"
                Accessible.name: place.modelData.icon === "layers" ? qsTr("Project %1").arg(place.modelData.text) : place.modelData.text
            }
        }
    }

    // The cursor of the arrow keys on a workspace with no window. It is around the card of the large workspace.
    Item {
        x: root.overview.picture.x - Metrics.space8
        y: root.overview.picture.y - Metrics.space8
        width: root.overview.picture.width + 2 * Metrics.space8
        height: root.overview.picture.height + 2 * Metrics.space8

        FocusRing {
            around: Metrics.radiusCard
            visible: root.overview.cursor && root.overview.windows.length === 0
        }
    }

    // The picture of the large workspace. It has the scale of the windows while the overview opens or closes.
    Item {
        x: root.overview.stageOrigin.x
        y: root.overview.stageOrigin.y
        width: root.overview.picture.width
        height: root.overview.picture.height
        scale: root.overview.stageScale
        transformOrigin: Item.TopLeft
        clip: true

        Accessible.role: Accessible.Grouping
        Accessible.name: root._nameOf(root.overview.selected)
        Accessible.ignored: root.overview.selected < 0

        // The zones are below the windows, and the compositor draws the windows below this item. So a zone shows only the
        // parts that no window covers.
        Repeater {
            model: root.overview.zones

            Item {
                id: zone

                required property var modelData

                x: modelData.x
                y: modelData.y
                width: modelData.width
                height: modelData.height

                Accessible.role: Accessible.StaticText
                Accessible.name: qsTr("Zone %1, empty").arg(modelData.number)

                Repeater {
                    model: zone.modelData.parts

                    Item {
                        id: zonePart

                        required property var modelData

                        x: modelData.x
                        y: modelData.y
                        width: modelData.width
                        height: modelData.height
                        clip: true

                        ZoneFrame {
                            x: -zonePart.x
                            y: -zonePart.y
                            width: zone.width
                            height: zone.height
                            radius: Metrics.radiusControl
                            label: zone.modelData.number
                            Accessible.ignored: true
                        }
                    }
                }
            }
        }

        Item {
            anchors.fill: parent

            Accessible.role: Accessible.List
            Accessible.name: qsTr("Windows")

            Repeater {
                model: root.overview.windows.length

                OverviewTitle {
                    required property int index

                    window: root.overview.windows[index] ?? root._noWindow
                    offset: window.onStrip ? root.overview.stripOffset : Qt.point(0, 0)
                    cursor: root.overview.cursor
                    onPicked: root.overview.openWindow(index)
                }
            }
        }

        // An empty workspace has one quiet icon in the place of its windows.
        Icon {
            anchors.centerIn: parent
            visible: root.overview.windows.length === 0 && root.overview.zones.length === 0
            name: "window"
            size: Metrics.iconLarge
            color: Theme.muted
        }
    }

    OverviewBar {
        bar: root.overview.stripBar
    }

    Item {
        x: root.overview.column.x
        y: root.overview.column.y
        width: root.overview.column.width
        height: root.overview.column.height
        clip: root.overview.columnBar.place.width > 0

        Accessible.role: Accessible.List
        Accessible.name: qsTr("Workspaces")

        Repeater {
            model: root.overview.workspaces.length

            OverviewWorkspace {
                required property int index
                readonly property real at: index * root.overview.cardStep - root.overview.columnOffset

                x: root.overview.upright ? at : 0
                y: root.overview.upright ? 0 : at
                width: root.overview.card.width
                height: root.overview.card.height
                workspace: root.overview.workspaces[index] ?? root._noWorkspace
                number: index + 1
                selected: index === root.overview.selected
                hovered: index === root.overview.hovered
                isTarget: index === root.overview.target
                renamed: index === root.overview.renamed
                onPicked: root.overview.selectWorkspace(index)
                Accessible.name: root._nameOf(index)
            }
        }
    }

    OverviewBar {
        bar: root.overview.columnBar
    }
}
