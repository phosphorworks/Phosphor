// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorControl/StagingDomain.h>

#include <QString>

namespace Phosphor::ControlModule {

/**
 * The domain of a second extension for the same settings. A host registers a domain only once, and two tabs of one page
 * can show parts of one domain. `source` is that domain. It saves, discards and resets, and this one never has changes.
 */
class SharedDomain final : public PhosphorControl::StagingDomain
{
    Q_OBJECT
    Q_PROPERTY(PhosphorControl::StagingDomain* source READ source CONSTANT)

public:
    /// @p source must live as long as the pages do.
    explicit SharedDomain(PhosphorControl::StagingDomain* source, QObject* parent = nullptr)
        : StagingDomain(parent)
        , m_source(source)
    {
    }

    [[nodiscard]] PhosphorControl::StagingDomain* source() const noexcept
    {
        return m_source;
    }

    [[nodiscard]] bool isDirty() const override
    {
        return false;
    }

public Q_SLOTS:
    void apply() override
    {
        Q_EMIT applyResult(true, QString());
    }

    void discard() override
    {
        Q_EMIT discardResult(true, QString());
    }

private:
    PhosphorControl::StagingDomain* m_source = nullptr;
};

} // namespace Phosphor::ControlModule
