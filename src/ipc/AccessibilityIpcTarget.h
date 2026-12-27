// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <ipc/IpcTargetContext.h>
#include <ipc/StateEvent.h>

#include <core/AccessibilityState.h>

#include <QObject>
#include <QString>
#include <QVariantMap>

namespace PhosphorIpc {
class IpcRouter;
} // namespace PhosphorIpc

namespace Phosphor {

class Compositor;

/**
 * @brief IPC target registered under "accessibility" (Phase 13c).
 *
 * Exposes live controls for output magnification, pointer tracking mode,
 * color inversion, and grayscale filtering, and reports input-method status.
 */
class AccessibilityIpcTarget final : public QObject, protected IpcTargetContext
{
    Q_OBJECT

public:
    AccessibilityIpcTarget(Compositor* compositor, PhosphorIpc::IpcRouter* router, QObject* parent = nullptr);
    ~AccessibilityIpcTarget() override;

    Q_INVOKABLE QVariantMap status();
    Q_INVOKABLE bool setZoom(double factor);
    Q_INVOKABLE bool zoomIn();
    Q_INVOKABLE bool zoomOut();
    Q_INVOKABLE bool resetZoom();
    Q_INVOKABLE bool setZoomStep(double step);
    Q_INVOKABLE bool setZoomTracking(const QString& mode);
    Q_INVOKABLE bool setZoomCenter(double centerX, double centerY);
    Q_INVOKABLE bool setFollowPointer(bool follow);
    Q_INVOKABLE bool setInvertColors(bool enabled);
    Q_INVOKABLE bool setGrayscale(bool enabled);
    Q_INVOKABLE bool setReducedMotion(bool enabled);

Q_SIGNALS:
    void changed(const QVariantMap& status);

private:
    /// All of status() but the input method.
    [[nodiscard]] QVariantMap describeFilters() const;
    static void handleAccessibilityChanged(void* userData, const AccessibilityState& state);

    PhosphorIpc::IpcRouter* m_router = nullptr;
    StateEvent m_changed;
};

} // namespace Phosphor
