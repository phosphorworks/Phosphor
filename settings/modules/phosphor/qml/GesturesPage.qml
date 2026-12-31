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

    readonly property var swipeActionModel: [
        {
            "text": PhosphorI18n.i18n("None"),
            "value": "none"
        },
        {
            "text": PhosphorI18n.i18n("Switch workspace"),
            "value": "workspace-switch"
        },
        {
            "text": PhosphorI18n.i18n("Toggle overview"),
            "value": "overview"
        },
        {
            "text": PhosphorI18n.i18n("Pan scrolling strip"),
            "value": "scrolling-pan"
        }
    ]

    readonly property var gestureModel: [
        {
            "text": PhosphorI18n.i18n("Pinch in"),
            "value": "pinch:in"
        },
        {
            "text": PhosphorI18n.i18n("Pinch out"),
            "value": "pinch:out"
        },
        {
            "text": PhosphorI18n.i18n("Swipe left"),
            "value": "swipe:left"
        },
        {
            "text": PhosphorI18n.i18n("Swipe right"),
            "value": "swipe:right"
        },
        {
            "text": PhosphorI18n.i18n("Swipe up"),
            "value": "swipe:up"
        },
        {
            "text": PhosphorI18n.i18n("Swipe down"),
            "value": "swipe:down"
        }
    ]

    readonly property var hotCornerActionModel: [
        {
            "text": PhosphorI18n.i18n("None"),
            "value": "none"
        },
        {
            "text": PhosphorI18n.i18n("Toggle overview"),
            "value": "overview"
        },
        {
            "text": PhosphorI18n.i18n("Next workspace"),
            "value": "workspace-next"
        },
        {
            "text": PhosphorI18n.i18n("Previous workspace"),
            "value": "workspace-prev"
        },
        {
            "text": PhosphorI18n.i18n("Lock session"),
            "value": "lock"
        },
        {
            "text": PhosphorI18n.i18n("Close active window"),
            "value": "close"
        }
    ]

    function optionIndex(options: var, role: string, targetValue: string): int {
        if (!options)
            return -1;
        for (let i = 0; i < options.length; ++i) {
            const entry = options[i];
            if (entry && String(entry[role]) === targetValue)
                return i;
        }
        return -1;
    }

    function _syncSpinEditor(spin: Style.SpinBox): void {
        const editor = spin.contentItem as TextInput;
        if (!editor)
            return;
        editor.text = spin.textFromValue(spin.value, spin.locale);
        editor.text = Qt.binding(() => spin.displayText);
    }

    pageMargin: 0
    implicitWidth: Metrics.pageWidth
    implicitHeight: contentColumn.implicitHeight + Metrics.space24
    contentWidth: width
    naturalContentHeight: contentColumn.implicitHeight + Metrics.space24

    Component.onCompleted: {
        root.registerSearchAnchor("swipe3Horizontal", swipe3HorizontalRow);
        root.registerSearchAnchor("swipe3Vertical", swipe3VerticalRow);
        root.registerSearchAnchor("swipe4Horizontal", swipe4HorizontalRow);
        root.registerSearchAnchor("swipe4Vertical", swipe4VerticalRow);
        root.registerSearchAnchor("swipeDistancePx", swipeDistanceRow);
        root.registerSearchAnchor("gestureBindings", gestureBindingsSection);
        root.registerSearchAnchor("dndEdgeWorkspaceSwitch", dndEdgeRow);
        root.registerSearchAnchor("hotCorners", topLeftRow);
        root.registerSearchAnchor("screenEdges", edgeTopRow);
    }
    Component.onDestruction: {
        root.unregisterSearchAnchor("swipe3Horizontal", swipe3HorizontalRow);
        root.unregisterSearchAnchor("swipe3Vertical", swipe3VerticalRow);
        root.unregisterSearchAnchor("swipe4Horizontal", swipe4HorizontalRow);
        root.unregisterSearchAnchor("swipe4Vertical", swipe4VerticalRow);
        root.unregisterSearchAnchor("swipeDistancePx", swipeDistanceRow);
        root.unregisterSearchAnchor("gestureBindings", gestureBindingsSection);
        root.unregisterSearchAnchor("dndEdgeWorkspaceSwitch", dndEdgeRow);
        root.unregisterSearchAnchor("hotCorners", topLeftRow);
        root.unregisterSearchAnchor("screenEdges", edgeTopRow);
    }

    component OptionComboBox: Style.ComboBox {
        id: combo

        property string storedValue: ""
        property real popupMinWidth: 220

        textRole: "text"
        valueRole: "value"
        implicitWidth: Math.min(200, Math.max(150, Math.round(root.centeredContentWidth * 0.34)))
        onModelChanged: {
            if (!combo.popup.visible)
                combo.currentIndex = root.optionIndex(combo.model, combo.valueRole, combo.storedValue);
        }

        Binding {
            target: combo
            property: "currentIndex"
            value: root.optionIndex(combo.model, combo.valueRole, combo.storedValue)
            when: !combo.popup.visible
            restoreMode: Binding.RestoreNone
        }

        Binding {
            target: combo.popup
            property: "width"
            value: Math.max(combo.width, combo.popupMinWidth)
            restoreMode: Binding.RestoreNone
        }

        Binding {
            target: combo.popup
            property: "x"
            value: combo.width - combo.popup.width
            restoreMode: Binding.RestoreNone
        }

        Binding {
            target: combo.popup
            property: "leftMargin"
            value: Metrics.space8
            restoreMode: Binding.RestoreNone
        }

        Binding {
            target: combo.popup
            property: "rightMargin"
            value: Metrics.space8
            restoreMode: Binding.RestoreNone
        }
    }

    ColumnLayout {
        id: contentColumn

        objectName: "gesturesContentColumn"
        x: root.centeredContentX
        width: root.centeredContentWidth
        spacing: Metrics.gapSection

        SettingSection {
            Layout.fillWidth: true
            text: PhosphorI18n.i18n("Touchpad swipes")

            SettingGroup {
                width: parent.width

                SettingRow {
                    id: swipe3HorizontalRow

                    objectName: "gesturesSwipe3HorizontalRow"
                    text: PhosphorI18n.i18n("3-finger horizontal swipe")

                    OptionComboBox {
                        id: swipe3HorizontalCombo

                        objectName: "gesturesSwipe3HorizontalCombo"
                        Accessible.name: PhosphorI18n.i18n("3-finger horizontal swipe")
                        model: root.swipeActionModel
                        storedValue: root.controller.swipe3Horizontal
                        onActivated: root.controller.swipe3Horizontal = String(swipe3HorizontalCombo.currentValue)
                    }
                }

                SettingRow {
                    id: swipe3VerticalRow

                    objectName: "gesturesSwipe3VerticalRow"
                    text: PhosphorI18n.i18n("3-finger vertical swipe")

                    OptionComboBox {
                        id: swipe3VerticalCombo

                        objectName: "gesturesSwipe3VerticalCombo"
                        Accessible.name: PhosphorI18n.i18n("3-finger vertical swipe")
                        model: root.swipeActionModel
                        storedValue: root.controller.swipe3Vertical
                        onActivated: root.controller.swipe3Vertical = String(swipe3VerticalCombo.currentValue)
                    }
                }

                SettingRow {
                    id: swipe4HorizontalRow

                    objectName: "gesturesSwipe4HorizontalRow"
                    text: PhosphorI18n.i18n("4-finger horizontal swipe")

                    OptionComboBox {
                        id: swipe4HorizontalCombo

                        objectName: "gesturesSwipe4HorizontalCombo"
                        Accessible.name: PhosphorI18n.i18n("4-finger horizontal swipe")
                        model: root.swipeActionModel
                        storedValue: root.controller.swipe4Horizontal
                        onActivated: root.controller.swipe4Horizontal = String(swipe4HorizontalCombo.currentValue)
                    }
                }

                SettingRow {
                    id: swipe4VerticalRow

                    objectName: "gesturesSwipe4VerticalRow"
                    text: PhosphorI18n.i18n("4-finger vertical swipe")

                    OptionComboBox {
                        id: swipe4VerticalCombo

                        objectName: "gesturesSwipe4VerticalCombo"
                        Accessible.name: PhosphorI18n.i18n("4-finger vertical swipe")
                        model: root.swipeActionModel
                        storedValue: root.controller.swipe4Vertical
                        onActivated: root.controller.swipe4Vertical = String(swipe4VerticalCombo.currentValue)
                    }
                }

                SettingRow {
                    id: swipeDistanceRow

                    objectName: "gesturesSwipeDistanceRow"
                    text: PhosphorI18n.i18n("Swipe activation distance")

                    Style.Slider {
                        id: swipeDistanceSlider

                        objectName: "gesturesSwipeDistanceSlider"
                        from: root.controller.minSwipeDistancePx
                        to: root.controller.maxSwipeDistancePx
                        stepSize: 10
                        suffix: PhosphorI18n.i18nc("pixels unit suffix", "px")
                        Accessible.name: PhosphorI18n.i18n("Swipe activation distance")
                        onMoved: root.controller.swipeDistancePx = Math.round(swipeDistanceSlider.value)

                        Binding {
                            target: swipeDistanceSlider
                            property: "value"
                            value: root.controller.swipeDistancePx
                            when: !swipeDistanceSlider.pressed
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: invertHorizontalRow

                    objectName: "gesturesInvertHorizontalRow"
                    text: PhosphorI18n.i18n("Invert horizontal swipe")

                    Style.Switch {
                        id: invertHorizontalSwitch

                        objectName: "gesturesInvertHorizontalSwitch"
                        Accessible.name: PhosphorI18n.i18n("Invert horizontal swipe")
                        onToggled: root.controller.invertHorizontal = invertHorizontalSwitch.checked

                        Binding {
                            target: invertHorizontalSwitch
                            property: "checked"
                            value: root.controller.invertHorizontal
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: invertVerticalRow

                    objectName: "gesturesInvertVerticalRow"
                    text: PhosphorI18n.i18n("Invert vertical swipe")

                    Style.Switch {
                        id: invertVerticalSwitch

                        objectName: "gesturesInvertVerticalSwitch"
                        Accessible.name: PhosphorI18n.i18n("Invert vertical swipe")
                        onToggled: root.controller.invertVertical = invertVerticalSwitch.checked

                        Binding {
                            target: invertVerticalSwitch
                            property: "checked"
                            value: root.controller.invertVertical
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }
            }
        }

        SettingSection {
            id: gestureBindingsSection

            objectName: "gesturesBindingsSection"
            Layout.fillWidth: true
            text: PhosphorI18n.i18n("Actions for more gestures")

            SettingGroup {
                width: parent.width

                Item {
                    width: parent.width
                    implicitHeight: addGestureColumn.implicitHeight + 2 * Metrics.space10

                    ColumnLayout {
                        id: addGestureColumn

                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: Metrics.gap

                        RowLayout {
                            Layout.fillWidth: true
                            spacing: Metrics.gap

                            Style.ComboBox {
                                id: gestureWay

                                objectName: "gesturesWayCombo"
                                Layout.fillWidth: true
                                Accessible.name: PhosphorI18n.i18n("Gesture")
                                textRole: "text"
                                valueRole: "value"
                                model: root.gestureModel
                            }

                            Style.SpinBox {
                                id: gestureFingers

                                objectName: "gesturesFingersSpin"
                                // The input library reports two-finger motion as scrolling, not as a swipe.
                                from: String(gestureWay.currentValue).startsWith("swipe") ? 3 : 2
                                to: 5
                                value: 4
                                editable: true
                                suffix: PhosphorI18n.i18n("fingers")
                                Accessible.name: PhosphorI18n.i18n("Number of fingers")
                                onFromChanged: {
                                    if (gestureFingers.value < gestureFingers.from) {
                                        gestureFingers.value = gestureFingers.from;
                                        root._syncSpinEditor(gestureFingers);
                                    }
                                }

                                Connections {
                                    target: gestureFingers.contentItem

                                    function onEditingFinished(): void {
                                        root._syncSpinEditor(gestureFingers);
                                    }
                                }
                            }
                        }

                        RowLayout {
                            Layout.fillWidth: true
                            spacing: Metrics.gap

                            Style.ComboBox {
                                id: gestureAction

                                objectName: "gesturesActionCombo"
                                Layout.fillWidth: true
                                Accessible.name: PhosphorI18n.i18n("Action of the gesture")
                                textRole: "text"
                                valueRole: "value"
                                model: root.controller.availableActions
                                onModelChanged: {
                                    if (!gestureAction.popup.visible && gestureAction.currentIndex < 0 && gestureAction.count > 0)
                                        gestureAction.currentIndex = 0;
                                }
                            }

                            Style.Button {
                                id: addGestureButton

                                objectName: "gesturesAddBindingButton"
                                text: PhosphorI18n.i18n("Add")
                                icon.name: "plus"
                                enabled: gestureAction.currentIndex >= 0
                                Accessible.name: PhosphorI18n.i18n("Add the gesture")
                                onClicked: {
                                    root.holdContentHeight();
                                    const way = String(gestureWay.currentValue).split(":");
                                    if (way.length === 2)
                                        root.controller.setBinding(way[0] + ":" + gestureFingers.value + ":" + way[1], String(gestureAction.currentValue));
                                }
                            }
                        }
                    }
                }

                Item {
                    objectName: "gesturesBindingsEmptyRow"
                    width: parent.width
                    visible: root.controller.bindings.length === 0
                    implicitHeight: visible ? bindingsEmptyText.implicitHeight + 2 * Metrics.space12 : 0

                    Rectangle {
                        width: parent.width
                        height: Metrics.lineWidth
                        color: Theme.line
                    }

                    Text {
                        id: bindingsEmptyText

                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        text: PhosphorI18n.i18n("No extra gesture bindings configured.")
                        textFormat: Text.PlainText
                        wrapMode: Text.Wrap
                        color: Theme.muted
                        font.family: Metrics.fontUi
                        font.pixelSize: Metrics.textBody
                        font.weight: Metrics.weightBody
                    }
                }

                Repeater {
                    model: root.controller.bindings

                    delegate: SettingRow {
                        id: gestureRow

                        required property int index
                        required property var modelData
                        readonly property string labelText: modelData.text && modelData.text.length > 0 ? String(modelData.text) : String(modelData.gesture ?? "")
                        readonly property string targetText: modelData.target ? String(modelData.target) : ""

                        objectName: "gesturesBindingRow:" + gestureRow.index
                        text: gestureRow.labelText

                        Row {
                            spacing: Metrics.gap

                            Chip {
                                anchors.verticalCenter: parent.verticalCenter
                                text: gestureRow.targetText
                            }

                            IconButton {
                                id: removeBindingBtn

                                objectName: "gesturesRemoveBindingButton:" + gestureRow.index
                                anchors.verticalCenter: parent.verticalCenter
                                iconName: "trash"
                                text: PhosphorI18n.i18n("Remove the action of %1", gestureRow.labelText)
                                onClicked: {
                                    root.holdContentHeight();
                                    root.controller.removeBinding(gestureRow.index);
                                }

                                Style.ToolTip {
                                    visible: removeBindingBtn.hovered
                                    text: removeBindingBtn.text
                                }
                            }
                        }
                    }
                }
            }
        }

        SettingSection {
            Layout.fillWidth: true
            text: PhosphorI18n.i18n("Screen edges and hot corners")

            SettingGroup {
                width: parent.width

                SettingRow {
                    id: dndEdgeRow

                    objectName: "gesturesDndEdgeRow"
                    text: PhosphorI18n.i18n("Drag-and-drop edge workspace switch")

                    Style.Switch {
                        id: dndEdgeSwitch

                        objectName: "gesturesDndEdgeSwitch"
                        Accessible.name: PhosphorI18n.i18n("Drag-and-drop edge workspace switch")
                        onToggled: root.controller.dndEdgeWorkspaceSwitch = dndEdgeSwitch.checked

                        Binding {
                            target: dndEdgeSwitch
                            property: "checked"
                            value: root.controller.dndEdgeWorkspaceSwitch
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: dndEdgeDelayRow

                    objectName: "gesturesDndEdgeDelayRow"
                    visible: root.settingsApp.registry.showAdvanced
                    enabled: root.controller.dndEdgeWorkspaceSwitch
                    text: PhosphorI18n.i18n("Drag-and-drop edge delay")

                    Style.Slider {
                        id: dndEdgeDelaySlider

                        objectName: "gesturesDndEdgeDelaySlider"
                        from: root.controller.minDndEdgeDelayMs
                        to: root.controller.maxDndEdgeDelayMs
                        stepSize: 50
                        suffix: PhosphorI18n.i18nc("milliseconds unit suffix", "ms")
                        Accessible.name: PhosphorI18n.i18n("Drag-and-drop edge delay")
                        onMoved: root.controller.dndEdgeDelayMs = Math.round(dndEdgeDelaySlider.value)

                        Binding {
                            target: dndEdgeDelaySlider
                            property: "value"
                            value: root.controller.dndEdgeDelayMs
                            when: !dndEdgeDelaySlider.pressed
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: hotCornerDelayRow

                    objectName: "gesturesHotCornerDelayRow"
                    text: PhosphorI18n.i18n("Hot-corner activation delay")

                    Style.Slider {
                        id: hotCornerDelaySlider

                        objectName: "gesturesHotCornerDelaySlider"
                        from: root.controller.minHotCornerDelayMs
                        to: root.controller.maxHotCornerDelayMs
                        stepSize: 50
                        suffix: PhosphorI18n.i18nc("milliseconds unit suffix", "ms")
                        Accessible.name: PhosphorI18n.i18n("Hot-corner activation delay")
                        onMoved: root.controller.hotCornerDelayMs = Math.round(hotCornerDelaySlider.value)

                        Binding {
                            target: hotCornerDelaySlider
                            property: "value"
                            value: root.controller.hotCornerDelayMs
                            when: !hotCornerDelaySlider.pressed
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: hotCornerBarrierRow

                    objectName: "gesturesHotCornerBarrierRow"
                    visible: root.settingsApp.registry.showAdvanced
                    text: PhosphorI18n.i18n("Hot-corner push-back barrier")

                    Style.Slider {
                        id: hotCornerBarrierSlider

                        objectName: "gesturesHotCornerBarrierSlider"
                        from: root.controller.minHotCornerBarrierPx
                        to: root.controller.maxHotCornerBarrierPx
                        stepSize: 2
                        suffix: PhosphorI18n.i18nc("pixels unit suffix", "px")
                        Accessible.name: PhosphorI18n.i18n("Hot-corner push-back barrier")
                        onMoved: root.controller.hotCornerBarrierPx = Math.round(hotCornerBarrierSlider.value)

                        Binding {
                            target: hotCornerBarrierSlider
                            property: "value"
                            value: root.controller.hotCornerBarrierPx
                            when: !hotCornerBarrierSlider.pressed
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }
            }

            SettingGroup {
                width: parent.width

                SettingRow {
                    id: topLeftRow

                    objectName: "gesturesTopLeftRow"
                    text: PhosphorI18n.i18n("Top-left hot corner")

                    OptionComboBox {
                        id: topLeftCombo

                        objectName: "gesturesTopLeftCombo"
                        Accessible.name: PhosphorI18n.i18n("Top-left hot corner")
                        model: root.hotCornerActionModel
                        storedValue: root.controller.topLeft
                        onActivated: root.controller.topLeft = String(topLeftCombo.currentValue)
                    }
                }

                SettingRow {
                    id: topRightRow

                    objectName: "gesturesTopRightRow"
                    text: PhosphorI18n.i18n("Top-right hot corner")

                    OptionComboBox {
                        id: topRightCombo

                        objectName: "gesturesTopRightCombo"
                        Accessible.name: PhosphorI18n.i18n("Top-right hot corner")
                        model: root.hotCornerActionModel
                        storedValue: root.controller.topRight
                        onActivated: root.controller.topRight = String(topRightCombo.currentValue)
                    }
                }

                SettingRow {
                    id: bottomLeftRow

                    objectName: "gesturesBottomLeftRow"
                    text: PhosphorI18n.i18n("Bottom-left hot corner")

                    OptionComboBox {
                        id: bottomLeftCombo

                        objectName: "gesturesBottomLeftCombo"
                        Accessible.name: PhosphorI18n.i18n("Bottom-left hot corner")
                        model: root.hotCornerActionModel
                        storedValue: root.controller.bottomLeft
                        onActivated: root.controller.bottomLeft = String(bottomLeftCombo.currentValue)
                    }
                }

                SettingRow {
                    id: bottomRightRow

                    objectName: "gesturesBottomRightRow"
                    text: PhosphorI18n.i18n("Bottom-right hot corner")

                    OptionComboBox {
                        id: bottomRightCombo

                        objectName: "gesturesBottomRightCombo"
                        Accessible.name: PhosphorI18n.i18n("Bottom-right hot corner")
                        model: root.hotCornerActionModel
                        storedValue: root.controller.bottomRight
                        onActivated: root.controller.bottomRight = String(bottomRightCombo.currentValue)
                    }
                }
            }

            SettingGroup {
                width: parent.width

                SettingRow {
                    id: edgeTopRow

                    objectName: "gesturesEdgeTopRow"
                    text: PhosphorI18n.i18n("Top screen edge")

                    OptionComboBox {
                        id: edgeTopCombo

                        objectName: "gesturesEdgeTopCombo"
                        Accessible.name: PhosphorI18n.i18n("Top screen edge")
                        model: root.hotCornerActionModel
                        storedValue: root.controller.edgeTop
                        onActivated: root.controller.edgeTop = String(edgeTopCombo.currentValue)
                    }
                }

                SettingRow {
                    id: edgeBottomRow

                    objectName: "gesturesEdgeBottomRow"
                    text: PhosphorI18n.i18n("Bottom screen edge")

                    OptionComboBox {
                        id: edgeBottomCombo

                        objectName: "gesturesEdgeBottomCombo"
                        Accessible.name: PhosphorI18n.i18n("Bottom screen edge")
                        model: root.hotCornerActionModel
                        storedValue: root.controller.edgeBottom
                        onActivated: root.controller.edgeBottom = String(edgeBottomCombo.currentValue)
                    }
                }

                SettingRow {
                    id: edgeLeftRow

                    objectName: "gesturesEdgeLeftRow"
                    text: PhosphorI18n.i18n("Left screen edge")

                    OptionComboBox {
                        id: edgeLeftCombo

                        objectName: "gesturesEdgeLeftCombo"
                        Accessible.name: PhosphorI18n.i18n("Left screen edge")
                        model: root.hotCornerActionModel
                        storedValue: root.controller.edgeLeft
                        onActivated: root.controller.edgeLeft = String(edgeLeftCombo.currentValue)
                    }
                }

                SettingRow {
                    id: edgeRightRow

                    objectName: "gesturesEdgeRightRow"
                    text: PhosphorI18n.i18n("Right screen edge")

                    OptionComboBox {
                        id: edgeRightCombo

                        objectName: "gesturesEdgeRightCombo"
                        Accessible.name: PhosphorI18n.i18n("Right screen edge")
                        model: root.hotCornerActionModel
                        storedValue: root.controller.edgeRight
                        onActivated: root.controller.edgeRight = String(edgeRightCombo.currentValue)
                    }
                }
            }
        }
    }
}
