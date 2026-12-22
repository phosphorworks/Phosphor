// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/ColorState.h>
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
 * @brief Server implementation of wp_color_manager_v1 (up to version 3).
 *
 * Advertises parametric image description creation, named primaries and transfer
 * functions, Windows-scRGB, Windows-BT.2100 (v3), image description references (v2),
 * 64-bit identities (v2), per-output image descriptions, per-surface color
 * management, and preferred image description feedback.
 */
class WpColorManagementGlobal
{
public:
    WpColorManagementGlobal() = default;
    ~WpColorManagementGlobal();

    WpColorManagementGlobal(const WpColorManagementGlobal&) = delete;
    WpColorManagementGlobal& operator=(const WpColorManagementGlobal&) = delete;

    [[nodiscard]] bool init(Compositor* compositor, wl_display* display);
    void destroy();
    void clearBindings();

    void onOutputRemoved(OutputId outputId);
    void onSurfaceDestroyed(SurfaceId surfaceId);

    /// Notify bound wp_color_management_output_v1 resources and surface feedback objects
    /// that @p outputId's active image description changed.
    void notifyOutputImageDescriptionChanged(OutputId outputId, std::uint64_t newIdentity);

    /// Notify wp_color_management_surface_feedback_v1 resources attached to @p surfaceId
    /// that the surface's preferred image description changed.
    void notifySurfacePreferredChanged(SurfaceId surfaceId, std::uint64_t newIdentity);

    /// Re-evaluate every active surface feedback binding and send preferred_changed /
    /// preferred_changed2 when its preferred image description identity changed.
    void syncAllSurfaceFeedbackPreferred();

    /// Allocate a monotonically increasing non-zero 64-bit image description identity.
    [[nodiscard]] std::uint64_t allocateIdentity() noexcept;

    /// Create a wp_image_description_reference_v1 resource backed by @p desc (v2+).
    wl_resource* createImageDescriptionReference(wl_client* client, std::uint32_t id, const ColorImageDescription& desc,
                                                 bool allowInfo = true);

    [[nodiscard]] bool isPublished() const noexcept
    {
        return m_global != nullptr;
    }

private:
    struct OutputBinding
    {
        WpColorManagementGlobal* owner = nullptr;
        OutputId output;
    };

    struct SurfaceBinding
    {
        WpColorManagementGlobal* owner = nullptr;
        SurfaceId surface;
    };

    struct FeedbackBinding
    {
        WpColorManagementGlobal* owner = nullptr;
        SurfaceId surface;
        std::uint64_t lastSentIdentity = 0;
    };

    struct ParamsCreatorState
    {
        WpColorManagementGlobal* owner = nullptr;
        ColorImageDescription desc = makeDefaultSdrImageDescription(80.0f, 0);
        bool hasTf = false;
        bool hasPrimaries = false;
        bool hasLuminances = false;
        bool hasMasteringPrimaries = false;
        bool hasMasteringLuminance = false;
        bool hasMaxCll = false;
        bool hasMaxFall = false;
        float explicitMinLum = 0.2f;
        float explicitMaxLum = 80.0f;
        float explicitRefLum = 80.0f;
        std::uint32_t explicitMinLumRaw = 2000;
        std::uint32_t explicitMaxLumRaw = 80;
    };

    struct ImageDescriptionState
    {
        WpColorManagementGlobal* owner = nullptr;
        ColorImageDescription desc;
        bool ready = false;
        bool allowInfo = false;
    };

    struct ImageDescriptionReferenceState
    {
        WpColorManagementGlobal* owner = nullptr;
        ColorImageDescription desc;
        bool allowInfo = false;
    };

    wl_resource* createImageDescription(wl_client* client, std::uint32_t version, std::uint32_t id,
                                        const ColorImageDescription& desc, bool ready, bool allowInfo,
                                        std::uint32_t failCause, const char* failMsg);

    static void bindManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void mgrDestroy(wl_client* client, wl_resource* resource);
    static void mgrGetOutput(wl_client* client, wl_resource* resource, std::uint32_t id, wl_resource* outputRes);
    static void mgrGetSurface(wl_client* client, wl_resource* resource, std::uint32_t id, wl_resource* surfaceRes);
    static void mgrGetSurfaceFeedback(wl_client* client, wl_resource* resource, std::uint32_t id,
                                      wl_resource* surfaceRes);
    static void mgrCreateIccCreator(wl_client* client, wl_resource* resource, std::uint32_t id);
    static void mgrCreateParametricCreator(wl_client* client, wl_resource* resource, std::uint32_t id);
    static void mgrCreateWindowsScRgb(wl_client* client, wl_resource* resource, std::uint32_t id);
    static void mgrGetImageDescription(wl_client* client, wl_resource* resource, std::uint32_t id,
                                       wl_resource* referenceRes);
    static void mgrCreateWindowsBt2100(wl_client* client, wl_resource* resource, std::uint32_t id);
    static void refDestroy(wl_client* client, wl_resource* resource);

    static void outDestroy(wl_client* client, wl_resource* resource);
    static void outGetImageDescription(wl_client* client, wl_resource* resource, std::uint32_t id);

    static void surfDestroy(wl_client* client, wl_resource* resource);
    static void surfSetImageDescription(wl_client* client, wl_resource* resource, wl_resource* imageDescRes,
                                        std::uint32_t renderIntent);
    static void surfUnsetImageDescription(wl_client* client, wl_resource* resource);

    static void fbDestroy(wl_client* client, wl_resource* resource);
    static void fbGetPreferred(wl_client* client, wl_resource* resource, std::uint32_t id);
    static void fbGetPreferredParametric(wl_client* client, wl_resource* resource, std::uint32_t id);

    static void paramsCreate(wl_client* client, wl_resource* resource, std::uint32_t id);
    static void paramsSetTfNamed(wl_client* client, wl_resource* resource, std::uint32_t tf);
    static void paramsSetTfPower(wl_client* client, wl_resource* resource, std::uint32_t eexp);
    static void paramsSetPrimariesNamed(wl_client* client, wl_resource* resource, std::uint32_t primaries);
    static void paramsSetPrimaries(wl_client* client, wl_resource* resource, std::int32_t rx, std::int32_t ry,
                                   std::int32_t gx, std::int32_t gy, std::int32_t bx, std::int32_t by, std::int32_t wx,
                                   std::int32_t wy);
    static void paramsSetLuminances(wl_client* client, wl_resource* resource, std::uint32_t minLum,
                                    std::uint32_t maxLum, std::uint32_t refLum);
    static void paramsSetMasteringDisplayPrimaries(wl_client* client, wl_resource* resource, std::int32_t rx,
                                                   std::int32_t ry, std::int32_t gx, std::int32_t gy, std::int32_t bx,
                                                   std::int32_t by, std::int32_t wx, std::int32_t wy);
    static void paramsSetMasteringLuminance(wl_client* client, wl_resource* resource, std::uint32_t minLum,
                                            std::uint32_t maxLum);
    static void paramsSetMaxCll(wl_client* client, wl_resource* resource, std::uint32_t maxCll);
    static void paramsSetMaxFall(wl_client* client, wl_resource* resource, std::uint32_t maxFall);

    static void imgDescDestroy(wl_client* client, wl_resource* resource);
    static void imgDescGetInformation(wl_client* client, wl_resource* resource, std::uint32_t id);

    Compositor* m_compositor = nullptr;
    wl_global* m_global = nullptr;
    std::uint64_t m_nextIdentity = 10;

    std::unordered_map<wl_resource*, std::unique_ptr<OutputBinding>> m_outputs;
    std::unordered_map<wl_resource*, std::unique_ptr<SurfaceBinding>> m_surfaces;
    std::unordered_map<SurfaceId, wl_resource*> m_surfaceToRes;
    std::unordered_map<wl_resource*, std::unique_ptr<FeedbackBinding>> m_feedbacks;
    std::unordered_map<wl_resource*, std::unique_ptr<ParamsCreatorState>> m_paramsCreators;
    std::unordered_map<wl_resource*, std::unique_ptr<ImageDescriptionState>> m_imageDescs;
    std::unordered_map<wl_resource*, std::unique_ptr<ImageDescriptionReferenceState>> m_references;
};

} // namespace Phosphor
