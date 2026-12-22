// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Controls as QQC2
import QtQuick.Layouts
import org.kde.kirigami as Kirigami
import org.phosphor.control
import org.phosphor.compositor.controlmodule

SettingsFlickable {
    id: root

    required property QtObject controller
    required property ApplicationController settingsApp

    clip: true
    naturalContentHeight: column.implicitHeight

    ColumnLayout {
        id: column

        width: parent.width
        spacing: Kirigami.Units.largeSpacing

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Window focus and pointer")

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                SettingsRow {
                    title: PhosphorI18n.i18n("Focus policy")
                    description: PhosphorI18n.i18n("Choose how pointer movement and clicks move keyboard focus.")
                    searchAnchor: "focusPolicy"

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("Focus policy")
                        textRole: "text"
                        valueRole: "value"
                        model: [
                            {
                                text: PhosphorI18n.i18n("Click to focus"),
                                value: "click"
                            },
                            {
                                text: PhosphorI18n.i18n("Follow mouse"),
                                value: "follow-mouse"
                            },
                            {
                                text: PhosphorI18n.i18n("Sloppy focus"),
                                value: "sloppy"
                            }
                        ]
                        storedValue: root.controller.focusPolicy
                        onActivated: root.controller.focusPolicy = currentValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Raise on click")
                    description: PhosphorI18n.i18n("Raise a window when you click inside it.")
                    searchAnchor: "raiseOnClick"

                    SettingsSwitch {
                        checked: root.controller.raiseOnClick
                        accessibleName: PhosphorI18n.i18n("Raise on click")
                        onToggled: newValue => root.controller.raiseOnClick = newValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Raise on focus")
                    description: PhosphorI18n.i18n("Raise a window when it receives keyboard focus.")
                    searchAnchor: "raiseOnFocus"

                    SettingsSwitch {
                        checked: root.controller.raiseOnFocus
                        accessibleName: PhosphorI18n.i18n("Raise on focus")
                        onToggled: newValue => root.controller.raiseOnFocus = newValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Warp pointer to focused window")
                    description: PhosphorI18n.i18n("Move the pointer to the center of a window when focus changes.")
                    searchAnchor: "warpMouseToFocus"

                    SettingsSwitch {
                        checked: root.controller.warpMouseToFocus
                        accessibleName: PhosphorI18n.i18n("Warp pointer to focused window")
                        onToggled: newValue => root.controller.warpMouseToFocus = newValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Focus-follows-mouse delay")
                    description: PhosphorI18n.i18n("Milliseconds to wait before pointer hover moves focus.")
                    searchAnchor: "focusFollowsMouseDelayMs"

                    SettingsSpinBox {
                        id: ffmDelaySpin

                        from: root.controller.minFfmDelayMs
                        to: root.controller.maxFfmDelayMs
                        stepSize: 25
                        editable: true
                        unitText: PhosphorI18n.i18nc("milliseconds unit suffix", "ms")
                        accessibleName: PhosphorI18n.i18n("Focus-follows-mouse delay")
                        onValueModified: newValue => root.controller.focusFollowsMouseDelayMs = newValue

                        Binding on value {
                            value: root.controller.focusFollowsMouseDelayMs
                            when: !ffmDelaySpin.editing
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Middle-click paste")
                    description: PhosphorI18n.i18n("Enable primary selection clipboard and middle-click paste.")
                    searchAnchor: "middleClickPaste"

                    SettingsSwitch {
                        checked: root.controller.middleClickPaste
                        accessibleName: PhosphorI18n.i18n("Middle-click paste")
                        onToggled: newValue => root.controller.middleClickPaste = newValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Focus-stealing prevention")
                    description: PhosphorI18n.i18n("Control when background windows may take keyboard focus.")
                    searchAnchor: "focusStealingPrevention"

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("Focus-stealing prevention")
                        textRole: "text"
                        valueRole: "value"
                        model: [
                            {
                                text: PhosphorI18n.i18n("None"),
                                value: "none"
                            },
                            {
                                text: PhosphorI18n.i18n("Low"),
                                value: "low"
                            },
                            {
                                text: PhosphorI18n.i18n("Medium"),
                                value: "medium"
                            },
                            {
                                text: PhosphorI18n.i18n("High"),
                                value: "high"
                            },
                            {
                                text: PhosphorI18n.i18n("Extreme"),
                                value: "extreme"
                            }
                        ]
                        storedValue: root.controller.focusStealingPrevention
                        onActivated: root.controller.focusStealingPrevention = currentValue
                    }
                }
            }
        }

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Keyboard")

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                SettingsRow {
                    title: PhosphorI18n.i18n("XKB layout")
                    description: PhosphorI18n.i18n("Comma-separated XKB layout codes such as us or de.")
                    searchAnchor: "xkbLayout"

                    QQC2.TextField {
                        id: xkbLayoutField

                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("XKB layout")
                        placeholderText: "us"
                        onTextEdited: root.controller.xkbLayout = text

                        Binding on text {
                            value: root.controller.xkbLayout
                            when: !xkbLayoutField.activeFocus
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("XKB variant")
                    description: PhosphorI18n.i18n("Optional layout variant such as colemak or intl.")

                    QQC2.TextField {
                        id: xkbVariantField

                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("XKB variant")
                        onTextEdited: root.controller.xkbVariant = text

                        Binding on text {
                            value: root.controller.xkbVariant
                            when: !xkbVariantField.activeFocus
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("XKB options")
                    description: PhosphorI18n.i18n("Optional XKB options such as ctrl:nocaps.")

                    QQC2.TextField {
                        id: xkbOptionsField

                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("XKB options")
                        onTextEdited: root.controller.xkbOptions = text

                        Binding on text {
                            value: root.controller.xkbOptions
                            when: !xkbOptionsField.activeFocus
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("XKB model")
                    description: PhosphorI18n.i18n("Optional keyboard model such as pc105.")

                    QQC2.TextField {
                        id: xkbModelField

                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("XKB model")
                        placeholderText: "pc105"
                        onTextEdited: root.controller.xkbModel = text

                        Binding on text {
                            value: root.controller.xkbModel
                            when: !xkbModelField.activeFocus
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("XKB rules")
                    description: PhosphorI18n.i18n("Optional XKB rules set such as evdev.")

                    QQC2.TextField {
                        id: xkbRulesField

                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("XKB rules")
                        placeholderText: "evdev"
                        onTextEdited: root.controller.xkbRules = text

                        Binding on text {
                            value: root.controller.xkbRules
                            when: !xkbRulesField.activeFocus
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Layout toggle shortcut")
                    description: PhosphorI18n.i18n("XKB group toggle option for switching between keyboard layouts.")
                    searchAnchor: "layoutToggleShortcut"

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("Layout toggle shortcut")
                        textRole: "text"
                        valueRole: "value"
                        model: root.controller.layoutToggleOptions
                        storedValue: root.controller.layoutToggleShortcut
                        onActivated: root.controller.layoutToggleShortcut = currentValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Compose key")
                    description: PhosphorI18n.i18n("Key that starts accented and special character sequences.")
                    searchAnchor: "composeKey"

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("Compose key")
                        textRole: "text"
                        valueRole: "value"
                        model: root.controller.composeKeyOptions
                        storedValue: root.controller.composeKey
                        onActivated: root.controller.composeKey = currentValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Enable NumLock on startup")
                    description: PhosphorI18n.i18n("Turn on NumLock when the compositor initializes the keymap.")
                    searchAnchor: "numlockOnStartup"

                    SettingsSwitch {
                        checked: root.controller.numlockOnStartup
                        accessibleName: PhosphorI18n.i18n("Enable NumLock on startup")
                        onToggled: newValue => root.controller.numlockOnStartup = newValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Per-window keyboard layout")
                    description: PhosphorI18n.i18n("Remember and restore the active layout separately for each window.")
                    searchAnchor: "perWindowLayout"

                    SettingsSwitch {
                        checked: root.controller.perWindowLayout
                        accessibleName: PhosphorI18n.i18n("Per-window keyboard layout")
                        onToggled: newValue => root.controller.perWindowLayout = newValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Repeat rate")
                    description: PhosphorI18n.i18n("Repeated characters per second while a key stays pressed.")
                    searchAnchor: "repeatRate"

                    SettingsSpinBox {
                        id: repeatRateSpin

                        from: root.controller.minRepeatRate
                        to: root.controller.maxRepeatRate
                        stepSize: 5
                        unitText: PhosphorI18n.i18nc("characters per second unit suffix", "/s")
                        accessibleName: PhosphorI18n.i18n("Repeat rate")
                        onValueModified: newValue => root.controller.repeatRate = newValue

                        Binding on value {
                            value: root.controller.repeatRate
                            when: !repeatRateSpin.editing
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Repeat delay")
                    description: PhosphorI18n.i18n("Milliseconds before a held key starts repeating.")
                    searchAnchor: "repeatDelayMs"

                    SettingsSpinBox {
                        id: repeatDelaySpin

                        from: root.controller.minRepeatDelayMs
                        to: root.controller.maxRepeatDelayMs
                        stepSize: 25
                        editable: true
                        unitText: PhosphorI18n.i18nc("milliseconds unit suffix", "ms")
                        accessibleName: PhosphorI18n.i18n("Repeat delay")
                        onValueModified: newValue => root.controller.repeatDelayMs = newValue

                        Binding on value {
                            value: root.controller.repeatDelayMs
                            when: !repeatDelaySpin.editing
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }
            }
        }

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Mouse")

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                SettingsRow {
                    title: PhosphorI18n.i18n("Pointer speed")
                    description: PhosphorI18n.i18n("Pointer acceleration speed from -100% to +100%.")
                    searchAnchor: "mouseAccelSpeed"

                    SettingsSlider {
                        from: root.controller.minAccelSpeedPercent
                        to: root.controller.maxAccelSpeedPercent
                        stepSize: 5
                        tickMarkStepSize: 50
                        labelWidth: Kirigami.Units.gridUnit * 4
                        value: Math.round(root.controller.mouseAccelSpeed * 100)
                        accessibleName: PhosphorI18n.i18n("Mouse pointer speed")
                        onMoved: newValue => root.controller.mouseAccelSpeed = newValue / 100.0
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Acceleration profile")
                    description: PhosphorI18n.i18n("Adaptive scales with speed. Flat keeps pointer motion linear.")

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("Mouse acceleration profile")
                        textRole: "text"
                        valueRole: "value"
                        model: [
                            {
                                text: PhosphorI18n.i18n("Adaptive"),
                                value: "adaptive"
                            },
                            {
                                text: PhosphorI18n.i18n("Flat"),
                                value: "flat"
                            }
                        ]
                        storedValue: root.controller.mouseAccelProfile
                        onActivated: root.controller.mouseAccelProfile = currentValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Natural scrolling")
                    description: PhosphorI18n.i18n("Invert mouse wheel scrolling direction.")
                    searchAnchor: "mouseNaturalScroll"

                    SettingsSwitch {
                        checked: root.controller.mouseNaturalScroll
                        accessibleName: PhosphorI18n.i18n("Mouse natural scrolling")
                        onToggled: newValue => root.controller.mouseNaturalScroll = newValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Left-handed buttons")
                    description: PhosphorI18n.i18n("Swap primary and secondary mouse buttons.")

                    SettingsSwitch {
                        checked: root.controller.mouseLeftHanded
                        accessibleName: PhosphorI18n.i18n("Mouse left-handed buttons")
                        onToggled: newValue => root.controller.mouseLeftHanded = newValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Middle-button emulation")
                    description: PhosphorI18n.i18n("Press left and right mouse buttons together for middle click.")

                    SettingsSwitch {
                        checked: root.controller.mouseMiddleEmulation
                        accessibleName: PhosphorI18n.i18n("Mouse middle-button emulation")
                        onToggled: newValue => root.controller.mouseMiddleEmulation = newValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Scroll speed multiplier")
                    description: PhosphorI18n.i18n("Scale mouse wheel scroll distance (100% is default).")

                    SettingsSlider {
                        from: root.controller.minScrollFactorPercent
                        to: root.controller.maxScrollFactorPercent
                        stepSize: 10
                        tickMarkStepSize: 100
                        labelWidth: Kirigami.Units.gridUnit * 5
                        value: Math.round(root.controller.mouseScrollFactor * 100)
                        accessibleName: PhosphorI18n.i18n("Mouse scroll speed multiplier")
                        onMoved: newValue => root.controller.mouseScrollFactor = newValue / 100.0
                    }
                }
            }
        }

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Touchpad")

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                SettingsRow {
                    title: PhosphorI18n.i18n("Tap to click")
                    description: PhosphorI18n.i18n("Tap the touchpad surface to send mouse clicks.")
                    searchAnchor: "touchpadTapToClick"

                    SettingsSwitch {
                        checked: root.controller.touchpadTapToClick
                        accessibleName: PhosphorI18n.i18n("Tap to click")
                        onToggled: newValue => root.controller.touchpadTapToClick = newValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Tap and drag")
                    description: PhosphorI18n.i18n("Double-tap and hold to drag windows and selections.")

                    SettingsSwitch {
                        checked: root.controller.touchpadTapAndDrag
                        accessibleName: PhosphorI18n.i18n("Tap and drag")
                        onToggled: newValue => root.controller.touchpadTapAndDrag = newValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Tap drag lock")
                    description: PhosphorI18n.i18n("Keep dragging briefly when you lift your finger.")

                    SettingsSwitch {
                        checked: root.controller.touchpadTapDragLock
                        accessibleName: PhosphorI18n.i18n("Tap drag lock")
                        onToggled: newValue => root.controller.touchpadTapDragLock = newValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Natural scrolling")
                    description: PhosphorI18n.i18n("Move content in the same direction as your fingers.")
                    searchAnchor: "touchpadNaturalScroll"

                    SettingsSwitch {
                        checked: root.controller.touchpadNaturalScroll
                        accessibleName: PhosphorI18n.i18n("Touchpad natural scrolling")
                        onToggled: newValue => root.controller.touchpadNaturalScroll = newValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Disable while typing")
                    description: PhosphorI18n.i18n("Ignore accidental palm touches while typing.")
                    searchAnchor: "touchpadDisableWhileTyping"

                    SettingsSwitch {
                        checked: root.controller.touchpadDisableWhileTyping
                        accessibleName: PhosphorI18n.i18n("Disable touchpad while typing")
                        onToggled: newValue => root.controller.touchpadDisableWhileTyping = newValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Scroll method")
                    description: PhosphorI18n.i18n("Gesture used to scroll on the touchpad.")

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("Touchpad scroll method")
                        textRole: "text"
                        valueRole: "value"
                        model: [
                            {
                                text: PhosphorI18n.i18n("Two fingers"),
                                value: "two-finger"
                            },
                            {
                                text: PhosphorI18n.i18n("Edge"),
                                value: "edge"
                            },
                            {
                                text: PhosphorI18n.i18n("On button down"),
                                value: "on-button-down"
                            },
                            {
                                text: PhosphorI18n.i18n("None"),
                                value: "none"
                            }
                        ]
                        storedValue: root.controller.touchpadScrollMethod
                        onActivated: root.controller.touchpadScrollMethod = currentValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Click method")
                    description: PhosphorI18n.i18n("How right and middle clicks map on a clickpad.")

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("Touchpad click method")
                        textRole: "text"
                        valueRole: "value"
                        model: [
                            {
                                text: PhosphorI18n.i18n("Button areas"),
                                value: "button-areas"
                            },
                            {
                                text: PhosphorI18n.i18n("Clickfinger"),
                                value: "clickfinger"
                            },
                            {
                                text: PhosphorI18n.i18n("None"),
                                value: "none"
                            }
                        ]
                        storedValue: root.controller.touchpadClickMethod
                        onActivated: root.controller.touchpadClickMethod = currentValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Touchpad speed")
                    description: PhosphorI18n.i18n("Pointer acceleration speed for touchpads (-100% to +100%).")

                    SettingsSlider {
                        from: root.controller.minAccelSpeedPercent
                        to: root.controller.maxAccelSpeedPercent
                        stepSize: 5
                        tickMarkStepSize: 50
                        labelWidth: Kirigami.Units.gridUnit * 4
                        value: Math.round(root.controller.touchpadAccelSpeed * 100)
                        accessibleName: PhosphorI18n.i18n("Touchpad speed")
                        onMoved: newValue => root.controller.touchpadAccelSpeed = newValue / 100.0
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Touchpad events")
                    description: PhosphorI18n.i18n("Keep the touchpad active or disable it when a mouse is connected.")

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 14
                        Accessible.name: PhosphorI18n.i18n("Touchpad events")
                        textRole: "text"
                        valueRole: "value"
                        model: [
                            {
                                text: PhosphorI18n.i18n("Always enabled"),
                                value: "enabled"
                            },
                            {
                                text: PhosphorI18n.i18n("Disable with external mouse"),
                                value: "disabled-on-external-mouse"
                            },
                            {
                                text: PhosphorI18n.i18n("Disabled"),
                                value: "disabled"
                            }
                        ]
                        storedValue: root.controller.touchpadSendEventsMode
                        onActivated: root.controller.touchpadSendEventsMode = currentValue
                    }
                }
            }
        }

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Trackpoint, tablet, and touch")

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                SettingsRow {
                    title: PhosphorI18n.i18n("Trackpoint speed")
                    description: PhosphorI18n.i18n("Pointer acceleration speed for pointing sticks (-100% to +100%).")

                    SettingsSlider {
                        from: root.controller.minAccelSpeedPercent
                        to: root.controller.maxAccelSpeedPercent
                        stepSize: 5
                        tickMarkStepSize: 50
                        labelWidth: Kirigami.Units.gridUnit * 4
                        value: Math.round(root.controller.trackpointAccelSpeed * 100)
                        accessibleName: PhosphorI18n.i18n("Trackpoint speed")
                        onMoved: newValue => root.controller.trackpointAccelSpeed = newValue / 100.0
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Trackpoint natural scrolling")
                    description: PhosphorI18n.i18n("Invert scrolling direction when using the trackpoint scroll button.")

                    SettingsSwitch {
                        checked: root.controller.trackpointNaturalScroll
                        accessibleName: PhosphorI18n.i18n("Trackpoint natural scrolling")
                        onToggled: newValue => root.controller.trackpointNaturalScroll = newValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Tablet target output")
                    description: PhosphorI18n.i18n("Connector name such as DP-1, or leave blank for all outputs.")
                    searchAnchor: "tabletOutputName"

                    QQC2.TextField {
                        id: tabletOutputField

                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("Tablet target output")
                        placeholderText: PhosphorI18n.i18n("All outputs")
                        onTextEdited: root.controller.tabletOutputName = text

                        Binding on text {
                            value: root.controller.tabletOutputName
                            when: !tabletOutputField.activeFocus
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Tablet rotation")
                    description: PhosphorI18n.i18n("Clockwise orientation offset for drawing tablets.")

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("Tablet rotation")
                        textRole: "text"
                        valueRole: "value"
                        model: [
                            {
                                text: PhosphorI18n.i18n("0 degrees"),
                                value: 0
                            },
                            {
                                text: PhosphorI18n.i18n("90 degrees"),
                                value: 90
                            },
                            {
                                text: PhosphorI18n.i18n("180 degrees"),
                                value: 180
                            },
                            {
                                text: PhosphorI18n.i18n("270 degrees"),
                                value: 270
                            }
                        ]
                        storedValue: root.controller.tabletRotationDegrees
                        onActivated: root.controller.tabletRotationDegrees = currentValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Tablet left-handed mode")
                    description: PhosphorI18n.i18n("Flip tablet orientation for left-handed drawing.")

                    SettingsSwitch {
                        checked: root.controller.tabletLeftHanded
                        accessibleName: PhosphorI18n.i18n("Tablet left-handed mode")
                        onToggled: newValue => root.controller.tabletLeftHanded = newValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Tablet relative mode")
                    description: PhosphorI18n.i18n("Treat stylus movement like a relative mouse instead of absolute mapping.")

                    SettingsSwitch {
                        checked: root.controller.tabletRelativeMode
                        accessibleName: PhosphorI18n.i18n("Tablet relative mode")
                        onToggled: newValue => root.controller.tabletRelativeMode = newValue
                    }
                }

                SettingsRow {
                    visible: !root.controller.tabletRelativeMode
                    title: PhosphorI18n.i18n("Tablet area: left edge")
                    description: PhosphorI18n.i18n("The part of the tablet that covers the screen.")
                    searchAnchor: "tabletArea"

                    SettingsSpinBox {
                        id: areaXSpin

                        from: 0
                        to: 90
                        stepSize: 5
                        unitText: "%"
                        accessibleName: PhosphorI18n.i18n("Tablet area: left edge")
                        onValueModified: newValue => root.controller.tabletAreaX = newValue

                        Binding on value {
                            value: root.controller.tabletAreaX
                            when: !areaXSpin.editing
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingsRow {
                    visible: !root.controller.tabletRelativeMode
                    title: PhosphorI18n.i18n("Tablet area: top edge")

                    SettingsSpinBox {
                        id: areaYSpin

                        from: 0
                        to: 90
                        stepSize: 5
                        unitText: "%"
                        accessibleName: PhosphorI18n.i18n("Tablet area: top edge")
                        onValueModified: newValue => root.controller.tabletAreaY = newValue

                        Binding on value {
                            value: root.controller.tabletAreaY
                            when: !areaYSpin.editing
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingsRow {
                    visible: !root.controller.tabletRelativeMode
                    title: PhosphorI18n.i18n("Tablet area: width")

                    SettingsSpinBox {
                        id: areaWidthSpin

                        from: 10
                        to: 100 - root.controller.tabletAreaX
                        stepSize: 5
                        unitText: "%"
                        accessibleName: PhosphorI18n.i18n("Tablet area: width")
                        onValueModified: newValue => root.controller.tabletAreaWidth = newValue

                        Binding on value {
                            value: root.controller.tabletAreaWidth
                            when: !areaWidthSpin.editing
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingsRow {
                    visible: !root.controller.tabletRelativeMode
                    title: PhosphorI18n.i18n("Tablet area: height")

                    SettingsSpinBox {
                        id: areaHeightSpin

                        from: 10
                        to: 100 - root.controller.tabletAreaY
                        stepSize: 5
                        unitText: "%"
                        accessibleName: PhosphorI18n.i18n("Tablet area: height")
                        onValueModified: newValue => root.controller.tabletAreaHeight = newValue

                        Binding on value {
                            value: root.controller.tabletAreaHeight
                            when: !areaHeightSpin.editing
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Tablet pressure gamma")
                    description: PhosphorI18n.i18n("Curve exponent applied to stylus pressure (100% is linear).")

                    SettingsSlider {
                        from: root.controller.minTabletPressureGammaPercent
                        to: root.controller.maxTabletPressureGammaPercent
                        stepSize: 5
                        tickMarkStepSize: 100
                        labelWidth: Kirigami.Units.gridUnit * 4
                        value: Math.round(root.controller.tabletPressureGamma * 100)
                        accessibleName: PhosphorI18n.i18n("Tablet pressure gamma")
                        onMoved: newValue => root.controller.tabletPressureGamma = newValue / 100.0
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Touchscreen target output")
                    description: PhosphorI18n.i18n("Connector name such as eDP-1 for absolute touch input.")

                    QQC2.TextField {
                        id: touchOutputField

                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("Touchscreen target output")
                        placeholderText: PhosphorI18n.i18n("Automatic")
                        onTextEdited: root.controller.touchOutputName = text

                        Binding on text {
                            value: root.controller.touchOutputName
                            when: !touchOutputField.activeFocus
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }
            }
        }

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Per-device overrides")

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                SettingsRow {
                    visible: root.controller.connectedDevices.length > 0
                    title: PhosphorI18n.i18n("Connected devices")
                    description: PhosphorI18n.i18n("Pick a connected libinput device to create an override.")

                    RowLayout {
                        spacing: Kirigami.Units.smallSpacing

                        WideComboBox {
                            id: connectedDeviceCombo

                            Layout.preferredWidth: Kirigami.Units.gridUnit * 14
                            Accessible.name: PhosphorI18n.i18n("Connected libinput device")
                            textRole: "name"
                            valueRole: "name"
                            model: root.controller.connectedDevices
                        }

                        QQC2.Button {
                            text: PhosphorI18n.i18n("Override")
                            icon.name: "list-add"
                            Accessible.name: PhosphorI18n.i18n("Add override for selected connected device")
                            enabled: connectedDeviceCombo.currentValue !== undefined && String(connectedDeviceCombo.currentValue).trim().length > 0
                            onClicked: {
                                root.holdContentHeight();
                                root.controller.addDeviceOverride(String(connectedDeviceCombo.currentValue));
                            }
                        }

                        QQC2.Button {
                            icon.name: "view-refresh"
                            Accessible.name: PhosphorI18n.i18n("Refresh connected input devices")
                            onClicked: root.controller.refreshDevices()
                        }
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Add device override")
                    description: PhosphorI18n.i18n("Match a connected libinput device by name substring.")
                    searchAnchor: "deviceOverrides"

                    RowLayout {
                        spacing: Kirigami.Units.smallSpacing

                        QQC2.TextField {
                            id: newOverrideNameField

                            Layout.preferredWidth: Kirigami.Units.gridUnit * 12
                            Accessible.name: PhosphorI18n.i18n("Device name match")
                            placeholderText: PhosphorI18n.i18n("Device name")
                        }

                        QQC2.Button {
                            text: PhosphorI18n.i18n("Add")
                            icon.name: "list-add"
                            Accessible.name: PhosphorI18n.i18n("Add device override")
                            enabled: newOverrideNameField.text.trim().length > 0
                            onClicked: {
                                root.holdContentHeight();
                                root.controller.addDeviceOverride(newOverrideNameField.text);
                                newOverrideNameField.text = "";
                            }
                        }
                    }
                }

                Repeater {
                    model: root.controller.deviceOverrides

                    delegate: SettingsRow {
                        required property int index
                        required property var modelData
                        readonly property string deviceLabel: modelData.matchName || PhosphorI18n.i18n("Unnamed device")

                        title: deviceLabel
                        description: PhosphorI18n.i18n("Override natural scrolling for this device.")

                        RowLayout {
                            spacing: Kirigami.Units.smallSpacing

                            QQC2.CheckBox {
                                text: PhosphorI18n.i18n("Natural scroll")
                                Accessible.name: PhosphorI18n.i18n("Natural scrolling for %1", deviceLabel)
                                checked: Boolean(modelData.naturalScroll)
                                onToggled: {
                                    root.holdContentHeight();
                                    root.controller.updateDeviceOverride(index, {
                                        naturalScroll: checked
                                    });
                                }
                            }

                            QQC2.Button {
                                text: PhosphorI18n.i18n("Remove")
                                icon.name: "edit-delete"
                                Accessible.name: PhosphorI18n.i18n("Remove device override %1", deviceLabel)
                                onClicked: {
                                    root.holdContentHeight();
                                    root.controller.removeDeviceOverride(index);
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}
