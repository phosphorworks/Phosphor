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
            headerText: PhosphorI18n.i18n("Startup commands")
            searchAnchor: "startupCommands"

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                SettingsRow {
                    title: PhosphorI18n.i18n("Launch XDG autostart entries")
                    description: PhosphorI18n.i18n("Run qualifying desktop files from XDG autostart folders when a full session starts.")
                    searchAnchor: "xdgAutostart"

                    SettingsSwitch {
                        checked: root.controller.xdgAutostart
                        accessibleName: PhosphorI18n.i18n("Launch XDG autostart entries")
                        onToggled: newValue => root.controller.xdgAutostart = newValue
                    }
                }

                RowLayout {
                    Layout.fillWidth: true
                    Layout.leftMargin: Kirigami.Units.largeSpacing
                    Layout.rightMargin: Kirigami.Units.largeSpacing
                    spacing: Kirigami.Units.smallSpacing

                    QQC2.TextField {
                        id: execOnceField

                        Layout.fillWidth: true
                        Accessible.name: PhosphorI18n.i18n("Run once on startup command")
                        placeholderText: PhosphorI18n.i18n("Run once on startup (for example: lambent)")
                    }

                    QQC2.Button {
                        text: PhosphorI18n.i18n("Add")
                        icon.name: "list-add"
                        enabled: execOnceField.text.trim().length > 0
                        Accessible.name: PhosphorI18n.i18n("Add startup command")
                        onClicked: {
                            root.holdContentHeight();
                            if (root.controller.addExecOnce(execOnceField.text)) {
                                execOnceField.text = "";
                            }
                        }
                    }
                }

                Repeater {
                    model: root.controller.execOnce

                    delegate: SettingsRow {
                        required property int index
                        required property string modelData

                        title: modelData
                        description: PhosphorI18n.i18n("Runs once on session start")

                        QQC2.Button {
                            text: PhosphorI18n.i18n("Remove")
                            icon.name: "list-remove"
                            Accessible.name: PhosphorI18n.i18n("Remove startup command %1 (%2)", modelData, index + 1)
                            onClicked: {
                                root.holdContentHeight();
                                root.controller.removeExecOnce(index);
                            }
                        }
                    }
                }

                RowLayout {
                    Layout.fillWidth: true
                    Layout.leftMargin: Kirigami.Units.largeSpacing
                    Layout.rightMargin: Kirigami.Units.largeSpacing
                    spacing: Kirigami.Units.smallSpacing

                    QQC2.TextField {
                        id: execReloadField

                        Layout.fillWidth: true
                        Accessible.name: PhosphorI18n.i18n("Run on reload command")
                        placeholderText: PhosphorI18n.i18n("Run on start and reload")
                    }

                    QQC2.Button {
                        text: PhosphorI18n.i18n("Add")
                        icon.name: "list-add"
                        enabled: execReloadField.text.trim().length > 0
                        Accessible.name: PhosphorI18n.i18n("Add reload command")
                        onClicked: {
                            root.holdContentHeight();
                            if (root.controller.addExecOnReload(execReloadField.text)) {
                                execReloadField.text = "";
                            }
                        }
                    }
                }

                Repeater {
                    model: root.controller.execOnReload

                    delegate: SettingsRow {
                        required property int index
                        required property string modelData

                        title: modelData
                        description: PhosphorI18n.i18n("Runs on start and configuration reload")

                        QQC2.Button {
                            text: PhosphorI18n.i18n("Remove")
                            icon.name: "list-remove"
                            Accessible.name: PhosphorI18n.i18n("Remove reload command %1 (%2)", modelData, index + 1)
                            onClicked: {
                                root.holdContentHeight();
                                root.controller.removeExecOnReload(index);
                            }
                        }
                    }
                }
            }
        }

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Session environment")
            searchAnchor: "sessionEnvironment"

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                RowLayout {
                    Layout.fillWidth: true
                    Layout.leftMargin: Kirigami.Units.largeSpacing
                    Layout.rightMargin: Kirigami.Units.largeSpacing
                    spacing: Kirigami.Units.smallSpacing

                    QQC2.TextField {
                        id: envKeyField

                        Layout.preferredWidth: Kirigami.Units.gridUnit * 11
                        Accessible.name: PhosphorI18n.i18n("Environment variable name")
                        placeholderText: "QT_SCALE_FACTOR"
                        onTextEdited: {
                            envError.text = "";
                            envError.visible = false;
                        }
                    }

                    QQC2.TextField {
                        id: envValField

                        Layout.fillWidth: true
                        Accessible.name: PhosphorI18n.i18n("Environment variable value")
                        placeholderText: "1"
                    }

                    QQC2.Button {
                        text: PhosphorI18n.i18n("Set")
                        icon.name: "list-add"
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

                Kirigami.InlineMessage {
                    id: envError

                    Layout.fillWidth: true
                    Layout.leftMargin: Kirigami.Units.largeSpacing
                    Layout.rightMargin: Kirigami.Units.largeSpacing
                    type: Kirigami.MessageType.Error
                    showCloseButton: true
                    visible: false
                }

                SettingsRow {
                    visible: root.controller.environment.length === 0
                    title: PhosphorI18n.i18n("No custom environment variables")
                    description: PhosphorI18n.i18n("Variables added here export to launched apps and systemd activation.")
                }

                Repeater {
                    model: root.controller.environment

                    delegate: SettingsRow {
                        required property int index
                        required property var modelData

                        readonly property string keyText: modelData.key !== undefined ? String(modelData.key) : ""
                        readonly property string valText: modelData.value !== undefined ? String(modelData.value) : ""

                        title: keyText
                        description: valText

                        QQC2.Button {
                            text: PhosphorI18n.i18n("Remove")
                            icon.name: "list-remove"
                            Accessible.name: PhosphorI18n.i18n("Remove environment variable %1", keyText)
                            onClicked: {
                                root.holdContentHeight();
                                root.controller.removeEnvVar(keyText);
                            }
                        }
                    }
                }
            }
        }

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Screencast privacy")
            searchAnchor: "screencastPrivacy"

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                RowLayout {
                    Layout.fillWidth: true
                    Layout.leftMargin: Kirigami.Units.largeSpacing
                    Layout.rightMargin: Kirigami.Units.largeSpacing
                    spacing: Kirigami.Units.smallSpacing

                    QQC2.TextField {
                        id: blockAppField

                        Layout.fillWidth: true
                        Accessible.name: PhosphorI18n.i18n("Blocked application ID")
                        placeholderText: "org.keepassxc.KeePassXC"
                    }

                    QQC2.Button {
                        text: PhosphorI18n.i18n("Block")
                        icon.name: "list-add"
                        enabled: blockAppField.text.trim().length > 0
                        Accessible.name: PhosphorI18n.i18n("Block application from screencast")
                        onClicked: {
                            root.holdContentHeight();
                            if (root.controller.addBlockedAppId(blockAppField.text)) {
                                blockAppField.text = "";
                            }
                        }
                    }
                }

                SettingsRow {
                    visible: root.controller.screencastBlockAppIds.length === 0
                    title: PhosphorI18n.i18n("No screencast privacy rules")
                    description: PhosphorI18n.i18n("Windows whose app ID matches a rule are blacked out in screen captures.")
                }

                Repeater {
                    model: root.controller.screencastBlockAppIds

                    delegate: SettingsRow {
                        required property int index
                        required property string modelData

                        title: modelData
                        description: PhosphorI18n.i18n("Redacted from screencast and window capture")

                        QQC2.Button {
                            text: PhosphorI18n.i18n("Remove")
                            icon.name: "list-remove"
                            Accessible.name: PhosphorI18n.i18n("Remove blocked application %1 (%2)", modelData, index + 1)
                            onClicked: {
                                root.holdContentHeight();
                                root.controller.removeBlockedAppId(index);
                            }
                        }
                    }
                }
            }
        }
    }
}
