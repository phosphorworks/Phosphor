// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import Phosphor.Design
import Phosphor.Style as Style

// A list of `options`, each { value, text }. A value that is none of them shows as `otherText`.
Style.ComboBox {
    id: root

    required property var options
    required property var value
    property string otherText: String(value)
    readonly property int _index: options.findIndex(option => option.value === value)

    signal picked(value: var)

    // The width of the longest text. The font is an argument, because advanceWidth() does not tell of a new font.
    function _widest(font: font): real {
        return options.reduce((width, option) => Math.max(width, metrics.advanceWidth(option.text)), 0);
    }

    model: options
    textRole: "text"
    currentIndex: _index
    displayText: _index < 0 ? otherText : options[_index].text
    Accessible.description: displayText
    // Each text fits in the open list, which ends at the same edge as the control.
    popup.width: Math.max(width, Math.ceil(_widest(metrics.font)) + 2 * (Metrics.space10 + Metrics.space4))
    popup.x: width - popup.width
    // New options set the index of the control, which replaces the binding.
    onModelChanged: currentIndex = Qt.binding(() => root._index)
    onActivated: index => {
        root.picked(options[index].value);
        currentIndex = Qt.binding(() => root._index);
    }

    FontMetrics {
        id: metrics

        font: root.font
    }
}
