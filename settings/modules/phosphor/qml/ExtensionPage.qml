// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick

// The place of a tab on a page of another module. It does for the rows of the tab what the page does for its own rows:
// it tells the page where a search finds them, with the name of this module in front.
QtObject {
    id: root

    required property Item tab
    // The rows that came before the tab was on its page
    property var _waiting: []

    // The SettingsFlickable, which the page gives no type
    function _page(): var {
        for (let item = tab.parent; item; item = item.parent) {
            if (typeof item.registerSearchAnchor === "function")
                return item;
        }
        return null;
    }

    function _register(anchor: string, item: Item): void {
        root._page()?.registerSearchAnchor("phosphor:" + anchor, item);
    }

    function registerSearchAnchor(anchor: string, item: Item): void {
        // A tab is complete before it is on its page.
        if (_page()) {
            _register(anchor, item);
            return;
        }
        _waiting.push([anchor, item]);
        Qt.callLater(_registerWaiting);
    }

    function _registerWaiting(): void {
        _waiting.splice(0).forEach(([anchor, item]) => _register(anchor, item));
    }

    function unregisterSearchAnchor(anchor: string, item: Item): void {
        root._page()?.unregisterSearchAnchor("phosphor:" + anchor, item);
    }

    // The page does not jump when a row goes away.
    function holdContentHeight(): void {
        root._page()?.holdContentHeight();
    }
}
