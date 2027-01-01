// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import Phosphor.Design
import org.phosphor.compositor.controlmodule

// The tab "X11 and graphics" of the page Compatibility
Column {
    id: root

    required property QtObject domain

    spacing: Metrics.gapSection

    ExtensionPage {
        id: place

        tab: root
    }

    SettingSection {
        width: parent.width
        text: PhosphorI18n.i18n("X11 apps")

        InlineMessage {
            objectName: "xwaylandNote"
            width: parent.width
            text: PhosphorI18n.i18n("Start the session again to turn X11 apps on or off.")
        }

        SettingGroup {
            width: parent.width

            SwitchRow {
                page: place
                anchor: "xwaylandEnabled"
                text: PhosphorI18n.i18n("Enable")
                accessibleName: PhosphorI18n.i18n("Enable X11 apps")
                value: root.domain?.xwaylandEnabled ?? true
                modified: value !== (root.domain?.defaults.xwaylandEnabled ?? value)
                onReset: root.domain.xwaylandEnabled = root.domain.defaults.xwaylandEnabled
                onEdited: on => root.domain.xwaylandEnabled = on
            }

            ChoiceRow {
                page: place
                anchor: "xwaylandScaleMode"
                text: PhosphorI18n.i18n("Scaled by")
                options: [
                    {
                        "value": "app",
                        "text": PhosphorI18n.i18nc("what scales an X11 app", "App")
                    },
                    {
                        "value": "compositor",
                        "text": "Phosphor"
                    },
                    {
                        "value": "unscaled",
                        "text": PhosphorI18n.i18nc("what scales an X11 app", "None")
                    }
                ]
                value: root.domain?.xwaylandScaleMode ?? "app"
                modified: value !== (root.domain?.defaults.xwaylandScaleMode ?? value)
                onReset: root.domain.xwaylandScaleMode = root.domain.defaults.xwaylandScaleMode
                onEdited: mode => root.domain.xwaylandScaleMode = mode
            }
        }
    }

    SettingSection {
        width: parent.width
        text: PhosphorI18n.i18n("Graphics")

        SettingGroup {
            width: parent.width

            ValueListRow {
                page: place
                anchor: "primaryGpu"
                text: PhosphorI18n.i18n("Graphics card")
                options: [
                    {
                        "value": "",
                        "text": PhosphorI18n.i18n("Automatic")
                    },
                    ...(root.domain?.graphicsCards ?? [])]
                value: root.domain?.primaryGpu ?? ""
                modified: value !== (root.domain?.defaults.primaryGpu ?? value)
                onReset: root.domain.primaryGpu = root.domain.defaults.primaryGpu
                onEdited: card => root.domain.primaryGpu = card
            }

            SwitchRow {
                page: place
                anchor: "explicitSync"
                text: PhosphorI18n.i18n("Explicit sync")
                value: root.domain?.explicitSync ?? true
                modified: value !== (root.domain?.defaults.explicitSync ?? value)
                onReset: root.domain.explicitSync = root.domain.defaults.explicitSync
                onEdited: on => root.domain.explicitSync = on
            }

            ChoiceRow {
                page: place
                anchor: "cursorHardwarePolicy"
                text: PhosphorI18n.i18n("Hardware pointer")
                options: [
                    {
                        "value": "auto",
                        "text": PhosphorI18n.i18n("Automatic")
                    },
                    {
                        "value": "software",
                        "text": PhosphorI18n.i18n("Off")
                    }
                ]
                value: root.domain?.cursorHardwarePolicy ?? "auto"
                modified: value !== (root.domain?.defaults.cursorHardwarePolicy ?? value)
                onReset: root.domain.cursorHardwarePolicy = root.domain.defaults.cursorHardwarePolicy
                onEdited: policy => root.domain.cursorHardwarePolicy = policy
            }
        }
    }
}
