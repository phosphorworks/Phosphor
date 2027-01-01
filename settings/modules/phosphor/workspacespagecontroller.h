// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorControl/PageController.h>

#include <QPointer>
#include <QString>
#include <QStringList>

namespace Phosphor::ControlModule {

class PhosphorConfigStore;

/**
 * Controller for the Workspaces page (`phosphor:workspaces`).
 *
 * Manages the `workspaces` section of config.json: dynamic workspaces or a fixed count, one row for all screens or
 * one for each screen, the step after the last workspace, and the named workspaces.
 */
class WorkspacesPageController final : public PhosphorControl::PageController
{
    Q_OBJECT
    Q_PROPERTY(bool dynamic READ dynamic WRITE setDynamic NOTIFY stateChanged)
    Q_PROPERTY(int count READ count WRITE setCount NOTIFY stateChanged)
    Q_PROPERTY(bool perOutput READ perOutput WRITE setPerOutput NOTIFY stateChanged)
    Q_PROPERTY(bool wrap READ wrap WRITE setWrap NOTIFY stateChanged)
    Q_PROPERTY(QStringList names READ names NOTIFY stateChanged)
    Q_PROPERTY(int maxCount READ maxCount CONSTANT)

public:
    /// The limits of the compositor (WorkspaceConfig::kMaxCount and kMaxNameBytes).
    static constexpr int kMaxCount = 32;
    static constexpr int kMaxNameBytes = 128;

    WorkspacesPageController(const QString& id, PhosphorConfigStore* store, QObject* parent = nullptr);

    [[nodiscard]] bool dynamic() const noexcept;
    void setDynamic(bool value);
    [[nodiscard]] int count() const noexcept;
    void setCount(int value);
    [[nodiscard]] bool perOutput() const noexcept;
    void setPerOutput(bool value);
    [[nodiscard]] bool wrap() const noexcept;
    void setWrap(bool value);
    [[nodiscard]] QStringList names() const;
    [[nodiscard]] int maxCount() const noexcept
    {
        return kMaxCount;
    }

    /// Why the workspace at @p index cannot have @p name, or an empty text. A new workspace has the index -1.
    Q_INVOKABLE QString refusal(const QString& name, int index) const;
    /// False when refusal() has a text
    Q_INVOKABLE bool addName(const QString& name);
    Q_INVOKABLE bool renameAt(int index, const QString& name);
    Q_INVOKABLE bool removeAt(int index);
    Q_INVOKABLE bool move(int from, int to);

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
        bool dynamic = true;
        int count = 4;
        bool perOutput = false;
        bool wrap = false;
        QStringList names;

        bool operator==(const State&) const noexcept = default;
    };

    [[nodiscard]] static bool isUsableName(const QString& name, const QStringList& others);
    [[nodiscard]] bool loadFromStore(State& outState, QString& errorOut) const;
    void stage(const State& next);
    void updateDirty();

    QPointer<PhosphorConfigStore> m_store;
    State m_saved;
    State m_staged;
    bool m_dirty = false;
};

} // namespace Phosphor::ControlModule
