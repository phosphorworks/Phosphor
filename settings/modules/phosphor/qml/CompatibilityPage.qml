// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Dialogs
import Phosphor.Design
import Phosphor.Settings
import Phosphor.Style as Style
import org.phosphor.control as PhosphorControl
import org.phosphor.compositor.controlmodule

SettingsFlickable {
    id: root

    required property QtObject controller
    required property PhosphorControl.ApplicationController settingsApp

    property string ioBannerText: ""
    property bool ioBannerOk: true
    property QtObject _historyHoldWindow: null

    function _indexForValue(options: var, value: string): int {
        if (!options || options.length === 0)
            return -1;
        for (let i = 0; i < options.length; ++i) {
            if (String(options[i].value ?? "") === value)
                return i;
        }
        return 0;
    }

    function _releaseHistoryHold(): void {
        const win = root._historyHoldWindow;
        root._historyHoldWindow = null;
        if (win && typeof win.releaseHistoryInput === "function")
            win.releaseHistoryInput(root);
    }

    function _setDialogHold(active: bool): void {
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

    pageMargin: 0
    contentWidth: width
    naturalContentHeight: pageColumn.implicitHeight + Metrics.space16

    onVisibleChanged: {
        if (!root.visible) {
            if (exportDialog.visible)
                exportDialog.reject();
            if (importDialog.visible)
                importDialog.reject();
        }
    }
    Component.onDestruction: root._releaseHistoryHold()

    Connections {
        target: root.controller

        function onIoActionFinished(ok: bool, message: string): void {
            root.holdContentHeight();
            root.ioBannerOk = ok;
            root.ioBannerText = message;
        }

        function onValidationChanged(): void {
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

    Column {
        id: pageColumn

        objectName: "pageColumn"
        x: root.centeredContentX
        width: root.centeredContentWidth
        spacing: Metrics.gapSection

        SettingSection {
            id: gpuSection

            objectName: "sectionGpuCompatibility"
            text: PhosphorI18n.i18n("GPU and rendering compatibility")

            SettingGroup {
                width: parent.width

                SettingRow {
                    id: primaryGpuRow

                    objectName: "rowPrimaryGpu"
                    text: PhosphorI18n.i18n("Primary GPU device")
                    modified: root.controller.primaryGpu !== ""
                    onReset: root.controller.primaryGpu = ""

                    Component.onCompleted: root.registerSearchAnchor("primaryGpu", primaryGpuRow)
                    Component.onDestruction: root.unregisterSearchAnchor("primaryGpu", primaryGpuRow)

                    Style.ComboBox {
                        id: primaryGpuCombo

                        readonly property var _options: root.controller.gpuOptions
                        readonly property int _targetIndex: root._indexForValue(_options, root.controller.primaryGpu)

                        objectName: "primaryGpuCombo"
                        implicitWidth: Math.min(240, Math.max(160, Math.round(pageColumn.width * 0.42)))
                        Accessible.name: primaryGpuRow.text
                        model: _options.map(o => String(o.text ?? ""))
                        onModelChanged: {
                            if (!popup.visible)
                                currentIndex = _targetIndex;
                        }
                        onActivated: index => {
                            if (index >= 0 && index < _options.length)
                                root.controller.primaryGpu = String(_options[index].value);
                        }

                        Binding {
                            target: primaryGpuCombo
                            property: "currentIndex"
                            value: primaryGpuCombo._targetIndex
                            when: !primaryGpuCombo.popup.visible
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: primaryGpuCombo.popup
                            property: "width"
                            value: Math.max(primaryGpuCombo.width, Math.min(320, pageColumn.width - 2 * Metrics.space8))
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: primaryGpuCombo.popup
                            property: "x"
                            value: primaryGpuCombo.width - primaryGpuCombo.popup.width
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: primaryGpuCombo.popup
                            property: "leftMargin"
                            value: Metrics.space8
                            restoreMode: Binding.RestoreNone
                        }

                        Binding {
                            target: primaryGpuCombo.popup
                            property: "rightMargin"
                            value: Metrics.space8
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: directScanoutRow

                    objectName: "rowDirectScanout"
                    text: PhosphorI18n.i18n("Direct scanout")
                    modified: !root.controller.directScanout
                    onReset: root.controller.directScanout = true

                    Component.onCompleted: root.registerSearchAnchor("directScanout", directScanoutRow)
                    Component.onDestruction: root.unregisterSearchAnchor("directScanout", directScanoutRow)

                    Style.Switch {
                        id: directScanoutSwitch

                        objectName: "directScanoutSwitch"
                        Accessible.name: directScanoutRow.text
                        onToggled: root.controller.directScanout = checked

                        Binding {
                            target: directScanoutSwitch
                            property: "checked"
                            value: root.controller.directScanout
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: explicitSyncRow

                    objectName: "rowExplicitSync"
                    text: PhosphorI18n.i18n("Explicit GPU synchronization")
                    modified: !root.controller.explicitSync
                    onReset: root.controller.explicitSync = true

                    Component.onCompleted: root.registerSearchAnchor("explicitSync", explicitSyncRow)
                    Component.onDestruction: root.unregisterSearchAnchor("explicitSync", explicitSyncRow)

                    Style.Switch {
                        id: explicitSyncSwitch

                        objectName: "explicitSyncSwitch"
                        Accessible.name: explicitSyncRow.text
                        onToggled: root.controller.explicitSync = checked

                        Binding {
                            target: explicitSyncSwitch
                            property: "checked"
                            value: root.controller.explicitSync
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: vfrIdleRow

                    objectName: "rowVfrIdle"
                    text: PhosphorI18n.i18n("Variable frame rate when idle")
                    modified: root.controller.vfrIdle
                    onReset: root.controller.vfrIdle = false

                    Component.onCompleted: root.registerSearchAnchor("vfrIdle", vfrIdleRow)
                    Component.onDestruction: root.unregisterSearchAnchor("vfrIdle", vfrIdleRow)

                    Style.Switch {
                        id: vfrIdleSwitch

                        objectName: "vfrIdleSwitch"
                        Accessible.name: vfrIdleRow.text
                        onToggled: root.controller.vfrIdle = checked

                        Binding {
                            target: vfrIdleSwitch
                            property: "checked"
                            value: root.controller.vfrIdle
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }
            }
        }

        SettingSection {
            id: configManagementSection

            objectName: "sectionConfigManagement"
            text: PhosphorI18n.i18n("Configuration management")

            Component.onCompleted: root.registerSearchAnchor("configManagement", configManagementSection)
            Component.onDestruction: root.unregisterSearchAnchor("configManagement", configManagementSection)

            SettingGroup {
                width: parent.width

                SettingRow {
                    id: configWatchReloadRow

                    objectName: "rowConfigWatchReload"
                    text: PhosphorI18n.i18n("Live file-watcher reload")
                    modified: !root.controller.configWatchReload
                    onReset: root.controller.configWatchReload = true

                    Component.onCompleted: root.registerSearchAnchor("configWatchReload", configWatchReloadRow)
                    Component.onDestruction: root.unregisterSearchAnchor("configWatchReload", configWatchReloadRow)

                    Style.Switch {
                        id: configWatchReloadSwitch

                        objectName: "configWatchReloadSwitch"
                        Accessible.name: configWatchReloadRow.text
                        onToggled: root.controller.configWatchReload = checked

                        Binding {
                            target: configWatchReloadSwitch
                            property: "checked"
                            value: root.controller.configWatchReload
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }

                SettingRow {
                    id: validateConfigRow

                    objectName: "rowValidateConfig"
                    text: PhosphorI18n.i18n("Validate configuration")

                    Component.onCompleted: root.registerSearchAnchor("validateConfig", validateConfigRow)
                    Component.onDestruction: root.unregisterSearchAnchor("validateConfig", validateConfigRow)

                    Style.Button {
                        id: validateConfigButton

                        objectName: "validateConfigButton"
                        text: PhosphorI18n.i18n("Validate")
                        icon.name: "check"
                        Accessible.name: PhosphorI18n.i18n("Validate configuration")
                        onClicked: {
                            root.holdContentHeight();
                            root.controller.validateConfig();
                        }
                    }
                }

                SettingRow {
                    id: importExportRow

                    objectName: "rowImportExport"
                    text: PhosphorI18n.i18n("Import or export JSON")

                    Row {
                        spacing: Metrics.gap

                        Style.Button {
                            id: exportConfigButton

                            objectName: "exportConfigButton"
                            text: PhosphorI18n.i18n("Export...")
                            icon.name: "upload"
                            enabled: !exportDialog.visible && !importDialog.visible
                            Accessible.name: PhosphorI18n.i18n("Export configuration to JSON file")
                            onClicked: exportDialog.open()
                        }

                        Style.Button {
                            id: importConfigButton

                            objectName: "importConfigButton"
                            text: PhosphorI18n.i18n("Import...")
                            icon.name: "download"
                            enabled: !exportDialog.visible && !importDialog.visible
                            Accessible.name: PhosphorI18n.i18n("Import configuration from JSON file")
                            onClicked: importDialog.open()
                        }
                    }
                }

                Item {
                    objectName: "configPathRow"
                    visible: root.controller.configPath.length > 0
                    width: parent.width
                    implicitHeight: Math.max(Metrics.listRowHeight, configPathText.implicitHeight + 2 * Metrics.space10)

                    Rectangle {
                        width: parent.width
                        height: Metrics.lineWidth
                        color: Theme.line
                    }

                    Text {
                        id: configPathText

                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        text: root.controller.configPath
                        textFormat: Text.PlainText
                        elide: Text.ElideMiddle
                        color: Theme.muted
                        font.family: Metrics.fontMono
                        font.pixelSize: Metrics.textLabel
                        font.weight: Metrics.weightBody
                    }
                }
            }

            InlineMessage {
                id: validationBanner

                objectName: "validationBanner"
                width: parent.width
                visible: root.controller.validationSummary.length > 0
                kind: !root.controller.validationValid ? "error" : (root.controller.validationDiagnostics.length > 0 ? "warning" : "success")
                text: root.controller.validationSummary
            }

            SettingGroup {
                objectName: "validationDiagnosticsGroup"
                width: parent.width
                visible: root.controller.validationDiagnostics.length > 0

                Repeater {
                    model: root.controller.validationDiagnostics

                    delegate: Item {
                        id: diagnosticRow

                        required property int index
                        required property var modelData

                        readonly property string diagPath: modelData.path !== undefined ? String(modelData.path) : "$"
                        readonly property string diagMessage: modelData.message !== undefined ? String(modelData.message) : ""
                        readonly property string diagSeverity: modelData.severity !== undefined ? String(modelData.severity) : ""

                        objectName: "validationDiagnosticRow"
                        width: parent.width
                        implicitHeight: Math.max(Metrics.rowHeight, diagCol.implicitHeight + 2 * Metrics.space10)

                        Rectangle {
                            width: parent.width
                            height: Metrics.lineWidth
                            color: Theme.line
                            visible: diagnosticRow.index > 0
                        }

                        Column {
                            id: diagCol

                            anchors.left: parent.left
                            anchors.right: parent.right
                            anchors.verticalCenter: parent.verticalCenter
                            spacing: Metrics.space2

                            Text {
                                width: parent.width
                                text: diagnosticRow.diagPath
                                textFormat: Text.PlainText
                                elide: Text.ElideRight
                                color: diagnosticRow.diagSeverity === "error" ? Theme.danger : diagnosticRow.diagSeverity === "warning" ? Theme.warning : Theme.muted
                                font.family: Metrics.fontMono
                                font.pixelSize: Metrics.textLabel
                                font.weight: Metrics.weightStrongMono
                            }

                            Text {
                                width: parent.width
                                text: diagnosticRow.diagMessage
                                textFormat: Text.PlainText
                                wrapMode: Text.Wrap
                                color: Theme.text
                                font.family: Metrics.fontUi
                                font.pixelSize: Metrics.textBody
                                font.weight: Metrics.weightBody
                            }
                        }
                    }
                }
            }

            InlineMessage {
                id: ioBanner

                objectName: "ioBanner"
                width: parent.width
                visible: root.ioBannerText.length > 0
                kind: root.ioBannerOk ? "success" : "error"
                dismissable: true
                text: root.ioBannerText
                onDismissed: root.ioBannerText = ""
            }
        }
    }
}
