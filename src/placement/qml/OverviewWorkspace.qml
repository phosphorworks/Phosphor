// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import Phosphor.Design

// A small workspace: a picture of its windows, and its name or its number.
Rectangle {
    id: root

    required property var workspace // { name, urgent, windows, looseIcons }
    required property int number
    property bool selected: false
    property bool hovered: false
    // The dragged window goes to this workspace.
    property bool isTarget: false
    property string dragged // its title
    property bool renamed: false

    signal picked
    // For a window that is gone, until its icon goes too.
    readonly property var _noWindow: ({
            "x": 0,
            "y": 0,
            "w": 0,
            "h": 0,
            "appIcon": ""
        })

    radius: Metrics.radiusCard
    color: selected ? Theme.selected : hovered ? Theme.hover : Theme.card
    border.width: isTarget ? Metrics.focusWidth : 0
    border.color: Theme.target

    Accessible.role: Accessible.ListItem
    Accessible.description: workspace.urgent ? qsTr("A window needs attention") : ""
    Accessible.selectable: true
    Accessible.selected: selected
    Accessible.onPressAction: picked()

    Behavior on color {
        Tint {}
    }

    LayoutPreview {
        id: picture

        x: Metrics.space6
        y: Metrics.space6
        width: parent.width - 2 * Metrics.space6
        height: parent.height - 2 * Metrics.space6 - Metrics.space4 - (root.renamed ? Metrics.controlHeight : Metrics.lineCaption)
        windows: root.workspace.windows
        Accessible.ignored: true

        // LayoutPreview shows no icon in a low window, such as one of five in a stack. This icon fits there.
        Repeater {
            model: root.workspace.windows.length

            Image {
                required property int index
                readonly property var modelData: root.workspace.windows[index] ?? root._noWindow
                readonly property real size: Math.floor(Math.min(Metrics.iconSmall, modelData.w * picture.width - Metrics.space8, modelData.h * picture.height - Metrics.space6))
                // A window that is on top of this one can hide its middle.
                readonly property bool covered: root.workspace.windows.slice(index + 1).some(top => Math.abs(top.x + top.w / 2 - modelData.x - modelData.w / 2) < top.w / 2 && Math.abs(top.y + top.h / 2 - modelData.y - modelData.h / 2) < top.h / 2)

                x: Math.round((modelData.x + modelData.w / 2) * picture.width - width / 2)
                y: Math.round((modelData.y + modelData.h / 2) * picture.height - height / 2)
                width: Math.max(0, size)
                height: width
                visible: size >= 8 && !covered && !dragCard.visible
                sourceSize: Qt.size(Metrics.iconSmall * Screen.devicePixelRatio, Metrics.iconSmall * Screen.devicePixelRatio)
                source: modelData.appIcon
                mipmap: true
            }
        }
    }

    // The windows in no zone, when no window has a place. The number takes the place of one icon.
    Row {
        id: loose

        readonly property list<string> icons: root.workspace.looseIcons
        readonly property int places: _fitting(spacing)
        readonly property int shown: icons.length > places ? Math.max(0, places - 1) : icons.length

        function _fitting(gap: int): int {
            return Math.floor((picture.width + gap) / (Metrics.iconLarge + gap));
        }

        objectName: "looseIcons"
        anchors.centerIn: picture
        spacing: icons.length > _fitting(Metrics.space12) ? Metrics.space8 : Metrics.space12
        visible: icons.length > 0 && !dragCard.visible

        Repeater {
            model: loose.shown

            Image {
                required property int index

                objectName: "looseIcon"
                width: Metrics.iconLarge
                height: Metrics.iconLarge
                sourceSize: Qt.size(Metrics.iconLarge * Screen.devicePixelRatio, Metrics.iconLarge * Screen.devicePixelRatio)
                source: loose.icons[index] ?? ""
                mipmap: true
            }
        }

        Text {
            objectName: "moreIcons"
            width: Metrics.iconLarge
            height: Metrics.iconLarge
            visible: loose.icons.length > loose.shown
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
            text: "+" + (loose.icons.length - loose.shown)
            textFormat: Text.PlainText
            color: Theme.muted
            font.family: Metrics.fontUi
            font.pixelSize: Metrics.textLabel
            font.weight: Metrics.weightBody
        }
    }

    Text {
        x: Metrics.space6
        y: parent.height - Metrics.space6 - height
        width: parent.width - 2 * Metrics.space6
        height: Metrics.lineCaption
        visible: !root.renamed
        horizontalAlignment: Text.AlignHCenter
        verticalAlignment: Text.AlignVCenter
        text: root.workspace.name || root.number
        textFormat: Text.PlainText
        elide: Text.ElideRight
        color: root.selected ? Theme.text : Theme.muted
        font.family: Metrics.fontUi
        font.pixelSize: Metrics.textCaption
        font.weight: root.selected ? Metrics.weightStrong : Metrics.weightBody
    }

    Loader {
        id: dragCard

        anchors.centerIn: picture
        active: root.isTarget && root.dragged !== ""
        visible: active
        sourceComponent: OverviewDragCard {
            title: root.dragged
            maximumWidth: picture.width
        }
    }

    // The large workspace shows its windows, so its small picture has no dot.
    Badge {
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.margins: Metrics.space4
        visible: root.workspace.urgent && !root.selected
    }
}
