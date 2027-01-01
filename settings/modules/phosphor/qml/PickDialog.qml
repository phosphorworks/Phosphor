// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Templates as T
import Phosphor.Design
import Phosphor.Style as Style
import org.phosphor.compositor.controlmodule

// A dialog with a list that is too long for the page. `entries` has each { value, text }, and with `isMultiple` also
// { group, single }: the heading of the entry, and whether only one entry of the group can be on. The user types to
// filter the list. The arrow keys move in it, and Return selects. With one answer, the answer is always a row that
// shows. A name that is too long for its row shows in full as a tooltip, for the pointer and for the arrow keys.
T.Popup {
    id: root

    property string title
    property string acceptText
    property bool isMultiple: false
    property var entries: []
    // The values that are on
    property var chosen: []
    readonly property var _shown: {
        const words = search.text.toLowerCase().split(" ").filter(word => word !== "");
        return entries.filter(entry => {
            const text = (entry.text + " " + entry.value).toLowerCase();
            return words.every(word => text.includes(word));
        });
    }

    signal picked(values: var)

    function show(newEntries: var, newChosen: var): void {
        entries = newEntries;
        chosen = newChosen;
        search.clear();
        list.byPointer = false;
        open();
        const first = _shown.findIndex(entry => chosen.includes(entry.value));
        list.currentIndex = Math.max(0, first);
        list.positionViewAtIndex(list.currentIndex, ListView.Center);
    }

    function _select(entry: var): void {
        if (!isMultiple) {
            chosen = [entry.value];
            return;
        }
        if (chosen.includes(entry.value)) {
            chosen = chosen.filter(value => value !== entry.value);
            return;
        }
        const others = entry.single ? entries.filter(other => other.group === entry.group).map(other => other.value) : [];
        chosen = chosen.filter(value => !others.includes(value)).concat([entry.value]);
    }

    function _move(step: int): void {
        list.byPointer = false;
        list.currentIndex = Math.max(0, Math.min(list.count - 1, list.currentIndex + step));
        const entry = _shown[list.currentIndex];
        if (!isMultiple && entry)
            _select(entry);
    }

    function _accept(): void {
        if (!card.acceptEnabled)
            return;
        picked(chosen);
        close();
    }

    modal: true
    dim: true
    focus: true
    padding: 0
    closePolicy: T.Popup.CloseOnEscape
    parent: T.Overlay.overlay
    anchors.centerIn: T.Overlay.overlay
    width: Math.min(460, (parent?.width ?? 460) - 2 * Metrics.pageMargin)
    height: card.implicitHeight
    onOpened: search.forceActiveFocus(Qt.TabFocusReason)

    background: Item {}

    T.Overlay.modal: Rectangle {
        color: Theme.shade
    }

    contentItem: DialogCard {
        id: card

        objectName: root.objectName + "Card"
        title: root.title
        acceptText: root.acceptText
        rejectText: PhosphorI18n.i18n("Cancel")
        acceptEnabled: root.isMultiple || root.chosen.length > 0
        onAccepted: root._accept()
        onRejected: root.close()

        SearchField {
            id: search

            function _take(event: var): void {
                event.accepted = true;
                const entry = root._shown[list.currentIndex];
                if (event.isAutoRepeat || !entry)
                    return;
                root._select(entry);
                if (!root.isMultiple)
                    root._accept();
            }

            objectName: root.objectName + "Search"
            width: parent.width
            Accessible.description: {
                const entry = root._shown[list.currentIndex];
                if (!entry)
                    return "";
                return root.chosen.includes(entry.value) ? PhosphorI18n.i18nc("an entry of a list that is on", "%1, selected", entry.text) : entry.text;
            }
            Keys.onUpPressed: root._move(-1)
            Keys.onDownPressed: root._move(1)
            Keys.onReturnPressed: event => _take(event)
            Keys.onEnterPressed: event => _take(event)
        }

        Rectangle {
            width: parent.width
            height: list.height + 2 * Metrics.space6
            radius: Metrics.radiusCard
            color: Theme.card

            Text {
                anchors.centerIn: parent
                visible: root._shown.length === 0
                text: PhosphorI18n.i18n("No match")
                textFormat: Text.PlainText
                color: Theme.muted
                font.family: Metrics.fontUi
                font.pixelSize: Metrics.textBody
                font.weight: Metrics.weightBody
            }

            ListView {
                id: list

                // The tooltip follows what moved last: the pointer or the arrow keys.
                property bool byPointer: false
                property ListRow hoveredRow: null
                readonly property ListRow tipRow: byPointer && hoveredRow ? hoveredRow : search.activeFocus ? currentItem?.row ?? null : null

                objectName: root.objectName + "List"
                x: Metrics.space6
                y: Metrics.space6
                width: parent.width - 2 * Metrics.space6
                // The height does not change while the user types.
                height: Math.max(Metrics.listRowHeight, Math.min(8 * Metrics.listRowHeight, (root.parent?.height ?? 600) - 260))
                clip: true
                boundsBehavior: Flickable.StopAtBounds
                model: root._shown
                onModelChanged: {
                    currentIndex = 0;
                    if (!root.isMultiple && !root._shown.some(entry => root.chosen.includes(entry.value)))
                        root.chosen = [];
                }
                keyNavigationEnabled: false
                highlightMoveDuration: 0
                Accessible.role: Accessible.List
                Accessible.name: root.title
                T.ScrollBar.vertical: Style.ScrollBar {}

                HoverHandler {
                    readonly property point place: point.scenePosition

                    onPlaceChanged: list.byPointer = true
                }

                TextMetrics {
                    id: tipName

                    font: list.tipRow?.font ?? Qt.application.font
                    text: list.tipRow?.text ?? ""
                }

                Style.ToolTip {
                    // The row keeps the place of its check.
                    readonly property bool isCut: list.tipRow !== null && tipName.advanceWidth > list.tipRow.width - 2 * Metrics.space10 - Metrics.space8 - Metrics.iconSize
                    readonly property real rowY: list.tipRow ? list.tipRow.parent.y + list.tipRow.y - list.contentY : 0

                    objectName: root.objectName + "Tip"
                    parent: list.tipRow ?? list
                    // A row that is scrolled out of the list has no tooltip.
                    visible: root.opened && isCut && rowY > -Metrics.listRowHeight && rowY < list.height
                    text: tipName.text
                    // Escape closes the dialog.
                    closePolicy: T.Popup.NoAutoClose
                    // The text is the one of the next row at once, so it does not fade out.
                    exit: null
                }

                delegate: Column {
                    id: entry

                    required property int index
                    required property var modelData
                    readonly property string heading: modelData.group ?? ""
                    readonly property alias row: entryRow

                    width: ListView.view.width

                    Text {
                        width: parent.width
                        visible: entry.heading !== "" && entry.heading !== root._shown[entry.index - 1]?.group
                        leftPadding: Metrics.space10
                        rightPadding: Metrics.space10
                        topPadding: Metrics.space8
                        bottomPadding: Metrics.space4
                        text: entry.heading
                        textFormat: Text.PlainText
                        wrapMode: Text.Wrap
                        color: Theme.muted
                        font.family: Metrics.fontUi
                        font.pixelSize: Metrics.textLabel
                        font.weight: Metrics.weightBody
                        Accessible.role: Accessible.Heading
                        Accessible.name: text
                    }

                    ListRow {
                        id: entryRow

                        objectName: "pickRow_" + entry.modelData.value
                        text: entry.modelData.text
                        selected: root.chosen.includes(entry.modelData.value)
                        highlighted: search.activeFocus && entry.ListView.isCurrentItem
                        tabStop: false
                        onHoveredChanged: {
                            if (hovered)
                                list.hoveredRow = this;
                            else if (list.hoveredRow === this)
                                list.hoveredRow = null;
                        }
                        onClicked: {
                            list.currentIndex = entry.index;
                            root._select(entry.modelData);
                        }
                    }
                }
            }
        }
    }
}
