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

    ColumnLayout {
        id: contentColumn

        objectName: "privacyContentColumn"
        x: root.centeredContentX
        width: root.centeredContentWidth
        spacing: Metrics.gapSection

        SettingSection {
            id: screencastPrivacySection

            objectName: "privacySection"
            Layout.fillWidth: true
            Component.onCompleted: root.registerSearchAnchor("screencastPrivacy", screencastPrivacySection)
            text: PhosphorI18n.i18n("Hidden from screen capture")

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

                            objectName: "privacyBlockAppField"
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

                            objectName: "privacyBlockAppButton"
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
                    objectName: "privacyEmptyRow"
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

                // The keys stay on the button of the row at the same place.
                Repeater {
                    model: RowPlaces {
                        rows: root.controller.screencastBlockAppIds.length
                    }
                    onItemRemoved: (index, item) => {
                        if (root && item?.removeButton.activeFocus)
                            blockAppField.forceActiveFocus(Qt.TabFocusReason);
                    }

                    delegate: SettingRow {
                        id: blockedEntry

                        required property int index
                        readonly property string appId: root.controller.screencastBlockAppIds[index] ?? ""
                        readonly property alias removeButton: removeBlockedBtn

                        objectName: "privacyBlockedAppRow:" + blockedEntry.index
                        text: blockedEntry.appId

                        Row {
                            spacing: Metrics.gap

                            Chip {
                                anchors.verticalCenter: parent.verticalCenter
                                tone: "warning"
                                text: PhosphorI18n.i18n("Redacted")
                            }

                            IconButton {
                                id: removeBlockedBtn

                                objectName: "privacyRemoveBlockedAppButton:" + blockedEntry.index
                                anchors.verticalCenter: parent.verticalCenter
                                iconName: "trash"
                                text: PhosphorI18n.i18n("Remove blocked application %1", blockedEntry.appId)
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
