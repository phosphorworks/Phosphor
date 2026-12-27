// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <ipc/IpcTargetContext.h>

#include <QObject>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

namespace PhosphorIpc {
class IpcRouter;
} // namespace PhosphorIpc

namespace Phosphor {

class Compositor;

/**
 * @brief IPC target registered under "input" (workspace#119 Tier 2).
 *
 * Exposes connected libinput devices (`input.devices`), installed XCursor
 * themes (`input.cursorThemes`), runtime keyboard/pointer/cursor status
 * (`input.status`), and live XKB layout switching (`input.setLayoutGroup`,
 * `input.nextLayout`, `input.previousLayout`).
 */
class InputIpcTarget final : public QObject, protected IpcTargetContext
{
    Q_OBJECT

public:
    explicit InputIpcTarget(Compositor* compositor, PhosphorIpc::IpcRouter* router = nullptr,
                            QObject* parent = nullptr);
    ~InputIpcTarget() override = default;

    Q_INVOKABLE QVariantList devices();
    Q_INVOKABLE QStringList cursorThemes();
    Q_INVOKABLE QVariantMap status();
    Q_INVOKABLE bool setLayoutGroup(int group);
    Q_INVOKABLE QVariantMap nextLayout();
    Q_INVOKABLE QVariantMap previousLayout();

Q_SIGNALS:
    /// The `index` and the `name` of the keyboard layout that a function of this target set.
    void layoutChanged(const QVariantMap& layout);

private:
    QVariantMap stepLayout(int step);
    void tellLayout();

    PhosphorIpc::IpcRouter* m_router = nullptr;
};

} // namespace Phosphor
