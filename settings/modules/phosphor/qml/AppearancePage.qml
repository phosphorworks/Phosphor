// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Layouts
import org.kde.kirigami as Kirigami
import org.phosphor.control
import org.phosphor.compositor.controlmodule

SettingsFlickable {
    id: root

    required property QtObject controller
    required property ApplicationController settingsApp

    property list<var> fontFamilyOptions: []
    property var _cachedFontSet: ({})

    // The first choice of each list: the font that comes with the desktop.
    function withBundledFont(name: string): list<var> {
        return [
            {
                text: PhosphorI18n.i18n("Default (%1)", name),
                value: ""
            }
        ].concat(root.fontFamilyOptions);
    }

    function ensureStagedFontsInModel() {
        const extras = [root.controller.interfaceFont, root.controller.fixedWidthFont];
        let changed = false;
        const next = root.fontFamilyOptions.slice();
        const nextSet = Object.assign({}, root._cachedFontSet);
        for (let i = 0; i < extras.length; ++i) {
            const name = String(extras[i] || "").trim();
            if (name.length > 0 && !nextSet[name]) {
                nextSet[name] = true;
                next.push({
                    text: name,
                    value: name
                });
                changed = true;
            }
        }
        if (changed) {
            root._cachedFontSet = nextSet;
            root.fontFamilyOptions = next;
        }
    }

    Component.onCompleted: {
        const installed = Qt.fontFamilies();
        const opts = [];
        const seen = {};
        const addFont = function (name) {
            if (!name || seen[name]) {
                return;
            }
            seen[name] = true;
            opts.push({
                text: name,
                value: name
            });
        };
        const preferred = ["Manrope", "Inter", "Noto Sans", "IBM Plex Sans", "JetBrains Mono", "Fira Code", "Iosevka", "Noto Sans Mono"];
        for (let i = 0; i < preferred.length; ++i) {
            if (installed.indexOf(preferred[i]) >= 0) {
                addFont(preferred[i]);
            }
        }
        for (let i = 0; i < installed.length; ++i) {
            addFont(installed[i]);
        }
        root._cachedFontSet = seen;
        root.fontFamilyOptions = opts;
        root.ensureStagedFontsInModel();
    }

    Connections {
        target: root.controller

        function onStateChanged() {
            root.ensureStagedFontsInModel();
        }
    }

    clip: true
    naturalContentHeight: column.implicitHeight

    ColumnLayout {
        id: column

        width: parent.width
        spacing: Kirigami.Units.largeSpacing

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Fonts")

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                SettingsRow {
                    title: PhosphorI18n.i18n("Interface font")
                    description: PhosphorI18n.i18n("Default font family for compositor chrome and desktop surfaces.")
                    searchAnchor: "interfaceFont"

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 14
                        Accessible.name: PhosphorI18n.i18n("Interface font")
                        textRole: "text"
                        valueRole: "value"
                        model: root.withBundledFont("Manrope")
                        storedValue: root.controller.interfaceFont
                        onActivated: root.controller.interfaceFont = String(currentValue)
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Interface size")
                    description: PhosphorI18n.i18n("Point size for interface text.")

                    SettingsSpinBox {
                        id: uiFontSizeSpin

                        from: root.controller.minFontSizePt
                        to: root.controller.maxFontSizePt
                        stepSize: 1
                        editable: true
                        unitText: PhosphorI18n.i18nc("points unit suffix", "pt")
                        accessibleName: PhosphorI18n.i18n("Interface font size")
                        onValueModified: newValue => root.controller.interfaceFontSize = newValue

                        Binding on value {
                            value: root.controller.interfaceFontSize
                            when: !uiFontSizeSpin.editing
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Fixed-width font")
                    description: PhosphorI18n.i18n("Default monospace font family for terminals and code views.")
                    searchAnchor: "fixedWidthFont"

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 14
                        Accessible.name: PhosphorI18n.i18n("Fixed-width font")
                        textRole: "text"
                        valueRole: "value"
                        model: root.withBundledFont("JetBrains Mono")
                        storedValue: root.controller.fixedWidthFont
                        onActivated: root.controller.fixedWidthFont = String(currentValue)
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Fixed-width size")
                    description: PhosphorI18n.i18n("Point size for monospace text.")

                    SettingsSpinBox {
                        id: monoFontSizeSpin

                        from: root.controller.minFontSizePt
                        to: root.controller.maxFontSizePt
                        stepSize: 1
                        editable: true
                        unitText: PhosphorI18n.i18nc("points unit suffix", "pt")
                        accessibleName: PhosphorI18n.i18n("Fixed-width font size")
                        onValueModified: newValue => root.controller.fixedWidthFontSize = newValue

                        Binding on value {
                            value: root.controller.fixedWidthFontSize
                            when: !monoFontSizeSpin.editing
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Subpixel rendering")
                    description: PhosphorI18n.i18n("Subpixel antialiasing order exported to XWayland and session clients.")
                    searchAnchor: "fontRendering"

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("Subpixel rendering")
                        textRole: "text"
                        valueRole: "value"
                        model: [
                            {
                                text: PhosphorI18n.i18n("RGB"),
                                value: "rgb"
                            },
                            {
                                text: PhosphorI18n.i18n("BGR"),
                                value: "bgr"
                            },
                            {
                                text: PhosphorI18n.i18n("Grayscale"),
                                value: "grayscale"
                            },
                            {
                                text: PhosphorI18n.i18n("Off"),
                                value: "off"
                            }
                        ]
                        storedValue: root.controller.subpixelRendering
                        onActivated: root.controller.subpixelRendering = String(currentValue)
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Hinting")
                    description: PhosphorI18n.i18n("Grid-fitting hinting strength for rendered text.")

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("Font hinting")
                        textRole: "text"
                        valueRole: "value"
                        model: [
                            {
                                text: PhosphorI18n.i18n("None"),
                                value: "none"
                            },
                            {
                                text: PhosphorI18n.i18n("Slight"),
                                value: "slight"
                            },
                            {
                                text: PhosphorI18n.i18n("Medium"),
                                value: "medium"
                            },
                            {
                                text: PhosphorI18n.i18n("Full"),
                                value: "full"
                            }
                        ]
                        storedValue: root.controller.fontHinting
                        onActivated: root.controller.fontHinting = String(currentValue)
                    }
                }
            }
        }

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Icons and portal")

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                SettingsRow {
                    title: PhosphorI18n.i18n("Icon theme")
                    description: PhosphorI18n.i18n("Freedesktop icon theme used by compositor chrome and session clients.")
                    searchAnchor: "iconTheme"

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 14
                        Accessible.name: PhosphorI18n.i18n("Icon theme")
                        textRole: "text"
                        valueRole: "value"
                        model: root.controller.iconThemeModel
                        storedValue: root.controller.iconTheme
                        onActivated: root.controller.iconTheme = String(currentValue)
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Portal color scheme")
                    description: PhosphorI18n.i18n("Color-scheme preference advertised to XDG desktop portals and apps.")
                    searchAnchor: "portalColorScheme"

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 12
                        Accessible.name: PhosphorI18n.i18n("Portal color scheme")
                        textRole: "text"
                        valueRole: "value"
                        model: [
                            {
                                text: PhosphorI18n.i18n("Follow dark mode"),
                                value: "follow"
                            },
                            {
                                text: PhosphorI18n.i18n("Dark"),
                                value: "dark"
                            },
                            {
                                text: PhosphorI18n.i18n("Light"),
                                value: "light"
                            }
                        ]
                        storedValue: root.controller.portalColorScheme
                        onActivated: root.controller.portalColorScheme = String(currentValue)
                    }
                }
            }
        }
    }
}
