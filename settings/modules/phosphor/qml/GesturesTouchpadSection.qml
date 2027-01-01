// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import Phosphor.Design
import Phosphor.Style as Style
import org.phosphor.compositor.controlmodule

// The gestures of Phosphor on the tab "Touchpad" of the page Gestures. They do the same in all modes.
Column {
    id: root

    // The gestures are in the domain of the tab "Screen edges".
    required property QtObject domain
    readonly property QtObject _source: domain?.source ?? null
    readonly property var _bindings: _source?.bindings ?? []

    spacing: Metrics.gapSection

    ExtensionPage {
        id: place

        tab: root
    }

    // `setting` is the name of the property of the domain, and the search anchor too.
    component SwipeRow: ValueListRow {
        id: swipe

        required property string setting

        page: place
        anchor: setting
        options: [
            {
                "value": "none",
                "text": PhosphorI18n.i18nc("a gesture or an edge of the screen does nothing", "None")
            },
            {
                "value": "workspace-switch",
                "text": PhosphorI18n.i18n("Switch workspace")
            },
            {
                "value": "overview",
                "text": PhosphorI18n.i18n("Overview")
            },
            {
                "value": "scrolling-pan",
                "text": PhosphorI18n.i18n("Scroll strip")
            }
        ]
        value: root._source?.[setting] ?? "none"
        modified: value !== (root._source?.defaults[setting] ?? value)
        onReset: root._source[setting] = root._source.defaults[setting]
        onEdited: action => root._source[swipe.setting] = action
    }

    SettingSection {
        objectName: "sectionAllModes"
        width: parent.width
        text: PhosphorI18n.i18n("All modes")

        SettingGroup {
            width: parent.width

            SwipeRow {
                setting: "swipe3Horizontal"
                text: PhosphorI18n.i18n("3-finger swipe, horizontal or along strip")
            }

            SwipeRow {
                setting: "swipe3Vertical"
                text: PhosphorI18n.i18n("3-finger swipe, vertical or across strip")
            }

            SwipeRow {
                setting: "swipe4Horizontal"
                text: PhosphorI18n.i18n("4-finger swipe, horizontal or along strip")
            }

            SwipeRow {
                setting: "swipe4Vertical"
                text: PhosphorI18n.i18n("4-finger swipe, vertical or across strip")
            }

            SettingColumnsRow {
                id: invert

                function _name(setting: string): string {
                    return setting === "invertVertical" ? PhosphorI18n.i18n("Vertical") : PhosphorI18n.i18n("Horizontal");
                }

                objectName: "invertDirectionRow"
                text: PhosphorI18n.i18n("Invert direction")
                columns: ["invertHorizontal", "invertVertical"].map(setting => ({
                            "id": setting,
                            "label": _name(setting)
                        }))
                modifiedColumns: ({
                        "invertHorizontal": root._source?.invertHorizontal ?? false,
                        "invertVertical": root._source?.invertVertical ?? false
                    })
                onResetColumn: setting => root._source[setting] = false
                Component.onCompleted: place.registerSearchAnchor("invertDirection", invert)

                columnDelegate: Style.Switch {
                    id: invertSwitch

                    readonly property string setting: parent?.columnId ?? ""
                    readonly property bool isOn: root._source?.[setting] ?? false

                    objectName: setting + "Control"
                    checked: isOn
                    Accessible.name: PhosphorI18n.i18nc("a setting and its direction", "%1, %2", invert.text, invert._name(setting))
                    onToggled: {
                        root._source[setting] = checked;
                        checked = Qt.binding(() => invertSwitch.isOn);
                    }
                }
            }

            SliderRow {
                page: place
                anchor: "swipeDistancePx"
                text: PhosphorI18n.i18n("Swipe distance")
                from: root._source?.minSwipeDistancePx ?? 40
                to: root._source?.maxSwipeDistancePx ?? 400
                stepSize: 5
                suffix: PhosphorI18n.i18nc("unit, pixels", "px")
                value: root._source?.swipeDistancePx ?? 120
                modified: value !== (root._source?.defaults.swipeDistancePx ?? value)
                onReset: root._source.swipeDistancePx = root._source.defaults.swipeDistancePx
                onEdited: distance => root._source.swipeDistancePx = distance
            }
        }
    }

    SettingSection {
        id: more

        objectName: "sectionMoreGestures"
        width: parent.width
        text: PhosphorI18n.i18n("More gestures")
        Component.onCompleted: place.registerSearchAnchor("gestureBindings", more)

        SettingGroup {
            width: parent.width

            Repeater {
                id: rows

                model: RowPlaces {
                    rows: root._bindings.length
                }
                // The rows after a removed one move up, and the last row goes.
                onItemRemoved: (index, item) => {
                    if (root && item?.removeButton.activeFocus)
                        Qt.callLater(addRow.takeFocus);
                }

                SettingRow {
                    id: row

                    required property int index
                    readonly property var binding: root._bindings[index] ?? ({})
                    readonly property string gesture: binding.text || binding.gesture || PhosphorI18n.i18n("Unknown gesture")
                    readonly property alias removeButton: removeButton

                    objectName: "gesture" + index
                    text: binding.target ? PhosphorI18n.i18nc("a gesture and its action", "%1: %2", gesture, binding.target) : gesture

                    IconButton {
                        id: removeButton

                        objectName: "gestureRemove" + row.index
                        iconName: "close"
                        text: PhosphorI18n.i18n("Remove %1", row.text)
                        onClicked: {
                            place.holdContentHeight();
                            root._source.removeBinding(row.index);
                        }
                    }
                }
            }

            SettingRow {
                id: addRow

                property string gesture: "pinch:4:in"
                property string action: root._source?.availableActions[0]?.value ?? ""

                function takeFocus(): void {
                    addButton.forceActiveFocus(Qt.TabFocusReason);
                }

                objectName: "gestureAddRow"
                text: PhosphorI18n.i18n("Add gesture")

                Row {
                    spacing: Metrics.space8

                    ValueList {
                        objectName: "gestureAddGesture"
                        anchors.verticalCenter: parent.verticalCenter
                        options: root._source?.availableGestures ?? []
                        value: addRow.gesture
                        Accessible.name: addRow.text
                        onPicked: gesture => addRow.gesture = gesture
                    }

                    ValueList {
                        objectName: "gestureAddAction"
                        anchors.verticalCenter: parent.verticalCenter
                        options: root._source?.availableActions ?? []
                        value: addRow.action
                        Accessible.name: PhosphorI18n.i18nc("a setting and one of its lists", "%1, %2", addRow.text, PhosphorI18n.i18n("Action"))
                        onPicked: action => addRow.action = action
                    }

                    Style.Button {
                        id: addButton

                        objectName: "gestureAdd"
                        anchors.verticalCenter: parent.verticalCenter
                        enabled: addRow.action !== ""
                        text: PhosphorI18n.i18n("Add")
                        Accessible.name: addRow.text
                        onClicked: {
                            place.holdContentHeight();
                            root._source.setBinding(addRow.gesture, addRow.action);
                        }
                    }
                }
            }
        }
    }
}
