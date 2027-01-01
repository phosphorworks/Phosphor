// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorControl/StagingDomain.h>

#include <QJsonArray>
#include <QString>
#include <QStringList>
#include <QVariantList>

namespace Phosphor::ControlModule {

class PhosphorConfigStore;

/**
 * The rules for the surfaces of the shell in the overview, for the page Rules: the list `layerRules` of config.json.
 */
class ShellSurfacesDomain final : public PhosphorControl::StagingDomain
{
    Q_OBJECT
    /// The namespace of each rule, which can have the wildcards `*` and `?`
    Q_PROPERTY(QStringList names READ names NOTIFY rulesChanged)
    /// Each { name, overviewBackdrop, hideInOverview }, at the places of `names`
    Q_PROPERTY(QVariantList rules READ rules NOTIFY rulesChanged)

public:
    explicit ShellSurfacesDomain(PhosphorConfigStore* store, QObject* parent = nullptr);

    [[nodiscard]] QStringList names() const;
    [[nodiscard]] QVariantList rules() const;

    /// Shows the surfaces behind the overview.
    Q_INVOKABLE bool setOverviewBackdrop(int index, bool isBehind);
    Q_INVOKABLE bool setHideInOverview(int index, bool isHidden);
    Q_INVOKABLE bool removeAt(int index);

    [[nodiscard]] bool isDirty() const override;

public Q_SLOTS:
    void apply() override;
    void discard() override;
    void resetToDefaults() override;

Q_SIGNALS:
    void rulesChanged();

private:
    [[nodiscard]] bool loadFromStore(QJsonArray& outRules, QString& errorOut) const;
    bool setFlag(int index, QLatin1StringView key, bool isOn);
    void setState(QJsonArray saved, QJsonArray staged);

    PhosphorConfigStore* m_store = nullptr;
    /// The correct entries as they are in the file. The page does not show a wrong one, which stays in the file.
    QJsonArray m_saved;
    QJsonArray m_staged;
};

} // namespace Phosphor::ControlModule
