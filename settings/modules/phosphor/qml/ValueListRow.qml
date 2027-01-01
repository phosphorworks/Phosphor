// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick

// A setting with a list of `options`, each { value, text }. A value that is none of them shows as it is.
PageRow {
    id: root

    required property var options
    required property var value

    signal edited(value: var)

    ValueList {
        objectName: root.anchor + "Control"
        options: root.options
        value: root.value
        Accessible.name: root.accessibleName
        onPicked: picked => root.edited(picked)
    }
}
