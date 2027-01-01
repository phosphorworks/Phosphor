// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorControl/PageController.h>

#include <QPointer>
#include <QString>

namespace Phosphor::ControlModule {

class PhosphorConfigStore;

/**
 * Controller for the Accessibility page (`phosphor:accessibility`).
 *
 * Stages the `accessibility` section of config.json (`zoom`, `zoomStep`,
 * `zoomTracking`, `followPointer`, `invertColors`, `grayscale`, `reducedMotion`).
 */
class AccessibilityPageController final : public PhosphorControl::PageController
{
    Q_OBJECT
    Q_PROPERTY(double zoomFactor READ zoomFactor WRITE setZoomFactor NOTIFY valuesChanged)
    Q_PROPERTY(double zoomStep READ zoomStep WRITE setZoomStep NOTIFY valuesChanged)
    Q_PROPERTY(QString pointerTracking READ pointerTracking WRITE setPointerTracking NOTIFY valuesChanged)
    Q_PROPERTY(QString colorFilter READ colorFilter WRITE setColorFilter NOTIFY valuesChanged)
    Q_PROPERTY(bool reducedMotion READ reducedMotion WRITE setReducedMotion NOTIFY valuesChanged)
    Q_PROPERTY(double minZoomFactor READ minZoomFactor CONSTANT)
    Q_PROPERTY(double maxZoomFactor READ maxZoomFactor CONSTANT)
    Q_PROPERTY(double minZoomStep READ minZoomStep CONSTANT)
    Q_PROPERTY(double maxZoomStep READ maxZoomStep CONSTANT)

public:
    AccessibilityPageController(const QString& id, PhosphorConfigStore* store, QObject* parent = nullptr);

    [[nodiscard]] double zoomFactor() const noexcept;
    void setZoomFactor(double factor);

    [[nodiscard]] double zoomStep() const noexcept;
    void setZoomStep(double step);

    /// How the zoomed view follows the pointer: `centered`, `proportional`, `push` or `off`. `off` is
    /// `followPointer`, and the file keeps the `zoomTracking` of before.
    [[nodiscard]] QString pointerTracking() const;
    void setPointerTracking(const QString& tracking);

    /// `none`, `grayscale`, `inverted` or `invertedGrayscale`, for the keys `invertColors` and `grayscale`
    [[nodiscard]] QString colorFilter() const;
    void setColorFilter(const QString& filter);

    [[nodiscard]] bool reducedMotion() const noexcept;
    void setReducedMotion(bool reduced);

    [[nodiscard]] double minZoomFactor() const noexcept;
    [[nodiscard]] double maxZoomFactor() const noexcept;
    [[nodiscard]] double minZoomStep() const noexcept;
    [[nodiscard]] double maxZoomStep() const noexcept;

    [[nodiscard]] bool isDirty() const override;
    [[nodiscard]] bool supportsReset() const override;

public Q_SLOTS:
    void apply() override;
    void discard() override;
    void resetToDefaults() override;

Q_SIGNALS:
    void valuesChanged();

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
    AccessibilityConfigState m_saved;
    AccessibilityConfigState m_staged;
    bool m_dirty = false;
};

} // namespace Phosphor::ControlModule
