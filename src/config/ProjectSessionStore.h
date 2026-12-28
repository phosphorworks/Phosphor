// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QString>
#include <QStringList>
#include <QVariantMap>

#include <cstdint>

namespace Phosphor {

class Compositor;

/// Summary of an atomic named project session restore operation (workspace#106).
struct ProjectSessionRestoreResult
{
    bool ok = false;
    QString error;
    QString name;
    int restoredWorkspaces = 0;
    int matchedWindows = 0;
    int restoredGroups = 0;
    int restoredActiveTags = 0;
    std::uint64_t transactionId = 0;

    [[nodiscard]] QVariantMap toVariantMap() const;
};

/**
 * @brief Persistent store for atomic named project sessions (workspace#106).
 *
 * Saves and restores per-workspace layout modes and script identifiers,
 * multi-tag window memberships and active tag filters, universal window tab
 * groups, monitor profile geometry, and window placement rules atomically
 * through Compositor::beginLayoutTransaction().
 */
class ProjectSessionStore
{
public:
    static constexpr qint64 kMaxSessionFileBytes = 4 * 1024 * 1024;
    static constexpr int kSchemaVersion = 1;

    explicit ProjectSessionStore(QString baseDirectory = {});

    [[nodiscard]] QString baseDirectory() const;
    void setBaseDirectory(const QString& directory);

    [[nodiscard]] static bool isValidSessionName(const QString& name) noexcept;

    [[nodiscard]] bool saveSession(const Compositor& compositor, const QString& name, QString* outError = nullptr,
                                   QVariantMap* outSummary = nullptr) const;
    [[nodiscard]] ProjectSessionRestoreResult restoreSession(Compositor& compositor, const QString& name) const;
    [[nodiscard]] QStringList listSessions() const;
    /// Whether there is nothing with the name of this session. False when something is there that is no session file,
    /// and when the folder does not let Phosphor look.
    [[nodiscard]] bool isMissing(const QString& name) const;
    [[nodiscard]] bool deleteSession(const QString& name, QString* outError = nullptr) const;

private:
    [[nodiscard]] QString resolveBaseDirectory() const;
    [[nodiscard]] QString sessionFilePath(const QString& name, QString* outError = nullptr) const;

    QString m_baseDirectory;
};

} // namespace Phosphor
