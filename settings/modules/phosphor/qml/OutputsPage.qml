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

    property bool _syncingSpinBoxes: false
    property string _liveActionErrorText: ""
    property string _profileNameDraft: ""

    readonly property var _vrrModeOptions: [
        {
            "text": PhosphorI18n.i18n("Off"),
            "value": "off"
        },
        {
            "text": PhosphorI18n.i18n("Fullscreen"),
            "value": "fullscreen"
        },
        {
            "text": PhosphorI18n.i18n("On-demand"),
            "value": "on-demand"
        },
        {
            "text": PhosphorI18n.i18n("Always on"),
            "value": "on"
        }
    ]

    readonly property var _optionalVrrOptions: [
        {
            "text": PhosphorI18n.i18n("Inherit global"),
            "value": "inherit"
        },
        {
            "text": PhosphorI18n.i18n("Off"),
            "value": "off"
        },
        {
            "text": PhosphorI18n.i18n("Fullscreen"),
            "value": "fullscreen"
        },
        {
            "text": PhosphorI18n.i18n("On-demand"),
            "value": "on-demand"
        },
        {
            "text": PhosphorI18n.i18n("Always on"),
            "value": "on"
        }
    ]

    readonly property var _optionalTriStateOptions: [
        {
            "text": PhosphorI18n.i18n("Inherit global"),
            "value": "inherit"
        },
        {
            "text": PhosphorI18n.i18n("On"),
            "value": "on"
        },
        {
            "text": PhosphorI18n.i18n("Off"),
            "value": "off"
        }
    ]

    readonly property var _fallbackPlacementOptions: [
        {
            "text": PhosphorI18n.i18n("Right of existing"),
            "value": "right"
        },
        {
            "text": PhosphorI18n.i18n("Left of existing"),
            "value": "left"
        },
        {
            "text": PhosphorI18n.i18n("Above existing"),
            "value": "above"
        },
        {
            "text": PhosphorI18n.i18n("Below existing"),
            "value": "below"
        },
        {
            "text": PhosphorI18n.i18n("Mirror primary"),
            "value": "mirror-primary"
        }
    ]

    readonly property var _transformOptions: [
        {
            "text": PhosphorI18n.i18n("Normal"),
            "value": "normal"
        },
        {
            "text": PhosphorI18n.i18n("90°"),
            "value": "90"
        },
        {
            "text": PhosphorI18n.i18n("180°"),
            "value": "180"
        },
        {
            "text": PhosphorI18n.i18n("270°"),
            "value": "270"
        },
        {
            "text": PhosphorI18n.i18n("Flipped"),
            "value": "flipped"
        },
        {
            "text": PhosphorI18n.i18n("Flipped 90°"),
            "value": "flipped-90"
        },
        {
            "text": PhosphorI18n.i18n("Flipped 180°"),
            "value": "flipped-180"
        },
        {
            "text": PhosphorI18n.i18n("Flipped 270°"),
            "value": "flipped-270"
        }
    ]

    readonly property var _displayProfileOptions: {
        const items = [
            {
                "text": PhosphorI18n.i18n("Default (saved outputs)"),
                "value": ""
            }
        ];
        const profs = root.controller.displayProfiles;
        let foundActive = root.controller.activeDisplayProfile.length === 0;
        for (let i = 0; i < profs.length; ++i) {
            const name = String(profs[i].name);
            if (name === root.controller.activeDisplayProfile)
                foundActive = true;
            items.push({
                "text": name,
                "value": name
            });
        }
        if (!foundActive) {
            items.push({
                "text": PhosphorI18n.i18n("%1 (missing)", root.controller.activeDisplayProfile),
                "value": root.controller.activeDisplayProfile
            });
        }
        return items;
    }

    readonly property var _fallbackScaleOptions: {
        const presets = [
            {
                "text": PhosphorI18n.i18n("Automatic"),
                "value": "0"
            },
            {
                "text": PhosphorI18n.i18n("100%"),
                "value": "1"
            },
            {
                "text": PhosphorI18n.i18n("125%"),
                "value": "1.25"
            },
            {
                "text": PhosphorI18n.i18n("150%"),
                "value": "1.5"
            },
            {
                "text": PhosphorI18n.i18n("175%"),
                "value": "1.75"
            },
            {
                "text": PhosphorI18n.i18n("200%"),
                "value": "2"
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
                "text": PhosphorI18n.i18n("%1%", Math.round(root.controller.fallbackScale * 100)),
                "value": cur
            });
        }
        return presets;
    }

    function _indexForValue(options: var, value: string): int {
        if (!options || options.length === 0)
            return -1;
        for (let i = 0; i < options.length; ++i) {
            if (String(options[i].value ?? "") === value)
                return i;
        }
        return 0;
    }

    function _syncSpinEditor(spin: Style.SpinBox, targetValue: int): void {
        const prev = root._syncingSpinBoxes;
        root._syncingSpinBoxes = true;
        try {
            spin.value = targetValue;
            const editor = spin.contentItem as TextInput;
            if (editor) {
                editor.text = spin.textFromValue(targetValue, spin.locale);
                editor.text = Qt.binding(() => spin.displayText);
            }
            spin.focus = false;
        } finally {
            root._syncingSpinBoxes = prev;
        }
    }

    function _rebindSpinEditor(spin: Style.SpinBox): void {
        const editor = spin.contentItem as TextInput;
        if (!editor)
            return;
        const expected = spin.textFromValue(spin.value, spin.locale);
        if (editor.text !== expected)
            editor.text = expected;
        editor.text = Qt.binding(() => spin.displayText);
    }

    function _submitDisplayProfile(): void {
        const trimmed = root._profileNameDraft.trim();
        if (trimmed.length === 0)
            return;
        root.holdContentHeight();
        if (root.controller.saveDisplayProfile(trimmed)) {
            root._profileNameDraft = "";
            profileNameField.text = "";
        }
    }

    pageMargin: 0
    contentWidth: width
    naturalContentHeight: pageColumn.implicitHeight + Metrics.space16

    Connections {
        target: root.controller

        function onLiveActionFinished(ok: bool, error: string): void {
            root._liveActionErrorText = ok ? "" : error;
        }

        function onOutputsChanged(): void {
            root.holdContentHeight();
        }

        function onValuesChanged(): void {
            const target = Math.round(root.controller.sdrBrightnessNits);
            if (!root._syncingSpinBoxes && !sdrBrightnessSpin._modifying && sdrBrightnessSpin.value !== target)
                root._syncSpinEditor(sdrBrightnessSpin, target);
        }

        function onDiscardResult(ok: bool): void {
            if (!ok)
                return;
            root._syncSpinEditor(sdrBrightnessSpin, Math.round(root.controller.sdrBrightnessNits));
            root._profileNameDraft = "";
            if (profileNameField.activeFocus) {
                profileNameField.text = "";
                profileNameField.focus = false;
            }
        }
    }

    Column {
        id: pageColumn

        objectName: "pageColumn"
        x: root.centeredContentX
        width: root.centeredContentWidth
        spacing: Metrics.gapSection

        SettingSection {
            id: displayPolicySection

            objectName: "sectionDisplayPolicy"
            text: PhosphorI18n.i18n("Display policy")

            SettingGroup {
                width: parent.width

                SettingRow {
                    id: vrrModeRow

                    objectName: "rowVrrMode"
                    text: PhosphorI18n.i18n("Variable refresh rate")
                    modified: root.controller.vrrMode !== "off"
                    onReset: root.controller.vrrMode = "off"

                    Component.onCompleted: root.registerSearchAnchor("vrrMode", vrrModeRow)
                    Component.onDestruction: root.unregisterSearchAnchor("vrrMode", vrrModeRow)

                    Style.ComboBox {
                        id: vrrModeCombo

                        readonly property int _targetIndex: root._indexForValue(root._vrrModeOptions, root.controller.vrrMode)

                        objectName: "vrrModeCombo"
                        implicitWidth: 180
                        Accessible.name: vrrModeRow.text
                        model: root._vrrModeOptions.map(o => o.text)
                        onModelChanged: {
                            if (!popup.visible && count > 0)
                                currentIndex = _targetIndex;
                        }
                        onActivated: index => {
                            if (index >= 0 && index < root._vrrModeOptions.length)
                                root.controller.vrrMode = String(root._vrrModeOptions[index].value);
                        }

                        Binding {
                            target: vrrModeCombo
                            property: "currentIndex"
                            value: vrrModeCombo._targetIndex
                            when: !vrrModeCombo.popup.visible
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: allowTearingRow

                    objectName: "rowAllowTearing"
                    text: PhosphorI18n.i18n("Allow tearing")
                    modified: root.controller.allowTearing
                    onReset: root.controller.allowTearing = false

                    Component.onCompleted: root.registerSearchAnchor("allowTearing", allowTearingRow)
                    Component.onDestruction: root.unregisterSearchAnchor("allowTearing", allowTearingRow)

                    Style.Switch {
                        id: allowTearingSwitch

                        objectName: "allowTearingSwitch"
                        Accessible.name: allowTearingRow.text
                        onToggled: root.controller.allowTearing = checked

                        Binding {
                            target: allowTearingSwitch
                            property: "checked"
                            value: root.controller.allowTearing
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: hdrRow

                    objectName: "rowHdr"
                    text: PhosphorI18n.i18n("HDR output")
                    modified: root.controller.hdr
                    onReset: root.controller.hdr = false

                    Component.onCompleted: root.registerSearchAnchor("hdr", hdrRow)
                    Component.onDestruction: root.unregisterSearchAnchor("hdr", hdrRow)

                    Style.Switch {
                        id: hdrSwitch

                        objectName: "hdrSwitch"
                        Accessible.name: hdrRow.text
                        onToggled: root.controller.hdr = checked

                        Binding {
                            target: hdrSwitch
                            property: "checked"
                            value: root.controller.hdr
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: sdrBrightnessRow

                    objectName: "rowSdrBrightness"
                    text: PhosphorI18n.i18n("SDR brightness in HDR")
                    modified: Math.round(root.controller.sdrBrightnessNits) !== 200
                    onReset: {
                        root.controller.sdrBrightnessNits = 200;
                        root._syncSpinEditor(sdrBrightnessSpin, 200);
                    }

                    Component.onCompleted: root.registerSearchAnchor("sdrBrightness", sdrBrightnessRow)
                    Component.onDestruction: root.unregisterSearchAnchor("sdrBrightness", sdrBrightnessRow)

                    Style.SpinBox {
                        id: sdrBrightnessSpin

                        property bool _modifying: false

                        objectName: "sdrBrightnessSpin"
                        from: root.controller.minSdrBrightnessNits
                        to: root.controller.maxSdrBrightnessNits
                        stepSize: 10
                        editable: true
                        suffix: PhosphorI18n.i18nc("luminance unit suffix", "nits")
                        Accessible.name: sdrBrightnessRow.text
                        onValueModified: {
                            if (root._syncingSpinBoxes)
                                return;
                            sdrBrightnessSpin._modifying = true;
                            try {
                                root.controller.sdrBrightnessNits = value;
                            } finally {
                                sdrBrightnessSpin._modifying = false;
                            }
                        }

                        Connections {
                            target: sdrBrightnessSpin.contentItem

                            function onEditingFinished(): void {
                                root._rebindSpinEditor(sdrBrightnessSpin);
                            }
                        }

                        Binding {
                            target: sdrBrightnessSpin
                            property: "value"
                            value: Math.round(root.controller.sdrBrightnessNits)
                            when: !sdrBrightnessSpin.activeFocus
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }
            }
        }

        SettingSection {
            id: arrangementSection

            objectName: "sectionMonitorArrangement"
            text: PhosphorI18n.i18n("Monitor arrangement")

            trailing: Style.Button {
                id: arrangeHorizontalButton

                objectName: "arrangeHorizontalButton"
                text: PhosphorI18n.i18n("Arrange horizontally")
                icon.name: "panes"
                enabled: root.controller.ipcConnected && root.controller.outputs.length > 1
                onClicked: root.controller.autoArrangeHorizontal()
            }

            Component.onCompleted: root.registerSearchAnchor("monitorArrangement", arrangementSection)
            Component.onDestruction: root.unregisterSearchAnchor("monitorArrangement", arrangementSection)

            SettingGroup {
                width: parent.width

                EmptyState {
                    id: arrangementEmptyState

                    objectName: "arrangementEmptyState"
                    width: parent.width
                    visible: root.controller.outputs.length === 0
                    iconName: "screen"
                    text: root.controller.ipcConnected ? PhosphorI18n.i18n("No outputs to arrange") : PhosphorI18n.i18n("Start a Phosphor session to arrange monitors visually")
                }

                Item {
                    visible: root.controller.outputs.length > 0
                    width: parent.width
                    implicitHeight: arrangementCol.implicitHeight + 2 * Metrics.space16

                    Column {
                        id: arrangementCol

                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: Metrics.space10

                        Rectangle {
                            id: arrangementCanvas

                            readonly property var layoutBounds: {
                                const list = root.controller.outputs;
                                if (!list || list.length === 0) {
                                    return {
                                        "minX": 0,
                                        "minY": 0,
                                        "maxX": 1920,
                                        "maxY": 1080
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
                                    "minX": minX,
                                    "minY": minY,
                                    "maxX": maxX,
                                    "maxY": maxY
                                };
                            }
                            readonly property real canvasPadding: Metrics.space16
                            readonly property real worldSpanW: Math.max(1920, (layoutBounds.maxX - layoutBounds.minX) + 640)
                            readonly property real worldSpanH: Math.max(1080, (layoutBounds.maxY - layoutBounds.minY) + 480)
                            readonly property real canvasScale: Math.min(0.14, Math.min(Math.max(1, width - canvasPadding * 2) / worldSpanW, Math.max(1, height - canvasPadding * 2) / worldSpanH))
                            readonly property real originOffsetX: (width - (layoutBounds.maxX - layoutBounds.minX) * canvasScale) * 0.5 - layoutBounds.minX * canvasScale
                            readonly property real originOffsetY: (height - (layoutBounds.maxY - layoutBounds.minY) * canvasScale) * 0.5 - layoutBounds.minY * canvasScale

                            function snapLogicalPosition(selfName: string, rawX: real, rawY: real, selfW: real, selfH: real): var {
                                const snapDist = 48;
                                let bestX = Math.round(rawX);
                                let bestY = Math.round(rawY);
                                let bestDx = snapDist + 1;
                                let bestDy = snapDist + 1;
                                const list = root.controller.outputs;
                                for (let i = 0; i < list.length; ++i) {
                                    const o = list[i];
                                    if (String(o.name) === selfName)
                                        continue;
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
                                bestX = Math.max(root.controller.minOutputPos, Math.min(root.controller.maxOutputPos, bestX));
                                bestY = Math.max(root.controller.minOutputPos, Math.min(root.controller.maxOutputPos, bestY));
                                return {
                                    "x": bestX,
                                    "y": bestY
                                };
                            }

                            objectName: "arrangementCanvas"
                            width: parent.width
                            implicitHeight: 220
                            height: implicitHeight
                            radius: Metrics.radiusControl
                            color: Theme.surface
                            border.width: Metrics.lineWidth
                            border.color: Theme.line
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

                                    objectName: "monitorTile:" + monitorTile.tileName
                                    x: arrangementCanvas.originOffsetX + (dragging ? previewX : logicalX) * arrangementCanvas.canvasScale
                                    y: arrangementCanvas.originOffsetY + (dragging ? previewY : logicalY) * arrangementCanvas.canvasScale
                                    width: Math.max(1, Math.round(logicalW * arrangementCanvas.canvasScale))
                                    height: Math.max(1, Math.round(logicalH * arrangementCanvas.canvasScale))
                                    radius: Metrics.radiusInner
                                    clip: true
                                    opacity: tileEnabled ? 1.0 : Theme.disabled
                                    z: dragging ? 10 : (tilePrimary ? 2 : 1)
                                    color: dragging ? Theme.tint(Theme.accent, 0.3) : (tilePrimary ? Theme.tint(Theme.accent, 0.16) : Theme.field)
                                    border.width: (tilePrimary || dragging) ? Metrics.focusWidth : Metrics.lineWidth
                                    border.color: (tilePrimary || dragging) ? Theme.accent : Theme.line
                                    Accessible.role: Accessible.Pane
                                    Accessible.name: PhosphorI18n.i18n("Monitor %1 at %2, %3", tileName, logicalX, logicalY)

                                    Column {
                                        id: tileLabelCol

                                        anchors.centerIn: parent
                                        width: Math.max(0, parent.width - 2 * Metrics.space8)
                                        spacing: Metrics.space2

                                        Row {
                                            anchors.horizontalCenter: parent.horizontalCenter
                                            spacing: Metrics.space4

                                            Icon {
                                                visible: monitorTile.tilePrimary
                                                anchors.verticalCenter: parent.verticalCenter
                                                name: "star"
                                                size: 12
                                                color: Theme.accent
                                            }

                                            Text {
                                                anchors.verticalCenter: parent.verticalCenter
                                                width: Math.min(implicitWidth, Math.max(0, tileLabelCol.width - (monitorTile.tilePrimary ? 12 + Metrics.space4 : 0)))
                                                text: monitorTile.tileName
                                                textFormat: Text.PlainText
                                                elide: Text.ElideRight
                                                color: Theme.text
                                                font.family: Metrics.fontMono
                                                font.pixelSize: Metrics.textLabel
                                                font.weight: Metrics.weightStrongMono
                                            }
                                        }

                                        Text {
                                            visible: monitorTile.height >= 48
                                            width: parent.width
                                            horizontalAlignment: Text.AlignHCenter
                                            elide: Text.ElideRight
                                            textFormat: Text.PlainText
                                            color: Theme.muted
                                            font.family: Metrics.fontMono
                                            font.pixelSize: Metrics.textCaption
                                            font.weight: Metrics.weightBody
                                            text: PhosphorI18n.i18n("%1×%2 @ %3 Hz", monitorTile.logicalW, monitorTile.logicalH, monitorTile.tileHz)
                                        }

                                        Text {
                                            visible: monitorTile.height >= 66
                                            width: parent.width
                                            horizontalAlignment: Text.AlignHCenter
                                            elide: Text.ElideRight
                                            textFormat: Text.PlainText
                                            color: Theme.muted
                                            font.family: Metrics.fontMono
                                            font.pixelSize: Metrics.textCaption
                                            font.weight: Metrics.weightBody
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
                                            if (!monitorTile.dragging)
                                                return;
                                            const pt = mapToItem(arrangementCanvas, mouse.x, mouse.y);
                                            const scale = Math.max(0.01, arrangementCanvas.canvasScale);
                                            const rawX = startLogicalX + (pt.x - startMouseX) / scale;
                                            const rawY = startLogicalY + (pt.y - startMouseY) / scale;
                                            const snapped = arrangementCanvas.snapLogicalPosition(monitorTile.tileName, rawX, rawY, monitorTile.logicalW, monitorTile.logicalH);
                                            monitorTile.previewX = snapped.x;
                                            monitorTile.previewY = snapped.y;
                                        }
                                        onReleased: {
                                            if (!monitorTile.dragging)
                                                return;
                                            monitorTile.dragging = false;
                                            if (monitorTile.previewX !== monitorTile.logicalX || monitorTile.previewY !== monitorTile.logicalY)
                                                root.controller.applyOutputPosition(monitorTile.tileName, monitorTile.previewX, monitorTile.previewY);
                                        }
                                        onCanceled: monitorTile.dragging = false
                                    }
                                }
                            }
                        }

                        Text {
                            width: parent.width
                            text: PhosphorI18n.i18n("Drag a monitor tile to snap edges and update its live desktop position.")
                            textFormat: Text.PlainText
                            wrapMode: Text.Wrap
                            color: Theme.muted
                            font.family: Metrics.fontUi
                            font.pixelSize: Metrics.textLabel
                            font.weight: Metrics.weightBody
                        }
                    }
                }
            }
        }

        SettingSection {
            id: displayProfilesSection

            objectName: "sectionDisplayProfiles"
            text: PhosphorI18n.i18n("Display profiles and new monitors")

            Component.onCompleted: root.registerSearchAnchor("displayProfiles", displayProfilesSection)
            Component.onDestruction: root.unregisterSearchAnchor("displayProfiles", displayProfilesSection)

            SettingGroup {
                width: parent.width

                SettingRow {
                    id: activeDisplayProfileRow

                    objectName: "rowActiveDisplayProfile"
                    text: PhosphorI18n.i18n("Active display profile")
                    modified: root.controller.activeDisplayProfile !== ""
                    onReset: {
                        root.holdContentHeight();
                        root.controller.activeDisplayProfile = "";
                    }

                    Style.ComboBox {
                        id: activeDisplayProfileCombo

                        readonly property int _targetIndex: root._indexForValue(root._displayProfileOptions, root.controller.activeDisplayProfile)

                        objectName: "activeDisplayProfileCombo"
                        implicitWidth: Math.min(240, Math.max(170, Math.round(pageColumn.width * 0.42)))
                        Accessible.name: activeDisplayProfileRow.text
                        model: root._displayProfileOptions.map(o => String(o.text ?? ""))
                        onModelChanged: {
                            if (!popup.visible && count > 0)
                                currentIndex = _targetIndex;
                        }
                        onActivated: index => {
                            if (index >= 0 && index < root._displayProfileOptions.length) {
                                root.holdContentHeight();
                                root.controller.activeDisplayProfile = String(root._displayProfileOptions[index].value);
                            }
                        }

                        Binding {
                            target: activeDisplayProfileCombo
                            property: "currentIndex"
                            value: activeDisplayProfileCombo._targetIndex
                            when: !activeDisplayProfileCombo.popup.visible
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: activeDisplayProfileCombo.popup
                            property: "width"
                            value: Math.max(activeDisplayProfileCombo.width, Math.min(300, pageColumn.width - 2 * Metrics.space8))
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: activeDisplayProfileCombo.popup
                            property: "x"
                            value: activeDisplayProfileCombo.width - activeDisplayProfileCombo.popup.width
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: activeDisplayProfileCombo.popup
                            property: "leftMargin"
                            value: Metrics.space8
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: activeDisplayProfileCombo.popup
                            property: "rightMargin"
                            value: Metrics.space8
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                Item {
                    width: parent.width
                    implicitHeight: Math.max(Metrics.rowHeight, profileSaveRow.implicitHeight + 2 * Metrics.space10)

                    Rectangle {
                        width: parent.width
                        height: Metrics.lineWidth
                        color: Theme.line
                    }

                    RowLayout {
                        id: profileSaveRow

                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: Metrics.gap

                        Style.TextField {
                            id: profileNameField

                            objectName: "profileNameField"
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            Layout.preferredHeight: Metrics.controlHeight
                            font.family: Metrics.fontUi
                            font.pixelSize: Metrics.textBody
                            Accessible.name: PhosphorI18n.i18n("New display profile name")
                            placeholderText: PhosphorI18n.i18n("Profile name (for example, Desk Dock or Laptop)")
                            onTextEdited: root._profileNameDraft = text
                            onAccepted: root._submitDisplayProfile()

                            Binding {
                                target: profileNameField
                                property: "text"
                                value: root._profileNameDraft
                                when: !profileNameField.activeFocus
                                restoreMode: Binding.RestoreNone
                            }
                        }

                        Style.Button {
                            id: saveProfileButton

                            objectName: "saveProfileButton"
                            text: PhosphorI18n.i18n("Save profile")
                            icon.name: "save"
                            enabled: root._profileNameDraft.trim().length > 0
                            onClicked: root._submitDisplayProfile()
                        }
                    }
                }

                Repeater {
                    model: root.controller.displayProfiles

                    delegate: Item {
                        id: profileRow

                        required property var modelData

                        readonly property string profName: modelData.name !== undefined ? String(modelData.name) : ""
                        readonly property int outCount: modelData.outputCount !== undefined ? Number(modelData.outputCount) : 0
                        readonly property bool isActive: root.controller.activeDisplayProfile === profName

                        objectName: "displayProfileRow"
                        width: parent.width
                        implicitHeight: Math.max(Metrics.rowHeight, profileInfoCol.implicitHeight + 2 * Metrics.space10)

                        Rectangle {
                            width: parent.width
                            height: Metrics.lineWidth
                            color: Theme.line
                        }

                        Column {
                            id: profileInfoCol

                            anchors.left: parent.left
                            anchors.right: profileActions.left
                            anchors.rightMargin: Metrics.space16
                            anchors.verticalCenter: parent.verticalCenter
                            spacing: Metrics.space2

                            Row {
                                spacing: Metrics.space8

                                Text {
                                    anchors.verticalCenter: parent.verticalCenter
                                    width: Math.min(implicitWidth, Math.max(0, profileInfoCol.width - (activeProfileChip.visible ? activeProfileChip.implicitWidth + Metrics.space8 : 0)))
                                    text: profileRow.profName
                                    textFormat: Text.PlainText
                                    elide: Text.ElideRight
                                    color: Theme.text
                                    font.family: Metrics.fontUi
                                    font.pixelSize: Metrics.textBody
                                    font.weight: Metrics.weightBody
                                }

                                Chip {
                                    id: activeProfileChip

                                    anchors.verticalCenter: parent.verticalCenter
                                    visible: profileRow.isActive
                                    text: PhosphorI18n.i18n("Active")
                                    tone: "accent"
                                }
                            }

                            Text {
                                width: parent.width
                                text: profileRow.outCount === 1 ? PhosphorI18n.i18n("1 saved output entry") : PhosphorI18n.i18n("%1 saved output entries", profileRow.outCount)
                                textFormat: Text.PlainText
                                elide: Text.ElideRight
                                color: Theme.muted
                                font.family: Metrics.fontUi
                                font.pixelSize: Metrics.textLabel
                                font.weight: Metrics.weightBody
                            }
                        }

                        Row {
                            id: profileActions

                            anchors.right: parent.right
                            anchors.verticalCenter: parent.verticalCenter
                            spacing: Metrics.gap

                            Style.Button {
                                objectName: "useDisplayProfileButton"
                                text: PhosphorI18n.i18n("Use")
                                enabled: !profileRow.isActive
                                Accessible.name: PhosphorI18n.i18n("Use display profile %1", profileRow.profName)
                                onClicked: {
                                    root.holdContentHeight();
                                    root.controller.activeDisplayProfile = profileRow.profName;
                                }
                            }

                            Style.Button {
                                objectName: "removeDisplayProfileButton"
                                text: PhosphorI18n.i18n("Remove")
                                icon.name: "minus"
                                Accessible.name: PhosphorI18n.i18n("Remove display profile %1", profileRow.profName)
                                onClicked: {
                                    root.holdContentHeight();
                                    root.controller.removeDisplayProfile(profileRow.profName);
                                }
                            }
                        }
                    }
                }

                SettingRow {
                    id: fallbackPlacementRow

                    objectName: "rowFallbackPlacement"
                    visible: root.settingsApp.registry.showAdvanced
                    text: PhosphorI18n.i18n("New monitor placement")
                    modified: root.controller.fallbackPlacement !== "right"
                    onReset: root.controller.fallbackPlacement = "right"

                    Style.ComboBox {
                        id: fallbackPlacementCombo

                        readonly property int _targetIndex: root._indexForValue(root._fallbackPlacementOptions, root.controller.fallbackPlacement)

                        objectName: "fallbackPlacementCombo"
                        implicitWidth: Math.min(200, Math.max(150, Math.round(pageColumn.width * 0.36)))
                        Accessible.name: fallbackPlacementRow.text
                        model: root._fallbackPlacementOptions.map(o => o.text)
                        onModelChanged: {
                            if (!popup.visible && count > 0)
                                currentIndex = _targetIndex;
                        }
                        onActivated: index => {
                            if (index >= 0 && index < root._fallbackPlacementOptions.length)
                                root.controller.fallbackPlacement = String(root._fallbackPlacementOptions[index].value);
                        }

                        Binding {
                            target: fallbackPlacementCombo
                            property: "currentIndex"
                            value: fallbackPlacementCombo._targetIndex
                            when: !fallbackPlacementCombo.popup.visible
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: fallbackScaleRow

                    objectName: "rowFallbackScale"
                    visible: root.settingsApp.registry.showAdvanced
                    text: PhosphorI18n.i18n("New monitor scale")
                    modified: root.controller.fallbackScale > 0
                    onReset: root.controller.fallbackScale = 0

                    Style.ComboBox {
                        id: fallbackScaleCombo

                        readonly property string _currentValue: root.controller.fallbackScale <= 0 ? "0" : String(root.controller.fallbackScale)
                        readonly property int _targetIndex: root._indexForValue(root._fallbackScaleOptions, _currentValue)

                        objectName: "fallbackScaleCombo"
                        implicitWidth: 160
                        Accessible.name: fallbackScaleRow.text
                        model: root._fallbackScaleOptions.map(o => o.text)
                        onModelChanged: {
                            if (!popup.visible && count > 0)
                                currentIndex = _targetIndex;
                        }
                        onActivated: index => {
                            if (index >= 0 && index < root._fallbackScaleOptions.length)
                                root.controller.fallbackScale = Number(root._fallbackScaleOptions[index].value);
                        }

                        Binding {
                            target: fallbackScaleCombo
                            property: "currentIndex"
                            value: fallbackScaleCombo._targetIndex
                            when: !fallbackScaleCombo.popup.visible
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: fallbackVrrRow

                    objectName: "rowFallbackVrr"
                    visible: root.settingsApp.registry.showAdvanced
                    text: PhosphorI18n.i18n("New monitor VRR")
                    modified: root.controller.fallbackVrr !== "inherit"
                    onReset: root.controller.fallbackVrr = "inherit"

                    Style.ComboBox {
                        id: fallbackVrrCombo

                        readonly property int _targetIndex: root._indexForValue(root._optionalVrrOptions, root.controller.fallbackVrr)

                        objectName: "fallbackVrrCombo"
                        implicitWidth: 180
                        Accessible.name: fallbackVrrRow.text
                        model: root._optionalVrrOptions.map(o => o.text)
                        onModelChanged: {
                            if (!popup.visible && count > 0)
                                currentIndex = _targetIndex;
                        }
                        onActivated: index => {
                            if (index >= 0 && index < root._optionalVrrOptions.length)
                                root.controller.fallbackVrr = String(root._optionalVrrOptions[index].value);
                        }

                        Binding {
                            target: fallbackVrrCombo
                            property: "currentIndex"
                            value: fallbackVrrCombo._targetIndex
                            when: !fallbackVrrCombo.popup.visible
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: fallbackHdrRow

                    objectName: "rowFallbackHdr"
                    visible: root.settingsApp.registry.showAdvanced
                    text: PhosphorI18n.i18n("New monitor HDR")
                    modified: root.controller.fallbackHdr !== "inherit"
                    onReset: root.controller.fallbackHdr = "inherit"

                    Style.ComboBox {
                        id: fallbackHdrCombo

                        readonly property int _targetIndex: root._indexForValue(root._optionalTriStateOptions, root.controller.fallbackHdr)

                        objectName: "fallbackHdrCombo"
                        implicitWidth: 180
                        Accessible.name: fallbackHdrRow.text
                        model: root._optionalTriStateOptions.map(o => o.text)
                        onModelChanged: {
                            if (!popup.visible && count > 0)
                                currentIndex = _targetIndex;
                        }
                        onActivated: index => {
                            if (index >= 0 && index < root._optionalTriStateOptions.length)
                                root.controller.fallbackHdr = String(root._optionalTriStateOptions[index].value);
                        }

                        Binding {
                            target: fallbackHdrCombo
                            property: "currentIndex"
                            value: fallbackHdrCombo._targetIndex
                            when: !fallbackHdrCombo.popup.visible
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }
            }
        }

        SettingSection {
            id: connectedOutputsSection

            objectName: "sectionConnectedOutputs"
            text: PhosphorI18n.i18n("Connected outputs")

            trailing: Style.Button {
                id: refreshOutputsButton

                objectName: "refreshOutputsButton"
                text: PhosphorI18n.i18n("Refresh outputs")
                icon.name: "restart"
                enabled: root.controller.ipcConnected
                onClicked: {
                    root.holdContentHeight();
                    root.controller.refreshOutputs();
                }
            }

            Component.onCompleted: root.registerSearchAnchor("connectedOutputs", connectedOutputsSection)
            Component.onDestruction: root.unregisterSearchAnchor("connectedOutputs", connectedOutputsSection)

            InlineMessage {
                id: liveActionError

                objectName: "liveActionErrorBanner"
                width: parent.width
                kind: "error"
                dismissable: true
                visible: root._liveActionErrorText.length > 0
                text: root._liveActionErrorText
                onDismissed: root._liveActionErrorText = ""
            }

            SettingGroup {
                visible: root.controller.outputs.length === 0
                width: parent.width

                EmptyState {
                    objectName: "connectedOutputsEmptyState"
                    width: parent.width
                    iconName: "screen"
                    text: root.controller.ipcConnected ? PhosphorI18n.i18n("No outputs reported") : PhosphorI18n.i18n("Start a Phosphor session to inspect live outputs")
                }
            }

            Repeater {
                model: root.controller.outputs

                delegate: SettingGroup {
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
                    readonly property real outputHdrMinLum: modelData.hdrMinLuminanceNits !== undefined ? Number(modelData.hdrMinLuminanceNits) : 0.0
                    readonly property real outputHdrMaxLum: modelData.hdrMaxLuminanceNits !== undefined ? Number(modelData.hdrMaxLuminanceNits) : 0.0
                    readonly property bool outputNightLight: modelData.nightLight !== undefined ? Boolean(modelData.nightLight) : true
                    readonly property bool hdrCapable: modelData.hdrCapable !== undefined ? Boolean(modelData.hdrCapable) : false
                    readonly property bool hdrEnabled: modelData.hdrEnabled !== undefined ? Boolean(modelData.hdrEnabled) : false
                    readonly property real outputSdrNits: modelData.sdrBrightnessNits !== undefined ? Number(modelData.sdrBrightnessNits) : 200.0

                    readonly property var mirrorOptions: {
                        const opts = [
                            {
                                "text": PhosphorI18n.i18n("Independent (no mirror)"),
                                "value": ""
                            }
                        ];
                        const list = root.controller.outputs;
                        for (let i = 0; i < list.length; ++i) {
                            const n = String(list[i].name);
                            if (n.length > 0 && n !== outputName) {
                                opts.push({
                                    "text": PhosphorI18n.i18n("Mirror %1", n),
                                    "value": n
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
                            if (w === pixelWidth && h === pixelHeight && r === refreshMilliHz)
                                matchedCurrent = true;
                            result.push({
                                "text": PhosphorI18n.i18n("%1 × %2 @ %3 Hz", w, h, hz),
                                "value": key,
                                "width": w,
                                "height": h,
                                "refreshMilliHz": r
                            });
                        }
                        if (!matchedCurrent && pixelWidth > 0 && pixelHeight > 0) {
                            const hz = (refreshMilliHz / 1000.0).toFixed(2);
                            result.unshift({
                                "text": PhosphorI18n.i18n("%1 × %2 @ %3 Hz", pixelWidth, pixelHeight, hz),
                                "value": pixelWidth + "x" + pixelHeight + "@" + refreshMilliHz,
                                "width": pixelWidth,
                                "height": pixelHeight,
                                "refreshMilliHz": refreshMilliHz
                            });
                        }
                        return result;
                    }
                    readonly property string currentModeKey: pixelWidth + "x" + pixelHeight + "@" + refreshMilliHz

                    property bool pendingScaleCommit: false
                    property real pendingScaleValue: 1.0

                    function _revertControls(): void {
                        outputEnabledSwitch.checked = outputDelegate.outputEnabled;
                        outputHdrSwitch.checked = outputDelegate.hdrEnabled;
                        outputNightLightSwitch.checked = outputDelegate.outputNightLight;
                        modeCombo.currentIndex = modeCombo._targetIndex;
                        transformCombo.currentIndex = transformCombo._targetIndex;
                        mirrorCombo.currentIndex = mirrorCombo._targetIndex;
                        vrrOverrideCombo.currentIndex = vrrOverrideCombo._targetIndex;
                        directScanoutCombo.currentIndex = directScanoutCombo._targetIndex;
                        vfrOverrideCombo.currentIndex = vfrOverrideCombo._targetIndex;
                        if (!scaleSlider.pressed)
                            scaleSlider.value = Math.round(outputDelegate.outputScale * 100);
                        root._syncSpinEditor(posXSpin, outputDelegate.posX);
                        root._syncSpinEditor(posYSpin, outputDelegate.posY);
                        root._syncSpinEditor(outSdrSpin, Math.round(outputDelegate.outputSdrNits));
                    }

                    objectName: "connectedOutputGroup:" + outputDelegate.outputName
                    width: parent.width

                    Connections {
                        target: root.controller

                        function onLiveActionFinished(ok: bool, _error: string): void {
                            if (!ok)
                                outputDelegate._revertControls();
                        }
                    }

                    Item {
                        width: parent.width
                        implicitHeight: Math.max(Metrics.rowHeight, headerInfoCol.implicitHeight + 2 * Metrics.space12)

                        Column {
                            id: headerInfoCol

                            anchors.left: parent.left
                            anchors.right: headerActions.left
                            anchors.rightMargin: Metrics.space16
                            anchors.verticalCenter: parent.verticalCenter
                            spacing: Metrics.space4

                            Row {
                                spacing: Metrics.space8

                                Text {
                                    anchors.verticalCenter: parent.verticalCenter
                                    width: Math.min(implicitWidth, Math.max(0, headerInfoCol.width - (primaryOutputChip.visible ? primaryOutputChip.implicitWidth + Metrics.space8 : 0)))
                                    text: outputDelegate.outputHardwareLabel.length > 0 ? PhosphorI18n.i18n("%1 (%2)", outputDelegate.outputName, outputDelegate.outputHardwareLabel) : outputDelegate.outputName
                                    textFormat: Text.PlainText
                                    elide: Text.ElideRight
                                    color: Theme.text
                                    font.family: Metrics.fontUi
                                    font.pixelSize: Metrics.textRow
                                    font.weight: Metrics.weightStrong
                                }

                                Chip {
                                    id: primaryOutputChip

                                    anchors.verticalCenter: parent.verticalCenter
                                    visible: outputDelegate.outputPrimary
                                    iconName: "star"
                                    text: PhosphorI18n.i18n("Primary")
                                    tone: "accent"
                                }
                            }

                            Text {
                                width: parent.width
                                text: PhosphorI18n.i18n("%1 × %2 @ %3 Hz, position (%4, %5)", outputDelegate.pixelWidth, outputDelegate.pixelHeight, (outputDelegate.refreshMilliHz / 1000.0).toFixed(2), outputDelegate.posX, outputDelegate.posY)
                                textFormat: Text.PlainText
                                elide: Text.ElideRight
                                color: Theme.muted
                                font.family: Metrics.fontMono
                                font.pixelSize: Metrics.textLabel
                                font.weight: Metrics.weightBody
                            }
                        }

                        Row {
                            id: headerActions

                            anchors.right: parent.right
                            anchors.verticalCenter: parent.verticalCenter
                            spacing: Metrics.gap

                            Style.Button {
                                objectName: "setPrimaryButton:" + outputDelegate.outputName
                                visible: !outputDelegate.outputPrimary
                                text: PhosphorI18n.i18n("Set primary")
                                icon.name: "star"
                                Accessible.name: PhosphorI18n.i18n("Set %1 as primary output", outputDelegate.outputName)
                                onClicked: {
                                    root.holdContentHeight();
                                    root.controller.applyOutputPrimary(outputDelegate.outputName);
                                }
                            }

                            Style.Button {
                                objectName: "saveOutputConfigButton:" + outputDelegate.outputName
                                text: PhosphorI18n.i18n("Save")
                                icon.name: "save"
                                Accessible.name: PhosphorI18n.i18n("Save configuration for output %1", outputDelegate.outputName)
                                onClicked: {
                                    root.holdContentHeight();
                                    root.controller.saveOutputConfig(outputDelegate.outputName);
                                }
                            }

                            Style.Switch {
                                id: outputEnabledSwitch

                                objectName: "outputEnabledSwitch:" + outputDelegate.outputName
                                anchors.verticalCenter: parent.verticalCenter
                                Accessible.name: PhosphorI18n.i18n("Enable output %1", outputDelegate.outputName)
                                onToggled: {
                                    root.holdContentHeight();
                                    root.controller.applyOutputEnabled(outputDelegate.outputName, checked);
                                }

                                Binding {
                                    target: outputEnabledSwitch
                                    property: "checked"
                                    value: outputDelegate.outputEnabled
                                    restoreMode: Binding.RestoreNone
                                }
                            }
                        }
                    }

                    SettingRow {
                        visible: outputDelegate.modeEntries.length > 0
                        text: PhosphorI18n.i18n("Resolution and refresh rate")

                        Style.ComboBox {
                            id: modeCombo

                            readonly property int _targetIndex: root._indexForValue(outputDelegate.modeEntries, outputDelegate.currentModeKey)

                            objectName: "outputModeCombo:" + outputDelegate.outputName
                            implicitWidth: Math.min(240, Math.max(170, Math.round(pageColumn.width * 0.42)))
                            Accessible.name: PhosphorI18n.i18n("Resolution and refresh rate for %1", outputDelegate.outputName)
                            model: outputDelegate.modeEntries.map(o => String(o.text ?? ""))
                            onModelChanged: {
                                if (!popup.visible && count > 0)
                                    currentIndex = _targetIndex;
                            }
                            onActivated: index => {
                                if (index >= 0 && index < outputDelegate.modeEntries.length) {
                                    const chosen = outputDelegate.modeEntries[index];
                                    root.holdContentHeight();
                                    root.controller.applyOutputMode(outputDelegate.outputName, chosen.width, chosen.height, chosen.refreshMilliHz);
                                }
                            }

                            Binding {
                                target: modeCombo
                                property: "currentIndex"
                                value: modeCombo._targetIndex
                                when: !modeCombo.popup.visible
                                restoreMode: Binding.RestoreNone
                            }

                            Binding {
                                target: modeCombo.popup
                                property: "width"
                                value: Math.max(modeCombo.width, Math.min(300, pageColumn.width - 2 * Metrics.space8))
                                restoreMode: Binding.RestoreNone
                            }

                            Binding {
                                target: modeCombo.popup
                                property: "x"
                                value: modeCombo.width - modeCombo.popup.width
                                restoreMode: Binding.RestoreNone
                            }

                            Binding {
                                target: modeCombo.popup
                                property: "leftMargin"
                                value: Metrics.space8
                                restoreMode: Binding.RestoreNone
                            }

                            Binding {
                                target: modeCombo.popup
                                property: "rightMargin"
                                value: Metrics.space8
                                restoreMode: Binding.RestoreNone
                            }
                        }
                    }

                    SettingRow {
                        text: PhosphorI18n.i18n("Scale")

                        Style.Slider {
                            id: scaleSlider

                            objectName: "outputScaleSlider:" + outputDelegate.outputName
                            from: root.controller.minOutputScalePercent
                            to: root.controller.maxOutputScalePercent
                            stepSize: 25
                            decimals: 0
                            suffix: "%"
                            Accessible.name: PhosphorI18n.i18n("Scale for %1", outputDelegate.outputName)
                            onMoved: {
                                if (!pressed) {
                                    root.holdContentHeight();
                                    root.controller.applyOutputScale(outputDelegate.outputName, Math.round(value) / 100.0);
                                } else {
                                    outputDelegate.pendingScaleValue = Math.round(value) / 100.0;
                                    outputDelegate.pendingScaleCommit = true;
                                }
                            }
                            onPressedChanged: {
                                if (!pressed && outputDelegate.pendingScaleCommit) {
                                    outputDelegate.pendingScaleCommit = false;
                                    root.holdContentHeight();
                                    root.controller.applyOutputScale(outputDelegate.outputName, outputDelegate.pendingScaleValue);
                                }
                            }

                            Binding {
                                target: scaleSlider
                                property: "value"
                                value: Math.round(outputDelegate.outputScale * 100)
                                when: !scaleSlider.pressed
                                restoreMode: Binding.RestoreNone
                            }
                        }
                    }

                    SettingRow {
                        text: PhosphorI18n.i18n("Transform")

                        Style.ComboBox {
                            id: transformCombo

                            readonly property int _targetIndex: root._indexForValue(root._transformOptions, outputDelegate.outputTransform)

                            objectName: "outputTransformCombo:" + outputDelegate.outputName
                            implicitWidth: 180
                            Accessible.name: PhosphorI18n.i18n("Transform for %1", outputDelegate.outputName)
                            model: root._transformOptions.map(o => o.text)
                            onModelChanged: {
                                if (!popup.visible && count > 0)
                                    currentIndex = _targetIndex;
                            }
                            onActivated: index => {
                                if (index >= 0 && index < root._transformOptions.length) {
                                    root.holdContentHeight();
                                    root.controller.applyOutputTransform(outputDelegate.outputName, String(root._transformOptions[index].value));
                                }
                            }

                            Binding {
                                target: transformCombo
                                property: "currentIndex"
                                value: transformCombo._targetIndex
                                when: !transformCombo.popup.visible
                                restoreMode: Binding.RestoreNone
                            }
                        }
                    }

                    SettingRow {
                        text: PhosphorI18n.i18n("Position")

                        Row {
                            spacing: Metrics.gap

                            Style.SpinBox {
                                id: posXSpin

                                objectName: "outputPosXSpin:" + outputDelegate.outputName
                                from: root.controller.minOutputPos
                                to: root.controller.maxOutputPos
                                stepSize: 10
                                editable: true
                                suffix: PhosphorI18n.i18nc("X coordinate unit", "X")
                                Accessible.name: PhosphorI18n.i18n("Horizontal position for %1", outputDelegate.outputName)
                                onValueModified: {
                                    if (root._syncingSpinBoxes)
                                        return;
                                    root.holdContentHeight();
                                    root.controller.applyOutputPosition(outputDelegate.outputName, value, posYSpin.value);
                                }

                                Connections {
                                    target: posXSpin.contentItem

                                    function onEditingFinished(): void {
                                        root._rebindSpinEditor(posXSpin);
                                    }
                                }

                                Binding {
                                    target: posXSpin
                                    property: "value"
                                    value: outputDelegate.posX
                                    when: !posXSpin.activeFocus
                                    restoreMode: Binding.RestoreNone
                                }
                            }

                            Style.SpinBox {
                                id: posYSpin

                                objectName: "outputPosYSpin:" + outputDelegate.outputName
                                from: root.controller.minOutputPos
                                to: root.controller.maxOutputPos
                                stepSize: 10
                                editable: true
                                suffix: PhosphorI18n.i18nc("Y coordinate unit", "Y")
                                Accessible.name: PhosphorI18n.i18n("Vertical position for %1", outputDelegate.outputName)
                                onValueModified: {
                                    if (root._syncingSpinBoxes)
                                        return;
                                    root.holdContentHeight();
                                    root.controller.applyOutputPosition(outputDelegate.outputName, posXSpin.value, value);
                                }

                                Connections {
                                    target: posYSpin.contentItem

                                    function onEditingFinished(): void {
                                        root._rebindSpinEditor(posYSpin);
                                    }
                                }

                                Binding {
                                    target: posYSpin
                                    property: "value"
                                    value: outputDelegate.posY
                                    when: !posYSpin.activeFocus
                                    restoreMode: Binding.RestoreNone
                                }
                            }
                        }
                    }

                    SettingRow {
                        visible: outputDelegate.hdrCapable
                        text: PhosphorI18n.i18n("Per-output HDR")

                        Style.Switch {
                            id: outputHdrSwitch

                            objectName: "outputHdrSwitch:" + outputDelegate.outputName
                            Accessible.name: PhosphorI18n.i18n("HDR for %1", outputDelegate.outputName)
                            onToggled: {
                                root.holdContentHeight();
                                root.controller.applyOutputHdr(outputDelegate.outputName, checked);
                            }

                            Binding {
                                target: outputHdrSwitch
                                property: "checked"
                                value: outputDelegate.hdrEnabled
                                restoreMode: Binding.RestoreNone
                            }
                        }
                    }

                    SettingRow {
                        visible: outputDelegate.hdrCapable
                        text: PhosphorI18n.i18n("Per-output SDR brightness")

                        Style.SpinBox {
                            id: outSdrSpin

                            objectName: "outputSdrSpin:" + outputDelegate.outputName
                            from: root.controller.minSdrBrightnessNits
                            to: root.controller.maxSdrBrightnessNits
                            stepSize: 10
                            editable: true
                            suffix: PhosphorI18n.i18nc("luminance unit suffix", "nits")
                            Accessible.name: PhosphorI18n.i18n("SDR brightness for %1", outputDelegate.outputName)
                            onValueModified: {
                                if (root._syncingSpinBoxes)
                                    return;
                                root.holdContentHeight();
                                root.controller.applyOutputSdrBrightness(outputDelegate.outputName, value);
                            }

                            Connections {
                                target: outSdrSpin.contentItem

                                function onEditingFinished(): void {
                                    root._rebindSpinEditor(outSdrSpin);
                                }
                            }

                            Binding {
                                target: outSdrSpin
                                property: "value"
                                value: Math.round(outputDelegate.outputSdrNits)
                                when: !outSdrSpin.activeFocus
                                restoreMode: Binding.RestoreNone
                            }
                        }
                    }

                    SettingRow {
                        visible: outputDelegate.mirrorOptions.length > 1
                        text: PhosphorI18n.i18n("Mirroring")

                        Style.ComboBox {
                            id: mirrorCombo

                            readonly property int _targetIndex: root._indexForValue(outputDelegate.mirrorOptions, outputDelegate.outputMirrorOf)

                            objectName: "outputMirrorCombo:" + outputDelegate.outputName
                            implicitWidth: Math.min(240, Math.max(170, Math.round(pageColumn.width * 0.42)))
                            Accessible.name: PhosphorI18n.i18n("Mirror source for %1", outputDelegate.outputName)
                            model: outputDelegate.mirrorOptions.map(o => String(o.text ?? ""))
                            onModelChanged: {
                                if (!popup.visible && count > 0)
                                    currentIndex = _targetIndex;
                            }
                            onActivated: index => {
                                if (index >= 0 && index < outputDelegate.mirrorOptions.length) {
                                    root.holdContentHeight();
                                    root.controller.applyOutputMirror(outputDelegate.outputName, String(outputDelegate.mirrorOptions[index].value));
                                }
                            }

                            Binding {
                                target: mirrorCombo
                                property: "currentIndex"
                                value: mirrorCombo._targetIndex
                                when: !mirrorCombo.popup.visible
                                restoreMode: Binding.RestoreNone
                            }

                            Binding {
                                target: mirrorCombo.popup
                                property: "width"
                                value: Math.max(mirrorCombo.width, Math.min(300, pageColumn.width - 2 * Metrics.space8))
                                restoreMode: Binding.RestoreNone
                            }

                            Binding {
                                target: mirrorCombo.popup
                                property: "x"
                                value: mirrorCombo.width - mirrorCombo.popup.width
                                restoreMode: Binding.RestoreNone
                            }

                            Binding {
                                target: mirrorCombo.popup
                                property: "leftMargin"
                                value: Metrics.space8
                                restoreMode: Binding.RestoreNone
                            }

                            Binding {
                                target: mirrorCombo.popup
                                property: "rightMargin"
                                value: Metrics.space8
                                restoreMode: Binding.RestoreNone
                            }
                        }
                    }

                    SettingRow {
                        visible: root.settingsApp.registry.showAdvanced
                        text: PhosphorI18n.i18n("Per-output VRR")

                        Style.ComboBox {
                            id: vrrOverrideCombo

                            readonly property int _targetIndex: root._indexForValue(root._optionalVrrOptions, outputDelegate.outputVrrOverride)

                            objectName: "outputVrrCombo:" + outputDelegate.outputName
                            implicitWidth: 180
                            Accessible.name: PhosphorI18n.i18n("Variable refresh rate override for %1", outputDelegate.outputName)
                            model: root._optionalVrrOptions.map(o => o.text)
                            onModelChanged: {
                                if (!popup.visible && count > 0)
                                    currentIndex = _targetIndex;
                            }
                            onActivated: index => {
                                if (index >= 0 && index < root._optionalVrrOptions.length) {
                                    root.holdContentHeight();
                                    root.controller.applyOutputVrr(outputDelegate.outputName, String(root._optionalVrrOptions[index].value));
                                }
                            }

                            Binding {
                                target: vrrOverrideCombo
                                property: "currentIndex"
                                value: vrrOverrideCombo._targetIndex
                                when: !vrrOverrideCombo.popup.visible
                                restoreMode: Binding.RestoreNone
                            }
                        }
                    }

                    SettingRow {
                        visible: root.settingsApp.registry.showAdvanced
                        text: PhosphorI18n.i18n("Per-output direct scanout")

                        Style.ComboBox {
                            id: directScanoutCombo

                            readonly property int _targetIndex: root._indexForValue(root._optionalTriStateOptions, outputDelegate.outputDirectScanout)

                            objectName: "outputDirectScanoutCombo:" + outputDelegate.outputName
                            implicitWidth: 180
                            Accessible.name: PhosphorI18n.i18n("Direct scanout override for %1", outputDelegate.outputName)
                            model: root._optionalTriStateOptions.map(o => o.text)
                            onModelChanged: {
                                if (!popup.visible && count > 0)
                                    currentIndex = _targetIndex;
                            }
                            onActivated: index => {
                                if (index >= 0 && index < root._optionalTriStateOptions.length) {
                                    root.holdContentHeight();
                                    root.controller.applyOutputDirectScanout(outputDelegate.outputName, String(root._optionalTriStateOptions[index].value));
                                }
                            }

                            Binding {
                                target: directScanoutCombo
                                property: "currentIndex"
                                value: directScanoutCombo._targetIndex
                                when: !directScanoutCombo.popup.visible
                                restoreMode: Binding.RestoreNone
                            }
                        }
                    }

                    SettingRow {
                        visible: root.settingsApp.registry.showAdvanced
                        text: PhosphorI18n.i18n("Per-output idle VFR")

                        Style.ComboBox {
                            id: vfrOverrideCombo

                            readonly property int _targetIndex: root._indexForValue(root._optionalTriStateOptions, outputDelegate.outputVfrOverride)

                            objectName: "outputVfrCombo:" + outputDelegate.outputName
                            implicitWidth: 180
                            Accessible.name: PhosphorI18n.i18n("Idle VFR override for %1", outputDelegate.outputName)
                            model: root._optionalTriStateOptions.map(o => o.text)
                            onModelChanged: {
                                if (!popup.visible && count > 0)
                                    currentIndex = _targetIndex;
                            }
                            onActivated: index => {
                                if (index >= 0 && index < root._optionalTriStateOptions.length) {
                                    root.holdContentHeight();
                                    root.controller.applyOutputVfr(outputDelegate.outputName, String(root._optionalTriStateOptions[index].value));
                                }
                            }

                            Binding {
                                target: vfrOverrideCombo
                                property: "currentIndex"
                                value: vfrOverrideCombo._targetIndex
                                when: !vfrOverrideCombo.popup.visible
                                restoreMode: Binding.RestoreNone
                            }
                        }
                    }

                    SettingRow {
                        visible: root.settingsApp.registry.showAdvanced
                        text: PhosphorI18n.i18n("Allow night light")

                        Style.Switch {
                            id: outputNightLightSwitch

                            objectName: "outputNightLightSwitch:" + outputDelegate.outputName
                            Accessible.name: PhosphorI18n.i18n("Allow night light on %1", outputDelegate.outputName)
                            onToggled: {
                                root.holdContentHeight();
                                root.controller.applyOutputColorManagement(outputDelegate.outputName, outputDelegate.outputHdrMinLum, outputDelegate.outputHdrMaxLum, checked);
                            }

                            Binding {
                                target: outputNightLightSwitch
                                property: "checked"
                                value: outputDelegate.outputNightLight
                                restoreMode: Binding.RestoreNone
                            }
                        }
                    }

                    Item {
                        visible: root.settingsApp.registry.showAdvanced
                        width: parent.width
                        implicitHeight: customModeCol.implicitHeight + 2 * Metrics.space12

                        Rectangle {
                            width: parent.width
                            height: Metrics.lineWidth
                            color: Theme.line
                        }

                        Column {
                            id: customModeCol

                            anchors.left: parent.left
                            anchors.right: parent.right
                            anchors.verticalCenter: parent.verticalCenter
                            spacing: Metrics.space8

                            Text {
                                width: parent.width
                                text: PhosphorI18n.i18n("Custom display mode")
                                textFormat: Text.PlainText
                                color: Theme.text
                                font.family: Metrics.fontUi
                                font.pixelSize: Metrics.textBody
                                font.weight: Metrics.weightBody
                            }

                            Flow {
                                width: parent.width
                                spacing: Metrics.gap

                                Style.SpinBox {
                                    id: customWidthSpin

                                    objectName: "customWidthSpin:" + outputDelegate.outputName
                                    from: root.controller.minCustomModeWidth
                                    to: root.controller.maxCustomModeWidth
                                    value: outputDelegate.pixelWidth > 0 ? outputDelegate.pixelWidth : 1920
                                    stepSize: 16
                                    editable: true
                                    suffix: PhosphorI18n.i18nc("width label", "W")
                                    Accessible.name: PhosphorI18n.i18n("Custom mode width for %1", outputDelegate.outputName)

                                    Connections {
                                        target: customWidthSpin.contentItem

                                        function onEditingFinished(): void {
                                            root._rebindSpinEditor(customWidthSpin);
                                        }
                                    }
                                }

                                Style.SpinBox {
                                    id: customHeightSpin

                                    objectName: "customHeightSpin:" + outputDelegate.outputName
                                    from: root.controller.minCustomModeHeight
                                    to: root.controller.maxCustomModeHeight
                                    value: outputDelegate.pixelHeight > 0 ? outputDelegate.pixelHeight : 1080
                                    stepSize: 16
                                    editable: true
                                    suffix: PhosphorI18n.i18nc("height label", "H")
                                    Accessible.name: PhosphorI18n.i18n("Custom mode height for %1", outputDelegate.outputName)

                                    Connections {
                                        target: customHeightSpin.contentItem

                                        function onEditingFinished(): void {
                                            root._rebindSpinEditor(customHeightSpin);
                                        }
                                    }
                                }

                                Style.SpinBox {
                                    id: customHzSpin

                                    objectName: "customHzSpin:" + outputDelegate.outputName
                                    from: root.controller.minCustomModeHz
                                    to: root.controller.maxCustomModeHz
                                    value: 60
                                    stepSize: 1
                                    editable: true
                                    suffix: PhosphorI18n.i18nc("hertz unit suffix", "Hz")
                                    Accessible.name: PhosphorI18n.i18n("Custom mode refresh rate for %1", outputDelegate.outputName)

                                    Connections {
                                        target: customHzSpin.contentItem

                                        function onEditingFinished(): void {
                                            root._rebindSpinEditor(customHzSpin);
                                        }
                                    }
                                }

                                Style.Button {
                                    objectName: "addCustomModeButton:" + outputDelegate.outputName
                                    text: PhosphorI18n.i18n("Add mode")
                                    icon.name: "plus"
                                    Accessible.name: PhosphorI18n.i18n("Add custom display mode for %1", outputDelegate.outputName)
                                    onClicked: {
                                        root.holdContentHeight();
                                        root.controller.addOutputCustomMode(outputDelegate.outputName, customWidthSpin.value, customHeightSpin.value, customHzSpin.value * 1000);
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }

        SettingSection {
            id: savedOutputsSection

            objectName: "sectionSavedOutputs"
            text: PhosphorI18n.i18n("Saved output configurations")

            Component.onCompleted: root.registerSearchAnchor("savedOutputs", savedOutputsSection)
            Component.onDestruction: root.unregisterSearchAnchor("savedOutputs", savedOutputsSection)

            SettingGroup {
                width: parent.width

                EmptyState {
                    objectName: "savedOutputsEmptyState"
                    width: parent.width
                    visible: root.controller.savedOutputs.length === 0
                    iconName: "save"
                    text: PhosphorI18n.i18n("No per-output entries saved. Use Save on a connected output and apply changes to persist it by EDID or connector name.")
                }

                Repeater {
                    model: root.controller.savedOutputs

                    delegate: Item {
                        id: savedRow

                        required property int index
                        required property var modelData

                        readonly property string entryName: modelData.name !== undefined ? String(modelData.name).trim() : ""
                        readonly property string entryMake: modelData.make !== undefined ? String(modelData.make).trim() : ""
                        readonly property string entryModel: modelData.model !== undefined ? String(modelData.model).trim() : ""
                        readonly property string entrySerial: modelData.serial !== undefined ? String(modelData.serial).trim() : ""
                        readonly property string hwLabel: [entryMake, entryModel].filter(s => s.length > 0).join(" ")
                        readonly property string matchLabel: {
                            if (entrySerial.length > 0)
                                return hwLabel.length > 0 ? PhosphorI18n.i18n("%1 (%2)", hwLabel, entrySerial) : entrySerial;
                            if (entryName.length > 0)
                                return hwLabel.length > 0 ? PhosphorI18n.i18n("%1 (%2)", entryName, hwLabel) : entryName;
                            return hwLabel;
                        }
                        readonly property bool hasMode: modelData.width !== undefined && modelData.height !== undefined
                        readonly property string summaryText: {
                            const scaleVal = modelData.scale !== undefined ? Number(modelData.scale) : 1.0;
                            const trVal = modelData.transform !== undefined ? String(modelData.transform) : "normal";
                            if (hasMode)
                                return PhosphorI18n.i18n("%1 × %2, scale %3, transform %4", Number(modelData.width), Number(modelData.height), scaleVal, trVal);
                            return PhosphorI18n.i18n("Scale %1, transform %2", scaleVal, trVal);
                        }

                        objectName: "savedOutputRow"
                        width: parent.width
                        implicitHeight: Math.max(Metrics.rowHeight, savedInfoCol.implicitHeight + 2 * Metrics.space10)

                        Rectangle {
                            width: parent.width
                            height: Metrics.lineWidth
                            color: Theme.line
                            visible: savedRow.index > 0
                        }

                        Column {
                            id: savedInfoCol

                            anchors.left: parent.left
                            anchors.right: removeSavedOutputButton.left
                            anchors.rightMargin: Metrics.space16
                            anchors.verticalCenter: parent.verticalCenter
                            spacing: Metrics.space2

                            Text {
                                width: parent.width
                                text: savedRow.matchLabel
                                textFormat: Text.PlainText
                                elide: Text.ElideRight
                                color: Theme.text
                                font.family: Metrics.fontUi
                                font.pixelSize: Metrics.textBody
                                font.weight: Metrics.weightBody
                            }

                            Text {
                                width: parent.width
                                text: savedRow.summaryText
                                textFormat: Text.PlainText
                                elide: Text.ElideRight
                                color: Theme.muted
                                font.family: Metrics.fontMono
                                font.pixelSize: Metrics.textLabel
                                font.weight: Metrics.weightBody
                            }
                        }

                        Style.Button {
                            id: removeSavedOutputButton

                            objectName: "removeSavedOutputButton"
                            anchors.right: parent.right
                            anchors.verticalCenter: parent.verticalCenter
                            text: PhosphorI18n.i18n("Remove")
                            icon.name: "minus"
                            Accessible.name: PhosphorI18n.i18n("Remove saved output configuration %1", savedRow.matchLabel)
                            onClicked: {
                                root.holdContentHeight();
                                root.controller.removeSavedOutput(savedRow.index);
                            }
                        }
                    }
                }
            }
        }
    }
}
