// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import Phosphor.Design

// The title of a window in the large workspace, and its tabs below it. The compositor draws the window and its edge.
// A higher window can cover a part of the title, so the item shows only the parts of `window.header`. The heights 36 and
// 26 are also kOverviewTitleHeight and kOverviewTabsHeight in core/OverviewLayout.h, where the compositor uses them.
Item {
    id: root

    required property var window
    property point offset // how far the user moved the strip
    // The keyboard cursor is on this window.
    property bool cursor: false
    signal picked
    signal tabPicked(int tab)
    signal tabsPlaced
    required property int index

    // The places of the tabs in this item.
    function tabPlaces(): var {
        const places = [];
        for (let i = 0; i < readerTabs.count; ++i) {
            const tab = readerTabs.itemAt(i);
            if (tab)
                places.push({
                    "window": index,
                    "tab": i,
                    "x": tabRow.x + tab.x,
                    "y": tabRow.y,
                    "width": tab.width,
                    "height": tab.height
                });
        }
        return places;
    }

    readonly property real line: window.selected ? Metrics.focusWidth : Metrics.lineWidth
    // The compositor draws the edge, which is also wide below the pointer. Only the ground makes place for it, so the text
    // does not move.
    readonly property real edge: window.edge

    x: window.x - offset.x
    y: window.y - offset.y
    width: window.width
    height: window.height

    Accessible.role: Accessible.ListItem
    Accessible.name: window.spokenTitle
    Accessible.description: window.urgent ? qsTr("Needs attention") : ""
    Accessible.selectable: true
    Accessible.selected: window.selected
    Accessible.onPressAction: picked()

    // The compositor draws the window with the cursor on top, so nothing covers the frame.
    Rectangle {
        z: 1
        anchors.fill: parent
        anchors.margins: root.line + Metrics.space2
        visible: root.cursor && root.window.selected
        radius: Metrics.radiusControl - anchors.margins
        color: "transparent"
        border.width: Metrics.focusWidth
        border.color: Theme.focus
    }

    // The places of the tabs, for the pointer and for a screen reader. Each part of the title draws all tabs, and a window
    // that is covered has no part.
    Row {
        id: tabRow

        readonly property int count: root.window.tabs.length
        // Each tab gets the same part of the row at most, so the last one shows its dot too.
        readonly property real most: Math.max(0, (root.width - 2 * x + spacing) / Math.max(1, count) - spacing)

        x: root.line + Metrics.space8
        y: 36 + root.line
        height: 26
        spacing: Metrics.space6
        Accessible.role: Accessible.PageTabList
        Accessible.name: qsTr("Tabs")
        Accessible.ignored: count === 0
        onPositioningComplete: root.tabsPlaced()

        Repeater {
            id: readerTabs

            model: tabRow.count

            Item {
                id: readerTab

                required property int index
                readonly property var entry: root.window.tabs[index] ?? null

                width: Math.min(Math.ceil(measure.advanceWidth) + 2 * Metrics.space8, tabRow.most)
                height: tabRow.height

                Accessible.role: Accessible.PageTab
                Accessible.name: entry?.spokenTitle ?? ""
                Accessible.description: entry?.urgent === true ? qsTr("Needs attention") : ""
                Accessible.selectable: true
                Accessible.selected: entry?.current === true
                Accessible.onPressAction: root.tabPicked(index)

                TextMetrics {
                    id: measure

                    font.family: Metrics.fontUi
                    font.pixelSize: Metrics.textCaption
                    font.weight: Metrics.weightStrong
                    text: readerTab.entry?.title ?? ""
                }
            }
        }
    }

    Repeater {
        model: root.window.header.length

        Item {
            id: part

            required property int index
            readonly property var place: root.window.header[index] ?? null

            x: place?.x ?? 0
            y: place?.y ?? 0
            width: place?.width ?? 0
            height: place?.height ?? 0
            clip: true

            Item {
                x: root.line - part.x
                y: root.line - part.y
                width: root.width - 2 * root.line
                height: 36

                Rectangle {
                    objectName: "titleGround"
                    anchors.fill: parent
                    anchors.topMargin: root.edge - root.line
                    anchors.leftMargin: root.edge - root.line
                    anchors.rightMargin: root.edge - root.line
                    topLeftRadius: Metrics.radiusControl - root.edge
                    topRightRadius: topLeftRadius
                    color: Theme.surface
                }

                Image {
                    id: icon

                    x: Metrics.padCard - root.line
                    anchors.verticalCenter: parent.verticalCenter
                    width: Metrics.iconSmall
                    height: Metrics.iconSmall
                    sourceSize: Qt.size(width * Screen.devicePixelRatio, height * Screen.devicePixelRatio)
                    source: root.window.icon
                }

                Text {
                    anchors.left: icon.right
                    anchors.leftMargin: Metrics.iconGap
                    anchors.right: parent.right
                    anchors.rightMargin: Metrics.space8 + (badge.visible ? Metrics.space12 + badge.width : 0)
                    anchors.verticalCenter: parent.verticalCenter
                    text: root.window.title
                    textFormat: Text.PlainText
                    elide: Text.ElideRight
                    color: root.window.selected ? Theme.text : Theme.muted
                    font.family: Metrics.fontUi
                    font.pixelSize: Metrics.textLabel
                    font.weight: Metrics.weightStrong
                }

                Badge {
                    id: badge

                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.margins: Metrics.space12 - root.line
                    visible: root.window.urgent
                }
            }

            Rectangle {
                objectName: "tabsGround"
                x: root.edge - part.x
                y: 36 + root.line - part.y
                width: root.width - 2 * root.edge
                height: 26
                visible: root.window.tabs.length > 0
                color: Theme.sidebar

                Row {
                    id: tabs

                    x: Metrics.space8 + root.line - root.edge
                    anchors.verticalCenter: parent.verticalCenter
                    spacing: Metrics.space6

                    Repeater {
                        model: tabRow.count

                        Chip {
                            id: tab

                            required property int index
                            readonly property var entry: root.window.tabs[index] ?? null

                            width: Math.min(Math.ceil(implicitWidth), tabRow.most)
                            text: entry?.title ?? ""
                            Accessible.ignored: true
                            tone: entry?.current === true ? "accent" : "neutral"

                            // At the corner, as on an app in the dock.
                            Badge {
                                anchors.right: parent.right
                                anchors.top: parent.top
                                anchors.margins: -Metrics.space2
                                visible: tab.entry?.urgent === true
                            }
                        }
                    }
                }
            }
        }
    }
}
