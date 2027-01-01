// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorControl/StagingDomain.h>

#include <QPointer>
#include <QString>
#include <QVariantList>
#include <QVariantMap>

namespace Phosphor::ControlModule {

class PhosphorConfigStore;

/**
 * X11 apps and graphics, for the page Compatibility: the section `xwayland` of config.json, `render.primaryGpu`,
 * `render.explicitSync` and `cursor.hardwarePolicy`.
 */
class GraphicsDomain final : public PhosphorControl::StagingDomain
{
    Q_OBJECT
    Q_PROPERTY(bool xwaylandEnabled READ xwaylandEnabled WRITE setXwaylandEnabled NOTIFY valuesChanged)
    /// `app`, `compositor` or `unscaled`
    Q_PROPERTY(QString xwaylandScaleMode READ xwaylandScaleMode WRITE setXwaylandScaleMode NOTIFY valuesChanged)
    /// The device file of the graphics card. It is empty for the automatic choice.
    Q_PROPERTY(QString primaryGpu READ primaryGpu WRITE setPrimaryGpu NOTIFY valuesChanged)
    Q_PROPERTY(bool explicitSync READ explicitSync WRITE setExplicitSync NOTIFY valuesChanged)
    /// `auto` or `software`
    Q_PROPERTY(
        QString cursorHardwarePolicy READ cursorHardwarePolicy WRITE setCursorHardwarePolicy NOTIFY valuesChanged)
    /// The graphics cards of the computer, each with `value` and `text`
    Q_PROPERTY(QVariantList graphicsCards READ graphicsCards CONSTANT)
    /// The defaults of the settings, by the names of the properties
    Q_PROPERTY(QVariantMap defaults READ defaults CONSTANT)

public:
    /// @p graphicsCards is the list of graphicsCards().
    explicit GraphicsDomain(PhosphorConfigStore* store, QVariantList graphicsCards = {}, QObject* parent = nullptr);

    [[nodiscard]] bool xwaylandEnabled() const noexcept;
    void setXwaylandEnabled(bool isEnabled);

    [[nodiscard]] QString xwaylandScaleMode() const;
    void setXwaylandScaleMode(const QString& mode);

    [[nodiscard]] QString primaryGpu() const;
    void setPrimaryGpu(const QString& path);

    [[nodiscard]] bool explicitSync() const noexcept;
    void setExplicitSync(bool isOn);

    [[nodiscard]] QString cursorHardwarePolicy() const;
    void setCursorHardwarePolicy(const QString& policy);

    [[nodiscard]] QVariantList graphicsCards() const;
    [[nodiscard]] QVariantMap defaults() const;
    [[nodiscard]] bool isDirty() const override;
    [[nodiscard]] bool supportsReset() const override;

public Q_SLOTS:
    void apply() override;
    void discard() override;
    void resetToDefaults() override;

Q_SIGNALS:
    void valuesChanged();

private:
    struct State
    {
        bool xwaylandEnabled = true;
        QString xwaylandScaleMode = QStringLiteral("app");
        QString primaryGpu;
        bool explicitSync = true;
        QString cursorHardwarePolicy = QStringLiteral("auto");

        bool operator==(const State&) const = default;
    };

    [[nodiscard]] bool loadFromStore(State& outState, QString& errorOut) const;
    /// Makes @p saved and @p staged the state, and tells what changed.
    void setState(const State& saved, const State& staged);
    template<typename Value>
    void stage(Value State::* member, const Value& value)
    {
        State next = m_staged;
        next.*member = value;
        setState(m_saved, next);
    }

    QPointer<PhosphorConfigStore> m_store;
    QVariantList m_graphicsCards;
    State m_saved;
    State m_staged;
    QVariantMap m_defaults;
};

} // namespace Phosphor::ControlModule
