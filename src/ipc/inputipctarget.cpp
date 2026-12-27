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
{
}

QVariantList InputIpcTarget::devices()
{
    QVariantList out;
    if (!requireCompositor()) {
        return out;
    }
    const IBackend* const backend = m_compositor->backend();
    if (!backend) {
        return out;
    }
    const std::vector<InputDeviceInfo> list = backend->listInputDevices();
    out.reserve(static_cast<qsizetype>(list.size()));
    for (const InputDeviceInfo& dev : list) {
        QVariantMap m;
        m.insert(QStringLiteral("sysname"), QString::fromStdString(dev.sysname));
        m.insert(QStringLiteral("name"), QString::fromStdString(dev.name));
        m.insert(QStringLiteral("type"), QString::fromStdString(dev.type));
        m.insert(QStringLiteral("vendorId"), static_cast<int>(dev.vendorId));
        m.insert(QStringLiteral("productId"), static_cast<int>(dev.productId));
        m.insert(QStringLiteral("hasPointer"), dev.hasPointer);
        m.insert(QStringLiteral("hasKeyboard"), dev.hasKeyboard);
        m.insert(QStringLiteral("hasTouch"), dev.hasTouch);
        m.insert(QStringLiteral("hasTablet"), dev.hasTablet);
        m.insert(QStringLiteral("hasGesture"), dev.hasGesture);
        out.append(m);
    }
    return out;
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

QVariantMap InputIpcTarget::status()
{
    QVariantMap out;
    if (!requireCompositor()) {
        return out;
    }
    const InputManager& inp = m_compositor->input();
    const XkbModifierWireState wire = inp.keymap().wireState();
    const std::uint32_t count = inp.keymap().layoutCount();
    const CursorConfig& cur = inp.cursorConfig();
    const FocusConfig& foc = inp.focusConfig();

    QStringList layouts;
    layouts.reserve(static_cast<qsizetype>(count));
    for (std::uint32_t i = 0; i < count; ++i) {
        layouts.append(QString::fromStdString(inp.keymap().layoutName(i)));
    }

    out.insert(QStringLiteral("layoutIndex"), static_cast<int>(wire.group));
    out.insert(QStringLiteral("layoutCount"), static_cast<int>(count));
    out.insert(QStringLiteral("layoutName"), QString::fromStdString(inp.keymap().layoutName(wire.group)));
    out.insert(QStringLiteral("layouts"), layouts);
    out.insert(QStringLiteral("pointerX"), inp.pointerX());
    out.insert(QStringLiteral("pointerY"), inp.pointerY());
    out.insert(QStringLiteral("cursorTheme"), QString::fromStdString(m_compositor->effectiveCursorTheme()));
    out.insert(QStringLiteral("cursorSize"), m_compositor->effectiveCursorBaseSize());
    out.insert(QStringLiteral("cursorHiddenByTyping"), m_compositor->isCursorHiddenByTyping());
    out.insert(QStringLiteral("cursorHiddenByInactivity"), m_compositor->isCursorHiddenByInactivity());
    out.insert(QStringLiteral("cursorHardwarePolicy"),
               QString::fromLatin1(hardwareCursorPolicyName(cur.hardwarePolicy)));
    out.insert(QStringLiteral("middleClickPaste"), foc.middleClickPaste);
    out.insert(QStringLiteral("focusStealingPrevention"),
               QString::fromLatin1(focusStealingPreventionName(foc.focusStealingPrevention)));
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
    if (m_compositor->setKeyboardLayout(static_cast<std::uint32_t>(group))) {
        tellLayout();
    }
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
    const bool changed = m_compositor->stepKeyboardLayout(step);
    if (changed) {
        tellLayout();
    }
    return {{QStringLiteral("changed"), changed}};
}

void InputIpcTarget::tellLayout()
{
    const XkbKeymapState& keymap = m_compositor->input().keymap();
    const std::uint32_t group = keymap.wireState().group;
    const QVariantMap layout{
        {QStringLiteral("index"), static_cast<int>(group)},
        {QStringLiteral("name"), QString::fromStdString(keymap.layoutName(group))},
    };
    Q_EMIT layoutChanged(layout);
    if (m_router) {
        m_router->broadcastEvent(QStringLiteral("input"), QStringLiteral("layoutChanged"),
                                 QJsonArray{QJsonObject::fromVariantMap(layout)});
    }
}

} // namespace Phosphor
