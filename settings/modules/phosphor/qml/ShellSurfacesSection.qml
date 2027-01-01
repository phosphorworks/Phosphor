// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import Phosphor.Design
import Phosphor.Style as Style
import org.phosphor.compositor.controlmodule

// The rules for the surfaces of the shell on the page Rules, for example the panel of a different program
SettingSection {
    id: root

    required property QtObject domain
    readonly property var _names: domain?.names ?? []
    readonly property var _rules: domain?.rules ?? []
    // The ExtensionFrame hides a section that has nothing to show.
    readonly property bool sectionShown: _names.length > 0

    // Makes `places` the same as the names. A row goes with its name, so it stays open when another one goes away.
    function _follow(): void {
        for (let i = 0; i < _names.length; ++i) {
            let from = i;
            while (from < places.count && places.get(from).name !== _names[i])
                ++from;
            if (from === places.count)
                places.insert(i, {
                    "name": _names[i]
                });
            else if (from > i)
                places.remove(i, from - i);
        }
        if (places.count > _names.length)
            places.remove(_names.length, places.count - _names.length);
    }

    // The keys go to the row that is at this place now.
    function _focusRow(index: int): void {
        const row = rows.itemAt(Math.min(index, rows.count - 1)) as SurfaceRow;
        row?.removeButton.forceActiveFocus(Qt.TabFocusReason);
    }

    function _isInside(item: Item): bool {
        for (let one = item; one; one = one.parent) {
            if (one === root)
                return true;
        }
        return false;
    }

    // The section goes with its last row, so the keys go to the control before it.
    function _leave(): void {
        let item = root.nextItemInFocusChain(false);
        for (let i = 0; i < 64 && item && _isInside(item); ++i)
            item = item.nextItemInFocusChain(false);
        if (item && !_isInside(item))
            item.forceActiveFocus(Qt.TabFocusReason);
    }

    text: PhosphorI18n.i18n("Shell surfaces")
    source: "Phosphor"
    on_NamesChanged: _follow()
    Component.onCompleted: {
        _follow();
        place.registerSearchAnchor("shellSurfaceRules", root);
    }

    ExtensionPage {
        id: place

        tab: root
    }

    ListModel {
        id: places
    }

    component FlagRow: SettingRow {
        id: flag

        required property string surface
        required property bool value

        signal edited(value: bool)

        accessibleName: PhosphorI18n.i18nc("a setting and the surface it is for", "%1, %2", text, surface)

        Style.Switch {
            objectName: flag.objectName + "Control"
            checked: flag.value
            Accessible.name: flag.accessibleName
            onToggled: {
                flag.edited(checked);
                checked = Qt.binding(() => flag.value);
            }
        }
    }

    component SurfaceRow: ExpandRow {
        id: row

        required property int index
        required property string name
        readonly property alias removeButton: removeButton

        objectName: "shellSurface" + index
        text: name

        trailing: IconButton {
            id: removeButton

            objectName: "shellSurfaceRemove" + row.index
            iconName: "close"
            text: PhosphorI18n.i18n("Remove %1", row.name)
            onClicked: {
                const index = row.index;
                const hadFocus = activeFocus;
                place.holdContentHeight();
                if (hadFocus && rows.count === 1)
                    root._leave();
                root.domain.removeAt(index);
                if (hadFocus)
                    Qt.callLater(root._focusRow, index);
            }
        }

        FlagRow {
            objectName: "shellSurfaceBackdrop" + row.index
            text: PhosphorI18n.i18n("Behind overview")
            surface: row.name
            value: root._rules[row.index]?.overviewBackdrop ?? false
            onEdited: on => root.domain.setOverviewBackdrop(row.index, on)
        }

        FlagRow {
            objectName: "shellSurfaceHide" + row.index
            text: PhosphorI18n.i18n("Hidden in overview")
            surface: row.name
            value: root._rules[row.index]?.hideInOverview ?? false
            onEdited: on => root.domain.setHideInOverview(row.index, on)
        }
    }

    SettingGroup {
        width: parent.width

        Repeater {
            id: rows

            model: places
            delegate: SurfaceRow {}
        }
    }
}
