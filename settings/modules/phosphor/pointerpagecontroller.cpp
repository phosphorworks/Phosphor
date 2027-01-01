// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pointerpagecontroller.h"

#include "jsonedit.h"
#include "phosphorconfigstore.h"
#include "phosphoripcbridge.h"

#include <QCoreApplication>
#include <QJsonObject>
#include <QJsonValue>
#include <QMetaObject>
#include <QMetaProperty>

#include <linux/input-event-codes.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>

namespace Phosphor::ControlModule {

namespace {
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

/// The word for a button of a mouse, or its number. A side button of a mouse has one of two codes.
[[nodiscard]] QString scrollButtonWord(int button)
{
    switch (button) {
    case 0:
        return QStringLiteral("none");
    case BTN_MIDDLE:
        return QStringLiteral("middle");
    case BTN_SIDE:
    case BTN_BACK:
        return QStringLiteral("back");
    case BTN_EXTRA:
    case BTN_FORWARD:
        return QStringLiteral("forward");
    default:
        return QString::number(button);
    }
}

/// The button of a word that the page offers
[[nodiscard]] std::optional<int> scrollButtonOf(const QString& word)
{
    for (const int button : {0, BTN_MIDDLE, BTN_SIDE, BTN_EXTRA}) {
        if (scrollButtonWord(button) == word) {
            return button;
        }
    }
    return std::nullopt;
}

/// The values of the properties that the page can set
[[nodiscard]] QVariantMap writableValues(const PointerPageController& controller)
{
    QVariantMap values;
    const QMetaObject& meta = PointerPageController::staticMetaObject;
    for (int i = meta.propertyOffset(); i < meta.propertyCount(); ++i) {
        const QMetaProperty property = meta.property(i);
        if (property.isWritable()) {
            values.insert(QString::fromLatin1(property.name()), property.read(&controller));
        }
    }
    return values;
}

} // namespace

bool PointerPageController::PointerState::mouseEqual(const PointerState& other) const noexcept
{
    return approxEqual(mouseAccelSpeed, other.mouseAccelSpeed) && mouseAccelProfile == other.mouseAccelProfile
        && mouseNaturalScroll == other.mouseNaturalScroll && mouseLeftHanded == other.mouseLeftHanded
        && mouseMiddleEmulation == other.mouseMiddleEmulation && approxEqual(mouseScrollFactor, other.mouseScrollFactor)
        && mouseScrollMethod == other.mouseScrollMethod && mouseScrollButton == other.mouseScrollButton
        && mouseScrollButtonLock == other.mouseScrollButtonLock;
}

bool PointerPageController::PointerState::touchpadEqual(const PointerState& other) const noexcept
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

bool PointerPageController::PointerState::trackpointEqual(const PointerState& other) const noexcept
{
    return approxEqual(trackpointAccelSpeed, other.trackpointAccelSpeed)
        && trackpointAccelProfile == other.trackpointAccelProfile
        && trackpointNaturalScroll == other.trackpointNaturalScroll
        && approxEqual(trackpointScrollFactor, other.trackpointScrollFactor)
        && trackpointScrollButton == other.trackpointScrollButton
        && trackpointScrollButtonLock == other.trackpointScrollButtonLock;
}

bool PointerPageController::PointerState::tabletEqual(const PointerState& other) const noexcept
{
    return tabletOutputName == other.tabletOutputName && tabletLeftHanded == other.tabletLeftHanded
        && tabletRotationDegrees == other.tabletRotationDegrees && tabletRelativeMode == other.tabletRelativeMode
        && approxEqual(tabletRegionX, other.tabletRegionX) && approxEqual(tabletRegionY, other.tabletRegionY)
        && approxEqual(tabletRegionW, other.tabletRegionW) && approxEqual(tabletRegionH, other.tabletRegionH)
        && approxEqual(tabletPressureMin, other.tabletPressureMin)
        && approxEqual(tabletPressureMax, other.tabletPressureMax)
        && approxEqual(tabletPressureGamma, other.tabletPressureGamma);
}

bool PointerPageController::PointerState::touchEqual(const PointerState& other) const noexcept
{
    return touchOutputName == other.touchOutputName;
}

bool PointerPageController::PointerState::operator==(const PointerState& other) const noexcept
{
    return middleClickPaste == other.middleClickPaste && mouseEqual(other) && touchpadEqual(other)
        && trackpointEqual(other) && tabletEqual(other) && touchEqual(other)
        && deviceOverrides == other.deviceOverrides;
}

PointerPageController::PointerPageController(const QString& id, PhosphorConfigStore* store, PhosphorIpcBridge* ipc,
                                             QObject* parent)
    : PageController(id, parent)
    , m_store(store)
    , m_ipc(ipc)
    , m_look(new PointerLookDomain(store, ipc, this))
    , m_defaults(writableValues(*this))
{
    QString err;
    PointerState initial;
    if (loadFromStore(initial, err)) {
        m_saved = initial;
    }
    m_staged = m_saved;

    connect(this, &PointerPageController::deviceOverridesChanged, this, &PointerPageController::devicesChanged);
    if (!m_ipc) {
        return;
    }
    const auto refresh = [this] {
        if (m_ipc && m_ipc->isConnected()) {
            refreshDevices();
            refreshScreens();
        } else {
            forgetDevices();
        }
    };
    connect(m_ipc, &PhosphorIpcBridge::connectedChanged, this, refresh);
    connect(m_ipc, &PhosphorIpcBridge::eventReceived, this, [this](const QString& target) {
        if (target == QLatin1String("input")) {
            refreshDevices();
        } else if (target == QLatin1String("outputs")) {
            refreshScreens();
        }
    });
    if (m_ipc->isConnected()) {
        refresh();
    }
}

PointerLookDomain* PointerPageController::look() const noexcept
{
    return m_look;
}

QVariantMap PointerPageController::defaults() const
{
    return m_defaults;
}

bool PointerPageController::middleClickPaste() const noexcept
{
    return m_staged.middleClickPaste;
}

void PointerPageController::setMiddleClickPaste(bool enabled)
{
    PointerState next = m_staged;
    next.middleClickPaste = enabled;
    setStaged(next);
}

double PointerPageController::mouseAccelSpeed() const noexcept
{
    return m_staged.mouseAccelSpeed;
}

void PointerPageController::setMouseAccelSpeed(double speed)
{
    PointerState next = m_staged;
    next.mouseAccelSpeed = clampFinite(speed, kMinAccelSpeed, kMaxAccelSpeed, 0.0);
    setStaged(next);
}

QString PointerPageController::mouseAccelProfile() const
{
    return m_staged.mouseAccelProfile;
}

void PointerPageController::setMouseAccelProfile(const QString& profile)
{
    PointerState next = m_staged;
    next.mouseAccelProfile = normalizeAccelProfile(profile);
    setStaged(next);
}

bool PointerPageController::mouseNaturalScroll() const noexcept
{
    return m_staged.mouseNaturalScroll;
}

void PointerPageController::setMouseNaturalScroll(bool enabled)
{
    PointerState next = m_staged;
    next.mouseNaturalScroll = enabled;
    setStaged(next);
}

bool PointerPageController::mouseLeftHanded() const noexcept
{
    return m_staged.mouseLeftHanded;
}

void PointerPageController::setMouseLeftHanded(bool enabled)
{
    PointerState next = m_staged;
    next.mouseLeftHanded = enabled;
    setStaged(next);
}

bool PointerPageController::mouseMiddleEmulation() const noexcept
{
    return m_staged.mouseMiddleEmulation;
}

void PointerPageController::setMouseMiddleEmulation(bool enabled)
{
    PointerState next = m_staged;
    next.mouseMiddleEmulation = enabled;
    setStaged(next);
}

double PointerPageController::mouseScrollFactor() const noexcept
{
    return m_staged.mouseScrollFactor;
}

void PointerPageController::setMouseScrollFactor(double factor)
{
    PointerState next = m_staged;
    next.mouseScrollFactor = clampFinite(factor, kMinScrollFactor, kMaxScrollFactor, 1.0);
    setStaged(next);
}

QString PointerPageController::mouseScrollMethod() const
{
    return m_staged.mouseScrollMethod;
}

void PointerPageController::setMouseScrollMethod(const QString& method)
{
    PointerState next = m_staged;
    next.mouseScrollMethod = normalizeScrollMethod(method, QStringLiteral("none"));
    setStaged(next);
}

int PointerPageController::mouseScrollButton() const noexcept
{
    return m_staged.mouseScrollButton;
}

void PointerPageController::setMouseScrollButton(int button)
{
    PointerState next = m_staged;
    next.mouseScrollButton = std::clamp(button, 0, kMaxScrollButton);
    setStaged(next);
}

QString PointerPageController::mouseScrollWith() const
{
    if (m_staged.mouseScrollMethod != QLatin1String("on-button-down")) {
        return m_staged.mouseScrollMethod;
    }
    return m_staged.mouseScrollButton == 0 ? QStringLiteral("default") : scrollButtonWord(m_staged.mouseScrollButton);
}

void PointerPageController::setMouseScrollWith(const QString& button)
{
    const std::optional<int> code = scrollButtonOf(button);
    // Different values of the file can have the same word, and the one of the file stays.
    if (!code || button == mouseScrollWith()) {
        return;
    }
    PointerState next = m_staged;
    next.mouseScrollButton = *code;
    next.mouseScrollMethod = next.mouseScrollButton == 0 ? QStringLiteral("none") : QStringLiteral("on-button-down");
    setStaged(next);
}

bool PointerPageController::mouseScrollButtonLock() const noexcept
{
    return m_staged.mouseScrollButtonLock;
}

void PointerPageController::setMouseScrollButtonLock(bool enabled)
{
    PointerState next = m_staged;
    next.mouseScrollButtonLock = enabled;
    setStaged(next);
}

bool PointerPageController::touchpadTapToClick() const noexcept
{
    return m_staged.touchpadTapToClick;
}

void PointerPageController::setTouchpadTapToClick(bool enabled)
{
    PointerState next = m_staged;
    next.touchpadTapToClick = enabled;
    setStaged(next);
}

bool PointerPageController::touchpadTapAndDrag() const noexcept
{
    return m_staged.touchpadTapAndDrag;
}

void PointerPageController::setTouchpadTapAndDrag(bool enabled)
{
    PointerState next = m_staged;
    next.touchpadTapAndDrag = enabled;
    setStaged(next);
}

bool PointerPageController::touchpadTapDragLock() const noexcept
{
    return m_staged.touchpadTapDragLock;
}

void PointerPageController::setTouchpadTapDragLock(bool enabled)
{
    PointerState next = m_staged;
    next.touchpadTapDragLock = enabled;
    setStaged(next);
}

QString PointerPageController::touchpadTapDrag() const
{
    if (!m_staged.touchpadTapAndDrag) {
        return QStringLiteral("off");
    }
    return m_staged.touchpadTapDragLock ? QStringLiteral("lock") : QStringLiteral("on");
}

void PointerPageController::setTouchpadTapDrag(const QString& mode)
{
    if (mode == touchpadTapDrag()) {
        return;
    }
    PointerState next = m_staged;
    next.touchpadTapAndDrag = mode != QLatin1String("off");
    next.touchpadTapDragLock = mode == QLatin1String("lock");
    setStaged(next);
}

QString PointerPageController::touchpadTapButtonMap() const
{
    return m_staged.touchpadTapButtonMap;
}

void PointerPageController::setTouchpadTapButtonMap(const QString& map)
{
    PointerState next = m_staged;
    next.touchpadTapButtonMap = normalizeTapButtonMap(map);
    setStaged(next);
}

bool PointerPageController::touchpadNaturalScroll() const noexcept
{
    return m_staged.touchpadNaturalScroll;
}

void PointerPageController::setTouchpadNaturalScroll(bool enabled)
{
    PointerState next = m_staged;
    next.touchpadNaturalScroll = enabled;
    setStaged(next);
}

bool PointerPageController::touchpadDisableWhileTyping() const noexcept
{
    return m_staged.touchpadDisableWhileTyping;
}

void PointerPageController::setTouchpadDisableWhileTyping(bool enabled)
{
    PointerState next = m_staged;
    next.touchpadDisableWhileTyping = enabled;
    setStaged(next);
}

bool PointerPageController::touchpadLeftHanded() const noexcept
{
    return m_staged.touchpadLeftHanded;
}

void PointerPageController::setTouchpadLeftHanded(bool enabled)
{
    PointerState next = m_staged;
    next.touchpadLeftHanded = enabled;
    setStaged(next);
}

bool PointerPageController::touchpadMiddleEmulation() const noexcept
{
    return m_staged.touchpadMiddleEmulation;
}

void PointerPageController::setTouchpadMiddleEmulation(bool enabled)
{
    PointerState next = m_staged;
    next.touchpadMiddleEmulation = enabled;
    setStaged(next);
}

QString PointerPageController::touchpadScrollMethod() const
{
    return m_staged.touchpadScrollMethod;
}

void PointerPageController::setTouchpadScrollMethod(const QString& method)
{
    PointerState next = m_staged;
    next.touchpadScrollMethod = normalizeScrollMethod(method, QStringLiteral("two-finger"));
    setStaged(next);
}

QString PointerPageController::touchpadClickMethod() const
{
    return m_staged.touchpadClickMethod;
}

void PointerPageController::setTouchpadClickMethod(const QString& method)
{
    PointerState next = m_staged;
    next.touchpadClickMethod = normalizeClickMethod(method);
    setStaged(next);
}

QString PointerPageController::touchpadAccelProfile() const
{
    return m_staged.touchpadAccelProfile;
}

void PointerPageController::setTouchpadAccelProfile(const QString& profile)
{
    PointerState next = m_staged;
    next.touchpadAccelProfile = normalizeAccelProfile(profile);
    setStaged(next);
}

double PointerPageController::touchpadAccelSpeed() const noexcept
{
    return m_staged.touchpadAccelSpeed;
}

void PointerPageController::setTouchpadAccelSpeed(double speed)
{
    PointerState next = m_staged;
    next.touchpadAccelSpeed = clampFinite(speed, kMinAccelSpeed, kMaxAccelSpeed, 0.0);
    setStaged(next);
}

double PointerPageController::touchpadScrollFactor() const noexcept
{
    return m_staged.touchpadScrollFactor;
}

void PointerPageController::setTouchpadScrollFactor(double factor)
{
    PointerState next = m_staged;
    next.touchpadScrollFactor = clampFinite(factor, kMinScrollFactor, kMaxScrollFactor, 1.0);
    setStaged(next);
}

QString PointerPageController::touchpadSendEventsMode() const
{
    return m_staged.touchpadSendEventsMode;
}

void PointerPageController::setTouchpadSendEventsMode(const QString& mode)
{
    PointerState next = m_staged;
    next.touchpadSendEventsMode = normalizeSendEventsMode(mode);
    setStaged(next);
}

double PointerPageController::trackpointAccelSpeed() const noexcept
{
    return m_staged.trackpointAccelSpeed;
}

void PointerPageController::setTrackpointAccelSpeed(double speed)
{
    PointerState next = m_staged;
    next.trackpointAccelSpeed = clampFinite(speed, kMinAccelSpeed, kMaxAccelSpeed, 0.0);
    setStaged(next);
}

QString PointerPageController::trackpointAccelProfile() const
{
    return m_staged.trackpointAccelProfile;
}

void PointerPageController::setTrackpointAccelProfile(const QString& profile)
{
    PointerState next = m_staged;
    next.trackpointAccelProfile = normalizeAccelProfile(profile);
    setStaged(next);
}

bool PointerPageController::trackpointNaturalScroll() const noexcept
{
    return m_staged.trackpointNaturalScroll;
}

void PointerPageController::setTrackpointNaturalScroll(bool enabled)
{
    PointerState next = m_staged;
    next.trackpointNaturalScroll = enabled;
    setStaged(next);
}

double PointerPageController::trackpointScrollFactor() const noexcept
{
    return m_staged.trackpointScrollFactor;
}

void PointerPageController::setTrackpointScrollFactor(double factor)
{
    PointerState next = m_staged;
    next.trackpointScrollFactor = clampFinite(factor, kMinScrollFactor, kMaxScrollFactor, 1.0);
    setStaged(next);
}

int PointerPageController::trackpointScrollButton() const noexcept
{
    return m_staged.trackpointScrollButton;
}

void PointerPageController::setTrackpointScrollButton(int button)
{
    PointerState next = m_staged;
    next.trackpointScrollButton = std::clamp(button, 0, kMaxScrollButton);
    setStaged(next);
}

QString PointerPageController::trackpointScrollWith() const
{
    return scrollButtonWord(m_staged.trackpointScrollButton);
}

void PointerPageController::setTrackpointScrollWith(const QString& button)
{
    const std::optional<int> code = scrollButtonOf(button);
    if (code && button != trackpointScrollWith()) {
        setTrackpointScrollButton(*code);
    }
}

bool PointerPageController::trackpointScrollButtonLock() const noexcept
{
    return m_staged.trackpointScrollButtonLock;
}

void PointerPageController::setTrackpointScrollButtonLock(bool enabled)
{
    PointerState next = m_staged;
    next.trackpointScrollButtonLock = enabled;
    setStaged(next);
}

QString PointerPageController::tabletOutputName() const
{
    return m_staged.tabletOutputName;
}

void PointerPageController::setTabletOutputName(const QString& name)
{
    PointerState next = m_staged;
    next.tabletOutputName = name.trimmed();
    setStaged(next);
}

bool PointerPageController::tabletLeftHanded() const noexcept
{
    return m_staged.tabletLeftHanded;
}

void PointerPageController::setTabletLeftHanded(bool enabled)
{
    PointerState next = m_staged;
    next.tabletLeftHanded = enabled;
    setStaged(next);
}

int PointerPageController::tabletRotationDegrees() const noexcept
{
    return m_staged.tabletRotationDegrees;
}

void PointerPageController::setTabletRotationDegrees(int degrees)
{
    PointerState next = m_staged;
    next.tabletRotationDegrees = normalizeRotation(degrees);
    setStaged(next);
}

bool PointerPageController::tabletRelativeMode() const noexcept
{
    return m_staged.tabletRelativeMode;
}

void PointerPageController::setTabletRelativeMode(bool enabled)
{
    PointerState next = m_staged;
    next.tabletRelativeMode = enabled;
    setStaged(next);
}

int PointerPageController::tabletAreaX() const noexcept
{
    return static_cast<int>(std::lround(m_staged.tabletRegionX * 100.0));
}

void PointerPageController::setTabletAreaX(int percent)
{
    PointerState next = m_staged;
    next.tabletRegionX = std::clamp(percent, 0, 99) / 100.0;
    next.tabletRegionW = std::min(next.tabletRegionW, 1.0 - next.tabletRegionX);
    setStaged(next);
}

int PointerPageController::tabletAreaY() const noexcept
{
    return static_cast<int>(std::lround(m_staged.tabletRegionY * 100.0));
}

void PointerPageController::setTabletAreaY(int percent)
{
    PointerState next = m_staged;
    next.tabletRegionY = std::clamp(percent, 0, 99) / 100.0;
    next.tabletRegionH = std::min(next.tabletRegionH, 1.0 - next.tabletRegionY);
    setStaged(next);
}

int PointerPageController::tabletAreaWidth() const noexcept
{
    return static_cast<int>(std::lround(m_staged.tabletRegionW * 100.0));
}

void PointerPageController::setTabletAreaWidth(int percent)
{
    PointerState next = m_staged;
    next.tabletRegionW = std::min(std::clamp(percent, 1, 100) / 100.0, 1.0 - next.tabletRegionX);
    setStaged(next);
}

int PointerPageController::tabletAreaHeight() const noexcept
{
    return static_cast<int>(std::lround(m_staged.tabletRegionH * 100.0));
}

void PointerPageController::setTabletAreaHeight(int percent)
{
    PointerState next = m_staged;
    next.tabletRegionH = std::min(std::clamp(percent, 1, 100) / 100.0, 1.0 - next.tabletRegionY);
    setStaged(next);
}

double PointerPageController::tabletPressureMin() const noexcept
{
    return m_staged.tabletPressureMin;
}

void PointerPageController::setTabletPressureMin(double value)
{
    PointerState next = m_staged;
    next.tabletPressureMin = clampFinite(value, 0.0, 0.95, 0.0);
    if (next.tabletPressureMax < next.tabletPressureMin + 0.05) {
        next.tabletPressureMax = std::min(1.0, next.tabletPressureMin + 0.05);
    }
    setStaged(next);
}

double PointerPageController::tabletPressureMax() const noexcept
{
    return m_staged.tabletPressureMax;
}

void PointerPageController::setTabletPressureMax(double value)
{
    PointerState next = m_staged;
    next.tabletPressureMax = clampFinite(value, next.tabletPressureMin + 0.05, 1.0, 1.0);
    setStaged(next);
}

double PointerPageController::tabletPressureGamma() const noexcept
{
    return m_staged.tabletPressureGamma;
}

void PointerPageController::setTabletPressureGamma(double value)
{
    PointerState next = m_staged;
    next.tabletPressureGamma = clampFinite(value, kMinTabletPressureGamma, kMaxTabletPressureGamma, 1.0);
    setStaged(next);
}

QString PointerPageController::touchOutputName() const
{
    return m_staged.touchOutputName;
}

void PointerPageController::setTouchOutputName(const QString& name)
{
    PointerState next = m_staged;
    next.touchOutputName = name.trimmed();
    setStaged(next);
}

bool PointerPageController::hasNoDevice() const
{
    // In a window of another desktop, Phosphor does not know the devices, and the list is empty.
    return !m_connectedDevices.isEmpty() && pointerDevices().isEmpty();
}

QList<QVariantMap> PointerPageController::pointerDevices() const
{
    QList<QVariantMap> devices;
    for (const QVariant& device : m_connectedDevices) {
        const QVariantMap fields = device.toMap();
        const QString type = fields.value(QStringLiteral("type")).toString();
        if (type == QLatin1String("mouse") || type == QLatin1String("touchpad")
            || type == QLatin1String("trackpoint")) {
            devices.append(fields);
        }
    }
    return devices;
}

QStringList PointerPageController::otherDevices() const
{
    QStringList names;
    const QList<QVariantMap> devices = pointerDevices();
    for (const QVariantMap& device : devices) {
        const QString name = device.value(QStringLiteral("name")).toString().trimmed();
        if (!name.isEmpty() && !names.contains(name)) {
            names.append(name);
        }
    }
    for (const QJsonValue& settings : m_staged.deviceOverrides) {
        names.removeAll(settings.toObject().value(QLatin1String("matchName")).toString().trimmed());
    }
    return names;
}

QStringList PointerPageController::screens() const
{
    return m_screens;
}

void PointerPageController::refreshDevices()
{
    if (!m_ipc || !m_ipc->isConnected()) {
        return;
    }
    const quint64 gen = ++m_devicesRefreshGen;
    const QPointer<PointerPageController> guard(this);
    m_ipc->call(QStringLiteral("input"), QStringLiteral("devices"), {},
                [guard, gen](const PhosphorIpc::IpcReply& reply) {
                    if (!guard || gen != guard->m_devicesRefreshGen || reply.isError() || !reply.result.isArray()) {
                        return;
                    }
                    const QVariantList next = reply.result.toArray().toVariantList();
                    if (guard->m_connectedDevices != next) {
                        guard->m_connectedDevices = next;
                        Q_EMIT guard->devicesChanged();
                    }
                });
}

void PointerPageController::refreshScreens()
{
    if (!m_ipc || !m_ipc->isConnected()) {
        return;
    }
    const quint64 gen = ++m_screensRefreshGen;
    const QPointer<PointerPageController> guard(this);
    m_ipc->call(QStringLiteral("outputs"), QStringLiteral("list"), {},
                [guard, gen](const PhosphorIpc::IpcReply& reply) {
                    if (!guard || gen != guard->m_screensRefreshGen || reply.isError() || !reply.result.isArray()) {
                        return;
                    }
                    QStringList next;
                    const QJsonArray outputs = reply.result.toArray();
                    for (const QJsonValue& output : outputs) {
                        const QString name = output.toObject().value(QLatin1String("name")).toString();
                        if (!name.isEmpty()) {
                            next.append(name);
                        }
                    }
                    guard->setScreens(next);
                });
}

void PointerPageController::setScreens(const QStringList& screens)
{
    if (m_screens != screens) {
        m_screens = screens;
        Q_EMIT screensChanged();
    }
}

void PointerPageController::forgetDevices()
{
    // An answer that is on its way is from before the end of the connection.
    ++m_devicesRefreshGen;
    ++m_screensRefreshGen;
    if (!m_connectedDevices.isEmpty()) {
        m_connectedDevices.clear();
        Q_EMIT devicesChanged();
    }
    setScreens({});
}

QVariantList PointerPageController::deviceOverrides() const
{
    return m_staged.deviceOverrides.toVariantList();
}

void PointerPageController::addDeviceOverride(const QString& matchName)
{
    const QString trimmed = matchName.trimmed();
    if (trimmed.isEmpty()) {
        return;
    }
    PointerState next = m_staged;
    QJsonObject entry;
    entry.insert(QLatin1String("matchName"), trimmed);
    next.deviceOverrides.append(entry);
    setStaged(next);
}

void PointerPageController::updateDeviceOverride(int index, const QVariantMap& fields)
{
    if (index < 0 || index >= m_staged.deviceOverrides.size()) {
        return;
    }
    PointerState next = m_staged;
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
            writeOptionalText(entry, QLatin1String("outputName"), val.toString().trimmed());
        }
    }
    if (!hasValidOverrideMatcher(entry)) {
        return;
    }
    next.deviceOverrides.replace(index, entry);
    setStaged(next);
}

void PointerPageController::removeDeviceOverride(int index)
{
    if (index < 0 || index >= m_staged.deviceOverrides.size()) {
        return;
    }
    PointerState next = m_staged;
    next.deviceOverrides.removeAt(index);
    setStaged(next);
}

int PointerPageController::minAccelSpeedPercent() const noexcept
{
    return static_cast<int>(std::lround(kMinAccelSpeed * 100.0));
}

int PointerPageController::maxAccelSpeedPercent() const noexcept
{
    return static_cast<int>(std::lround(kMaxAccelSpeed * 100.0));
}

int PointerPageController::minScrollFactorPercent() const noexcept
{
    return static_cast<int>(std::lround(kMinScrollFactor * 100.0));
}

int PointerPageController::maxScrollFactorPercent() const noexcept
{
    return static_cast<int>(std::lround(kMaxScrollFactor * 100.0));
}

int PointerPageController::minTabletPressureGammaPercent() const noexcept
{
    return static_cast<int>(std::lround(kMinTabletPressureGamma * 100.0));
}

int PointerPageController::maxTabletPressureGammaPercent() const noexcept
{
    return static_cast<int>(std::lround(kMaxTabletPressureGamma * 100.0));
}

bool PointerPageController::isDirty() const
{
    return m_dirty;
}

bool PointerPageController::supportsReset() const
{
    return true;
}

void PointerPageController::apply()
{
    if (!m_dirty) {
        Q_EMIT applyResult(true, QString());
        return;
    }
    if (!m_store) {
        Q_EMIT applyResult(false, QCoreApplication::translate("phosphor", "Configuration store is unavailable."));
        return;
    }

    QString err;
    const auto write = [this](const PointerState& state, QJsonObject& obj) {
        obj.insert(QLatin1String("middleClickPaste"), state.middleClickPaste);

        QJsonObject mo = obj.value(QLatin1String("mouse")).toObject();
        mo.insert(QLatin1String("accelSpeed"), state.mouseAccelSpeed);
        mo.insert(QLatin1String("accelProfile"), state.mouseAccelProfile);
        mo.insert(QLatin1String("naturalScroll"), state.mouseNaturalScroll);
        mo.insert(QLatin1String("leftHanded"), state.mouseLeftHanded);
        mo.insert(QLatin1String("middleEmulation"), state.mouseMiddleEmulation);
        mo.insert(QLatin1String("scrollFactor"), state.mouseScrollFactor);
        mo.insert(QLatin1String("scrollMethod"), state.mouseScrollMethod);
        mo.insert(QLatin1String("scrollButton"), state.mouseScrollButton);
        mo.insert(QLatin1String("scrollButtonLock"), state.mouseScrollButtonLock);
        obj.insert(QLatin1String("mouse"), mo);

        QJsonObject tp = obj.value(QLatin1String("touchpad")).toObject();
        tp.insert(QLatin1String("tapToClick"), state.touchpadTapToClick);
        tp.insert(QLatin1String("tapAndDrag"), state.touchpadTapAndDrag);
        tp.insert(QLatin1String("tapDragLock"), state.touchpadTapDragLock);
        tp.insert(QLatin1String("tapButtonMap"), state.touchpadTapButtonMap);
        tp.insert(QLatin1String("naturalScroll"), state.touchpadNaturalScroll);
        tp.insert(QLatin1String("disableWhileTyping"), state.touchpadDisableWhileTyping);
        tp.insert(QLatin1String("leftHanded"), state.touchpadLeftHanded);
        tp.insert(QLatin1String("middleEmulation"), state.touchpadMiddleEmulation);
        tp.insert(QLatin1String("scrollMethod"), state.touchpadScrollMethod);
        tp.insert(QLatin1String("clickMethod"), state.touchpadClickMethod);
        tp.insert(QLatin1String("accelProfile"), state.touchpadAccelProfile);
        tp.insert(QLatin1String("accelSpeed"), state.touchpadAccelSpeed);
        tp.insert(QLatin1String("scrollFactor"), state.touchpadScrollFactor);
        tp.insert(QLatin1String("sendEventsMode"), state.touchpadSendEventsMode);
        obj.insert(QLatin1String("touchpad"), tp);

        QJsonObject trk = obj.value(QLatin1String("trackpoint")).toObject();
        trk.insert(QLatin1String("accelSpeed"), state.trackpointAccelSpeed);
        trk.insert(QLatin1String("accelProfile"), state.trackpointAccelProfile);
        trk.insert(QLatin1String("naturalScroll"), state.trackpointNaturalScroll);
        trk.insert(QLatin1String("scrollFactor"), state.trackpointScrollFactor);
        trk.insert(QLatin1String("scrollButton"), state.trackpointScrollButton);
        trk.insert(QLatin1String("scrollButtonLock"), state.trackpointScrollButtonLock);
        obj.insert(QLatin1String("trackpoint"), trk);

        QJsonObject tab = obj.value(QLatin1String("tablet")).toObject();
        writeOptionalText(tab, QLatin1String("outputName"), state.tabletOutputName);
        tab.insert(QLatin1String("leftHanded"), state.tabletLeftHanded);
        tab.insert(QLatin1String("rotationDegrees"), state.tabletRotationDegrees);
        tab.insert(QLatin1String("relativeMode"), state.tabletRelativeMode);
        tab.insert(QLatin1String("regionX"), state.tabletRegionX);
        tab.insert(QLatin1String("regionY"), state.tabletRegionY);
        tab.insert(QLatin1String("regionW"), state.tabletRegionW);
        tab.insert(QLatin1String("regionH"), state.tabletRegionH);
        tab.insert(QLatin1String("pressureMin"), state.tabletPressureMin);
        tab.insert(QLatin1String("pressureMax"), state.tabletPressureMax);
        tab.insert(QLatin1String("pressureGamma"), state.tabletPressureGamma);
        obj.insert(QLatin1String("tablet"), tab);

        QJsonObject touch = obj.value(QLatin1String("touch")).toObject();
        writeOptionalText(touch, QLatin1String("outputName"), state.touchOutputName);
        if (touch.isEmpty()) {
            obj.remove(QLatin1String("touch"));
        } else {
            obj.insert(QLatin1String("touch"), touch);
        }

        const QJsonArray devices = withEntries(
            obj.value(QLatin1String("devices")).toArray(), m_saved.deviceOverrides, state.deviceOverrides,
            [](const QJsonValue& device) {
                return hasValidOverrideMatcher(device.toObject());
            },
            [](const QJsonValue& device) {
                const QJsonObject keys = device.toObject();
                return QStringList{keys.value(QLatin1String("matchName")).toString().trimmed(),
                                   keys.value(QLatin1String("vendorId")).toVariant().toString(),
                                   keys.value(QLatin1String("productId")).toVariant().toString()}
                    .join(QLatin1Char('\n'));
            });
        if (devices.isEmpty()) {
            obj.remove(QLatin1String("devices"));
        } else {
            obj.insert(QLatin1String("devices"), devices);
        }
    };
    if (!m_store->saveSection(QStringLiteral("input"), m_saved, m_staged, write, err)) {
        Q_EMIT applyResult(false, err);
        return;
    }

    m_saved = m_staged;
    updateDirty();
    Q_EMIT applyResult(true, QString());
}

void PointerPageController::discard()
{
    PointerState reloaded;
    QString err;
    if (!loadFromStore(reloaded, err)) {
        Q_EMIT discardResult(false, err);
        return;
    }
    m_saved = reloaded;
    setStaged(m_saved);
    Q_EMIT discardResult(true, QString());
}

void PointerPageController::resetToDefaults()
{
    setStaged(PointerState{});
}

bool PointerPageController::loadFromStore(PointerState& outState, QString& errorOut) const
{
    outState = PointerState{};
    if (!m_store) {
        errorOut = QCoreApplication::translate("phosphor", "Configuration store is unavailable.");
        return false;
    }
    QJsonObject obj;
    if (!m_store->readSectionObject(QStringLiteral("input"), obj, errorOut)) {
        return false;
    }
    if (obj.contains(QLatin1String("middleClickPaste"))) {
        outState.middleClickPaste = obj.value(QLatin1String("middleClickPaste")).toBool(true);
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
        outState.mouseScrollButton = wholeNumber(mo.value(QLatin1String("scrollButton")), 0, kMaxScrollButton, 0);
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
            wholeNumber(trk.value(QLatin1String("scrollButton")), 0, kMaxScrollButton, 274);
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

QString PointerPageController::normalizeAccelProfile(const QString& profile)
{
    const QString lower = profile.trimmed().toLower();
    if (lower == QLatin1String("flat")) {
        return lower;
    }
    return QStringLiteral("adaptive");
}

QString PointerPageController::normalizeScrollMethod(const QString& method, const QString& fallback)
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

QString PointerPageController::normalizeClickMethod(const QString& method)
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

QString PointerPageController::normalizeTapButtonMap(const QString& map)
{
    const QString lower = map.trimmed().toLower();
    if (lower == QLatin1String("lmr")) {
        return lower;
    }
    return QStringLiteral("lrm");
}

QString PointerPageController::normalizeSendEventsMode(const QString& mode)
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

void PointerPageController::setStaged(const PointerState& next)
{
    if (m_staged == next) {
        updateDirty();
        return;
    }
    const bool overridesChanged = (m_staged.deviceOverrides != next.deviceOverrides);
    m_staged = next;
    updateDirty();
    Q_EMIT valuesChanged();
    if (overridesChanged) {
        Q_EMIT deviceOverridesChanged();
    }
}

void PointerPageController::updateDirty()
{
    const bool nextDirty = !(m_staged == m_saved);
    if (m_dirty == nextDirty) {
        return;
    }
    m_dirty = nextDirty;
    Q_EMIT dirtyChanged();
}

} // namespace Phosphor::ControlModule
