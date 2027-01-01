// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import Phosphor.Style as Style

PageRow {
    id: root

    required property bool value

    signal edited(value: bool)

    Style.Switch {
        objectName: root.anchor + "Control"
        checked: root.value
        Accessible.name: root.accessibleName
        onToggled: {
            root.edited(checked);
            checked = Qt.binding(() => root.value);
        }
    }
}
