// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import Phosphor.Design

// The part in view of something that is longer than its place: the strip of a workspace, or the column of the
// workspaces. A window that wants attention and that is not in view has a red dot at its place. The dot is wider than
// the bar, and a space around it cuts the bar. Thus it also shows to a user who does not see the color.
Rectangle {
    id: root

    // { place, start, end, vertical, marks }, see OverviewModel. The marks are parts of the full length, from 0 to 1.
    required property var bar

    readonly property bool vertical: bar.vertical
    readonly property real _length: vertical ? height : width

    x: bar.place.x
    y: bar.place.y
    width: bar.place.width
    height: bar.place.height
    visible: width > 0
    radius: Math.min(width, height) / 2
    color: Theme.track

    Rectangle {
        x: root.vertical ? 0 : root.width * root.bar.start
        y: root.vertical ? root.height * root.bar.start : 0
        width: root.vertical ? root.width : root.width * (root.bar.end - root.bar.start)
        height: root.vertical ? root.height * (root.bar.end - root.bar.start) : root.height
        radius: root.radius
        color: Theme.accent
    }

    Repeater {
        model: root.bar.marks

        Rectangle {
            id: mark

            required property var modelData
            readonly property bool before: modelData.from < root.bar.start - 0.001
            readonly property real at: Math.max(0, Math.min(root._length - dot.width, root._length * (before ? modelData.from : modelData.to) - dot.width / 2)) - Metrics.space2

            // Not with `parent`, which has no value while the mark goes away.
            x: root.vertical ? (root.width - width) / 2 : at
            y: root.vertical ? at : (root.height - height) / 2
            width: dot.width + 2 * Metrics.space2
            height: width
            radius: width / 2
            color: Theme.desktop
            visible: before || modelData.to > root.bar.end + 0.001

            Accessible.role: Accessible.StaticText
            Accessible.name: qsTr("%1 needs attention").arg(modelData.title)
            Accessible.ignored: !visible

            Badge {
                id: dot

                anchors.centerIn: parent
            }
        }
    }
}
