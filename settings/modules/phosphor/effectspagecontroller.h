// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorControl/PageController.h>

#include <QPointer>
#include <QVariantMap>

namespace Phosphor::ControlModule {

class PhosphorConfigStore;
class PhosphorIpcBridge;

/**
 * Controller for the Compositor Effects page (`phosphor:effects`).
 *
 * Stages the `effects` section of config.json, pushes live updates via
 * `effects.setAnimations`, `effects.setBlur`, `effects.setWobbly`, and
 * `config.reload`, and reads live shader-pack counts via `effects.status`.
 */
class EffectsPageController final : public PhosphorControl::PageController
{
    Q_OBJECT
    Q_PROPERTY(bool animationsEnabled READ animationsEnabled WRITE setAnimationsEnabled NOTIFY valuesChanged)
    Q_PROPERTY(bool blurEnabled READ blurEnabled WRITE setBlurEnabled NOTIFY valuesChanged)
    Q_PROPERTY(int blurRadiusPx READ blurRadiusPx WRITE setBlurRadiusPx NOTIFY valuesChanged)
    Q_PROPERTY(double blurStrength READ blurStrength WRITE setBlurStrength NOTIFY valuesChanged)
    Q_PROPERTY(double blurNoise READ blurNoise WRITE setBlurNoise NOTIFY valuesChanged)
    Q_PROPERTY(double blurBrightness READ blurBrightness WRITE setBlurBrightness NOTIFY valuesChanged)
    Q_PROPERTY(double blurContrast READ blurContrast WRITE setBlurContrast NOTIFY valuesChanged)
    Q_PROPERTY(double blurSaturation READ blurSaturation WRITE setBlurSaturation NOTIFY valuesChanged)
    Q_PROPERTY(bool analyticShadows READ analyticShadows WRITE setAnalyticShadows NOTIFY valuesChanged)
    Q_PROPERTY(bool wobblyEnabled READ wobblyEnabled WRITE setWobblyEnabled NOTIFY valuesChanged)
    Q_PROPERTY(double wobblyStiffness READ wobblyStiffness WRITE setWobblyStiffness NOTIFY valuesChanged)
    Q_PROPERTY(double wobblyDrag READ wobblyDrag WRITE setWobblyDrag NOTIFY valuesChanged)
    Q_PROPERTY(int layoutTransitionMs READ layoutTransitionMs WRITE setLayoutTransitionMs NOTIFY valuesChanged)
    Q_PROPERTY(int workspaceSwitchMs READ workspaceSwitchMs WRITE setWorkspaceSwitchMs NOTIFY valuesChanged)
    Q_PROPERTY(int windowAnimMs READ windowAnimMs WRITE setWindowAnimMs NOTIFY valuesChanged)
    Q_PROPERTY(QVariantMap liveStatus READ liveStatus NOTIFY liveStatusChanged)
    Q_PROPERTY(int minBlurRadiusPx READ minBlurRadiusPx CONSTANT)
    Q_PROPERTY(int maxBlurRadiusPx READ maxBlurRadiusPx CONSTANT)
    Q_PROPERTY(int minBlurStrengthPercent READ minBlurStrengthPercent CONSTANT)
    Q_PROPERTY(int maxBlurStrengthPercent READ maxBlurStrengthPercent CONSTANT)
    Q_PROPERTY(int minBlurNoisePercent READ minBlurNoisePercent CONSTANT)
    Q_PROPERTY(int maxBlurNoisePercent READ maxBlurNoisePercent CONSTANT)
    Q_PROPERTY(int minBlurBrightnessPercent READ minBlurBrightnessPercent CONSTANT)
    Q_PROPERTY(int maxBlurBrightnessPercent READ maxBlurBrightnessPercent CONSTANT)
    Q_PROPERTY(int minBlurContrastPercent READ minBlurContrastPercent CONSTANT)
    Q_PROPERTY(int maxBlurContrastPercent READ maxBlurContrastPercent CONSTANT)
    Q_PROPERTY(int minBlurSaturationPercent READ minBlurSaturationPercent CONSTANT)
    Q_PROPERTY(int maxBlurSaturationPercent READ maxBlurSaturationPercent CONSTANT)
    Q_PROPERTY(int minWobblyStiffnessPercent READ minWobblyStiffnessPercent CONSTANT)
    Q_PROPERTY(int maxWobblyStiffnessPercent READ maxWobblyStiffnessPercent CONSTANT)
    Q_PROPERTY(int minWobblyDragPercent READ minWobblyDragPercent CONSTANT)
    Q_PROPERTY(int maxWobblyDragPercent READ maxWobblyDragPercent CONSTANT)
    Q_PROPERTY(int minAnimationDurationMs READ minAnimationDurationMs CONSTANT)
    Q_PROPERTY(int maxAnimationDurationMs READ maxAnimationDurationMs CONSTANT)

public:
    EffectsPageController(const QString& id, PhosphorConfigStore* store, PhosphorIpcBridge* ipc,
                          QObject* parent = nullptr);

    [[nodiscard]] bool animationsEnabled() const noexcept;
    void setAnimationsEnabled(bool enabled);

    [[nodiscard]] bool blurEnabled() const noexcept;
    void setBlurEnabled(bool enabled);

    [[nodiscard]] int blurRadiusPx() const noexcept;
    void setBlurRadiusPx(int radiusPx);

    [[nodiscard]] double blurStrength() const noexcept;
    void setBlurStrength(double strength);

    [[nodiscard]] double blurNoise() const noexcept;
    void setBlurNoise(double noise);

    [[nodiscard]] double blurBrightness() const noexcept;
    void setBlurBrightness(double brightness);

    [[nodiscard]] double blurContrast() const noexcept;
    void setBlurContrast(double contrast);

    [[nodiscard]] double blurSaturation() const noexcept;
    void setBlurSaturation(double saturation);

    [[nodiscard]] bool analyticShadows() const noexcept;
    void setAnalyticShadows(bool enabled);

    [[nodiscard]] bool wobblyEnabled() const noexcept;
    void setWobblyEnabled(bool enabled);

    [[nodiscard]] double wobblyStiffness() const noexcept;
    void setWobblyStiffness(double stiffness);

    [[nodiscard]] double wobblyDrag() const noexcept;
    void setWobblyDrag(double drag);

    [[nodiscard]] int layoutTransitionMs() const noexcept;
    void setLayoutTransitionMs(int ms);

    [[nodiscard]] int workspaceSwitchMs() const noexcept;
    void setWorkspaceSwitchMs(int ms);

    [[nodiscard]] int windowAnimMs() const noexcept;
    void setWindowAnimMs(int ms);

    [[nodiscard]] QVariantMap liveStatus() const;

    [[nodiscard]] int minBlurRadiusPx() const noexcept;
    [[nodiscard]] int maxBlurRadiusPx() const noexcept;
    [[nodiscard]] int minBlurStrengthPercent() const noexcept;
    [[nodiscard]] int maxBlurStrengthPercent() const noexcept;
    [[nodiscard]] int minBlurNoisePercent() const noexcept;
    [[nodiscard]] int maxBlurNoisePercent() const noexcept;
    [[nodiscard]] int minBlurBrightnessPercent() const noexcept;
    [[nodiscard]] int maxBlurBrightnessPercent() const noexcept;
    [[nodiscard]] int minBlurContrastPercent() const noexcept;
    [[nodiscard]] int maxBlurContrastPercent() const noexcept;
    [[nodiscard]] int minBlurSaturationPercent() const noexcept;
    [[nodiscard]] int maxBlurSaturationPercent() const noexcept;
    [[nodiscard]] int minWobblyStiffnessPercent() const noexcept;
    [[nodiscard]] int maxWobblyStiffnessPercent() const noexcept;
    [[nodiscard]] int minWobblyDragPercent() const noexcept;
    [[nodiscard]] int maxWobblyDragPercent() const noexcept;
    [[nodiscard]] int minAnimationDurationMs() const noexcept;
    [[nodiscard]] int maxAnimationDurationMs() const noexcept;

    Q_INVOKABLE void refreshStatus();

    [[nodiscard]] bool isDirty() const override;
    [[nodiscard]] bool supportsReset() const override;

public Q_SLOTS:
    void apply() override;
    void discard() override;
    void resetToDefaults() override;

Q_SIGNALS:
    void valuesChanged();
    void liveStatusChanged();

private:
    struct EffectsState
    {
        bool animationsEnabled = true;
        bool blurEnabled = true;
        int blurRadiusPx = 12;
        double blurStrength = 1.0;
        double blurNoise = 0.0;
        double blurBrightness = 1.0;
        double blurContrast = 1.0;
        double blurSaturation = 1.0;
        bool analyticShadows = true;
        bool wobblyEnabled = false;
        double wobblyStiffness = 0.15;
        double wobblyDrag = 0.80;
        int layoutTransitionMs = 200;
        int workspaceSwitchMs = 250;
        int windowAnimMs = 180;

        bool operator==(const EffectsState& other) const noexcept;
    };

    [[nodiscard]] bool loadFromStore(EffectsState& outState, QString& errorOut) const;
    void setStaged(const EffectsState& next);
    void updateDirty();

    QPointer<PhosphorConfigStore> m_store;
    QPointer<PhosphorIpcBridge> m_ipc;
    EffectsState m_saved;
    EffectsState m_staged;
    QVariantMap m_liveStatus;
    quint64 m_statusGen = 0;
    bool m_dirty = false;
};

} // namespace Phosphor::ControlModule
