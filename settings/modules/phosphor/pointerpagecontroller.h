// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "pointerlookdomain.h"

#include <PhosphorControl/PageController.h>

#include <QJsonArray>
#include <QList>
#include <QPointer>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

namespace Phosphor::ControlModule {

class PhosphorConfigStore;
class PhosphorIpcBridge;

/**
 * Controller for the page Pointer (`phosphor:pointer`): the settings of the mouse, touchpad, trackpoint, tablet and
 * touchscreen in the `input` section of config.json, and the settings for one device (`input.devices`).
 */
class PointerPageController final : public PhosphorControl::PageController
{
    Q_OBJECT
    // Tab Look
    Q_PROPERTY(Phosphor::ControlModule::PointerLookDomain* look READ look CONSTANT)
    Q_PROPERTY(bool middleClickPaste READ middleClickPaste WRITE setMiddleClickPaste NOTIFY valuesChanged)

    // Mouse
    Q_PROPERTY(double mouseAccelSpeed READ mouseAccelSpeed WRITE setMouseAccelSpeed NOTIFY valuesChanged)
    Q_PROPERTY(QString mouseAccelProfile READ mouseAccelProfile WRITE setMouseAccelProfile NOTIFY valuesChanged)
    Q_PROPERTY(bool mouseNaturalScroll READ mouseNaturalScroll WRITE setMouseNaturalScroll NOTIFY valuesChanged)
    Q_PROPERTY(bool mouseLeftHanded READ mouseLeftHanded WRITE setMouseLeftHanded NOTIFY valuesChanged)
    Q_PROPERTY(bool mouseMiddleEmulation READ mouseMiddleEmulation WRITE setMouseMiddleEmulation NOTIFY valuesChanged)
    Q_PROPERTY(double mouseScrollFactor READ mouseScrollFactor WRITE setMouseScrollFactor NOTIFY valuesChanged)
    Q_PROPERTY(
        bool mouseScrollButtonLock READ mouseScrollButtonLock WRITE setMouseScrollButtonLock NOTIFY valuesChanged)

    /// The button that scrolls while it is down: `none`, `middle`, `back` or `forward`. The file can have something
    /// else: `default` for the button that the device gives, the number of a button, or another method.
    Q_PROPERTY(QString mouseScrollWith READ mouseScrollWith WRITE setMouseScrollWith NOTIFY valuesChanged)
    Q_PROPERTY(
        QString trackpointScrollWith READ trackpointScrollWith WRITE setTrackpointScrollWith NOTIFY valuesChanged)

    // Touchpad
    /// `off`, `on` or `lock`
    Q_PROPERTY(QString touchpadTapDrag READ touchpadTapDrag WRITE setTouchpadTapDrag NOTIFY valuesChanged)
    Q_PROPERTY(bool touchpadTapToClick READ touchpadTapToClick WRITE setTouchpadTapToClick NOTIFY valuesChanged)
    Q_PROPERTY(
        QString touchpadTapButtonMap READ touchpadTapButtonMap WRITE setTouchpadTapButtonMap NOTIFY valuesChanged)
    Q_PROPERTY(
        bool touchpadNaturalScroll READ touchpadNaturalScroll WRITE setTouchpadNaturalScroll NOTIFY valuesChanged)
    Q_PROPERTY(bool touchpadDisableWhileTyping READ touchpadDisableWhileTyping WRITE setTouchpadDisableWhileTyping
                   NOTIFY valuesChanged)
    Q_PROPERTY(bool touchpadLeftHanded READ touchpadLeftHanded WRITE setTouchpadLeftHanded NOTIFY valuesChanged)
    Q_PROPERTY(
        bool touchpadMiddleEmulation READ touchpadMiddleEmulation WRITE setTouchpadMiddleEmulation NOTIFY valuesChanged)
    Q_PROPERTY(
        QString touchpadScrollMethod READ touchpadScrollMethod WRITE setTouchpadScrollMethod NOTIFY valuesChanged)
    Q_PROPERTY(QString touchpadClickMethod READ touchpadClickMethod WRITE setTouchpadClickMethod NOTIFY valuesChanged)
    Q_PROPERTY(
        QString touchpadAccelProfile READ touchpadAccelProfile WRITE setTouchpadAccelProfile NOTIFY valuesChanged)
    Q_PROPERTY(double touchpadAccelSpeed READ touchpadAccelSpeed WRITE setTouchpadAccelSpeed NOTIFY valuesChanged)
    Q_PROPERTY(double touchpadScrollFactor READ touchpadScrollFactor WRITE setTouchpadScrollFactor NOTIFY valuesChanged)
    Q_PROPERTY(
        QString touchpadSendEventsMode READ touchpadSendEventsMode WRITE setTouchpadSendEventsMode NOTIFY valuesChanged)

    // Trackpoint, Tablet & Touch
    Q_PROPERTY(double trackpointAccelSpeed READ trackpointAccelSpeed WRITE setTrackpointAccelSpeed NOTIFY valuesChanged)
    Q_PROPERTY(
        QString trackpointAccelProfile READ trackpointAccelProfile WRITE setTrackpointAccelProfile NOTIFY valuesChanged)
    Q_PROPERTY(
        bool trackpointNaturalScroll READ trackpointNaturalScroll WRITE setTrackpointNaturalScroll NOTIFY valuesChanged)
    Q_PROPERTY(
        double trackpointScrollFactor READ trackpointScrollFactor WRITE setTrackpointScrollFactor NOTIFY valuesChanged)
    Q_PROPERTY(bool trackpointScrollButtonLock READ trackpointScrollButtonLock WRITE setTrackpointScrollButtonLock
                   NOTIFY valuesChanged)
    Q_PROPERTY(QString tabletOutputName READ tabletOutputName WRITE setTabletOutputName NOTIFY valuesChanged)
    Q_PROPERTY(bool tabletLeftHanded READ tabletLeftHanded WRITE setTabletLeftHanded NOTIFY valuesChanged)
    Q_PROPERTY(int tabletRotationDegrees READ tabletRotationDegrees WRITE setTabletRotationDegrees NOTIFY valuesChanged)
    Q_PROPERTY(bool tabletRelativeMode READ tabletRelativeMode WRITE setTabletRelativeMode NOTIFY valuesChanged)
    /// The part of the tablet that covers the screen, in percent of its width and height.
    Q_PROPERTY(int tabletAreaX READ tabletAreaX WRITE setTabletAreaX NOTIFY valuesChanged)
    Q_PROPERTY(int tabletAreaY READ tabletAreaY WRITE setTabletAreaY NOTIFY valuesChanged)
    Q_PROPERTY(int tabletAreaWidth READ tabletAreaWidth WRITE setTabletAreaWidth NOTIFY valuesChanged)
    Q_PROPERTY(int tabletAreaHeight READ tabletAreaHeight WRITE setTabletAreaHeight NOTIFY valuesChanged)
    Q_PROPERTY(double tabletPressureMin READ tabletPressureMin WRITE setTabletPressureMin NOTIFY valuesChanged)
    Q_PROPERTY(double tabletPressureMax READ tabletPressureMax WRITE setTabletPressureMax NOTIFY valuesChanged)
    Q_PROPERTY(double tabletPressureGamma READ tabletPressureGamma WRITE setTabletPressureGamma NOTIFY valuesChanged)
    Q_PROPERTY(QString touchOutputName READ touchOutputName WRITE setTouchOutputName NOTIFY valuesChanged)

    /// The devices that Phosphor has are all of another type than mouse, touchpad or trackpoint.
    Q_PROPERTY(bool hasNoDevice READ hasNoDevice NOTIFY devicesChanged)
    /// The names of the connected devices that `deviceOverrides` does not name. Settings for a part of a name can
    /// apply to a device of this list, and its own settings then go over them.
    Q_PROPERTY(QStringList otherDevices READ otherDevices NOTIFY devicesChanged)
    /// The settings for one device, as the file has them
    Q_PROPERTY(QVariantList deviceOverrides READ deviceOverrides NOTIFY deviceOverridesChanged)
    /// The names of the connected screens
    Q_PROPERTY(QStringList screens READ screens NOTIFY screensChanged)

    /// The defaults of the settings, by the names of the properties
    Q_PROPERTY(QVariantMap defaults READ defaults CONSTANT)

    // Bounds
    Q_PROPERTY(int minAccelSpeedPercent READ minAccelSpeedPercent CONSTANT)
    Q_PROPERTY(int maxAccelSpeedPercent READ maxAccelSpeedPercent CONSTANT)
    Q_PROPERTY(int minScrollFactorPercent READ minScrollFactorPercent CONSTANT)
    Q_PROPERTY(int maxScrollFactorPercent READ maxScrollFactorPercent CONSTANT)
    Q_PROPERTY(int minTabletPressureGammaPercent READ minTabletPressureGammaPercent CONSTANT)
    Q_PROPERTY(int maxTabletPressureGammaPercent READ maxTabletPressureGammaPercent CONSTANT)

public:
    PointerPageController(const QString& id, PhosphorConfigStore* store, PhosphorIpcBridge* ipc = nullptr,
                          QObject* parent = nullptr);

    /// The pointer itself, which has a section of its own in the file
    [[nodiscard]] PointerLookDomain* look() const noexcept;

    [[nodiscard]] bool middleClickPaste() const noexcept;
    void setMiddleClickPaste(bool enabled);

    [[nodiscard]] double mouseAccelSpeed() const noexcept;
    void setMouseAccelSpeed(double speed);
    [[nodiscard]] QString mouseAccelProfile() const;
    void setMouseAccelProfile(const QString& profile);
    [[nodiscard]] bool mouseNaturalScroll() const noexcept;
    void setMouseNaturalScroll(bool enabled);
    [[nodiscard]] bool mouseLeftHanded() const noexcept;
    void setMouseLeftHanded(bool enabled);
    [[nodiscard]] bool mouseMiddleEmulation() const noexcept;
    void setMouseMiddleEmulation(bool enabled);
    [[nodiscard]] double mouseScrollFactor() const noexcept;
    void setMouseScrollFactor(double factor);
    [[nodiscard]] QString mouseScrollMethod() const;
    void setMouseScrollMethod(const QString& method);
    [[nodiscard]] int mouseScrollButton() const noexcept;
    void setMouseScrollButton(int button);
    [[nodiscard]] QString mouseScrollWith() const;
    void setMouseScrollWith(const QString& button);
    [[nodiscard]] bool mouseScrollButtonLock() const noexcept;
    void setMouseScrollButtonLock(bool enabled);

    [[nodiscard]] bool touchpadTapToClick() const noexcept;
    void setTouchpadTapToClick(bool enabled);
    [[nodiscard]] bool touchpadTapAndDrag() const noexcept;
    void setTouchpadTapAndDrag(bool enabled);
    [[nodiscard]] bool touchpadTapDragLock() const noexcept;
    void setTouchpadTapDragLock(bool enabled);
    [[nodiscard]] QString touchpadTapDrag() const;
    void setTouchpadTapDrag(const QString& mode);
    [[nodiscard]] QString touchpadTapButtonMap() const;
    void setTouchpadTapButtonMap(const QString& map);
    [[nodiscard]] bool touchpadNaturalScroll() const noexcept;
    void setTouchpadNaturalScroll(bool enabled);
    [[nodiscard]] bool touchpadDisableWhileTyping() const noexcept;
    void setTouchpadDisableWhileTyping(bool enabled);
    [[nodiscard]] bool touchpadLeftHanded() const noexcept;
    void setTouchpadLeftHanded(bool enabled);
    [[nodiscard]] bool touchpadMiddleEmulation() const noexcept;
    void setTouchpadMiddleEmulation(bool enabled);
    [[nodiscard]] QString touchpadScrollMethod() const;
    void setTouchpadScrollMethod(const QString& method);
    [[nodiscard]] QString touchpadClickMethod() const;
    void setTouchpadClickMethod(const QString& method);
    [[nodiscard]] QString touchpadAccelProfile() const;
    void setTouchpadAccelProfile(const QString& profile);
    [[nodiscard]] double touchpadAccelSpeed() const noexcept;
    void setTouchpadAccelSpeed(double speed);
    [[nodiscard]] double touchpadScrollFactor() const noexcept;
    void setTouchpadScrollFactor(double factor);
    [[nodiscard]] QString touchpadSendEventsMode() const;
    void setTouchpadSendEventsMode(const QString& mode);

    [[nodiscard]] double trackpointAccelSpeed() const noexcept;
    void setTrackpointAccelSpeed(double speed);
    [[nodiscard]] QString trackpointAccelProfile() const;
    void setTrackpointAccelProfile(const QString& profile);
    [[nodiscard]] bool trackpointNaturalScroll() const noexcept;
    void setTrackpointNaturalScroll(bool enabled);
    [[nodiscard]] double trackpointScrollFactor() const noexcept;
    void setTrackpointScrollFactor(double factor);
    [[nodiscard]] int trackpointScrollButton() const noexcept;
    void setTrackpointScrollButton(int button);
    [[nodiscard]] QString trackpointScrollWith() const;
    void setTrackpointScrollWith(const QString& button);
    [[nodiscard]] bool trackpointScrollButtonLock() const noexcept;
    void setTrackpointScrollButtonLock(bool enabled);

    [[nodiscard]] QString tabletOutputName() const;
    void setTabletOutputName(const QString& name);
    [[nodiscard]] bool tabletLeftHanded() const noexcept;
    void setTabletLeftHanded(bool enabled);
    [[nodiscard]] int tabletRotationDegrees() const noexcept;
    void setTabletRotationDegrees(int degrees);
    [[nodiscard]] bool tabletRelativeMode() const noexcept;
    void setTabletRelativeMode(bool enabled);
    [[nodiscard]] int tabletAreaX() const noexcept;
    void setTabletAreaX(int percent);
    [[nodiscard]] int tabletAreaY() const noexcept;
    void setTabletAreaY(int percent);
    [[nodiscard]] int tabletAreaWidth() const noexcept;
    void setTabletAreaWidth(int percent);
    [[nodiscard]] int tabletAreaHeight() const noexcept;
    void setTabletAreaHeight(int percent);
    [[nodiscard]] double tabletPressureMin() const noexcept;
    void setTabletPressureMin(double value);
    [[nodiscard]] double tabletPressureMax() const noexcept;
    void setTabletPressureMax(double value);
    [[nodiscard]] double tabletPressureGamma() const noexcept;
    void setTabletPressureGamma(double value);
    [[nodiscard]] QString touchOutputName() const;
    void setTouchOutputName(const QString& name);

    [[nodiscard]] bool hasNoDevice() const;
    [[nodiscard]] QStringList otherDevices() const;
    [[nodiscard]] QVariantList deviceOverrides() const;
    [[nodiscard]] QStringList screens() const;
    [[nodiscard]] QVariantMap defaults() const;

    Q_INVOKABLE void addDeviceOverride(const QString& matchName);
    Q_INVOKABLE void updateDeviceOverride(int index, const QVariantMap& fields);
    Q_INVOKABLE void removeDeviceOverride(int index);

    [[nodiscard]] int minAccelSpeedPercent() const noexcept;
    [[nodiscard]] int maxAccelSpeedPercent() const noexcept;
    [[nodiscard]] int minScrollFactorPercent() const noexcept;
    [[nodiscard]] int maxScrollFactorPercent() const noexcept;
    [[nodiscard]] int minTabletPressureGammaPercent() const noexcept;
    [[nodiscard]] int maxTabletPressureGammaPercent() const noexcept;

    [[nodiscard]] bool isDirty() const override;
    [[nodiscard]] bool supportsReset() const override;

public Q_SLOTS:
    void apply() override;
    void discard() override;
    void resetToDefaults() override;

Q_SIGNALS:
    void valuesChanged();
    void devicesChanged();
    void screensChanged();
    void deviceOverridesChanged();

private:
    struct PointerState
    {
        bool middleClickPaste = true;

        double mouseAccelSpeed = 0.0;
        QString mouseAccelProfile = QStringLiteral("adaptive");
        bool mouseNaturalScroll = false;
        bool mouseLeftHanded = false;
        bool mouseMiddleEmulation = false;
        double mouseScrollFactor = 1.0;
        QString mouseScrollMethod = QStringLiteral("none");
        int mouseScrollButton = 0;
        bool mouseScrollButtonLock = false;

        bool touchpadTapToClick = true;
        bool touchpadTapAndDrag = true;
        bool touchpadTapDragLock = false;
        QString touchpadTapButtonMap = QStringLiteral("lrm");
        bool touchpadNaturalScroll = false;
        bool touchpadDisableWhileTyping = true;
        bool touchpadLeftHanded = false;
        bool touchpadMiddleEmulation = false;
        QString touchpadScrollMethod = QStringLiteral("two-finger");
        QString touchpadClickMethod = QStringLiteral("button-areas");
        QString touchpadAccelProfile = QStringLiteral("adaptive");
        double touchpadAccelSpeed = 0.0;
        double touchpadScrollFactor = 1.0;
        QString touchpadSendEventsMode = QStringLiteral("enabled");

        double trackpointAccelSpeed = 0.0;
        QString trackpointAccelProfile = QStringLiteral("adaptive");
        bool trackpointNaturalScroll = false;
        double trackpointScrollFactor = 1.0;
        int trackpointScrollButton = 274;
        bool trackpointScrollButtonLock = false;

        QString tabletOutputName;
        bool tabletLeftHanded = false;
        int tabletRotationDegrees = 0;
        bool tabletRelativeMode = false;
        double tabletRegionX = 0.0;
        double tabletRegionY = 0.0;
        double tabletRegionW = 1.0;
        double tabletRegionH = 1.0;
        double tabletPressureMin = 0.0;
        double tabletPressureMax = 1.0;
        double tabletPressureGamma = 1.0;
        QString touchOutputName;

        QJsonArray deviceOverrides;

        [[nodiscard]] bool mouseEqual(const PointerState& other) const noexcept;
        [[nodiscard]] bool touchpadEqual(const PointerState& other) const noexcept;
        [[nodiscard]] bool trackpointEqual(const PointerState& other) const noexcept;
        [[nodiscard]] bool tabletEqual(const PointerState& other) const noexcept;
        [[nodiscard]] bool touchEqual(const PointerState& other) const noexcept;
        [[nodiscard]] bool operator==(const PointerState& other) const noexcept;
    };

    /// The connected mice, touchpads and trackpoints
    [[nodiscard]] QList<QVariantMap> pointerDevices() const;
    void refreshDevices();
    void refreshScreens();
    void setScreens(const QStringList& screens);
    void forgetDevices();
    [[nodiscard]] bool loadFromStore(PointerState& outState, QString& errorOut) const;
    [[nodiscard]] static QString normalizeAccelProfile(const QString& profile);
    [[nodiscard]] static QString normalizeScrollMethod(const QString& method, const QString& fallback);
    [[nodiscard]] static QString normalizeClickMethod(const QString& method);
    [[nodiscard]] static QString normalizeTapButtonMap(const QString& map);
    [[nodiscard]] static QString normalizeSendEventsMode(const QString& mode);
    void setStaged(const PointerState& next);
    void updateDirty();

    QPointer<PhosphorConfigStore> m_store;
    QPointer<PhosphorIpcBridge> m_ipc;
    PointerState m_saved;
    PointerState m_staged;
    PointerLookDomain* m_look = nullptr;
    QVariantMap m_defaults;
    /// Empty while Phosphor gives no devices
    QVariantList m_connectedDevices;
    quint64 m_devicesRefreshGen = 0;
    QStringList m_screens;
    quint64 m_screensRefreshGen = 0;
    bool m_dirty = false;
};

} // namespace Phosphor::ControlModule
