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

    readonly property var _scaleModeOptions: [
        {
            "text": PhosphorI18n.i18n("App-scaled (HiDPI)"),
            "value": "app"
        },
        {
            "text": PhosphorI18n.i18n("Compositor-scaled"),
            "value": "compositor"
        },
        {
            "text": PhosphorI18n.i18n("Unscaled (zero-scaling)"),
            "value": "unscaled"
        }
    ]

    function _indexForValue(options: var, value: string): int {
        if (!options || options.length === 0)
            return -1;
        for (let i = 0; i < options.length; ++i) {
            if (String(options[i].value ?? "") === value)
                return i;
        }
        return 0;
    }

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
            id: xwaylandSection

            objectName: "sectionXwayland"
            text: PhosphorI18n.i18n("XWayland compatibility")

            InlineMessage {
                id: restartNotice

                objectName: "xwaylandRestartNotice"
                width: parent.width
                kind: "info"
                visible: root.controller.restartRequired
                text: PhosphorI18n.i18n("Restart the Phosphor session to start or stop XWayland.")
            }

            SettingGroup {
                width: parent.width

                SettingRow {
                    id: xwaylandEnabledRow

                    objectName: "rowXwaylandEnabled"
                    text: PhosphorI18n.i18n("Enable rootless XWayland")
                    modified: !root.controller.enabled
                    onReset: root.controller.enabled = true

                    Component.onCompleted: root.registerSearchAnchor("xwaylandEnabled", xwaylandEnabledRow)
                    Component.onDestruction: root.unregisterSearchAnchor("xwaylandEnabled", xwaylandEnabledRow)

                    Style.Switch {
                        id: xwaylandEnabledSwitch

                        objectName: "xwaylandEnabledSwitch"
                        Accessible.name: xwaylandEnabledRow.text
                        onToggled: root.controller.enabled = checked

                        Binding {
                            target: xwaylandEnabledSwitch
                            property: "checked"
                            value: root.controller.enabled
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: xwaylandScaleModeRow

                    objectName: "rowXwaylandScaleMode"
                    text: PhosphorI18n.i18n("X11 scaling mode")
                    modified: root.controller.scaleMode !== "app"
                    onReset: root.controller.scaleMode = "app"

                    Component.onCompleted: root.registerSearchAnchor("xwaylandScaleMode", xwaylandScaleModeRow)
                    Component.onDestruction: root.unregisterSearchAnchor("xwaylandScaleMode", xwaylandScaleModeRow)

                    Style.ComboBox {
                        id: xwaylandScaleModeCombo

                        readonly property int _targetIndex: root._indexForValue(root._scaleModeOptions, root.controller.scaleMode)

                        objectName: "xwaylandScaleModeCombo"
                        implicitWidth: Math.min(240, Math.max(180, Math.round(pageColumn.width * 0.42)))
                        Accessible.name: xwaylandScaleModeRow.text
                        model: root._scaleModeOptions.map(o => o.text)
                        onModelChanged: {
                            if (!popup.visible)
                                currentIndex = _targetIndex;
                        }
                        onActivated: index => {
                            if (index >= 0 && index < root._scaleModeOptions.length)
                                root.controller.scaleMode = String(root._scaleModeOptions[index].value);
                        }

                        Binding {
                            target: xwaylandScaleModeCombo
                            property: "currentIndex"
                            value: xwaylandScaleModeCombo._targetIndex
                            when: !xwaylandScaleModeCombo.popup.visible
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: xwaylandScaleModeCombo.popup
                            property: "width"
                            value: Math.max(xwaylandScaleModeCombo.width, Math.min(300, pageColumn.width - 2 * Metrics.space8))
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: xwaylandScaleModeCombo.popup
                            property: "x"
                            value: xwaylandScaleModeCombo.width - xwaylandScaleModeCombo.popup.width
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: xwaylandScaleModeCombo.popup
                            property: "leftMargin"
                            value: Metrics.space8
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: xwaylandScaleModeCombo.popup
                            property: "rightMargin"
                            value: Metrics.space8
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }
            }
        }
    }
}
