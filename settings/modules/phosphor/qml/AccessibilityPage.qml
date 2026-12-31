// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import Phosphor.Design
import Phosphor.Settings
import Phosphor.Style as Style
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
            id: zoomSection

            objectName: "sectionScreenZoom"
            text: PhosphorI18n.i18n("Screen zoom")

            SettingGroup {
                width: parent.width

                SettingRow {
                    id: zoomFactorRow

                    objectName: "rowZoomFactor"
                    text: PhosphorI18n.i18n("Zoom factor")
                    modified: Math.abs(root.controller.zoomFactor - 1.0) >= 0.001
                    onReset: root.controller.zoomFactor = 1.0

                    Component.onCompleted: root.registerSearchAnchor("zoomFactor", zoomFactorRow)
                    Component.onDestruction: root.unregisterSearchAnchor("zoomFactor", zoomFactorRow)

                    Style.Slider {
                        id: zoomFactorSlider

                        objectName: "zoomFactorSlider"
                        from: Math.round(root.controller.minZoomFactor * 100)
                        to: Math.round(root.controller.maxZoomFactor * 100)
                        stepSize: 25
                        decimals: 0
                        suffix: "%"
                        Accessible.name: zoomFactorRow.text
                        onMoved: root.controller.zoomFactor = Math.round(value) / 100.0

                        Binding {
                            target: zoomFactorSlider
                            property: "value"
                            value: Math.round(root.controller.zoomFactor * 100)
                            when: !zoomFactorSlider.pressed
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: resetLiveZoomRow

                    objectName: "rowResetLiveZoom"
                    text: PhosphorI18n.i18n("Live zoom")

                    Component.onCompleted: root.registerSearchAnchor("resetLiveZoom", resetLiveZoomRow)
                    Component.onDestruction: root.unregisterSearchAnchor("resetLiveZoom", resetLiveZoomRow)

                    Style.Button {
                        id: resetLiveZoomButton

                        objectName: "resetLiveZoomButton"
                        text: PhosphorI18n.i18n("Reset live zoom")
                        icon.name: "restart"
                        Accessible.name: PhosphorI18n.i18n("Reset live zoom")
                        enabled: root.controller.ipcConnected && root.controller.liveZoomFactor > 1.001
                        onClicked: {
                            root.controller.resetZoomLive();
                            zoomFactorSlider.forceActiveFocus();
                        }
                    }
                }

                SettingRow {
                    id: zoomStepRow

                    objectName: "rowZoomStep"
                    text: PhosphorI18n.i18n("Zoom step")
                    modified: Math.abs(root.controller.zoomStep - 0.25) >= 0.001
                    onReset: root.controller.zoomStep = 0.25

                    Component.onCompleted: root.registerSearchAnchor("zoomStep", zoomStepRow)
                    Component.onDestruction: root.unregisterSearchAnchor("zoomStep", zoomStepRow)

                    Style.Slider {
                        id: zoomStepSlider

                        objectName: "zoomStepSlider"
                        from: Math.round(root.controller.minZoomStep * 100)
                        to: Math.round(root.controller.maxZoomStep * 100)
                        stepSize: 5
                        decimals: 0
                        suffix: "%"
                        Accessible.name: zoomStepRow.text
                        onMoved: root.controller.zoomStep = Math.round(value) / 100.0

                        Binding {
                            target: zoomStepSlider
                            property: "value"
                            value: Math.round(root.controller.zoomStep * 100)
                            when: !zoomStepSlider.pressed
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: zoomTrackingRow

                    objectName: "rowZoomTracking"
                    text: PhosphorI18n.i18n("Zoom tracking mode")
                    modified: root.controller.zoomTracking !== "centered"
                    onReset: root.controller.zoomTracking = "centered"

                    Component.onCompleted: root.registerSearchAnchor("zoomTracking", zoomTrackingRow)
                    Component.onDestruction: root.unregisterSearchAnchor("zoomTracking", zoomTrackingRow)

                    Segmented {
                        id: zoomTrackingSegmented

                        objectName: "zoomTrackingSegmented"
                        label: zoomTrackingRow.text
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
                                "text": PhosphorI18n.i18n("Push")
                            }
                        ]
                        onPicked: pickedValue => root.controller.zoomTracking = String(pickedValue)

                        Binding {
                            target: zoomTrackingSegmented
                            property: "value"
                            value: root.controller.zoomTracking
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: followPointerRow

                    objectName: "rowFollowPointer"
                    text: PhosphorI18n.i18n("Follow pointer")
                    modified: !root.controller.followPointer
                    onReset: root.controller.followPointer = true

                    Component.onCompleted: root.registerSearchAnchor("followPointer", followPointerRow)
                    Component.onDestruction: root.unregisterSearchAnchor("followPointer", followPointerRow)

                    Style.Switch {
                        id: followPointerSwitch

                        objectName: "followPointerSwitch"
                        Accessible.name: followPointerRow.text
                        onToggled: root.controller.followPointer = checked

                        Binding {
                            target: followPointerSwitch
                            property: "checked"
                            value: root.controller.followPointer
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }
            }
        }

        SettingSection {
            id: filtersSection

            objectName: "sectionColorFilters"
            text: PhosphorI18n.i18n("Color filters and motion")

            SettingGroup {
                width: parent.width

                SettingRow {
                    id: invertColorsRow

                    objectName: "rowInvertColors"
                    text: PhosphorI18n.i18n("Invert colors")
                    modified: root.controller.invertColors
                    onReset: root.controller.invertColors = false

                    Component.onCompleted: root.registerSearchAnchor("invertColors", invertColorsRow)
                    Component.onDestruction: root.unregisterSearchAnchor("invertColors", invertColorsRow)

                    Style.Switch {
                        id: invertColorsSwitch

                        objectName: "invertColorsSwitch"
                        Accessible.name: invertColorsRow.text
                        onToggled: root.controller.invertColors = checked

                        Binding {
                            target: invertColorsSwitch
                            property: "checked"
                            value: root.controller.invertColors
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: grayscaleRow

                    objectName: "rowGrayscale"
                    text: PhosphorI18n.i18n("Grayscale filter")
                    modified: root.controller.grayscale
                    onReset: root.controller.grayscale = false

                    Component.onCompleted: root.registerSearchAnchor("grayscale", grayscaleRow)
                    Component.onDestruction: root.unregisterSearchAnchor("grayscale", grayscaleRow)

                    Style.Switch {
                        id: grayscaleSwitch

                        objectName: "grayscaleSwitch"
                        Accessible.name: grayscaleRow.text
                        onToggled: root.controller.grayscale = checked

                        Binding {
                            target: grayscaleSwitch
                            property: "checked"
                            value: root.controller.grayscale
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: reducedMotionRow

                    objectName: "rowReducedMotion"
                    text: PhosphorI18n.i18n("Reduced motion")
                    modified: root.controller.reducedMotion
                    onReset: root.controller.reducedMotion = false

                    Component.onCompleted: root.registerSearchAnchor("reducedMotion", reducedMotionRow)
                    Component.onDestruction: root.unregisterSearchAnchor("reducedMotion", reducedMotionRow)

                    Style.Switch {
                        id: reducedMotionSwitch

                        objectName: "reducedMotionSwitch"
                        Accessible.name: reducedMotionRow.text
                        onToggled: root.controller.reducedMotion = checked

                        Binding {
                            target: reducedMotionSwitch
                            property: "checked"
                            value: root.controller.reducedMotion
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }
            }
        }
    }
}
