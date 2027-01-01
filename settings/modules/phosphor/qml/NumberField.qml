// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import Phosphor.Style as Style

// A number that changes in steps or that the user types. It shows `number` and sends `edited`, and it never changes
// `number`.
Style.SpinBox {
    id: root

    required property int number

    signal edited(value: int)

    // A text that is no number of the range does not stay in the field.
    function _showNumber(): void {
        const editor = contentItem as TextInput;
        if (editor)
            editor.text = Qt.binding(() => root.displayText);
    }

    value: number
    onNumberChanged: _showNumber()
    onValueModified: {
        edited(value);
        value = Qt.binding(() => root.number);
    }

    Connections {
        target: root.contentItem

        // The control reads the text after this signal.
        function onEditingFinished(): void {
            Qt.callLater(root._showNumber);
        }
    }
}
