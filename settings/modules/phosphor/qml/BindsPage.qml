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
    contentHeight: column.implicitHeight

    ColumnLayout {
        id: column

        width: parent.width
        spacing: Kirigami.Units.largeSpacing

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Add key binding")

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                RowLayout {
                    Layout.fillWidth: true
                    Layout.leftMargin: Kirigami.Units.largeSpacing
                    Layout.rightMargin: Kirigami.Units.largeSpacing
                    spacing: Kirigami.Units.smallSpacing

                    QQC2.TextField {
                        id: comboField

                        Layout.preferredWidth: Kirigami.Units.gridUnit * 10
                        Accessible.name: PhosphorI18n.i18n("Key combination")
                        placeholderText: "Super+Return"
                        onTextEdited: {
                            addError.text = "";
                            addError.visible = false;
                        }
                    }

                    QQC2.TextField {
                        id: commandField

                        Layout.fillWidth: true
                        Accessible.name: PhosphorI18n.i18n("Command")
                        placeholderText: "afterglow"
                        onTextEdited: {
                            addError.text = "";
                            addError.visible = false;
                        }
                    }

                    QQC2.Button {
                        text: PhosphorI18n.i18n("Add")
                        icon.name: "list-add"
                        enabled: comboField.text.trim().length > 0 && commandField.text.trim().length > 0
                        onClicked: {
                            if (root.controller.addBind(comboField.text, commandField.text)) {
                                comboField.text = "";
                                commandField.text = "";
                                addError.text = "";
                                addError.visible = false;
                            } else {
                                addError.text = PhosphorI18n.i18n("Enter a valid key combination and command.");
                                addError.visible = true;
                            }
                        }
                    }
                }

                Kirigami.InlineMessage {
                    id: addError

                    Layout.fillWidth: true
                    Layout.leftMargin: Kirigami.Units.largeSpacing
                    Layout.rightMargin: Kirigami.Units.largeSpacing
                    type: Kirigami.MessageType.Error
                    showCloseButton: true
                    visible: false
                }
            }
        }

        SettingsCard {
            Layout.fillWidth: true
            headerText: PhosphorI18n.i18n("Configured bindings")
            searchAnchor: "bindsList"

            contentItem: ColumnLayout {
                spacing: Kirigami.Units.smallSpacing

                SettingsRow {
                    visible: root.controller.binds.length === 0
                    title: PhosphorI18n.i18n("No user command bindings configured")
                    description: PhosphorI18n.i18n("Add a key combination and command above, then apply changes.")
                }

                Repeater {
                    model: root.controller.binds

                    delegate: SettingsRow {
                        required property int index
                        required property var modelData

                        readonly property string comboText: modelData.combo !== undefined ? String(modelData.combo) : ""

                        title: comboText
                        description: modelData.command !== undefined ? String(modelData.command) : ""

                        QQC2.Button {
                            text: PhosphorI18n.i18n("Remove")
                            icon.name: "list-remove"
                            Accessible.name: PhosphorI18n.i18n("Remove binding %1", comboText)
                            onClicked: root.controller.removeBind(index)
                        }
                    }
                }
            }
        }
    }
}
