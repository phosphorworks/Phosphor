// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import Phosphor.Design
import org.phosphor.compositor.controlmodule

// The tab "Color" of the page Screens.
Column {
    id: root

    // The screens are in the domain of the tab "Size and position".
    required property QtObject domain
    readonly property QtObject _source: domain?.source ?? null
    readonly property var _screens: _source?.screens ?? []
    property string _name: ""
    // Null is all screens.
    readonly property var _screen: _screens.find(screen => screen.name === _name) ?? null
    readonly property bool _hdr: (_screen ? _screen.hdr : _source?.hdr) ?? false
    readonly property bool _canHdr: _screen?.hdrCapable ?? true

    spacing: Metrics.gapSection

    ExtensionPage {
        id: place

        tab: root
    }

    SettingSection {
        objectName: "sectionColor"
        width: parent.width
        text: PhosphorI18n.i18n("Color")

        trailing: ScreenBar {
            objectName: "colorScreenBar"
            label: PhosphorI18n.i18n("Screen of %1", PhosphorI18n.i18n("Color"))
            screens: root._screens.map(screen => screen.name)
            currentScreen: root._screen?.name ?? ""
            currentScreenModified: root._screen?.ownColor ?? false
            onScreenPicked: name => root._name = name
            onResetScreenRequested: name => root._source.resetScreenColor(name)
        }

        SettingGroup {
            width: parent.width

            SwitchRow {
                page: place
                anchor: "hdr"
                text: PhosphorI18n.i18n("HDR")
                enabled: root._canHdr
                value: root._hdr && root._canHdr
                modified: !root._screen && value
                onReset: root._source.hdr = false
                onEdited: on => {
                    if (root._screen)
                        root._source.setScreenHdr(root._screen.name, on);
                    else
                        root._source.hdr = on;
                }
            }

            SliderRow {
                page: place
                anchor: "sdrBrightness"
                text: PhosphorI18n.i18n("SDR brightness in HDR")
                enabled: root._hdr && root._canHdr
                from: root._source?.minSdrBrightnessNits ?? 80
                to: root._source?.maxSdrBrightnessNits ?? 600
                stepSize: 10
                suffix: PhosphorI18n.i18nc("unit of brightness", "nits")
                value: (root._screen ? root._screen.sdrBrightnessNits : root._source?.sdrBrightnessNits) ?? 200
                modified: !root._screen && value !== 200
                onReset: root._source.sdrBrightnessNits = 200
                onEdited: nits => {
                    if (root._screen)
                        root._source.setScreenSdrBrightness(root._screen.name, nits);
                    else
                        root._source.sdrBrightnessNits = nits;
                }
            }

            PageRow {
                id: luminance

                readonly property real _minimum: root._screen?.hdrMinLuminance ?? 0
                readonly property real _maximum: root._screen?.hdrMaxLuminance ?? 0

                page: place
                anchor: "luminanceRange"
                text: PhosphorI18n.i18n("Luminance range")
                // Each monitor has its own range, so there is none for all screens.
                enabled: root._screen !== null && root._hdr && root._canHdr

                Row {
                    spacing: Metrics.space8

                    NumberField {
                        objectName: "luminanceMinimum"
                        from: 0
                        to: 100
                        number: Math.round(luminance._minimum)
                        hasNumber: root._screen !== null
                        suffix: PhosphorI18n.i18nc("unit of brightness", "nits")
                        Accessible.name: PhosphorI18n.i18nc("a setting and one of its numbers", "%1, %2", luminance.text, PhosphorI18n.i18n("Minimum"))
                        onEdited: nits => root._source.setScreenLuminance(root._screen.name, nits, luminance._maximum)
                    }

                    NumberField {
                        objectName: "luminanceMaximum"
                        from: 0
                        to: 10000
                        stepSize: 10
                        number: Math.round(luminance._maximum)
                        hasNumber: root._screen !== null
                        suffix: PhosphorI18n.i18nc("unit of brightness", "nits")
                        Accessible.name: PhosphorI18n.i18nc("a setting and one of its numbers", "%1, %2", luminance.text, PhosphorI18n.i18n("Maximum"))
                        onEdited: nits => root._source.setScreenLuminance(root._screen.name, luminance._minimum, nits)
                    }
                }
            }
        }
    }
}
