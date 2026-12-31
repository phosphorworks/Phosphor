// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import Phosphor.Design
import Phosphor.Settings
import Phosphor.Style as Style
import org.phosphor.control as PhosphorControl
import org.phosphor.compositor.controlmodule

SettingsFlickable {
    id: root

    required property QtObject controller
    required property PhosphorControl.ApplicationController settingsApp

    pageMargin: 0
    implicitWidth: Metrics.pageWidth
    implicitHeight: contentColumn.implicitHeight + Metrics.space24
    contentWidth: width
    naturalContentHeight: contentColumn.implicitHeight + Metrics.space24

    Component.onCompleted: {
        root.registerSearchAnchor("startupCommands", startupCommandsSection);
        root.registerSearchAnchor("xdgAutostart", xdgAutostartRow);
        root.registerSearchAnchor("sessionEnvironment", sessionEnvironmentSection);
        root.registerSearchAnchor("screencastPrivacy", screencastPrivacySection);
    }
    Component.onDestruction: {
        root.unregisterSearchAnchor("startupCommands", startupCommandsSection);
        root.unregisterSearchAnchor("xdgAutostart", xdgAutostartRow);
        root.unregisterSearchAnchor("sessionEnvironment", sessionEnvironmentSection);
        root.unregisterSearchAnchor("screencastPrivacy", screencastPrivacySection);
    }

    Connections {
        target: root.controller

        function onDiscardResult(ok: bool): void {
            if (!ok)
                return;
            envError.text = "";
            envError.visible = false;
        }
    }

    ColumnLayout {
        id: contentColumn

        objectName: "startupContentColumn"
        x: root.centeredContentX
        width: root.centeredContentWidth
        spacing: Metrics.gapSection

        SettingSection {
            id: startupCommandsSection

            objectName: "startupCommandsSection"
            Layout.fillWidth: true
            text: PhosphorI18n.i18n("Startup commands")

            SettingGroup {
                width: parent.width

                SettingRow {
                    id: xdgAutostartRow

                    objectName: "startupXdgAutostartRow"
                    text: PhosphorI18n.i18n("Launch XDG autostart entries")

                    Style.Switch {
                        id: xdgAutostartSwitch

                        objectName: "startupXdgAutostartSwitch"
                        Accessible.name: PhosphorI18n.i18n("Launch XDG autostart entries")
                        onToggled: root.controller.xdgAutostart = xdgAutostartSwitch.checked

                        Binding {
                            target: xdgAutostartSwitch
                            property: "checked"
                            value: root.controller.xdgAutostart
                            restoreMode: Binding.RestoreNone
                        }
                    }
                }
            }

            SettingGroup {
                width: parent.width

                Item {
                    width: parent.width
                    implicitHeight: execOnceBar.implicitHeight + 2 * Metrics.space10

                    RowLayout {
                        id: execOnceBar

                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: Metrics.gap

                        Style.TextField {
                            id: execOnceField

                            objectName: "startupExecOnceField"
                            Layout.fillWidth: true
                            Layout.preferredHeight: Metrics.controlHeight
                            Accessible.name: PhosphorI18n.i18n("Run once on startup command")
                            placeholderText: PhosphorI18n.i18n("Run once on startup (for example: lambent)")
                            onAccepted: {
                                if (addExecOnceButton.enabled)
                                    addExecOnceButton.clicked();
                            }
                        }

                        Style.Button {
                            id: addExecOnceButton

                            objectName: "startupAddExecOnceButton"
                            text: PhosphorI18n.i18n("Add")
                            icon.name: "plus"
                            enabled: execOnceField.text.trim().length > 0
                            Accessible.name: PhosphorI18n.i18n("Add startup command")
                            onClicked: {
                                root.holdContentHeight();
                                if (root.controller.addExecOnce(execOnceField.text))
                                    execOnceField.text = "";
                            }
                        }
                    }
                }

                Repeater {
                    model: root.controller.execOnce

                    delegate: SettingRow {
                        id: execOnceEntry

                        required property int index
                        required property string modelData

                        objectName: "startupExecOnceRow:" + execOnceEntry.index
                        text: execOnceEntry.modelData

                        Row {
                            spacing: Metrics.gap

                            Chip {
                                anchors.verticalCenter: parent.verticalCenter
                                text: PhosphorI18n.i18n("On start")
                            }

                            IconButton {
                                id: removeExecOnceBtn

                                objectName: "startupRemoveExecOnceButton:" + execOnceEntry.index
                                anchors.verticalCenter: parent.verticalCenter
                                iconName: "trash"
                                text: PhosphorI18n.i18n("Remove startup command %1", execOnceEntry.modelData)
                                onClicked: {
                                    root.holdContentHeight();
                                    root.controller.removeExecOnce(execOnceEntry.index);
                                }

                                Style.ToolTip {
                                    visible: removeExecOnceBtn.hovered
                                    text: removeExecOnceBtn.text
                                }
                            }
                        }
                    }
                }

                Item {
                    width: parent.width
                    implicitHeight: execReloadBar.implicitHeight + 2 * Metrics.space10

                    Rectangle {
                        width: parent.width
                        height: Metrics.lineWidth
                        color: Theme.line
                    }

                    RowLayout {
                        id: execReloadBar

                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: Metrics.gap

                        Style.TextField {
                            id: execReloadField

                            objectName: "startupExecReloadField"
                            Layout.fillWidth: true
                            Layout.preferredHeight: Metrics.controlHeight
                            Accessible.name: PhosphorI18n.i18n("Run on reload command")
                            placeholderText: PhosphorI18n.i18n("Run on start and reload")
                            onAccepted: {
                                if (addExecReloadButton.enabled)
                                    addExecReloadButton.clicked();
                            }
                        }

                        Style.Button {
                            id: addExecReloadButton

                            objectName: "startupAddExecReloadButton"
                            text: PhosphorI18n.i18n("Add")
                            icon.name: "plus"
                            enabled: execReloadField.text.trim().length > 0
                            Accessible.name: PhosphorI18n.i18n("Add reload command")
                            onClicked: {
                                root.holdContentHeight();
                                if (root.controller.addExecOnReload(execReloadField.text))
                                    execReloadField.text = "";
                            }
                        }
                    }
                }

                Repeater {
                    model: root.controller.execOnReload

                    delegate: SettingRow {
                        id: execReloadEntry

                        required property int index
                        required property string modelData

                        objectName: "startupExecReloadRow:" + execReloadEntry.index
                        text: execReloadEntry.modelData

                        Row {
                            spacing: Metrics.gap

                            Chip {
                                anchors.verticalCenter: parent.verticalCenter
                                tone: "accent"
                                text: PhosphorI18n.i18n("On reload")
                            }

                            IconButton {
                                id: removeExecReloadBtn

                                objectName: "startupRemoveExecReloadButton:" + execReloadEntry.index
                                anchors.verticalCenter: parent.verticalCenter
                                iconName: "trash"
                                text: PhosphorI18n.i18n("Remove reload command %1", execReloadEntry.modelData)
                                onClicked: {
                                    root.holdContentHeight();
                                    root.controller.removeExecOnReload(execReloadEntry.index);
                                }

                                Style.ToolTip {
                                    visible: removeExecReloadBtn.hovered
                                    text: removeExecReloadBtn.text
                                }
                            }
                        }
                    }
                }
            }
        }

        SettingSection {
            id: sessionEnvironmentSection

            objectName: "startupEnvironmentSection"
            Layout.fillWidth: true
            text: PhosphorI18n.i18n("Session environment")

            InlineMessage {
                id: envError

                objectName: "startupEnvError"
                width: parent.width
                visible: false
                kind: "error"
                dismissable: true
                onDismissed: envError.visible = false
            }

            SettingGroup {
                width: parent.width

                Item {
                    width: parent.width
                    implicitHeight: envBar.implicitHeight + 2 * Metrics.space10

                    RowLayout {
                        id: envBar

                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: Metrics.gap

                        Style.TextField {
                            id: envKeyField

                            objectName: "startupEnvKeyField"
                            Layout.preferredWidth: Math.min(200, Math.max(110, Math.round(contentColumn.width * 0.34)))
                            Layout.preferredHeight: Metrics.controlHeight
                            Accessible.name: PhosphorI18n.i18n("Environment variable name")
                            placeholderText: "QT_SCALE_FACTOR"
                            onTextEdited: {
                                envError.text = "";
                                envError.visible = false;
                            }
                            onAccepted: {
                                if (setEnvButton.enabled)
                                    setEnvButton.clicked();
                            }
                        }

                        Style.TextField {
                            id: envValField

                            objectName: "startupEnvValField"
                            Layout.fillWidth: true
                            Layout.preferredHeight: Metrics.controlHeight
                            Accessible.name: PhosphorI18n.i18n("Environment variable value")
                            placeholderText: "1"
                            onAccepted: {
                                if (setEnvButton.enabled)
                                    setEnvButton.clicked();
                            }
                        }

                        Style.Button {
                            id: setEnvButton

                            objectName: "startupSetEnvButton"
                            text: PhosphorI18n.i18n("Set")
                            icon.name: "plus"
                            enabled: envKeyField.text.trim().length > 0
                            Accessible.name: PhosphorI18n.i18n("Set environment variable")
                            onClicked: {
                                root.holdContentHeight();
                                if (root.controller.setEnvVar(envKeyField.text, envValField.text)) {
                                    envKeyField.text = "";
                                    envValField.text = "";
                                    envError.text = "";
                                    envError.visible = false;
                                } else {
                                    envError.text = PhosphorI18n.i18n("Enter a valid POSIX variable name that is not reserved.");
                                    envError.visible = true;
                                }
                            }
                        }
                    }
                }

                Item {
                    objectName: "startupEnvEmptyRow"
                    width: parent.width
                    visible: root.controller.environment.length === 0
                    implicitHeight: visible ? envEmptyText.implicitHeight + 2 * Metrics.space12 : 0

                    Rectangle {
                        width: parent.width
                        height: Metrics.lineWidth
                        color: Theme.line
                    }

                    Text {
                        id: envEmptyText

                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        text: PhosphorI18n.i18n("No custom environment variables. Variables export to launched apps and systemd activation.")
                        textFormat: Text.PlainText
                        wrapMode: Text.Wrap
                        color: Theme.muted
                        font.family: Metrics.fontUi
                        font.pixelSize: Metrics.textBody
                        font.weight: Metrics.weightBody
                    }
                }

                Repeater {
                    model: root.controller.environment

                    delegate: SettingRow {
                        id: envEntry

                        required property int index
                        required property var modelData
                        readonly property string keyText: modelData.key !== undefined ? String(modelData.key) : ""
                        readonly property string valText: modelData.value !== undefined ? String(modelData.value) : ""

                        objectName: "startupEnvRow:" + envEntry.keyText
                        text: envEntry.keyText

                        Row {
                            spacing: Metrics.gap

                            Text {
                                anchors.verticalCenter: parent.verticalCenter
                                width: Math.min(implicitWidth, Math.max(80, Math.round(contentColumn.width * 0.42)))
                                text: envEntry.valText
                                textFormat: Text.PlainText
                                elide: Text.ElideRight
                                horizontalAlignment: Text.AlignRight
                                color: Theme.muted
                                font.family: Metrics.fontMono
                                font.pixelSize: Metrics.textBody
                                font.weight: Metrics.weightBody
                            }

                            IconButton {
                                id: removeEnvBtn

                                objectName: "startupRemoveEnvButton:" + envEntry.keyText
                                anchors.verticalCenter: parent.verticalCenter
                                iconName: "trash"
                                text: PhosphorI18n.i18n("Remove environment variable %1", envEntry.keyText)
                                onClicked: {
                                    root.holdContentHeight();
                                    root.controller.removeEnvVar(envEntry.keyText);
                                }

                                Style.ToolTip {
                                    visible: removeEnvBtn.hovered
                                    text: removeEnvBtn.text
                                }
                            }
                        }
                    }
                }
            }
        }

        SettingSection {
            id: screencastPrivacySection

            objectName: "startupPrivacySection"
            Layout.fillWidth: true
            text: PhosphorI18n.i18n("Screencast privacy")

            SettingGroup {
                width: parent.width

                Item {
                    width: parent.width
                    implicitHeight: blockBar.implicitHeight + 2 * Metrics.space10

                    RowLayout {
                        id: blockBar

                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: Metrics.gap

                        Style.TextField {
                            id: blockAppField

                            objectName: "startupBlockAppField"
                            Layout.fillWidth: true
                            Layout.preferredHeight: Metrics.controlHeight
                            Accessible.name: PhosphorI18n.i18n("Blocked application ID")
                            placeholderText: "org.keepassxc.KeePassXC"
                            onAccepted: {
                                if (blockAppButton.enabled)
                                    blockAppButton.clicked();
                            }
                        }

                        Style.Button {
                            id: blockAppButton

                            objectName: "startupBlockAppButton"
                            text: PhosphorI18n.i18n("Block")
                            icon.name: "shield"
                            enabled: blockAppField.text.trim().length > 0
                            Accessible.name: PhosphorI18n.i18n("Block application from screencast")
                            onClicked: {
                                root.holdContentHeight();
                                if (root.controller.addBlockedAppId(blockAppField.text))
                                    blockAppField.text = "";
                            }
                        }
                    }
                }

                Item {
                    objectName: "startupPrivacyEmptyRow"
                    width: parent.width
                    visible: root.controller.screencastBlockAppIds.length === 0
                    implicitHeight: visible ? privacyEmptyText.implicitHeight + 2 * Metrics.space12 : 0

                    Rectangle {
                        width: parent.width
                        height: Metrics.lineWidth
                        color: Theme.line
                    }

                    Text {
                        id: privacyEmptyText

                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        text: PhosphorI18n.i18n("No screencast privacy rules. Matching windows are blacked out in screen captures.")
                        textFormat: Text.PlainText
                        wrapMode: Text.Wrap
                        color: Theme.muted
                        font.family: Metrics.fontUi
                        font.pixelSize: Metrics.textBody
                        font.weight: Metrics.weightBody
                    }
                }

                Repeater {
                    model: root.controller.screencastBlockAppIds

                    delegate: SettingRow {
                        id: blockedEntry

                        required property int index
                        required property string modelData

                        objectName: "startupBlockedAppRow:" + blockedEntry.index
                        text: blockedEntry.modelData

                        Row {
                            spacing: Metrics.gap

                            Chip {
                                anchors.verticalCenter: parent.verticalCenter
                                tone: "warning"
                                text: PhosphorI18n.i18n("Redacted")
                            }

                            IconButton {
                                id: removeBlockedBtn

                                objectName: "startupRemoveBlockedAppButton:" + blockedEntry.index
                                anchors.verticalCenter: parent.verticalCenter
                                iconName: "trash"
                                text: PhosphorI18n.i18n("Remove blocked application %1", blockedEntry.modelData)
                                onClicked: {
                                    root.holdContentHeight();
                                    root.controller.removeBlockedAppId(blockedEntry.index);
                                }

                                Style.ToolTip {
                                    visible: removeBlockedBtn.hovered
                                    text: removeBlockedBtn.text
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}
