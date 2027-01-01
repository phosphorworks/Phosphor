// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorControl/PageController.h>

#include <QJsonObject>
#include <QPointer>
#include <QString>
#include <QStringList>

namespace Phosphor::ControlModule {

class PhosphorConfigStore;

/**
 * Controller for the Privacy page (`phosphor:privacy`): the apps whose windows a screen capture does not show
 * (`privacy.screencastBlockAppIds`).
 */
class PrivacyPageController final : public PhosphorControl::PageController
{
    Q_OBJECT
    Q_PROPERTY(QStringList screencastBlockAppIds READ screencastBlockAppIds NOTIFY stateChanged)

public:
    PrivacyPageController(const QString& id, PhosphorConfigStore* store, QObject* parent = nullptr);

    [[nodiscard]] QStringList screencastBlockAppIds() const;

    Q_INVOKABLE bool addBlockedAppId(const QString& appId);
    Q_INVOKABLE bool removeBlockedAppId(int index);

    [[nodiscard]] bool isDirty() const override;
    [[nodiscard]] bool supportsReset() const override;

public Q_SLOTS:
    void apply() override;
    void discard() override;
    void resetToDefaults() override;

Q_SIGNALS:
    void stateChanged();

private:
    /// @p outHasHidden tells whether the file has entries that the page does not show, because they are wrong.
    [[nodiscard]] bool loadFromStore(QStringList& outAppIds, bool& outHasHidden, QString& errorOut) const;
    /// Shows the state of the file again
    [[nodiscard]] bool readAgain(QString& errorOut);
    /// Writes @p appIds over @p root, which has what the page showed as @p shown. The wrong entries stay.
    static void writeAppIds(QJsonObject& root, const QStringList& shown, const QStringList& appIds);
    void setStaged(const QStringList& next);
    void updateDirty();

    QPointer<PhosphorConfigStore> m_store;
    QStringList m_saved;
    QStringList m_staged;
    bool m_hasHidden = false;
    /// The user went back to the defaults, so a save also takes out what the page does not show.
    bool m_isReset = false;
    bool m_dirty = false;
};

} // namespace Phosphor::ControlModule
