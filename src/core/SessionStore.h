// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/RectRegion.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace Phosphor {

/// Saved window management state for one named toplevel inside a session.
struct ToplevelSessionRecord
{
    std::string outputName;
    std::string workspaceUuid;
    std::uint32_t workspaceNumber = 0;
    RectI geometry;
    bool hasGeometry = false;
    bool floating = false;
    bool hasFloating = false;
    bool maximized = false;
    bool fullscreen = false;
    bool minimized = false;
    bool tiled = false;
    std::int64_t lastUsedEpochSec = 0;

    [[nodiscard]] bool sameStateAs(const ToplevelSessionRecord& other) const noexcept
    {
        return outputName == other.outputName && workspaceUuid == other.workspaceUuid
            && workspaceNumber == other.workspaceNumber && geometry == other.geometry
            && hasGeometry == other.hasGeometry && floating == other.floating && hasFloating == other.hasFloating
            && maximized == other.maximized && fullscreen == other.fullscreen && minimized == other.minimized
            && tiled == other.tiled;
    }
};

/// Transparent string hash for heterogeneous lookup without temporary allocations.
struct SessionStringHash
{
    using is_transparent = void;

    [[nodiscard]] std::size_t operator()(std::string_view sv) const noexcept
    {
        return std::hash<std::string_view>{}(sv);
    }
};

/// Saved state for one client session identified by its session ID string.
struct SessionEntry
{
    std::string sessionId;
    std::int64_t lastUsedEpochSec = 0;
    std::unordered_map<std::string, ToplevelSessionRecord, SessionStringHash, std::equal_to<>> toplevels;
};

/**
 * @brief Qt-free persistent store for xdg-session-management-v1 application sessions.
 *
 * Enforces strict bounds on session count, toplevels per session, identifier UTF-8
 * validity and length, and on-disk file size. Saves atomically with mode 0600.
 */
class SessionStore
{
public:
    static constexpr std::size_t kMaxSessions = 256;
    static constexpr std::size_t kMaxToplevelsPerSession = 128;
    static constexpr std::size_t kMaxSessionIdBytes = 1024;
    static constexpr std::size_t kMaxToplevelNameBytes = 1024;
    static constexpr std::size_t kMaxOutputNameBytes = 256;
    static constexpr std::size_t kMaxWorkspaceUuidBytes = 128;
    static constexpr std::uintmax_t kMaxFileBytes = 4ULL * 1024ULL * 1024ULL;
    static constexpr std::int32_t kSchemaVersion = 1;

    using ActivePredicate = std::function<bool(std::string_view)>;

    SessionStore() = default;

    /// Validate that @p text is non-empty, valid UTF-8, free of ASCII control bytes, and within @p maxBytes.
    [[nodiscard]] static bool isValidIdentifier(std::string_view text, std::size_t maxBytes) noexcept;

    /// Return the current Unix epoch time in seconds from the system clock.
    [[nodiscard]] static std::int64_t currentEpochSeconds() noexcept;

    /// Default state path under $XDG_STATE_HOME/phosphor-works/phosphor/sessions.json (or ~/.local/state/...).
    [[nodiscard]] static std::filesystem::path defaultStatePath();

    void setPath(std::filesystem::path path);
    [[nodiscard]] const std::filesystem::path& path() const noexcept
    {
        return m_path;
    }

    /// Load sessions from disk. Missing file returns true with an empty store.
    /// Rejects symlinks, non-regular files, oversized files, and malformed JSON.
    [[nodiscard]] bool load();

    /// Save all sessions atomically (temp file + fsync + rename + dir fsync, mode 0600).
    /// Evicts oldest inactive sessions or toplevels if the serialized payload exceeds kMaxFileBytes.
    [[nodiscard]] bool save(const ActivePredicate& isActiveSession = {});

    /// Generate a new unique random UUIDv4 session ID not currently in the store.
    [[nodiscard]] std::string generateUniqueSessionId(const ActivePredicate& isActiveSession = {}) const;

    /// Create or touch a session entry, evicting the oldest inactive session if at kMaxSessions.
    /// Returns false only if the identifier is invalid or every slot is actively pinned.
    bool createSession(std::string_view sessionId, std::int64_t nowEpochSec,
                       const ActivePredicate& isActiveSession = {});

    /// Touch lastUsedEpochSec on an existing session.
    bool touchSession(std::string_view sessionId, std::int64_t nowEpochSec) noexcept;

    /// Remove an entire session and its stored toplevel records.
    bool removeSession(std::string_view sessionId);

    [[nodiscard]] bool hasSession(std::string_view sessionId) const noexcept;
    [[nodiscard]] const SessionEntry* findSession(std::string_view sessionId) const noexcept;

    /// Insert or update a named toplevel record inside @p sessionId.
    /// Evicts the oldest inactive toplevel if the session is at kMaxToplevelsPerSession.
    /// Returns false if the session does not exist, the name is invalid, or all slots are active.
    bool upsertToplevel(std::string_view sessionId, std::string_view name, const ToplevelSessionRecord& record,
                        const ActivePredicate& isActiveToplevel = {});

    /// Find a stored toplevel record by session ID and toplevel name.
    [[nodiscard]] const ToplevelSessionRecord* findToplevel(std::string_view sessionId,
                                                            std::string_view name) const noexcept;

    /// Check whether @p name exists in the stored toplevel table of @p sessionId.
    [[nodiscard]] bool hasToplevel(std::string_view sessionId, std::string_view name) const noexcept;

    /// Remove a stored toplevel record by name.
    bool removeToplevel(std::string_view sessionId, std::string_view name);

    /// Rename a stored toplevel record from @p oldName to @p newName.
    bool renameToplevel(std::string_view sessionId, std::string_view oldName, std::string_view newName,
                        std::int64_t nowEpochSec);

    void clear() noexcept
    {
        m_sessions.clear();
    }

    [[nodiscard]] std::size_t sessionCount() const noexcept
    {
        return m_sessions.size();
    }

private:
    bool evictOldestInactiveSession(const ActivePredicate& isActiveSession);
    bool evictOldestInactiveToplevel(SessionEntry& entry, const ActivePredicate& isActiveToplevel);

    std::filesystem::path m_path;
    std::unordered_map<std::string, SessionEntry, SessionStringHash, std::equal_to<>> m_sessions;
};

} // namespace Phosphor
