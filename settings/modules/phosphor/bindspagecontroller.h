// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorControl/PageController.h>

#include <QJsonObject>
#include <QPointer>
#include <QString>
#include <QVariantList>

namespace Phosphor::ControlModule {

class PhosphorConfigStore;
class PhosphorIpcBridge;

/**
 * Controller for the Key Bindings page (`phosphor:binds`).
 *
 * Stages user command binds in the `binds` array of config.json, saves them
 * on apply() and invokes `binds.reload`, and reads active compositor binds
 * via `binds.list` when connected.
 */
class BindsPageController final : public PhosphorControl::PageController
{
    Q_OBJECT
    Q_PROPERTY(QVariantList binds READ binds NOTIFY bindsChanged)
    Q_PROPERTY(QVariantList liveBinds READ liveBinds NOTIFY liveBindsChanged)

public:
    BindsPageController(const QString& id, PhosphorConfigStore* store, PhosphorIpcBridge* ipc,
                        QObject* parent = nullptr);

    [[nodiscard]] QVariantList binds() const;
    [[nodiscard]] QVariantList liveBinds() const;

    Q_INVOKABLE bool addBind(const QString& combo, const QString& command);
    Q_INVOKABLE bool updateBind(int index, const QString& combo, const QString& command);
    Q_INVOKABLE bool removeBind(int index);
    Q_INVOKABLE void refreshLiveBinds();

    [[nodiscard]] bool isDirty() const override;
    [[nodiscard]] bool supportsReset() const override;

public Q_SLOTS:
    void apply() override;
    void discard() override;
    void resetToDefaults() override;

Q_SIGNALS:
    void bindsChanged();
    void liveBindsChanged();

private:
    struct BindEntry
    {
        QString id;
        QString combo;
        QString command;
        QJsonObject rawObject;

        bool operator==(const BindEntry& other) const noexcept
        {
            return id == other.id && combo == other.combo && command == other.command;
        }
    };

    [[nodiscard]] bool loadFromStore(QList<BindEntry>& outEntries, QString& errorOut) const;
    [[nodiscard]] QVariantList toVariantList(const QList<BindEntry>& entries) const;
    [[nodiscard]] static QString generateUniqueId(const QList<BindEntry>& entries);
    [[nodiscard]] static bool isValidKeyCombo(const QString& combo);
    [[nodiscard]] static QString formatCommandTokens(const QStringList& tokens);
    void setStaged(const QList<BindEntry>& next);
    void updateDirty();

    QPointer<PhosphorConfigStore> m_store;
    QPointer<PhosphorIpcBridge> m_ipc;
    QList<BindEntry> m_saved;
    QList<BindEntry> m_staged;
    QVariantList m_liveBinds;
    quint64 m_liveBindsGen = 0;
    bool m_dirty = false;
};

} // namespace Phosphor::ControlModule
