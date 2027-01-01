// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import Phosphor.Design

// `options` has the values of the setting and their texts. A value that is none of them leaves each option off.
PageRow {
    id: root

    required property var options
    required property var value

    signal edited(value: var)

    Segmented {
        objectName: root.anchor + "Control"
        label: root.accessibleName
        options: root.options
        value: root.value
        onPicked: picked => {
            root.edited(picked);
            value = Qt.binding(() => root.value);
        }
    }
}
