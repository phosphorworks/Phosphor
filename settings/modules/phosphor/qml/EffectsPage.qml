// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Layouts
import org.kde.kirigami as Kirigami
import org.phosphor.control
import org.phosphor.compositor.controlmodule

SettingsFlickable {
    id: root

    required property QtObject controller
    required property ApplicationController settingsApp

    clip: true
    contentHeight: column.implicitHeight

    ColumnLayout {
        id: column

        width: parent.width
        spacing: Kirigami.Units.largeSpacing

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Animations and blur")

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                SettingsRow {
                    title: PhosphorI18n.i18n("Enable compositor animations")
                    description: PhosphorI18n.i18n("Animate window open, close, layout, and workspace transitions.")
                    searchAnchor: "animationsEnabled"

                    SettingsSwitch {
                        checked: root.controller.animationsEnabled
                        accessibleName: PhosphorI18n.i18n("Enable compositor animations")
                        onToggled: newValue => root.controller.animationsEnabled = newValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Backdrop blur")
                    description: PhosphorI18n.i18n("Blur behind translucent surfaces and glass decoration packs.")
                    searchAnchor: "blurEnabled"

                    SettingsSwitch {
                        checked: root.controller.blurEnabled
                        accessibleName: PhosphorI18n.i18n("Backdrop blur")
                        onToggled: newValue => root.controller.blurEnabled = newValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Blur radius")
                    description: PhosphorI18n.i18n("Dual-Kawase blur kernel radius in pixels.")
                    searchAnchor: "blurRadiusPx"

                    SettingsSpinBox {
                        id: blurRadiusSpin

                        from: root.controller.minBlurRadiusPx
                        to: root.controller.maxBlurRadiusPx
                        stepSize: 1
                        unitText: PhosphorI18n.i18nc("pixels unit suffix", "px")
                        accessibleName: PhosphorI18n.i18n("Blur radius")
                        onValueModified: newValue => root.controller.blurRadiusPx = newValue

                        Binding on value {
                            value: root.controller.blurRadiusPx
                            when: !blurRadiusSpin.editing
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Blur strength")
                    description: PhosphorI18n.i18n("Opacity blend factor of the blurred backdrop.")

                    SettingsSlider {
                        from: root.controller.minBlurStrengthPercent
                        to: root.controller.maxBlurStrengthPercent
                        stepSize: 5
                        tickMarkStepSize: 25
                        value: Math.round(root.controller.blurStrength * 100)
                        accessibleName: PhosphorI18n.i18n("Blur strength")
                        onMoved: newValue => root.controller.blurStrength = newValue / 100.0
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Blur noise")
                    description: PhosphorI18n.i18n("Subtle grain blended over the blurred backdrop.")
                    searchAnchor: "blurNoise"

                    SettingsSlider {
                        from: root.controller.minBlurNoisePercent
                        to: root.controller.maxBlurNoisePercent
                        stepSize: 1
                        tickMarkStepSize: 5
                        value: Math.round(root.controller.blurNoise * 100)
                        accessibleName: PhosphorI18n.i18n("Blur noise")
                        onMoved: newValue => root.controller.blurNoise = newValue / 100.0
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Blur brightness")
                    description: PhosphorI18n.i18n("Luminance multiplier applied to the blurred backdrop.")

                    SettingsSlider {
                        from: root.controller.minBlurBrightnessPercent
                        to: root.controller.maxBlurBrightnessPercent
                        stepSize: 5
                        tickMarkStepSize: 45
                        labelWidth: Kirigami.Units.gridUnit * 4
                        value: Math.round(root.controller.blurBrightness * 100)
                        accessibleName: PhosphorI18n.i18n("Blur brightness")
                        onMoved: newValue => root.controller.blurBrightness = newValue / 100.0
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Blur contrast")
                    description: PhosphorI18n.i18n("Contrast multiplier applied to the blurred backdrop.")

                    SettingsSlider {
                        from: root.controller.minBlurContrastPercent
                        to: root.controller.maxBlurContrastPercent
                        stepSize: 5
                        tickMarkStepSize: 45
                        labelWidth: Kirigami.Units.gridUnit * 4
                        value: Math.round(root.controller.blurContrast * 100)
                        accessibleName: PhosphorI18n.i18n("Blur contrast")
                        onMoved: newValue => root.controller.blurContrast = newValue / 100.0
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Blur saturation")
                    description: PhosphorI18n.i18n("Color saturation multiplier applied to the blurred backdrop.")

                    SettingsSlider {
                        from: root.controller.minBlurSaturationPercent
                        to: root.controller.maxBlurSaturationPercent
                        stepSize: 5
                        tickMarkStepSize: 50
                        labelWidth: Kirigami.Units.gridUnit * 4
                        value: Math.round(root.controller.blurSaturation * 100)
                        accessibleName: PhosphorI18n.i18n("Blur saturation")
                        onMoved: newValue => root.controller.blurSaturation = newValue / 100.0
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Analytical shadows")
                    description: PhosphorI18n.i18n("Use single-pass analytical Gaussian shadow rendering.")
                    searchAnchor: "analyticShadows"

                    SettingsSwitch {
                        checked: root.controller.analyticShadows
                        accessibleName: PhosphorI18n.i18n("Analytical shadows")
                        onToggled: newValue => root.controller.analyticShadows = newValue
                    }
                }
            }
        }

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Motion and physics")

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                SettingsRow {
                    title: PhosphorI18n.i18n("Wobbly windows")
                    description: PhosphorI18n.i18n("Apply spring-lattice deformation while dragging windows.")
                    searchAnchor: "wobblyEnabled"

                    SettingsSwitch {
                        checked: root.controller.wobblyEnabled
                        accessibleName: PhosphorI18n.i18n("Wobbly windows")
                        onToggled: newValue => root.controller.wobblyEnabled = newValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Wobbly spring stiffness")
                    description: PhosphorI18n.i18n("Restoring spring force for wobbly window deformation.")
                    searchAnchor: "wobblyStiffness"

                    SettingsSlider {
                        from: root.controller.minWobblyStiffnessPercent
                        to: root.controller.maxWobblyStiffnessPercent
                        stepSize: 1
                        tickMarkStepSize: 10
                        value: Math.round(root.controller.wobblyStiffness * 100)
                        accessibleName: PhosphorI18n.i18n("Wobbly spring stiffness")
                        onMoved: newValue => root.controller.wobblyStiffness = newValue / 100.0
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Wobbly spring drag")
                    description: PhosphorI18n.i18n("Damping factor controlling how quickly wobbly motion settles.")

                    SettingsSlider {
                        from: root.controller.minWobblyDragPercent
                        to: root.controller.maxWobblyDragPercent
                        stepSize: 1
                        tickMarkStepSize: 12
                        value: Math.round(root.controller.wobblyDrag * 100)
                        accessibleName: PhosphorI18n.i18n("Wobbly spring drag")
                        onMoved: newValue => root.controller.wobblyDrag = newValue / 100.0
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Layout transition duration")
                    description: PhosphorI18n.i18n("Duration of tiling and snap crossfade transitions.")

                    SettingsSpinBox {
                        id: layoutTransitionSpin

                        from: root.controller.minAnimationDurationMs
                        to: root.controller.maxAnimationDurationMs
                        stepSize: 20
                        editable: true
                        unitText: PhosphorI18n.i18nc("milliseconds unit suffix", "ms")
                        accessibleName: PhosphorI18n.i18n("Layout transition duration")
                        onValueModified: newValue => root.controller.layoutTransitionMs = newValue

                        Binding on value {
                            value: root.controller.layoutTransitionMs
                            when: !layoutTransitionSpin.editing
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Workspace switch duration")
                    description: PhosphorI18n.i18n("Duration of workspace slide animations.")

                    SettingsSpinBox {
                        id: workspaceSwitchSpin

                        from: root.controller.minAnimationDurationMs
                        to: root.controller.maxAnimationDurationMs
                        stepSize: 20
                        editable: true
                        unitText: PhosphorI18n.i18nc("milliseconds unit suffix", "ms")
                        accessibleName: PhosphorI18n.i18n("Workspace switch duration")
                        onValueModified: newValue => root.controller.workspaceSwitchMs = newValue

                        Binding on value {
                            value: root.controller.workspaceSwitchMs
                            when: !workspaceSwitchSpin.editing
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Window animation duration")
                    description: PhosphorI18n.i18n("Duration of window open and close animations.")

                    SettingsSpinBox {
                        id: windowAnimSpin

                        from: root.controller.minAnimationDurationMs
                        to: root.controller.maxAnimationDurationMs
                        stepSize: 20
                        editable: true
                        unitText: PhosphorI18n.i18nc("milliseconds unit suffix", "ms")
                        accessibleName: PhosphorI18n.i18n("Window animation duration")
                        onValueModified: newValue => root.controller.windowAnimMs = newValue

                        Binding on value {
                            value: root.controller.windowAnimMs
                            when: !windowAnimSpin.editing
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }
            }
        }
    }
}
