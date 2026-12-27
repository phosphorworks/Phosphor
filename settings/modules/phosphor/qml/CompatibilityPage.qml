// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import QtQuick.Controls as QQC2
import QtQuick.Dialogs
import QtQuick.Layouts
import org.kde.kirigami as Kirigami
import org.phosphor.control
import org.phosphor.compositor.controlmodule

SettingsFlickable {
    id: root

    required property QtObject controller
    required property ApplicationController settingsApp

    property string ioBannerText: ""
    property bool ioBannerOk: true
    property QtObject _historyHoldWindow: null

    function _escapeRichText(str) {
        return String(str).replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;");
    }

    function _releaseHistoryHold() {
        const win = root._historyHoldWindow;
        root._historyHoldWindow = null;
        if (win && typeof win.releaseHistoryInput === "function") {
            win.releaseHistoryInput(root);
        }
    }

    function _setDialogHold(active) {
        if (active) {
            const win = root.Window.window;
            if (win && typeof win.holdHistoryInput === "function") {
                root._historyHoldWindow = win;
                win.holdHistoryInput(root);
            }
        } else {
            root._releaseHistoryHold();
        }
    }

    clip: true
    naturalContentHeight: column.implicitHeight

    onVisibleChanged: {
        if (!root.visible) {
            if (exportDialog.visible) {
                exportDialog.reject();
            }
            if (importDialog.visible) {
                importDialog.reject();
            }
        }
    }
    Component.onDestruction: root._releaseHistoryHold()

    Connections {
        target: root.controller

        function onIoActionFinished(ok, message) {
            root.holdContentHeight();
            root.ioBannerOk = ok;
            root.ioBannerText = message;
            ioBanner.visible = message.length > 0;
        }

        function onValidationChanged() {
            root.holdContentHeight();
        }
    }

    FileDialog {
        id: exportDialog

        title: PhosphorI18n.i18n("Export Phosphor configuration")
        fileMode: FileDialog.SaveFile
        nameFilters: [PhosphorI18n.i18n("JSON files (*.json)")]
        onVisibleChanged: root._setDialogHold(exportDialog.visible || importDialog.visible)
        onAccepted: root.controller.exportConfigToFile(String(selectedFile))
    }

    FileDialog {
        id: importDialog

        title: PhosphorI18n.i18n("Import Phosphor configuration")
        fileMode: FileDialog.OpenFile
        nameFilters: [PhosphorI18n.i18n("JSON files (*.json)")]
        onVisibleChanged: root._setDialogHold(exportDialog.visible || importDialog.visible)
        onAccepted: root.controller.importConfigFromFile(String(selectedFile))
    }

    ColumnLayout {
        id: column

        width: parent.width
        spacing: Kirigami.Units.largeSpacing

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("GPU and rendering compatibility")

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                SettingsRow {
                    title: PhosphorI18n.i18n("Primary GPU device")
                    description: PhosphorI18n.i18n("Choose the DRM device node for multi-GPU systems. Takes effect on restart.")
                    searchAnchor: "primaryGpu"

                    WideComboBox {
                        width: Kirigami.Units.gridUnit * 14
                        Accessible.name: PhosphorI18n.i18n("Primary GPU device")
                        textRole: "text"
                        valueRole: "value"
                        model: root.controller.gpuOptions
                        storedValue: root.controller.primaryGpu
                        onActivated: root.controller.primaryGpu = String(currentValue)
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Direct scanout")
                    description: PhosphorI18n.i18n("Bypass GPU composition for fullscreen opaque windows to cut latency and power.")
                    searchAnchor: "directScanout"

                    SettingsSwitch {
                        checked: root.controller.directScanout
                        accessibleName: PhosphorI18n.i18n("Direct scanout")
                        onToggled: newValue => root.controller.directScanout = newValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Explicit GPU synchronization")
                    description: PhosphorI18n.i18n("Use linux-drm-syncobj explicit fences between clients and the compositor.")
                    searchAnchor: "explicitSync"

                    SettingsSwitch {
                        checked: root.controller.explicitSync
                        accessibleName: PhosphorI18n.i18n("Explicit GPU synchronization")
                        onToggled: newValue => root.controller.explicitSync = newValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Variable frame rate when idle")
                    description: PhosphorI18n.i18n("Skip redundant redraws when the scene has no damage.")
                    searchAnchor: "vfrIdle"

                    SettingsSwitch {
                        checked: root.controller.vfrIdle
                        accessibleName: PhosphorI18n.i18n("Variable frame rate when idle")
                        onToggled: newValue => root.controller.vfrIdle = newValue
                    }
                }
            }
        }

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Configuration management")
            searchAnchor: "configManagement"

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                SettingsRow {
                    title: PhosphorI18n.i18n("Live file-watcher reload")
                    description: PhosphorI18n.i18n("Apply changes of the settings files at once. When this is off, changes apply at the next reload.")
                    searchAnchor: "configWatchReload"

                    SettingsSwitch {
                        checked: root.controller.configWatchReload
                        accessibleName: PhosphorI18n.i18n("Live file-watcher reload")
                        onToggled: newValue => root.controller.configWatchReload = newValue
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Validate configuration")
                    description: root.controller.configPath
                    searchAnchor: "validateConfig"

                    QQC2.Button {
                        text: PhosphorI18n.i18n("Validate")
                        icon.name: "checkmark"
                        Accessible.name: PhosphorI18n.i18n("Validate configuration")
                        onClicked: {
                            root.holdContentHeight();
                            root.controller.validateConfig();
                        }
                    }
                }

                Kirigami.InlineMessage {
                    Layout.fillWidth: true
                    Layout.leftMargin: Kirigami.Units.largeSpacing
                    Layout.rightMargin: Kirigami.Units.largeSpacing
                    visible: root.controller.validationSummary.length > 0
                    type: !root.controller.validationValid ? Kirigami.MessageType.Error : (root.controller.validationDiagnostics.length > 0 ? Kirigami.MessageType.Warning : Kirigami.MessageType.Positive)
                    text: "<qt>" + root._escapeRichText(root.controller.validationSummary) + "</qt>"
                }

                Repeater {
                    model: root.controller.validationDiagnostics

                    delegate: SettingsRow {
                        required property int index
                        required property var modelData

                        title: modelData.path !== undefined ? String(modelData.path) : "$"
                        description: modelData.message !== undefined ? String(modelData.message) : ""
                    }
                }

                SettingsRow {
                    title: PhosphorI18n.i18n("Import or export JSON")
                    description: PhosphorI18n.i18n("Back up or restore Phosphor's configuration file.")

                    RowLayout {
                        spacing: Kirigami.Units.smallSpacing

                        QQC2.Button {
                            text: PhosphorI18n.i18n("Export...")
                            icon.name: "document-export"
                            enabled: !exportDialog.visible && !importDialog.visible
                            Accessible.name: PhosphorI18n.i18n("Export configuration to JSON file")
                            onClicked: exportDialog.open()
                        }

                        QQC2.Button {
                            text: PhosphorI18n.i18n("Import...")
                            icon.name: "document-import"
                            enabled: !exportDialog.visible && !importDialog.visible
                            Accessible.name: PhosphorI18n.i18n("Import configuration from JSON file")
                            onClicked: importDialog.open()
                        }
                    }
                }

                Kirigami.InlineMessage {
                    id: ioBanner

                    Layout.fillWidth: true
                    Layout.leftMargin: Kirigami.Units.largeSpacing
                    Layout.rightMargin: Kirigami.Units.largeSpacing
                    visible: false
                    type: root.ioBannerOk ? Kirigami.MessageType.Positive : Kirigami.MessageType.Error
                    showCloseButton: true
                    text: "<qt>" + root._escapeRichText(root.ioBannerText) + "</qt>"
                    onVisibleChanged: {
                        if (!visible) {
                            root.ioBannerText = "";
                        }
                    }
                }
            }
        }
    }
}
