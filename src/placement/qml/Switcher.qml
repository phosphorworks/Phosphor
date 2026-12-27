// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import Phosphor.Design

// The window switcher of Alt+Tab: one row with a live picture of each window, and the last used window first. The
// title of the selected window, or its application id when it has none, is the only text. The row never becomes a grid. When the windows do not fit, it scrolls
// to the selected window.
Rectangle {
    id: root

    // The SwitcherModel.
    required property QtObject windows
    // The most width that the switcher gets.
    required property real room
    // True while the compositor draws a blur behind the panel. Only the compositor writes it.
    property bool backdropBlurred: false

    readonly property real _cell: 184
    // One window has space for a title that is longer than its picture.
    readonly property real _least: 360

    // The switcher has no keyboard focus, so a screen reader does not follow the selection by itself.
    function _announce() {
        if (windows.current >= 0)
            Accessible.announce(cells.itemAt(windows.current)?.Accessible.name ?? windows.currentTitle, Accessible.Assertive);
    }
    // Moves the row so that the selected window shows.
    function _reveal() {
        const middle = (windows.current + 0.5) * _cell + windows.current * strip.spacing - view.width / 2;
        view.contentX = Math.max(0, Math.min(view.contentWidth - view.width, middle));
    }

    implicitWidth: Math.max(view.width, Math.min(_least, room - 2 * Metrics.padCard)) + 2 * Metrics.padCard
    implicitHeight: content.implicitHeight + 2 * Metrics.padCard
    radius: Metrics.radiusSurface
    color: backdropBlurred ? Theme.shellSurface : Theme.surface
    border.width: Metrics.lineWidth
    border.color: Theme.line

    Accessible.role: Accessible.List
    Accessible.name: qsTr("Windows")

    Connections {
        function onCurrentChanged() {
            root._reveal();
        }
        function onCurrentWindowChanged() {
            root._announce();
        }

        target: root.windows
    }

    Column {
        id: content

        x: Metrics.padCard
        y: Metrics.padCard
        width: parent.width - 2 * Metrics.padCard
        spacing: Metrics.gapLoose

        Flickable {
            id: view

            property bool ready: false

            anchors.horizontalCenter: parent.horizontalCenter
            width: Math.min(contentWidth, root.room - 2 * Metrics.padCard)
            height: strip.height
            contentWidth: strip.width
            contentHeight: height
            interactive: contentWidth > width + 1
            boundsBehavior: Flickable.StopAtBounds
            clip: interactive
            onWidthChanged: root._reveal()
            onContentWidthChanged: root._reveal()
            // The switcher opens at the selected window, and only later moves are springs.
            Component.onCompleted: {
                root._reveal();
                root._announce();
                ready = true;
            }

            Behavior on contentX {
                enabled: view.ready && !view.dragging

                FlowSpring {}
            }

            Row {
                id: strip

                spacing: Metrics.gap

                Repeater {
                    id: cells

                    model: root.windows

                    // The selected window has the tint of the current row and the accent edge.
                    Rectangle {
                        id: cell

                        required property int index
                        required property string title
                        required property string appId
                        required property string picture
                        required property string icon
                        required property bool minimized
                        required property bool urgent
                        readonly property bool isCurrent: index === root.windows.current

                        width: root._cell
                        height: 124
                        radius: Metrics.radiusCard
                        color: isCurrent ? Theme.selected : pointer.hovered ? Theme.hover : "transparent"
                        border.width: isCurrent ? Metrics.focusWidth : 0
                        border.color: Theme.accent
                        scale: press.pressed ? Metrics.pressScale : 1

                        Accessible.role: Accessible.ListItem
                        Accessible.name: (title || appId || qsTr("Window with no title")) + (minimized ? qsTr(", minimized") : "") + (urgent ? qsTr(", needs you") : "")
                        Accessible.selected: isCurrent
                        Accessible.onPressAction: root.windows.pick(index)

                        Behavior on color {
                            Tint {}
                        }
                        Behavior on scale {
                            SnapSpring {
                                epsilon: 0.002
                            }
                        }

                        Image {
                            id: picture

                            // The picture keeps the shape of the window, so it can leave space on two sides.
                            readonly property real sideSpace: paintedWidth > 0 ? (width - paintedWidth) / 2 : 0
                            readonly property real endSpace: paintedHeight > 0 ? (height - paintedHeight) / 2 : 0

                            anchors.fill: parent
                            anchors.margins: Metrics.space8
                            source: cell.picture
                            fillMode: Image.PreserveAspectFit
                            mipmap: true
                            cache: false
                            opacity: cell.minimized ? 0.35 : 1
                        }

                        // The icon stands over the edge of the picture, so that a dark icon shows on a dark window. It
                        // stays bright when the window is minimized.
                        Image {
                            anchors.left: picture.left
                            anchors.bottom: picture.bottom
                            anchors.leftMargin: picture.sideSpace - Metrics.space4
                            anchors.bottomMargin: picture.endSpace - Metrics.space4
                            width: 32
                            height: 32
                            sourceSize: Qt.size(width * Screen.devicePixelRatio, height * Screen.devicePixelRatio)
                            source: cell.icon
                            cache: false
                        }

                        Badge {
                            anchors.right: picture.right
                            anchors.top: picture.top
                            anchors.rightMargin: picture.sideSpace - Metrics.space4
                            anchors.topMargin: picture.endSpace - Metrics.space4
                            shown: cell.urgent
                        }

                        HoverHandler {
                            id: pointer
                        }

                        TapHandler {
                            id: press

                            onTapped: root.windows.pick(cell.index)
                        }
                    }
                }
            }
        }

        // A title that is too long ends with three dots.
        Text {
            width: parent.width
            horizontalAlignment: Text.AlignHCenter
            text: root.windows.currentTitle
            textFormat: Text.PlainText
            elide: Text.ElideRight
            maximumLineCount: 1
            color: Theme.text
            font.family: Metrics.fontUi
            font.pixelSize: Metrics.textHeading
            font.weight: Metrics.weightStrong
        }
    }
}
