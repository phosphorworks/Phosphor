// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import Phosphor.Design
import Phosphor.Settings
import Phosphor.Style as Style
import org.phosphor.control as PhosphorControl
import org.phosphor.compositor.controlmodule

SettingsFlickable {
    id: root

    required property QtObject controller
    required property PhosphorControl.ApplicationController settingsApp

    function _syncSpinEditor(spin: Style.SpinBox): void {
        const editor = spin.contentItem as TextInput;
        if (!editor)
            return;
        editor.text = spin.textFromValue(spin.value, spin.locale);
        editor.text = Qt.binding(() => spin.displayText);
    }

    function _syncSpinBoxes(force: bool): void {
        const spins = [blurRadiusSpin, layoutTransitionSpin, workspaceSwitchSpin, windowAnimSpin];
        for (let i = 0; i < spins.length; ++i) {
            const spin = spins[i];
            if (force || !spin._modifying)
                root._syncSpinEditor(spin);
        }
    }

    pageMargin: 0
    implicitWidth: Metrics.pageWidth
    implicitHeight: contentColumn.implicitHeight + Metrics.space24
    contentWidth: width
    naturalContentHeight: contentColumn.implicitHeight + Metrics.space24

    Component.onCompleted: {
        root.registerSearchAnchor("blurEnabled", blurEnabledRow);
        root.registerSearchAnchor("blurRadiusPx", blurRadiusRow);
        root.registerSearchAnchor("blurNoise", blurNoiseRow);
        root.registerSearchAnchor("analyticShadows", analyticShadowsRow);
        root.registerSearchAnchor("wobblyEnabled", wobblyEnabledRow);
        root.registerSearchAnchor("wobblyStiffness", wobblyStiffnessRow);
    }
    Component.onDestruction: {
        root.unregisterSearchAnchor("blurEnabled", blurEnabledRow);
        root.unregisterSearchAnchor("blurRadiusPx", blurRadiusRow);
        root.unregisterSearchAnchor("blurNoise", blurNoiseRow);
        root.unregisterSearchAnchor("analyticShadows", analyticShadowsRow);
        root.unregisterSearchAnchor("wobblyEnabled", wobblyEnabledRow);
        root.unregisterSearchAnchor("wobblyStiffness", wobblyStiffnessRow);
    }

    Connections {
        target: root.controller

        function onValuesChanged(): void {
            root._syncSpinBoxes(false);
        }

        function onDiscardResult(ok: bool): void {
            if (!ok)
                return;
            root._syncSpinBoxes(true);
        }
    }

    component EffectSpinBox: Style.SpinBox {
        id: spin

        property bool _modifying: false

        editable: true

        Connections {
            target: spin.contentItem

            function onEditingFinished(): void {
                root._syncSpinEditor(spin);
            }
        }
    }

    ColumnLayout {
        id: contentColumn

        objectName: "effectsContentColumn"
        x: root.centeredContentX
        width: root.centeredContentWidth
        spacing: Metrics.gapSection

        SettingSection {
            Layout.fillWidth: true
            text: PhosphorI18n.i18n("Blur and shadows")

            SettingGroup {
                width: parent.width

                SettingRow {
                    id: blurEnabledRow

                    objectName: "effectsBlurEnabledRow"
                    text: PhosphorI18n.i18n("Backdrop blur")

                    Style.Switch {
                        id: blurEnabledSwitch

                        objectName: "effectsBlurEnabledSwitch"
                        Accessible.name: PhosphorI18n.i18n("Backdrop blur")
                        onToggled: root.controller.blurEnabled = blurEnabledSwitch.checked

                        Binding {
                            target: blurEnabledSwitch
                            property: "checked"
                            value: root.controller.blurEnabled
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: blurRadiusRow

                    objectName: "effectsBlurRadiusRow"
                    enabled: root.controller.blurEnabled
                    text: PhosphorI18n.i18n("Blur radius")

                    EffectSpinBox {
                        id: blurRadiusSpin

                        objectName: "effectsBlurRadiusSpin"
                        from: root.controller.minBlurRadiusPx
                        to: root.controller.maxBlurRadiusPx
                        stepSize: 1
                        suffix: PhosphorI18n.i18nc("pixels unit suffix", "px")
                        Accessible.name: PhosphorI18n.i18n("Blur radius")
                        onValueModified: {
                            blurRadiusSpin._modifying = true;
                            try {
                                root.controller.blurRadiusPx = blurRadiusSpin.value;
                            } finally {
                                blurRadiusSpin._modifying = false;
                            }
                        }

                        Binding {
                            target: blurRadiusSpin
                            property: "value"
                            value: root.controller.blurRadiusPx
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: blurStrengthRow

                    objectName: "effectsBlurStrengthRow"
                    enabled: root.controller.blurEnabled
                    text: PhosphorI18n.i18n("Blur strength")

                    Style.Slider {
                        id: blurStrengthSlider

                        objectName: "effectsBlurStrengthSlider"
                        from: root.controller.minBlurStrengthPercent
                        to: root.controller.maxBlurStrengthPercent
                        stepSize: 5
                        suffix: "%"
                        Accessible.name: PhosphorI18n.i18n("Blur strength")
                        onMoved: root.controller.blurStrength = Math.round(blurStrengthSlider.value) / 100.0

                        Binding {
                            target: blurStrengthSlider
                            property: "value"
                            value: Math.round(root.controller.blurStrength * 100)
                            when: !blurStrengthSlider.pressed
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: blurNoiseRow

                    objectName: "effectsBlurNoiseRow"
                    enabled: root.controller.blurEnabled
                    text: PhosphorI18n.i18n("Blur noise")

                    Style.Slider {
                        id: blurNoiseSlider

                        objectName: "effectsBlurNoiseSlider"
                        from: root.controller.minBlurNoisePercent
                        to: root.controller.maxBlurNoisePercent
                        stepSize: 1
                        suffix: "%"
                        Accessible.name: PhosphorI18n.i18n("Blur noise")
                        onMoved: root.controller.blurNoise = Math.round(blurNoiseSlider.value) / 100.0

                        Binding {
                            target: blurNoiseSlider
                            property: "value"
                            value: Math.round(root.controller.blurNoise * 100)
                            when: !blurNoiseSlider.pressed
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: blurBrightnessRow

                    objectName: "effectsBlurBrightnessRow"
                    enabled: root.controller.blurEnabled
                    text: PhosphorI18n.i18n("Blur brightness")

                    Style.Slider {
                        id: blurBrightnessSlider

                        objectName: "effectsBlurBrightnessSlider"
                        from: root.controller.minBlurBrightnessPercent
                        to: root.controller.maxBlurBrightnessPercent
                        stepSize: 5
                        suffix: "%"
                        Accessible.name: PhosphorI18n.i18n("Blur brightness")
                        onMoved: root.controller.blurBrightness = Math.round(blurBrightnessSlider.value) / 100.0

                        Binding {
                            target: blurBrightnessSlider
                            property: "value"
                            value: Math.round(root.controller.blurBrightness * 100)
                            when: !blurBrightnessSlider.pressed
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: blurContrastRow

                    objectName: "effectsBlurContrastRow"
                    enabled: root.controller.blurEnabled
                    text: PhosphorI18n.i18n("Blur contrast")

                    Style.Slider {
                        id: blurContrastSlider

                        objectName: "effectsBlurContrastSlider"
                        from: root.controller.minBlurContrastPercent
                        to: root.controller.maxBlurContrastPercent
                        stepSize: 5
                        suffix: "%"
                        Accessible.name: PhosphorI18n.i18n("Blur contrast")
                        onMoved: root.controller.blurContrast = Math.round(blurContrastSlider.value) / 100.0

                        Binding {
                            target: blurContrastSlider
                            property: "value"
                            value: Math.round(root.controller.blurContrast * 100)
                            when: !blurContrastSlider.pressed
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: blurSaturationRow

                    objectName: "effectsBlurSaturationRow"
                    enabled: root.controller.blurEnabled
                    text: PhosphorI18n.i18n("Blur saturation")

                    Style.Slider {
                        id: blurSaturationSlider

                        objectName: "effectsBlurSaturationSlider"
                        from: root.controller.minBlurSaturationPercent
                        to: root.controller.maxBlurSaturationPercent
                        stepSize: 5
                        suffix: "%"
                        Accessible.name: PhosphorI18n.i18n("Blur saturation")
                        onMoved: root.controller.blurSaturation = Math.round(blurSaturationSlider.value) / 100.0

                        Binding {
                            target: blurSaturationSlider
                            property: "value"
                            value: Math.round(root.controller.blurSaturation * 100)
                            when: !blurSaturationSlider.pressed
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: analyticShadowsRow

                    objectName: "effectsAnalyticShadowsRow"
                    text: PhosphorI18n.i18n("Analytical shadows")

                    Style.Switch {
                        id: analyticShadowsSwitch

                        objectName: "effectsAnalyticShadowsSwitch"
                        Accessible.name: PhosphorI18n.i18n("Analytical shadows")
                        onToggled: root.controller.analyticShadows = analyticShadowsSwitch.checked

                        Binding {
                            target: analyticShadowsSwitch
                            property: "checked"
                            value: root.controller.analyticShadows
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }
            }
        }

        SettingSection {
            Layout.fillWidth: true
            text: PhosphorI18n.i18n("Motion and physics")

            SettingGroup {
                width: parent.width

                SettingRow {
                    id: wobblyEnabledRow

                    objectName: "effectsWobblyEnabledRow"
                    text: PhosphorI18n.i18n("Wobbly windows")

                    Style.Switch {
                        id: wobblyEnabledSwitch

                        objectName: "effectsWobblyEnabledSwitch"
                        Accessible.name: PhosphorI18n.i18n("Wobbly windows")
                        onToggled: root.controller.wobblyEnabled = wobblyEnabledSwitch.checked

                        Binding {
                            target: wobblyEnabledSwitch
                            property: "checked"
                            value: root.controller.wobblyEnabled
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: wobblyStiffnessRow

                    objectName: "effectsWobblyStiffnessRow"
                    enabled: root.controller.wobblyEnabled
                    text: PhosphorI18n.i18n("Wobbly spring stiffness")

                    Style.Slider {
                        id: wobblyStiffnessSlider

                        objectName: "effectsWobblyStiffnessSlider"
                        from: root.controller.minWobblyStiffnessPercent
                        to: root.controller.maxWobblyStiffnessPercent
                        stepSize: 1
                        suffix: "%"
                        Accessible.name: PhosphorI18n.i18n("Wobbly spring stiffness")
                        onMoved: root.controller.wobblyStiffness = Math.round(wobblyStiffnessSlider.value) / 100.0

                        Binding {
                            target: wobblyStiffnessSlider
                            property: "value"
                            value: Math.round(root.controller.wobblyStiffness * 100)
                            when: !wobblyStiffnessSlider.pressed
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: wobblyDragRow

                    objectName: "effectsWobblyDragRow"
                    enabled: root.controller.wobblyEnabled
                    text: PhosphorI18n.i18n("Wobbly spring drag")

                    Style.Slider {
                        id: wobblyDragSlider

                        objectName: "effectsWobblyDragSlider"
                        from: root.controller.minWobblyDragPercent
                        to: root.controller.maxWobblyDragPercent
                        stepSize: 1
                        suffix: "%"
                        Accessible.name: PhosphorI18n.i18n("Wobbly spring drag")
                        onMoved: root.controller.wobblyDrag = Math.round(wobblyDragSlider.value) / 100.0

                        Binding {
                            target: wobblyDragSlider
                            property: "value"
                            value: Math.round(root.controller.wobblyDrag * 100)
                            when: !wobblyDragSlider.pressed
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }
            }

            SettingGroup {
                width: parent.width

                SettingRow {
                    id: layoutTransitionRow

                    objectName: "effectsLayoutTransitionRow"
                    text: PhosphorI18n.i18n("Layout transition duration")

                    EffectSpinBox {
                        id: layoutTransitionSpin

                        objectName: "effectsLayoutTransitionSpin"
                        from: root.controller.minAnimationDurationMs
                        to: root.controller.maxAnimationDurationMs
                        stepSize: 20
                        suffix: PhosphorI18n.i18nc("milliseconds unit suffix", "ms")
                        Accessible.name: PhosphorI18n.i18n("Layout transition duration")
                        onValueModified: {
                            layoutTransitionSpin._modifying = true;
                            try {
                                root.controller.layoutTransitionMs = layoutTransitionSpin.value;
                            } finally {
                                layoutTransitionSpin._modifying = false;
                            }
                        }

                        Binding {
                            target: layoutTransitionSpin
                            property: "value"
                            value: root.controller.layoutTransitionMs
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: workspaceSwitchRow

                    objectName: "effectsWorkspaceSwitchRow"
                    text: PhosphorI18n.i18n("Workspace switch duration")

                    EffectSpinBox {
                        id: workspaceSwitchSpin

                        objectName: "effectsWorkspaceSwitchSpin"
                        from: root.controller.minAnimationDurationMs
                        to: root.controller.maxAnimationDurationMs
                        stepSize: 20
                        suffix: PhosphorI18n.i18nc("milliseconds unit suffix", "ms")
                        Accessible.name: PhosphorI18n.i18n("Workspace switch duration")
                        onValueModified: {
                            workspaceSwitchSpin._modifying = true;
                            try {
                                root.controller.workspaceSwitchMs = workspaceSwitchSpin.value;
                            } finally {
                                workspaceSwitchSpin._modifying = false;
                            }
                        }

                        Binding {
                            target: workspaceSwitchSpin
                            property: "value"
                            value: root.controller.workspaceSwitchMs
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: windowAnimRow

                    objectName: "effectsWindowAnimRow"
                    text: PhosphorI18n.i18n("Window animation duration")

                    EffectSpinBox {
                        id: windowAnimSpin

                        objectName: "effectsWindowAnimSpin"
                        from: root.controller.minAnimationDurationMs
                        to: root.controller.maxAnimationDurationMs
                        stepSize: 20
                        suffix: PhosphorI18n.i18nc("milliseconds unit suffix", "ms")
                        Accessible.name: PhosphorI18n.i18n("Window animation duration")
                        onValueModified: {
                            windowAnimSpin._modifying = true;
                            try {
                                root.controller.windowAnimMs = windowAnimSpin.value;
                            } finally {
                                windowAnimSpin._modifying = false;
                            }
                        }

                        Binding {
                            target: windowAnimSpin
                            property: "value"
                            value: root.controller.windowAnimMs
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }
            }
        }
    }
}
