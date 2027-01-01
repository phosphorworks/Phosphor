// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorControl/StagingDomain.h>

#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QPointer>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

namespace Phosphor::ControlModule {

class PhosphorConfigStore;

/**
 * The `startup` section of config.json, for the tabs Startup and Environment of the page Session and power: the
 * commands (`execOnce`, `execOnReload`), the autostart of apps and the variables of the session.
 */
class StartupDomain final : public PhosphorControl::StagingDomain
{
    Q_OBJECT
    Q_PROPERTY(int commandCount READ commandCount NOTIFY stateChanged)
    /// Each { command, everyReload }
    Q_PROPERTY(QVariantList commands READ commands NOTIFY stateChanged)
    Q_PROPERTY(bool xdgAutostart READ xdgAutostart WRITE setXdgAutostart NOTIFY stateChanged)
    /// The values of the variables by name
    Q_PROPERTY(QVariantMap environment READ environment NOTIFY stateChanged)

public:
    explicit StartupDomain(PhosphorConfigStore* store, QObject* parent = nullptr);

    [[nodiscard]] int commandCount() const noexcept;
    [[nodiscard]] QVariantList commands() const;
    [[nodiscard]] QStringList execOnce() const;
    [[nodiscard]] QStringList execOnReload() const;
    [[nodiscard]] bool xdgAutostart() const noexcept;
    void setXdgAutostart(bool enabled);
    [[nodiscard]] QVariantMap environment() const;

    /// Adds a command that runs one time, when the session starts. False for a text with no program.
    Q_INVOKABLE bool addCommand(const QString& command);
    Q_INVOKABLE bool removeCommand(int index);
    Q_INVOKABLE bool setEveryReload(int index, bool everyReload);
    Q_INVOKABLE bool isVariableName(const QString& name) const;
    /// Replaces the variables. False, with no change, when the session cannot have one of them.
    Q_INVOKABLE bool setEnvironment(const QVariantMap& variables);

    [[nodiscard]] bool isDirty() const override;
    [[nodiscard]] bool supportsReset() const override;

public Q_SLOTS:
    void apply() override;
    void discard() override;
    void resetToDefaults() override;

Q_SIGNALS:
    void stateChanged();

private:
    struct Command
    {
        QString text;
        bool everyReload = false;
    };
    struct State
    {
        /// The file has a list for each kind. A change of the kind leaves the command at its place here.
        QList<Command> commands;
        bool xdgAutostart = true;
        QMap<QString, QString> environment;

        [[nodiscard]] QStringList texts(bool everyReload) const;
        /// Equal in the file
        bool operator==(const State& other) const;
    };

    /// @p outHasHidden tells whether the file has entries that the page does not show, because they are wrong.
    [[nodiscard]] bool loadFromStore(State& outState, bool& outHasHidden, QString& errorOut) const;
    /// Shows the state of the file again
    [[nodiscard]] bool readAgain(QString& errorOut);
    /// Writes @p state over @p root, which has what the page showed as @p shown. The wrong entries stay.
    static void writeState(QJsonObject& root, const State& shown, const State& state);
    void setStaged(const State& next);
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
