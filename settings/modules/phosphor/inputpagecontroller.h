// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorControl/PageController.h>

#include <QJsonArray>
#include <QPointer>
#include <QString>
#include <QVariantList>
#include <QVariantMap>

namespace Phosphor::ControlModule {

class PhosphorConfigStore;
class PhosphorIpcBridge;

/**
 * Controller for the Input page (`phosphor:input`), editing the `input`
 * section of Phosphor's config.json (window focus, keyboard, mouse,
 * touchpad, trackpoint, tablet, touch, and per-device overrides).
 */
class InputPageController final : public PhosphorControl::PageController
{
    Q_OBJECT
    // Window focus & pointer
    Q_PROPERTY(QString focusPolicy READ focusPolicy WRITE setFocusPolicy NOTIFY valuesChanged)
    Q_PROPERTY(bool raiseOnClick READ raiseOnClick WRITE setRaiseOnClick NOTIFY valuesChanged)
    Q_PROPERTY(bool raiseOnFocus READ raiseOnFocus WRITE setRaiseOnFocus NOTIFY valuesChanged)
    Q_PROPERTY(bool warpMouseToFocus READ warpMouseToFocus WRITE setWarpMouseToFocus NOTIFY valuesChanged)
    Q_PROPERTY(int focusFollowsMouseDelayMs READ focusFollowsMouseDelayMs WRITE setFocusFollowsMouseDelayMs NOTIFY
                   valuesChanged)
    Q_PROPERTY(double focusFollowsMouseMaxScrollAmount READ focusFollowsMouseMaxScrollAmount WRITE
                   setFocusFollowsMouseMaxScrollAmount NOTIFY valuesChanged)
    Q_PROPERTY(bool middleClickPaste READ middleClickPaste WRITE setMiddleClickPaste NOTIFY valuesChanged)
    Q_PROPERTY(QString focusStealingPrevention READ focusStealingPrevention WRITE setFocusStealingPrevention NOTIFY
                   valuesChanged)

    // Keyboard
    Q_PROPERTY(QString xkbRules READ xkbRules WRITE setXkbRules NOTIFY valuesChanged)
    Q_PROPERTY(QString xkbModel READ xkbModel WRITE setXkbModel NOTIFY valuesChanged)
    Q_PROPERTY(QString xkbLayout READ xkbLayout WRITE setXkbLayout NOTIFY valuesChanged)
    Q_PROPERTY(QString xkbVariant READ xkbVariant WRITE setXkbVariant NOTIFY valuesChanged)
    Q_PROPERTY(QString xkbOptions READ xkbOptions WRITE setXkbOptions NOTIFY valuesChanged)
    Q_PROPERTY(int repeatRate READ repeatRate WRITE setRepeatRate NOTIFY valuesChanged)
    Q_PROPERTY(int repeatDelayMs READ repeatDelayMs WRITE setRepeatDelayMs NOTIFY valuesChanged)
    Q_PROPERTY(bool numlockOnStartup READ numlockOnStartup WRITE setNumlockOnStartup NOTIFY valuesChanged)
    Q_PROPERTY(
        QString layoutToggleShortcut READ layoutToggleShortcut WRITE setLayoutToggleShortcut NOTIFY valuesChanged)
    Q_PROPERTY(QVariantList layoutToggleOptions READ layoutToggleOptions NOTIFY layoutToggleOptionsChanged)
    Q_PROPERTY(QString composeKey READ composeKey WRITE setComposeKey NOTIFY valuesChanged)
    Q_PROPERTY(QVariantList composeKeyOptions READ composeKeyOptions NOTIFY composeKeyOptionsChanged)
    Q_PROPERTY(bool perWindowLayout READ perWindowLayout WRITE setPerWindowLayout NOTIFY valuesChanged)

    // Mouse
    Q_PROPERTY(double mouseAccelSpeed READ mouseAccelSpeed WRITE setMouseAccelSpeed NOTIFY valuesChanged)
    Q_PROPERTY(QString mouseAccelProfile READ mouseAccelProfile WRITE setMouseAccelProfile NOTIFY valuesChanged)
    Q_PROPERTY(bool mouseNaturalScroll READ mouseNaturalScroll WRITE setMouseNaturalScroll NOTIFY valuesChanged)
    Q_PROPERTY(bool mouseLeftHanded READ mouseLeftHanded WRITE setMouseLeftHanded NOTIFY valuesChanged)
    Q_PROPERTY(bool mouseMiddleEmulation READ mouseMiddleEmulation WRITE setMouseMiddleEmulation NOTIFY valuesChanged)
    Q_PROPERTY(double mouseScrollFactor READ mouseScrollFactor WRITE setMouseScrollFactor NOTIFY valuesChanged)
    Q_PROPERTY(QString mouseScrollMethod READ mouseScrollMethod WRITE setMouseScrollMethod NOTIFY valuesChanged)
    Q_PROPERTY(int mouseScrollButton READ mouseScrollButton WRITE setMouseScrollButton NOTIFY valuesChanged)
    Q_PROPERTY(
        bool mouseScrollButtonLock READ mouseScrollButtonLock WRITE setMouseScrollButtonLock NOTIFY valuesChanged)

    // Touchpad
    Q_PROPERTY(bool touchpadTapToClick READ touchpadTapToClick WRITE setTouchpadTapToClick NOTIFY valuesChanged)
    Q_PROPERTY(bool touchpadTapAndDrag READ touchpadTapAndDrag WRITE setTouchpadTapAndDrag NOTIFY valuesChanged)
    Q_PROPERTY(bool touchpadTapDragLock READ touchpadTapDragLock WRITE setTouchpadTapDragLock NOTIFY valuesChanged)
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
    Q_PROPERTY(
        int trackpointScrollButton READ trackpointScrollButton WRITE setTrackpointScrollButton NOTIFY valuesChanged)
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

    // Connected devices & per-device overrides
    Q_PROPERTY(QVariantList connectedDevices READ connectedDevices NOTIFY connectedDevicesChanged)
    Q_PROPERTY(QVariantList deviceOverrides READ deviceOverrides NOTIFY deviceOverridesChanged)

    // Bounds
    Q_PROPERTY(int minRepeatRate READ minRepeatRate CONSTANT)
    Q_PROPERTY(int maxRepeatRate READ maxRepeatRate CONSTANT)
    Q_PROPERTY(int minRepeatDelayMs READ minRepeatDelayMs CONSTANT)
    Q_PROPERTY(int maxRepeatDelayMs READ maxRepeatDelayMs CONSTANT)
    Q_PROPERTY(int minFfmDelayMs READ minFfmDelayMs CONSTANT)
    Q_PROPERTY(int maxFfmDelayMs READ maxFfmDelayMs CONSTANT)
    Q_PROPERTY(int minAccelSpeedPercent READ minAccelSpeedPercent CONSTANT)
    Q_PROPERTY(int maxAccelSpeedPercent READ maxAccelSpeedPercent CONSTANT)
    Q_PROPERTY(int minScrollFactorPercent READ minScrollFactorPercent CONSTANT)
    Q_PROPERTY(int maxScrollFactorPercent READ maxScrollFactorPercent CONSTANT)
    Q_PROPERTY(int minTabletPressureGammaPercent READ minTabletPressureGammaPercent CONSTANT)
    Q_PROPERTY(int maxTabletPressureGammaPercent READ maxTabletPressureGammaPercent CONSTANT)

public:
    InputPageController(const QString& id, PhosphorConfigStore* store, QObject* parent = nullptr);
    InputPageController(const QString& id, PhosphorConfigStore* store, PhosphorIpcBridge* ipc,
                        QObject* parent = nullptr);

    [[nodiscard]] QString focusPolicy() const;
    void setFocusPolicy(const QString& policy);
    [[nodiscard]] bool raiseOnClick() const noexcept;
    void setRaiseOnClick(bool enabled);
    [[nodiscard]] bool raiseOnFocus() const noexcept;
    void setRaiseOnFocus(bool enabled);
    [[nodiscard]] bool warpMouseToFocus() const noexcept;
    void setWarpMouseToFocus(bool enabled);
    [[nodiscard]] int focusFollowsMouseDelayMs() const noexcept;
    void setFocusFollowsMouseDelayMs(int delayMs);
    [[nodiscard]] double focusFollowsMouseMaxScrollAmount() const noexcept;
    void setFocusFollowsMouseMaxScrollAmount(double amount);
    [[nodiscard]] bool middleClickPaste() const noexcept;
    void setMiddleClickPaste(bool enabled);
    [[nodiscard]] QString focusStealingPrevention() const;
    void setFocusStealingPrevention(const QString& level);

    [[nodiscard]] QString xkbRules() const;
    void setXkbRules(const QString& rules);
    [[nodiscard]] QString xkbModel() const;
    void setXkbModel(const QString& model);
    [[nodiscard]] QString xkbLayout() const;
    void setXkbLayout(const QString& layout);
    [[nodiscard]] QString xkbVariant() const;
    void setXkbVariant(const QString& variant);
    [[nodiscard]] QString xkbOptions() const;
    void setXkbOptions(const QString& options);
    [[nodiscard]] int repeatRate() const noexcept;
    void setRepeatRate(int rate);
    [[nodiscard]] int repeatDelayMs() const noexcept;
    void setRepeatDelayMs(int delayMs);
    [[nodiscard]] bool numlockOnStartup() const noexcept;
    void setNumlockOnStartup(bool enabled);
    [[nodiscard]] QString layoutToggleShortcut() const;
    void setLayoutToggleShortcut(const QString& shortcut);
    [[nodiscard]] QVariantList layoutToggleOptions() const;
    [[nodiscard]] QString composeKey() const;
    void setComposeKey(const QString& key);
    [[nodiscard]] QVariantList composeKeyOptions() const;
    [[nodiscard]] bool perWindowLayout() const noexcept;
    void setPerWindowLayout(bool enabled);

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
    [[nodiscard]] bool mouseScrollButtonLock() const noexcept;
    void setMouseScrollButtonLock(bool enabled);

    [[nodiscard]] bool touchpadTapToClick() const noexcept;
    void setTouchpadTapToClick(bool enabled);
    [[nodiscard]] bool touchpadTapAndDrag() const noexcept;
    void setTouchpadTapAndDrag(bool enabled);
    [[nodiscard]] bool touchpadTapDragLock() const noexcept;
    void setTouchpadTapDragLock(bool enabled);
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

    [[nodiscard]] QVariantList connectedDevices() const;
    [[nodiscard]] QVariantList deviceOverrides() const;

    Q_INVOKABLE void refreshDevices();
    Q_INVOKABLE void addDeviceOverride(const QString& matchName);
    Q_INVOKABLE void updateDeviceOverride(int index, const QVariantMap& fields);
    Q_INVOKABLE void removeDeviceOverride(int index);

    [[nodiscard]] int minRepeatRate() const noexcept;
    [[nodiscard]] int maxRepeatRate() const noexcept;
    [[nodiscard]] int minRepeatDelayMs() const noexcept;
    [[nodiscard]] int maxRepeatDelayMs() const noexcept;
    [[nodiscard]] int minFfmDelayMs() const noexcept;
    [[nodiscard]] int maxFfmDelayMs() const noexcept;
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
    void connectedDevicesChanged();
    void deviceOverridesChanged();
    void layoutToggleOptionsChanged();
    void composeKeyOptionsChanged();

private:
    struct InputState
    {
        QString focusPolicy = QStringLiteral("click");
        bool raiseOnClick = true;
        bool raiseOnFocus = false;
        bool warpMouseToFocus = false;
        int focusFollowsMouseDelayMs = 0;
        double focusFollowsMouseMaxScrollAmount = 0.0;
        bool middleClickPaste = true;
        QString focusStealingPrevention = QStringLiteral("low");

        QString xkbRules;
        QString xkbModel;
        QString xkbLayout = QStringLiteral("us");
        QString xkbVariant;
        QString xkbOptions;
        int repeatRate = 25;
        int repeatDelayMs = 600;
        bool numlockOnStartup = false;
        QString layoutToggleShortcut;
        QString composeKey;
        bool perWindowLayout = false;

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

        [[nodiscard]] bool mouseEqual(const InputState& other) const noexcept;
        [[nodiscard]] bool touchpadEqual(const InputState& other) const noexcept;
        [[nodiscard]] bool trackpointEqual(const InputState& other) const noexcept;
        [[nodiscard]] bool tabletEqual(const InputState& other) const noexcept;
        [[nodiscard]] bool touchEqual(const InputState& other) const noexcept;
        [[nodiscard]] bool operator==(const InputState& other) const noexcept;
    };

    void initController();
    [[nodiscard]] bool loadFromStore(InputState& outState, QString& errorOut) const;
    [[nodiscard]] static QString normalizeFocusPolicy(const QString& policy);
    [[nodiscard]] static QString normalizeFocusStealingPrevention(const QString& level);
    [[nodiscard]] static QString normalizeAccelProfile(const QString& profile);
    [[nodiscard]] static QString normalizeScrollMethod(const QString& method, const QString& fallback);
    [[nodiscard]] static QString normalizeClickMethod(const QString& method);
    [[nodiscard]] static QString normalizeTapButtonMap(const QString& map);
    [[nodiscard]] static QString normalizeSendEventsMode(const QString& mode);
    void setStaged(const InputState& next);
    void updateDirty();

    QPointer<PhosphorConfigStore> m_store;
    QPointer<PhosphorIpcBridge> m_ipc;
    InputState m_saved;
    InputState m_staged;
    QVariantList m_connectedDevices;
    quint64 m_devicesRefreshGen = 0;
    bool m_dirty = false;
};

} // namespace Phosphor::ControlModule
