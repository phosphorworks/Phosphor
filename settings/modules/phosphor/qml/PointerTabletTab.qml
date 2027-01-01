// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import Phosphor.Design
import Phosphor.Settings
import org.phosphor.compositor.controlmodule

// The settings of the graphics tablet and the touchscreen.
Column {
    id: root

    required property SettingsFlickable page
    required property QtObject controller

    // One side of the active area, in percent of the tablet. `setting` is a property of the controller, and `preset` is
    // its value after a reset.
    component AreaRow: SettingRow {
        id: areaRow

        required property string setting
        property int preset: 0
        property int from: 0
        property int to: 99

        objectName: setting + "Row"
        accessibleName: PhosphorI18n.i18nc("group, setting", "%1, %2", area.text, text)
        modified: root.controller[setting] !== preset
        onReset: root.controller[setting] = preset

        NumberField {
            objectName: areaRow.setting + "Control"
            from: areaRow.from
            to: areaRow.to
            stepSize: 5
            suffix: "%"
            number: root.controller[areaRow.setting]
            Accessible.name: areaRow.accessibleName
            onEdited: percent => root.controller[areaRow.setting] = percent
        }
    }

    // A part of the pen pressure, which the controller has as a factor. `anchor` is the property too.
    component PressureRow: SliderRow {
        page: root.page
        accessibleName: PhosphorI18n.i18nc("group, setting", "%1, %2", pressure.text, text)
        suffix: "%"
        value: Math.round(root.controller[anchor] * 1000) / 10
        modified: root.controller[anchor] !== root.controller.defaults[anchor]
        onReset: root.controller[anchor] = root.controller.defaults[anchor]
        onEdited: percent => root.controller[anchor] = percent / 100
    }

    // The screen with the name `value`. `noScreen` is the text for no name.
    component ScreenRow: PageRow {
        id: screenRow

        required property string value
        required property string noScreen

        signal edited(name: string)

        page: root.page
        text: PhosphorI18n.i18n("Screen")
        modified: value !== ""
        onReset: edited("")

        ValueList {
            objectName: screenRow.anchor + "Control"
            options: [
                {
                    "value": "",
                    "text": screenRow.noScreen
                }
            ].concat(root.controller.screens.map(name => ({
                        "value": name,
                        "text": name
                    })))
            value: screenRow.value
            Accessible.name: screenRow.accessibleName
            onPicked: name => screenRow.edited(name)
        }
    }

    spacing: Metrics.gapSection

    SettingSection {
        id: tablet

        width: parent.width
        text: PhosphorI18n.i18nc("a graphics tablet", "Tablet")

        SettingGroup {
            width: parent.width

            ScreenRow {
                anchor: "tabletOutputName"
                accessibleName: PhosphorI18n.i18nc("group, setting", "%1, %2", tablet.text, text)
                noScreen: PhosphorI18n.i18n("All screens")
                value: root.controller.tabletOutputName
                onEdited: name => root.controller.tabletOutputName = name
            }

            PageRow {
                id: rotationRow

                page: root.page
                anchor: "tabletRotation"
                text: PhosphorI18n.i18n("Rotation")
                modified: root.controller.tabletRotationDegrees !== 0
                onReset: root.controller.tabletRotationDegrees = 0

                ValueList {
                    objectName: "tabletRotationControl"
                    options: [0, 90, 180, 270].map(degrees => ({
                                "value": degrees,
                                "text": PhosphorI18n.i18nc("an angle in degrees", "%1°", degrees)
                            }))
                    value: root.controller.tabletRotationDegrees
                    Accessible.name: rotationRow.text
                    onPicked: degrees => root.controller.tabletRotationDegrees = degrees
                }
            }

            SwitchRow {
                page: root.page
                anchor: "tabletLeftHanded"
                text: PhosphorI18n.i18n("Left-handed")
                value: root.controller.tabletLeftHanded
                modified: value
                onReset: root.controller.tabletLeftHanded = false
                onEdited: on => root.controller.tabletLeftHanded = on
            }

            SwitchRow {
                page: root.page
                anchor: "tabletRelativeMode"
                text: PhosphorI18n.i18n("Mouse mode")
                value: root.controller.tabletRelativeMode
                modified: value
                onReset: root.controller.tabletRelativeMode = false
                onEdited: on => root.controller.tabletRelativeMode = on
            }

            ExpandRow {
                id: area

                objectName: "tabletAreaRow"
                // In mouse mode the pen moves the pointer from its place, so no area covers the screen.
                visible: !root.controller.tabletRelativeMode
                text: PhosphorI18n.i18n("Active area")
                expanded: true
                Component.onCompleted: root.page.registerSearchAnchor("tabletArea", area)

                AreaRow {
                    setting: "tabletAreaX"
                    text: PhosphorI18n.i18n("Left edge")
                }

                AreaRow {
                    setting: "tabletAreaY"
                    text: PhosphorI18n.i18n("Top edge")
                }

                AreaRow {
                    setting: "tabletAreaWidth"
                    text: PhosphorI18n.i18n("Width")
                    // The area ends at the edge of the tablet.
                    preset: 100 - root.controller.tabletAreaX
                    from: 1
                    to: 100
                }

                AreaRow {
                    setting: "tabletAreaHeight"
                    text: PhosphorI18n.i18n("Height")
                    preset: 100 - root.controller.tabletAreaY
                    from: 1
                    to: 100
                }
            }

            ExpandRow {
                id: pressure

                objectName: "tabletPressureRow"
                text: PhosphorI18n.i18n("Pen pressure")
                expanded: true

                PressureRow {
                    anchor: "tabletPressureMin"
                    text: PhosphorI18n.i18nc("the lowest pen pressure", "Minimum")
                    from: 0
                    to: 95
                }

                PressureRow {
                    anchor: "tabletPressureMax"
                    text: PhosphorI18n.i18nc("the highest pen pressure", "Maximum")
                    from: 5
                    to: 100
                }

                PressureRow {
                    anchor: "tabletPressureGamma"
                    text: PhosphorI18n.i18nc("the curve of the pen pressure", "Curve")
                    from: root.controller.minTabletPressureGammaPercent
                    to: root.controller.maxTabletPressureGammaPercent
                    stepSize: 5
                }
            }
        }
    }

    SettingSection {
        id: touchscreen

        width: parent.width
        text: PhosphorI18n.i18n("Touchscreen")

        SettingGroup {
            width: parent.width

            ScreenRow {
                anchor: "touchOutputName"
                accessibleName: PhosphorI18n.i18nc("group, setting", "%1, %2", touchscreen.text, text)
                noScreen: PhosphorI18n.i18n("Automatic")
                value: root.controller.touchOutputName
                onEdited: name => root.controller.touchOutputName = name
            }
        }
    }
}
