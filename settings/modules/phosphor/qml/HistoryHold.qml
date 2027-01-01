// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick

// While `active`, the back and forward buttons do not change the page of the window of `item`, for example because a
// file dialog is open.
QtObject {
    id: root

    required property Item item
    property bool active: false
    property QtObject _window: null

    function _release(): void {
        if (_window && typeof _window.releaseHistoryInput === "function")
            _window.releaseHistoryInput(root);
        _window = null;
    }

    onActiveChanged: {
        _release();
        const window = active ? item.Window.window : null;
        if (window && typeof window.holdHistoryInput === "function") {
            _window = window;
            window.holdHistoryInput(root);
        }
    }
    Component.onDestruction: _release()
}
