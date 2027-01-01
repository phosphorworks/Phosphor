// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

pragma ComponentBehavior: Bound

import QtQuick
import Phosphor.Design
import Phosphor.Style as Style
import org.phosphor.compositor.controlmodule

// The tab "Size and position" of the page Screens: where the screens are, how they show, and the saved arrangements.
Column {
    id: root

    required property QtObject domain
    readonly property var _screens: domain?.screens ?? []
    readonly property var _shownOnes: _screens.filter(screen => screen.enabled)
    property string _selectedName: ""
    // The screen that shows until the user selects one, and while the selected one is not connected
    property string _firstName: ""
    // The screen of the map and of the section "Selected screen"
    readonly property var _selected: _screens.find(screen => screen.name === _selectedName) ?? _screens.find(screen => screen.name === _firstName) ?? null
    readonly property string _name: _selected?.name ?? ""
    readonly property bool _isOn: _selected?.enabled ?? false
    readonly property var _modes: _modesOf(_selected)
    property string _refreshName: ""
    // The screen of the section "Refresh". Null is all screens.
    readonly property var _refreshScreen: _screens.find(screen => screen.name === _refreshName) ?? null
    // The arrangement that gets a new name
    property string _renamed: ""
    property bool _saving: false

    // It starts with the primary screen, and stays when another one becomes that.
    function _chooseFirst(): void {
        if (!_screens.some(screen => screen.name === _firstName))
            _firstName = (_screens.find(screen => screen.primary) ?? _screens[0])?.name ?? "";
    }

    // Whether `name` shows the picture of `source`, also through other mirrors
    function _mirrors(name: string, source: string): bool {
        for (let i = 0; i < _screens.length && name !== ""; ++i) {
            name = _screens.find(screen => screen.name === name)?.mirrorOf ?? "";
            if (name === source)
                return true;
        }
        return false;
    }

    function _focus(button: Item): void {
        Qt.callLater(() => button.forceActiveFocus(Qt.TabFocusReason));
    }

    function _modeKey(width: int, height: int, refreshMilliHz: int): string {
        return width + "x" + height + "@" + refreshMilliHz;
    }

    function _modesOf(screen: var): var {
        if (!screen)
            return [];
        const current = {
            "width": screen.pixelWidth,
            "height": screen.pixelHeight,
            "refreshMilliHz": screen.refreshMilliHz
        };
        // The mode in use is first, so it stays when another one has the same text.
        const texts = [];
        return [current].concat(screen.modes ?? []).filter(mode => mode.width > 0 && mode.height > 0).map(mode => ({
                    "width": mode.width,
                    "height": mode.height,
                    "refreshMilliHz": mode.refreshMilliHz,
                    "preferred": mode.preferred ?? false,
                    "value": _modeKey(mode.width, mode.height, mode.refreshMilliHz),
                    "text": PhosphorI18n.i18nc("a resolution and a refresh rate", "%1 × %2, %3 Hz", mode.width, mode.height, Number((mode.refreshMilliHz / 1000).toFixed(2)).toLocaleString(Qt.locale(), "f", mode.refreshMilliHz % 1000 < 5 || mode.refreshMilliHz % 1000 > 995 ? 0 : 2))
                })).filter(mode => {
            if (texts.includes(mode.text))
                return false;
            texts.push(mode.text);
            return true;
        }).sort((a, b) => b.width * b.height - a.width * a.height || b.refreshMilliHz - a.refreshMilliHz);
    }

    function _useMode(value: string): void {
        const mode = _modes.find(mode => mode.value === value);
        if (mode)
            domain.setScreenMode(_name, mode.width, mode.height, mode.refreshMilliHz);
    }

    // The mode that the monitor prefers, when it tells one
    function _preferredMode(): string {
        const preferred = (_selected?.modes ?? []).find(mode => mode.preferred);
        const key = preferred ? _modeKey(preferred.width, preferred.height, preferred.refreshMilliHz) : "";
        return _modes.some(mode => mode.value === key) ? key : "";
    }

    function _forAllOrOne(setForAll: var, setForOne: var): void {
        if (_refreshScreen)
            setForOne(_refreshScreen.name);
        else
            setForAll();
    }

    spacing: Metrics.gapSection
    on_ScreensChanged: _chooseFirst()
    Component.onCompleted: _chooseFirst()

    ExtensionPage {
        id: place

        tab: root
    }

    KeepSettingsDialog {
        domain: root.domain
    }

    Column {
        width: parent.width
        spacing: Metrics.gapLoose

        ScreenArrangement {
            id: arrangement

            objectName: "screenArrangement"
            width: parent.width
            visible: root._screens.length > 0
            screens: root._screens
            current: root._name
            onPicked: name => root._selectedName = name
            onMoved: (name, x, y) => root.domain.setScreenPosition(name, x, y)
            Component.onCompleted: place.registerSearchAnchor("monitorArrangement", arrangement)
        }

        EmptyState {
            objectName: "noScreens"
            width: parent.width
            visible: root._screens.length === 0
            iconName: "screen"
            text: root.domain?.ipcConnected ? PhosphorI18n.i18n("No screens") : PhosphorI18n.i18n("Start a Phosphor session to arrange the screens")
        }

        InlineMessage {
            objectName: "screensError"
            width: parent.width
            visible: text !== ""
            kind: "error"
            text: root.domain?.actionError ?? ""
            dismissable: true
            onDismissed: root.domain.clearActionError()
        }
    }

    SettingSection {
        objectName: "sectionAllScreens"
        width: parent.width
        text: PhosphorI18n.i18n("All screens")

        SettingGroup {
            width: parent.width

            PageRow {
                id: primary

                page: place
                anchor: "primaryScreen"
                text: PhosphorI18n.i18n("Primary screen")
                visible: root._shownOnes.length > 0

                ValueList {
                    objectName: "primaryScreenControl"
                    options: root._shownOnes.map(screen => ({
                                "value": screen.name,
                                "text": screen.name
                            }))
                    value: root._shownOnes.find(screen => screen.primary)?.name ?? ""
                    Accessible.name: primary.text
                    onPicked: name => root.domain.setPrimaryScreen(name)
                }
            }

            SwitchRow {
                page: place
                anchor: "allowTearing"
                text: PhosphorI18n.i18n("Tearing in fullscreen apps")
                value: root.domain?.allowTearing ?? false
                modified: value
                onReset: root.domain.allowTearing = false
                onEdited: on => root.domain.allowTearing = on
            }
        }
    }

    SettingSection {
        id: selectedSection

        objectName: "sectionSelectedScreen"
        width: parent.width
        visible: root._selected !== null
        text: PhosphorI18n.i18n("Selected screen")
        Component.onCompleted: place.registerSearchAnchor("connectedOutputs", selectedSection)

        trailing: ScreenBar {
            objectName: "selectedScreenBar"
            label: PhosphorI18n.i18n("Selected screen")
            onlyScreen: true
            screens: root._screens.map(screen => screen.name)
            currentScreen: root._name
            onScreenPicked: name => root._selectedName = name
        }

        SettingGroup {
            width: parent.width

            SwitchRow {
                page: place
                anchor: "screenEnabled"
                text: PhosphorI18n.i18n("Enable")
                // One screen stays on.
                enabled: !root._isOn || root._shownOnes.length > 1
                value: root._isOn
                modified: !value
                onReset: root.domain.setScreenEnabled(root._name, true)
                onEdited: on => root.domain.setScreenEnabled(root._name, on)
            }

            PageRow {
                id: modeRow

                page: place
                anchor: "screenMode"
                text: PhosphorI18n.i18n("Resolution and refresh rate")
                enabled: root._isOn
                modified: root._preferredMode() !== "" && modeList.value !== root._preferredMode()
                onReset: root._useMode(root._preferredMode())

                ValueList {
                    id: modeList

                    objectName: "screenModeControl"
                    options: root._modes
                    value: root._modeKey(root._selected?.pixelWidth ?? 0, root._selected?.pixelHeight ?? 0, root._selected?.refreshMilliHz ?? 0)
                    otherText: ""
                    Accessible.name: modeRow.text
                    onPicked: value => root._useMode(value)
                }
            }

            PageRow {
                id: custom

                // The numbers that the user gave, for the screen that they are for
                property string _screen: ""
                property var _numbers: []
                readonly property var _shown: _numbers.length > 0 && _screen === root._name ? _numbers : [root._selected?.pixelWidth ?? 0, root._selected?.pixelHeight ?? 0, Math.round((root._selected?.refreshMilliHz ?? 0) / 1000)]

                function _edit(index: int, number: int): void {
                    _numbers = _shown.map((old, place) => place === index ? number : old);
                    _screen = root._name;
                }

                page: place
                anchor: "customMode"
                text: PhosphorI18n.i18n("Custom resolution")
                enabled: root._isOn

                Column {
                    spacing: Metrics.space8

                    Row {
                        anchors.right: parent.right
                        spacing: Metrics.space8

                        NumberField {
                            objectName: "customModeWidth"
                            from: 320
                            to: 16384
                            number: custom._shown[0]
                            suffix: PhosphorI18n.i18nc("unit, pixels", "px")
                            Accessible.name: PhosphorI18n.i18nc("a setting and one of its numbers", "%1, %2", custom.text, PhosphorI18n.i18n("Width"))
                            onEdited: number => custom._edit(0, number)
                        }

                        NumberField {
                            objectName: "customModeHeight"
                            from: 200
                            to: 16384
                            number: custom._shown[1]
                            suffix: PhosphorI18n.i18nc("unit, pixels", "px")
                            Accessible.name: PhosphorI18n.i18nc("a setting and one of its numbers", "%1, %2", custom.text, PhosphorI18n.i18n("Height"))
                            onEdited: number => custom._edit(1, number)
                        }

                        NumberField {
                            objectName: "customModeRefresh"
                            from: 1
                            to: 1000
                            number: custom._shown[2]
                            suffix: PhosphorI18n.i18nc("unit, hertz", "Hz")
                            Accessible.name: PhosphorI18n.i18nc("a setting and one of its numbers", "%1, %2", custom.text, PhosphorI18n.i18n("Refresh rate"))
                            onEdited: number => custom._edit(2, number)
                        }
                    }

                    Style.Button {
                        objectName: "customModeAdd"
                        anchors.right: parent.right
                        text: PhosphorI18n.i18n("Add")
                        Accessible.name: PhosphorI18n.i18nc("a button and its setting", "%1, %2", text, custom.text)
                        onClicked: root.domain.addScreenMode(root._name, custom._shown[0], custom._shown[1], custom._shown[2] * 1000)
                    }
                }
            }

            SliderRow {
                page: place
                anchor: "screenScale"
                text: PhosphorI18n.i18n("Scale")
                enabled: root._isOn
                from: 45
                to: 300
                stepSize: 5
                suffix: "%"
                // The place below 50 % is the automatic scale.
                offValue: 45
                offText: PhosphorI18n.i18n("Automatic")
                value: root._selected?.automaticScale ?? true ? 45 : Math.round(root._selected.scale * 1000) / 10
                modified: value !== 45
                onReset: root.domain.setScreenScale(root._name, 0)
                onEdited: percent => root.domain.setScreenScale(root._name, percent <= 45 ? 0 : percent / 100)
            }

            PageRow {
                id: rotationRow

                page: place
                anchor: "screenRotation"
                text: PhosphorI18n.i18n("Rotation")
                enabled: root._isOn
                modified: rotationList.value !== "normal"
                onReset: root.domain.setScreenTransform(root._name, "normal")

                ValueList {
                    id: rotationList

                    objectName: "screenRotationControl"
                    options: [
                        {
                            "value": "normal",
                            "text": PhosphorI18n.i18n("0°")
                        },
                        {
                            "value": "90",
                            "text": PhosphorI18n.i18n("90°")
                        },
                        {
                            "value": "180",
                            "text": PhosphorI18n.i18n("180°")
                        },
                        {
                            "value": "270",
                            "text": PhosphorI18n.i18n("270°")
                        },
                        {
                            "value": "flipped",
                            "text": PhosphorI18n.i18n("0°, mirrored")
                        },
                        {
                            "value": "flipped-90",
                            "text": PhosphorI18n.i18n("90°, mirrored")
                        },
                        {
                            "value": "flipped-180",
                            "text": PhosphorI18n.i18n("180°, mirrored")
                        },
                        {
                            "value": "flipped-270",
                            "text": PhosphorI18n.i18n("270°, mirrored")
                        }
                    ]
                    value: root._selected?.transform ?? "normal"
                    Accessible.name: rotationRow.text
                    onPicked: transform => root.domain.setScreenTransform(root._name, transform)
                }
            }

            PageRow {
                id: positionRow

                page: place
                anchor: "screenPosition"
                text: PhosphorI18n.i18n("Position")
                // A mirror has the place of its source.
                enabled: root._isOn && root._selected.mirrorOf === ""

                Row {
                    spacing: Metrics.space8

                    NumberField {
                        objectName: "screenPositionX"
                        from: -32768
                        to: 32767
                        number: root._selected?.x ?? 0
                        suffix: PhosphorI18n.i18nc("unit, pixels", "px")
                        Accessible.name: PhosphorI18n.i18nc("a setting and one of its numbers", "%1, %2", positionRow.text, PhosphorI18n.i18nc("the horizontal position", "X"))
                        onEdited: x => root.domain.setScreenPosition(root._name, x, root._selected.y)
                    }

                    NumberField {
                        objectName: "screenPositionY"
                        from: -32768
                        to: 32767
                        number: root._selected?.y ?? 0
                        suffix: PhosphorI18n.i18nc("unit, pixels", "px")
                        Accessible.name: PhosphorI18n.i18nc("a setting and one of its numbers", "%1, %2", positionRow.text, PhosphorI18n.i18nc("the vertical position", "Y"))
                        onEdited: y => root.domain.setScreenPosition(root._name, root._selected.x, y)
                    }
                }
            }

            PageRow {
                id: mirrorRow

                page: place
                anchor: "screenMirror"
                text: PhosphorI18n.i18n("Mirroring")
                enabled: root._isOn
                modified: mirrorList.value !== ""
                onReset: root.domain.setScreenMirror(root._name, "")

                ValueList {
                    id: mirrorList

                    objectName: "screenMirrorControl"
                    options: [
                        {
                            "value": "",
                            "text": PhosphorI18n.i18nc("no mirroring", "None")
                        }
                    ].concat(root._shownOnes.filter(screen => screen.name !== root._name && !root._mirrors(screen.name, root._name)).map(screen => ({
                                "value": screen.name,
                                "text": screen.name
                            })))
                    value: root._selected?.mirrorOf ?? ""
                    Accessible.name: mirrorRow.text
                    onPicked: source => root.domain.setScreenMirror(root._name, source)
                }
            }
        }
    }

    SettingSection {
        objectName: "sectionRefresh"
        width: parent.width
        text: PhosphorI18n.i18n("Refresh")

        trailing: ScreenBar {
            objectName: "refreshScreenBar"
            label: PhosphorI18n.i18n("Screen of %1", PhosphorI18n.i18n("Refresh"))
            screens: root._screens.map(screen => screen.name)
            currentScreen: root._refreshScreen?.name ?? ""
            currentScreenModified: root._refreshScreen?.ownRefresh ?? false
            onScreenPicked: name => root._refreshName = name
            onResetScreenRequested: name => root.domain.resetScreenRefresh(name)
        }

        SettingGroup {
            width: parent.width

            ChoiceRow {
                page: place
                anchor: "vrrMode"
                text: PhosphorI18n.i18n("Variable refresh rate")
                options: [
                    {
                        "value": "off",
                        "text": PhosphorI18n.i18n("Off")
                    },
                    {
                        "value": "fullscreen",
                        "text": PhosphorI18n.i18n("Fullscreen")
                    },
                    {
                        "value": "on-demand",
                        "text": PhosphorI18n.i18n("On demand")
                    },
                    {
                        "value": "on",
                        "text": PhosphorI18n.i18n("Always")
                    }
                ]
                value: (root._refreshScreen ? root._refreshScreen.vrr : root.domain?.vrrMode) ?? "off"
                modified: !root._refreshScreen && value !== "off"
                onReset: root.domain.vrrMode = "off"
                onEdited: mode => root._forAllOrOne(() => root.domain.vrrMode = mode, name => root.domain.setScreenVrr(name, mode))
            }

            SwitchRow {
                page: place
                anchor: "directScanout"
                text: PhosphorI18n.i18n("Direct scanout")
                value: (root._refreshScreen ? root._refreshScreen.directScanout : root.domain?.directScanout) ?? true
                modified: !root._refreshScreen && !value
                onReset: root.domain.directScanout = true
                onEdited: on => root._forAllOrOne(() => root.domain.directScanout = on, name => root.domain.setScreenDirectScanout(name, on))
            }

            SwitchRow {
                page: place
                anchor: "vfrIdle"
                text: PhosphorI18n.i18n("Lower frame rate when idle")
                value: (root._refreshScreen ? root._refreshScreen.vfrIdle : root.domain?.vfrIdle) ?? false
                modified: !root._refreshScreen && value
                onReset: root.domain.vfrIdle = false
                onEdited: on => root._forAllOrOne(() => root.domain.vfrIdle = on, name => root.domain.setScreenVfrIdle(name, on))
            }
        }
    }

    SettingSection {
        objectName: "sectionNewScreens"
        width: parent.width
        text: PhosphorI18n.i18n("New screens")

        SettingGroup {
            width: parent.width

            PageRow {
                id: newPosition

                page: place
                anchor: "newScreenPosition"
                text: PhosphorI18n.i18n("Default position")
                modified: root.domain?.fallbackPlacement !== "right"
                onReset: root.domain.fallbackPlacement = "right"

                ValueList {
                    objectName: "newScreenPositionControl"
                    options: [
                        {
                            "value": "right",
                            "text": PhosphorI18n.i18n("Right")
                        },
                        {
                            "value": "left",
                            "text": PhosphorI18n.i18n("Left")
                        },
                        {
                            "value": "above",
                            "text": PhosphorI18n.i18n("Above")
                        },
                        {
                            "value": "below",
                            "text": PhosphorI18n.i18n("Below")
                        },
                        {
                            "value": "mirror-primary",
                            "text": PhosphorI18n.i18n("Mirror primary screen")
                        }
                    ]
                    value: root.domain?.fallbackPlacement ?? "right"
                    Accessible.name: newPosition.text
                    onPicked: placement => root.domain.fallbackPlacement = placement
                }
            }

            SliderRow {
                page: place
                anchor: "newScreenScale"
                text: PhosphorI18n.i18n("Default scale")
                from: 45
                to: 300
                stepSize: 5
                suffix: "%"
                offValue: 45
                offText: PhosphorI18n.i18n("Automatic")
                value: (root.domain?.fallbackScale ?? 0) > 0 ? Math.round(root.domain.fallbackScale * 1000) / 10 : 45
                modified: value !== 45
                onReset: root.domain.fallbackScale = 0
                onEdited: percent => root.domain.fallbackScale = percent <= 45 ? 0 : percent / 100
            }
        }
    }

    SettingSection {
        id: arrangements

        objectName: "sectionSavedArrangements"
        width: parent.width
        text: PhosphorI18n.i18n("Saved arrangements")
        Component.onCompleted: place.registerSearchAnchor("displayProfiles", arrangements)

        SettingGroup {
            width: parent.width

            Repeater {
                model: RowPlaces {
                    rows: root.domain?.arrangements.length ?? 0
                }
                // The rows after a removed one move up, and the last row goes.
                onItemRemoved: (index, item) => {
                    if (root && item?.removeButton.activeFocus)
                        Qt.callLater(currentArrangement.takeFocus);
                }

                SettingRow {
                    id: saved

                    required property int index
                    readonly property string name: root.domain?.arrangements[index]?.name ?? ""
                    readonly property alias removeButton: removeButton
                    readonly property bool isRenamed: name !== "" && root._renamed === name

                    function _rename(newName: string): void {
                        const wanted = newName.trim();
                        if (root.domain.renameArrangement(name, newName))
                            _endRename();
                        else if (wanted === "")
                            renameField.fail(PhosphorI18n.i18n("Enter a name"));
                        else if (wanted !== name && root.domain.arrangements.some(other => other.name === wanted))
                            renameField.fail(PhosphorI18n.i18n("This name exists already"));
                    }

                    function _endRename(): void {
                        root._renamed = "";
                        root._focus(renameButton);
                    }

                    objectName: "arrangement" + index
                    text: isRenamed ? "" : name
                    accessibleName: name

                    Row {
                        spacing: Metrics.space8

                        NameField {
                            id: renameField

                            objectName: "arrangementName" + saved.index
                            visible: saved.isRenamed
                            actionText: PhosphorI18n.i18n("Rename")
                            label: saved.name
                            onAccepted: newName => saved._rename(newName)
                            onCancelled: saved._endRename()
                        }

                        Style.Button {
                            objectName: "arrangementApply" + saved.index
                            visible: !saved.isRenamed
                            // Phosphor does not know a new or renamed one before the save.
                            enabled: root.domain?.arrangements[saved.index]?.usable ?? false
                            text: PhosphorI18n.i18n("Apply")
                            Accessible.name: PhosphorI18n.i18nc("a setting and its button", "%1, %2", saved.name, text)
                            onClicked: root.domain.useArrangement(saved.name)
                        }

                        Style.Button {
                            id: renameButton

                            objectName: "arrangementRename" + saved.index
                            visible: !saved.isRenamed
                            text: PhosphorI18n.i18n("Rename")
                            Accessible.name: PhosphorI18n.i18nc("a setting and its button", "%1, %2", saved.name, text)
                            onClicked: {
                                root._renamed = saved.name;
                                renameField.start(saved.name);
                            }
                        }

                        Style.Button {
                            id: removeButton

                            objectName: "arrangementRemove" + saved.index
                            visible: !saved.isRenamed
                            text: PhosphorI18n.i18n("Remove")
                            Accessible.name: PhosphorI18n.i18nc("a setting and its button", "%1, %2", saved.name, text)
                            onClicked: {
                                place.holdContentHeight();
                                // The rows after this one move up, and an open field would be at another name.
                                root._renamed = "";
                                root.domain.removeArrangement(saved.name);
                            }
                        }
                    }
                }
            }

            SettingRow {
                id: currentArrangement

                objectName: "currentArrangement"
                text: PhosphorI18n.i18n("Current arrangement")

                function takeFocus(): void {
                    if (root._saving)
                        saveField.takeFocus();
                    else
                        saveButton.forceActiveFocus(Qt.TabFocusReason);
                }

                function _endSave(): void {
                    root._saving = false;
                    root._focus(saveButton);
                }

                Row {
                    spacing: Metrics.space8

                    NameField {
                        id: saveField

                        objectName: "currentArrangementName"
                        visible: root._saving
                        actionText: PhosphorI18n.i18n("Save")
                        label: currentArrangement.text
                        onAccepted: name => {
                            place.holdContentHeight();
                            if (root.domain.saveArrangement(name))
                                currentArrangement._endSave();
                            else if (name.trim() === "")
                                saveField.fail(PhosphorI18n.i18n("Enter a name"));
                        }
                        onCancelled: currentArrangement._endSave()
                    }

                    Style.Button {
                        id: saveButton

                        objectName: "currentArrangementSave"
                        visible: !root._saving
                        text: PhosphorI18n.i18n("Save")
                        Accessible.name: PhosphorI18n.i18nc("a setting and its button", "%1, %2", currentArrangement.text, text)
                        onClicked: {
                            root._saving = true;
                            saveField.start("");
                        }
                    }
                }
            }
        }
    }

    SettingSection {
        id: absent

        readonly property var _entries: root.domain?.savedScreens ?? []

        objectName: "sectionSavedScreens"
        width: parent.width
        visible: _entries.length > 0
        text: PhosphorI18n.i18n("Saved output configurations")
        Component.onCompleted: place.registerSearchAnchor("savedOutputs", absent)

        SettingGroup {
            width: parent.width

            Repeater {
                model: RowPlaces {
                    rows: absent._entries.length
                }
                // The section goes with its last row.
                onItemRemoved: (index, item) => {
                    if (root && item?.removeButton.activeFocus)
                        Qt.callLater(currentArrangement.takeFocus);
                }

                SettingRow {
                    id: absentRow

                    required property int index
                    readonly property alias removeButton: absentRemove
                    readonly property var entry: absent._entries[index] ?? ({})
                    readonly property string monitor: [entry.make ?? "", entry.model ?? ""].filter(part => part !== "").join(" ")
                    readonly property string detail: entry.serial ?? entry.name ?? ""

                    objectName: "savedScreen" + index
                    text: monitor === "" ? detail : detail === "" ? monitor : PhosphorI18n.i18nc("a monitor and its serial number or connector", "%1 (%2)", monitor, detail)

                    Row {
                        spacing: Metrics.space16

                        Text {
                            anchors.verticalCenter: parent.verticalCenter
                            visible: text !== ""
                            text: absentRow.entry.width !== undefined && absentRow.entry.height !== undefined ? PhosphorI18n.i18nc("a resolution", "%1 × %2", absentRow.entry.width, absentRow.entry.height) : ""
                            textFormat: Text.PlainText
                            color: Theme.muted
                            font.family: Metrics.fontUi
                            font.pixelSize: Metrics.textBody
                            font.weight: Metrics.weightBody
                        }

                        Style.Button {
                            id: absentRemove

                            objectName: "savedScreenRemove" + absentRow.index
                            text: PhosphorI18n.i18n("Remove")
                            Accessible.name: PhosphorI18n.i18nc("a setting and its button", "%1, %2", absentRow.text, text)
                            onClicked: {
                                place.holdContentHeight();
                                root.domain.removeSavedScreen(absentRow.entry.index);
                            }
                        }
                    }
                }
            }
        }
    }
}
