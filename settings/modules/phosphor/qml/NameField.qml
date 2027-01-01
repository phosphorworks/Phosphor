// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import Phosphor.Design
import Phosphor.Style as Style
import org.phosphor.compositor.controlmodule

// A name that the user types in a row, with the button that takes it and one that leaves the old state.
Row {
    id: root

    required property string actionText
    required property string label

    signal accepted(name: string)
    signal cancelled

    function start(name: string): void {
        field.text = name;
        field.errorText = "";
        field.forceActiveFocus(Qt.TabFocusReason);
        field.selectAll();
    }

    // The name that the user typed stays.
    function takeFocus(): void {
        field.forceActiveFocus(Qt.TabFocusReason);
    }

    function fail(error: string): void {
        field.errorText = error;
        field.forceActiveFocus(Qt.TabFocusReason);
    }

    spacing: Metrics.space8

    Style.TextField {
        id: field

        objectName: root.objectName + "Field"
        anchors.verticalCenter: parent.verticalCenter
        width: 200
        maximumLength: 64
        placeholderText: PhosphorI18n.i18n("Name")
        Accessible.name: PhosphorI18n.i18nc("a setting and one of its parts", "%1, %2", root.label, placeholderText)
        onTextEdited: errorText = ""
        onAccepted: root.accepted(text)
        Keys.onEscapePressed: root.cancelled()
    }

    IconButton {
        objectName: root.objectName + "Cancel"
        anchors.verticalCenter: parent.verticalCenter
        iconName: "close"
        text: PhosphorI18n.i18n("Cancel")
        onClicked: root.cancelled()
    }

    Style.Button {
        objectName: root.objectName + "Accept"
        anchors.verticalCenter: parent.verticalCenter
        text: root.actionText
        Accessible.name: PhosphorI18n.i18nc("a setting and its button", "%1, %2", root.label, text)
        onClicked: root.accepted(field.text)
    }
}
