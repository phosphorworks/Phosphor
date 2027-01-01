// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import Phosphor.Design
import Phosphor.Settings
import org.phosphor.compositor.controlmodule

// The variables that each program of the session gets.
Column {
    id: root

    required property SettingsFlickable page
    required property QtObject startup

    spacing: Metrics.gapSection

    SettingSection {
        id: variables

        width: parent.width
        text: PhosphorI18n.i18n("Variables")
        Component.onCompleted: root.page.registerSearchAnchor("sessionEnvironment", variables)

        PairList {
            objectName: "sessionVariables"
            width: parent.width
            pairs: root.startup.environment
            addText: PhosphorI18n.i18n("Add variable")
            problem: name => root.startup.isVariableName(name) ? "" : PhosphorI18n.i18n("Enter a valid POSIX variable name that is not reserved.")
            onEdited: pairs => {
                root.page.holdContentHeight();
                root.startup.setEnvironment(pairs);
            }
        }
    }
}
