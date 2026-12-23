// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import Phosphor.Design

// The text of the overview: the chips, the names below the cards and the scroll bar of a long row.
// The compositor draws the cards, and it gives the place of each part. This item takes no input.
Item {
    id: root

    required property QtObject overview

    opacity: overview.progress

    Repeater {
        model: root.overview.chips

        Item {
            id: place

            required property var modelData
            // The room for the text: the chip without its icon and its margins.
            readonly property real room: width - (whole.implicitWidth - fullText.advanceWidth)

            x: modelData.x
            y: modelData.y
            width: modelData.width
            height: modelData.height

            // The compositor asks for the width of the whole text and gives a long one less.
            Chip {
                id: whole

                visible: false
                iconName: place.modelData.icon
                text: place.modelData.text
                onImplicitWidthChanged: root.overview.measureChip(text, implicitWidth)
                Component.onCompleted: root.overview.measureChip(text, implicitWidth)
            }

            TextMetrics {
                id: fullText

                font.family: Metrics.fontUi
                font.pixelSize: Metrics.textCaption
                font.weight: Metrics.weightStrong
                text: place.modelData.text
            }

            TextMetrics {
                id: shownText

                font: fullText.font
                text: place.modelData.text
                elide: Text.ElideRight
                elideWidth: Math.ceil(place.room)
            }

            Chip {
                anchors.fill: parent
                iconName: place.modelData.icon
                text: place.width < whole.implicitWidth ? shownText.elidedText : place.modelData.text
                tone: place.modelData.active ? "accent" : "neutral"
                Accessible.name: place.modelData.text
            }
        }
    }

    Repeater {
        model: root.overview.names

        Text {
            required property var modelData

            x: modelData.x
            y: modelData.y
            width: modelData.width
            height: modelData.height
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
            text: modelData.text
            textFormat: Text.PlainText
            elide: Text.ElideRight
            color: modelData.current ? Theme.text : Theme.muted
            font.family: Metrics.fontUi
            font.pixelSize: Metrics.textLabel
            font.weight: modelData.current ? Metrics.weightStrong : Metrics.weightBody
        }
    }

    // The part of the row that the screen shows.
    Rectangle {
        x: root.overview.track.x
        y: root.overview.track.y
        width: root.overview.track.width
        height: root.overview.track.height
        radius: height / 2
        visible: width > 0
        color: Theme.track

        Rectangle {
            x: parent.width * root.overview.trackStart
            width: parent.width * (root.overview.trackEnd - root.overview.trackStart)
            height: parent.height
            radius: parent.radius
            color: Theme.accent
        }
    }
}
