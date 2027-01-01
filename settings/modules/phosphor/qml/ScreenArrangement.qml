// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Templates as T
import Phosphor.Design
import org.phosphor.compositor.controlmodule

// The screens in their real places. A click selects a screen, and the user drags it to another place, where its edges
// snap to the other screens. A mirror has the place of its source, and a screen that is off has none, so both are not
// here.
Rectangle {
    id: root

    required property var screens
    required property string current
    readonly property var _placed: screens.filter(screen => screen.enabled && screen.mirrorOf === "" && screen.width > 0 && screen.height > 0)
    // The map keeps its size while the user holds a screen.
    property string _held: ""
    readonly property string _names: _placed.map(screen => screen.name).join("\n")
    property rect _bounds: Qt.rect(0, 0, 1, 1)
    readonly property bool _hasRows: _placed.some(one => _placed.some(other => one.y + one.height <= other.y))
    readonly property real _mapScale: Math.min(map.width / _bounds.width, map.height / _bounds.height)
    readonly property real _left: (map.width - _bounds.width * _mapScale) / 2 - _bounds.x * _mapScale
    readonly property real _top: (map.height - _bounds.height * _mapScale) / 2 - _bounds.y * _mapScale

    signal picked(name: string)
    signal moved(name: string, x: int, y: int)

    function _fit(): void {
        if (_held !== "" || _placed.length === 0)
            return;
        const left = Math.min(..._placed.map(screen => screen.x));
        const top = Math.min(..._placed.map(screen => screen.y));
        const right = Math.max(..._placed.map(screen => screen.x + screen.width));
        const bottom = Math.max(..._placed.map(screen => screen.y + screen.height));
        _bounds = Qt.rect(left, top, Math.max(1, right - left), Math.max(1, bottom - top));
    }

    // The place for a screen that the user holds at `rawX` and `rawY`
    function _snapped(name: string, rawX: real, rawY: real, width: real, height: real): point {
        const nearest = (raw, places) => {
            const best = places.reduce((best, place) => Math.abs(raw - place) < Math.abs(raw - best) ? place : best, Infinity);
            return Math.round(Math.abs(raw - best) <= 48 ? best : raw);
        };
        const columns = [];
        const rows = [];
        for (const screen of _placed) {
            if (screen.name !== name) {
                columns.push(screen.x, screen.x + screen.width, screen.x - width, screen.x + screen.width - width);
                rows.push(screen.y, screen.y + screen.height, screen.y - height, screen.y + screen.height - height);
            }
        }
        return Qt.point(nearest(rawX, columns), nearest(rawY, rows));
    }

    implicitHeight: _hasRows ? 280 : 184
    radius: Metrics.radiusCard
    color: Theme.card
    on_PlacedChanged: _fit()
    on_HeldChanged: _fit()
    // A tile can now be for another screen.
    on_NamesChanged: _held = ""
    Component.onCompleted: _fit()

    Accessible.role: Accessible.List
    Accessible.name: PhosphorI18n.i18n("Screen arrangement")

    Item {
        id: map

        anchors.fill: parent
        anchors.margins: Metrics.space16

        Repeater {
            model: RowPlaces {
                rows: root._placed.length
            }

            T.AbstractButton {
                id: tile

                required property int index
                readonly property var screen: root._placed[index] ?? ({})
                readonly property string name: screen.name ?? ""
                readonly property bool on: name !== "" && name === root.current
                readonly property bool small: width < 90 || height < 60
                readonly property bool held: name !== "" && root._held === name
                property point preview: Qt.point(0, 0)

                Keys.forwardTo: HeldKeys
                objectName: "screenTile:" + name
                x: root._left + (held ? preview.x : screen.x ?? 0) * root._mapScale + Metrics.space2
                y: root._top + (held ? preview.y : screen.y ?? 0) * root._mapScale + Metrics.space2
                z: held ? 1 : 0
                width: (screen.width ?? 0) * root._mapScale - 2 * Metrics.space2
                height: (screen.height ?? 0) * root._mapScale - 2 * Metrics.space2
                hoverEnabled: true
                checked: on
                onClicked: root.picked(name)

                Accessible.role: Accessible.RadioButton
                Accessible.name: name
                Accessible.description: on ? PhosphorI18n.i18n("Selected") : ""

                background: Rectangle {
                    radius: Metrics.radiusControl
                    color: tile.on || tile.held ? Theme.tint(Theme.accent, 0.16) : tile.enabled && tile.hovered ? Theme.track : Theme.field
                    border.width: tile.on ? Metrics.focusWidth : Metrics.lineWidth
                    border.color: tile.on ? Theme.accent : Theme.line

                    Behavior on color {
                        Tint {}
                    }

                    FocusRing {
                        target: tile
                        around: parent.radius
                    }
                }

                contentItem: Item {
                    Text {
                        x: Metrics.space8
                        anchors.bottom: parent.bottom
                        anchors.bottomMargin: Metrics.space6
                        width: parent.width - 2 * Metrics.space8 - (caption.visible ? caption.width + Metrics.space8 : 0)
                        elide: Text.ElideRight
                        text: tile.name
                        textFormat: Text.PlainText
                        color: tile.on ? Theme.text : Theme.muted
                        font.family: Metrics.fontMono
                        font.pixelSize: Metrics.textCaption
                        font.weight: Metrics.weightBody
                    }

                    Text {
                        id: caption

                        anchors.right: parent.right
                        anchors.rightMargin: Metrics.space8
                        anchors.bottom: parent.bottom
                        anchors.bottomMargin: Metrics.space6
                        visible: !tile.small
                        text: PhosphorI18n.i18nc("the lines and the refresh rate of a screen", "%1p, %2 Hz", tile.screen.pixelHeight ?? 0, Math.round((tile.screen.refreshMilliHz ?? 0) / 1000))
                        textFormat: Text.PlainText
                        color: Theme.muted
                        font.family: Metrics.fontUi
                        font.pixelSize: Metrics.textCaption
                        font.weight: Metrics.weightBody
                    }
                }

                MouseArea {
                    property point _start
                    property string _name: ""
                    property bool _isDrag: false

                    function _end(): void {
                        const place = tile.preview;
                        const wasDrag = _isDrag && tile.held;
                        _isDrag = false;
                        root._held = "";
                        if (wasDrag && (place.x !== tile.screen.x || place.y !== tile.screen.y))
                            root.moved(tile.name, place.x, place.y);
                    }

                    anchors.fill: parent
                    preventStealing: true
                    cursorShape: root._placed.length < 2 ? Qt.ArrowCursor : tile.held ? Qt.ClosedHandCursor : Qt.OpenHandCursor
                    onPressed: mouse => {
                        _start = mapToItem(map, mouse.x, mouse.y);
                        _name = tile.name;
                        tile.forceActiveFocus(Qt.MouseFocusReason);
                        root.picked(tile.name);
                    }
                    onPositionChanged: mouse => {
                        // One screen alone has no place to go to, and the user can hold a screen that is gone.
                        if (root._placed.length < 2 || _name !== tile.name || (_isDrag && !tile.held))
                            return;
                        const point = mapToItem(map, mouse.x, mouse.y);
                        const moved = Qt.point(point.x - _start.x, point.y - _start.y);
                        if (!_isDrag && Math.max(Math.abs(moved.x), Math.abs(moved.y)) < Application.styleHints.startDragDistance)
                            return;
                        tile.preview = root._snapped(tile.name, tile.screen.x + moved.x / root._mapScale, tile.screen.y + moved.y / root._mapScale, tile.screen.width, tile.screen.height);
                        _isDrag = true;
                        root._held = tile.name;
                    }
                    onReleased: _end()
                    onCanceled: {
                        _isDrag = false;
                        root._held = "";
                    }
                }
            }
        }
    }
}
