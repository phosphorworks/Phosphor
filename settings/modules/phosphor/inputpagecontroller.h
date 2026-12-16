// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorControl/PageController.h>

#include <QPointer>
#include <QString>

namespace Phosphor::ControlModule {

class PhosphorConfigStore;

/**
 * Controller for the Input page (`phosphor:input`), editing the `input`
 * section of Phosphor's config.json (`focusPolicy`, `raiseOnClick`,
 * `raiseOnFocus`, `xkbLayout`, `xkbVariant`, `xkbOptions`, `repeatRate`,
 * `repeatDelayMs`).
 */
class InputPageController final : public PhosphorControl::PageController
{
    Q_OBJECT
    Q_PROPERTY(QString focusPolicy READ focusPolicy WRITE setFocusPolicy NOTIFY valuesChanged)
    Q_PROPERTY(bool raiseOnClick READ raiseOnClick WRITE setRaiseOnClick NOTIFY valuesChanged)
    Q_PROPERTY(bool raiseOnFocus READ raiseOnFocus WRITE setRaiseOnFocus NOTIFY valuesChanged)
    Q_PROPERTY(QString xkbLayout READ xkbLayout WRITE setXkbLayout NOTIFY valuesChanged)
    Q_PROPERTY(QString xkbVariant READ xkbVariant WRITE setXkbVariant NOTIFY valuesChanged)
    Q_PROPERTY(QString xkbOptions READ xkbOptions WRITE setXkbOptions NOTIFY valuesChanged)
    Q_PROPERTY(int repeatRate READ repeatRate WRITE setRepeatRate NOTIFY valuesChanged)
    Q_PROPERTY(int repeatDelayMs READ repeatDelayMs WRITE setRepeatDelayMs NOTIFY valuesChanged)
    Q_PROPERTY(int minRepeatRate READ minRepeatRate CONSTANT)
    Q_PROPERTY(int maxRepeatRate READ maxRepeatRate CONSTANT)
    Q_PROPERTY(int minRepeatDelayMs READ minRepeatDelayMs CONSTANT)
    Q_PROPERTY(int maxRepeatDelayMs READ maxRepeatDelayMs CONSTANT)

public:
    InputPageController(const QString& id, PhosphorConfigStore* store, QObject* parent = nullptr);

    [[nodiscard]] QString focusPolicy() const;
    void setFocusPolicy(const QString& policy);

    [[nodiscard]] bool raiseOnClick() const noexcept;
    void setRaiseOnClick(bool enabled);

    [[nodiscard]] bool raiseOnFocus() const noexcept;
    void setRaiseOnFocus(bool enabled);

    [[nodiscard]] QString xkbLayout() const;
    void setXkbLayout(const QString& layout);

    [[nodiscard]] QString xkbVariant() const;
    void setXkbVariant(const QString& variant);

    [[nodiscard]] QString xkbOptions() const;
    void setXkbOptions(const QString& options);

    [[nodiscard]] int repeatRate() const noexcept;
    void setRepeatRate(int rate);

    [[nodiscard]] int repeatDelayMs() const noexcept;
    void setRepeatDelayMs(int delayMs);

    [[nodiscard]] int minRepeatRate() const noexcept;
    [[nodiscard]] int maxRepeatRate() const noexcept;
    [[nodiscard]] int minRepeatDelayMs() const noexcept;
    [[nodiscard]] int maxRepeatDelayMs() const noexcept;

    [[nodiscard]] bool isDirty() const override;
    [[nodiscard]] bool supportsReset() const override;

public Q_SLOTS:
    void apply() override;
    void discard() override;
    void resetToDefaults() override;

Q_SIGNALS:
    void valuesChanged();

private:
    struct InputState
    {
        QString focusPolicy = QStringLiteral("click");
        bool raiseOnClick = true;
        bool raiseOnFocus = false;
        QString xkbLayout = QStringLiteral("us");
        QString xkbVariant;
        QString xkbOptions;
        int repeatRate = 25;
        int repeatDelayMs = 600;

        bool operator==(const InputState& other) const = default;
    };

    [[nodiscard]] bool loadFromStore(InputState& outState, QString& errorOut) const;
    [[nodiscard]] static QString normalizeFocusPolicy(const QString& policy);
    void setStaged(const InputState& next);
    void updateDirty();

    QPointer<PhosphorConfigStore> m_store;
    InputState m_saved;
    InputState m_staged;
    bool m_dirty = false;
};

} // namespace Phosphor::ControlModule
