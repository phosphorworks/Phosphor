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

    readonly property var swipeActionModel: [
        {
            text: PhosphorI18n.i18n("None"),
            value: "none"
        },
        {
            text: PhosphorI18n.i18n("Switch workspace"),
            value: "workspace-switch"
        },
        {
            text: PhosphorI18n.i18n("Toggle overview"),
            value: "overview"
        },
        {
            text: PhosphorI18n.i18n("Pan scrolling strip"),
            value: "scrolling-pan"
        }
    ]

    readonly property var gestureModel: [
        {
            text: PhosphorI18n.i18n("Pinch in"),
            value: "pinch:in"
        },
        {
            text: PhosphorI18n.i18n("Pinch out"),
            value: "pinch:out"
        },
        {
            text: PhosphorI18n.i18n("Swipe left"),
            value: "swipe:left"
        },
        {
            text: PhosphorI18n.i18n("Swipe right"),
            value: "swipe:right"
        },
        {
            text: PhosphorI18n.i18n("Swipe up"),
            value: "swipe:up"
        },
        {
            text: PhosphorI18n.i18n("Swipe down"),
            value: "swipe:down"
        }
    ]

    readonly property var hotCornerActionModel: [
        {
            text: PhosphorI18n.i18n("None"),
            value: "none"
        },
        {
            text: PhosphorI18n.i18n("Toggle overview"),
            value: "overview"
        },
        {
            text: PhosphorI18n.i18n("Next workspace"),
            value: "workspace-next"
        },
        {
            text: PhosphorI18n.i18n("Previous workspace"),
            value: "workspace-prev"
        },
        {
            text: PhosphorI18n.i18n("Lock session"),
            value: "lock"
        },
        {
            text: PhosphorI18n.i18n("Close active window"),
            value: "close"
        }
    ]

    clip: true
    naturalContentHeight: column.implicitHeight

    ColumnLayout {
        id: column

        width: parent.width
        spacing: Kirigami.Units.largeSpacing

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Touchpad swipes")

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                SettingsRow {
                    title: PhosphorI18n.i18n("3-finger horizontal swipe")
                    description: PhosphorI18n.i18n("Action triggered when swiping left or right with three fingers.")
                    searchAnchor: "swipe3Horizontal"

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("3-finger horizontal swipe")
                        textRole: "text"
                        valueRole: "value"
                        model: root.swipeActionModel
                        storedValue: root.controller.swipe3Horizontal
                        onActivated: root.controller.swipe3Horizontal = String(currentValue)
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("3-finger vertical swipe")
                    description: PhosphorI18n.i18n("Action triggered when swiping up or down with three fingers.")
                    searchAnchor: "swipe3Vertical"

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("3-finger vertical swipe")
                        textRole: "text"
                        valueRole: "value"
                        model: root.swipeActionModel
                        storedValue: root.controller.swipe3Vertical
                        onActivated: root.controller.swipe3Vertical = String(currentValue)
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("4-finger horizontal swipe")
                    description: PhosphorI18n.i18n("Action triggered when swiping left or right with four fingers.")
                    searchAnchor: "swipe4Horizontal"

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("4-finger horizontal swipe")
                        textRole: "text"
                        valueRole: "value"
                        model: root.swipeActionModel
                        storedValue: root.controller.swipe4Horizontal
                        onActivated: root.controller.swipe4Horizontal = String(currentValue)
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("4-finger vertical swipe")
                    description: PhosphorI18n.i18n("Action triggered when swiping up or down with four fingers.")
                    searchAnchor: "swipe4Vertical"

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("4-finger vertical swipe")
                        textRole: "text"
                        valueRole: "value"
                        model: root.swipeActionModel
                        storedValue: root.controller.swipe4Vertical
                        onActivated: root.controller.swipe4Vertical = String(currentValue)
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Swipe activation distance")
                    description: PhosphorI18n.i18n("Minimum touchpad travel required before triggering a swipe action.")
                    searchAnchor: "swipeDistancePx"

                    SettingsSlider {
                        from: root.controller.minSwipeDistancePx
                        to: root.controller.maxSwipeDistancePx
                        stepSize: 10
                        tickMarkStepSize: 60
                        sliderWidth: Kirigami.Units.gridUnit * 10
                        labelWidth: Kirigami.Units.gridUnit * 4
                        value: root.controller.swipeDistancePx
                        formatValue: v => PhosphorI18n.i18n("%1 px", Math.round(v))
                        accessibleName: PhosphorI18n.i18n("Swipe activation distance")
                        onMoved: newValue => root.controller.swipeDistancePx = Math.round(newValue)
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Invert horizontal swipe")
                    description: PhosphorI18n.i18n("Reverse left and right workspace swipe direction.")

                    SettingsSwitch {
                        checked: root.controller.invertHorizontal
                        accessibleName: PhosphorI18n.i18n("Invert horizontal swipe")
                        onToggled: newValue => root.controller.invertHorizontal = newValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Invert vertical swipe")
                    description: PhosphorI18n.i18n("Reverse up and down swipe direction.")

                    SettingsSwitch {
                        checked: root.controller.invertVertical
                        accessibleName: PhosphorI18n.i18n("Invert vertical swipe")
                        onToggled: newValue => root.controller.invertVertical = newValue
                    }
                }
            }
        }

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Actions for more gestures")
            searchAnchor: "gestureBindings"

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                Repeater {
                    model: root.controller.bindings

                    delegate: SettingsRow {
                        id: gestureRow

                        required property int index
                        required property var modelData

                        title: modelData.text.length > 0 ? modelData.text : modelData.gesture
                        description: modelData.target

                        QQC2.Button {
                            text: PhosphorI18n.i18n("Remove")
                            icon.name: "list-remove"
                            Accessible.name: PhosphorI18n.i18n("Remove the action of %1", gestureRow.title)
                            onClicked: {
                                root.holdContentHeight();
                                root.controller.removeBinding(gestureRow.index);
                            }
                        }
                    }
                }

                RowLayout {
                    Layout.fillWidth: true
                    Layout.leftMargin: Kirigami.Units.largeSpacing
                    Layout.rightMargin: Kirigami.Units.largeSpacing
                    spacing: Kirigami.Units.smallSpacing

                    WideComboBox {
                        id: gestureWay

                        Layout.fillWidth: true
                        Accessible.name: PhosphorI18n.i18n("Gesture")
                        textRole: "text"
                        valueRole: "value"
                        model: root.gestureModel
                    }

                    SettingsSpinBox {
                        id: gestureFingers

                        // The input library reports two fingers that move together as scrolling, not as a swipe.
                        from: String(gestureWay.currentValue).startsWith("swipe") ? 3 : 2
                        to: 5
                        value: 4
                        unitText: PhosphorI18n.i18n("fingers")
                        accessibleName: PhosphorI18n.i18n("Number of fingers")
                        onValueModified: newValue => value = newValue
                    }

                    WideComboBox {
                        id: gestureAction

                        Layout.fillWidth: true
                        Accessible.name: PhosphorI18n.i18n("Action of the gesture")
                        textRole: "text"
                        valueRole: "value"
                        model: root.controller.availableActions
                    }

                    QQC2.Button {
                        text: PhosphorI18n.i18n("Add")
                        icon.name: "list-add"
                        Accessible.name: PhosphorI18n.i18n("Add the gesture")
                        onClicked: {
                            root.holdContentHeight();
                            const way = String(gestureWay.currentValue).split(":");
                            root.controller.setBinding(way[0] + ":" + gestureFingers.value + ":" + way[1], String(gestureAction.currentValue));
                        }
                    }
                }
            }
        }

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Screen edges and hot corners")

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                SettingsRow {
                    title: PhosphorI18n.i18n("Drag-and-drop edge workspace switch")
                    description: PhosphorI18n.i18n("Switch workspace when holding a dragged item at the left or right screen edge.")
                    searchAnchor: "dndEdgeWorkspaceSwitch"

                    SettingsSwitch {
                        checked: root.controller.dndEdgeWorkspaceSwitch
                        accessibleName: PhosphorI18n.i18n("Drag-and-drop edge workspace switch")
                        onToggled: newValue => root.controller.dndEdgeWorkspaceSwitch = newValue
                    }
                }

                SettingsRow {
                    advancedOnly: true
                    advancedMode: root.settingsApp.registry.showAdvanced
                    enabled: root.controller.dndEdgeWorkspaceSwitch
                    title: PhosphorI18n.i18n("Drag-and-drop edge delay")
                    description: PhosphorI18n.i18n("Time to hold at the screen edge during drag-and-drop before switching.")

                    SettingsSlider {
                        from: root.controller.minDndEdgeDelayMs
                        to: root.controller.maxDndEdgeDelayMs
                        stepSize: 50
                        tickMarkStepSize: 500
                        sliderWidth: Kirigami.Units.gridUnit * 10
                        labelWidth: Kirigami.Units.gridUnit * 4
                        value: root.controller.dndEdgeDelayMs
                        formatValue: v => PhosphorI18n.i18n("%1 ms", Math.round(v))
                        accessibleName: PhosphorI18n.i18n("Drag-and-drop edge delay")
                        onMoved: newValue => root.controller.dndEdgeDelayMs = Math.round(newValue)
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Top-left hot corner")
                    description: PhosphorI18n.i18n("Action triggered when the pointer rests in the top-left corner.")
                    searchAnchor: "hotCorners"

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("Top-left hot corner")
                        textRole: "text"
                        valueRole: "value"
                        model: root.hotCornerActionModel
                        storedValue: root.controller.topLeft
                        onActivated: root.controller.topLeft = String(currentValue)
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Top-right hot corner")
                    description: PhosphorI18n.i18n("Action triggered when the pointer rests in the top-right corner.")

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("Top-right hot corner")
                        textRole: "text"
                        valueRole: "value"
                        model: root.hotCornerActionModel
                        storedValue: root.controller.topRight
                        onActivated: root.controller.topRight = String(currentValue)
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Bottom-left hot corner")
                    description: PhosphorI18n.i18n("Action triggered when the pointer rests in the bottom-left corner.")

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("Bottom-left hot corner")
                        textRole: "text"
                        valueRole: "value"
                        model: root.hotCornerActionModel
                        storedValue: root.controller.bottomLeft
                        onActivated: root.controller.bottomLeft = String(currentValue)
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Bottom-right hot corner")
                    description: PhosphorI18n.i18n("Action triggered when the pointer rests in the bottom-right corner.")

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("Bottom-right hot corner")
                        textRole: "text"
                        valueRole: "value"
                        model: root.hotCornerActionModel
                        storedValue: root.controller.bottomRight
                        onActivated: root.controller.bottomRight = String(currentValue)
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Top screen edge")
                    description: PhosphorI18n.i18n("Action triggered when the pointer rests on the top screen edge.")
                    searchAnchor: "screenEdges"

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("Top screen edge")
                        textRole: "text"
                        valueRole: "value"
                        model: root.hotCornerActionModel
                        storedValue: root.controller.edgeTop
                        onActivated: root.controller.edgeTop = String(currentValue)
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Bottom screen edge")
                    description: PhosphorI18n.i18n("Action triggered when the pointer rests on the bottom screen edge.")

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("Bottom screen edge")
                        textRole: "text"
                        valueRole: "value"
                        model: root.hotCornerActionModel
                        storedValue: root.controller.edgeBottom
                        onActivated: root.controller.edgeBottom = String(currentValue)
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Left screen edge")
                    description: PhosphorI18n.i18n("Action triggered when the pointer rests on the outer left screen edge.")

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("Left screen edge")
                        textRole: "text"
                        valueRole: "value"
                        model: root.hotCornerActionModel
                        storedValue: root.controller.edgeLeft
                        onActivated: root.controller.edgeLeft = String(currentValue)
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Right screen edge")
                    description: PhosphorI18n.i18n("Action triggered when the pointer rests on the outer right screen edge.")

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("Right screen edge")
                        textRole: "text"
                        valueRole: "value"
                        model: root.hotCornerActionModel
                        storedValue: root.controller.edgeRight
                        onActivated: root.controller.edgeRight = String(currentValue)
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Hot-corner activation delay")
                    description: PhosphorI18n.i18n("Dwell time in milliseconds before triggering a hot corner.")

                    SettingsSlider {
                        from: root.controller.minHotCornerDelayMs
                        to: root.controller.maxHotCornerDelayMs
                        stepSize: 50
                        tickMarkStepSize: 500
                        sliderWidth: Kirigami.Units.gridUnit * 10
                        labelWidth: Kirigami.Units.gridUnit * 4
                        value: root.controller.hotCornerDelayMs
                        formatValue: v => PhosphorI18n.i18n("%1 ms", Math.round(v))
                        accessibleName: PhosphorI18n.i18n("Hot-corner activation delay")
                        onMoved: newValue => root.controller.hotCornerDelayMs = Math.round(newValue)
                    }
                }

                SettingsRow {
                    advancedOnly: true
                    advancedMode: root.settingsApp.registry.showAdvanced
                    title: PhosphorI18n.i18n("Hot-corner push-back barrier")
                    description: PhosphorI18n.i18n("Corner trigger zone width in logical pixels.")

                    SettingsSlider {
                        from: root.controller.minHotCornerBarrierPx
                        to: root.controller.maxHotCornerBarrierPx
                        stepSize: 2
                        tickMarkStepSize: 16
                        sliderWidth: Kirigami.Units.gridUnit * 10
                        labelWidth: Kirigami.Units.gridUnit * 4
                        value: root.controller.hotCornerBarrierPx
                        formatValue: v => PhosphorI18n.i18n("%1 px", Math.round(v))
                        accessibleName: PhosphorI18n.i18n("Hot-corner push-back barrier")
                        onMoved: newValue => root.controller.hotCornerBarrierPx = Math.round(newValue)
                    }
                }
            }
        }
    }
}
