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
