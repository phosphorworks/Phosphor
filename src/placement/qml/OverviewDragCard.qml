// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import Phosphor.Design

// The window that the user drags, at the zone or the workspace that gets it.
Rectangle {
    id: root

    required property string title
    // The window becomes a tab.
    property bool asTab: false
    property real maximumWidth: 200

    width: Math.min(maximumWidth, row.implicitWidth + 2 * Metrics.gapLoose)
    height: row.implicitHeight + 2 * Metrics.gap
    radius: Metrics.radiusControl
    color: Theme.surface
    border.width: Metrics.lineWidth
    border.color: asTab ? Theme.accent : Theme.target

    Row {
        id: row

        anchors.centerIn: parent
        spacing: Metrics.space6

        Icon {
            anchors.verticalCenter: parent.verticalCenter
            name: root.asTab ? "tabs" : "window"
            size: Metrics.iconSmall
            color: root.asTab ? Theme.accent : Theme.target
        }

        Text {
            anchors.verticalCenter: parent.verticalCenter
            width: Math.min(implicitWidth, root.maximumWidth - 2 * Metrics.gapLoose - Metrics.iconSmall - Metrics.space6)
            text: root.asTab ? qsTr("Tab %1").arg(root.title) : root.title
            textFormat: Text.PlainText
            elide: Text.ElideRight
            color: Theme.text
            font.family: Metrics.fontUi
            font.pixelSize: Metrics.textCaption
            font.weight: Metrics.weightStrong
        }
    }
}
