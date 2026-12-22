// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/GlobalShortcuts.h>

#include <PhosphorIpc/IpcCallContext.h>

#include <QObject>
#include <QPointer>
#include <QString>
#include <QVariantList>
#include <QVariantMap>

#include <cstdint>
#include <string_view>
#include <vector>

namespace PhosphorIpc {
class IpcRouter;
} // namespace PhosphorIpc

namespace Phosphor {

class Compositor;

/**
 * @brief IPC target registered under "shortcuts" (workspace#151).
 *
 * Backs org.freedesktop.impl.portal.GlobalShortcuts by exposing dynamic
 * per-session shortcut registration (`createSession`, `closeSession`, `bind`,
 * `list`, `sessions`) and broadcasting `activated`, `deactivated`, and
 * `shortcutsChanged` events.
 */
class ShortcutsIpcTarget final : public QObject, protected PhosphorIpc::IpcCallContext
{
    Q_OBJECT

public:
    ShortcutsIpcTarget(Compositor* compositor, PhosphorIpc::IpcRouter* router, QObject* parent = nullptr);
    ~ShortcutsIpcTarget() override;

    Q_INVOKABLE bool createSession(const QString& sessionId, const QString& appId = {});
    Q_INVOKABLE bool closeSession(const QString& sessionId);
    Q_INVOKABLE QVariantList bind(const QString& sessionId, const QVariantList& shortcuts);
    Q_INVOKABLE QVariantList list(const QString& sessionId);
    Q_INVOKABLE QVariantList sessions();

Q_SIGNALS:
    void activated(const QVariantMap& event);
    void deactivated(const QVariantMap& event);
    void shortcutsChanged(const QVariantMap& event);

private:
    static void handleActivated(void* userData, std::string_view sessionId, std::string_view shortcutId,
                                std::uint64_t timestampMs);
    static void handleDeactivated(void* userData, std::string_view sessionId, std::string_view shortcutId,
                                  std::uint64_t timestampMs);
    static void handleShortcutsChanged(void* userData, std::string_view sessionId,
                                       const std::vector<GlobalShortcutEntry>& shortcuts);

    Compositor* m_compositor = nullptr;
    QPointer<PhosphorIpc::IpcRouter> m_router;
};

} // namespace Phosphor
