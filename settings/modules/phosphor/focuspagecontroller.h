// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorControl/PageController.h>

#include <QPointer>
#include <QString>

namespace Phosphor::ControlModule {

class PhosphorConfigStore;

/**
 * Controller for the page Focus (`phosphor:focus`): which window gets the keyboard, in the `input` section of
 * config.json.
 */
class FocusPageController final : public PhosphorControl::PageController
{
    Q_OBJECT
    Q_PROPERTY(QString focusPolicy READ focusPolicy WRITE setFocusPolicy NOTIFY valuesChanged)
    Q_PROPERTY(bool raiseOnClick READ raiseOnClick WRITE setRaiseOnClick NOTIFY valuesChanged)
    Q_PROPERTY(bool raiseOnFocus READ raiseOnFocus WRITE setRaiseOnFocus NOTIFY valuesChanged)
    Q_PROPERTY(bool warpMouseToFocus READ warpMouseToFocus WRITE setWarpMouseToFocus NOTIFY valuesChanged)
    Q_PROPERTY(int focusFollowsMouseDelayMs READ focusFollowsMouseDelayMs WRITE setFocusFollowsMouseDelayMs NOTIFY
                   valuesChanged)
    Q_PROPERTY(double focusFollowsMouseMaxScrollAmount READ focusFollowsMouseMaxScrollAmount WRITE
                   setFocusFollowsMouseMaxScrollAmount NOTIFY valuesChanged)
    Q_PROPERTY(QString focusStealingPrevention READ focusStealingPrevention WRITE setFocusStealingPrevention NOTIFY
                   valuesChanged)
    Q_PROPERTY(int minFfmDelayMs READ minFfmDelayMs CONSTANT)
    Q_PROPERTY(int maxFfmDelayMs READ maxFfmDelayMs CONSTANT)

public:
    FocusPageController(const QString& id, PhosphorConfigStore* store, QObject* parent = nullptr);

    [[nodiscard]] QString focusPolicy() const;
    void setFocusPolicy(const QString& policy);
    [[nodiscard]] bool raiseOnClick() const noexcept;
    void setRaiseOnClick(bool enabled);
    [[nodiscard]] bool raiseOnFocus() const noexcept;
    void setRaiseOnFocus(bool enabled);
    [[nodiscard]] bool warpMouseToFocus() const noexcept;
    void setWarpMouseToFocus(bool enabled);
    [[nodiscard]] int focusFollowsMouseDelayMs() const noexcept;
    void setFocusFollowsMouseDelayMs(int delayMs);
    [[nodiscard]] double focusFollowsMouseMaxScrollAmount() const noexcept;
    void setFocusFollowsMouseMaxScrollAmount(double amount);
    [[nodiscard]] QString focusStealingPrevention() const;
    void setFocusStealingPrevention(const QString& level);
    [[nodiscard]] int minFfmDelayMs() const noexcept;
    [[nodiscard]] int maxFfmDelayMs() const noexcept;

    [[nodiscard]] bool isDirty() const override;
    [[nodiscard]] bool supportsReset() const override;

public Q_SLOTS:
    void apply() override;
    void discard() override;
    void resetToDefaults() override;

Q_SIGNALS:
    void valuesChanged();

private:
    struct FocusState
    {
        QString focusPolicy = QStringLiteral("click");
        bool raiseOnClick = true;
        bool raiseOnFocus = false;
        bool warpMouseToFocus = false;
        int focusFollowsMouseDelayMs = 0;
        double focusFollowsMouseMaxScrollAmount = 0.0;
        QString focusStealingPrevention = QStringLiteral("low");

        bool operator==(const FocusState& other) const = default;
    };

    [[nodiscard]] bool loadFromStore(FocusState& outState, QString& errorOut) const;
    [[nodiscard]] static QString normalizeFocusPolicy(const QString& policy);
    [[nodiscard]] static QString normalizeFocusStealingPrevention(const QString& level);
    void setStaged(const FocusState& next);
    void updateDirty();

    QPointer<PhosphorConfigStore> m_store;
    FocusState m_saved;
    FocusState m_staged;
    bool m_dirty = false;
};

} // namespace Phosphor::ControlModule
