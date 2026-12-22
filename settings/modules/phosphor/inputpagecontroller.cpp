// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "inputpagecontroller.h"

#include "phosphorconfigstore.h"
#include "phosphoripcbridge.h"

#include <QCoreApplication>
#include <QJsonObject>
#include <QJsonValue>

#include <algorithm>
#include <cmath>
#include <limits>

namespace Phosphor::ControlModule {

namespace {
constexpr int kMinRepeatRate = 0;
constexpr int kMaxRepeatRate = 200;
constexpr int kMinRepeatDelayMs = 100;
constexpr int kMaxRepeatDelayMs = 5000;
constexpr int kMinFfmDelayMs = 0;
constexpr int kMaxFfmDelayMs = 2000;
constexpr double kMaxFfmScrollAmount = 1000.0;
constexpr double kMinAccelSpeed = -1.0;
constexpr double kMaxAccelSpeed = 1.0;
constexpr double kMinScrollFactor = 0.1;
constexpr double kMaxScrollFactor = 10.0;
constexpr double kMinTabletPressureGamma = 0.25;
constexpr double kMaxTabletPressureGamma = 4.0;
constexpr int kMaxScrollButton = 767;
constexpr double kFloatEps = 1e-4;

[[nodiscard]] bool approxEqual(double a, double b) noexcept
{
    return std::abs(a - b) < kFloatEps;
}

[[nodiscard]] double clampFinite(double value, double lo, double hi, double fallback)
{
    return std::isfinite(value) ? std::clamp(value, lo, hi) : fallback;
}

[[nodiscard]] int parseClampedInt(const QJsonValue& val, int minVal, int maxVal, int fallback)
{
    if (!val.isDouble()) {
        return fallback;
    }
    const double d = val.toDouble(std::numeric_limits<double>::quiet_NaN());
    if (!std::isfinite(d)) {
        return fallback;
    }
    return static_cast<int>(std::lround(std::clamp(d, static_cast<double>(minVal), static_cast<double>(maxVal))));
}

[[nodiscard]] int normalizeRotation(int degrees)
{
    if (degrees == 90 || degrees == 180 || degrees == 270) {
        return degrees;
    }
    return 0;
}

[[nodiscard]] bool hasValidOverrideMatcher(const QJsonObject& obj)
{
    if (obj.value(QLatin1String("matchName")).isString()
        && !obj.value(QLatin1String("matchName")).toString().trimmed().isEmpty()) {
        return true;
    }
    if (obj.value(QLatin1String("vendorId")).isDouble()) {
        const double v = obj.value(QLatin1String("vendorId")).toDouble(-1.0);
        if (std::isfinite(v) && std::trunc(v) == v && v >= 0.0 && v <= 65535.0) {
            return true;
        }
    }
    if (obj.value(QLatin1String("productId")).isDouble()) {
        const double v = obj.value(QLatin1String("productId")).toDouble(-1.0);
        if (std::isfinite(v) && std::trunc(v) == v && v >= 0.0 && v <= 65535.0) {
            return true;
        }
    }
    return false;
}

void writeOptionalString(QJsonObject& obj, QLatin1String key, const QString& value)
{
    if (value.isEmpty()) {
        obj.remove(key);
    } else {
        obj.insert(key, value);
    }
}
} // namespace

bool InputPageController::InputState::mouseEqual(const InputState& other) const noexcept
{
    return approxEqual(mouseAccelSpeed, other.mouseAccelSpeed) && mouseAccelProfile == other.mouseAccelProfile
        && mouseNaturalScroll == other.mouseNaturalScroll && mouseLeftHanded == other.mouseLeftHanded
        && mouseMiddleEmulation == other.mouseMiddleEmulation && approxEqual(mouseScrollFactor, other.mouseScrollFactor)
        && mouseScrollMethod == other.mouseScrollMethod && mouseScrollButton == other.mouseScrollButton
        && mouseScrollButtonLock == other.mouseScrollButtonLock;
}

bool InputPageController::InputState::touchpadEqual(const InputState& other) const noexcept
{
    return touchpadTapToClick == other.touchpadTapToClick && touchpadTapAndDrag == other.touchpadTapAndDrag
        && touchpadTapDragLock == other.touchpadTapDragLock && touchpadTapButtonMap == other.touchpadTapButtonMap
        && touchpadNaturalScroll == other.touchpadNaturalScroll
        && touchpadDisableWhileTyping == other.touchpadDisableWhileTyping
        && touchpadLeftHanded == other.touchpadLeftHanded && touchpadMiddleEmulation == other.touchpadMiddleEmulation
        && touchpadScrollMethod == other.touchpadScrollMethod && touchpadClickMethod == other.touchpadClickMethod
        && touchpadAccelProfile == other.touchpadAccelProfile
        && approxEqual(touchpadAccelSpeed, other.touchpadAccelSpeed)
        && approxEqual(touchpadScrollFactor, other.touchpadScrollFactor)
        && touchpadSendEventsMode == other.touchpadSendEventsMode;
}

bool InputPageController::InputState::trackpointEqual(const InputState& other) const noexcept
{
    return approxEqual(trackpointAccelSpeed, other.trackpointAccelSpeed)
        && trackpointAccelProfile == other.trackpointAccelProfile
        && trackpointNaturalScroll == other.trackpointNaturalScroll
        && approxEqual(trackpointScrollFactor, other.trackpointScrollFactor)
        && trackpointScrollButton == other.trackpointScrollButton
        && trackpointScrollButtonLock == other.trackpointScrollButtonLock;
}

bool InputPageController::InputState::tabletEqual(const InputState& other) const noexcept
{
    return tabletOutputName == other.tabletOutputName && tabletLeftHanded == other.tabletLeftHanded
        && tabletRotationDegrees == other.tabletRotationDegrees && tabletRelativeMode == other.tabletRelativeMode
        && approxEqual(tabletRegionX, other.tabletRegionX) && approxEqual(tabletRegionY, other.tabletRegionY)
        && approxEqual(tabletRegionW, other.tabletRegionW) && approxEqual(tabletRegionH, other.tabletRegionH)
        && approxEqual(tabletPressureMin, other.tabletPressureMin)
        && approxEqual(tabletPressureMax, other.tabletPressureMax)
        && approxEqual(tabletPressureGamma, other.tabletPressureGamma);
}

bool InputPageController::InputState::touchEqual(const InputState& other) const noexcept
{
    return touchOutputName == other.touchOutputName;
}

bool InputPageController::InputState::operator==(const InputState& other) const noexcept
{
    return focusPolicy == other.focusPolicy && raiseOnClick == other.raiseOnClick && raiseOnFocus == other.raiseOnFocus
        && warpMouseToFocus == other.warpMouseToFocus && focusFollowsMouseDelayMs == other.focusFollowsMouseDelayMs
        && approxEqual(focusFollowsMouseMaxScrollAmount, other.focusFollowsMouseMaxScrollAmount)
        && middleClickPaste == other.middleClickPaste && focusStealingPrevention == other.focusStealingPrevention
        && xkbRules == other.xkbRules && xkbModel == other.xkbModel && xkbLayout == other.xkbLayout
        && xkbVariant == other.xkbVariant && xkbOptions == other.xkbOptions && repeatRate == other.repeatRate
        && repeatDelayMs == other.repeatDelayMs && numlockOnStartup == other.numlockOnStartup
        && layoutToggleShortcut == other.layoutToggleShortcut && composeKey == other.composeKey
        && perWindowLayout == other.perWindowLayout && mouseEqual(other) && touchpadEqual(other)
        && trackpointEqual(other) && tabletEqual(other) && touchEqual(other)
        && deviceOverrides == other.deviceOverrides;
}

InputPageController::InputPageController(const QString& id, PhosphorConfigStore* store, QObject* parent)
    : PageController(id, parent)
    , m_store(store)
{
    initController();
}

InputPageController::InputPageController(const QString& id, PhosphorConfigStore* store, PhosphorIpcBridge* ipc,
                                         QObject* parent)
    : PageController(id, parent)
    , m_store(store)
    , m_ipc(ipc)
{
    initController();
}

void InputPageController::initController()
{
    QString err;
    InputState initial;
    if (loadFromStore(initial, err)) {
        m_saved = initial;
    }
    m_staged = m_saved;

    if (m_ipc) {
        connect(m_ipc, &PhosphorIpcBridge::connectedChanged, this, [this]() {
            if (m_ipc && m_ipc->isConnected()) {
                refreshDevices();
            } else {
                ++m_devicesRefreshGen;
                if (!m_connectedDevices.isEmpty()) {
                    m_connectedDevices.clear();
                    Q_EMIT connectedDevicesChanged();
                }
            }
        });
        if (m_ipc->isConnected()) {
            refreshDevices();
        }
    }
}

QString InputPageController::focusPolicy() const
{
    return m_staged.focusPolicy;
}

void InputPageController::setFocusPolicy(const QString& policy)
{
    InputState next = m_staged;
    next.focusPolicy = normalizeFocusPolicy(policy);
    setStaged(next);
}

bool InputPageController::raiseOnClick() const noexcept
{
    return m_staged.raiseOnClick;
}

void InputPageController::setRaiseOnClick(bool enabled)
{
    InputState next = m_staged;
    next.raiseOnClick = enabled;
    setStaged(next);
}

bool InputPageController::raiseOnFocus() const noexcept
{
    return m_staged.raiseOnFocus;
}

void InputPageController::setRaiseOnFocus(bool enabled)
{
    InputState next = m_staged;
    next.raiseOnFocus = enabled;
    setStaged(next);
}

bool InputPageController::warpMouseToFocus() const noexcept
{
    return m_staged.warpMouseToFocus;
}

void InputPageController::setWarpMouseToFocus(bool enabled)
{
    InputState next = m_staged;
    next.warpMouseToFocus = enabled;
    setStaged(next);
}

int InputPageController::focusFollowsMouseDelayMs() const noexcept
{
    return m_staged.focusFollowsMouseDelayMs;
}

void InputPageController::setFocusFollowsMouseDelayMs(int delayMs)
{
    InputState next = m_staged;
    next.focusFollowsMouseDelayMs = std::clamp(delayMs, kMinFfmDelayMs, kMaxFfmDelayMs);
    setStaged(next);
}

double InputPageController::focusFollowsMouseMaxScrollAmount() const noexcept
{
    return m_staged.focusFollowsMouseMaxScrollAmount;
}

void InputPageController::setFocusFollowsMouseMaxScrollAmount(double amount)
{
    InputState next = m_staged;
    next.focusFollowsMouseMaxScrollAmount = clampFinite(amount, 0.0, kMaxFfmScrollAmount, 0.0);
    setStaged(next);
}

bool InputPageController::middleClickPaste() const noexcept
{
    return m_staged.middleClickPaste;
}

void InputPageController::setMiddleClickPaste(bool enabled)
{
    InputState next = m_staged;
    next.middleClickPaste = enabled;
    setStaged(next);
}

QString InputPageController::focusStealingPrevention() const
{
    return m_staged.focusStealingPrevention;
}

void InputPageController::setFocusStealingPrevention(const QString& level)
{
    InputState next = m_staged;
    next.focusStealingPrevention = normalizeFocusStealingPrevention(level);
    setStaged(next);
}

QString InputPageController::xkbRules() const
{
    return m_staged.xkbRules;
}

void InputPageController::setXkbRules(const QString& rules)
{
    InputState next = m_staged;
    next.xkbRules = rules.trimmed();
    setStaged(next);
}

QString InputPageController::xkbModel() const
{
    return m_staged.xkbModel;
}

void InputPageController::setXkbModel(const QString& model)
{
    InputState next = m_staged;
    next.xkbModel = model.trimmed();
    setStaged(next);
}

QString InputPageController::xkbLayout() const
{
    return m_staged.xkbLayout;
}

void InputPageController::setXkbLayout(const QString& layout)
{
    InputState next = m_staged;
    next.xkbLayout = layout.trimmed();
    setStaged(next);
}

QString InputPageController::xkbVariant() const
{
    return m_staged.xkbVariant;
}

void InputPageController::setXkbVariant(const QString& variant)
{
    InputState next = m_staged;
    next.xkbVariant = variant.trimmed();
    setStaged(next);
}

QString InputPageController::xkbOptions() const
{
    return m_staged.xkbOptions;
}

void InputPageController::setXkbOptions(const QString& options)
{
    InputState next = m_staged;
    next.xkbOptions = options.trimmed();
    setStaged(next);
}

int InputPageController::repeatRate() const noexcept
{
    return m_staged.repeatRate;
}

void InputPageController::setRepeatRate(int rate)
{
    InputState next = m_staged;
    next.repeatRate = std::clamp(rate, kMinRepeatRate, kMaxRepeatRate);
    setStaged(next);
}

int InputPageController::repeatDelayMs() const noexcept
{
    return m_staged.repeatDelayMs;
}

void InputPageController::setRepeatDelayMs(int delayMs)
{
    InputState next = m_staged;
    next.repeatDelayMs = std::clamp(delayMs, kMinRepeatDelayMs, kMaxRepeatDelayMs);
    setStaged(next);
}

bool InputPageController::numlockOnStartup() const noexcept
{
    return m_staged.numlockOnStartup;
}

void InputPageController::setNumlockOnStartup(bool enabled)
{
    InputState next = m_staged;
    next.numlockOnStartup = enabled;
    setStaged(next);
}

QString InputPageController::layoutToggleShortcut() const
{
    return m_staged.layoutToggleShortcut;
}

void InputPageController::setLayoutToggleShortcut(const QString& shortcut)
{
    InputState next = m_staged;
    next.layoutToggleShortcut = shortcut.trimmed();
    setStaged(next);
}

QVariantList InputPageController::layoutToggleOptions() const
{
    QVariantList items = {
        QVariantMap{{QStringLiteral("text"), QCoreApplication::translate("phosphor", "None")},
                    {QStringLiteral("value"), QString()}},
        QVariantMap{{QStringLiteral("text"), QCoreApplication::translate("phosphor", "Alt + Shift")},
                    {QStringLiteral("value"), QStringLiteral("grp:alt_shift_toggle")}},
        QVariantMap{{QStringLiteral("text"), QCoreApplication::translate("phosphor", "Ctrl + Shift")},
                    {QStringLiteral("value"), QStringLiteral("grp:ctrl_shift_toggle")}},
        QVariantMap{{QStringLiteral("text"), QCoreApplication::translate("phosphor", "Super + Space")},
                    {QStringLiteral("value"), QStringLiteral("grp:win_space_toggle")}},
        QVariantMap{{QStringLiteral("text"), QCoreApplication::translate("phosphor", "Caps Lock")},
                    {QStringLiteral("value"), QStringLiteral("grp:caps_toggle")}},
    };
    if (!m_staged.layoutToggleShortcut.isEmpty()) {
        bool found = false;
        for (const QVariant& item : items) {
            if (item.toMap().value(QLatin1String("value")).toString() == m_staged.layoutToggleShortcut) {
                found = true;
                break;
            }
        }
        if (!found) {
            items.append(QVariantMap{{QStringLiteral("text"), m_staged.layoutToggleShortcut},
                                     {QStringLiteral("value"), m_staged.layoutToggleShortcut}});
        }
    }
    return items;
}

QString InputPageController::composeKey() const
{
    return m_staged.composeKey;
}

void InputPageController::setComposeKey(const QString& key)
{
    InputState next = m_staged;
    next.composeKey = key.trimmed();
    setStaged(next);
}

QVariantList InputPageController::composeKeyOptions() const
{
    QVariantList items = {
        QVariantMap{{QStringLiteral("text"), QCoreApplication::translate("phosphor", "None")},
                    {QStringLiteral("value"), QString()}},
        QVariantMap{{QStringLiteral("text"), QCoreApplication::translate("phosphor", "Right Alt")},
                    {QStringLiteral("value"), QStringLiteral("compose:ralt")}},
        QVariantMap{{QStringLiteral("text"), QCoreApplication::translate("phosphor", "Right Super")},
                    {QStringLiteral("value"), QStringLiteral("compose:rwin")}},
        QVariantMap{{QStringLiteral("text"), QCoreApplication::translate("phosphor", "Menu")},
                    {QStringLiteral("value"), QStringLiteral("compose:menu")}},
        QVariantMap{{QStringLiteral("text"), QCoreApplication::translate("phosphor", "Right Ctrl")},
                    {QStringLiteral("value"), QStringLiteral("compose:rctrl")}},
        QVariantMap{{QStringLiteral("text"), QCoreApplication::translate("phosphor", "Caps Lock")},
                    {QStringLiteral("value"), QStringLiteral("compose:caps")}},
    };
    if (!m_staged.composeKey.isEmpty()) {
        bool found = false;
        for (const QVariant& item : items) {
            if (item.toMap().value(QLatin1String("value")).toString() == m_staged.composeKey) {
                found = true;
                break;
            }
        }
        if (!found) {
            items.append(QVariantMap{{QStringLiteral("text"), m_staged.composeKey},
                                     {QStringLiteral("value"), m_staged.composeKey}});
        }
    }
    return items;
}

bool InputPageController::perWindowLayout() const noexcept
{
    return m_staged.perWindowLayout;
}

void InputPageController::setPerWindowLayout(bool enabled)
{
    InputState next = m_staged;
    next.perWindowLayout = enabled;
    setStaged(next);
}

double InputPageController::mouseAccelSpeed() const noexcept
{
    return m_staged.mouseAccelSpeed;
}

void InputPageController::setMouseAccelSpeed(double speed)
{
    InputState next = m_staged;
    next.mouseAccelSpeed = clampFinite(speed, kMinAccelSpeed, kMaxAccelSpeed, 0.0);
    setStaged(next);
}

QString InputPageController::mouseAccelProfile() const
{
    return m_staged.mouseAccelProfile;
}

void InputPageController::setMouseAccelProfile(const QString& profile)
{
    InputState next = m_staged;
    next.mouseAccelProfile = normalizeAccelProfile(profile);
    setStaged(next);
}

bool InputPageController::mouseNaturalScroll() const noexcept
{
    return m_staged.mouseNaturalScroll;
}

void InputPageController::setMouseNaturalScroll(bool enabled)
{
    InputState next = m_staged;
    next.mouseNaturalScroll = enabled;
    setStaged(next);
}

bool InputPageController::mouseLeftHanded() const noexcept
{
    return m_staged.mouseLeftHanded;
}

void InputPageController::setMouseLeftHanded(bool enabled)
{
    InputState next = m_staged;
    next.mouseLeftHanded = enabled;
    setStaged(next);
}

bool InputPageController::mouseMiddleEmulation() const noexcept
{
    return m_staged.mouseMiddleEmulation;
}

void InputPageController::setMouseMiddleEmulation(bool enabled)
{
    InputState next = m_staged;
    next.mouseMiddleEmulation = enabled;
    setStaged(next);
}

double InputPageController::mouseScrollFactor() const noexcept
{
    return m_staged.mouseScrollFactor;
}

void InputPageController::setMouseScrollFactor(double factor)
{
    InputState next = m_staged;
    next.mouseScrollFactor = clampFinite(factor, kMinScrollFactor, kMaxScrollFactor, 1.0);
    setStaged(next);
}

QString InputPageController::mouseScrollMethod() const
{
    return m_staged.mouseScrollMethod;
}

void InputPageController::setMouseScrollMethod(const QString& method)
{
    InputState next = m_staged;
    next.mouseScrollMethod = normalizeScrollMethod(method, QStringLiteral("none"));
    setStaged(next);
}

int InputPageController::mouseScrollButton() const noexcept
{
    return m_staged.mouseScrollButton;
}

void InputPageController::setMouseScrollButton(int button)
{
    InputState next = m_staged;
    next.mouseScrollButton = std::clamp(button, 0, kMaxScrollButton);
    setStaged(next);
}

bool InputPageController::mouseScrollButtonLock() const noexcept
{
    return m_staged.mouseScrollButtonLock;
}

void InputPageController::setMouseScrollButtonLock(bool enabled)
{
    InputState next = m_staged;
    next.mouseScrollButtonLock = enabled;
    setStaged(next);
}

bool InputPageController::touchpadTapToClick() const noexcept
{
    return m_staged.touchpadTapToClick;
}

void InputPageController::setTouchpadTapToClick(bool enabled)
{
    InputState next = m_staged;
    next.touchpadTapToClick = enabled;
    setStaged(next);
}

bool InputPageController::touchpadTapAndDrag() const noexcept
{
    return m_staged.touchpadTapAndDrag;
}

void InputPageController::setTouchpadTapAndDrag(bool enabled)
{
    InputState next = m_staged;
    next.touchpadTapAndDrag = enabled;
    setStaged(next);
}

bool InputPageController::touchpadTapDragLock() const noexcept
{
    return m_staged.touchpadTapDragLock;
}

void InputPageController::setTouchpadTapDragLock(bool enabled)
{
    InputState next = m_staged;
    next.touchpadTapDragLock = enabled;
    setStaged(next);
}

QString InputPageController::touchpadTapButtonMap() const
{
    return m_staged.touchpadTapButtonMap;
}

void InputPageController::setTouchpadTapButtonMap(const QString& map)
{
    InputState next = m_staged;
    next.touchpadTapButtonMap = normalizeTapButtonMap(map);
    setStaged(next);
}

bool InputPageController::touchpadNaturalScroll() const noexcept
{
    return m_staged.touchpadNaturalScroll;
}

void InputPageController::setTouchpadNaturalScroll(bool enabled)
{
    InputState next = m_staged;
    next.touchpadNaturalScroll = enabled;
    setStaged(next);
}

bool InputPageController::touchpadDisableWhileTyping() const noexcept
{
    return m_staged.touchpadDisableWhileTyping;
}

void InputPageController::setTouchpadDisableWhileTyping(bool enabled)
{
    InputState next = m_staged;
    next.touchpadDisableWhileTyping = enabled;
    setStaged(next);
}

bool InputPageController::touchpadLeftHanded() const noexcept
{
    return m_staged.touchpadLeftHanded;
}

void InputPageController::setTouchpadLeftHanded(bool enabled)
{
    InputState next = m_staged;
    next.touchpadLeftHanded = enabled;
    setStaged(next);
}

bool InputPageController::touchpadMiddleEmulation() const noexcept
{
    return m_staged.touchpadMiddleEmulation;
}

void InputPageController::setTouchpadMiddleEmulation(bool enabled)
{
    InputState next = m_staged;
    next.touchpadMiddleEmulation = enabled;
    setStaged(next);
}

QString InputPageController::touchpadScrollMethod() const
{
    return m_staged.touchpadScrollMethod;
}

void InputPageController::setTouchpadScrollMethod(const QString& method)
{
    InputState next = m_staged;
    next.touchpadScrollMethod = normalizeScrollMethod(method, QStringLiteral("two-finger"));
    setStaged(next);
}

QString InputPageController::touchpadClickMethod() const
{
    return m_staged.touchpadClickMethod;
}

void InputPageController::setTouchpadClickMethod(const QString& method)
{
    InputState next = m_staged;
    next.touchpadClickMethod = normalizeClickMethod(method);
    setStaged(next);
}

QString InputPageController::touchpadAccelProfile() const
{
    return m_staged.touchpadAccelProfile;
}

void InputPageController::setTouchpadAccelProfile(const QString& profile)
{
    InputState next = m_staged;
    next.touchpadAccelProfile = normalizeAccelProfile(profile);
    setStaged(next);
}

double InputPageController::touchpadAccelSpeed() const noexcept
{
    return m_staged.touchpadAccelSpeed;
}

void InputPageController::setTouchpadAccelSpeed(double speed)
{
    InputState next = m_staged;
    next.touchpadAccelSpeed = clampFinite(speed, kMinAccelSpeed, kMaxAccelSpeed, 0.0);
    setStaged(next);
}

double InputPageController::touchpadScrollFactor() const noexcept
{
    return m_staged.touchpadScrollFactor;
}

void InputPageController::setTouchpadScrollFactor(double factor)
{
    InputState next = m_staged;
    next.touchpadScrollFactor = clampFinite(factor, kMinScrollFactor, kMaxScrollFactor, 1.0);
    setStaged(next);
}

QString InputPageController::touchpadSendEventsMode() const
{
    return m_staged.touchpadSendEventsMode;
}

void InputPageController::setTouchpadSendEventsMode(const QString& mode)
{
    InputState next = m_staged;
    next.touchpadSendEventsMode = normalizeSendEventsMode(mode);
    setStaged(next);
}

double InputPageController::trackpointAccelSpeed() const noexcept
{
    return m_staged.trackpointAccelSpeed;
}

void InputPageController::setTrackpointAccelSpeed(double speed)
{
    InputState next = m_staged;
    next.trackpointAccelSpeed = clampFinite(speed, kMinAccelSpeed, kMaxAccelSpeed, 0.0);
    setStaged(next);
}

QString InputPageController::trackpointAccelProfile() const
{
    return m_staged.trackpointAccelProfile;
}

void InputPageController::setTrackpointAccelProfile(const QString& profile)
{
    InputState next = m_staged;
    next.trackpointAccelProfile = normalizeAccelProfile(profile);
    setStaged(next);
}

bool InputPageController::trackpointNaturalScroll() const noexcept
{
    return m_staged.trackpointNaturalScroll;
}

void InputPageController::setTrackpointNaturalScroll(bool enabled)
{
    InputState next = m_staged;
    next.trackpointNaturalScroll = enabled;
    setStaged(next);
}

double InputPageController::trackpointScrollFactor() const noexcept
{
    return m_staged.trackpointScrollFactor;
}

void InputPageController::setTrackpointScrollFactor(double factor)
{
    InputState next = m_staged;
    next.trackpointScrollFactor = clampFinite(factor, kMinScrollFactor, kMaxScrollFactor, 1.0);
    setStaged(next);
}

int InputPageController::trackpointScrollButton() const noexcept
{
    return m_staged.trackpointScrollButton;
}

void InputPageController::setTrackpointScrollButton(int button)
{
    InputState next = m_staged;
    next.trackpointScrollButton = std::clamp(button, 0, kMaxScrollButton);
    setStaged(next);
}

bool InputPageController::trackpointScrollButtonLock() const noexcept
{
    return m_staged.trackpointScrollButtonLock;
}

void InputPageController::setTrackpointScrollButtonLock(bool enabled)
{
    InputState next = m_staged;
    next.trackpointScrollButtonLock = enabled;
    setStaged(next);
}

QString InputPageController::tabletOutputName() const
{
    return m_staged.tabletOutputName;
}

void InputPageController::setTabletOutputName(const QString& name)
{
    InputState next = m_staged;
    next.tabletOutputName = name.trimmed();
    setStaged(next);
}

bool InputPageController::tabletLeftHanded() const noexcept
{
    return m_staged.tabletLeftHanded;
}

void InputPageController::setTabletLeftHanded(bool enabled)
{
    InputState next = m_staged;
    next.tabletLeftHanded = enabled;
    setStaged(next);
}

int InputPageController::tabletRotationDegrees() const noexcept
{
    return m_staged.tabletRotationDegrees;
}

void InputPageController::setTabletRotationDegrees(int degrees)
{
    InputState next = m_staged;
    next.tabletRotationDegrees = normalizeRotation(degrees);
    setStaged(next);
}

bool InputPageController::tabletRelativeMode() const noexcept
{
    return m_staged.tabletRelativeMode;
}

void InputPageController::setTabletRelativeMode(bool enabled)
{
    InputState next = m_staged;
    next.tabletRelativeMode = enabled;
    setStaged(next);
}

int InputPageController::tabletAreaX() const noexcept
{
    return static_cast<int>(std::lround(m_staged.tabletRegionX * 100.0));
}

void InputPageController::setTabletAreaX(int percent)
{
    InputState next = m_staged;
    next.tabletRegionX = std::clamp(percent, 0, 90) / 100.0;
    next.tabletRegionW = std::min(next.tabletRegionW, 1.0 - next.tabletRegionX);
    setStaged(next);
}

int InputPageController::tabletAreaY() const noexcept
{
    return static_cast<int>(std::lround(m_staged.tabletRegionY * 100.0));
}

void InputPageController::setTabletAreaY(int percent)
{
    InputState next = m_staged;
    next.tabletRegionY = std::clamp(percent, 0, 90) / 100.0;
    next.tabletRegionH = std::min(next.tabletRegionH, 1.0 - next.tabletRegionY);
    setStaged(next);
}

int InputPageController::tabletAreaWidth() const noexcept
{
    return static_cast<int>(std::lround(m_staged.tabletRegionW * 100.0));
}

void InputPageController::setTabletAreaWidth(int percent)
{
    InputState next = m_staged;
    next.tabletRegionW = std::min(std::clamp(percent, 10, 100) / 100.0, 1.0 - next.tabletRegionX);
    setStaged(next);
}

int InputPageController::tabletAreaHeight() const noexcept
{
    return static_cast<int>(std::lround(m_staged.tabletRegionH * 100.0));
}

void InputPageController::setTabletAreaHeight(int percent)
{
    InputState next = m_staged;
    next.tabletRegionH = std::min(std::clamp(percent, 10, 100) / 100.0, 1.0 - next.tabletRegionY);
    setStaged(next);
}

double InputPageController::tabletPressureMin() const noexcept
{
    return m_staged.tabletPressureMin;
}

void InputPageController::setTabletPressureMin(double value)
{
    InputState next = m_staged;
    next.tabletPressureMin = clampFinite(value, 0.0, 0.95, 0.0);
    if (next.tabletPressureMax < next.tabletPressureMin + 0.05) {
        next.tabletPressureMax = std::min(1.0, next.tabletPressureMin + 0.05);
    }
    setStaged(next);
}

double InputPageController::tabletPressureMax() const noexcept
{
    return m_staged.tabletPressureMax;
}

void InputPageController::setTabletPressureMax(double value)
{
    InputState next = m_staged;
    next.tabletPressureMax = clampFinite(value, next.tabletPressureMin + 0.05, 1.0, 1.0);
    setStaged(next);
}

double InputPageController::tabletPressureGamma() const noexcept
{
    return m_staged.tabletPressureGamma;
}

void InputPageController::setTabletPressureGamma(double value)
{
    InputState next = m_staged;
    next.tabletPressureGamma = clampFinite(value, kMinTabletPressureGamma, kMaxTabletPressureGamma, 1.0);
    setStaged(next);
}

QString InputPageController::touchOutputName() const
{
    return m_staged.touchOutputName;
}

void InputPageController::setTouchOutputName(const QString& name)
{
    InputState next = m_staged;
    next.touchOutputName = name.trimmed();
    setStaged(next);
}

QVariantList InputPageController::connectedDevices() const
{
    return m_connectedDevices;
}

QVariantList InputPageController::deviceOverrides() const
{
    return m_staged.deviceOverrides.toVariantList();
}

void InputPageController::refreshDevices()
{
    const quint64 gen = ++m_devicesRefreshGen;
    if (!m_ipc || !m_ipc->isConnected()) {
        return;
    }
    const QPointer<InputPageController> guard(this);
    m_ipc->call(QStringLiteral("input"), QStringLiteral("devices"), {},
                [guard, gen](const PhosphorIpc::IpcReply& reply) {
                    if (!guard || !guard->m_ipc || !guard->m_ipc->isConnected() || gen != guard->m_devicesRefreshGen
                        || reply.isError() || !reply.result.isArray()) {
                        return;
                    }
                    const QVariantList next = reply.result.toArray().toVariantList();
                    if (guard->m_connectedDevices != next) {
                        guard->m_connectedDevices = next;
                        Q_EMIT guard->connectedDevicesChanged();
                    }
                });
}

void InputPageController::addDeviceOverride(const QString& matchName)
{
    const QString trimmed = matchName.trimmed();
    if (trimmed.isEmpty()) {
        return;
    }
    InputState next = m_staged;
    QJsonObject entry;
    entry.insert(QLatin1String("matchName"), trimmed);
    next.deviceOverrides.append(entry);
    setStaged(next);
}

void InputPageController::updateDeviceOverride(int index, const QVariantMap& fields)
{
    if (index < 0 || index >= m_staged.deviceOverrides.size()) {
        return;
    }
    InputState next = m_staged;
    QJsonObject entry = next.deviceOverrides.at(index).toObject();
    for (auto it = fields.constBegin(); it != fields.constEnd(); ++it) {
        const QString& key = it.key();
        const QVariant& val = it.value();
        if (!val.isValid() || val.isNull()) {
            entry.remove(key);
            continue;
        }
        if (key == QLatin1String("matchName")) {
            const QString trimmed = val.toString().trimmed();
            if (trimmed.isEmpty()) {
                entry.remove(key);
            } else {
                entry.insert(key, trimmed);
            }
        } else if (key == QLatin1String("vendorId") || key == QLatin1String("productId")) {
            bool ok = false;
            const double d = val.toDouble(&ok);
            if (ok && std::isfinite(d) && std::trunc(d) == d && d >= 0.0 && d <= 65535.0) {
                entry.insert(key, static_cast<int>(d));
            }
        } else if (key == QLatin1String("accelSpeed")) {
            bool ok = false;
            const double d = val.toDouble(&ok);
            if (ok && std::isfinite(d)) {
                entry.insert(key, std::clamp(d, kMinAccelSpeed, kMaxAccelSpeed));
            }
        } else if (key == QLatin1String("accelProfile")) {
            entry.insert(key, normalizeAccelProfile(val.toString()));
        } else if (key == QLatin1String("scrollFactor")) {
            bool ok = false;
            const double d = val.toDouble(&ok);
            if (ok && std::isfinite(d)) {
                entry.insert(key, std::clamp(d, kMinScrollFactor, kMaxScrollFactor));
            }
        } else if (key == QLatin1String("scrollMethod")) {
            entry.insert(key, normalizeScrollMethod(val.toString(), QStringLiteral("none")));
        } else if (key == QLatin1String("scrollButton")) {
            bool ok = false;
            const double d = val.toDouble(&ok);
            if (ok && std::isfinite(d)) {
                entry.insert(key,
                             static_cast<int>(std::lround(std::clamp(d, 0.0, static_cast<double>(kMaxScrollButton)))));
            }
        } else if (key == QLatin1String("sendEventsMode")) {
            entry.insert(key, normalizeSendEventsMode(val.toString()));
        } else if (key == QLatin1String("naturalScroll") || key == QLatin1String("leftHanded")
                   || key == QLatin1String("middleEmulation") || key == QLatin1String("scrollButtonLock")
                   || key == QLatin1String("tapToClick") || key == QLatin1String("disableWhileTyping")) {
            entry.insert(key, val.toBool());
        } else if (key == QLatin1String("outputName")) {
            writeOptionalString(entry, QLatin1String("outputName"), val.toString().trimmed());
        }
    }
    if (!hasValidOverrideMatcher(entry)) {
        return;
    }
    next.deviceOverrides.replace(index, entry);
    setStaged(next);
}

void InputPageController::removeDeviceOverride(int index)
{
    if (index < 0 || index >= m_staged.deviceOverrides.size()) {
        return;
    }
    InputState next = m_staged;
    next.deviceOverrides.removeAt(index);
    setStaged(next);
}

int InputPageController::minRepeatRate() const noexcept
{
    return kMinRepeatRate;
}

int InputPageController::maxRepeatRate() const noexcept
{
    return kMaxRepeatRate;
}

int InputPageController::minRepeatDelayMs() const noexcept
{
    return kMinRepeatDelayMs;
}

int InputPageController::maxRepeatDelayMs() const noexcept
{
    return kMaxRepeatDelayMs;
}

int InputPageController::minFfmDelayMs() const noexcept
{
    return kMinFfmDelayMs;
}

int InputPageController::maxFfmDelayMs() const noexcept
{
    return kMaxFfmDelayMs;
}

int InputPageController::minAccelSpeedPercent() const noexcept
{
    return static_cast<int>(std::lround(kMinAccelSpeed * 100.0));
}

int InputPageController::maxAccelSpeedPercent() const noexcept
{
    return static_cast<int>(std::lround(kMaxAccelSpeed * 100.0));
}

int InputPageController::minScrollFactorPercent() const noexcept
{
    return static_cast<int>(std::lround(kMinScrollFactor * 100.0));
}

int InputPageController::maxScrollFactorPercent() const noexcept
{
    return static_cast<int>(std::lround(kMaxScrollFactor * 100.0));
}

int InputPageController::minTabletPressureGammaPercent() const noexcept
{
    return static_cast<int>(std::lround(kMinTabletPressureGamma * 100.0));
}

int InputPageController::maxTabletPressureGammaPercent() const noexcept
{
    return static_cast<int>(std::lround(kMaxTabletPressureGamma * 100.0));
}

bool InputPageController::isDirty() const
{
    return m_dirty;
}

bool InputPageController::supportsReset() const
{
    return true;
}

void InputPageController::apply()
{
    if (!m_dirty) {
        Q_EMIT applyResult(true, QString());
        return;
    }
    if (!m_store) {
        Q_EMIT applyResult(false, QCoreApplication::translate("phosphor", "Configuration store is unavailable."));
        return;
    }

    QJsonObject obj;
    QString err;
    if (!m_store->readSectionObject(QStringLiteral("input"), obj, err)) {
        Q_EMIT applyResult(false, err);
        return;
    }
    obj.insert(QLatin1String("focusPolicy"), m_staged.focusPolicy);
    obj.insert(QLatin1String("raiseOnClick"), m_staged.raiseOnClick);
    obj.insert(QLatin1String("raiseOnFocus"), m_staged.raiseOnFocus);
    obj.insert(QLatin1String("warpMouseToFocus"), m_staged.warpMouseToFocus);
    obj.insert(QLatin1String("focusFollowsMouseDelayMs"), m_staged.focusFollowsMouseDelayMs);
    if (obj.contains(QLatin1String("focusFollowsMouseMaxScrollAmount"))
        || !approxEqual(m_staged.focusFollowsMouseMaxScrollAmount, m_saved.focusFollowsMouseMaxScrollAmount)) {
        obj.insert(QLatin1String("focusFollowsMouseMaxScrollAmount"), m_staged.focusFollowsMouseMaxScrollAmount);
    }
    obj.insert(QLatin1String("middleClickPaste"), m_staged.middleClickPaste);
    obj.insert(QLatin1String("focusStealingPrevention"), m_staged.focusStealingPrevention);

    writeOptionalString(obj, QLatin1String("xkbRules"), m_staged.xkbRules);
    writeOptionalString(obj, QLatin1String("xkbModel"), m_staged.xkbModel);
    obj.insert(QLatin1String("xkbLayout"), m_staged.xkbLayout);
    writeOptionalString(obj, QLatin1String("xkbVariant"), m_staged.xkbVariant);
    writeOptionalString(obj, QLatin1String("xkbOptions"), m_staged.xkbOptions);
    obj.insert(QLatin1String("repeatRate"), m_staged.repeatRate);
    obj.insert(QLatin1String("repeatDelayMs"), m_staged.repeatDelayMs);
    obj.insert(QLatin1String("numlockOnStartup"), m_staged.numlockOnStartup);
    writeOptionalString(obj, QLatin1String("layoutToggleShortcut"), m_staged.layoutToggleShortcut);
    writeOptionalString(obj, QLatin1String("composeKey"), m_staged.composeKey);
    obj.insert(QLatin1String("perWindowLayout"), m_staged.perWindowLayout);

    // Sparse persistence for device sub-sections: only create/update sub-objects that
    // already exist on disk or were modified in this edit.
    if (obj.contains(QLatin1String("mouse")) || !m_staged.mouseEqual(m_saved)) {
        QJsonObject mo = obj.value(QLatin1String("mouse")).toObject();
        mo.insert(QLatin1String("accelSpeed"), m_staged.mouseAccelSpeed);
        mo.insert(QLatin1String("accelProfile"), m_staged.mouseAccelProfile);
        mo.insert(QLatin1String("naturalScroll"), m_staged.mouseNaturalScroll);
        mo.insert(QLatin1String("leftHanded"), m_staged.mouseLeftHanded);
        mo.insert(QLatin1String("middleEmulation"), m_staged.mouseMiddleEmulation);
        mo.insert(QLatin1String("scrollFactor"), m_staged.mouseScrollFactor);
        mo.insert(QLatin1String("scrollMethod"), m_staged.mouseScrollMethod);
        mo.insert(QLatin1String("scrollButton"), m_staged.mouseScrollButton);
        mo.insert(QLatin1String("scrollButtonLock"), m_staged.mouseScrollButtonLock);
        obj.insert(QLatin1String("mouse"), mo);
    }

    if (obj.contains(QLatin1String("touchpad")) || !m_staged.touchpadEqual(m_saved)) {
        QJsonObject tp = obj.value(QLatin1String("touchpad")).toObject();
        tp.insert(QLatin1String("tapToClick"), m_staged.touchpadTapToClick);
        tp.insert(QLatin1String("tapAndDrag"), m_staged.touchpadTapAndDrag);
        tp.insert(QLatin1String("tapDragLock"), m_staged.touchpadTapDragLock);
        tp.insert(QLatin1String("tapButtonMap"), m_staged.touchpadTapButtonMap);
        tp.insert(QLatin1String("naturalScroll"), m_staged.touchpadNaturalScroll);
        tp.insert(QLatin1String("disableWhileTyping"), m_staged.touchpadDisableWhileTyping);
        tp.insert(QLatin1String("leftHanded"), m_staged.touchpadLeftHanded);
        tp.insert(QLatin1String("middleEmulation"), m_staged.touchpadMiddleEmulation);
        tp.insert(QLatin1String("scrollMethod"), m_staged.touchpadScrollMethod);
        tp.insert(QLatin1String("clickMethod"), m_staged.touchpadClickMethod);
        tp.insert(QLatin1String("accelProfile"), m_staged.touchpadAccelProfile);
        tp.insert(QLatin1String("accelSpeed"), m_staged.touchpadAccelSpeed);
        tp.insert(QLatin1String("scrollFactor"), m_staged.touchpadScrollFactor);
        tp.insert(QLatin1String("sendEventsMode"), m_staged.touchpadSendEventsMode);
        obj.insert(QLatin1String("touchpad"), tp);
    }

    if (obj.contains(QLatin1String("trackpoint")) || !m_staged.trackpointEqual(m_saved)) {
        QJsonObject trk = obj.value(QLatin1String("trackpoint")).toObject();
        trk.insert(QLatin1String("accelSpeed"), m_staged.trackpointAccelSpeed);
        trk.insert(QLatin1String("accelProfile"), m_staged.trackpointAccelProfile);
        trk.insert(QLatin1String("naturalScroll"), m_staged.trackpointNaturalScroll);
        trk.insert(QLatin1String("scrollFactor"), m_staged.trackpointScrollFactor);
        trk.insert(QLatin1String("scrollButton"), m_staged.trackpointScrollButton);
        trk.insert(QLatin1String("scrollButtonLock"), m_staged.trackpointScrollButtonLock);
        obj.insert(QLatin1String("trackpoint"), trk);
    }

    if (obj.contains(QLatin1String("tablet")) || !m_staged.tabletEqual(m_saved)) {
        QJsonObject tab = obj.value(QLatin1String("tablet")).toObject();
        writeOptionalString(tab, QLatin1String("outputName"), m_staged.tabletOutputName);
        tab.insert(QLatin1String("leftHanded"), m_staged.tabletLeftHanded);
        tab.insert(QLatin1String("rotationDegrees"), m_staged.tabletRotationDegrees);
        tab.insert(QLatin1String("relativeMode"), m_staged.tabletRelativeMode);
        tab.insert(QLatin1String("regionX"), m_staged.tabletRegionX);
        tab.insert(QLatin1String("regionY"), m_staged.tabletRegionY);
        tab.insert(QLatin1String("regionW"), m_staged.tabletRegionW);
        tab.insert(QLatin1String("regionH"), m_staged.tabletRegionH);
        tab.insert(QLatin1String("pressureMin"), m_staged.tabletPressureMin);
        tab.insert(QLatin1String("pressureMax"), m_staged.tabletPressureMax);
        tab.insert(QLatin1String("pressureGamma"), m_staged.tabletPressureGamma);
        obj.insert(QLatin1String("tablet"), tab);
    }

    if (obj.contains(QLatin1String("touch")) || !m_staged.touchEqual(m_saved)) {
        QJsonObject touch = obj.value(QLatin1String("touch")).toObject();
        writeOptionalString(touch, QLatin1String("outputName"), m_staged.touchOutputName);
        if (touch.isEmpty()) {
            obj.remove(QLatin1String("touch"));
        } else {
            obj.insert(QLatin1String("touch"), touch);
        }
    }

    if (m_staged.deviceOverrides.isEmpty()) {
        obj.remove(QLatin1String("devices"));
    } else {
        obj.insert(QLatin1String("devices"), m_staged.deviceOverrides);
    }

    if (!m_store->writeSectionObject(QStringLiteral("input"), obj, err)) {
        Q_EMIT applyResult(false, err);
        return;
    }

    m_saved = m_staged;
    updateDirty();
    m_store->scheduleReload(false);
    Q_EMIT applyResult(true, QString());
}

void InputPageController::discard()
{
    InputState reloaded;
    QString err;
    if (!loadFromStore(reloaded, err)) {
        Q_EMIT discardResult(false, err);
        return;
    }
    m_saved = reloaded;
    setStaged(m_saved);
    Q_EMIT discardResult(true, QString());
}

void InputPageController::resetToDefaults()
{
    setStaged(InputState{});
}

bool InputPageController::loadFromStore(InputState& outState, QString& errorOut) const
{
    outState = InputState{};
    if (!m_store) {
        errorOut = QCoreApplication::translate("phosphor", "Configuration store is unavailable.");
        return false;
    }
    QJsonObject obj;
    if (!m_store->readSectionObject(QStringLiteral("input"), obj, errorOut)) {
        return false;
    }
    if (obj.contains(QLatin1String("focusPolicy"))) {
        outState.focusPolicy = normalizeFocusPolicy(obj.value(QLatin1String("focusPolicy")).toString());
    }
    if (obj.contains(QLatin1String("raiseOnClick"))) {
        outState.raiseOnClick = obj.value(QLatin1String("raiseOnClick")).toBool(true);
    }
    if (obj.contains(QLatin1String("raiseOnFocus"))) {
        outState.raiseOnFocus = obj.value(QLatin1String("raiseOnFocus")).toBool(false);
    }
    if (obj.contains(QLatin1String("warpMouseToFocus"))) {
        outState.warpMouseToFocus = obj.value(QLatin1String("warpMouseToFocus")).toBool(false);
    }
    if (obj.contains(QLatin1String("focusFollowsMouseDelayMs"))) {
        outState.focusFollowsMouseDelayMs =
            parseClampedInt(obj.value(QLatin1String("focusFollowsMouseDelayMs")), kMinFfmDelayMs, kMaxFfmDelayMs, 0);
    }
    if (obj.contains(QLatin1String("focusFollowsMouseMaxScrollAmount"))) {
        outState.focusFollowsMouseMaxScrollAmount = clampFinite(
            obj.value(QLatin1String("focusFollowsMouseMaxScrollAmount")).toDouble(0.0), 0.0, kMaxFfmScrollAmount, 0.0);
    }
    if (obj.contains(QLatin1String("middleClickPaste"))) {
        outState.middleClickPaste = obj.value(QLatin1String("middleClickPaste")).toBool(true);
    }
    if (obj.contains(QLatin1String("focusStealingPrevention"))) {
        outState.focusStealingPrevention =
            normalizeFocusStealingPrevention(obj.value(QLatin1String("focusStealingPrevention")).toString());
    }
    if (obj.value(QLatin1String("xkbRules")).isString()) {
        outState.xkbRules = obj.value(QLatin1String("xkbRules")).toString().trimmed();
    }
    if (obj.value(QLatin1String("xkbModel")).isString()) {
        outState.xkbModel = obj.value(QLatin1String("xkbModel")).toString().trimmed();
    }
    if (obj.value(QLatin1String("xkbLayout")).isString()) {
        outState.xkbLayout = obj.value(QLatin1String("xkbLayout")).toString().trimmed();
    }
    if (obj.value(QLatin1String("xkbVariant")).isString()) {
        outState.xkbVariant = obj.value(QLatin1String("xkbVariant")).toString().trimmed();
    }
    if (obj.value(QLatin1String("xkbOptions")).isString()) {
        outState.xkbOptions = obj.value(QLatin1String("xkbOptions")).toString().trimmed();
    }
    if (obj.contains(QLatin1String("repeatRate"))) {
        outState.repeatRate =
            parseClampedInt(obj.value(QLatin1String("repeatRate")), kMinRepeatRate, kMaxRepeatRate, 25);
    }
    if (obj.contains(QLatin1String("repeatDelayMs"))) {
        outState.repeatDelayMs =
            parseClampedInt(obj.value(QLatin1String("repeatDelayMs")), kMinRepeatDelayMs, kMaxRepeatDelayMs, 600);
    }
    if (obj.contains(QLatin1String("numlockOnStartup"))) {
        outState.numlockOnStartup = obj.value(QLatin1String("numlockOnStartup")).toBool(false);
    }
    if (obj.value(QLatin1String("layoutToggleShortcut")).isString()) {
        outState.layoutToggleShortcut = obj.value(QLatin1String("layoutToggleShortcut")).toString().trimmed();
    }
    if (obj.value(QLatin1String("composeKey")).isString()) {
        outState.composeKey = obj.value(QLatin1String("composeKey")).toString().trimmed();
    }
    if (obj.contains(QLatin1String("perWindowLayout"))) {
        outState.perWindowLayout = obj.value(QLatin1String("perWindowLayout")).toBool(false);
    }

    if (obj.value(QLatin1String("mouse")).isObject()) {
        const QJsonObject mo = obj.value(QLatin1String("mouse")).toObject();
        outState.mouseAccelSpeed =
            clampFinite(mo.value(QLatin1String("accelSpeed")).toDouble(0.0), kMinAccelSpeed, kMaxAccelSpeed, 0.0);
        outState.mouseAccelProfile = normalizeAccelProfile(mo.value(QLatin1String("accelProfile")).toString());
        outState.mouseNaturalScroll = mo.value(QLatin1String("naturalScroll")).toBool(false);
        outState.mouseLeftHanded = mo.value(QLatin1String("leftHanded")).toBool(false);
        outState.mouseMiddleEmulation = mo.value(QLatin1String("middleEmulation")).toBool(false);
        outState.mouseScrollFactor =
            clampFinite(mo.value(QLatin1String("scrollFactor")).toDouble(1.0), kMinScrollFactor, kMaxScrollFactor, 1.0);
        outState.mouseScrollMethod =
            normalizeScrollMethod(mo.value(QLatin1String("scrollMethod")).toString(), QStringLiteral("none"));
        outState.mouseScrollButton = parseClampedInt(mo.value(QLatin1String("scrollButton")), 0, kMaxScrollButton, 0);
        outState.mouseScrollButtonLock = mo.value(QLatin1String("scrollButtonLock")).toBool(false);
    }

    if (obj.value(QLatin1String("touchpad")).isObject()) {
        const QJsonObject tp = obj.value(QLatin1String("touchpad")).toObject();
        outState.touchpadTapToClick = tp.value(QLatin1String("tapToClick")).toBool(true);
        outState.touchpadTapAndDrag = tp.value(QLatin1String("tapAndDrag")).toBool(true);
        outState.touchpadTapDragLock = tp.value(QLatin1String("tapDragLock")).toBool(false);
        outState.touchpadTapButtonMap = normalizeTapButtonMap(tp.value(QLatin1String("tapButtonMap")).toString());
        outState.touchpadNaturalScroll = tp.value(QLatin1String("naturalScroll")).toBool(false);
        outState.touchpadDisableWhileTyping = tp.value(QLatin1String("disableWhileTyping")).toBool(true);
        outState.touchpadLeftHanded = tp.value(QLatin1String("leftHanded")).toBool(false);
        outState.touchpadMiddleEmulation = tp.value(QLatin1String("middleEmulation")).toBool(false);
        outState.touchpadScrollMethod =
            normalizeScrollMethod(tp.value(QLatin1String("scrollMethod")).toString(), QStringLiteral("two-finger"));
        outState.touchpadClickMethod = normalizeClickMethod(tp.value(QLatin1String("clickMethod")).toString());
        outState.touchpadAccelProfile = normalizeAccelProfile(tp.value(QLatin1String("accelProfile")).toString());
        outState.touchpadAccelSpeed =
            clampFinite(tp.value(QLatin1String("accelSpeed")).toDouble(0.0), kMinAccelSpeed, kMaxAccelSpeed, 0.0);
        outState.touchpadScrollFactor =
            clampFinite(tp.value(QLatin1String("scrollFactor")).toDouble(1.0), kMinScrollFactor, kMaxScrollFactor, 1.0);
        outState.touchpadSendEventsMode = normalizeSendEventsMode(tp.value(QLatin1String("sendEventsMode")).toString());
    }

    if (obj.value(QLatin1String("trackpoint")).isObject()) {
        const QJsonObject trk = obj.value(QLatin1String("trackpoint")).toObject();
        outState.trackpointAccelSpeed =
            clampFinite(trk.value(QLatin1String("accelSpeed")).toDouble(0.0), kMinAccelSpeed, kMaxAccelSpeed, 0.0);
        outState.trackpointAccelProfile = normalizeAccelProfile(trk.value(QLatin1String("accelProfile")).toString());
        outState.trackpointNaturalScroll = trk.value(QLatin1String("naturalScroll")).toBool(false);
        outState.trackpointScrollFactor = clampFinite(trk.value(QLatin1String("scrollFactor")).toDouble(1.0),
                                                      kMinScrollFactor, kMaxScrollFactor, 1.0);
        outState.trackpointScrollButton =
            parseClampedInt(trk.value(QLatin1String("scrollButton")), 0, kMaxScrollButton, 274);
        outState.trackpointScrollButtonLock = trk.value(QLatin1String("scrollButtonLock")).toBool(false);
    }

    if (obj.value(QLatin1String("tablet")).isObject()) {
        const QJsonObject tab = obj.value(QLatin1String("tablet")).toObject();
        if (tab.value(QLatin1String("outputName")).isString()) {
            outState.tabletOutputName = tab.value(QLatin1String("outputName")).toString().trimmed();
        }
        outState.tabletLeftHanded = tab.value(QLatin1String("leftHanded")).toBool(false);
        const QJsonValue rotVal = tab.value(QLatin1String("rotationDegrees"));
        const double rotD = rotVal.toDouble(std::numeric_limits<double>::quiet_NaN());
        if (rotVal.isDouble() && std::isfinite(rotD) && std::trunc(rotD) == rotD
            && (rotD == 0.0 || rotD == 90.0 || rotD == 180.0 || rotD == 270.0)) {
            outState.tabletRotationDegrees = static_cast<int>(rotD);
        } else {
            outState.tabletRotationDegrees = 0;
        }
        outState.tabletRelativeMode = tab.value(QLatin1String("relativeMode")).toBool(false);
        outState.tabletRegionX = clampFinite(tab.value(QLatin1String("regionX")).toDouble(0.0), 0.0, 0.99, 0.0);
        outState.tabletRegionY = clampFinite(tab.value(QLatin1String("regionY")).toDouble(0.0), 0.0, 0.99, 0.0);
        outState.tabletRegionW =
            clampFinite(tab.value(QLatin1String("regionW")).toDouble(1.0), 0.01, 1.0 - outState.tabletRegionX, 1.0);
        outState.tabletRegionH =
            clampFinite(tab.value(QLatin1String("regionH")).toDouble(1.0), 0.01, 1.0 - outState.tabletRegionY, 1.0);
        outState.tabletPressureMin = clampFinite(tab.value(QLatin1String("pressureMin")).toDouble(0.0), 0.0, 0.95, 0.0);
        outState.tabletPressureMax = clampFinite(tab.value(QLatin1String("pressureMax")).toDouble(1.0),
                                                 outState.tabletPressureMin + 0.05, 1.0, 1.0);
        outState.tabletPressureGamma = clampFinite(tab.value(QLatin1String("pressureGamma")).toDouble(1.0),
                                                   kMinTabletPressureGamma, kMaxTabletPressureGamma, 1.0);
    }

    if (obj.value(QLatin1String("touch")).isObject()) {
        const QJsonObject touch = obj.value(QLatin1String("touch")).toObject();
        if (touch.value(QLatin1String("outputName")).isString()) {
            outState.touchOutputName = touch.value(QLatin1String("outputName")).toString().trimmed();
        }
    }

    if (obj.value(QLatin1String("devices")).isArray()) {
        QJsonArray filtered;
        for (const QJsonValue& dv : obj.value(QLatin1String("devices")).toArray()) {
            if (!dv.isObject()) {
                continue;
            }
            const QJsonObject dObj = dv.toObject();
            if (hasValidOverrideMatcher(dObj)) {
                filtered.append(dObj);
            }
        }
        outState.deviceOverrides = filtered;
    }
    return true;
}

QString InputPageController::normalizeFocusPolicy(const QString& policy)
{
    const QString lower = policy.trimmed().toLower();
    if (lower == QLatin1String("follow-mouse") || lower == QLatin1String("follow_mouse")
        || lower == QLatin1String("focus-follows-mouse")) {
        return QStringLiteral("follow-mouse");
    }
    if (lower == QLatin1String("sloppy")) {
        return lower;
    }
    return QStringLiteral("click");
}

QString InputPageController::normalizeFocusStealingPrevention(const QString& level)
{
    const QString lower = level.trimmed().toLower();
    if (lower == QLatin1String("none") || lower == QLatin1String("off")) {
        return QStringLiteral("none");
    }
    if (lower == QLatin1String("low")) {
        return lower;
    }
    if (lower == QLatin1String("medium") || lower == QLatin1String("normal")) {
        return QStringLiteral("medium");
    }
    if (lower == QLatin1String("high") || lower == QLatin1String("extreme")) {
        return lower;
    }
    return QStringLiteral("low");
}

QString InputPageController::normalizeAccelProfile(const QString& profile)
{
    const QString lower = profile.trimmed().toLower();
    if (lower == QLatin1String("flat")) {
        return lower;
    }
    return QStringLiteral("adaptive");
}

QString InputPageController::normalizeScrollMethod(const QString& method, const QString& fallback)
{
    const QString lower = method.trimmed().toLower();
    if (lower == QLatin1String("two-finger") || lower == QLatin1String("two_finger") || lower == QLatin1String("2fg")) {
        return QStringLiteral("two-finger");
    }
    if (lower == QLatin1String("edge")) {
        return lower;
    }
    if (lower == QLatin1String("on-button-down") || lower == QLatin1String("on_button_down")
        || lower == QLatin1String("button")) {
        return QStringLiteral("on-button-down");
    }
    if (lower == QLatin1String("none") || lower == QLatin1String("no-scroll") || lower == QLatin1String("off")) {
        return QStringLiteral("none");
    }
    return fallback;
}

QString InputPageController::normalizeClickMethod(const QString& method)
{
    const QString lower = method.trimmed().toLower();
    if (lower == QLatin1String("clickfinger") || lower == QLatin1String("click-finger")) {
        return QStringLiteral("clickfinger");
    }
    if (lower == QLatin1String("none") || lower == QLatin1String("off")) {
        return QStringLiteral("none");
    }
    return QStringLiteral("button-areas");
}

QString InputPageController::normalizeTapButtonMap(const QString& map)
{
    const QString lower = map.trimmed().toLower();
    if (lower == QLatin1String("lmr")) {
        return lower;
    }
    return QStringLiteral("lrm");
}

QString InputPageController::normalizeSendEventsMode(const QString& mode)
{
    const QString lower = mode.trimmed().toLower();
    if (lower == QLatin1String("disabled") || lower == QLatin1String("off")) {
        return QStringLiteral("disabled");
    }
    if (lower == QLatin1String("disabled-on-external-mouse") || lower == QLatin1String("disabled_on_external_mouse")) {
        return QStringLiteral("disabled-on-external-mouse");
    }
    return QStringLiteral("enabled");
}

void InputPageController::setStaged(const InputState& next)
{
    if (m_staged == next) {
        updateDirty();
        return;
    }
    const bool overridesChanged = (m_staged.deviceOverrides != next.deviceOverrides);
    const bool toggleChanged = (m_staged.layoutToggleShortcut != next.layoutToggleShortcut);
    const bool composeChanged = (m_staged.composeKey != next.composeKey);
    m_staged = next;
    updateDirty();
    Q_EMIT valuesChanged();
    if (overridesChanged) {
        Q_EMIT deviceOverridesChanged();
    }
    if (toggleChanged) {
        Q_EMIT layoutToggleOptionsChanged();
    }
    if (composeChanged) {
        Q_EMIT composeKeyOptionsChanged();
    }
}

void InputPageController::updateDirty()
{
    const bool nextDirty = !(m_staged == m_saved);
    if (m_dirty == nextDirty) {
        return;
    }
    m_dirty = nextDirty;
    Q_EMIT dirtyChanged();
}

} // namespace Phosphor::ControlModule
