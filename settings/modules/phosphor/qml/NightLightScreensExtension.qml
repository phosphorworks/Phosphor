// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import Phosphor.Design
import Phosphor.Style as Style
import org.phosphor.compositor.controlmodule

ExpandRow {
    id: root

    required property QtObject domain
    property bool sectionShown: root.domain !== null && Boolean(root.domain.hasScreens)

    objectName: "nightLightScreensRow"
    text: PhosphorI18n.i18n("Screens")
    expanded: true

    Repeater {
        id: screensRepeater

        model: root.domain ? root.domain.screenNames : []

        SettingRow {
            id: screenRow

            required property string modelData

            objectName: "nightLightScreenRow:" + screenRow.modelData
            text: screenRow.modelData

            Style.Switch {
                id: screenSwitch

                objectName: "nightLightScreenSwitch:" + screenRow.modelData
                Accessible.name: PhosphorI18n.i18n("Night light for %1", screenRow.modelData)
                onToggled: {
                    if (root.domain)
                        root.domain.setScreenNightLight(screenRow.modelData, screenSwitch.checked);
                }

                Binding {
                    target: screenSwitch
                    property: "checked"
                    value: root.domain && root.domain.nightLightByScreen[screenRow.modelData] !== undefined ? Boolean(root.domain.nightLightByScreen[screenRow.modelData]) : true
                    restoreMode: Binding.RestoreNone
                }
            }
        }
    }
}
