// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Templates as T
import Phosphor.Design
import Phosphor.Style as Style
import org.phosphor.compositor.controlmodule

// The tab "Screen edges" of the page Gestures. The picture shows the action of each corner and each edge of the screen,
// and the row below it changes the selected one.
Column {
    id: root

    required property QtObject domain
    property string _selected: "topLeft"
    // `setting` is the name of the property of the domain. `x` and `y` are the place on the screen, from 0 to 1.
    readonly property var _places: [
        {
            "setting": "topLeft",
            "text": PhosphorI18n.i18n("Top left corner"),
            "x": 0,
            "y": 0
        },
        {
            "setting": "edgeTop",
            "text": PhosphorI18n.i18n("Top edge"),
            "x": 0.5,
            "y": 0
        },
        {
            "setting": "topRight",
            "text": PhosphorI18n.i18n("Top right corner"),
            "x": 1,
            "y": 0
        },
        {
            "setting": "edgeLeft",
            "text": PhosphorI18n.i18n("Left edge"),
            "x": 0,
            "y": 0.5
        },
        {
            "setting": "edgeRight",
            "text": PhosphorI18n.i18n("Right edge"),
            "x": 1,
            "y": 0.5
        },
        {
            "setting": "bottomLeft",
            "text": PhosphorI18n.i18n("Bottom left corner"),
            "x": 0,
            "y": 1
        },
        {
            "setting": "edgeBottom",
            "text": PhosphorI18n.i18n("Bottom edge"),
            "x": 0.5,
            "y": 1
        },
        {
            "setting": "bottomRight",
            "text": PhosphorI18n.i18n("Bottom right corner"),
            "x": 1,
            "y": 1
        }
    ]
    readonly property var _actions: [
        {
            "value": "none",
            "text": PhosphorI18n.i18nc("a gesture or an edge of the screen does nothing", "None")
        },
        {
            "value": "overview",
            "text": PhosphorI18n.i18n("Overview")
        },
        {
            "value": "workspace-next",
            "text": PhosphorI18n.i18n("Next workspace")
        },
        {
            "value": "workspace-prev",
            "text": PhosphorI18n.i18n("Previous workspace")
        },
        {
            "value": "lock",
            "text": PhosphorI18n.i18n("Lock screen")
        },
        {
            "value": "close",
            "text": PhosphorI18n.i18n("Close window")
        }
    ]

    function _actionText(action: string): string {
        return _actions.find(entry => entry.value === action)?.text ?? action;
    }

    spacing: Metrics.gapSection

    ExtensionPage {
        id: place

        tab: root
    }

    SettingSection {
        id: actionSection

        objectName: "sectionScreenEdgeAction"
        width: parent.width
        text: PhosphorI18n.i18n("Action")
        Component.onCompleted: place.registerSearchAnchor("screenEdgeActions", actionSection)

        Rectangle {
            width: parent.width
            height: 152
            radius: Metrics.radiusCard
            color: Theme.card

            Rectangle {
                id: screenFrame

                anchors.centerIn: parent
                width: 340
                height: 112
                radius: Metrics.radiusControl
                color: Theme.surface
                border.width: Metrics.lineWidth
                border.color: Theme.line

                Repeater {
                    model: root._places

                    T.AbstractButton {
                        id: edge

                        required property var modelData
                        readonly property string actionText: root._actionText(root.domain?.[modelData.setting] ?? "none")

                        objectName: "screenEdge:" + modelData.setting
                        // Three long texts do not overlap in the top and bottom rows.
                        width: Math.min(implicitWidth, (screenFrame.width - 4 * Metrics.space8) / 3)
                        x: Metrics.space8 + modelData.x * (screenFrame.width - width - 2 * Metrics.space8)
                        y: Metrics.space8 + modelData.y * (screenFrame.height - height - 2 * Metrics.space8)
                        implicitWidth: label.implicitWidth + 2 * Metrics.space12
                        implicitHeight: Metrics.targetMin
                        leftPadding: Metrics.space12
                        rightPadding: Metrics.space12
                        hoverEnabled: true
                        checked: root._selected === modelData.setting
                        onClicked: root._selected = modelData.setting

                        Accessible.role: Accessible.RadioButton
                        Accessible.name: PhosphorI18n.i18nc("a place on the screen and its action", "%1, %2", modelData.text, actionText)
                        Accessible.description: checked ? PhosphorI18n.i18n("Selected") : ""

                        background: Rectangle {
                            radius: Metrics.radiusControl
                            color: edge.checked ? Theme.tint(Theme.accent, 0.16) : edge.hovered ? Theme.track : Theme.field
                            border.width: edge.checked ? Metrics.focusWidth : Metrics.lineWidth
                            border.color: edge.checked ? Theme.accent : Theme.line

                            Behavior on color {
                                Tint {}
                            }

                            FocusRing {
                                target: edge
                                around: parent.radius
                            }
                        }

                        contentItem: Text {
                            id: label

                            horizontalAlignment: Text.AlignHCenter
                            verticalAlignment: Text.AlignVCenter
                            text: edge.actionText
                            textFormat: Text.PlainText
                            elide: Text.ElideRight
                            color: edge.checked ? Theme.text : Theme.muted
                            font.family: Metrics.fontUi
                            font.pixelSize: Metrics.textLabel
                            font.weight: edge.checked ? Metrics.weightStrong : Metrics.weightBody
                        }

                        Style.ToolTip {
                            visible: label.truncated && (edge.hovered || edge.visualFocus)
                            text: edge.actionText
                        }
                    }
                }
            }
        }

        SettingGroup {
            width: parent.width

            SettingRow {
                id: selectedRow

                objectName: "screenEdgeActionRow"
                text: root._places.find(entry => entry.setting === root._selected).text
                modified: actionList.value !== "none"
                onReset: root.domain[root._selected] = "none"

                ValueList {
                    id: actionList

                    objectName: "screenEdgeActionControl"
                    options: root._actions
                    value: root.domain?.[root._selected] ?? "none"
                    Accessible.name: selectedRow.text
                    onPicked: action => root.domain[root._selected] = action
                }
            }
        }
    }

    SettingSection {
        objectName: "sectionCornersAndEdges"
        width: parent.width
        text: PhosphorI18n.i18n("Corners and edges")

        SettingGroup {
            width: parent.width

            SliderRow {
                page: place
                anchor: "hotCornerDelayMs"
                text: PhosphorI18n.i18n("Activation delay")
                from: root.domain?.minHotCornerDelayMs ?? 0
                to: root.domain?.maxHotCornerDelayMs ?? 2000
                stepSize: 50
                suffix: PhosphorI18n.i18nc("unit, milliseconds", "ms")
                offText: PhosphorI18n.i18n("Off")
                value: root.domain?.hotCornerDelayMs ?? 150
                modified: value !== (root.domain?.defaults.hotCornerDelayMs ?? value)
                onReset: root.domain.hotCornerDelayMs = root.domain.defaults.hotCornerDelayMs
                onEdited: delay => root.domain.hotCornerDelayMs = delay
            }

            SliderRow {
                page: place
                anchor: "hotCornerBarrierPx"
                text: PhosphorI18n.i18n("Push distance")
                from: root.domain?.minHotCornerBarrierPx ?? 0
                to: root.domain?.maxHotCornerBarrierPx ?? 64
                stepSize: 2
                suffix: PhosphorI18n.i18nc("unit, pixels", "px")
                offText: PhosphorI18n.i18n("Off")
                value: root.domain?.hotCornerBarrierPx ?? 8
                modified: value !== (root.domain?.defaults.hotCornerBarrierPx ?? value)
                onReset: root.domain.hotCornerBarrierPx = root.domain.defaults.hotCornerBarrierPx
                onEdited: distance => root.domain.hotCornerBarrierPx = distance
            }
        }
    }

    SettingSection {
        objectName: "sectionDraggingToEdge"
        width: parent.width
        text: PhosphorI18n.i18n("Dragging to an edge")

        SettingGroup {
            width: parent.width

            SwitchRow {
                page: place
                anchor: "dndEdgeWorkspaceSwitch"
                text: PhosphorI18n.i18n("Switch workspace at edge")
                value: root.domain?.dndEdgeWorkspaceSwitch ?? true
                modified: !value
                onReset: root.domain.dndEdgeWorkspaceSwitch = true
                onEdited: on => root.domain.dndEdgeWorkspaceSwitch = on
            }

            SliderRow {
                page: place
                anchor: "dndEdgeDelayMs"
                text: PhosphorI18n.i18n("Switch delay")
                enabled: root.domain?.dndEdgeWorkspaceSwitch ?? true
                from: root.domain?.minDndEdgeDelayMs ?? 100
                to: root.domain?.maxDndEdgeDelayMs ?? 2000
                stepSize: 50
                suffix: PhosphorI18n.i18nc("unit, milliseconds", "ms")
                value: root.domain?.dndEdgeDelayMs ?? 450
                modified: value !== (root.domain?.defaults.dndEdgeDelayMs ?? value)
                onReset: root.domain.dndEdgeDelayMs = root.domain.defaults.dndEdgeDelayMs
                onEdited: delay => root.domain.dndEdgeDelayMs = delay
            }
        }
    }
}
