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

    Connections {
        function onLiveActionFinished(ok, error) {
            liveActionError.text = ok ? "" : error;
            liveActionError.visible = !ok && error.length > 0;
        }

        target: root.controller
    }

    ColumnLayout {
        id: column

        width: parent.width
        spacing: Kirigami.Units.largeSpacing

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Display policy")

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                SettingsRow {
                    title: PhosphorI18n.i18n("Variable refresh rate")
                    description: PhosphorI18n.i18n("Choose when Phosphor enables adaptive sync on supported outputs.")
                    searchAnchor: "vrrMode"

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("Variable refresh rate")
                        textRole: "text"
                        valueRole: "value"
                        model: [
                            {
                                text: PhosphorI18n.i18n("Off"),
                                value: "off"
                            },
                            {
                                text: PhosphorI18n.i18n("Fullscreen"),
                                value: "fullscreen"
                            },
                            {
                                text: PhosphorI18n.i18n("Always on"),
                                value: "on"
                            }
                        ]
                        storedValue: root.controller.vrrMode
                        onActivated: root.controller.vrrMode = currentValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Allow tearing")
                    description: PhosphorI18n.i18n("Allow async page flips when a fullscreen client requests tearing.")
                    searchAnchor: "allowTearing"

                    SettingsSwitch {
                        checked: root.controller.allowTearing
                        accessibleName: PhosphorI18n.i18n("Allow tearing")
                        onToggled: newValue => root.controller.allowTearing = newValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("HDR output")
                    description: PhosphorI18n.i18n("Enable 10-bit ST.2084 PQ HDR output on supported monitors.")
                    searchAnchor: "hdr"

                    SettingsSwitch {
                        checked: root.controller.hdr
                        accessibleName: PhosphorI18n.i18n("HDR output")
                        onToggled: newValue => root.controller.hdr = newValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("SDR brightness in HDR")
                    description: PhosphorI18n.i18n("Reference white level in nits for SDR windows on HDR outputs.")
                    searchAnchor: "sdrBrightness"

                    SettingsSpinBox {
                        id: sdrBrightnessSpin

                        from: root.controller.minSdrBrightnessNits
                        to: root.controller.maxSdrBrightnessNits
                        stepSize: 10
                        editable: true
                        unitText: PhosphorI18n.i18nc("luminance unit suffix", "nits")
                        accessibleName: PhosphorI18n.i18n("SDR brightness in HDR")
                        onValueModified: newValue => root.controller.sdrBrightnessNits = newValue

                        Binding on value {
                            value: Math.round(root.controller.sdrBrightnessNits)
                            when: !sdrBrightnessSpin.editing
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }
            }
        }

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Connected outputs")

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                Kirigami.InlineMessage {
                    id: liveActionError

                    Layout.fillWidth: true
                    Layout.leftMargin: Kirigami.Units.largeSpacing
                    Layout.rightMargin: Kirigami.Units.largeSpacing
                    type: Kirigami.MessageType.Error
                    showCloseButton: true
                    visible: false
                }

                QQC2.Button {
                    Layout.alignment: Qt.AlignRight
                    Layout.rightMargin: Kirigami.Units.largeSpacing
                    text: PhosphorI18n.i18n("Refresh outputs")
                    icon.name: "view-refresh"
                    enabled: root.controller.ipcConnected
                    onClicked: root.controller.refreshOutputs()
                }

                Kirigami.PlaceholderMessage {
                    Layout.fillWidth: true
                    visible: root.controller.outputs.length === 0
                    icon.name: "video-display"
                    text: root.controller.ipcConnected ? PhosphorI18n.i18n("No outputs reported") : PhosphorI18n.i18n("Start a Phosphor session to inspect live outputs")
                }

                Repeater {
                    model: root.controller.outputs

                    delegate: SettingsRow {
                        required property var modelData

                        readonly property string outputName: modelData.name !== undefined ? String(modelData.name) : ""
                        readonly property int pixelWidth: modelData.pixelWidth !== undefined ? Number(modelData.pixelWidth) : 0
                        readonly property int pixelHeight: modelData.pixelHeight !== undefined ? Number(modelData.pixelHeight) : 0
                        readonly property real outputScale: modelData.scale !== undefined ? Number(modelData.scale) : 1.0
                        readonly property bool outputEnabled: modelData.enabled !== undefined ? Boolean(modelData.enabled) : true

                        title: outputName
                        description: PhosphorI18n.i18n("%1 x %2, scale %3", pixelWidth, pixelHeight, outputScale)

                        SettingsSwitch {
                            checked: outputEnabled
                            accessibleName: PhosphorI18n.i18n("Enable output %1", outputName)
                            onToggled: newValue => root.controller.applyOutputEnabled(outputName, newValue)
                        }
                    }
                }
            }
        }
    }
}
