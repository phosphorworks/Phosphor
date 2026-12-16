// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

import QtQuick
import org.phosphor.control
import org.phosphor.compositor.controlmodule

AboutPageShell {
    id: root

    required property QtObject controller
    required property ApplicationController settingsApp

    readonly property string _version: root.controller ? root.controller.version : ""

    appName: PhosphorI18n.i18n("Phosphor")
    appIcon: "preferences-desktop-display"
    appVersion: root._version.length > 0 ? PhosphorI18n.i18n("Version %1", root._version) : PhosphorI18n.i18n("Version unknown")
    description: PhosphorI18n.i18n("Wayland compositor of the phosphor-works suite.")
    copyright: "© 2026 Phosphor Works Team"
    license: PhosphorI18n.i18n("Phosphor is free software licensed under the GNU General Public License version 3 or later (GPL-3.0-or-later).")
    homepageUrl: "https://github.com/phosphorworks/Phosphor"
}
