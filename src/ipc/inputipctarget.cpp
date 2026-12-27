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

[[nodiscard]] QVariantMap describeDevice(const InputDeviceInfo& dev)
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
            out.append(describeDevice(dev));
        }
    }
    return out;
}

QVariantMap InputIpcTarget::describeDevices() const
{
    QVariantMap out;
    if (const IBackend* const backend = m_compositor ? m_compositor->backend() : nullptr) {
        for (const InputDeviceInfo& dev : backend->listInputDevices()) {
            out.insert(QString::fromStdString(dev.sysname), describeDevice(dev));
        }
    }
    return out;
}

void InputIpcTarget::tellDevices(const QVariantMap& before, const QVariantMap& now)
{
    // Another device can get the sysname of one that went away in the same turn. It is a new device then.
    for (const auto& [sysname, device] : before.asKeyValueRange()) {
        if (now.value(sysname) == device) {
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
        if (before.value(sysname) == device) {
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
