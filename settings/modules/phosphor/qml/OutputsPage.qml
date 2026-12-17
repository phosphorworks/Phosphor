// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Controls as QQC2
import QtQuick.Dialogs
import QtQuick.Layouts
import org.kde.kirigami as Kirigami
import org.phosphor.control
import org.phosphor.compositor.controlmodule

SettingsFlickable {
    id: root

    required property QtObject controller
    required property ApplicationController settingsApp

    property string _iccTargetOutput: ""
    property var _iccTargetData: ({})
    property QtObject _historyHoldWindow: null

    function _releaseHistoryHold() {
        const win = root._historyHoldWindow;
        root._historyHoldWindow = null;
        if (win && typeof win.releaseHistoryInput === "function") {
            win.releaseHistoryInput(root);
        }
    }

    function openIccPicker(outputName, outData) {
        if (iccFileDialog.visible) {
            return;
        }
        root._iccTargetOutput = outputName;
        root._iccTargetData = outData;
        iccFileDialog.open();
    }

    clip: true
    naturalContentHeight: column.implicitHeight
    onVisibleChanged: {
        if (!root.visible && iccFileDialog.visible) {
            iccFileDialog.reject();
        }
    }
    Component.onDestruction: root._releaseHistoryHold()

    FileDialog {
        id: iccFileDialog

        title: PhosphorI18n.i18n("Select ICC color profile")
        nameFilters: [PhosphorI18n.i18n("ICC profiles (*.icc *.icm)"), PhosphorI18n.i18n("All files (*)")]
        onVisibleChanged: {
            if (visible) {
                const win = root.Window.window;
                if (win && typeof win.holdHistoryInput === "function") {
                    root._historyHoldWindow = win;
                    win.holdHistoryInput(root);
                }
            } else {
                root._releaseHistoryHold();
            }
        }
        onAccepted: {
            if (root._iccTargetOutput.length > 0) {
                let d = root._iccTargetData || ({});
                const liveList = root.controller.outputs;
                for (let i = 0; i < liveList.length; ++i) {
                    if (String(liveList[i].name) === root._iccTargetOutput) {
                        d = liveList[i];
                        break;
                    }
                }
                root.holdContentHeight();
                root.controller.applyOutputColorManagement(root._iccTargetOutput, String(selectedFile), "icc", d.bitDepth !== undefined ? Number(d.bitDepth) : 8, d.hdrMinLuminanceNits !== undefined ? Number(d.hdrMinLuminanceNits) : 0.0, d.hdrMaxLuminanceNits !== undefined ? Number(d.hdrMaxLuminanceNits) : 0.0, d.nightLight !== undefined ? Boolean(d.nightLight) : true);
                root._iccTargetOutput = "";
                root._iccTargetData = ({});
            }
        }
        onRejected: {
            root._iccTargetOutput = "";
            root._iccTargetData = ({});
        }
    }

    Connections {
        function onLiveActionFinished(ok, error) {
            liveActionError.text = ok ? "" : error;
            liveActionError.visible = !ok && error.length > 0;
        }
        function onOutputsChanged() {
            root.holdContentHeight();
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
                                text: PhosphorI18n.i18n("On-demand"),
                                value: "on-demand"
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
            headerText: PhosphorI18n.i18n("Monitor arrangement")
            searchAnchor: "monitorArrangement"

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                Kirigami.PlaceholderMessage {
                    Layout.fillWidth: true
                    visible: root.controller.outputs.length === 0
                    icon.name: "video-display"
                    text: root.controller.ipcConnected ? PhosphorI18n.i18n("No outputs to arrange") : PhosphorI18n.i18n("Start a Phosphor session to arrange monitors visually")
                }

                Rectangle {
                    id: arrangementCanvas

                    readonly property var layoutBounds: {
                        const list = root.controller.outputs;
                        if (!list || list.length === 0) {
                            return {
                                minX: 0,
                                minY: 0,
                                maxX: 1920,
                                maxY: 1080
                            };
                        }
                        let minX = Number.POSITIVE_INFINITY;
                        let minY = Number.POSITIVE_INFINITY;
                        let maxX = Number.NEGATIVE_INFINITY;
                        let maxY = Number.NEGATIVE_INFINITY;
                        for (let i = 0; i < list.length; ++i) {
                            const o = list[i];
                            const ox = Number(o.x !== undefined ? o.x : 0);
                            const oy = Number(o.y !== undefined ? o.y : 0);
                            const ow = Math.max(320, Number(o.width !== undefined && o.width > 0 ? o.width : (o.pixelWidth !== undefined ? o.pixelWidth : 1920)));
                            const oh = Math.max(200, Number(o.height !== undefined && o.height > 0 ? o.height : (o.pixelHeight !== undefined ? o.pixelHeight : 1080)));
                            minX = Math.min(minX, ox);
                            minY = Math.min(minY, oy);
                            maxX = Math.max(maxX, ox + ow);
                            maxY = Math.max(maxY, oy + oh);
                        }
                        return {
                            minX: minX,
                            minY: minY,
                            maxX: maxX,
                            maxY: maxY
                        };
                    }
                    readonly property real canvasPadding: Kirigami.Units.largeSpacing * 2
                    readonly property real worldSpanW: Math.max(1920, (layoutBounds.maxX - layoutBounds.minX) + 640)
                    readonly property real worldSpanH: Math.max(1080, (layoutBounds.maxY - layoutBounds.minY) + 480)
                    readonly property real canvasScale: Math.min(0.14, Math.min(Math.max(1, width - canvasPadding * 2) / worldSpanW, Math.max(1, height - canvasPadding * 2) / worldSpanH))
                    readonly property real originOffsetX: (width - (layoutBounds.maxX - layoutBounds.minX) * canvasScale) * 0.5 - layoutBounds.minX * canvasScale
                    readonly property real originOffsetY: (height - (layoutBounds.maxY - layoutBounds.minY) * canvasScale) * 0.5 - layoutBounds.minY * canvasScale

                    function snapLogicalPosition(selfName, rawX, rawY, selfW, selfH) {
                        const snapDist = 48;
                        let bestX = Math.round(rawX);
                        let bestY = Math.round(rawY);
                        let bestDx = snapDist + 1;
                        let bestDy = snapDist + 1;
                        const list = root.controller.outputs;
                        for (let i = 0; i < list.length; ++i) {
                            const o = list[i];
                            if (String(o.name) === selfName) {
                                continue;
                            }
                            const ox = Number(o.x !== undefined ? o.x : 0);
                            const oy = Number(o.y !== undefined ? o.y : 0);
                            const ow = Math.max(320, Number(o.width !== undefined && o.width > 0 ? o.width : (o.pixelWidth !== undefined ? o.pixelWidth : 1920)));
                            const oh = Math.max(200, Number(o.height !== undefined && o.height > 0 ? o.height : (o.pixelHeight !== undefined ? o.pixelHeight : 1080)));
                            const xCandidates = [ox, ox + ow, ox - selfW, ox + ow - selfW];
                            for (let c = 0; c < xCandidates.length; ++c) {
                                const dx = Math.abs(rawX - xCandidates[c]);
                                if (dx < bestDx) {
                                    bestDx = dx;
                                    bestX = Math.round(xCandidates[c]);
                                }
                            }
                            const yCandidates = [oy, oy + oh, oy - selfH, oy + oh - selfH];
                            for (let c = 0; c < yCandidates.length; ++c) {
                                const dy = Math.abs(rawY - yCandidates[c]);
                                if (dy < bestDy) {
                                    bestDy = dy;
                                    bestY = Math.round(yCandidates[c]);
                                }
                            }
                        }
                        return {
                            x: bestX,
                            y: bestY
                        };
                    }

                    visible: root.controller.outputs.length > 0
                    Layout.fillWidth: true
                    Layout.leftMargin: Kirigami.Units.largeSpacing
                    Layout.rightMargin: Kirigami.Units.largeSpacing
                    implicitHeight: Kirigami.Units.gridUnit * 13
                    radius: Kirigami.Units.cornerRadius
                    color: Qt.alpha(Kirigami.Theme.backgroundColor, 0.7)
                    border.width: 1
                    border.color: Qt.alpha(Kirigami.Theme.textColor, 0.16)
                    clip: true

                    Repeater {
                        model: root.controller.outputs

                        delegate: Rectangle {
                            id: monitorTile

                            required property var modelData

                            readonly property string tileName: modelData.name !== undefined ? String(modelData.name) : ""
                            readonly property bool tilePrimary: modelData.primary !== undefined ? Boolean(modelData.primary) : false
                            readonly property bool tileEnabled: modelData.enabled !== undefined ? Boolean(modelData.enabled) : true
                            readonly property string tileMirror: modelData.mirrorOf !== undefined ? String(modelData.mirrorOf) : ""
                            readonly property int logicalX: modelData.x !== undefined ? Number(modelData.x) : 0
                            readonly property int logicalY: modelData.y !== undefined ? Number(modelData.y) : 0
                            readonly property int logicalW: Math.max(320, modelData.width !== undefined && modelData.width > 0 ? Number(modelData.width) : (modelData.pixelWidth !== undefined ? Number(modelData.pixelWidth) : 1920))
                            readonly property int logicalH: Math.max(200, modelData.height !== undefined && modelData.height > 0 ? Number(modelData.height) : (modelData.pixelHeight !== undefined ? Number(modelData.pixelHeight) : 1080))
                            readonly property int tileHz: modelData.refreshMilliHz !== undefined ? Math.round(Number(modelData.refreshMilliHz) / 1000.0) : 60

                            property bool dragging: false
                            property int previewX: logicalX
                            property int previewY: logicalY

                            x: arrangementCanvas.originOffsetX + (dragging ? previewX : logicalX) * arrangementCanvas.canvasScale
                            y: arrangementCanvas.originOffsetY + (dragging ? previewY : logicalY) * arrangementCanvas.canvasScale
                            width: Math.max(1, Math.round(logicalW * arrangementCanvas.canvasScale))
                            height: Math.max(1, Math.round(logicalH * arrangementCanvas.canvasScale))
                            radius: Kirigami.Units.cornerRadius
                            clip: true
                            opacity: tileEnabled ? 1.0 : 0.45
                            z: dragging ? 10 : (tilePrimary ? 2 : 1)
                            color: dragging ? Qt.alpha(Kirigami.Theme.highlightColor, 0.35) : (tilePrimary ? Qt.alpha(Kirigami.Theme.highlightColor, 0.2) : Qt.alpha(Kirigami.Theme.alternateBackgroundColor, 0.9))
                            border.width: (tilePrimary || dragging) ? 2 : 1
                            border.color: (tilePrimary || dragging) ? Kirigami.Theme.highlightColor : Qt.alpha(Kirigami.Theme.textColor, 0.35)
                            Accessible.role: Accessible.Pane
                            Accessible.name: PhosphorI18n.i18n("Monitor %1 at %2, %3", tileName, logicalX, logicalY)

                            ColumnLayout {
                                anchors.centerIn: parent
                                width: Math.max(0, parent.width - Kirigami.Units.smallSpacing * 2)
                                spacing: Kirigami.Units.smallSpacing / 2

                                QQC2.Label {
                                    Layout.fillWidth: true
                                    horizontalAlignment: Text.AlignHCenter
                                    elide: Text.ElideRight
                                    textFormat: Text.PlainText
                                    font.bold: true
                                    text: monitorTile.tilePrimary ? PhosphorI18n.i18n("★ %1", monitorTile.tileName) : monitorTile.tileName
                                }

                                QQC2.Label {
                                    visible: monitorTile.height >= Kirigami.Units.gridUnit * 2.5
                                    Layout.fillWidth: true
                                    horizontalAlignment: Text.AlignHCenter
                                    elide: Text.ElideRight
                                    textFormat: Text.PlainText
                                    font: Kirigami.Theme.smallFont
                                    text: PhosphorI18n.i18n("%1×%2 @ %3 Hz", monitorTile.logicalW, monitorTile.logicalH, monitorTile.tileHz)
                                }

                                QQC2.Label {
                                    visible: monitorTile.height >= Kirigami.Units.gridUnit * 3.5
                                    Layout.fillWidth: true
                                    horizontalAlignment: Text.AlignHCenter
                                    elide: Text.ElideRight
                                    textFormat: Text.PlainText
                                    font: Kirigami.Theme.smallFont
                                    opacity: 0.78
                                    text: monitorTile.tileMirror.length > 0 ? PhosphorI18n.i18n("Mirrors %1", monitorTile.tileMirror) : PhosphorI18n.i18n("(%1, %2)", monitorTile.dragging ? monitorTile.previewX : monitorTile.logicalX, monitorTile.dragging ? monitorTile.previewY : monitorTile.logicalY)
                                }
                            }

                            MouseArea {
                                id: tileDragArea

                                property real startMouseX: 0
                                property real startMouseY: 0
                                property int startLogicalX: 0
                                property int startLogicalY: 0

                                anchors.fill: parent
                                preventStealing: true
                                cursorShape: monitorTile.dragging ? Qt.ClosedHandCursor : Qt.OpenHandCursor
                                onPressed: mouse => {
                                    const pt = mapToItem(arrangementCanvas, mouse.x, mouse.y);
                                    startMouseX = pt.x;
                                    startMouseY = pt.y;
                                    startLogicalX = monitorTile.logicalX;
                                    startLogicalY = monitorTile.logicalY;
                                    monitorTile.previewX = monitorTile.logicalX;
                                    monitorTile.previewY = monitorTile.logicalY;
                                    monitorTile.dragging = true;
                                }
                                onPositionChanged: mouse => {
                                    if (!monitorTile.dragging) {
                                        return;
                                    }
                                    const pt = mapToItem(arrangementCanvas, mouse.x, mouse.y);
                                    const scale = Math.max(0.01, arrangementCanvas.canvasScale);
                                    const rawX = startLogicalX + (pt.x - startMouseX) / scale;
                                    const rawY = startLogicalY + (pt.y - startMouseY) / scale;
                                    const snapped = arrangementCanvas.snapLogicalPosition(monitorTile.tileName, rawX, rawY, monitorTile.logicalW, monitorTile.logicalH);
                                    monitorTile.previewX = snapped.x;
                                    monitorTile.previewY = snapped.y;
                                }
                                onReleased: {
                                    if (!monitorTile.dragging) {
                                        return;
                                    }
                                    monitorTile.dragging = false;
                                    if (monitorTile.previewX !== monitorTile.logicalX || monitorTile.previewY !== monitorTile.logicalY) {
                                        root.controller.applyOutputPosition(monitorTile.tileName, monitorTile.previewX, monitorTile.previewY);
                                    }
                                }
                                onCanceled: monitorTile.dragging = false
                            }
                        }
                    }
                }

                RowLayout {
                    visible: root.controller.outputs.length > 0
                    Layout.fillWidth: true
                    Layout.leftMargin: Kirigami.Units.largeSpacing
                    Layout.rightMargin: Kirigami.Units.largeSpacing
                    spacing: Kirigami.Units.smallSpacing

                    QQC2.Label {
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        opacity: 0.78
                        text: PhosphorI18n.i18n("Drag a monitor tile to snap edges and update its live desktop position.")
                    }

                    QQC2.Button {
                        text: PhosphorI18n.i18n("Arrange horizontally")
                        icon.name: "view-split-left-right"
                        enabled: root.controller.ipcConnected && root.controller.outputs.length > 1
                        onClicked: root.controller.autoArrangeHorizontal()
                    }
                }
            }
        }

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Display profiles and new monitors")
            searchAnchor: "displayProfiles"

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                SettingsRow {
                    title: PhosphorI18n.i18n("Active display profile")
                    description: PhosphorI18n.i18n("Choose a named monitor layout profile or use the default saved outputs list.")

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 14
                        Accessible.name: PhosphorI18n.i18n("Active display profile")
                        textRole: "text"
                        valueRole: "value"
                        model: {
                            const items = [
                                {
                                    text: PhosphorI18n.i18n("Default (saved outputs)"),
                                    value: ""
                                }
                            ];
                            const profs = root.controller.displayProfiles;
                            let foundActive = root.controller.activeDisplayProfile.length === 0;
                            for (let i = 0; i < profs.length; ++i) {
                                const name = String(profs[i].name);
                                if (name === root.controller.activeDisplayProfile) {
                                    foundActive = true;
                                }
                                items.push({
                                    text: name,
                                    value: name
                                });
                            }
                            if (!foundActive) {
                                items.push({
                                    text: PhosphorI18n.i18n("%1 (missing)", root.controller.activeDisplayProfile),
                                    value: root.controller.activeDisplayProfile
                                });
                            }
                            return items;
                        }
                        storedValue: root.controller.activeDisplayProfile
                        onActivated: {
                            root.holdContentHeight();
                            root.controller.activeDisplayProfile = currentValue;
                        }
                    }
                }

                RowLayout {
                    Layout.fillWidth: true
                    Layout.leftMargin: Kirigami.Units.largeSpacing
                    Layout.rightMargin: Kirigami.Units.largeSpacing
                    spacing: Kirigami.Units.smallSpacing

                    QQC2.TextField {
                        id: profileNameField

                        Layout.fillWidth: true
                        Accessible.name: PhosphorI18n.i18n("New display profile name")
                        placeholderText: PhosphorI18n.i18n("Profile name (for example, Desk Dock or Laptop)")
                    }

                    QQC2.Button {
                        text: PhosphorI18n.i18n("Save profile")
                        icon.name: "document-save"
                        enabled: profileNameField.text.trim().length > 0
                        onClicked: {
                            root.holdContentHeight();
                            if (root.controller.saveDisplayProfile(profileNameField.text)) {
                                profileNameField.text = "";
                            }
                        }
                    }
                }

                Repeater {
                    model: root.controller.displayProfiles

                    delegate: SettingsRow {
                        required property var modelData

                        readonly property string profName: modelData.name !== undefined ? String(modelData.name) : ""
                        readonly property int outCount: modelData.outputCount !== undefined ? Number(modelData.outputCount) : 0
                        readonly property bool isActive: root.controller.activeDisplayProfile === profName

                        title: isActive ? PhosphorI18n.i18n("%1 (active)", profName) : profName
                        description: outCount === 1 ? PhosphorI18n.i18n("1 saved output entry") : PhosphorI18n.i18n("%1 saved output entries", outCount)

                        RowLayout {
                            spacing: Kirigami.Units.smallSpacing

                            QQC2.Button {
                                text: PhosphorI18n.i18n("Use")
                                enabled: !isActive
                                Accessible.name: PhosphorI18n.i18n("Use display profile %1", profName)
                                onClicked: {
                                    root.holdContentHeight();
                                    root.controller.activeDisplayProfile = profName;
                                }
                            }

                            QQC2.Button {
                                text: PhosphorI18n.i18n("Remove")
                                icon.name: "list-remove"
                                Accessible.name: PhosphorI18n.i18n("Remove display profile %1", profName)
                                onClicked: {
                                    root.holdContentHeight();
                                    root.controller.removeDisplayProfile(profName);
                                }
                            }
                        }
                    }
                }

                SettingsRow {
                    advancedOnly: true
                    advancedMode: root.settingsApp.registry.showAdvanced
                    title: PhosphorI18n.i18n("New monitor placement")
                    description: PhosphorI18n.i18n("Where Phosphor places a newly connected monitor with no saved configuration.")

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("New monitor placement")
                        textRole: "text"
                        valueRole: "value"
                        model: [
                            {
                                text: PhosphorI18n.i18n("Right of existing"),
                                value: "right"
                            },
                            {
                                text: PhosphorI18n.i18n("Left of existing"),
                                value: "left"
                            },
                            {
                                text: PhosphorI18n.i18n("Above existing"),
                                value: "above"
                            },
                            {
                                text: PhosphorI18n.i18n("Below existing"),
                                value: "below"
                            },
                            {
                                text: PhosphorI18n.i18n("Mirror primary"),
                                value: "mirror-primary"
                            }
                        ]
                        storedValue: root.controller.fallbackPlacement
                        onActivated: root.controller.fallbackPlacement = currentValue
                    }
                }

                SettingsRow {
                    advancedOnly: true
                    advancedMode: root.settingsApp.registry.showAdvanced
                    title: PhosphorI18n.i18n("New monitor scale")
                    description: PhosphorI18n.i18n("Default scale factor for newly connected monitors without a saved entry.")

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("New monitor scale")
                        textRole: "text"
                        valueRole: "value"
                        model: {
                            const presets = [
                                {
                                    text: PhosphorI18n.i18n("Automatic"),
                                    value: "0"
                                },
                                {
                                    text: PhosphorI18n.i18n("100%"),
                                    value: "1"
                                },
                                {
                                    text: PhosphorI18n.i18n("125%"),
                                    value: "1.25"
                                },
                                {
                                    text: PhosphorI18n.i18n("150%"),
                                    value: "1.5"
                                },
                                {
                                    text: PhosphorI18n.i18n("175%"),
                                    value: "1.75"
                                },
                                {
                                    text: PhosphorI18n.i18n("200%"),
                                    value: "2"
                                }
                            ];
                            const cur = root.controller.fallbackScale <= 0 ? "0" : String(root.controller.fallbackScale);
                            let matched = false;
                            for (let i = 0; i < presets.length; ++i) {
                                if (presets[i].value === cur) {
                                    matched = true;
                                    break;
                                }
                            }
                            if (!matched) {
                                presets.push({
                                    text: PhosphorI18n.i18n("%1%", Math.round(root.controller.fallbackScale * 100)),
                                    value: cur
                                });
                            }
                            return presets;
                        }
                        storedValue: root.controller.fallbackScale <= 0 ? "0" : String(root.controller.fallbackScale)
                        onActivated: root.controller.fallbackScale = Number(currentValue)
                    }
                }

                SettingsRow {
                    advancedOnly: true
                    advancedMode: root.settingsApp.registry.showAdvanced
                    title: PhosphorI18n.i18n("New monitor VRR")
                    description: PhosphorI18n.i18n("Default VRR override for newly connected monitors.")

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("New monitor VRR")
                        textRole: "text"
                        valueRole: "value"
                        model: [
                            {
                                text: PhosphorI18n.i18n("Inherit global"),
                                value: "inherit"
                            },
                            {
                                text: PhosphorI18n.i18n("Off"),
                                value: "off"
                            },
                            {
                                text: PhosphorI18n.i18n("Fullscreen"),
                                value: "fullscreen"
                            },
                            {
                                text: PhosphorI18n.i18n("On-demand"),
                                value: "on-demand"
                            },
                            {
                                text: PhosphorI18n.i18n("Always on"),
                                value: "on"
                            }
                        ]
                        storedValue: root.controller.fallbackVrr
                        onActivated: root.controller.fallbackVrr = currentValue
                    }
                }

                SettingsRow {
                    advancedOnly: true
                    advancedMode: root.settingsApp.registry.showAdvanced
                    title: PhosphorI18n.i18n("New monitor HDR")
                    description: PhosphorI18n.i18n("Default HDR setting for newly connected HDR-capable monitors.")

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("New monitor HDR")
                        textRole: "text"
                        valueRole: "value"
                        model: [
                            {
                                text: PhosphorI18n.i18n("Inherit global"),
                                value: "inherit"
                            },
                            {
                                text: PhosphorI18n.i18n("On"),
                                value: "on"
                            },
                            {
                                text: PhosphorI18n.i18n("Off"),
                                value: "off"
                            }
                        ]
                        storedValue: root.controller.fallbackHdr
                        onActivated: root.controller.fallbackHdr = currentValue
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
                    onClicked: {
                        root.holdContentHeight();
                        root.controller.refreshOutputs();
                    }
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
                        readonly property bool outputPrimary: modelData.primary !== undefined ? Boolean(modelData.primary) : false
                        readonly property string outputMirrorOf: modelData.mirrorOf !== undefined ? String(modelData.mirrorOf) : ""
                        readonly property string outputVrrOverride: modelData.vrrOverride !== undefined ? String(modelData.vrrOverride) : "inherit"
                        readonly property string outputDirectScanout: modelData.directScanoutOverride !== undefined ? String(modelData.directScanoutOverride) : "inherit"
                        readonly property string outputVfrOverride: modelData.vfrOverride !== undefined ? String(modelData.vfrOverride) : "inherit"
                        readonly property string outputIccProfile: modelData.iccProfile !== undefined ? String(modelData.iccProfile) : ""
                        readonly property string outputColorSpace: modelData.colorSpace !== undefined && String(modelData.colorSpace).length > 0 ? String(modelData.colorSpace) : "srgb"
                        readonly property int outputBitDepth: modelData.bitDepth !== undefined ? Number(modelData.bitDepth) : 8
                        readonly property real outputHdrMinLum: modelData.hdrMinLuminanceNits !== undefined ? Number(modelData.hdrMinLuminanceNits) : 0.0
                        readonly property real outputHdrMaxLum: modelData.hdrMaxLuminanceNits !== undefined ? Number(modelData.hdrMaxLuminanceNits) : 0.0
                        readonly property bool outputNightLight: modelData.nightLight !== undefined ? Boolean(modelData.nightLight) : true
                        readonly property bool hdrCapable: modelData.hdrCapable !== undefined ? Boolean(modelData.hdrCapable) : false
                        readonly property bool hdrEnabled: modelData.hdrEnabled !== undefined ? Boolean(modelData.hdrEnabled) : false
                        readonly property real outputSdrNits: modelData.sdrBrightnessNits !== undefined ? Number(modelData.sdrBrightnessNits) : 200.0
                        readonly property var mirrorOptions: {
                            const opts = [
                                {
                                    text: PhosphorI18n.i18n("Independent (no mirror)"),
                                    value: ""
                                }
                            ];
                            const list = root.controller.outputs;
                            for (let i = 0; i < list.length; ++i) {
                                const n = String(list[i].name);
                                if (n.length > 0 && n !== outputName) {
                                    opts.push({
                                        text: PhosphorI18n.i18n("Mirror %1", n),
                                        value: n
                                    });
                                }
                            }
                            return opts;
                        }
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
                                    mirrorCombo.revertToStoredValue();
                                    vrrOverrideCombo.revertToStoredValue();
                                    directScanoutCombo.revertToStoredValue();
                                    vfrOverrideCombo.revertToStoredValue();
                                    colorSpaceCombo.revertToStoredValue();
                                    bitDepthCombo.revertToStoredValue();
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
                                    text: outputDelegate.outputPrimary ? PhosphorI18n.i18n("Primary") : PhosphorI18n.i18n("Set primary")
                                    icon.name: "rating"
                                    enabled: !outputDelegate.outputPrimary
                                    Accessible.name: PhosphorI18n.i18n("Set %1 as primary output", outputName)
                                    onClicked: {
                                        root.holdContentHeight();
                                        root.controller.applyOutputPrimary(outputName);
                                    }
                                }

                                QQC2.Button {
                                    text: PhosphorI18n.i18n("Save to config")
                                    icon.name: "document-save"
                                    Accessible.name: PhosphorI18n.i18n("Save configuration for output %1", outputName)
                                    onClicked: {
                                        root.holdContentHeight();
                                        root.controller.saveOutputConfig(outputName);
                                    }
                                }

                                SettingsSwitch {
                                    checked: outputEnabled
                                    accessibleName: PhosphorI18n.i18n("Enable output %1", outputName)
                                    onToggled: newValue => {
                                        root.holdContentHeight();
                                        root.controller.applyOutputEnabled(outputName, newValue);
                                    }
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
                                        root.holdContentHeight();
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
                                        root.holdContentHeight();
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
                                            root.holdContentHeight();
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
                                onActivated: {
                                    root.holdContentHeight();
                                    root.controller.applyOutputTransform(outputName, currentValue);
                                }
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
                                    onValueModified: newValue => {
                                        root.holdContentHeight();
                                        root.controller.applyOutputPosition(outputName, newValue, posYSpin.value);
                                    }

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
                                    onValueModified: newValue => {
                                        root.holdContentHeight();
                                        root.controller.applyOutputPosition(outputName, posXSpin.value, newValue);
                                    }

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
                                onToggled: newValue => {
                                    root.holdContentHeight();
                                    root.controller.applyOutputHdr(outputName, newValue);
                                }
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
                                onValueModified: newValue => {
                                    root.holdContentHeight();
                                    root.controller.applyOutputSdrBrightness(outputName, newValue);
                                }

                                Binding on value {
                                    value: Math.round(outputDelegate.outputSdrNits)
                                    when: !outSdrSpin.editing
                                    restoreMode: Binding.RestoreNone
                                }
                            }
                        }

                        SettingsRow {
                            visible: outputDelegate.mirrorOptions.length > 1
                            title: PhosphorI18n.i18n("Mirroring")
                            description: PhosphorI18n.i18n("Clone another output onto %1 instead of extending the desktop.", outputName)

                            WideComboBox {
                                id: mirrorCombo

                                width: Kirigami.Units.gridUnit * 14
                                Accessible.name: PhosphorI18n.i18n("Mirror source for %1", outputName)
                                textRole: "text"
                                valueRole: "value"
                                model: outputDelegate.mirrorOptions
                                storedValue: outputDelegate.outputMirrorOf
                                onActivated: {
                                    root.holdContentHeight();
                                    root.controller.applyOutputMirror(outputName, currentValue);
                                }
                            }
                        }

                        SettingsRow {
                            advancedOnly: true
                            advancedMode: root.settingsApp.registry.showAdvanced
                            title: PhosphorI18n.i18n("Per-output VRR")
                            description: PhosphorI18n.i18n("Override the global variable refresh rate mode on %1.", outputName)

                            WideComboBox {
                                id: vrrOverrideCombo

                                width: Kirigami.Units.gridUnit * 12
                                Accessible.name: PhosphorI18n.i18n("Variable refresh rate override for %1", outputName)
                                textRole: "text"
                                valueRole: "value"
                                model: [
                                    {
                                        text: PhosphorI18n.i18n("Inherit global"),
                                        value: "inherit"
                                    },
                                    {
                                        text: PhosphorI18n.i18n("Off"),
                                        value: "off"
                                    },
                                    {
                                        text: PhosphorI18n.i18n("Fullscreen"),
                                        value: "fullscreen"
                                    },
                                    {
                                        text: PhosphorI18n.i18n("On-demand"),
                                        value: "on-demand"
                                    },
                                    {
                                        text: PhosphorI18n.i18n("Always on"),
                                        value: "on"
                                    }
                                ]
                                storedValue: outputDelegate.outputVrrOverride
                                onActivated: {
                                    root.holdContentHeight();
                                    root.controller.applyOutputVrr(outputName, currentValue);
                                }
                            }
                        }

                        SettingsRow {
                            advancedOnly: true
                            advancedMode: root.settingsApp.registry.showAdvanced
                            title: PhosphorI18n.i18n("Per-output direct scanout")
                            description: PhosphorI18n.i18n("Override fullscreen direct scanout on %1.", outputName)

                            WideComboBox {
                                id: directScanoutCombo

                                width: Kirigami.Units.gridUnit * 12
                                Accessible.name: PhosphorI18n.i18n("Direct scanout override for %1", outputName)
                                textRole: "text"
                                valueRole: "value"
                                model: [
                                    {
                                        text: PhosphorI18n.i18n("Inherit global"),
                                        value: "inherit"
                                    },
                                    {
                                        text: PhosphorI18n.i18n("On"),
                                        value: "on"
                                    },
                                    {
                                        text: PhosphorI18n.i18n("Off"),
                                        value: "off"
                                    }
                                ]
                                storedValue: outputDelegate.outputDirectScanout
                                onActivated: {
                                    root.holdContentHeight();
                                    root.controller.applyOutputDirectScanout(outputName, currentValue);
                                }
                            }
                        }

                        SettingsRow {
                            advancedOnly: true
                            advancedMode: root.settingsApp.registry.showAdvanced
                            title: PhosphorI18n.i18n("Per-output idle VFR")
                            description: PhosphorI18n.i18n("Override idle variable frame rate pacing on %1.", outputName)

                            WideComboBox {
                                id: vfrOverrideCombo

                                width: Kirigami.Units.gridUnit * 12
                                Accessible.name: PhosphorI18n.i18n("Idle VFR override for %1", outputName)
                                textRole: "text"
                                valueRole: "value"
                                model: [
                                    {
                                        text: PhosphorI18n.i18n("Inherit global"),
                                        value: "inherit"
                                    },
                                    {
                                        text: PhosphorI18n.i18n("On"),
                                        value: "on"
                                    },
                                    {
                                        text: PhosphorI18n.i18n("Off"),
                                        value: "off"
                                    }
                                ]
                                storedValue: outputDelegate.outputVfrOverride
                                onActivated: {
                                    root.holdContentHeight();
                                    root.controller.applyOutputVfr(outputName, currentValue);
                                }
                            }
                        }

                        SettingsRow {
                            advancedOnly: true
                            advancedMode: root.settingsApp.registry.showAdvanced
                            title: PhosphorI18n.i18n("Color space and bit depth")
                            description: PhosphorI18n.i18n("Target color gamut and output channel depth for %1.", outputName)

                            RowLayout {
                                spacing: Kirigami.Units.smallSpacing

                                WideComboBox {
                                    id: colorSpaceCombo

                                    Layout.preferredWidth: Kirigami.Units.gridUnit * 10
                                    Accessible.name: PhosphorI18n.i18n("Color space for %1", outputName)
                                    textRole: "text"
                                    valueRole: "value"
                                    model: [
                                        {
                                            text: PhosphorI18n.i18n("sRGB"),
                                            value: "srgb"
                                        },
                                        {
                                            text: PhosphorI18n.i18n("Display P3"),
                                            value: "display-p3"
                                        },
                                        {
                                            text: PhosphorI18n.i18n("BT.2020"),
                                            value: "bt2020"
                                        },
                                        {
                                            text: PhosphorI18n.i18n("scRGB"),
                                            value: "scrgb"
                                        },
                                        {
                                            text: PhosphorI18n.i18n("ICC profile"),
                                            value: "icc"
                                        }
                                    ]
                                    storedValue: outputDelegate.outputColorSpace
                                    onActivated: {
                                        root.holdContentHeight();
                                        root.controller.applyOutputColorManagement(outputName, outputDelegate.outputIccProfile, currentValue, outputDelegate.outputBitDepth, outputDelegate.outputHdrMinLum, outputDelegate.outputHdrMaxLum, outputDelegate.outputNightLight);
                                    }
                                }

                                WideComboBox {
                                    id: bitDepthCombo

                                    Layout.preferredWidth: Kirigami.Units.gridUnit * 6
                                    Accessible.name: PhosphorI18n.i18n("Bit depth for %1", outputName)
                                    textRole: "text"
                                    valueRole: "value"
                                    model: [
                                        {
                                            text: PhosphorI18n.i18n("8-bit"),
                                            value: "8"
                                        },
                                        {
                                            text: PhosphorI18n.i18n("10-bit"),
                                            value: "10"
                                        }
                                    ]
                                    storedValue: String(outputDelegate.outputBitDepth)
                                    onActivated: {
                                        root.holdContentHeight();
                                        root.controller.applyOutputColorManagement(outputName, outputDelegate.outputIccProfile, outputDelegate.outputColorSpace, Number(currentValue), outputDelegate.outputHdrMinLum, outputDelegate.outputHdrMaxLum, outputDelegate.outputNightLight);
                                    }
                                }
                            }
                        }

                        SettingsRow {
                            advancedOnly: true
                            advancedMode: root.settingsApp.registry.showAdvanced
                            title: PhosphorI18n.i18n("ICC profile")
                            description: outputDelegate.outputIccProfile.length > 0 ? outputDelegate.outputIccProfile : PhosphorI18n.i18n("Attach an ICC calibration file to %1.", outputName)

                            RowLayout {
                                spacing: Kirigami.Units.smallSpacing

                                QQC2.Button {
                                    text: PhosphorI18n.i18n("Choose ICC...")
                                    icon.name: "document-open"
                                    Accessible.name: PhosphorI18n.i18n("Choose ICC profile for %1", outputName)
                                    onClicked: root.openIccPicker(outputName, outputDelegate.modelData)
                                }

                                QQC2.Button {
                                    visible: outputDelegate.outputIccProfile.length > 0
                                    text: PhosphorI18n.i18n("Clear")
                                    icon.name: "edit-clear"
                                    Accessible.name: PhosphorI18n.i18n("Clear ICC profile for %1", outputName)
                                    onClicked: {
                                        root.holdContentHeight();
                                        root.controller.applyOutputColorManagement(outputName, "", "srgb", outputDelegate.outputBitDepth, outputDelegate.outputHdrMinLum, outputDelegate.outputHdrMaxLum, outputDelegate.outputNightLight);
                                    }
                                }
                            }
                        }

                        SettingsRow {
                            advancedOnly: true
                            advancedMode: root.settingsApp.registry.showAdvanced
                            title: PhosphorI18n.i18n("Allow night light on %1", outputName)
                            description: PhosphorI18n.i18n("Disable to bypass night light color temperature shifts on color-calibrated displays.")

                            SettingsSwitch {
                                checked: outputDelegate.outputNightLight
                                accessibleName: PhosphorI18n.i18n("Allow night light on %1", outputName)
                                onToggled: newValue => {
                                    root.holdContentHeight();
                                    root.controller.applyOutputColorManagement(outputName, outputDelegate.outputIccProfile, outputDelegate.outputColorSpace, outputDelegate.outputBitDepth, outputDelegate.outputHdrMinLum, outputDelegate.outputHdrMaxLum, newValue);
                                }
                            }
                        }

                        SettingsRow {
                            advancedOnly: true
                            advancedMode: root.settingsApp.registry.showAdvanced
                            title: PhosphorI18n.i18n("Custom display mode")
                            description: PhosphorI18n.i18n("Append a custom resolution and refresh rate to %1.", outputName)

                            RowLayout {
                                spacing: Kirigami.Units.smallSpacing

                                SettingsSpinBox {
                                    id: customWidthSpin

                                    from: root.controller.minCustomModeWidth
                                    to: root.controller.maxCustomModeWidth
                                    value: outputDelegate.pixelWidth > 0 ? outputDelegate.pixelWidth : 1920
                                    stepSize: 16
                                    editable: true
                                    unitText: PhosphorI18n.i18nc("width label", "W")
                                    accessibleName: PhosphorI18n.i18n("Custom mode width for %1", outputName)
                                }

                                SettingsSpinBox {
                                    id: customHeightSpin

                                    from: root.controller.minCustomModeHeight
                                    to: root.controller.maxCustomModeHeight
                                    value: outputDelegate.pixelHeight > 0 ? outputDelegate.pixelHeight : 1080
                                    stepSize: 16
                                    editable: true
                                    unitText: PhosphorI18n.i18nc("height label", "H")
                                    accessibleName: PhosphorI18n.i18n("Custom mode height for %1", outputName)
                                }

                                SettingsSpinBox {
                                    id: customHzSpin

                                    from: root.controller.minCustomModeHz
                                    to: root.controller.maxCustomModeHz
                                    value: 60
                                    stepSize: 1
                                    editable: true
                                    unitText: PhosphorI18n.i18nc("hertz unit suffix", "Hz")
                                    accessibleName: PhosphorI18n.i18n("Custom mode refresh rate for %1", outputName)
                                }

                                QQC2.Button {
                                    text: PhosphorI18n.i18n("Add mode")
                                    icon.name: "list-add"
                                    Accessible.name: PhosphorI18n.i18n("Add custom display mode for %1", outputName)
                                    onClicked: {
                                        root.holdContentHeight();
                                        root.controller.addOutputCustomMode(outputName, customWidthSpin.value, customHeightSpin.value, customHzSpin.value * 1000);
                                    }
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
                            onClicked: {
                                root.holdContentHeight();
                                root.controller.removeSavedOutput(index);
                            }
                        }
                    }
                }
            }
        }
    }
}
