// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import Phosphor.Design
import Phosphor.Settings
import org.phosphor.control as PhosphorControl
import org.phosphor.compositor.controlmodule

SettingsFlickable {
    id: root

    required property QtObject controller
    required property PhosphorControl.ApplicationController settingsApp

    pageMargin: 0
    contentWidth: width
    naturalContentHeight: pageColumn.implicitHeight + Metrics.space16

    Column {
        id: pageColumn

        objectName: "pageColumn"
        x: root.centeredContentX
        width: root.centeredContentWidth

        SettingSection {
            text: PhosphorI18n.i18n("Window focus and pointer")

            SettingGroup {
                width: parent.width

                ChoiceRow {
                    page: root
                    anchor: "focusPolicy"
                    text: PhosphorI18n.i18n("Focus policy")
                    options: [
                        {
                            "value": "click",
                            "text": PhosphorI18n.i18n("Click")
                        },
                        {
                            "value": "follow-mouse",
                            "text": PhosphorI18n.i18n("Follow mouse")
                        },
                        {
                            "value": "sloppy",
                            "text": PhosphorI18n.i18n("Sloppy")
                        }
                    ]
                    value: root.controller.focusPolicy
                    modified: value !== "click"
                    onReset: root.controller.focusPolicy = "click"
                    onEdited: policy => root.controller.focusPolicy = policy
                }

                SwitchRow {
                    page: root
                    anchor: "raiseOnClick"
                    text: PhosphorI18n.i18n("Raise on click")
                    value: root.controller.raiseOnClick
                    modified: !value
                    onReset: root.controller.raiseOnClick = true
                    onEdited: on => root.controller.raiseOnClick = on
                }

                SwitchRow {
                    page: root
                    anchor: "raiseOnFocus"
                    text: PhosphorI18n.i18n("Raise on focus")
                    value: root.controller.raiseOnFocus
                    modified: value
                    onReset: root.controller.raiseOnFocus = false
                    onEdited: on => root.controller.raiseOnFocus = on
                }

                SwitchRow {
                    page: root
                    anchor: "warpMouseToFocus"
                    text: PhosphorI18n.i18n("Warp pointer to focused window")
                    value: root.controller.warpMouseToFocus
                    modified: value
                    onReset: root.controller.warpMouseToFocus = false
                    onEdited: on => root.controller.warpMouseToFocus = on
                }

                PageRow {
                    id: delay

                    page: root
                    anchor: "focusFollowsMouseDelayMs"
                    text: PhosphorI18n.i18n("Focus-follows-mouse delay")
                    modified: root.controller.focusFollowsMouseDelayMs !== 0
                    onReset: root.controller.focusFollowsMouseDelayMs = 0

                    NumberField {
                        objectName: "focusFollowsMouseDelayMsControl"
                        from: root.controller.minFfmDelayMs
                        to: root.controller.maxFfmDelayMs
                        stepSize: 25
                        suffix: PhosphorI18n.i18nc("unit, milliseconds", "ms")
                        number: root.controller.focusFollowsMouseDelayMs
                        Accessible.name: delay.text
                        onEdited: time => root.controller.focusFollowsMouseDelayMs = time
                    }
                }

                PageRow {
                    id: stealing

                    page: root
                    anchor: "focusStealingPrevention"
                    text: PhosphorI18n.i18n("Focus-stealing prevention")
                    modified: root.controller.focusStealingPrevention !== "low"
                    onReset: root.controller.focusStealingPrevention = "low"

                    ValueList {
                        objectName: "focusStealingPreventionControl"
                        options: [
                            {
                                "value": "none",
                                "text": PhosphorI18n.i18n("None")
                            },
                            {
                                "value": "low",
                                "text": PhosphorI18n.i18n("Low")
                            },
                            {
                                "value": "medium",
                                "text": PhosphorI18n.i18n("Medium")
                            },
                            {
                                "value": "high",
                                "text": PhosphorI18n.i18n("High")
                            },
                            {
                                "value": "extreme",
                                "text": PhosphorI18n.i18n("Extreme")
                            }
                        ]
                        value: root.controller.focusStealingPrevention
                        Accessible.name: stealing.text
                        onPicked: level => root.controller.focusStealingPrevention = level
                    }
                }
            }
        }
    }
}
