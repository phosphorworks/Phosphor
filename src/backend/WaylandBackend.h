// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <backend/IBackend.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct wl_array;
struct wl_buffer;
struct wl_callback;
struct wl_compositor;
struct wl_display;
struct wl_output;
struct wl_registry;
struct wl_shm;
struct wl_shm_pool;
struct wl_surface;
struct xdg_wm_base;
struct xdg_surface;
struct xdg_toplevel;
struct zxdg_decoration_manager_v1;
struct zxdg_toplevel_decoration_v1;
struct wp_presentation;
struct wp_presentation_feedback;
struct wp_fractional_scale_manager_v1;
struct wp_fractional_scale_v1;
struct wp_viewporter;
struct wp_viewport;

namespace Phosphor {

/**
 * @brief Nested Wayland client backend (workspace#32 section 10, Phase 3a).
 *
 * Connects to a parent Wayland compositor using libwayland-client on the main
 * thread (no QWayland QPA, keeping Qt on the static `phosphor` QPA plugin):
 *   - One host xdg_toplevel window per output (with optional server-side
 *     xdg-decoration, wp_fractional_scale_v1, and wp_viewporter).
 *   - Host configure resizes the nested Phosphor output; host close removes
 *     the output and requests compositor exit when the last window closes.
 *   - Phase 3a readback presentation via triple-buffered host wl_shm buffers,
 *     host wl_surface.frame pacing, and optional wp_presentation feedback.
 */
class WaylandBackend final : public IBackend
{
    friend struct WaylandBackendListeners;

public:
    explicit WaylandBackend(std::vector<OutputSpec> outputs = {}, std::string hostDisplayName = {});
    ~WaylandBackend() override;

    [[nodiscard]] std::string_view name() const noexcept override
    {
        return "wayland";
    }

    [[nodiscard]] bool start(Compositor& compositor) override;
    void stop(Compositor& compositor) override;

    [[nodiscard]] int eventFd() const noexcept override;
    bool dispatchEvents() override;

    [[nodiscard]] bool canPresentOutput(OutputId outputId) const noexcept override;
    [[nodiscard]] bool needsReadbackPresent() const noexcept override
    {
        return true;
    }

    bool presentShmFrame(OutputId outputId, const std::uint8_t* rgbaPremul, std::int32_t width, std::int32_t height,
                         std::int32_t strideBytes, const OutputDamageRing::DamageList& damagePx) override;

    void setQuitCallback(void (*fn)(void*), void* userData) override;
    void setFrameReadyCallback(void (*fn)(void*, OutputId), void* userData) override;

    [[nodiscard]] std::size_t hostWindowCount() const noexcept
    {
        return m_windows.size();
    }

    [[nodiscard]] std::uint64_t framesPresentedCount() const noexcept
    {
        return m_framesPresented;
    }

private:
    struct ShmSlot
    {
        wl_shm_pool* pool = nullptr;
        wl_buffer* buffer = nullptr;
        std::uint8_t* mapped = nullptr;
        std::size_t byteSize = 0;
        std::int32_t width = 0;
        std::int32_t height = 0;
        std::int32_t stride = 0;
        bool busy = false;
        bool hasCommittedOnce = false;
    };

    struct HostOutputWindow;
    struct FeedbackRecord
    {
        HostOutputWindow* window = nullptr;
        struct wp_presentation_feedback* feedback = nullptr;
    };

    struct HostOutputWindow
    {
        WaylandBackend* backend = nullptr;
        OutputId outputId;
        OutputSpec initialSpec;
        bool hasExplicitScale = false;
        double effectiveScale = 1.0;

        wl_surface* surface = nullptr;
        xdg_surface* xdgSurface = nullptr;
        xdg_toplevel* toplevel = nullptr;
        zxdg_toplevel_decoration_v1* decoration = nullptr;
        wp_fractional_scale_v1* fractionalScale = nullptr;
        wp_viewport* viewport = nullptr;
        wl_callback* frameCallback = nullptr;

        std::int32_t pendingLogicalW = 0;
        std::int32_t pendingLogicalH = 0;
        std::int32_t currentLogicalW = 0;
        std::int32_t currentLogicalH = 0;
        bool configured = false;
        bool hasPresentedOnce = false;
        bool needsFullDamage = false;
        bool framePending = false;
        bool pendingClose = false;

        ShmSlot slots[3]{};
        std::vector<std::unique_ptr<FeedbackRecord>> activeFeedbacks;
    };

    [[nodiscard]] HostOutputWindow* findWindow(OutputId outputId) noexcept;
    [[nodiscard]] const HostOutputWindow* findWindow(OutputId outputId) const noexcept;
    [[nodiscard]] bool createHostWindow(const OutputSpec& spec, bool explicitScale);
    void destroyHostWindow(HostOutputWindow& win);
    void destroySlot(ShmSlot& slot);
    void disconnectHost();
    [[nodiscard]] bool ensureSlotSize(ShmSlot& slot, std::int32_t width, std::int32_t height);
    [[nodiscard]] bool processPendingCloses();

    // libwayland-client listeners
    static void onRegistryGlobal(void* data, wl_registry* registry, std::uint32_t name, const char* interface,
                                 std::uint32_t version);
    static void onRegistryRemove(void* data, wl_registry* registry, std::uint32_t name);
    static void onWmBasePing(void* data, xdg_wm_base* base, std::uint32_t serial);
    static void onXdgSurfaceConfigure(void* data, xdg_surface* xdgSurface, std::uint32_t serial);
    static void onToplevelConfigure(void* data, xdg_toplevel* toplevel, std::int32_t width, std::int32_t height,
                                    wl_array* states);
    static void onToplevelClose(void* data, xdg_toplevel* toplevel);
    static void onToplevelConfigureBounds(void* data, xdg_toplevel* toplevel, std::int32_t width, std::int32_t height);
    static void onToplevelWmCapabilities(void* data, xdg_toplevel* toplevel, wl_array* capabilities);
    static void onDecorationConfigure(void* data, zxdg_toplevel_decoration_v1* deco, std::uint32_t mode);
    static void onPreferredScale(void* data, wp_fractional_scale_v1* fs, std::uint32_t scale120);
    static void onFrameDone(void* data, wl_callback* callback, std::uint32_t callbackData);
    static void onBufferRelease(void* data, wl_buffer* buffer);
    static void onPresentationClockId(void* data, wp_presentation* pres, std::uint32_t clkId);
    static void onFeedbackSyncOutput(void* data, struct wp_presentation_feedback* fb, wl_output* output);
    static void onFeedbackPresented(void* data, struct wp_presentation_feedback* fb, std::uint32_t tvSecHi,
                                    std::uint32_t tvSecLo, std::uint32_t tvNsec, std::uint32_t refreshNs,
                                    std::uint32_t seqHi, std::uint32_t seqLo, std::uint32_t flags);
    static void onFeedbackDiscarded(void* data, struct wp_presentation_feedback* fb);

    std::vector<OutputSpec> m_initialSpecs;
    std::string m_hostDisplayName;
    Compositor* m_compositor = nullptr;

    wl_display* m_hostDisplay = nullptr;
    wl_registry* m_registry = nullptr;
    wl_compositor* m_wlCompositor = nullptr;
    wl_shm* m_wlShm = nullptr;
    xdg_wm_base* m_xdgWmBase = nullptr;
    zxdg_decoration_manager_v1* m_decoManager = nullptr;
    wp_presentation* m_presentation = nullptr;
    wp_fractional_scale_manager_v1* m_fractionalScaleMgr = nullptr;
    wp_viewporter* m_viewporter = nullptr;

    std::uint32_t m_wlCompositorName = 0;
    std::uint32_t m_wlShmName = 0;
    std::uint32_t m_xdgWmBaseName = 0;
    std::uint32_t m_decoManagerName = 0;
    std::uint32_t m_presentationName = 0;
    std::uint32_t m_fractionalScaleMgrName = 0;
    std::uint32_t m_viewporterName = 0;

    std::vector<std::unique_ptr<HostOutputWindow>> m_windows;

    void (*m_quitCallback)(void*) = nullptr;
    void* m_quitUserData = nullptr;
    void (*m_frameReadyCallback)(void*, OutputId) = nullptr;
    void* m_frameReadyUserData = nullptr;

    std::uint64_t m_framesPresented = 0;
    bool m_stopping = false;
};

} // namespace Phosphor
