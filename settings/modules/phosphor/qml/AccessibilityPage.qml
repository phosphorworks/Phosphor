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
        spacing: Metrics.gapSection

        SettingSection {
            text: PhosphorI18n.i18n("Zoom")

            SettingGroup {
                width: parent.width

                SliderRow {
                    page: root
                    anchor: "zoomFactor"
                    text: PhosphorI18n.i18n("Zoom level")
                    from: Math.round(root.controller.minZoomFactor * 100)
                    to: Math.round(root.controller.maxZoomFactor * 100)
                    stepSize: 25
                    suffix: "%"
                    offValue: 100
                    offText: PhosphorI18n.i18nc("no zoom", "Off")
                    value: Math.round(root.controller.zoomFactor * 1000) / 10
                    modified: value !== 100
                    onReset: root.controller.zoomFactor = 1
                    onEdited: percent => root.controller.zoomFactor = percent / 100
                }

                SliderRow {
                    page: root
                    anchor: "zoomStep"
                    text: PhosphorI18n.i18n("Zoom step")
                    from: Math.round(root.controller.minZoomStep * 100)
                    to: Math.round(root.controller.maxZoomStep * 100)
                    stepSize: 5
                    suffix: "%"
                    value: Math.round(root.controller.zoomStep * 1000) / 10
                    modified: value !== 25
                    onReset: root.controller.zoomStep = 0.25
                    onEdited: percent => root.controller.zoomStep = percent / 100
                }

                ChoiceRow {
                    page: root
                    anchor: "zoomTracking"
                    text: PhosphorI18n.i18n("Pointer tracking")
                    options: [
                        {
                            "value": "centered",
                            "text": PhosphorI18n.i18n("Centered")
                        },
                        {
                            "value": "proportional",
                            "text": PhosphorI18n.i18n("Proportional")
                        },
                        {
                            "value": "push",
                            "text": PhosphorI18n.i18n("At edge")
                        },
                        {
                            "value": "off",
                            "text": PhosphorI18n.i18n("Off")
                        }
                    ]
                    value: root.controller.pointerTracking
                    modified: value !== "centered"
                    onReset: root.controller.pointerTracking = "centered"
                    onEdited: tracking => root.controller.pointerTracking = tracking
                }
            }
        }

        SettingSection {
            text: PhosphorI18n.i18n("Colors and motion")

            SettingGroup {
                width: parent.width

                ChoiceRow {
                    page: root
                    anchor: "colorFilter"
                    text: PhosphorI18n.i18n("Color filter")
                    options: [
                        {
                            "value": "none",
                            "text": PhosphorI18n.i18n("None")
                        },
                        {
                            "value": "grayscale",
                            "text": PhosphorI18n.i18n("Grayscale")
                        },
                        {
                            "value": "inverted",
                            "text": PhosphorI18n.i18n("Inverted")
                        },
                        {
                            "value": "invertedGrayscale",
                            "text": PhosphorI18n.i18n("Inverted grayscale")
                        }
                    ]
                    value: root.controller.colorFilter
                    modified: value !== "none"
                    onReset: root.controller.colorFilter = "none"
                    onEdited: filter => root.controller.colorFilter = filter
                }

                SwitchRow {
                    page: root
                    anchor: "reducedMotion"
                    text: PhosphorI18n.i18n("Reduced motion")
                    value: root.controller.reducedMotion
                    modified: value
                    onReset: root.controller.reducedMotion = false
                    onEdited: reduced => root.controller.reducedMotion = reduced
                }
            }
        }
    }
}
