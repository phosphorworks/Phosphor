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
            "edge": 1,
            "urgent": false,
            "onStrip": false,
            "header": [],
            "tabs": []
        })
    readonly property var _noZone: ({
            "x": 0,
            "y": 0,
            "width": 0,
            "height": 0,
            "number": 0,
            "occupied": true,
            "fillable": false,
            "hovered": false,
            "parts": []
        })
    readonly property var _noWorkspace: ({
            "name": "",
            "urgent": false,
            "windows": [],
            "looseIcons": []
        })

    readonly property bool _isEmpty: overview.windows.length === 0 && overview.cards.length === 0

    // A press on a tab opens it, and the compositor handles the pointer.
    function _placeTabs() {
        const places = [];
        for (let i = 0; i < titles.count; ++i)
            places.push(...(titles.itemAt(i)?.tabPlaces() ?? []));
        overview.placeTabs(places);
    }

    function _nameOf(index: int): string {
        if (index < 0)
            return "";
        const name = overview.workspaces[index]?.name || qsTr("Workspace %1").arg(index + 1);
        // The name comes last, because it can have a "%1" of its own.
        return qsTr("%3, %1 of %2").arg(index + 1).arg(overview.workspaces.length).arg(name);
    }

    // The windows have no keyboard focus here, so a screen reader does not follow the selection by itself.
    function _announce(isOtherWorkspace: bool) {
        const window = overview.windows.find(entry => entry.selected) ?? overview.cards.find(entry => entry.selected);
        const parts = isOtherWorkspace && overview.selected >= 0 ? [_nameOf(overview.selected)] : [];
        if (window)
            parts.push(window.urgent || window.tabs?.some(tab => tab.urgent) ? qsTr("%1, needs attention").arg(window.spokenTitle) : window.spokenTitle);
        else if (_isEmpty)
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

        function onWindowsChanged() {
            Qt.callLater(root._placeTabs);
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
            visible: root.overview.cursor && root._isEmpty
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
            model: root.overview.zones.length

            Item {
                id: zone

                required property int index
                readonly property var entry: root.overview.zones[index] ?? root._noZone

                x: entry.x
                y: entry.y
                width: entry.width
                height: entry.height

                Accessible.role: Accessible.Button
                Accessible.name: qsTr("Zone %1, empty").arg(entry.number)
                Accessible.description: qsTr("Puts the selected window here")
                Accessible.ignored: !entry.fillable
                Accessible.onPressAction: root.overview.fillZone(index)

                Repeater {
                    model: zone.entry.parts.length

                    Item {
                        id: zonePart

                        required property int index
                        readonly property var place: zone.entry.parts[index] ?? null

                        x: place?.x ?? 0
                        y: place?.y ?? 0
                        width: place?.width ?? 0
                        height: place?.height ?? 0
                        clip: true

                        ZoneFrame {
                            x: -zonePart.x
                            y: -zonePart.y
                            width: zone.width
                            height: zone.height
                            radius: Metrics.radiusControl
                            label: zone.entry.number
                            Accessible.ignored: true

                            Rectangle {
                                anchors.fill: parent
                                radius: parent.radius
                                color: zone.entry.hovered ? Theme.hover : "transparent"

                                Behavior on color {
                                    Tint {}
                                }
                            }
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
                id: titles

                model: root.overview.windows.length

                OverviewTitle {
                    window: root.overview.windows[index] ?? root._noWindow
                    offset: window.onStrip ? root.overview.stripOffset : Qt.point(0, 0)
                    cursor: root.overview.cursor
                    onPicked: root.overview.openWindow(index)
                    onTabPicked: tab => root.overview.openTab(index, tab)
                    onTabsPlaced: Qt.callLater(root._placeTabs)
                }
            }
        }

        // All zones of the layout, while the user drags a window to one.
        Repeater {
            model: root.overview.zoneAt >= 0 ? root.overview.zones : []

            ZoneFrame {
                required property var modelData
                required property int index

                x: modelData.x
                y: modelData.y
                width: modelData.width
                height: modelData.height
                radius: Metrics.radiusControl
                label: modelData.number
                active: index === root.overview.zoneAt
                Accessible.ignored: true
            }
        }

        // An empty workspace has one quiet icon in the place of its windows.
        Icon {
            anchors.centerIn: parent
            visible: root._isEmpty && root.overview.zones.length === 0
            name: "window"
            size: Metrics.iconLarge
            color: Theme.muted
        }
    }

    OverviewCards {
        overview: root.overview
    }

    // Outside the picture, whose edge would cut it.
    OverviewDragCard {
        readonly property var zone: root.overview.zones[root.overview.zoneAt] ?? null

        visible: zone !== null && title !== ""
        asTab: root.overview.draggedAsTab
        title: root.overview.dragged
        x: root.overview.picture.x + (zone?.x ?? 0) + ((zone?.width ?? 0) - width) / 2
        y: root.overview.picture.y + (zone?.y ?? 0) + (zone?.height ?? 0) * 0.7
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

            // The items of a small workspace come in one of the first frames, and then they stay.
            Loader {
                id: place

                objectName: "smallWorkspace"
                required property int index
                readonly property real at: index * root.overview.cardStep - root.overview.columnOffset
                readonly property bool isNear: Math.abs(index - root.overview.selected) < root.overview.columnReach
                property bool isMade: false
                property bool hasStarted: false
                // One that comes later than the labels fades in, but not below an open name field.
                property bool fades: false

                x: root.overview.upright ? at : 0
                y: root.overview.upright ? 0 : at
                width: root.overview.card.width
                height: root.overview.card.height
                active: isMade
                opacity: isMade ? 1 : 0
                onIsNearChanged: if (hasStarted && isNear && !isMade) {
                    fades = root.overview.renamed < 0;
                    isMade = true;
                }
                Component.onCompleted: {
                    isMade = isNear;
                    hasStarted = true;
                }

                Behavior on opacity {
                    enabled: place.fades

                    Fade {
                        duration: Motion.fadeFast
                    }
                }

                sourceComponent: OverviewWorkspace {
                    workspace: root.overview.workspaces[place.index] ?? root._noWorkspace
                    number: place.index + 1
                    selected: place.index === root.overview.selected
                    hovered: place.index === root.overview.hovered
                    isTarget: place.index === root.overview.target
                    dragged: root.overview.dragged
                    renamed: place.index === root.overview.renamed
                    onPicked: root.overview.selectWorkspace(place.index)
                    Accessible.name: root._nameOf(place.index)
                }
            }
        }
    }

    OverviewBar {
        bar: root.overview.columnBar
    }
}
