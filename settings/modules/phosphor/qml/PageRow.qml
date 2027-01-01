// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import Phosphor.Design

// A row for the setting at the search anchor `anchor` of `page`. The controls of the rows show `value` and send
// `edited`. They never change `value`, so a value that a control cannot show exactly stays in the file as it is.
SettingRow {
    id: root

    // The SettingsFlickable of the page, or the ExtensionPage of a tab on a page of another module
    required property var page
    required property string anchor
    // The search finds the row. It does not when the row is hidden.
    property bool searchable: true

    function _syncAnchor(): void {
        if (searchable)
            page.registerSearchAnchor(anchor, root);
        else
            page.unregisterSearchAnchor(anchor, root);
    }

    objectName: anchor + "Row"
    onSearchableChanged: _syncAnchor()
    Component.onCompleted: _syncAnchor()
}
