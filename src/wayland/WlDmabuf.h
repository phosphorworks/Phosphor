// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <backend/DmabufTypes.h>
#include <core/Handle.h>

#include <cstdint>
#include <memory>
#include <span>
#include <sys/types.h>
#include <unordered_map>
#include <vector>

struct wl_array;
struct wl_client;
struct wl_display;
struct wl_global;
struct wl_resource;

namespace Phosphor {

class Compositor;

/**
 * @brief Server implementation of zwp_linux_dmabuf_v1 (up to version 6) with feedback
 *        and buffer params validation/import at creation time (workspace#6, #32).
 */
class WlDmabufGlobal
{
public:
    WlDmabufGlobal() = default;
    ~WlDmabufGlobal();

    WlDmabufGlobal(const WlDmabufGlobal&) = delete;
    WlDmabufGlobal& operator=(const WlDmabufGlobal&) = delete;

    [[nodiscard]] bool init(Compositor* compositor, wl_display* display);
    void shutdown();

    /// Configure the advertised DRM main device and supported (format, modifier) table.
    void setFeedbackConfig(dev_t mainDeviceId, std::vector<DrmFormatModifier> formats);

    /// Update per-surface direct-scanout feedback tranche (with duplicate suppression).
    /// When @p active is true, prepends a ZWP_LINUX_DMABUF_FEEDBACK_V1_TRANCHE_FLAGS_SCANOUT
    /// tranche targeting @p targetDeviceId with @p scanoutFormats (which may include
    /// plane-only formats such as NV12 not in the default QRhi tranche).
    void setSurfaceScanoutTranche(SurfaceId surfaceId, bool active, dev_t targetDeviceId,
                                  std::span<const DrmFormatModifier> scanoutFormats);

    /// True if @p fm is advertised in either the default tranche or any active scanout tranche.
    [[nodiscard]] bool isFormatAdvertised(const DrmFormatModifier& fm) const noexcept;

    /// True if @p fm is advertised only in an active scanout tranche and not in the default tranche.
    [[nodiscard]] bool isScanoutOnlyFormat(const DrmFormatModifier& fm) const noexcept;

    [[nodiscard]] dev_t mainDeviceId() const noexcept
    {
        return m_mainDeviceId;
    }

    [[nodiscard]] const std::vector<DrmFormatModifier>& formats() const noexcept
    {
        return m_formats;
    }

    /// Look up BufferId for a wl_buffer created by this global (returns invalid if not a dmabuf).
    [[nodiscard]] BufferId bufferIdFromResource(wl_resource* resource) const noexcept;

    /// Mark any surface feedback objects attached to @p surfaceId inert.
    void onSurfaceDestroyed(SurfaceId surfaceId);

private:
    struct ParamsBinding
    {
        WlDmabufGlobal* owner = nullptr;
        ClientDmabufDesc desc;
        std::uint32_t planeMask = 0;
        bool hasModifier = false;
        bool used = false;

        ~ParamsBinding()
        {
            desc.closeFds();
        }
    };

    struct SurfaceScanoutTranche
    {
        bool active = false;
        dev_t targetDeviceId = 0;
        std::vector<DrmFormatModifier> formats;
        std::uint64_t revision = 0;
    };

    struct FeedbackBinding
    {
        WlDmabufGlobal* owner = nullptr;
        SurfaceId surface;
        bool isSurfaceFeedback = false;
        bool inert = false;
        bool hasSentFeedback = false;
        std::uint64_t lastSentDefaultRev = 0;
        bool lastSentScanoutActive = false;
        dev_t lastSentScanoutDevice = 0;
        std::uint64_t lastSentScanoutRev = 0;
    };

    struct BufferBinding
    {
        WlDmabufGlobal* owner = nullptr;
        BufferId bufferId;
    };

    void sendFeedback(wl_resource* feedbackRes, FeedbackBinding* binding = nullptr);
    [[nodiscard]] int createSealedFormatTableFd(const std::vector<DrmFormatModifier>& tableFormats,
                                                std::uint32_t& outByteSize) const noexcept;
    [[nodiscard]] bool validateParams(wl_resource* paramsRes, ParamsBinding& params, std::int32_t width,
                                      std::int32_t height, std::uint32_t format, std::uint32_t flags,
                                      bool immediate) const;
    [[nodiscard]] wl_resource* createDmabufWlBuffer(wl_client* client, std::uint32_t bufferIdHint,
                                                    ParamsBinding& params, std::int32_t width, std::int32_t height,
                                                    std::uint32_t format, std::uint32_t flags, bool immediate,
                                                    wl_resource* paramsRes);

    static void bindDmabuf(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void dmabufDestroy(wl_client* client, wl_resource* resource);
    static void dmabufCreateParams(wl_client* client, wl_resource* resource, std::uint32_t paramsId);
    static void dmabufGetDefaultFeedback(wl_client* client, wl_resource* resource, std::uint32_t id);
    static void dmabufGetSurfaceFeedback(wl_client* client, wl_resource* resource, std::uint32_t id,
                                         wl_resource* surfaceRes);

    static void paramsDestroy(wl_client* client, wl_resource* resource);
    static void paramsAdd(wl_client* client, wl_resource* resource, std::int32_t fd, std::uint32_t planeIdx,
                          std::uint32_t offset, std::uint32_t stride, std::uint32_t modifierHi,
                          std::uint32_t modifierLo);
    static void paramsCreate(wl_client* client, wl_resource* resource, std::int32_t width, std::int32_t height,
                             std::uint32_t format, std::uint32_t flags);
    static void paramsCreateImmed(wl_client* client, wl_resource* resource, std::uint32_t bufferId, std::int32_t width,
                                  std::int32_t height, std::uint32_t format, std::uint32_t flags);
    static void paramsSetSamplingDevice(wl_client* client, wl_resource* resource, wl_array* device);

    static void feedbackDestroy(wl_client* client, wl_resource* resource);
    static void bufferDestroy(wl_client* client, wl_resource* resource);

    Compositor* m_compositor = nullptr;
    wl_display* m_display = nullptr;
    wl_global* m_global = nullptr;
    dev_t m_mainDeviceId = 0;
    std::vector<DrmFormatModifier> m_formats;
    std::vector<DrmFormatModifier> m_knownScanoutFormats;
    std::uint64_t m_defaultFeedbackRevision = 1;
    std::unordered_map<SurfaceId, SurfaceScanoutTranche> m_surfaceScanoutTranches;

    std::unordered_map<wl_resource*, std::unique_ptr<ParamsBinding>> m_paramsBindings;
    std::unordered_map<wl_resource*, std::unique_ptr<FeedbackBinding>> m_feedbackBindings;
    std::unordered_map<wl_resource*, std::unique_ptr<BufferBinding>> m_bufferBindings;
};

} // namespace Phosphor
