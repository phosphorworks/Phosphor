// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>

#include <cstdint>
#include <memory>
#include <unordered_map>

struct wl_client;
struct wl_display;
struct wl_global;
struct wl_resource;

namespace Phosphor {

class Compositor;

/**
 * @brief Server implementation of ext_session_lock_manager_v1 (version 1),
 *        ext_session_lock_v1, and ext_session_lock_surface_v1.
 *
 * Privileged protocol hidden from sandboxed clients. Enforces the full
 * ext-session-lock-v1 state machine. When the lock client dies, also before it got
 * `locked`, the session stays locked behind an opaque black backdrop. The next lock
 * client then takes over the lock. Only unlock_and_destroy of the current lock client
 * unlocks the session.
 */
class ExtSessionLockGlobal
{
public:
    ExtSessionLockGlobal() = default;
    ~ExtSessionLockGlobal();

    ExtSessionLockGlobal(const ExtSessionLockGlobal&) = delete;
    ExtSessionLockGlobal& operator=(const ExtSessionLockGlobal&) = delete;

    [[nodiscard]] bool init(Compositor* compositor, wl_display* display);
    void destroy();
    void clearBindings();

    [[nodiscard]] bool isPrivilegedGlobal(const wl_global* global) const noexcept
    {
        return m_global != nullptr && global == m_global;
    }

    [[nodiscard]] bool isLocked() const noexcept
    {
        return m_locked;
    }

    /// The session is locked and its lock client is gone.
    [[nodiscard]] bool isOrphaned() const noexcept
    {
        return m_locked && m_activeLockResource == nullptr;
    }

    [[nodiscard]] bool hasPendingLockedOutputs() const noexcept
    {
        return m_pendingLockedOutputsMask != 0;
    }

    /// Whether the lock is not confirmed yet because this output has shown no locked frame.
    [[nodiscard]] bool isWaitingFor(std::uint32_t outputBitIndex) const noexcept
    {
        return outputBitIndex < 64 && (m_pendingLockedOutputsMask & (std::uint64_t{1} << outputBitIndex)) != 0;
    }

    /// Send ext_session_lock_surface_v1.configure and return its serial.
    std::uint32_t sendSurfaceConfigure(SessionLockSurfaceId lockSurfId, std::uint32_t width, std::uint32_t height);

    /// Re-configure any live lock surface on @p outputId after output resize.
    void onOutputResized(OutputId outputId);

    /// Notify that @p outputId has presented a frame (completes deferred locked event).
    void onOutputPresented(OutputId outputId);

    /// Re-evaluate pending locked outputs after an output is disabled or removed.
    void onOutputAvailabilityChanged();

    static constexpr std::uint32_t Version = 1;

private:
    struct LockBinding
    {
        ExtSessionLockGlobal* owner = nullptr;
        wl_resource* resource = nullptr;
        bool active = false;
        bool lockedSent = false;
        bool finishedSent = false;
        bool unlockedByClient = false;
        bool takeover = false; ///< The session was locked before this lock.
    };

    struct LockSurfaceBinding
    {
        ExtSessionLockGlobal* owner = nullptr;
        SessionLockSurfaceId id;
    };

    static void bindManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void mgrDestroy(wl_client* client, wl_resource* resource);
    static void mgrLock(wl_client* client, wl_resource* resource, std::uint32_t id);

    static void lockDestroy(wl_client* client, wl_resource* resource);
    static void lockGetLockSurface(wl_client* client, wl_resource* resource, std::uint32_t id, wl_resource* surfaceRes,
                                   wl_resource* outputRes);
    static void lockUnlockAndDestroy(wl_client* client, wl_resource* resource);

    static void lockSurfDestroy(wl_client* client, wl_resource* resource);
    static void lockSurfAckConfigure(wl_client* client, wl_resource* resource, std::uint32_t serial);

    void maybeEmitPendingLocked();
    void orphanLock(LockBinding& binding);

    Compositor* m_compositor = nullptr;
    wl_global* m_global = nullptr;
    wl_resource* m_activeLockResource = nullptr;
    std::uint64_t m_pendingLockedOutputsMask = 0;
    bool m_locked = false;
    std::unordered_map<wl_resource*, std::unique_ptr<LockBinding>> m_lockBindings;
    std::unordered_map<wl_resource*, std::unique_ptr<LockSurfaceBinding>> m_surfaceBindings;
};

} // namespace Phosphor
