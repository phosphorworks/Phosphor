// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Templates as T
import Phosphor.Design
import org.phosphor.compositor.controlmodule

// Asks whether the user can see the screens after a change. Phosphor goes back to the old state by itself when nobody
// answers. The dialog shows above each page, because the button that saves is there on each page.
T.Popup {
    id: root

    required property QtObject domain
    readonly property int _seconds: domain?.confirmSeconds ?? 0

    function _follow(): void {
        if (_seconds > 0)
            open();
        else
            close();
    }

    objectName: "keepSettingsDialog"
    modal: true
    dim: true
    focus: true
    padding: 0
    closePolicy: T.Popup.NoAutoClose
    parent: T.Overlay.overlay
    anchors.centerIn: T.Overlay.overlay
    width: Math.min(440, (parent?.width ?? 440) - 2 * Metrics.pageMargin)
    height: card.implicitHeight
    on_SecondsChanged: _follow()
    Component.onCompleted: _follow()
    Component.onDestruction: {
        if (domain)
            domain.questionShown = false;
    }
    onOpenedChanged: {
        if (domain)
            domain.questionShown = opened;
    }
    onOpened: keys.forceActiveFocus(Qt.PopupFocusReason)

    background: Item {}

    T.Overlay.modal: Rectangle {
        color: Theme.shade
    }

    contentItem: DialogCard {
        id: card

        // The text stays while the dialog fades out.
        property int shownSeconds: 1

        objectName: "keepSettingsCard"
        title: PhosphorI18n.i18n("Keep these settings?")
        text: shownSeconds === 1 ? PhosphorI18n.i18n("The old resolution comes back in 1 second.") : PhosphorI18n.i18np("The old resolution comes back in %n seconds.", shownSeconds)
        acceptText: PhosphorI18n.i18n("Keep")
        rejectText: PhosphorI18n.i18n("Go back")
        defaultAnswer: "reject"
        onAccepted: root.domain.keepSettings()
        onRejected: root.domain.goBack()

        // The card shows a focus ring whenever it has the keyboard itself. From here, the keys still go to the card, and
        // the ring shows only after Tab.
        Item {
            id: keys

            objectName: "keepSettingsKeys"
            Accessible.role: Accessible.StaticText
            Accessible.name: card.title
        }

        Binding on shownSeconds {
            when: root._seconds > 0
            value: root._seconds
            restoreMode: Binding.RestoreNone
        }
    }
}
