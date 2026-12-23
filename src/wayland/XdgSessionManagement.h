// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>
#include <core/RectRegion.h>
#include <core/SessionStore.h>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

struct wl_client;
struct wl_display;
struct wl_event_source;
struct wl_global;
struct wl_resource;

namespace Phosphor {

class Compositor;

/**
 * @brief Implements xdg_session_manager_v1, xdg_session_v1, and
 *        xdg_toplevel_session_v1 (v1) for restoring toplevel window state
 *        across application and compositor restarts (workspace#187).
 */
class XdgSessionManagementGlobal
{
public:
    XdgSessionManagementGlobal() = default;
    ~XdgSessionManagementGlobal();

    XdgSessionManagementGlobal(const XdgSessionManagementGlobal&) = delete;
    XdgSessionManagementGlobal& operator=(const XdgSessionManagementGlobal&) = delete;

    [[nodiscard]] bool init(Compositor& compositor, wl_display* display);
    void destroy();
    void clearBindings();

    [[nodiscard]] bool isActive() const noexcept
    {
#ifdef PHOSPHOR_HAVE_XDG_SESSION_MANAGEMENT
        return m_global != nullptr;
#else
        return false;
#endif
    }

    /// Set the persistent JSON file path and load any existing sessions from disk.
    bool setStorePath(std::filesystem::path path);

    /// Flush dirty session state to disk immediately if a storage path is configured.
    bool flushStore();

    /// Flush any pending debounced session state to disk immediately.
    bool flushPending();

    [[nodiscard]] bool hasPendingFlush() const noexcept
    {
        return m_dirty;
    }

    /// Capture latest state of all active tracked toplevels and flush to disk before shutdown.
    void snapshotAllAndFlush();

    [[nodiscard]] SessionStore& store() noexcept
    {
        return m_store;
    }
    [[nodiscard]] const SessionStore& store() const noexcept
    {
        return m_store;
    }

    /// Apply any pending restore record to @p toplevelId prior to its initial configure.
    /// Sets @p outRestored to true when a saved record was matched and applied.
    /// Returns the restored content geometry when non-maximized and non-fullscreen, or an empty RectI.
    [[nodiscard]] RectI applyPendingRestore(XdgToplevelId toplevelId, bool& outRestored);

    /// Emit xdg_toplevel_session_v1.restored immediately prior to the first xdg_toplevel.configure.
    void emitPendingToplevelRestored(XdgToplevelId toplevelId);

    /// Update stored state for @p toplevelId when its geometry, output, workspace, or flags change.
    void onToplevelStateChanged(XdgToplevelId toplevelId, bool persistNow = true);

    /// Snapshot state for @p toplevelId when its view unmaps, before the reset of its
    /// toplevel flags and after the end of a grab.
    void onToplevelUnmapped(XdgToplevelId toplevelId);

    /// Snapshot final state and detach @p toplevelId when its xdg_toplevel is destroyed.
    void onToplevelDestroyed(XdgToplevelId toplevelId);

    static constexpr std::uint32_t Version = 1;
    static constexpr std::uint32_t kFlushDebounceMs = 500;

private:
#ifdef PHOSPHOR_HAVE_XDG_SESSION_MANAGEMENT
    struct SessionBinding;

    struct ToplevelMembership
    {
        SessionBinding* session = nullptr;
        wl_resource* handleResource = nullptr;
        XdgToplevelId toplevelId;
        std::string name;
        ToplevelSessionRecord restoreRecord{};
        bool pendingRestore = false;
        bool pendingEmitRestored = false;
        bool inert = false;
    };

    struct SessionBinding
    {
        XdgSessionManagementGlobal* owner = nullptr;
        wl_client* client = nullptr;
        wl_resource* resource = nullptr;
        std::string sessionId;
        std::uint32_t reason = 1;
        bool inert = false;
        bool removed = false;
        std::unordered_map<std::string, std::shared_ptr<ToplevelMembership>, SessionStringHash, std::equal_to<>>
            activeByName;
    };

    struct ToplevelHandleBinding
    {
        XdgSessionManagementGlobal* owner = nullptr;
        std::shared_ptr<ToplevelMembership> membership;
    };

    /// The live workspace that got the windows of a saved one.
    struct RestoredWorkspace
    {
        WorkspaceId id;
        /// The number in the record, which can differ from the number of the live workspace.
        std::uint32_t number = 0;
    };

    /// The workspace for a window that comes back. The windows of one saved workspace stay together.
    [[nodiscard]] WorkspaceId resolveSavedWorkspace(const ToplevelSessionRecord& rec, OutputId output);

    static void bind(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void mgrDestroy(wl_client* client, wl_resource* resource);
    static void mgrGetSession(wl_client* client, wl_resource* resource, std::uint32_t id, std::uint32_t reason,
                              const char* sessionId);

    static void sessionDestroy(wl_client* client, wl_resource* resource);
    static void sessionRemove(wl_client* client, wl_resource* resource);
    static void sessionAddToplevel(wl_client* client, wl_resource* resource, std::uint32_t id,
                                   wl_resource* toplevelResource, const char* name);
    static void sessionRestoreToplevel(wl_client* client, wl_resource* resource, std::uint32_t id,
                                       wl_resource* toplevelResource, const char* name);
    static void sessionRemoveToplevel(wl_client* client, wl_resource* resource, const char* name);

    static void toplevelSessionDestroy(wl_client* client, wl_resource* resource);
    static void toplevelSessionRename(wl_client* client, wl_resource* resource, const char* name);

    static int onFlushTimer(void* data);
    void scheduleFlush() noexcept;
    void createInertToplevelHandle(wl_client* client, std::uint32_t version, std::uint32_t id);
    bool createToplevelHandle(wl_client* client, std::uint32_t version, std::uint32_t id,
                              std::shared_ptr<ToplevelMembership> membership);
    void detachSessionMemberships(SessionBinding& sb);
    void snapshotSessionToplevels(SessionBinding& sb);
    bool captureToplevelState(XdgToplevelId toplevelId, ToplevelSessionRecord& outRecord) const;
    void updateMembershipRecord(ToplevelMembership& membership, bool requireMapped, bool persistNow);
    [[nodiscard]] SessionStore::ActivePredicate activeSessionPredicate() const;
    [[nodiscard]] SessionStore::ActivePredicate activeToplevelPredicate(const SessionBinding& sb) const;

    std::vector<wl_resource*> m_managerResources;
    std::unordered_map<wl_resource*, std::unique_ptr<SessionBinding>> m_sessionBindings;
    std::unordered_map<std::string, SessionBinding*, SessionStringHash, std::equal_to<>> m_activeSessionsById;
    std::unordered_map<wl_resource*, std::unique_ptr<ToplevelHandleBinding>> m_toplevelHandleBindings;
    std::unordered_map<XdgToplevelId, std::shared_ptr<ToplevelMembership>> m_activeMembershipsByToplevel;
    /// By the UUID of the saved workspace, or by its number when the record has no UUID.
    std::unordered_map<std::string, RestoredWorkspace> m_restoredWorkspaces;
    wl_event_source* m_flushTimer = nullptr;
    bool m_shuttingDown = false;
#endif

    Compositor* m_compositor = nullptr;
    wl_global* m_global = nullptr;
    SessionStore m_store;
    bool m_dirty = false;
};

} // namespace Phosphor
