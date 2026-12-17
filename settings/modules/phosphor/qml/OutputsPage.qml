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
            searchAnchor: "connectedOutputs"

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

                    delegate: ColumnLayout {
                        id: outputDelegate

                        required property var modelData

                        readonly property string outputName: modelData.name !== undefined ? String(modelData.name) : ""
                        readonly property string outputMake: modelData.make !== undefined ? String(modelData.make).trim() : ""
                        readonly property string outputModel: modelData.model !== undefined ? String(modelData.model).trim() : ""
                        readonly property string outputHardwareLabel: [outputMake, outputModel].filter(s => s.length > 0).join(" ")
                        readonly property int pixelWidth: modelData.pixelWidth !== undefined ? Number(modelData.pixelWidth) : 0
                        readonly property int pixelHeight: modelData.pixelHeight !== undefined ? Number(modelData.pixelHeight) : 0
                        readonly property int refreshMilliHz: modelData.refreshMilliHz !== undefined ? Number(modelData.refreshMilliHz) : 60000
                        readonly property int posX: modelData.x !== undefined ? Number(modelData.x) : 0
                        readonly property int posY: modelData.y !== undefined ? Number(modelData.y) : 0
                        readonly property real outputScale: modelData.scale !== undefined ? Number(modelData.scale) : 1.0
                        readonly property string outputTransform: modelData.transform !== undefined ? String(modelData.transform) : "normal"
                        readonly property bool outputEnabled: modelData.enabled !== undefined ? Boolean(modelData.enabled) : true
                        readonly property bool hdrCapable: modelData.hdrCapable !== undefined ? Boolean(modelData.hdrCapable) : false
                        readonly property bool hdrEnabled: modelData.hdrEnabled !== undefined ? Boolean(modelData.hdrEnabled) : false
                        readonly property real outputSdrNits: modelData.sdrBrightnessNits !== undefined ? Number(modelData.sdrBrightnessNits) : 200.0
                        readonly property var modeEntries: {
                            const raw = modelData.modes !== undefined ? modelData.modes : [];
                            const result = [];
                            let matchedCurrent = false;
                            for (let i = 0; i < raw.length; ++i) {
                                const m = raw[i];
                                const w = Number(m.width);
                                const h = Number(m.height);
                                const r = Number(m.refreshMilliHz);
                                const hz = (r / 1000.0).toFixed(2);
                                const key = w + "x" + h + "@" + r;
                                if (w === pixelWidth && h === pixelHeight && r === refreshMilliHz) {
                                    matchedCurrent = true;
                                }
                                result.push({
                                    text: PhosphorI18n.i18n("%1 x %2 @ %3 Hz", w, h, hz),
                                    value: key,
                                    width: w,
                                    height: h,
                                    refreshMilliHz: r
                                });
                            }
                            if (!matchedCurrent && pixelWidth > 0 && pixelHeight > 0) {
                                const hz = (refreshMilliHz / 1000.0).toFixed(2);
                                result.unshift({
                                    text: PhosphorI18n.i18n("%1 x %2 @ %3 Hz", pixelWidth, pixelHeight, hz),
                                    value: pixelWidth + "x" + pixelHeight + "@" + refreshMilliHz,
                                    width: pixelWidth,
                                    height: pixelHeight,
                                    refreshMilliHz: refreshMilliHz
                                });
                            }
                            return result;
                        }
                        readonly property string currentModeKey: pixelWidth + "x" + pixelHeight + "@" + refreshMilliHz
                        property bool pendingScaleCommit: false
                        property real pendingScaleValue: 1.0

                        Layout.fillWidth: true
                        spacing: Kirigami.Units.smallSpacing

                        Connections {
                            function onLiveActionFinished(ok, _error) {
                                if (!ok) {
                                    modeCombo.revertToStoredValue();
                                    transformCombo.revertToStoredValue();
                                }
                            }

                            target: root.controller
                        }

                        SettingsRow {
                            title: outputDelegate.outputHardwareLabel.length > 0 ? PhosphorI18n.i18n("%1 (%2)", outputName, outputDelegate.outputHardwareLabel) : outputName
                            description: PhosphorI18n.i18n("%1 x %2 @ %3 Hz, position (%4, %5)", pixelWidth, pixelHeight, (refreshMilliHz / 1000.0).toFixed(2), posX, posY)

                            RowLayout {
                                spacing: Kirigami.Units.smallSpacing

                                QQC2.Button {
                                    text: PhosphorI18n.i18n("Save to config")
                                    icon.name: "document-save"
                                    Accessible.name: PhosphorI18n.i18n("Save configuration for output %1", outputName)
                                    onClicked: root.controller.saveOutputConfig(outputName)
                                }

                                SettingsSwitch {
                                    checked: outputEnabled
                                    accessibleName: PhosphorI18n.i18n("Enable output %1", outputName)
                                    onToggled: newValue => root.controller.applyOutputEnabled(outputName, newValue)
                                }
                            }
                        }

                        SettingsRow {
                            visible: outputDelegate.modeEntries.length > 0
                            title: PhosphorI18n.i18n("Resolution and refresh rate")
                            description: PhosphorI18n.i18n("Active display mode for %1.", outputName)

                            WideComboBox {
                                id: modeCombo

                                width: Kirigami.Units.gridUnit * 14
                                Accessible.name: PhosphorI18n.i18n("Resolution and refresh rate for %1", outputName)
                                textRole: "text"
                                valueRole: "value"
                                model: outputDelegate.modeEntries
                                storedValue: outputDelegate.currentModeKey
                                onActivated: index => {
                                    if (index >= 0 && index < outputDelegate.modeEntries.length) {
                                        const chosen = outputDelegate.modeEntries[index];
                                        root.controller.applyOutputMode(outputName, chosen.width, chosen.height, chosen.refreshMilliHz);
                                    }
                                }
                            }
                        }

                        SettingsRow {
                            title: PhosphorI18n.i18n("Scale")
                            description: PhosphorI18n.i18n("Fractional scale factor for %1.", outputName)

                            SettingsSlider {
                                id: scaleSlider

                                from: root.controller.minOutputScalePercent
                                to: root.controller.maxOutputScalePercent
                                stepSize: 25
                                tickMarkStepSize: 50
                                labelWidth: Kirigami.Units.gridUnit * 4
                                value: Math.round(outputScale * 100)
                                accessibleName: PhosphorI18n.i18n("Scale for %1", outputName)
                                onMoved: newValue => {
                                    if (!scaleSlider.slider.pressed) {
                                        root.controller.applyOutputScale(outputName, newValue / 100.0);
                                    } else {
                                        outputDelegate.pendingScaleValue = newValue / 100.0;
                                        outputDelegate.pendingScaleCommit = true;
                                    }
                                }

                                Connections {
                                    function onPressedChanged() {
                                        if (!scaleSlider.slider.pressed && outputDelegate.pendingScaleCommit) {
                                            outputDelegate.pendingScaleCommit = false;
                                            root.controller.applyOutputScale(outputName, outputDelegate.pendingScaleValue);
                                        }
                                    }

                                    target: scaleSlider.slider
                                }
                            }
                        }

                        SettingsRow {
                            title: PhosphorI18n.i18n("Transform")
                            description: PhosphorI18n.i18n("Rotation and reflection for %1.", outputName)

                            WideComboBox {
                                id: transformCombo

                                width: Kirigami.Units.gridUnit * 12
                                Accessible.name: PhosphorI18n.i18n("Transform for %1", outputName)
                                textRole: "text"
                                valueRole: "value"
                                model: [
                                    {
                                        text: PhosphorI18n.i18n("Normal"),
                                        value: "normal"
                                    },
                                    {
                                        text: PhosphorI18n.i18n("90°"),
                                        value: "90"
                                    },
                                    {
                                        text: PhosphorI18n.i18n("180°"),
                                        value: "180"
                                    },
                                    {
                                        text: PhosphorI18n.i18n("270°"),
                                        value: "270"
                                    },
                                    {
                                        text: PhosphorI18n.i18n("Flipped"),
                                        value: "flipped"
                                    },
                                    {
                                        text: PhosphorI18n.i18n("Flipped 90°"),
                                        value: "flipped-90"
                                    },
                                    {
                                        text: PhosphorI18n.i18n("Flipped 180°"),
                                        value: "flipped-180"
                                    },
                                    {
                                        text: PhosphorI18n.i18n("Flipped 270°"),
                                        value: "flipped-270"
                                    }
                                ]
                                storedValue: outputTransform
                                onActivated: root.controller.applyOutputTransform(outputName, currentValue)
                            }
                        }

                        SettingsRow {
                            title: PhosphorI18n.i18n("Position")
                            description: PhosphorI18n.i18n("Logical desktop coordinates for %1.", outputName)

                            RowLayout {
                                spacing: Kirigami.Units.smallSpacing

                                SettingsSpinBox {
                                    id: posXSpin

                                    from: root.controller.minOutputPos
                                    to: root.controller.maxOutputPos
                                    stepSize: 10
                                    editable: true
                                    unitText: PhosphorI18n.i18nc("X coordinate unit", "X")
                                    accessibleName: PhosphorI18n.i18n("Horizontal position for %1", outputName)
                                    onValueModified: newValue => root.controller.applyOutputPosition(outputName, newValue, posYSpin.value)

                                    Binding on value {
                                        value: outputDelegate.posX
                                        when: !posXSpin.editing
                                        restoreMode: Binding.RestoreNone
                                    }
                                }

                                SettingsSpinBox {
                                    id: posYSpin

                                    from: root.controller.minOutputPos
                                    to: root.controller.maxOutputPos
                                    stepSize: 10
                                    editable: true
                                    unitText: PhosphorI18n.i18nc("Y coordinate unit", "Y")
                                    accessibleName: PhosphorI18n.i18n("Vertical position for %1", outputName)
                                    onValueModified: newValue => root.controller.applyOutputPosition(outputName, posXSpin.value, newValue)

                                    Binding on value {
                                        value: outputDelegate.posY
                                        when: !posYSpin.editing
                                        restoreMode: Binding.RestoreNone
                                    }
                                }
                            }
                        }

                        SettingsRow {
                            visible: hdrCapable
                            title: PhosphorI18n.i18n("Per-output HDR")
                            description: PhosphorI18n.i18n("Enable 10-bit HDR signaling on %1.", outputName)

                            SettingsSwitch {
                                checked: hdrEnabled
                                accessibleName: PhosphorI18n.i18n("HDR for %1", outputName)
                                onToggled: newValue => root.controller.applyOutputHdr(outputName, newValue)
                            }
                        }

                        SettingsRow {
                            visible: hdrCapable
                            title: PhosphorI18n.i18n("Per-output SDR brightness")
                            description: PhosphorI18n.i18n("SDR reference white level in nits on %1.", outputName)

                            SettingsSpinBox {
                                id: outSdrSpin

                                from: root.controller.minSdrBrightnessNits
                                to: root.controller.maxSdrBrightnessNits
                                stepSize: 10
                                editable: true
                                unitText: PhosphorI18n.i18nc("luminance unit suffix", "nits")
                                accessibleName: PhosphorI18n.i18n("SDR brightness for %1", outputName)
                                onValueModified: newValue => root.controller.applyOutputSdrBrightness(outputName, newValue)

                                Binding on value {
                                    value: Math.round(outputDelegate.outputSdrNits)
                                    when: !outSdrSpin.editing
                                    restoreMode: Binding.RestoreNone
                                }
                            }
                        }
                    }
                }
            }
        }

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Saved output configurations")
            searchAnchor: "savedOutputs"

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                SettingsRow {
                    visible: root.controller.savedOutputs.length === 0
                    title: PhosphorI18n.i18n("No per-output entries saved")
                    description: PhosphorI18n.i18n("Use Save to config on a connected output and apply changes to persist it by EDID or connector name.")
                }

                Repeater {
                    model: root.controller.savedOutputs

                    delegate: SettingsRow {
                        required property int index
                        required property var modelData

                        readonly property string entryName: modelData.name !== undefined ? String(modelData.name).trim() : ""
                        readonly property string entryMake: modelData.make !== undefined ? String(modelData.make).trim() : ""
                        readonly property string entryModel: modelData.model !== undefined ? String(modelData.model).trim() : ""
                        readonly property string entrySerial: modelData.serial !== undefined ? String(modelData.serial).trim() : ""
                        readonly property string hwLabel: [entryMake, entryModel].filter(s => s.length > 0).join(" ")
                        readonly property string matchLabel: {
                            if (entrySerial.length > 0) {
                                return hwLabel.length > 0 ? PhosphorI18n.i18n("%1 (%2)", hwLabel, entrySerial) : entrySerial;
                            }
                            if (entryName.length > 0) {
                                return hwLabel.length > 0 ? PhosphorI18n.i18n("%1 (%2)", entryName, hwLabel) : entryName;
                            }
                            return hwLabel;
                        }
                        readonly property bool hasMode: modelData.width !== undefined && modelData.height !== undefined
                        readonly property string summaryText: {
                            const scaleVal = modelData.scale !== undefined ? Number(modelData.scale) : 1.0;
                            const trVal = modelData.transform !== undefined ? String(modelData.transform) : "normal";
                            if (hasMode) {
                                return PhosphorI18n.i18n("%1 x %2, scale %3, transform %4", Number(modelData.width), Number(modelData.height), scaleVal, trVal);
                            }
                            return PhosphorI18n.i18n("Scale %1, transform %2", scaleVal, trVal);
                        }

                        title: matchLabel
                        description: summaryText

                        QQC2.Button {
                            text: PhosphorI18n.i18n("Remove")
                            icon.name: "list-remove"
                            Accessible.name: PhosphorI18n.i18n("Remove saved output configuration %1", matchLabel)
                            onClicked: root.controller.removeSavedOutput(index)
                        }
                    }
                }
            }
        }
    }
}
