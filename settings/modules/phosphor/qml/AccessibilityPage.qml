// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Controls as QQC2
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
            headerText: PhosphorI18n.i18n("Screen zoom")

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                SettingsRow {
                    title: PhosphorI18n.i18n("Zoom factor")
                    description: PhosphorI18n.i18n("Compositor magnification level from 100% to 1600%.")
                    searchAnchor: "zoomFactor"

                    SettingsSlider {
                        id: zoomFactorSlider

                        from: Math.round(root.controller.minZoomFactor * 100)
                        to: Math.round(root.controller.maxZoomFactor * 100)
                        stepSize: 25
                        tickMarkStepSize: 300
                        labelWidth: Kirigami.Units.gridUnit * 5
                        value: Math.round(root.controller.zoomFactor * 100)
                        accessibleName: PhosphorI18n.i18n("Zoom factor")
                        onMoved: newValue => root.controller.zoomFactor = newValue / 100.0
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Live zoom")
                    description: PhosphorI18n.i18n("Reset active screen magnification to 100%.")
                    searchAnchor: "resetLiveZoom"

                    QQC2.Button {
                        text: PhosphorI18n.i18n("Reset live zoom")
                        icon.name: "zoom-original"
                        Accessible.name: PhosphorI18n.i18n("Reset live zoom")
                        enabled: root.controller.ipcConnected && root.controller.liveZoomFactor > 1.001
                        onClicked: {
                            root.controller.resetZoomLive();
                            zoomFactorSlider.slider.forceActiveFocus();
                        }
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Zoom step")
                    description: PhosphorI18n.i18n("Magnification increment applied by zoom shortcuts.")
                    searchAnchor: "zoomStep"

                    SettingsSlider {
                        id: zoomStepSlider

                        from: Math.round(root.controller.minZoomStep * 100)
                        to: Math.round(root.controller.maxZoomStep * 100)
                        stepSize: 5
                        tickMarkStepSize: 50
                        labelWidth: Kirigami.Units.gridUnit * 4
                        value: Math.round(root.controller.zoomStep * 100)
                        accessibleName: PhosphorI18n.i18n("Zoom step")
                        onMoved: newValue => root.controller.zoomStep = newValue / 100.0
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Zoom tracking mode")
                    description: PhosphorI18n.i18n("Choose how the magnified viewport tracks the pointer.")
                    searchAnchor: "zoomTracking"

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("Zoom tracking mode")
                        textRole: "text"
                        valueRole: "value"
                        model: [
                            {
                                text: PhosphorI18n.i18n("Centered"),
                                value: "centered"
                            },
                            {
                                text: PhosphorI18n.i18n("Proportional"),
                                value: "proportional"
                            },
                            {
                                text: PhosphorI18n.i18n("Push"),
                                value: "push"
                            }
                        ]
                        storedValue: root.controller.zoomTracking
                        onActivated: root.controller.zoomTracking = currentValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Follow pointer")
                    description: PhosphorI18n.i18n("Pan the zoomed viewport automatically as the pointer moves.")
                    searchAnchor: "followPointer"

                    SettingsSwitch {
                        checked: root.controller.followPointer
                        accessibleName: PhosphorI18n.i18n("Follow pointer")
                        onToggled: newValue => root.controller.followPointer = newValue
                    }
                }
            }
        }

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Color filters and motion")

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                SettingsRow {
                    title: PhosphorI18n.i18n("Invert colors")
                    description: PhosphorI18n.i18n("Invert compositor output colors across all screens.")
                    searchAnchor: "invertColors"

                    SettingsSwitch {
                        checked: root.controller.invertColors
                        accessibleName: PhosphorI18n.i18n("Invert colors")
                        onToggled: newValue => root.controller.invertColors = newValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Grayscale filter")
                    description: PhosphorI18n.i18n("Desaturate compositor output to monochrome.")
                    searchAnchor: "grayscale"

                    SettingsSwitch {
                        checked: root.controller.grayscale
                        accessibleName: PhosphorI18n.i18n("Grayscale filter")
                        onToggled: newValue => root.controller.grayscale = newValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Reduced motion")
                    description: PhosphorI18n.i18n("Replace compositor animations with instant transitions.")
                    searchAnchor: "reducedMotion"

                    SettingsSwitch {
                        checked: root.controller.reducedMotion
                        accessibleName: PhosphorI18n.i18n("Reduced motion")
                        onToggled: newValue => root.controller.reducedMotion = newValue
                    }
                }
            }
        }
    }
}
