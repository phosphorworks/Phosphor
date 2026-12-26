// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorControl/PageController.h>

#include <QJsonObject>
#include <QMap>
#include <QPointer>
#include <QString>
#include <QStringList>
#include <QVariantList>

namespace Phosphor::ControlModule {

class PhosphorConfigStore;

/**
 * Controller for the Startup and privacy page (`phosphor:startup`).
 *
 * Manages startup commands (`execOnce`, `execOnReload`), XDG autostart,
 * session environment variables (`startup.environment`), and screencast
 * blocked app IDs (`privacy.screencastBlockAppIds`).
 */
class StartupPageController final : public PhosphorControl::PageController
{
    Q_OBJECT
    Q_PROPERTY(QStringList execOnce READ execOnce NOTIFY stateChanged)
    Q_PROPERTY(QStringList execOnReload READ execOnReload NOTIFY stateChanged)
    Q_PROPERTY(bool xdgAutostart READ xdgAutostart WRITE setXdgAutostart NOTIFY stateChanged)
    Q_PROPERTY(QVariantList environment READ environment NOTIFY stateChanged)
    Q_PROPERTY(QStringList screencastBlockAppIds READ screencastBlockAppIds NOTIFY stateChanged)

public:
    StartupPageController(const QString& id, PhosphorConfigStore* store, QObject* parent = nullptr);

    [[nodiscard]] QStringList execOnce() const;
    [[nodiscard]] QStringList execOnReload() const;
    [[nodiscard]] bool xdgAutostart() const noexcept;
    void setXdgAutostart(bool enabled);
    [[nodiscard]] QVariantList environment() const;
    [[nodiscard]] QStringList screencastBlockAppIds() const;

    Q_INVOKABLE bool addExecOnce(const QString& command);
    Q_INVOKABLE bool removeExecOnce(int index);
    Q_INVOKABLE bool addExecOnReload(const QString& command);
    Q_INVOKABLE bool removeExecOnReload(int index);
    Q_INVOKABLE bool setEnvVar(const QString& key, const QString& value);
    Q_INVOKABLE bool removeEnvVar(const QString& key);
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
    struct State
    {
        QStringList execOnce;
        QStringList execOnReload;
        bool xdgAutostart = true;
        QMap<QString, QString> environment;
        QStringList screencastBlockAppIds;

        bool operator==(const State&) const noexcept = default;
    };

    /// @p outHasHidden tells whether the file has entries that the page does not show, because they are wrong.
    [[nodiscard]] bool loadFromStore(State& outState, bool& outHasHidden, QString& errorOut) const;
    /// Shows the state of the file again
    [[nodiscard]] bool readAgain(QString& errorOut);
    /// Writes @p state over @p root, which has what the page showed as @p shown. The wrong entries stay.
    static void writeState(QJsonObject& root, const State& shown, const State& state);
    void updateDirty();

    QPointer<PhosphorConfigStore> m_store;
    State m_saved;
    State m_staged;
    bool m_hasHidden = false;
    /// The user went back to the defaults, so a save also takes out what the page does not show.
    bool m_isReset = false;
    bool m_dirty = false;
};

} // namespace Phosphor::ControlModule
