// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import Phosphor.Design

// The field at the bottom of a small workspace where the user gives it a name. The item gets higher while the field shows an
// error, because the error is a box below the field.
FocusScope {
    id: root

    required property QtObject overview
    required property int fieldHeight
    // The focus ring of a field with an error is outside the field, and the window cuts what is outside of it.
    readonly property int ringRoom: Math.ceil(Metrics.focusOffset)

    focus: true
    implicitHeight: fieldHeight + 2 * ringRoom + (field.errorText === "" ? 0 : 2 * Metrics.fieldHeight)

    InputField {
        id: field

        anchors.left: parent.left
        anchors.margins: root.ringRoom
        anchors.right: parent.right
        anchors.top: parent.top
        height: root.fieldHeight
        focus: true
        font.pixelSize: Metrics.textLabel
        placeholderText: qsTr("Name")
        text: root.overview?.renamedText ?? ""
        onAccepted: if (!root.overview.finishRename(text))
            errorText = qsTr("This name is too long.")
        onTextEdited: errorText = ""
        Component.onCompleted: {
            forceActiveFocus();
            selectAll();
        }

        Accessible.name: qsTr("Workspace name")
        Keys.onEscapePressed: root.overview.cancelRename()
    }
}
