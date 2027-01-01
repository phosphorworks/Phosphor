// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick

// The model of a Repeater with `rows` rows, which read their entry with `index`. More or fewer rows change only the end
// of the list, so the other rows stay, with the focus and what the user holds. A Repeater makes each row again when its
// model is a number that changes.
ListModel {
    id: root

    required property int rows

    function _follow(): void {
        while (count < rows)
            append({});
        if (count > rows)
            remove(rows, count - rows);
    }

    onRowsChanged: _follow()
    Component.onCompleted: _follow()
}
