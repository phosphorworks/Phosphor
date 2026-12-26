// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import Phosphor.Design

// The windows of the large workspace in no zone, each as a card: the app, and the title below it. An arrow shows at
// each side that has more cards. The compositor gives the places and handles the pointer.
Item {
    id: root

    required property QtObject overview
    // For a card that is gone, until its item goes too.
    readonly property var _noCard: ({
            "title": "",
            "spokenTitle": "",
            "app": "",
            "icon": "",
            "selected": false,
            "hovered": false,
            "urgent": false
        })
    readonly property var _noArrow: ({
            "place": Qt.rect(0, 0, 0, 0),
            "shown": false,
            "hovered": false,
            "asking": []
        })

    // The row is larger than the cards, so the focus ring of a card at its edge shows too.
    Item {
        x: root.overview.cardRow.x - Metrics.focusOffset
        y: root.overview.cardRow.y - Metrics.focusOffset
        width: root.overview.cardRow.width + 2 * Metrics.focusOffset
        height: root.overview.cardRow.height + 2 * Metrics.focusOffset
        clip: root.overview.cardArrows.length > 0

        Accessible.role: Accessible.List
        Accessible.name: qsTr("Windows in no zone")
        Accessible.ignored: root.overview.cards.length === 0

        Repeater {
            model: root.overview.cards.length

            Rectangle {
                id: card

                required property int index
                readonly property var window: root.overview.cards[index] ?? root._noCard

                x: Metrics.focusOffset + index * root.overview.cardPitch - root.overview.cardOffset
                y: Metrics.focusOffset
                width: root.overview.cardWidth
                height: root.overview.cardRow.height
                radius: Metrics.radiusControl
                color: window.selected ? Theme.card : Theme.surface
                border.width: window.selected ? Metrics.focusWidth : Metrics.lineWidth
                border.color: window.selected ? Theme.accent : Theme.line

                Accessible.role: Accessible.ListItem
                Accessible.name: window.spokenTitle
                Accessible.description: !window.urgent ? window.app : window.app === "" ? qsTr("Needs attention") : qsTr("%1, needs attention").arg(window.app)
                Accessible.selectable: true
                Accessible.selected: window.selected
                Accessible.onPressAction: root.overview.openCard(index)

                Rectangle {
                    anchors.fill: parent
                    radius: parent.radius
                    color: card.window.hovered ? Theme.hover : "transparent"

                    Behavior on color {
                        Tint {}
                    }
                }

                FocusRing {
                    visible: root.overview.cursor && card.window.selected
                }

                Image {
                    id: icon

                    x: Metrics.space10
                    anchors.verticalCenter: parent.verticalCenter
                    width: Metrics.iconSize
                    height: Metrics.iconSize
                    sourceSize: Qt.size(width * Screen.devicePixelRatio, height * Screen.devicePixelRatio)
                    source: card.window.icon
                }

                Column {
                    anchors.left: icon.right
                    anchors.leftMargin: Metrics.space8
                    anchors.right: parent.right
                    anchors.rightMargin: Metrics.space10 + (badge.visible ? badge.width + Metrics.space8 : 0)
                    anchors.verticalCenter: parent.verticalCenter
                    spacing: Metrics.lineWidth

                    Text {
                        width: parent.width
                        visible: text !== ""
                        text: card.window.app
                        textFormat: Text.PlainText
                        elide: Text.ElideRight
                        color: Theme.text
                        font.family: Metrics.fontUi
                        font.pixelSize: Metrics.textCaption
                        font.weight: Metrics.weightBody
                    }

                    Text {
                        width: parent.width
                        visible: text !== ""
                        text: card.window.title
                        textFormat: Text.PlainText
                        elide: Text.ElideRight
                        color: Theme.muted
                        font.family: Metrics.fontUi
                        font.pixelSize: Metrics.textCaption
                        font.weight: Metrics.weightBody
                    }
                }

                Badge {
                    id: badge

                    anchors.right: parent.right
                    anchors.rightMargin: Metrics.space10
                    anchors.verticalCenter: parent.verticalCenter
                    visible: card.window.urgent
                }
            }
        }
    }

    Repeater {
        model: 2

        Rectangle {
            id: arrow

            required property int index
            readonly property bool isBefore: index === 0
            readonly property var entry: root.overview.cardArrows[index] ?? root._noArrow

            x: entry.place.x
            y: entry.place.y
            width: entry.place.width
            height: entry.place.height
            visible: entry.shown
            radius: Metrics.radiusControl - 2
            color: entry.hovered ? Theme.hover : "transparent"

            Accessible.role: Accessible.Button
            Accessible.ignored: !entry.shown
            Accessible.name: {
                const name = isBefore ? qsTr("Previous windows") : qsTr("Next windows");
                if (entry.asking.length === 0)
                    return name;
                // The titles come last, because they can have a "%1" of their own.
                return (entry.asking.length > 1 ? qsTr("%1, %2 need attention") : qsTr("%1, %2 needs attention")).arg(name).arg(entry.asking.join(", "));
            }
            Accessible.onPressAction: root.overview.stepCards(isBefore ? -1 : 1)

            Behavior on color {
                Tint {}
            }

            Icon {
                anchors.centerIn: parent
                name: arrow.isBefore ? "chevronLeft" : "chevronRight"
                size: Metrics.iconSmall
                color: arrow.entry.hovered ? Theme.text : Theme.muted
            }

            // At the corner, as on an app in the dock.
            Badge {
                anchors.right: parent.right
                anchors.top: parent.top
                anchors.margins: Metrics.space2
                visible: arrow.entry.asking.length > 0
            }
        }
    }
}
