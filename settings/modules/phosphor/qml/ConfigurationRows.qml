// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Dialogs
import Phosphor.Design
import Phosphor.Style as Style
import org.phosphor.compositor.controlmodule

// The rows of Phosphor on the tab Configuration of the page Compatibility
Column {
    id: root

    required property QtObject domain
    property string _resultText
    property bool _isResultGood: true
    readonly property bool _isDialogOpen: exportDialog.visible || importDialog.visible

    spacing: Metrics.gapLoose
    onVisibleChanged: {
        if (visible)
            return;
        for (const dialog of [exportDialog, importDialog]) {
            if (dialog.visible)
                dialog.reject();
        }
    }

    ExtensionPage {
        id: place

        tab: root
    }

    HistoryHold {
        item: root
        active: root._isDialogOpen
    }

    Connections {
        target: root.domain

        function onIoActionFinished(ok: bool, message: string): void {
            place.holdContentHeight();
            root._isResultGood = ok;
            root._resultText = message;
        }
    }

    FileDialog {
        id: exportDialog

        title: PhosphorI18n.i18n("Export Phosphor configuration")
        fileMode: FileDialog.SaveFile
        nameFilters: [PhosphorI18n.i18n("JSON files (*.json)")]
        onAccepted: root.domain.exportConfigToFile(String(selectedFile))
    }

    FileDialog {
        id: importDialog

        title: PhosphorI18n.i18n("Import Phosphor configuration")
        fileMode: FileDialog.OpenFile
        nameFilters: [PhosphorI18n.i18n("JSON files (*.json)")]
        onAccepted: root.domain.importConfigFromFile(String(selectedFile))
    }

    component OpenButton: Style.Button {
        text: PhosphorI18n.i18n("Open file")
        Accessible.name: PhosphorI18n.i18n("Open file of Phosphor")
        onClicked: root.domain.openFile()
    }

    InlineMessage {
        objectName: "configurationMistake"
        width: parent.width
        visible: text !== ""
        kind: "error"
        text: root.domain?.fileMessage ?? ""

        OpenButton {
            objectName: "configurationMistakeOpen"
        }
    }

    SettingSection {
        objectName: "sectionFiles"
        width: parent.width
        text: PhosphorI18n.i18n("Files")

        SettingGroup {
            width: parent.width

            PageRow {
                page: place
                anchor: "configFile"
                text: "Phosphor"

                OpenButton {
                    objectName: "configFileControl"
                    enabled: root.domain?.hasFile ?? false
                }
            }

            SwitchRow {
                page: place
                anchor: "configWatchReload"
                text: PhosphorI18n.i18n("Reload when files change")
                value: root.domain?.configWatchReload ?? true
                modified: !value
                onReset: root.domain.configWatchReload = true
                onEdited: on => root.domain.configWatchReload = on
            }

            PageRow {
                page: place
                anchor: "configManagement"
                text: PhosphorI18n.i18n("Import or export JSON")

                Row {
                    spacing: Metrics.gap

                    Style.Button {
                        objectName: "configExport"
                        text: PhosphorI18n.i18n("Export...")
                        icon.name: "upload"
                        enabled: !root._isDialogOpen
                        Accessible.name: PhosphorI18n.i18n("Export configuration to JSON file")
                        onClicked: exportDialog.open()
                    }

                    Style.Button {
                        objectName: "configImport"
                        text: PhosphorI18n.i18n("Import...")
                        icon.name: "download"
                        enabled: !root._isDialogOpen
                        Accessible.name: PhosphorI18n.i18n("Import configuration from JSON file")
                        onClicked: importDialog.open()
                    }
                }
            }
        }
    }

    InlineMessage {
        objectName: "configurationResult"
        width: parent.width
        visible: text !== ""
        kind: root._isResultGood ? "success" : "error"
        dismissable: true
        text: root._resultText
        onDismissed: root._resultText = ""
    }
}
