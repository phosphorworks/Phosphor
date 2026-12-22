// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/WpColorManagement.h>

#include <core/Compositor.h>

#include <wayland-server-core.h>

#ifdef PHOSPHOR_HAVE_COLOR_MANAGEMENT
#include "color-management-v1-server-protocol.h"
#endif

#include <algorithm>
#include <cmath>
#include <vector>

namespace Phosphor {

namespace {
#ifdef PHOSPHOR_HAVE_COLOR_MANAGEMENT
#if defined(WP_COLOR_MANAGER_V1_CREATE_WINDOWS_BT2100_SINCE_VERSION)
constexpr std::uint32_t kMaxColorManagementVersion = 3;
#elif defined(WP_COLOR_MANAGER_V1_GET_IMAGE_DESCRIPTION_SINCE_VERSION)
constexpr std::uint32_t kMaxColorManagementVersion = 2;
#else
constexpr std::uint32_t kMaxColorManagementVersion = 1;
#endif
constexpr float kCoordScale = 1000000.0f;
constexpr float kMinLumScale = 10000.0f;
constexpr float kPowerScale = 10000.0f;

[[nodiscard]] std::uint32_t maxColorManagementVersion() noexcept
{
    return std::min<std::uint32_t>(kMaxColorManagementVersion,
                                   static_cast<std::uint32_t>(wp_color_manager_v1_interface.version));
}

void sendFeedbackPreferredChanged(wl_resource* res, std::uint64_t identity)
{
#ifdef WP_COLOR_MANAGEMENT_SURFACE_FEEDBACK_V1_PREFERRED_CHANGED2_SINCE_VERSION
    if (wl_resource_get_version(res) >= WP_COLOR_MANAGEMENT_SURFACE_FEEDBACK_V1_PREFERRED_CHANGED2_SINCE_VERSION) {
        wp_color_management_surface_feedback_v1_send_preferred_changed2(
            res, static_cast<std::uint32_t>(identity >> 32), static_cast<std::uint32_t>(identity & 0xFFFFFFFFu));
        return;
    }
#endif
    wp_color_management_surface_feedback_v1_send_preferred_changed(res,
                                                                   static_cast<std::uint32_t>(identity & 0xFFFFFFFFu));
}

[[nodiscard]] std::int32_t toProtocolCoord(float v) noexcept
{
    return static_cast<std::int32_t>(std::lround(static_cast<double>(v) * static_cast<double>(kCoordScale)));
}

[[nodiscard]] std::uint32_t toProtocolMinLum(float nits) noexcept
{
    const double scaled = std::max(0.0, static_cast<double>(nits) * static_cast<double>(kMinLumScale));
    return static_cast<std::uint32_t>(std::lround(scaled));
}

[[nodiscard]] std::uint32_t toProtocolLum(float nits) noexcept
{
    return static_cast<std::uint32_t>(std::lround(std::max(1.0, static_cast<double>(nits))));
}

[[nodiscard]] bool mapNamedTf(std::uint32_t protoTf, int resourceVersion, TransferFunction& outTf) noexcept
{
    switch (protoTf) {
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_BT1886:
        outTf = TransferFunction::Bt1886;
        return true;
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22:
        outTf = TransferFunction::Gamma22;
        return true;
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA28:
        outTf = TransferFunction::Gamma28;
        return true;
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_EXT_LINEAR:
        outTf = TransferFunction::ExtLinear;
        return true;
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB:
#ifdef WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_COMPOUND_POWER_2_4_SINCE_VERSION
        if (resourceVersion >= WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_COMPOUND_POWER_2_4_SINCE_VERSION) {
            return false;
        }
#endif
        outTf = TransferFunction::Srgb;
        return true;
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_EXT_SRGB:
#ifdef WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_COMPOUND_POWER_2_4_SINCE_VERSION
        if (resourceVersion >= WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_COMPOUND_POWER_2_4_SINCE_VERSION) {
            return false;
        }
#endif
        outTf = TransferFunction::ExtSrgb;
        return true;
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ:
        outTf = TransferFunction::St2084Pq;
        return true;
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_HLG:
        outTf = TransferFunction::Hlg;
        return true;
#ifdef WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_COMPOUND_POWER_2_4_SINCE_VERSION
    case WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_COMPOUND_POWER_2_4:
        if (resourceVersion < WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_COMPOUND_POWER_2_4_SINCE_VERSION) {
            return false;
        }
        outTf = TransferFunction::CompoundPower24;
        return true;
#endif
    default:
        (void)resourceVersion;
        return false;
    }
}

[[nodiscard]] std::uint32_t toProtocolNamedTf(TransferFunction tf, int resourceVersion) noexcept
{
    switch (tf) {
    case TransferFunction::Bt1886:
        return WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_BT1886;
    case TransferFunction::Gamma22:
        return WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22;
    case TransferFunction::Gamma28:
        return WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA28;
    case TransferFunction::ExtLinear:
        return WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_EXT_LINEAR;
    case TransferFunction::Srgb:
    case TransferFunction::CompoundPower24:
#ifdef WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_COMPOUND_POWER_2_4_SINCE_VERSION
        if (resourceVersion >= WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_COMPOUND_POWER_2_4_SINCE_VERSION) {
            return WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_COMPOUND_POWER_2_4;
        }
#endif
        (void)resourceVersion;
        return WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB;
    case TransferFunction::ExtSrgb:
        return WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_EXT_SRGB;
    case TransferFunction::St2084Pq:
        return WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ;
    case TransferFunction::Hlg:
        return WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_HLG;
    case TransferFunction::CustomPower:
        return 0;
    }
    return WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB;
}

[[nodiscard]] bool mapNamedPrimaries(std::uint32_t protoPrim, ColorPrimaries& outPrim) noexcept
{
    switch (protoPrim) {
    case WP_COLOR_MANAGER_V1_PRIMARIES_SRGB:
        outPrim = ColorPrimaries::Srgb;
        return true;
    case WP_COLOR_MANAGER_V1_PRIMARIES_BT2020:
        outPrim = ColorPrimaries::Bt2020;
        return true;
    case WP_COLOR_MANAGER_V1_PRIMARIES_DCI_P3:
        outPrim = ColorPrimaries::DciP3;
        return true;
    case WP_COLOR_MANAGER_V1_PRIMARIES_DISPLAY_P3:
        outPrim = ColorPrimaries::DisplayP3;
        return true;
    case WP_COLOR_MANAGER_V1_PRIMARIES_ADOBE_RGB:
        outPrim = ColorPrimaries::AdobeRgb;
        return true;
    default:
        return false;
    }
}

[[nodiscard]] std::uint32_t toProtocolNamedPrimaries(ColorPrimaries p) noexcept
{
    switch (p) {
    case ColorPrimaries::Srgb:
        return WP_COLOR_MANAGER_V1_PRIMARIES_SRGB;
    case ColorPrimaries::Bt2020:
        return WP_COLOR_MANAGER_V1_PRIMARIES_BT2020;
    case ColorPrimaries::DciP3:
        return WP_COLOR_MANAGER_V1_PRIMARIES_DCI_P3;
    case ColorPrimaries::DisplayP3:
        return WP_COLOR_MANAGER_V1_PRIMARIES_DISPLAY_P3;
    case ColorPrimaries::AdobeRgb:
        return WP_COLOR_MANAGER_V1_PRIMARIES_ADOBE_RGB;
    case ColorPrimaries::Custom:
        return 0;
    }
    return 0;
}

[[nodiscard]] bool mapRenderIntent(std::uint32_t protoIntent, int resourceVersion, RenderIntent& outIntent) noexcept
{
    switch (protoIntent) {
    case WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL:
        outIntent = RenderIntent::Perceptual;
        return true;
    case WP_COLOR_MANAGER_V1_RENDER_INTENT_RELATIVE:
        outIntent = RenderIntent::Relative;
        return true;
    case WP_COLOR_MANAGER_V1_RENDER_INTENT_SATURATION:
        outIntent = RenderIntent::Saturation;
        return true;
    case WP_COLOR_MANAGER_V1_RENDER_INTENT_ABSOLUTE:
        outIntent = RenderIntent::Absolute;
        return true;
    case WP_COLOR_MANAGER_V1_RENDER_INTENT_RELATIVE_BPC:
        outIntent = RenderIntent::RelativeBpc;
        return true;
#ifdef WP_COLOR_MANAGER_V1_RENDER_INTENT_ABSOLUTE_NO_ADAPTATION_SINCE_VERSION
    case WP_COLOR_MANAGER_V1_RENDER_INTENT_ABSOLUTE_NO_ADAPTATION:
        if (resourceVersion < WP_COLOR_MANAGER_V1_RENDER_INTENT_ABSOLUTE_NO_ADAPTATION_SINCE_VERSION) {
            return false;
        }
        outIntent = RenderIntent::AbsoluteNoAdaptation;
        return true;
#endif
    default:
        (void)resourceVersion;
        return false;
    }
}

void defaultLuminancesForTf(TransferFunction tf, float& outMin, float& outMax, float& outRef) noexcept
{
    switch (tf) {
    case TransferFunction::Bt1886:
        outMin = 0.01f;
        outMax = 100.0f;
        outRef = 100.0f;
        break;
    case TransferFunction::St2084Pq:
        outMin = 0.005f;
        outMax = 10000.0f;
        outRef = 203.0f;
        break;
    case TransferFunction::Hlg:
        outMin = 0.005f;
        outMax = 1000.0f;
        outRef = 203.0f;
        break;
    case TransferFunction::Srgb:
    case TransferFunction::CompoundPower24:
    case TransferFunction::ExtLinear:
    case TransferFunction::Gamma22:
    case TransferFunction::Gamma28:
    case TransferFunction::ExtSrgb:
    case TransferFunction::CustomPower:
    default:
        outMin = 0.2f;
        outMax = 80.0f;
        outRef = 80.0f;
        break;
    }
}

#endif // PHOSPHOR_HAVE_COLOR_MANAGEMENT

} // namespace

WpColorManagementGlobal::~WpColorManagementGlobal()
{
    destroy();
}

bool WpColorManagementGlobal::init(Compositor* compositor, wl_display* display)
{
    destroy();
    m_compositor = compositor;
#ifdef PHOSPHOR_HAVE_COLOR_MANAGEMENT
    if (!compositor || !display) {
        return false;
    }
    m_global = wl_global_create(display, &wp_color_manager_v1_interface, static_cast<int>(maxColorManagementVersion()),
                                this, &bindManager);
    return m_global != nullptr;
#else
    (void)display;
    return true;
#endif
}

void WpColorManagementGlobal::clearBindings()
{
    for (auto& [res, _] : m_outputs) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_outputs.clear();
    for (auto& [res, _] : m_surfaces) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_surfaces.clear();
    m_surfaceToRes.clear();
    for (auto& [res, _] : m_feedbacks) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_feedbacks.clear();
    for (auto& [res, _] : m_paramsCreators) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_paramsCreators.clear();
    for (auto& [res, _] : m_imageDescs) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_imageDescs.clear();
    for (auto& [res, _] : m_references) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_references.clear();
}

void WpColorManagementGlobal::destroy()
{
    if (m_global) {
        wl_global_destroy(m_global);
        m_global = nullptr;
    }
    clearBindings();
    m_compositor = nullptr;
}

std::uint64_t WpColorManagementGlobal::allocateIdentity() noexcept
{
    std::uint64_t id = m_nextIdentity++;
    if ((id & 0xFFFFFFFFu) == 0u) {
        id = m_nextIdentity++;
    }
    return id;
}

wl_resource* WpColorManagementGlobal::createImageDescriptionReference(wl_client* client, std::uint32_t id,
                                                                      const ColorImageDescription& desc, bool allowInfo)
{
#if defined(PHOSPHOR_HAVE_COLOR_MANAGEMENT) && defined(WP_COLOR_MANAGER_V1_GET_IMAGE_DESCRIPTION_SINCE_VERSION)
    if (!client) {
        return nullptr;
    }
    wl_resource* refRes = wl_resource_create(client, &wp_image_description_reference_v1_interface, 1, id);
    if (!refRes) {
        wl_client_post_no_memory(client);
        return nullptr;
    }
    auto state = std::make_unique<ImageDescriptionReferenceState>();
    state->owner = this;
    state->desc = desc;
    if (state->desc.identity == 0) {
        state->desc.identity = allocateIdentity();
    }
    state->allowInfo = allowInfo;
    ImageDescriptionReferenceState* raw = state.get();
    m_references.emplace(refRes, std::move(state));

    static constexpr struct wp_image_description_reference_v1_interface kRefIface = {
        .destroy = &refDestroy,
    };
    wl_resource_set_implementation(refRes, &kRefIface, raw, [](wl_resource* r) {
        auto* s = static_cast<ImageDescriptionReferenceState*>(wl_resource_get_user_data(r));
        if (s && s->owner) {
            s->owner->m_references.erase(r);
        }
    });
    return refRes;
#else
    (void)client;
    (void)id;
    (void)desc;
    (void)allowInfo;
    return nullptr;
#endif
}

void WpColorManagementGlobal::onOutputRemoved(OutputId outputId)
{
    if (!outputId.isValid()) {
        return;
    }
    for (auto& [res, binding] : m_outputs) {
        if (binding && binding->output == outputId) {
            binding->output = OutputId{};
        }
    }
}

void WpColorManagementGlobal::onSurfaceDestroyed(SurfaceId surfaceId)
{
    if (!surfaceId.isValid()) {
        return;
    }
    m_surfaceToRes.erase(surfaceId);
    for (auto& [res, binding] : m_surfaces) {
        if (binding && binding->surface == surfaceId) {
            binding->surface = SurfaceId{};
        }
    }
    for (auto& [res, fb] : m_feedbacks) {
        if (fb && fb->surface == surfaceId) {
            fb->surface = SurfaceId{};
        }
    }
}

void WpColorManagementGlobal::notifyOutputImageDescriptionChanged(OutputId outputId, std::uint64_t newIdentity)
{
#ifdef PHOSPHOR_HAVE_COLOR_MANAGEMENT
    if (!outputId.isValid()) {
        return;
    }
    std::vector<wl_resource*> outTargets;
    for (const auto& [res, binding] : m_outputs) {
        if (binding && binding->output == outputId) {
            outTargets.push_back(res);
        }
    }
    for (wl_resource* res : outTargets) {
        wp_color_management_output_v1_send_image_description_changed(res);
    }

    if (m_compositor) {
        std::vector<wl_resource*> fbTargets;
        for (const auto& [res, fb] : m_feedbacks) {
            if (fb && fb->surface.isValid() && m_compositor->preferredOutputForSurface(fb->surface) == outputId
                && fb->lastSentIdentity != newIdentity) {
                fb->lastSentIdentity = newIdentity;
                fbTargets.push_back(res);
            }
        }
        for (wl_resource* res : fbTargets) {
            sendFeedbackPreferredChanged(res, newIdentity);
        }
    }
#else
    (void)outputId;
    (void)newIdentity;
#endif
}

void WpColorManagementGlobal::notifySurfacePreferredChanged(SurfaceId surfaceId, std::uint64_t newIdentity)
{
#ifdef PHOSPHOR_HAVE_COLOR_MANAGEMENT
    if (!surfaceId.isValid()) {
        return;
    }
    std::vector<wl_resource*> targets;
    for (const auto& [res, fb] : m_feedbacks) {
        if (fb && fb->surface == surfaceId && fb->lastSentIdentity != newIdentity) {
            fb->lastSentIdentity = newIdentity;
            targets.push_back(res);
        }
    }
    for (wl_resource* res : targets) {
        sendFeedbackPreferredChanged(res, newIdentity);
    }
#else
    (void)surfaceId;
    (void)newIdentity;
#endif
}

void WpColorManagementGlobal::syncAllSurfaceFeedbackPreferred()
{
#ifdef PHOSPHOR_HAVE_COLOR_MANAGEMENT
    if (!m_compositor) {
        return;
    }
    std::vector<std::pair<wl_resource*, std::uint64_t>> updates;
    for (const auto& [res, fb] : m_feedbacks) {
        if (!fb || !fb->surface.isValid()) {
            continue;
        }
        const std::uint64_t nextId = m_compositor->preferredColorDescriptionForSurface(fb->surface).identity;
        if (nextId != fb->lastSentIdentity) {
            fb->lastSentIdentity = nextId;
            updates.emplace_back(res, nextId);
        }
    }
    for (const auto& [res, nextId] : updates) {
        sendFeedbackPreferredChanged(res, nextId);
    }
#endif
}

#ifdef PHOSPHOR_HAVE_COLOR_MANAGEMENT

wl_resource* WpColorManagementGlobal::createImageDescription(wl_client* client, std::uint32_t version, std::uint32_t id,
                                                             const ColorImageDescription& desc, bool ready,
                                                             bool allowInfo, std::uint32_t failCause,
                                                             const char* failMsg)
{
    wl_resource* descRes =
        wl_resource_create(client, &wp_image_description_v1_interface, static_cast<int>(version), id);
    if (!descRes) {
        wl_client_post_no_memory(client);
        return nullptr;
    }

    auto state = std::make_unique<ImageDescriptionState>();
    state->owner = this;
    state->desc = desc;
    if (ready && state->desc.identity == 0) {
        state->desc.identity = allocateIdentity();
    }
    state->ready = ready;
    state->allowInfo = allowInfo;
    ImageDescriptionState* raw = state.get();
    m_imageDescs.emplace(descRes, std::move(state));

    static constexpr struct wp_image_description_v1_interface kImgDescIface = {
        .destroy = &imgDescDestroy,
        .get_information = &imgDescGetInformation,
    };
    wl_resource_set_implementation(descRes, &kImgDescIface, raw, [](wl_resource* r) {
        auto* s = static_cast<ImageDescriptionState*>(wl_resource_get_user_data(r));
        if (s && s->owner) {
            s->owner->m_imageDescs.erase(r);
        }
    });

    if (ready) {
#ifdef WP_IMAGE_DESCRIPTION_V1_READY2_SINCE_VERSION
        if (wl_resource_get_version(descRes) >= WP_IMAGE_DESCRIPTION_V1_READY2_SINCE_VERSION) {
            wp_image_description_v1_send_ready2(descRes, static_cast<std::uint32_t>(raw->desc.identity >> 32),
                                                static_cast<std::uint32_t>(raw->desc.identity & 0xFFFFFFFFu));
        } else
#endif
        {
            wp_image_description_v1_send_ready(descRes, static_cast<std::uint32_t>(raw->desc.identity & 0xFFFFFFFFu));
        }
    } else {
        wp_image_description_v1_send_failed(descRes, failCause, failMsg ? failMsg : "unsupported image description");
    }
    return descRes;
}

void WpColorManagementGlobal::bindManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<WpColorManagementGlobal*>(data);
    if (!self) {
        return;
    }
    const std::uint32_t boundVer = std::min(version, maxColorManagementVersion());
    wl_resource* res = wl_resource_create(client, &wp_color_manager_v1_interface, static_cast<int>(boundVer), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static constexpr struct wp_color_manager_v1_interface kMgrIface = {
        .destroy = &mgrDestroy,
        .get_output = &mgrGetOutput,
        .get_surface = &mgrGetSurface,
        .get_surface_feedback = &mgrGetSurfaceFeedback,
        .create_icc_creator = &mgrCreateIccCreator,
        .create_parametric_creator = &mgrCreateParametricCreator,
        .create_windows_scrgb = &mgrCreateWindowsScRgb,
#ifdef WP_COLOR_MANAGER_V1_GET_IMAGE_DESCRIPTION_SINCE_VERSION
        .get_image_description = &mgrGetImageDescription,
#endif
#ifdef WP_COLOR_MANAGER_V1_CREATE_WINDOWS_BT2100_SINCE_VERSION
        .create_windows_bt2100 = &mgrCreateWindowsBt2100,
#endif
    };
    wl_resource_set_implementation(res, &kMgrIface, self, nullptr);

    wp_color_manager_v1_send_supported_intent(res, WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL);
    wp_color_manager_v1_send_supported_intent(res, WP_COLOR_MANAGER_V1_RENDER_INTENT_RELATIVE);
    wp_color_manager_v1_send_supported_intent(res, WP_COLOR_MANAGER_V1_RENDER_INTENT_SATURATION);
    wp_color_manager_v1_send_supported_intent(res, WP_COLOR_MANAGER_V1_RENDER_INTENT_ABSOLUTE);
    wp_color_manager_v1_send_supported_intent(res, WP_COLOR_MANAGER_V1_RENDER_INTENT_RELATIVE_BPC);
#ifdef WP_COLOR_MANAGER_V1_RENDER_INTENT_ABSOLUTE_NO_ADAPTATION_SINCE_VERSION
    if (boundVer >= WP_COLOR_MANAGER_V1_RENDER_INTENT_ABSOLUTE_NO_ADAPTATION_SINCE_VERSION) {
        wp_color_manager_v1_send_supported_intent(res, WP_COLOR_MANAGER_V1_RENDER_INTENT_ABSOLUTE_NO_ADAPTATION);
    }
#endif

    wp_color_manager_v1_send_supported_feature(res, WP_COLOR_MANAGER_V1_FEATURE_PARAMETRIC);
    wp_color_manager_v1_send_supported_feature(res, WP_COLOR_MANAGER_V1_FEATURE_SET_PRIMARIES);
    wp_color_manager_v1_send_supported_feature(res, WP_COLOR_MANAGER_V1_FEATURE_SET_TF_POWER);
    wp_color_manager_v1_send_supported_feature(res, WP_COLOR_MANAGER_V1_FEATURE_SET_LUMINANCES);
    wp_color_manager_v1_send_supported_feature(res, WP_COLOR_MANAGER_V1_FEATURE_SET_MASTERING_DISPLAY_PRIMARIES);
    wp_color_manager_v1_send_supported_feature(res, WP_COLOR_MANAGER_V1_FEATURE_WINDOWS_SCRGB);
#ifdef WP_COLOR_MANAGER_V1_CREATE_WINDOWS_BT2100_SINCE_VERSION
    if (boundVer >= WP_COLOR_MANAGER_V1_CREATE_WINDOWS_BT2100_SINCE_VERSION) {
        wp_color_manager_v1_send_supported_feature(res, WP_COLOR_MANAGER_V1_FEATURE_WINDOWS_BT2100);
    }
#endif

    wp_color_manager_v1_send_supported_tf_named(res, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_BT1886);
    wp_color_manager_v1_send_supported_tf_named(res, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22);
    wp_color_manager_v1_send_supported_tf_named(res, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA28);
    wp_color_manager_v1_send_supported_tf_named(res, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_EXT_LINEAR);
#ifdef WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_COMPOUND_POWER_2_4_SINCE_VERSION
    if (boundVer < WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_COMPOUND_POWER_2_4_SINCE_VERSION) {
        wp_color_manager_v1_send_supported_tf_named(res, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB);
        wp_color_manager_v1_send_supported_tf_named(res, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_EXT_SRGB);
    }
#else
    wp_color_manager_v1_send_supported_tf_named(res, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB);
    wp_color_manager_v1_send_supported_tf_named(res, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_EXT_SRGB);
#endif
    wp_color_manager_v1_send_supported_tf_named(res, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ);
    wp_color_manager_v1_send_supported_tf_named(res, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_HLG);
#ifdef WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_COMPOUND_POWER_2_4_SINCE_VERSION
    if (boundVer >= WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_COMPOUND_POWER_2_4_SINCE_VERSION) {
        wp_color_manager_v1_send_supported_tf_named(res, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_COMPOUND_POWER_2_4);
    }
#endif

    wp_color_manager_v1_send_supported_primaries_named(res, WP_COLOR_MANAGER_V1_PRIMARIES_SRGB);
    wp_color_manager_v1_send_supported_primaries_named(res, WP_COLOR_MANAGER_V1_PRIMARIES_BT2020);
    wp_color_manager_v1_send_supported_primaries_named(res, WP_COLOR_MANAGER_V1_PRIMARIES_DCI_P3);
    wp_color_manager_v1_send_supported_primaries_named(res, WP_COLOR_MANAGER_V1_PRIMARIES_DISPLAY_P3);
    wp_color_manager_v1_send_supported_primaries_named(res, WP_COLOR_MANAGER_V1_PRIMARIES_ADOBE_RGB);

    wp_color_manager_v1_send_done(res);
}

void WpColorManagementGlobal::mgrDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WpColorManagementGlobal::mgrGetOutput(wl_client* client, wl_resource* resource, std::uint32_t id,
                                           wl_resource* outputRes)
{
    auto* self = static_cast<WpColorManagementGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        return;
    }
    const OutputId outputId = self->m_compositor->outputIdFromResource(outputRes);
    wl_resource* outRes =
        wl_resource_create(client, &wp_color_management_output_v1_interface, wl_resource_get_version(resource), id);
    if (!outRes) {
        wl_client_post_no_memory(client);
        return;
    }

    auto binding = std::make_unique<OutputBinding>();
    binding->owner = self;
    binding->output = outputId;
    OutputBinding* raw = binding.get();
    self->m_outputs.emplace(outRes, std::move(binding));

    static constexpr struct wp_color_management_output_v1_interface kOutIface = {
        .destroy = &outDestroy,
        .get_image_description = &outGetImageDescription,
    };
    wl_resource_set_implementation(outRes, &kOutIface, raw, [](wl_resource* r) {
        auto* b = static_cast<OutputBinding*>(wl_resource_get_user_data(r));
        if (b && b->owner) {
            b->owner->m_outputs.erase(r);
        }
    });
}

void WpColorManagementGlobal::mgrGetSurface(wl_client* client, wl_resource* resource, std::uint32_t id,
                                            wl_resource* surfaceRes)
{
    auto* self = static_cast<WpColorManagementGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        return;
    }
    const SurfaceId surfId = self->m_compositor->surfaceIdFromResource(surfaceRes);
    if (!surfId.isValid()) {
        return;
    }
    if (self->m_surfaceToRes.find(surfId) != self->m_surfaceToRes.end()) {
        wl_resource_post_error(resource, WP_COLOR_MANAGER_V1_ERROR_SURFACE_EXISTS,
                               "wl_surface already has a wp_color_management_surface_v1 object");
        return;
    }

    wl_resource* surfRes =
        wl_resource_create(client, &wp_color_management_surface_v1_interface, wl_resource_get_version(resource), id);
    if (!surfRes) {
        wl_client_post_no_memory(client);
        return;
    }

    auto binding = std::make_unique<SurfaceBinding>();
    binding->owner = self;
    binding->surface = surfId;
    SurfaceBinding* raw = binding.get();
    self->m_surfaces.emplace(surfRes, std::move(binding));
    self->m_surfaceToRes[surfId] = surfRes;

    static constexpr struct wp_color_management_surface_v1_interface kSurfIface = {
        .destroy = &surfDestroy,
        .set_image_description = &surfSetImageDescription,
        .unset_image_description = &surfUnsetImageDescription,
    };
    wl_resource_set_implementation(surfRes, &kSurfIface, raw, [](wl_resource* r) {
        auto* b = static_cast<SurfaceBinding*>(wl_resource_get_user_data(r));
        if (!b || !b->owner) {
            return;
        }
        WpColorManagementGlobal* owner = b->owner;
        if (b->surface.isValid()) {
            if (owner->m_compositor) {
                owner->m_compositor->clearSurfacePendingColorDescription(b->surface);
            }
            if (auto it = owner->m_surfaceToRes.find(b->surface);
                it != owner->m_surfaceToRes.end() && it->second == r) {
                owner->m_surfaceToRes.erase(it);
            }
        }
        owner->m_surfaces.erase(r);
    });
}

void WpColorManagementGlobal::mgrGetSurfaceFeedback(wl_client* client, wl_resource* resource, std::uint32_t id,
                                                    wl_resource* surfaceRes)
{
    auto* self = static_cast<WpColorManagementGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        return;
    }
    const SurfaceId surfId = self->m_compositor->surfaceIdFromResource(surfaceRes);
    wl_resource* fbRes = wl_resource_create(client, &wp_color_management_surface_feedback_v1_interface,
                                            wl_resource_get_version(resource), id);
    if (!fbRes) {
        wl_client_post_no_memory(client);
        return;
    }

    auto binding = std::make_unique<FeedbackBinding>();
    binding->owner = self;
    binding->surface = surfId;
    if (surfId.isValid()) {
        binding->lastSentIdentity = self->m_compositor->preferredColorDescriptionForSurface(surfId).identity;
    }
    FeedbackBinding* raw = binding.get();
    self->m_feedbacks.emplace(fbRes, std::move(binding));

    static constexpr struct wp_color_management_surface_feedback_v1_interface kFbIface = {
        .destroy = &fbDestroy,
        .get_preferred = &fbGetPreferred,
        .get_preferred_parametric = &fbGetPreferredParametric,
    };
    wl_resource_set_implementation(fbRes, &kFbIface, raw, [](wl_resource* r) {
        auto* b = static_cast<FeedbackBinding*>(wl_resource_get_user_data(r));
        if (b && b->owner) {
            b->owner->m_feedbacks.erase(r);
        }
    });
}

void WpColorManagementGlobal::mgrCreateIccCreator(wl_client*, wl_resource* resource, std::uint32_t)
{
    wl_resource_post_error(resource, WP_COLOR_MANAGER_V1_ERROR_UNSUPPORTED_FEATURE,
                           "icc_v2_v4 feature is not advertised");
}

void WpColorManagementGlobal::mgrCreateParametricCreator(wl_client* client, wl_resource* resource, std::uint32_t id)
{
    auto* self = static_cast<WpColorManagementGlobal*>(wl_resource_get_user_data(resource));
    if (!self) {
        return;
    }
    wl_resource* creatorRes = wl_resource_create(client, &wp_image_description_creator_params_v1_interface,
                                                 wl_resource_get_version(resource), id);
    if (!creatorRes) {
        wl_client_post_no_memory(client);
        return;
    }

    auto state = std::make_unique<ParamsCreatorState>();
    state->owner = self;
    ParamsCreatorState* raw = state.get();
    self->m_paramsCreators.emplace(creatorRes, std::move(state));

    static constexpr struct wp_image_description_creator_params_v1_interface kParamsIface = {
        .create = &paramsCreate,
        .set_tf_named = &paramsSetTfNamed,
        .set_tf_power = &paramsSetTfPower,
        .set_primaries_named = &paramsSetPrimariesNamed,
        .set_primaries = &paramsSetPrimaries,
        .set_luminances = &paramsSetLuminances,
        .set_mastering_display_primaries = &paramsSetMasteringDisplayPrimaries,
        .set_mastering_luminance = &paramsSetMasteringLuminance,
        .set_max_cll = &paramsSetMaxCll,
        .set_max_fall = &paramsSetMaxFall,
    };
    wl_resource_set_implementation(creatorRes, &kParamsIface, raw, [](wl_resource* r) {
        auto* s = static_cast<ParamsCreatorState*>(wl_resource_get_user_data(r));
        if (s && s->owner) {
            s->owner->m_paramsCreators.erase(r);
        }
    });
}

void WpColorManagementGlobal::mgrCreateWindowsScRgb(wl_client* client, wl_resource* resource, std::uint32_t id)
{
    auto* self = static_cast<WpColorManagementGlobal*>(wl_resource_get_user_data(resource));
    if (!self) {
        return;
    }
    ColorImageDescription desc{};
    desc.identity = self->allocateIdentity();
    desc.primaries = ColorPrimaries::Srgb;
    desc.primariesCoords = namedPrimariesCoords(ColorPrimaries::Srgb);
    desc.transfer = TransferFunction::ExtLinear;
    desc.minLuminanceNits = 0.0f;
    desc.maxLuminanceNits = 10000.0f;
    desc.referenceLuminanceNits = 203.0f;
    desc.isWindowsScRgb = true;

    self->createImageDescription(client, static_cast<std::uint32_t>(wl_resource_get_version(resource)), id, desc,
                                 /*ready=*/true, /*allowInfo=*/false, 0, nullptr);
}

void WpColorManagementGlobal::mgrGetImageDescription(wl_client* client, wl_resource* resource, std::uint32_t id,
                                                     wl_resource* referenceRes)
{
    auto* self = static_cast<WpColorManagementGlobal*>(wl_resource_get_user_data(resource));
    if (!self) {
        return;
    }
    const auto version = static_cast<std::uint32_t>(wl_resource_get_version(resource));
    const auto it = self->m_references.find(referenceRes);
    if (it == self->m_references.end() || !it->second) {
        self->createImageDescription(client, version, id, ColorImageDescription{}, /*ready=*/false,
                                     /*allowInfo=*/false, WP_IMAGE_DESCRIPTION_V1_CAUSE_UNSUPPORTED,
                                     "unknown image description reference");
        return;
    }
    self->createImageDescription(client, version, id, it->second->desc, /*ready=*/true, it->second->allowInfo, 0,
                                 nullptr);
}

void WpColorManagementGlobal::mgrCreateWindowsBt2100(wl_client* client, wl_resource* resource, std::uint32_t id)
{
    auto* self = static_cast<WpColorManagementGlobal*>(wl_resource_get_user_data(resource));
    if (!self) {
        return;
    }
    ColorImageDescription desc{};
    desc.identity = self->allocateIdentity();
    desc.primaries = ColorPrimaries::Bt2020;
    desc.primariesCoords = namedPrimariesCoords(ColorPrimaries::Bt2020);
    desc.transfer = TransferFunction::St2084Pq;
    desc.minLuminanceNits = 0.005f;
    desc.maxLuminanceNits = 10000.0f;
    desc.referenceLuminanceNits = 203.0f;
    desc.isWindowsBt2100 = true;

    self->createImageDescription(client, static_cast<std::uint32_t>(wl_resource_get_version(resource)), id, desc,
                                 /*ready=*/true, /*allowInfo=*/false, 0, nullptr);
}

void WpColorManagementGlobal::refDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WpColorManagementGlobal::outDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WpColorManagementGlobal::outGetImageDescription(wl_client* client, wl_resource* resource, std::uint32_t id)
{
    auto* b = static_cast<OutputBinding*>(wl_resource_get_user_data(resource));
    if (!b || !b->owner) {
        return;
    }
    const auto version = static_cast<std::uint32_t>(wl_resource_get_version(resource));
    const OutputHot* oh =
        (b->output.isValid() && b->owner->m_compositor) ? b->owner->m_compositor->outputHot(b->output) : nullptr;
    if (!oh) {
        b->owner->createImageDescription(client, version, id, ColorImageDescription{}, /*ready=*/false,
                                         /*allowInfo=*/true, WP_IMAGE_DESCRIPTION_V1_CAUSE_NO_OUTPUT,
                                         "output no longer exists");
        return;
    }
    b->owner->createImageDescription(client, version, id, oh->colorDescription, /*ready=*/true, /*allowInfo=*/true, 0,
                                     nullptr);
}

void WpColorManagementGlobal::surfDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WpColorManagementGlobal::surfSetImageDescription(wl_client*, wl_resource* resource, wl_resource* imageDescRes,
                                                      std::uint32_t renderIntent)
{
    auto* b = static_cast<SurfaceBinding*>(wl_resource_get_user_data(resource));
    if (!b || !b->owner || !b->owner->m_compositor) {
        return;
    }
    if (!b->surface.isValid()) {
        wl_resource_post_error(resource, WP_COLOR_MANAGEMENT_SURFACE_V1_ERROR_INERT,
                               "wp_color_management_surface_v1 is inert");
        return;
    }
    RenderIntent intent = RenderIntent::Perceptual;
    if (!mapRenderIntent(renderIntent, wl_resource_get_version(resource), intent)) {
        wl_resource_post_error(resource, WP_COLOR_MANAGEMENT_SURFACE_V1_ERROR_RENDER_INTENT,
                               "unsupported render_intent");
        return;
    }
    auto it = b->owner->m_imageDescs.find(imageDescRes);
    if (it == b->owner->m_imageDescs.end() || !it->second || !it->second->ready) {
        wl_resource_post_error(resource, WP_COLOR_MANAGEMENT_SURFACE_V1_ERROR_IMAGE_DESCRIPTION,
                               "image description is not ready");
        return;
    }
    b->owner->m_compositor->setSurfacePendingColorDescription(b->surface, it->second->desc, intent);
}

void WpColorManagementGlobal::surfUnsetImageDescription(wl_client*, wl_resource* resource)
{
    auto* b = static_cast<SurfaceBinding*>(wl_resource_get_user_data(resource));
    if (!b || !b->owner || !b->owner->m_compositor) {
        return;
    }
    if (!b->surface.isValid()) {
        wl_resource_post_error(resource, WP_COLOR_MANAGEMENT_SURFACE_V1_ERROR_INERT,
                               "wp_color_management_surface_v1 is inert");
        return;
    }
    b->owner->m_compositor->clearSurfacePendingColorDescription(b->surface);
}

void WpColorManagementGlobal::fbDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WpColorManagementGlobal::fbGetPreferred(wl_client* client, wl_resource* resource, std::uint32_t id)
{
    auto* b = static_cast<FeedbackBinding*>(wl_resource_get_user_data(resource));
    if (!b || !b->owner || !b->owner->m_compositor) {
        return;
    }
    if (!b->surface.isValid()) {
        wl_resource_post_error(resource, WP_COLOR_MANAGEMENT_SURFACE_FEEDBACK_V1_ERROR_INERT,
                               "wp_color_management_surface_feedback_v1 is inert");
        return;
    }
    const ColorImageDescription preferred = b->owner->m_compositor->preferredColorDescriptionForSurface(b->surface);
    b->owner->createImageDescription(client, static_cast<std::uint32_t>(wl_resource_get_version(resource)), id,
                                     preferred, /*ready=*/true, /*allowInfo=*/true, 0, nullptr);
}

void WpColorManagementGlobal::fbGetPreferredParametric(wl_client* client, wl_resource* resource, std::uint32_t id)
{
    fbGetPreferred(client, resource, id);
}

void WpColorManagementGlobal::paramsCreate(wl_client* client, wl_resource* resource, std::uint32_t id)
{
    auto* s = static_cast<ParamsCreatorState*>(wl_resource_get_user_data(resource));
    if (!s || !s->owner) {
        wl_resource_destroy(resource);
        return;
    }
    if (!s->hasTf || !s->hasPrimaries) {
        wl_resource_post_error(resource, WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INCOMPLETE_SET,
                               "transfer function and primaries must both be set");
        return;
    }

    ColorImageDescription desc = s->desc;
    if (s->hasLuminances) {
        if (desc.transfer != TransferFunction::St2084Pq
            && static_cast<std::uint64_t>(s->explicitMaxLumRaw) * 10000ull
                <= static_cast<std::uint64_t>(s->explicitMinLumRaw)) {
            wl_resource_post_error(resource, WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_LUMINANCE,
                                   "max_lum must exceed min_lum");
            return;
        }
        desc.minLuminanceNits = s->explicitMinLum;
        desc.maxLuminanceNits =
            (desc.transfer == TransferFunction::St2084Pq) ? (s->explicitMinLum + 10000.0f) : s->explicitMaxLum;
        desc.referenceLuminanceNits = s->explicitRefLum;
    } else {
        defaultLuminancesForTf(desc.transfer, desc.minLuminanceNits, desc.maxLuminanceNits,
                               desc.referenceLuminanceNits);
    }

    const float mastMin = s->hasMasteringLuminance ? desc.masteringMinLuminanceNits : desc.minLuminanceNits;
    const float mastMax = s->hasMasteringLuminance ? desc.masteringMaxLuminanceNits : desc.maxLuminanceNits;
    if (!s->hasMasteringPrimaries) {
        desc.masteringPrimaries = desc.primariesCoords;
    }
    if (!s->hasMasteringLuminance) {
        desc.masteringMinLuminanceNits = desc.minLuminanceNits;
        desc.masteringMaxLuminanceNits = desc.maxLuminanceNits;
    }
    desc.hasMasteringDisplay = s->hasMasteringPrimaries || s->hasMasteringLuminance;

    if (s->hasMaxCll && s->hasMaxFall && desc.maxFall > desc.maxCll) {
        wl_resource_post_error(resource, WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_LUMINANCE,
                               "max_fall must be less than or equal to max_cll");
        return;
    }
    const auto version = static_cast<std::uint32_t>(wl_resource_get_version(resource));
    if (version < 2u) {
        if (s->hasMaxCll && (static_cast<float>(desc.maxCll) <= mastMin || static_cast<float>(desc.maxCll) > mastMax)) {
            wl_resource_post_error(resource, WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_LUMINANCE,
                                   "max_cll outside mastering luminance range");
            return;
        }
        if (s->hasMaxFall
            && (static_cast<float>(desc.maxFall) <= mastMin || static_cast<float>(desc.maxFall) > mastMax)) {
            wl_resource_post_error(resource, WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_LUMINANCE,
                                   "max_fall outside mastering luminance range");
            return;
        }
    }

    const bool coordsValid = arePrimariesCoordsValid(desc.primariesCoords)
        && (!s->hasMasteringPrimaries || arePrimariesCoordsValid(desc.masteringPrimaries));
    WpColorManagementGlobal* owner = s->owner;
    if (coordsValid) {
        desc.identity = owner->allocateIdentity();
        owner->createImageDescription(client, version, id, desc, /*ready=*/true, /*allowInfo=*/false, 0, nullptr);
    } else {
        owner->createImageDescription(client, version, id, desc, /*ready=*/false, /*allowInfo=*/false,
                                      WP_IMAGE_DESCRIPTION_V1_CAUSE_UNSUPPORTED, "invalid chromaticity coordinates");
    }
    wl_resource_destroy(resource);
}

void WpColorManagementGlobal::paramsSetTfNamed(wl_client*, wl_resource* resource, std::uint32_t tf)
{
    auto* s = static_cast<ParamsCreatorState*>(wl_resource_get_user_data(resource));
    if (!s) {
        return;
    }
    if (s->hasTf) {
        wl_resource_post_error(resource, WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET,
                               "transfer function already set");
        return;
    }
    TransferFunction mapped = TransferFunction::Srgb;
    if (!mapNamedTf(tf, wl_resource_get_version(resource), mapped)) {
        wl_resource_post_error(resource, WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_TF,
                               "unsupported named transfer function");
        return;
    }
    s->desc.transfer = mapped;
    s->hasTf = true;
}

void WpColorManagementGlobal::paramsSetTfPower(wl_client*, wl_resource* resource, std::uint32_t eexp)
{
    auto* s = static_cast<ParamsCreatorState*>(wl_resource_get_user_data(resource));
    if (!s) {
        return;
    }
    if (s->hasTf) {
        wl_resource_post_error(resource, WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET,
                               "transfer function already set");
        return;
    }
    if (eexp < 10000 || eexp > 100000) {
        wl_resource_post_error(resource, WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_TF,
                               "power transfer exponent out of [1.0, 10.0]");
        return;
    }
    s->desc.transfer = TransferFunction::CustomPower;
    s->desc.customPower = static_cast<float>(eexp) / kPowerScale;
    s->hasTf = true;
}

void WpColorManagementGlobal::paramsSetPrimariesNamed(wl_client*, wl_resource* resource, std::uint32_t primaries)
{
    auto* s = static_cast<ParamsCreatorState*>(wl_resource_get_user_data(resource));
    if (!s) {
        return;
    }
    if (s->hasPrimaries) {
        wl_resource_post_error(resource, WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET,
                               "primaries already set");
        return;
    }
    ColorPrimaries mapped = ColorPrimaries::Srgb;
    if (!mapNamedPrimaries(primaries, mapped)) {
        wl_resource_post_error(resource, WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_PRIMARIES_NAMED,
                               "unsupported named primaries");
        return;
    }
    s->desc.primaries = mapped;
    s->desc.primariesCoords = namedPrimariesCoords(mapped);
    s->hasPrimaries = true;
}

void WpColorManagementGlobal::paramsSetPrimaries(wl_client*, wl_resource* resource, std::int32_t rx, std::int32_t ry,
                                                 std::int32_t gx, std::int32_t gy, std::int32_t bx, std::int32_t by,
                                                 std::int32_t wx, std::int32_t wy)
{
    auto* s = static_cast<ParamsCreatorState*>(wl_resource_get_user_data(resource));
    if (!s) {
        return;
    }
    if (s->hasPrimaries) {
        wl_resource_post_error(resource, WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET,
                               "primaries already set");
        return;
    }
    s->desc.primaries = ColorPrimaries::Custom;
    s->desc.primariesCoords = ColorPrimariesCoords{
        CieXy{static_cast<float>(rx) / kCoordScale, static_cast<float>(ry) / kCoordScale},
        CieXy{static_cast<float>(gx) / kCoordScale, static_cast<float>(gy) / kCoordScale},
        CieXy{static_cast<float>(bx) / kCoordScale, static_cast<float>(by) / kCoordScale},
        CieXy{static_cast<float>(wx) / kCoordScale, static_cast<float>(wy) / kCoordScale},
    };
    s->hasPrimaries = true;
}

void WpColorManagementGlobal::paramsSetLuminances(wl_client*, wl_resource* resource, std::uint32_t minLum,
                                                  std::uint32_t maxLum, std::uint32_t refLum)
{
    auto* s = static_cast<ParamsCreatorState*>(wl_resource_get_user_data(resource));
    if (!s) {
        return;
    }
    if (s->hasLuminances) {
        wl_resource_post_error(resource, WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET,
                               "luminances already set");
        return;
    }
    const std::uint64_t minScaled = static_cast<std::uint64_t>(minLum);
    const std::uint64_t maxScaled = static_cast<std::uint64_t>(maxLum) * 10000ull;
    const std::uint64_t refScaled = static_cast<std::uint64_t>(refLum) * 10000ull;
    const bool rejectMaxNow = s->hasTf && s->desc.transfer != TransferFunction::St2084Pq;
    if (refScaled <= minScaled || (rejectMaxNow && maxScaled <= minScaled)) {
        wl_resource_post_error(resource, WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_LUMINANCE,
                               "max_lum and reference_lum must exceed min_lum");
        return;
    }
    s->explicitMinLum = static_cast<float>(minLum) / kMinLumScale;
    s->explicitMaxLum = static_cast<float>(maxLum);
    s->explicitRefLum = static_cast<float>(refLum);
    s->explicitMinLumRaw = minLum;
    s->explicitMaxLumRaw = maxLum;
    s->hasLuminances = true;
}

void WpColorManagementGlobal::paramsSetMasteringDisplayPrimaries(wl_client*, wl_resource* resource, std::int32_t rx,
                                                                 std::int32_t ry, std::int32_t gx, std::int32_t gy,
                                                                 std::int32_t bx, std::int32_t by, std::int32_t wx,
                                                                 std::int32_t wy)
{
    auto* s = static_cast<ParamsCreatorState*>(wl_resource_get_user_data(resource));
    if (!s) {
        return;
    }
    if (s->hasMasteringPrimaries) {
        wl_resource_post_error(resource, WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET,
                               "mastering display primaries already set");
        return;
    }
    s->desc.masteringPrimaries = ColorPrimariesCoords{
        CieXy{static_cast<float>(rx) / kCoordScale, static_cast<float>(ry) / kCoordScale},
        CieXy{static_cast<float>(gx) / kCoordScale, static_cast<float>(gy) / kCoordScale},
        CieXy{static_cast<float>(bx) / kCoordScale, static_cast<float>(by) / kCoordScale},
        CieXy{static_cast<float>(wx) / kCoordScale, static_cast<float>(wy) / kCoordScale},
    };
    s->hasMasteringPrimaries = true;
}

void WpColorManagementGlobal::paramsSetMasteringLuminance(wl_client*, wl_resource* resource, std::uint32_t minLum,
                                                          std::uint32_t maxLum)
{
    auto* s = static_cast<ParamsCreatorState*>(wl_resource_get_user_data(resource));
    if (!s) {
        return;
    }
    if (s->hasMasteringLuminance) {
        wl_resource_post_error(resource, WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET,
                               "mastering luminance already set");
        return;
    }
    if (static_cast<std::uint64_t>(maxLum) * 10000ull <= static_cast<std::uint64_t>(minLum)) {
        wl_resource_post_error(resource, WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_LUMINANCE,
                               "mastering max_lum must exceed min_lum");
        return;
    }
    s->desc.masteringMinLuminanceNits = static_cast<float>(minLum) / kMinLumScale;
    s->desc.masteringMaxLuminanceNits = static_cast<float>(maxLum);
    s->hasMasteringLuminance = true;
}

void WpColorManagementGlobal::paramsSetMaxCll(wl_client*, wl_resource* resource, std::uint32_t maxCll)
{
    auto* s = static_cast<ParamsCreatorState*>(wl_resource_get_user_data(resource));
    if (!s) {
        return;
    }
    if (s->hasMaxCll) {
        wl_resource_post_error(resource, WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET,
                               "max_cll already set");
        return;
    }
    s->desc.maxCll = maxCll;
    s->hasMaxCll = true;
}

void WpColorManagementGlobal::paramsSetMaxFall(wl_client*, wl_resource* resource, std::uint32_t maxFall)
{
    auto* s = static_cast<ParamsCreatorState*>(wl_resource_get_user_data(resource));
    if (!s) {
        return;
    }
    if (s->hasMaxFall) {
        wl_resource_post_error(resource, WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET,
                               "max_fall already set");
        return;
    }
    s->desc.maxFall = maxFall;
    s->hasMaxFall = true;
}

void WpColorManagementGlobal::imgDescDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WpColorManagementGlobal::imgDescGetInformation(wl_client* client, wl_resource* resource, std::uint32_t id)
{
    auto* s = static_cast<ImageDescriptionState*>(wl_resource_get_user_data(resource));
    if (!s) {
        return;
    }
    if (!s->ready) {
        wl_resource_post_error(resource, WP_IMAGE_DESCRIPTION_V1_ERROR_NOT_READY, "image description is not ready");
        return;
    }
    if (!s->allowInfo) {
        wl_resource_post_error(resource, WP_IMAGE_DESCRIPTION_V1_ERROR_NO_INFORMATION,
                               "get_information is not allowed on client-created image descriptions");
        return;
    }

    wl_resource* infoRes =
        wl_resource_create(client, &wp_image_description_info_v1_interface, wl_resource_get_version(resource), id);
    if (!infoRes) {
        wl_client_post_no_memory(client);
        return;
    }

    const ColorImageDescription& d = s->desc;
    const auto& p = d.primariesCoords;
    wp_image_description_info_v1_send_primaries(infoRes, toProtocolCoord(p.r.x), toProtocolCoord(p.r.y),
                                                toProtocolCoord(p.g.x), toProtocolCoord(p.g.y), toProtocolCoord(p.b.x),
                                                toProtocolCoord(p.b.y), toProtocolCoord(p.w.x), toProtocolCoord(p.w.y));

    if (const std::uint32_t namedP = toProtocolNamedPrimaries(d.primaries); namedP != 0) {
        wp_image_description_info_v1_send_primaries_named(infoRes, namedP);
    }

    if (d.transfer == TransferFunction::CustomPower) {
        wp_image_description_info_v1_send_tf_power(
            infoRes, static_cast<std::uint32_t>(std::lround(static_cast<double>(d.customPower) * kPowerScale)));
    } else if (const std::uint32_t namedTf = toProtocolNamedTf(d.transfer, wl_resource_get_version(infoRes));
               namedTf != 0) {
        wp_image_description_info_v1_send_tf_named(infoRes, namedTf);
    }

    const float primaryMaxLum = (d.transfer == TransferFunction::St2084Pq) ? 10000.0f : d.maxLuminanceNits;
    wp_image_description_info_v1_send_luminances(infoRes, toProtocolMinLum(d.minLuminanceNits),
                                                 toProtocolLum(primaryMaxLum), toProtocolLum(d.referenceLuminanceNits));

    const ColorPrimariesCoords& tp = d.hasMasteringDisplay ? d.masteringPrimaries : d.primariesCoords;
    wp_image_description_info_v1_send_target_primaries(
        infoRes, toProtocolCoord(tp.r.x), toProtocolCoord(tp.r.y), toProtocolCoord(tp.g.x), toProtocolCoord(tp.g.y),
        toProtocolCoord(tp.b.x), toProtocolCoord(tp.b.y), toProtocolCoord(tp.w.x), toProtocolCoord(tp.w.y));

    const float targetMin = d.hasMasteringDisplay ? d.masteringMinLuminanceNits : d.minLuminanceNits;
    const float targetMax = d.hasMasteringDisplay ? d.masteringMaxLuminanceNits : d.maxLuminanceNits;
    wp_image_description_info_v1_send_target_luminance(infoRes, toProtocolMinLum(targetMin), toProtocolLum(targetMax));

    if (d.maxCll > 0) {
        wp_image_description_info_v1_send_target_max_cll(infoRes, d.maxCll);
    }
    if (d.maxFall > 0) {
        wp_image_description_info_v1_send_target_max_fall(infoRes, d.maxFall);
    }

    wp_image_description_info_v1_send_done(infoRes);
    wl_resource_destroy(infoRes);
}

#endif // PHOSPHOR_HAVE_COLOR_MANAGEMENT

} // namespace Phosphor
