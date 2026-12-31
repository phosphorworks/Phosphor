// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import Phosphor.Design
import Phosphor.Settings as PhosphorSettings
import Phosphor.Style as Style
import org.phosphor.control as PhosphorControl
import org.phosphor.compositor.controlmodule

// The About page of the phosphor module. PhosphorSettings.AboutPage shows
// the icon, name, version, description, copyright and license. The Links and
// Credits sections of Phosphor go in extraContent.
PhosphorSettings.AboutPage {
    id: root

    // The window that shows the page. It is the host's window, which may
    // offer showWhatsNew() and showToast(). Null until the page is in a window.
    readonly property Window hostWindow: root.Window.window
    // The AboutPageController of the page, which PageHost sets. It gives the
    // version of Phosphor, which the host program's version may not be.
    // PageHost can set it to null later, when the registry drops it.
    required property QtObject controller
    // The application, which PageHost gives every page that it loads.
    required property PhosphorControl.ApplicationController settingsApp
    readonly property string _version: root.controller ? root.controller.version : ""
    readonly property bool _hasUnseen: root.hostWindow !== null && root.hostWindow.whatsNew !== undefined && root.hostWindow.whatsNew !== null && root.hostWindow.whatsNew.hasUnseen && (typeof root.hostWindow.whatsNew.isModuleUnseen !== "function" || root.hostWindow.whatsNew.isModuleUnseen("phosphor"))

    function _openSafeLink(kind: string, rawUrl: string): void {
        if (root.isSafeExternalUrl(rawUrl)) {
            const trimmed = rawUrl.trim();
            root.linkActivated(kind, trimmed);
            if (root.openLinksExternally)
                Qt.openUrlExternally(trimmed);
            return;
        }
        console.warn("AboutPage: refusing to open non-http(s) URL:", rawUrl);
        if (root.hostWindow !== null && typeof root.hostWindow.showToast === "function")
            root.hostWindow.showToast(PhosphorI18n.i18n("Cannot open this link"));
    }

    objectName: "phosphorAboutPage"
    appName: PhosphorI18n.i18n("Phosphor")
    appIcon: "phosphor"
    appVersion: root._version.length > 0 ? PhosphorI18n.i18n("Version %1", root._version) : PhosphorI18n.i18n("Version unknown")
    description: PhosphorI18n.i18n("Wayland compositor of the phosphor-works suite.")
    // This text is not translated. A copyright notice is a legal attribution,
    // not UI prose.
    copyright: "© 2026 Phosphor Works Team"
    license: "GPL-3.0-or-later"

    extraContent: [
        SettingSection {
            objectName: "aboutLinksSection"
            text: PhosphorI18n.i18n("Links")

            SettingGroup {
                width: parent.width

                LinkRow {
                    objectName: "linkRowGithub"
                    linkKind: "source"
                    text: PhosphorI18n.i18n("GitHub Repository")
                    url: "https://github.com/phosphorworks/Phosphor"
                }

                LinkRow {
                    objectName: "linkRowIssues"
                    linkKind: "issue"
                    text: PhosphorI18n.i18n("Report a Bug")
                    url: "https://github.com/phosphorworks/Phosphor/issues/new"
                }

                LinkRow {
                    objectName: "linkRowDiscord"
                    linkKind: "discord"
                    text: PhosphorI18n.i18n("Discord Community")
                    url: "https://discord.gg/9CQzAptdJ5"
                }

                LinkRow {
                    objectName: "linkRowDocs"
                    linkKind: "docs"
                    text: PhosphorI18n.i18n("Documentation")
                    url: "https://phosphor-works.org/phosphor/"
                }

                LinkRow {
                    objectName: "linkRowReleases"
                    linkKind: "releases"
                    text: PhosphorI18n.i18n("Releases")
                    url: "https://github.com/phosphorworks/Phosphor/releases"
                }

                SettingRow {
                    objectName: "linkRowWhatsNew"
                    text: PhosphorI18n.i18nc("@action:button opens the release history", "What is new")
                    // The host window keeps the What is new dialog. A window
                    // without it shows no row.
                    visible: root.hostWindow !== null && typeof root.hostWindow.showWhatsNew === "function"

                    Row {
                        spacing: Metrics.space10

                        Badge {
                            objectName: "whatsNewUnseenBadge"
                            anchors.verticalCenter: parent.verticalCenter
                            visible: root._hasUnseen
                            shown: root._hasUnseen
                            Accessible.ignored: true
                        }

                        Style.Button {
                            objectName: "whatsNewButton"
                            anchors.verticalCenter: parent.verticalCenter
                            text: PhosphorI18n.i18n("Open")
                            Accessible.name: PhosphorI18n.i18nc("@action:button opens the release history", "What is new")
                            Accessible.description: root._hasUnseen ? PhosphorI18n.i18n("Unseen release notes") : ""
                            onClicked: {
                                if (root.hostWindow !== null && typeof root.hostWindow.showWhatsNew === "function")
                                    root.hostWindow.showWhatsNew();
                            }
                        }
                    }
                }
            }
        },
        SettingSection {
            objectName: "aboutCreditsSection"
            text: PhosphorI18n.i18n("Credits")

            Rectangle {
                width: parent.width
                implicitHeight: creditsColumn.implicitHeight + 2 * Metrics.padCard
                radius: Metrics.radiusCard
                color: Theme.card

                Column {
                    id: creditsColumn

                    x: Metrics.padCard
                    y: Metrics.padCard
                    width: parent.width - 2 * Metrics.padCard
                    spacing: Metrics.space8

                    Text {
                        objectName: "creditsTeam"
                        width: parent.width
                        text: PhosphorI18n.i18n("Created by the Phosphor Works Team")
                        textFormat: Text.PlainText
                        wrapMode: Text.WordWrap
                        color: Theme.text
                        font.family: Metrics.fontUi
                        font.pixelSize: Metrics.textBody
                        font.weight: Metrics.weightStrong
                    }

                    Text {
                        objectName: "creditsStack"
                        width: parent.width
                        text: PhosphorI18n.i18n("Built with Qt, Vulkan, and Wayland.")
                        textFormat: Text.PlainText
                        wrapMode: Text.WordWrap
                        color: Theme.muted
                        font.family: Metrics.fontUi
                        font.pixelSize: Metrics.textBody
                        font.weight: Metrics.weightBody
                    }

                    Text {
                        objectName: "creditsLicense"
                        width: parent.width
                        text: PhosphorI18n.i18n("Phosphor is free software licensed under the GNU General Public License version 3 or later (GPL-3.0-or-later).")
                        textFormat: Text.PlainText
                        wrapMode: Text.WordWrap
                        color: Theme.muted
                        font.family: Metrics.fontUi
                        font.pixelSize: Metrics.textLabel
                        font.weight: Metrics.weightBody
                    }
                }
            }
        }
    ]

    component LinkRow: SettingRow {
        id: linkRow

        required property string linkKind
        required property string url

        Style.Button {
            objectName: linkRow.objectName + "Button"
            text: PhosphorI18n.i18n("Open")
            icon.name: "external"
            Accessible.name: linkRow.text
            Accessible.role: Accessible.Link
            Accessible.description: PhosphorI18n.i18n("Opens %1 in a web browser", linkRow.url)
            onClicked: root._openSafeLink(linkRow.linkKind, linkRow.url)
        }
    }
}
