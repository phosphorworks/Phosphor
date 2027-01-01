// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import Phosphor.Design
import Phosphor.Settings
import Phosphor.Style as Style
import org.phosphor.compositor.controlmodule

// A setting with a column for each kind of device in `devices`. `setting` is the end of the name of each property of the
// controller: "LeftHanded" for `mouseLeftHanded` and `touchpadLeftHanded`. The control is a list with `options`, a
// percentage from `from` to `to`, or else a switch.
SettingColumnsRow {
    id: root

    required property SettingsFlickable page
    required property string anchor
    required property QtObject controller
    required property string setting
    property var devices: ["mouse", "touchpad", "trackpoint"]
    property var options: []
    property int from: 0
    property int to: 0

    function _name(device: string): string {
        switch (device) {
        case "mouse":
            return PhosphorI18n.i18n("Mouse");
        case "touchpad":
            return PhosphorI18n.i18n("Touchpad");
        default:
            return PhosphorI18n.i18n("Trackpoint");
        }
    }

    function _edit(device: string, value: var): void {
        controller[device + setting] = value;
    }

    objectName: anchor + "Row"
    // A list is wider than a column beside the text, so its columns are below the text.
    wide: options.length > 0
    columns: devices.map(device => ({
                "id": device,
                "label": _name(device)
            }))
    // The columns do not change with a value, so the control that the user holds stays.
    modifiedColumns: {
        const modified = {};
        for (const device of devices)
            modified[device] = controller[device + setting] !== controller.defaults[device + setting];
        return modified;
    }
    columnDelegate: options.length > 0 ? listCell : to > from ? numberCell : switchCell
    onResetColumn: device => _edit(device, controller.defaults[device + setting])
    Component.onCompleted: page.registerSearchAnchor(anchor, root)

    Component {
        id: switchCell

        Style.Switch {
            id: cellSwitch

            readonly property string device: parent?.columnId ?? ""
            readonly property bool isOn: root.controller[device + root.setting] ?? false

            objectName: device + root.setting
            checked: isOn
            Accessible.name: PhosphorI18n.i18nc("setting, kind of device", "%1, %2", root.text, root._name(device))
            onToggled: {
                root._edit(device, checked);
                checked = Qt.binding(() => cellSwitch.isOn);
            }
        }
    }

    Component {
        id: numberCell

        NumberField {
            readonly property string device: parent?.columnId ?? ""
            readonly property real cellWidth: parent?.cellWidth ?? 0

            objectName: device + root.setting
            width: cellWidth > 0 ? cellWidth : implicitWidth
            from: root.from
            to: root.to
            stepSize: 5
            suffix: "%"
            number: Math.round((root.controller[device + root.setting] ?? 0) * 100)
            Accessible.name: PhosphorI18n.i18nc("setting, kind of device", "%1, %2", root.text, root._name(device))
            onEdited: percent => root._edit(device, percent / 100)
        }
    }

    Component {
        id: listCell

        ValueList {
            readonly property string device: parent?.columnId ?? ""
            readonly property real cellWidth: parent?.cellWidth ?? 0

            objectName: device + root.setting
            width: cellWidth > 0 ? cellWidth : implicitWidth
            options: root.options
            value: root.controller[device + root.setting] ?? ""
            otherText: {
                switch (value) {
                case "default":
                    return PhosphorI18n.i18n("Automatic");
                // Scroll methods that only a touchpad has, and that a file can give to another device.
                case "two-finger":
                    return PhosphorI18n.i18nc("how the touchpad scrolls", "Two fingers");
                case "edge":
                    return PhosphorI18n.i18nc("how the touchpad scrolls", "Edge");
                default:
                    return String(value);
                }
            }
            Accessible.name: PhosphorI18n.i18nc("setting, kind of device", "%1, %2", root.text, root._name(device))
            onPicked: picked => root._edit(device, picked)
        }
    }
}
