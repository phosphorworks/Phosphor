// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorControl/PageController.h>

#include <QPointer>
#include <QString>

namespace Phosphor::ControlModule {

class PhosphorConfigStore;
class PhosphorIpcBridge;

/**
 * Controller for the Accessibility page (`phosphor:accessibility`).
 *
 * Stages the `accessibility` section of config.json (`zoom`, `zoomStep`,
 * `zoomTracking`, `followPointer`, `invertColors`, `grayscale`, `reducedMotion`)
 * and applies changes live via `AccessibilityIpcTarget` and `config.reload`.
 */
class AccessibilityPageController final : public PhosphorControl::PageController
{
    Q_OBJECT
    Q_PROPERTY(bool ipcConnected READ isIpcConnected NOTIFY ipcConnectedChanged)
    Q_PROPERTY(double liveZoomFactor READ liveZoomFactor NOTIFY liveStatusChanged)
    Q_PROPERTY(double zoomFactor READ zoomFactor WRITE setZoomFactor NOTIFY valuesChanged)
    Q_PROPERTY(double zoomStep READ zoomStep WRITE setZoomStep NOTIFY valuesChanged)
    Q_PROPERTY(QString zoomTracking READ zoomTracking WRITE setZoomTracking NOTIFY valuesChanged)
    Q_PROPERTY(bool followPointer READ followPointer WRITE setFollowPointer NOTIFY valuesChanged)
    Q_PROPERTY(bool invertColors READ invertColors WRITE setInvertColors NOTIFY valuesChanged)
    Q_PROPERTY(bool grayscale READ grayscale WRITE setGrayscale NOTIFY valuesChanged)
    Q_PROPERTY(bool reducedMotion READ reducedMotion WRITE setReducedMotion NOTIFY valuesChanged)
    Q_PROPERTY(double minZoomFactor READ minZoomFactor CONSTANT)
    Q_PROPERTY(double maxZoomFactor READ maxZoomFactor CONSTANT)
    Q_PROPERTY(double minZoomStep READ minZoomStep CONSTANT)
    Q_PROPERTY(double maxZoomStep READ maxZoomStep CONSTANT)

public:
    AccessibilityPageController(const QString& id, PhosphorConfigStore* store, PhosphorIpcBridge* ipc,
                                QObject* parent = nullptr);

    [[nodiscard]] bool isIpcConnected() const noexcept;
    [[nodiscard]] double liveZoomFactor() const noexcept;

    [[nodiscard]] double zoomFactor() const noexcept;
    void setZoomFactor(double factor);

    [[nodiscard]] double zoomStep() const noexcept;
    void setZoomStep(double step);

    [[nodiscard]] QString zoomTracking() const;
    void setZoomTracking(const QString& mode);

    [[nodiscard]] bool followPointer() const noexcept;
    void setFollowPointer(bool follow);

    [[nodiscard]] bool invertColors() const noexcept;
    void setInvertColors(bool invert);

    [[nodiscard]] bool grayscale() const noexcept;
    void setGrayscale(bool enabled);

    [[nodiscard]] bool reducedMotion() const noexcept;
    void setReducedMotion(bool reduced);

    [[nodiscard]] double minZoomFactor() const noexcept;
    [[nodiscard]] double maxZoomFactor() const noexcept;
    [[nodiscard]] double minZoomStep() const noexcept;
    [[nodiscard]] double maxZoomStep() const noexcept;

    Q_INVOKABLE void refreshStatus();
    Q_INVOKABLE void resetZoomLive();

    [[nodiscard]] bool isDirty() const override;
    [[nodiscard]] bool supportsReset() const override;

public Q_SLOTS:
    void apply() override;
    void discard() override;
    void resetToDefaults() override;

Q_SIGNALS:
    void ipcConnectedChanged();
    void valuesChanged();
    void liveStatusChanged();

private:
    struct AccessibilityConfigState
    {
        double zoomFactor = 1.0;
        double zoomStep = 0.25;
        QString zoomTracking = QStringLiteral("centered");
        bool followPointer = true;
        bool invertColors = false;
        bool grayscale = false;
        bool reducedMotion = false;

        bool operator==(const AccessibilityConfigState& other) const noexcept;
    };

    [[nodiscard]] bool loadFromStore(AccessibilityConfigState& outState, QString& errorOut) const;
    [[nodiscard]] static QString normalizeTrackingMode(const QString& mode);
    void setStaged(const AccessibilityConfigState& next);
    void updateDirty();

    QPointer<PhosphorConfigStore> m_store;
    QPointer<PhosphorIpcBridge> m_ipc;
    AccessibilityConfigState m_saved;
    AccessibilityConfigState m_staged;
    double m_liveZoomFactor = 1.0;
    quint64 m_statusGen = 0;
    bool m_dirty = false;
};

} // namespace Phosphor::ControlModule
