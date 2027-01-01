// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import Phosphor.Design
import Phosphor.Settings
import Phosphor.Style as Style
import org.phosphor.control as PhosphorControl
import org.phosphor.compositor.controlmodule

SettingsFlickable {
    id: root

    required property QtObject controller
    required property PhosphorControl.ApplicationController settingsApp

    pageMargin: 0
    contentWidth: width
    naturalContentHeight: pageColumn.implicitHeight + Metrics.space16

    Column {
        id: pageColumn

        objectName: "pageColumn"
        x: root.centeredContentX
        width: root.centeredContentWidth
        spacing: Metrics.gapSection

        SettingSection {
            id: layoutSection

            text: PhosphorI18n.i18n("Layouts")
            Component.onCompleted: root.registerSearchAnchor("keyboardLayouts", layoutSection)

            SettingGroup {
                width: parent.width

                // A row shows the layout at its place, so the grip that the user holds stays while the layouts move.
                Repeater {
                    id: rows

                    model: RowPlaces {
                        rows: root.controller.layouts.length
                    }
                    onItemRemoved: (index, item) => {
                        if (root && item?.removeButton.activeFocus)
                            addButton.forceActiveFocus(Qt.TabFocusReason);
                    }

                    SettingRow {
                        id: row

                        required property int index
                        readonly property alias grip: grip
                        readonly property alias removeButton: removeButton

                        objectName: "keyboardLayout" + index
                        text: root.controller.layouts[index] ?? ""

                        Row {
                            spacing: Metrics.space8

                            IconButton {
                                id: removeButton

                                objectName: "keyboardLayoutRemove" + row.index
                                // A keyboard always has a layout.
                                enabled: rows.count > 1
                                iconName: "close"
                                text: PhosphorI18n.i18n("Remove %1", row.text)
                                onClicked: {
                                    // The button of the last layout is off, and the keys then go to "Add".
                                    const next = removeButton.activeFocus && rows.count === 2 ? addButton : null;
                                    root.holdContentHeight();
                                    root.controller.removeLayout(row.index);
                                    next?.forceActiveFocus(Qt.TabFocusReason);
                                }
                            }

                            // Alt and an arrow key move the layout too.
                            IconButton {
                                id: grip

                                function _move(to: int): void {
                                    if (root.controller.moveLayout(row.index, to))
                                        rows.itemAt(to)?.grip.forceActiveFocus(Qt.TabFocusReason);
                                }

                                objectName: "keyboardLayoutGrip" + row.index
                                enabled: rows.count > 1
                                iconName: "grip"
                                text: PhosphorI18n.i18n("Move %1", row.text)
                                Keys.onPressed: event => {
                                    if (!(event.modifiers & Qt.AltModifier) || (event.key !== Qt.Key_Up && event.key !== Qt.Key_Down))
                                        return;
                                    event.accepted = true;
                                    _move(row.index + (event.key === Qt.Key_Up ? -1 : 1));
                                }

                                HoverHandler {
                                    cursorShape: drag.active ? Qt.ClosedHandCursor : Qt.OpenHandCursor
                                }

                                // The layout moves from row to row below the pointer.
                                DragHandler {
                                    id: drag

                                    property int _place: 0

                                    target: null
                                    xAxis.enabled: false
                                    onActiveChanged: {
                                        if (active)
                                            _place = row.index;
                                        else if (grip.activeFocus)
                                            rows.itemAt(_place)?.grip.forceActiveFocus(Qt.MouseFocusReason);
                                    }
                                    onActiveTranslationChanged: {
                                        if (!active)
                                            return;
                                        const to = Math.max(0, Math.min(rows.count - 1, row.index + Math.round(activeTranslation.y / row.height)));
                                        if (root.controller.moveLayout(_place, to))
                                            _place = to;
                                    }
                                }
                            }
                        }
                    }
                }

                SettingRow {
                    text: PhosphorI18n.i18n("Add layout")

                    Style.Button {
                        id: addButton

                        objectName: "keyboardLayoutAdd"
                        text: PhosphorI18n.i18n("Add")
                        enabled: root.controller.canAddLayout
                        Accessible.name: PhosphorI18n.i18n("Add layout")
                        onClicked: layoutDialog.show(root.controller.otherLayouts(), [])
                    }
                }

                PageRow {
                    page: root
                    anchor: "layoutToggleShortcut"
                    text: PhosphorI18n.i18n("Layout switch shortcut")
                    modified: root.controller.layoutToggleShortcut !== ""
                    onReset: root.controller.layoutToggleShortcut = ""

                    ValueList {
                        objectName: "layoutToggleShortcutControl"
                        options: [
                            {
                                "value": "",
                                "text": PhosphorI18n.i18nc("no keyboard shortcut", "None")
                            },
                            {
                                "value": "grp:alt_shift_toggle",
                                "text": PhosphorI18n.i18n("Alt+Shift")
                            },
                            {
                                "value": "grp:ctrl_shift_toggle",
                                "text": PhosphorI18n.i18n("Ctrl+Shift")
                            },
                            {
                                "value": "grp:win_space_toggle",
                                "text": PhosphorI18n.i18n("Meta+Space")
                            },
                            {
                                "value": "grp:caps_toggle",
                                "text": PhosphorI18n.i18n("Caps Lock")
                            }
                        ]
                        value: root.controller.layoutToggleShortcut
                        otherText: root.controller.optionText(root.controller.layoutToggleShortcut)
                        Accessible.name: PhosphorI18n.i18n("Layout switch shortcut")
                        onPicked: shortcut => root.controller.layoutToggleShortcut = shortcut
                    }
                }

                SwitchRow {
                    page: root
                    anchor: "perWindowLayout"
                    text: PhosphorI18n.i18n("Separate layout for each window")
                    value: root.controller.perWindowLayout
                    modified: value
                    onReset: root.controller.perWindowLayout = false
                    onEdited: separate => root.controller.perWindowLayout = separate
                }
            }
        }

        SettingSection {
            text: PhosphorI18n.i18nc("the keys of a keyboard", "Keys")

            SettingGroup {
                width: parent.width

                PageRow {
                    page: root
                    anchor: "keyboardModel"
                    text: PhosphorI18n.i18n("Keyboard model")
                    modified: root.controller.hasKeyboardModel
                    onReset: root.controller.keyboardModel = ""

                    ValueList {
                        objectName: "keyboardModelControl"
                        options: [
                            {
                                "value": "",
                                "text": PhosphorI18n.i18n("Automatic")
                            }
                        ].concat(root.controller.keyboardModels)
                        // Rules with no model are none of the options.
                        value: root.controller.keyboardModel === "" && root.controller.hasKeyboardModel ? null : root.controller.keyboardModel
                        otherText: root.controller.keyboardModelText
                        Accessible.name: PhosphorI18n.i18n("Keyboard model")
                        onPicked: model => root.controller.keyboardModel = model
                    }
                }

                PageRow {
                    page: root
                    anchor: "composeKey"
                    text: PhosphorI18n.i18n("Compose key")
                    modified: root.controller.composeKey !== ""
                    onReset: root.controller.composeKey = ""

                    ValueList {
                        objectName: "composeKeyControl"
                        options: [
                            {
                                "value": "",
                                "text": PhosphorI18n.i18nc("no compose key", "None")
                            },
                            {
                                "value": "compose:ralt",
                                "text": PhosphorI18n.i18n("Right Alt")
                            },
                            {
                                "value": "compose:rwin",
                                "text": PhosphorI18n.i18n("Right Meta")
                            },
                            {
                                "value": "compose:menu",
                                "text": PhosphorI18n.i18nc("a key of the keyboard", "Menu")
                            },
                            {
                                "value": "compose:rctrl",
                                "text": PhosphorI18n.i18n("Right Ctrl")
                            },
                            {
                                "value": "compose:caps",
                                "text": PhosphorI18n.i18n("Caps Lock")
                            }
                        ]
                        value: root.controller.composeKey
                        otherText: root.controller.optionText(root.controller.composeKey)
                        Accessible.name: PhosphorI18n.i18n("Compose key")
                        onPicked: key => root.controller.composeKey = key
                    }
                }

                PageRow {
                    page: root
                    anchor: "keyboardOptions"
                    text: PhosphorI18n.i18n("More options")
                    modified: root.controller.keyboardOptions.length > 0
                    onReset: root.controller.keyboardOptions = []

                    Style.Button {
                        objectName: "keyboardOptionsControl"
                        text: PhosphorI18n.i18n("Select")
                        Accessible.name: PhosphorI18n.i18n("More options")
                        onClicked: optionDialog.show(root.controller.otherOptions(), root.controller.keyboardOptions)
                    }
                }

                SwitchRow {
                    page: root
                    anchor: "numlockOnStartup"
                    text: PhosphorI18n.i18n("Num Lock on startup")
                    value: root.controller.numlockOnStartup
                    modified: value
                    onReset: root.controller.numlockOnStartup = false
                    onEdited: on => root.controller.numlockOnStartup = on
                }

                SliderRow {
                    page: root
                    anchor: "repeatRate"
                    text: PhosphorI18n.i18n("Repeat rate")
                    from: root.controller.minRepeatRate
                    to: root.controller.maxRepeatRate
                    stepSize: 5
                    suffix: PhosphorI18n.i18nc("unit, times in one second", "/s")
                    offText: PhosphorI18n.i18nc("no key repeat", "Off")
                    value: root.controller.repeatRate
                    modified: value !== root.controller.defaults.repeatRate
                    onReset: root.controller.repeatRate = root.controller.defaults.repeatRate
                    onEdited: rate => root.controller.repeatRate = rate
                }

                SliderRow {
                    page: root
                    anchor: "repeatDelayMs"
                    text: PhosphorI18n.i18n("Repeat delay")
                    from: root.controller.minRepeatDelayMs
                    to: root.controller.maxRepeatDelayMs
                    stepSize: 25
                    suffix: PhosphorI18n.i18nc("unit, milliseconds", "ms")
                    value: root.controller.repeatDelayMs
                    modified: value !== root.controller.defaults.repeatDelayMs
                    onReset: root.controller.repeatDelayMs = root.controller.defaults.repeatDelayMs
                    onEdited: delay => root.controller.repeatDelayMs = delay
                }
            }
        }
    }

    PickDialog {
        id: layoutDialog

        objectName: "layoutDialog"
        title: PhosphorI18n.i18n("Add layout")
        acceptText: PhosphorI18n.i18n("Add")
        onPicked: values => root.controller.addLayout(values[0])
        // With four layouts the button is off, so the keys go to the new layout.
        onClosed: (addButton.enabled ? addButton : rows.itemAt(rows.count - 1)?.removeButton)?.forceActiveFocus(Qt.TabFocusReason)
    }

    PickDialog {
        id: optionDialog

        objectName: "optionDialog"
        title: PhosphorI18n.i18n("More options")
        acceptText: PhosphorI18n.i18n("Select")
        isMultiple: true
        onPicked: values => root.controller.keyboardOptions = values
    }
}
