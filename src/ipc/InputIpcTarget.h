// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <ipc/IpcTargetContext.h>
#include <ipc/StateEvent.h>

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
    ~InputIpcTarget() override;

    Q_INVOKABLE QVariantList devices();
    Q_INVOKABLE QStringList cursorThemes();
    Q_INVOKABLE QVariantMap status();
    Q_INVOKABLE bool setLayoutGroup(int group);
    Q_INVOKABLE QVariantMap nextLayout();
    Q_INVOKABLE QVariantMap previousLayout();

Q_SIGNALS:
    /// The `index` and the `name` of the active keyboard layout, for each way of change.
    void layoutChanged(const QVariantMap& layout);
    /// All of status(). The layout, the pointer and a cursor that hides are no reason for it.
    void statusChanged(const QVariantMap& status);
    void deviceAdded(const QVariantMap& device);
    /// The `id`, which is the `sysname` that the device had, and the `name`.
    void deviceRemoved(const QVariantMap& device);

private:
    QVariantMap stepLayout(int step);
    [[nodiscard]] QVariantMap describeLayout() const;
    /// The part of status() whose changes statusChanged() tells.
    [[nodiscard]] QVariantMap describeSettings() const;
    /// Each device by its sysname.
    [[nodiscard]] QVariantMap describeDevices() const;
    void tellDevices(const QVariantMap& before, const QVariantMap& now);

    PhosphorIpc::IpcRouter* m_router = nullptr;
    StateEvent m_layout;
    StateEvent m_settings;
    StateEvent m_devices;
};

} // namespace Phosphor
