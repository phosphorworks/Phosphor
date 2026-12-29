// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <ipc/InputIpcTarget.h>

#include <backend/IBackend.h>
#include <core/Compositor.h>
#include <core/CursorTheme.h>
#include <core/Input.h>

#include <PhosphorIpc/IpcRouter.h>

#include <QJsonArray>
#include <QJsonObject>

namespace Phosphor {

InputIpcTarget::InputIpcTarget(Compositor* compositor, PhosphorIpc::IpcRouter* router, QObject* parent)
    : QObject(parent)
    , IpcTargetContext(compositor)
    , m_router(router)
    , m_layout(
          this,
          [this]() {
              return describeLayout();
          },
          [this](const QVariantMap&, const QVariantMap& layout) {
              Q_EMIT layoutChanged(layout);
              if (m_router) {
                  m_router->broadcastEvent(QStringLiteral("input"), QStringLiteral("layoutChanged"),
                                           QJsonArray{QJsonObject::fromVariantMap(layout)});
              }
          })
    , m_settings(
          this,
          [this]() {
              return describeSettings();
          },
          [this](const QVariantMap&, const QVariantMap&) {
              const QVariantMap now = status();
              Q_EMIT statusChanged(now);
              if (m_router) {
                  m_router->broadcastEvent(QStringLiteral("input"), QStringLiteral("statusChanged"),
                                           QJsonArray{QJsonObject::fromVariantMap(now)});
              }
          })
    , m_devices(
          this,
          [this]() {
              return describeDevices();
          },
          [this](const QVariantMap& before, const QVariantMap& now) {
              tellDevices(before, now);
          })
{
    if (!m_compositor) {
        return;
    }
    m_compositor->setStateObserver(StatePart::KeyboardLayout, {this, [](void* userData) {
                                                                   auto* const self =
                                                                       static_cast<InputIpcTarget*>(userData);
                                                                   self->m_layout.check();
                                                                   // A new keymap has other layouts.
                                                                   self->m_settings.check();
                                                               }});
    m_compositor->setStateObserver(StatePart::Input, {this, [](void* userData) {
                                                          static_cast<InputIpcTarget*>(userData)->m_settings.check();
                                                      }});
    m_compositor->setStateObserver(StatePart::InputDevices,
                                   {this, [](void* userData) {
                                        static_cast<InputIpcTarget*>(userData)->m_devices.check();
                                    }});
}

InputIpcTarget::~InputIpcTarget()
{
    if (m_compositor) {
        m_compositor->setStateObserver(StatePart::KeyboardLayout, {});
        m_compositor->setStateObserver(StatePart::Input, {});
        m_compositor->setStateObserver(StatePart::InputDevices, {});
    }
}

namespace {

/// The settings that count for the device, with the names of the configuration
[[nodiscard]] QVariantMap describeDeviceSettings(const InputDeviceInfo& dev, const InputDeviceConfigs& configs)
{
    const InputDeviceOverride settings = inputDeviceSettings(configs, dev.type, dev.name, dev.vendorId, dev.productId);
    QVariantMap out;
    const auto put = [&out](const char* name, const auto& value) {
        if (value) {
            out.insert(QString::fromLatin1(name), *value);
        }
    };
    const auto putWord = [&out](const char* name, const auto& value, auto nameOf) {
        if (value) {
            out.insert(QString::fromLatin1(name), QString::fromLatin1(nameOf(*value)));
        }
    };
    put("accelSpeed", settings.accelSpeed);
    putWord("accelProfile", settings.accelProfile, &accelProfileName);
    put("naturalScroll", settings.naturalScroll);
    put("leftHanded", settings.leftHanded);
    put("middleEmulation", settings.middleEmulation);
    put("scrollFactor", settings.scrollFactor);
    putWord("scrollMethod", settings.scrollMethod, &scrollMethodName);
    put("scrollButton", settings.scrollButton);
    put("scrollButtonLock", settings.scrollButtonLock);
    put("tapToClick", settings.tapToClick);
    put("disableWhileTyping", settings.disableWhileTyping);
    putWord("sendEventsMode", settings.sendEventsMode, &sendEventsModeName);
    if (dev.type == "touchpad") {
        const TouchpadConfig& touchpad = configs.touchpad;
        out.insert(QStringLiteral("tapAndDrag"), touchpad.tapAndDrag);
        out.insert(QStringLiteral("tapDragLock"), touchpad.tapDragLock);
        out.insert(QStringLiteral("tapButtonMap"), QString::fromLatin1(tapButtonMapName(touchpad.tapButtonMap)));
        out.insert(QStringLiteral("clickMethod"), QString::fromLatin1(clickMethodName(touchpad.clickMethod)));
    } else if (dev.type == "tablet") {
        const TabletConfig& tablet = configs.tablet;
        out.insert(QStringLiteral("outputName"),
                   QString::fromStdString(settings.outputName.value_or(tablet.outputName)));
        out.insert(QStringLiteral("rotationDegrees"), tablet.rotationDegrees);
        out.insert(QStringLiteral("relativeMode"), tablet.relativeMode);
        out.insert(QStringLiteral("hasCalibrationMatrix"), settings.calibrationMatrix.has_value());
        if (settings.calibrationMatrix.has_value()) {
            QVariantList mat;
            mat.reserve(6);
            for (float f : *settings.calibrationMatrix) {
                mat.append(static_cast<double>(f));
            }
            out.insert(QStringLiteral("calibrationMatrix"), mat);
        }
    } else if (dev.type == "touch") {
        const TouchConfig& touch = configs.touch;
        out.insert(QStringLiteral("outputName"),
                   QString::fromStdString(settings.outputName.value_or(touch.outputName)));
        out.insert(QStringLiteral("hasCalibrationMatrix"), settings.calibrationMatrix.has_value());
        if (settings.calibrationMatrix.has_value()) {
            QVariantList mat;
            mat.reserve(6);
            for (float f : *settings.calibrationMatrix) {
                mat.append(static_cast<double>(f));
            }
            out.insert(QStringLiteral("calibrationMatrix"), mat);
        }
    }
    return out;
}

[[nodiscard]] QVariantMap describeDevice(const InputDeviceInfo& dev, const InputDeviceConfigs& configs)
{
    return {
        {QStringLiteral("sysname"), QString::fromStdString(dev.sysname)},
        {QStringLiteral("name"), QString::fromStdString(dev.name)},
        {QStringLiteral("type"), QString::fromStdString(dev.type)},
        {QStringLiteral("vendorId"), static_cast<int>(dev.vendorId)},
        {QStringLiteral("productId"), static_cast<int>(dev.productId)},
        {QStringLiteral("hasPointer"), dev.hasPointer},
        {QStringLiteral("hasKeyboard"), dev.hasKeyboard},
        {QStringLiteral("hasTouch"), dev.hasTouch},
        {QStringLiteral("hasTablet"), dev.hasTablet},
        {QStringLiteral("hasGesture"), dev.hasGesture},
        {QStringLiteral("settings"), describeDeviceSettings(dev, configs)},
    };
}

} // namespace

QVariantList InputIpcTarget::devices()
{
    QVariantList out;
    if (!requireCompositor()) {
        return out;
    }
    if (const IBackend* const backend = m_compositor->backend()) {
        for (const InputDeviceInfo& dev : backend->listInputDevices()) {
            out.append(describeDevice(dev, m_compositor->input().inputDeviceConfigs()));
        }
    }
    return out;
}

QVariantMap InputIpcTarget::describeDevices() const
{
    QVariantMap out;
    if (const IBackend* const backend = m_compositor ? m_compositor->backend() : nullptr) {
        for (const InputDeviceInfo& dev : backend->listInputDevices()) {
            out.insert(QString::fromStdString(dev.sysname),
                       describeDevice(dev, m_compositor->input().inputDeviceConfigs()));
        }
    }
    return out;
}

void InputIpcTarget::tellDevices(const QVariantMap& before, const QVariantMap& now)
{
    // A device with other settings is the same one. config.changed tells of those.
    const auto isSame = [](const QVariant& a, const QVariant& b) {
        QVariantMap first = a.toMap();
        QVariantMap second = b.toMap();
        first.remove(QStringLiteral("settings"));
        second.remove(QStringLiteral("settings"));
        return first == second;
    };
    // Another device can get the sysname of one that went away in the same turn. It is a new device then.
    for (const auto& [sysname, device] : before.asKeyValueRange()) {
        if (isSame(now.value(sysname), device)) {
            continue;
        }
        const QVariantMap removed{{QStringLiteral("id"), sysname},
                                  {QStringLiteral("name"), device.toMap().value(QStringLiteral("name"))}};
        Q_EMIT deviceRemoved(removed);
        if (m_router) {
            m_router->broadcastEvent(QStringLiteral("input"), QStringLiteral("deviceRemoved"),
                                     QJsonArray{QJsonObject::fromVariantMap(removed)});
        }
    }
    for (const auto& [sysname, device] : now.asKeyValueRange()) {
        if (isSame(before.value(sysname), device)) {
            continue;
        }
        const QVariantMap added = device.toMap();
        Q_EMIT deviceAdded(added);
        if (m_router) {
            m_router->broadcastEvent(QStringLiteral("input"), QStringLiteral("deviceAdded"),
                                     QJsonArray{QJsonObject::fromVariantMap(added)});
        }
    }
}

QStringList InputIpcTarget::cursorThemes()
{
    const std::vector<std::string> themes = discoverCursorThemes();
    QStringList out;
    out.reserve(static_cast<qsizetype>(themes.size()));
    for (const std::string& t : themes) {
        out.append(QString::fromStdString(t));
    }
    return out;
}

QVariantMap InputIpcTarget::describeLayout() const
{
    if (!m_compositor) {
        return {};
    }
    const XkbKeymapState& keymap = m_compositor->input().keymap();
    const std::uint32_t group = keymap.wireState().group;
    return {
        {QStringLiteral("index"), static_cast<int>(group)},
        {QStringLiteral("name"), QString::fromStdString(keymap.layoutName(group))},
    };
}

QVariantMap InputIpcTarget::describeSettings() const
{
    if (!m_compositor) {
        return {};
    }
    const InputManager& inp = m_compositor->input();
    const std::uint32_t count = inp.keymap().layoutCount();
    QStringList layouts;
    layouts.reserve(static_cast<qsizetype>(count));
    for (std::uint32_t i = 0; i < count; ++i) {
        layouts.append(QString::fromStdString(inp.keymap().layoutName(i)));
    }
    const FocusConfig& foc = inp.focusConfig();
    const TouchConfig& touchCfg = inp.inputDeviceConfigs().touch;
    QVariantMap touchSummary;
    touchSummary.insert(QStringLiteral("outputName"), QString::fromStdString(touchCfg.outputName));
    touchSummary.insert(QStringLiteral("hasCalibrationMatrix"), touchCfg.hasCalibrationMatrix);
    if (touchCfg.hasCalibrationMatrix) {
        QVariantList mat;
        mat.reserve(6);
        for (float f : touchCfg.calibrationMatrix) {
            mat.append(static_cast<double>(f));
        }
        touchSummary.insert(QStringLiteral("calibrationMatrix"), mat);
    }
    return {
        {QStringLiteral("layoutCount"), static_cast<int>(count)},
        {QStringLiteral("layouts"), layouts},
        {QStringLiteral("cursorTheme"), QString::fromStdString(m_compositor->effectiveCursorTheme())},
        {QStringLiteral("cursorSize"), m_compositor->effectiveCursorBaseSize()},
        {QStringLiteral("cursorHardwarePolicy"),
         QString::fromLatin1(hardwareCursorPolicyName(inp.cursorConfig().hardwarePolicy))},
        {QStringLiteral("middleClickPaste"), foc.middleClickPaste},
        {QStringLiteral("focusStealingPrevention"),
         QString::fromLatin1(focusStealingPreventionName(foc.focusStealingPrevention))},
        {QStringLiteral("touch"), touchSummary},
        {QStringLiteral("hasTouch"), m_compositor->hasTouchCapability()},
        {QStringLiteral("touchDeviceCount"), static_cast<int>(m_compositor->touchDeviceCount())},
    };
}

QVariantMap InputIpcTarget::status()
{
    if (!requireCompositor()) {
        return {};
    }
    const InputManager& inp = m_compositor->input();
    const QVariantMap layout = describeLayout();
    QVariantMap out = describeSettings();
    out.insert(QStringLiteral("layoutIndex"), layout.value(QStringLiteral("index")));
    out.insert(QStringLiteral("layoutName"), layout.value(QStringLiteral("name")));
    out.insert(QStringLiteral("pointerX"), inp.pointerX());
    out.insert(QStringLiteral("pointerY"), inp.pointerY());
    out.insert(QStringLiteral("cursorHiddenByTyping"), m_compositor->isCursorHiddenByTyping());
    out.insert(QStringLiteral("cursorHiddenByInactivity"), m_compositor->isCursorHiddenByInactivity());
    out.insert(QStringLiteral("activeTouchPoints"), static_cast<int>(m_compositor->activeTouchPointCount()));
    return out;
}

bool InputIpcTarget::setLayoutGroup(int group)
{
    if (!requireCompositor()) {
        return false;
    }
    const std::uint32_t count = m_compositor->input().keymap().layoutCount();
    if (group < 0 || static_cast<std::uint32_t>(group) >= count) {
        failArgument(QLatin1StringView("group"), QStringLiteral("Layout group index is out of range"));
        return false;
    }
    (void)m_compositor->setKeyboardLayout(static_cast<std::uint32_t>(group));
    return true;
}

QVariantMap InputIpcTarget::nextLayout()
{
    return stepLayout(1);
}

QVariantMap InputIpcTarget::previousLayout()
{
    return stepLayout(-1);
}

QVariantMap InputIpcTarget::stepLayout(int step)
{
    if (!requireCompositor()) {
        return {};
    }
    return {{QStringLiteral("changed"), m_compositor->stepKeyboardLayout(step)}};
}

} // namespace Phosphor
