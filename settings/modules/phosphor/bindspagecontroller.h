// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorControl/PageController.h>

#include <QJsonObject>
#include <QPointer>
#include <QString>
#include <QVariantList>
#include <QVariantMap>

namespace Phosphor::ControlModule {

class PhosphorConfigStore;
class PhosphorIpcBridge;

/**
 * Controller for the Key Bindings page (`phosphor:binds`).
 *
 * Stages user command, compositor action, mouse/wheel, switch, and submap
 * binds in the `binds` array of config.json, saves them on apply() and invokes
 * `config.reload`, and reads active compositor binds and submap state via IPC
 * when connected.
 */
class BindsPageController final : public PhosphorControl::PageController
{
    Q_OBJECT
    Q_PROPERTY(QVariantList binds READ binds NOTIFY bindsChanged)
    Q_PROPERTY(bool useDefaultBinds READ useDefaultBinds WRITE setUseDefaultBinds NOTIFY useDefaultBindsChanged)
    Q_PROPERTY(QVariantList liveBinds READ liveBinds NOTIFY liveBindsChanged)
    Q_PROPERTY(QString activeSubmap READ activeSubmap NOTIFY activeSubmapChanged)
    Q_PROPERTY(QVariantList availableActions READ availableActions CONSTANT)

public:
    BindsPageController(const QString& id, PhosphorConfigStore* store, PhosphorIpcBridge* ipc,
                        QObject* parent = nullptr);

    [[nodiscard]] QVariantList binds() const;
    [[nodiscard]] bool useDefaultBinds() const noexcept;
    void setUseDefaultBinds(bool enabled);
    [[nodiscard]] QVariantList liveBinds() const;
    [[nodiscard]] QString activeSubmap() const;
    [[nodiscard]] QVariantList availableActions() const;

    Q_INVOKABLE bool addBind(const QString& combo, const QString& command);
    Q_INVOKABLE bool updateBind(int index, const QString& combo, const QString& command);
    Q_INVOKABLE bool addBindEx(const QVariantMap& spec);
    Q_INVOKABLE bool updateBindEx(int index, const QVariantMap& spec);
    Q_INVOKABLE bool removeBind(int index);
    Q_INVOKABLE void refreshLiveBinds();
    Q_INVOKABLE void refreshActiveSubmap();
    Q_INVOKABLE void resetActiveSubmap();
    Q_INVOKABLE QString formatRecordedKey(int qtKey, int qtModifiers) const;

    [[nodiscard]] bool isDirty() const override;
    [[nodiscard]] bool supportsReset() const override;

    /// The compositor actions that a trigger can run, each with its text and value.
    [[nodiscard]] static QVariantList actionOptions();
    [[nodiscard]] static bool isValidCompositorAction(const QString& action);

public Q_SLOTS:
    void apply() override;
    void discard() override;
    void resetToDefaults() override;

Q_SIGNALS:
    void bindsChanged();
    void useDefaultBindsChanged();
    void liveBindsChanged();
    void activeSubmapChanged();

private:
    struct BindEntry
    {
        QString id;
        QString combo;
        QString action;
        QString command;
        QString submap;
        bool allowWhenLocked = false;
        bool repeat = false;
        bool onRelease = false;
        bool inhibitBypass = false;
        /// The entry in the file. It is empty for one that the user added.
        QJsonObject rawObject;

        bool operator==(const BindEntry& other) const noexcept
        {
            return id == other.id && combo == other.combo && action == other.action && command == other.command
                && submap == other.submap && allowWhenLocked == other.allowWhenLocked && repeat == other.repeat
                && onRelease == other.onRelease && inhibitBypass == other.inhibitBypass;
        }
    };

    /// What config.json has for this page
    struct State
    {
        QList<BindEntry> entries;
        bool useDefaultBinds = true;
        /// The IDs of the entries that the page does not show
        QStringList hiddenIds;
        /// Whether the page does not show an entry, because it is off or wrong
        bool hasHidden = false;
    };

    [[nodiscard]] bool loadFromStore(State& outState, QString& errorOut) const;
    /// Shows the state of the file again
    [[nodiscard]] bool readAgain(QString& errorOut);
    /// Writes @p entries over the list of @p root. The entries that the page does not show stay.
    void writeState(QJsonObject& root, const QList<BindEntry>& entries, bool useDefaultBinds) const;
    [[nodiscard]] static QJsonObject toJson(const BindEntry& entry);
    [[nodiscard]] QVariantList toVariantList(const QList<BindEntry>& entries) const;
    [[nodiscard]] static QString generateUniqueId(const QList<BindEntry>& entries, const QStringList& hiddenIds);
    [[nodiscard]] static bool isValidSubmapName(const QString& submap);
    [[nodiscard]] static QString formatCommandTokens(const QStringList& tokens);
    void setStaged(const QList<BindEntry>& next);
    void updateDirty();

    QPointer<PhosphorConfigStore> m_store;
    QPointer<PhosphorIpcBridge> m_ipc;
    QList<BindEntry> m_saved;
    QList<BindEntry> m_staged;
    QStringList m_hiddenIds;
    bool m_hasHidden = false;
    /// The user went back to the defaults, so a save also takes out what the page does not show.
    bool m_isReset = false;
    bool m_savedUseDefaultBinds = true;
    bool m_stagedUseDefaultBinds = true;
    QVariantList m_liveBinds;
    QString m_activeSubmap;
    quint64 m_liveBindsGen = 0;
    quint64 m_activeSubmapGen = 0;
    bool m_dirty = false;
};

} // namespace Phosphor::ControlModule
