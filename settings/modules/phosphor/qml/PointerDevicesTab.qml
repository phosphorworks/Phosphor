// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import Phosphor.Design
import Phosphor.Settings
import Phosphor.Style as Style
import org.phosphor.compositor.controlmodule

// The settings of the mouse, the touchpad and the trackpoint, and of one device.
Column {
    id: root

    required property SettingsFlickable page
    required property QtObject controller
    readonly property bool _hasDevices: !controller.hasNoDevice

    component Columns: DeviceColumns {
        page: root.page
        controller: root.controller
    }

    spacing: Metrics.gapSection

    SettingSection {
        width: parent.width
        visible: !root._hasDevices
        text: PhosphorI18n.i18n("No pointer device")

        EmptyState {
            objectName: "pointerNoDevice"
            width: parent.width
            iconName: "mouse"
            text: PhosphorI18n.i18n("Connect a mouse or a touchpad")
        }
    }

    SettingSection {
        width: parent.width
        visible: root._hasDevices
        text: PhosphorI18n.i18n("All devices")

        SettingGroup {
            width: parent.width

            Columns {
                anchor: "pointerSpeed"
                setting: "AccelSpeed"
                text: PhosphorI18n.i18n("Pointer speed")
                from: root.controller.minAccelSpeedPercent
                to: root.controller.maxAccelSpeedPercent
            }

            Columns {
                anchor: "pointerAcceleration"
                setting: "AccelProfile"
                text: PhosphorI18n.i18n("Acceleration")
                options: [
                    {
                        "value": "adaptive",
                        "text": PhosphorI18n.i18n("Adaptive")
                    },
                    {
                        "value": "flat",
                        "text": PhosphorI18n.i18n("Flat")
                    }
                ]
            }

            Columns {
                anchor: "naturalScrolling"
                setting: "NaturalScroll"
                text: PhosphorI18n.i18n("Natural scrolling")
            }

            Columns {
                anchor: "scrollSpeed"
                setting: "ScrollFactor"
                text: PhosphorI18n.i18n("Scroll speed")
                from: root.controller.minScrollFactorPercent
                to: root.controller.maxScrollFactorPercent
            }

            Columns {
                anchor: "leftHanded"
                setting: "LeftHanded"
                text: PhosphorI18n.i18n("Left-handed")
                devices: ["mouse", "touchpad"]
            }

            Columns {
                anchor: "middleEmulation"
                setting: "MiddleEmulation"
                text: PhosphorI18n.i18n("Middle-click by pressing left and right")
                devices: ["mouse", "touchpad"]
            }

            Columns {
                anchor: "scrollButton"
                setting: "ScrollWith"
                text: PhosphorI18n.i18n("Scroll button")
                devices: ["mouse", "trackpoint"]
                options: [
                    {
                        "value": "none",
                        "text": PhosphorI18n.i18nc("no mouse button", "None")
                    },
                    {
                        "value": "middle",
                        "text": PhosphorI18n.i18nc("a mouse button", "Middle")
                    },
                    {
                        "value": "back",
                        "text": PhosphorI18n.i18nc("a mouse button", "Back")
                    },
                    {
                        "value": "forward",
                        "text": PhosphorI18n.i18nc("a mouse button", "Forward")
                    }
                ]
            }

            Columns {
                anchor: "scrollButtonLock"
                setting: "ScrollButtonLock"
                text: PhosphorI18n.i18n("Lock scroll button")
                devices: ["mouse", "trackpoint"]
            }
        }
    }

    SettingSection {
        id: touchpad

        width: parent.width
        visible: root._hasDevices
        text: PhosphorI18n.i18n("Touchpad")

        SettingGroup {
            width: parent.width

            ChoiceRow {
                page: root.page
                anchor: "touchpadEnable"
                text: PhosphorI18n.i18n("Enable")
                accessibleName: PhosphorI18n.i18nc("group, setting", "%1, %2", touchpad.text, text)
                options: [
                    {
                        "value": "enabled",
                        "text": PhosphorI18n.i18nc("when the touchpad works", "Always")
                    },
                    {
                        "value": "disabled-on-external-mouse",
                        "text": PhosphorI18n.i18nc("when the touchpad works", "Without a mouse")
                    },
                    {
                        "value": "disabled",
                        "text": PhosphorI18n.i18nc("when the touchpad works", "Never")
                    }
                ]
                value: root.controller.touchpadSendEventsMode
                modified: value !== root.controller.defaults.touchpadSendEventsMode
                onReset: root.controller.touchpadSendEventsMode = root.controller.defaults.touchpadSendEventsMode
                onEdited: mode => root.controller.touchpadSendEventsMode = mode
            }

            SwitchRow {
                page: root.page
                anchor: "touchpadTapToClick"
                text: PhosphorI18n.i18n("Tap to click")
                value: root.controller.touchpadTapToClick
                modified: value !== root.controller.defaults.touchpadTapToClick
                onReset: root.controller.touchpadTapToClick = root.controller.defaults.touchpadTapToClick
                onEdited: on => root.controller.touchpadTapToClick = on
            }

            ChoiceRow {
                page: root.page
                anchor: "touchpadTapDrag"
                text: PhosphorI18n.i18n("Tap and drag")
                options: [
                    {
                        "value": "off",
                        "text": PhosphorI18n.i18n("Off")
                    },
                    {
                        "value": "on",
                        "text": PhosphorI18n.i18n("On")
                    },
                    {
                        "value": "lock",
                        "text": PhosphorI18n.i18nc("tap and drag", "On with lock")
                    }
                ]
                value: root.controller.touchpadTapDrag
                modified: value !== root.controller.defaults.touchpadTapDrag
                onReset: root.controller.touchpadTapDrag = root.controller.defaults.touchpadTapDrag
                onEdited: mode => root.controller.touchpadTapDrag = mode
            }

            ChoiceRow {
                page: root.page
                anchor: "touchpadTapButtonMap"
                text: PhosphorI18n.i18n("Two- and three-finger tap")
                options: [
                    {
                        "value": "lrm",
                        "text": PhosphorI18n.i18n("Right- and middle-click")
                    },
                    {
                        "value": "lmr",
                        "text": PhosphorI18n.i18n("Middle- and right-click")
                    }
                ]
                value: root.controller.touchpadTapButtonMap
                modified: value !== root.controller.defaults.touchpadTapButtonMap
                onReset: root.controller.touchpadTapButtonMap = root.controller.defaults.touchpadTapButtonMap
                onEdited: map => root.controller.touchpadTapButtonMap = map
            }

            ChoiceRow {
                page: root.page
                anchor: "touchpadScrollMethod"
                text: PhosphorI18n.i18n("Scroll method")
                options: [
                    {
                        "value": "two-finger",
                        "text": PhosphorI18n.i18nc("how the touchpad scrolls", "Two fingers")
                    },
                    {
                        "value": "edge",
                        "text": PhosphorI18n.i18nc("how the touchpad scrolls", "Edge")
                    },
                    {
                        "value": "on-button-down",
                        "text": PhosphorI18n.i18nc("how the touchpad scrolls", "Button")
                    },
                    {
                        "value": "none",
                        "text": PhosphorI18n.i18n("Off")
                    }
                ]
                value: root.controller.touchpadScrollMethod
                modified: value !== root.controller.defaults.touchpadScrollMethod
                onReset: root.controller.touchpadScrollMethod = root.controller.defaults.touchpadScrollMethod
                onEdited: method => root.controller.touchpadScrollMethod = method
            }

            ChoiceRow {
                page: root.page
                anchor: "touchpadClickMethod"
                text: PhosphorI18n.i18n("Click method")
                options: [
                    {
                        "value": "button-areas",
                        "text": PhosphorI18n.i18n("Button areas")
                    },
                    {
                        "value": "clickfinger",
                        "text": PhosphorI18n.i18n("Finger count")
                    },
                    {
                        "value": "none",
                        "text": PhosphorI18n.i18n("Off")
                    }
                ]
                value: root.controller.touchpadClickMethod
                modified: value !== root.controller.defaults.touchpadClickMethod
                onReset: root.controller.touchpadClickMethod = root.controller.defaults.touchpadClickMethod
                onEdited: method => root.controller.touchpadClickMethod = method
            }

            SwitchRow {
                page: root.page
                anchor: "touchpadDisableWhileTyping"
                text: PhosphorI18n.i18n("Disable while typing")
                value: root.controller.touchpadDisableWhileTyping
                modified: value !== root.controller.defaults.touchpadDisableWhileTyping
                onReset: root.controller.touchpadDisableWhileTyping = root.controller.defaults.touchpadDisableWhileTyping
                onEdited: on => root.controller.touchpadDisableWhileTyping = on
            }
        }
    }

    SettingSection {
        id: oneDevice

        width: parent.width
        visible: root._hasDevices
        text: PhosphorI18n.i18n("Settings for one device")
        Component.onCompleted: root.page.registerSearchAnchor("deviceOverrides", oneDevice)

        SettingGroup {
            width: parent.width

            Repeater {
                id: rows

                model: RowPlaces {
                    rows: root.controller.deviceOverrides.length
                }
                // The rows after a removed one move up, and the last row goes.
                onItemRemoved: (index, item) => {
                    if (root && (item?.removeButton.activeFocus || item?.naturalScroll.activeFocus))
                        Qt.callLater(addRow.takeFocus);
                }

                SettingRow {
                    id: row

                    required property int index
                    readonly property var settings: root.controller.deviceOverrides[index]
                    readonly property alias naturalScroll: naturalScroll
                    readonly property alias removeButton: removeButton

                    objectName: "deviceOverride" + index
                    text: settings?.matchName || PhosphorI18n.i18n("Unnamed device")

                    Row {
                        spacing: Metrics.space12

                        Style.CheckBox {
                            id: naturalScroll

                            objectName: "deviceOverrideNaturalScroll" + row.index
                            anchors.verticalCenter: parent.verticalCenter
                            text: PhosphorI18n.i18n("Natural scroll")
                            checked: row.settings?.naturalScroll === true
                            Accessible.name: PhosphorI18n.i18n("Natural scrolling for %1", row.text)
                            onToggled: {
                                root.controller.updateDeviceOverride(row.index, {
                                    "naturalScroll": checked
                                });
                                checked = Qt.binding(() => row.settings?.naturalScroll === true);
                            }
                        }

                        IconButton {
                            id: removeButton

                            objectName: "deviceOverrideRemove" + row.index
                            anchors.verticalCenter: parent.verticalCenter
                            iconName: "close"
                            text: PhosphorI18n.i18n("Remove %1", row.text)
                            onClicked: {
                                root.page.holdContentHeight();
                                root.controller.removeDeviceOverride(row.index);
                            }
                        }
                    }
                }
            }

            SettingRow {
                id: addRow

                readonly property var _names: root.controller.otherDevices
                property string _picked
                readonly property string _name: _names.includes(_picked) ? _picked : _names[0] ?? ""

                // With no device to add the button is off, and the keys then go to the last device.
                function takeFocus(): void {
                    (addButton.enabled ? addButton : rows.itemAt(rows.count - 1)?.removeButton)?.forceActiveFocus(Qt.TabFocusReason);
                }

                text: PhosphorI18n.i18n("Add device")

                Row {
                    spacing: Metrics.space8

                    ValueList {
                        objectName: "deviceOverrideName"
                        anchors.verticalCenter: parent.verticalCenter
                        enabled: addRow._names.length > 0
                        options: addRow._names.map(name => ({
                                    "value": name,
                                    "text": name
                                }))
                        value: addRow._name
                        otherText: PhosphorI18n.i18nc("no device", "None")
                        Accessible.name: addRow.text
                        onPicked: name => addRow._picked = name
                    }

                    Style.Button {
                        id: addButton

                        objectName: "deviceOverrideAdd"
                        anchors.verticalCenter: parent.verticalCenter
                        enabled: addRow._names.length > 0
                        text: PhosphorI18n.i18n("Add")
                        Accessible.name: addRow.text
                        onClicked: {
                            const hadFocus = activeFocus;
                            root.page.holdContentHeight();
                            root.controller.addDeviceOverride(addRow._name);
                            if (hadFocus)
                                addRow.takeFocus();
                        }
                    }
                }
            }
        }
    }
}
