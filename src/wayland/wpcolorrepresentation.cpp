// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/WpColorRepresentation.h>

#include <core/Compositor.h>

#include <wayland-server-core.h>

#ifdef PHOSPHOR_HAVE_COLOR_REPRESENTATION
#include "color-representation-v1-server-protocol.h"
#endif

#include <algorithm>

namespace Phosphor {

namespace {
constexpr std::uint32_t kMaxColorRepresentationVersion = 1;
} // namespace

WpColorRepresentationGlobal::~WpColorRepresentationGlobal()
{
    destroy();
}

bool WpColorRepresentationGlobal::init(Compositor* compositor, wl_display* display)
{
    destroy();
    m_compositor = compositor;
#ifdef PHOSPHOR_HAVE_COLOR_REPRESENTATION
    if (!compositor || !display) {
        return false;
    }
    m_global = wl_global_create(display, &wp_color_representation_manager_v1_interface,
                                static_cast<int>(kMaxColorRepresentationVersion), this, &bindManager);
    return m_global != nullptr;
#else
    (void)display;
    return true;
#endif
}

void WpColorRepresentationGlobal::clearBindings()
{
    for (auto& [res, _] : m_surfaces) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_surfaces.clear();
    m_surfaceToRes.clear();
}

void WpColorRepresentationGlobal::destroy()
{
    if (m_global) {
        wl_global_destroy(m_global);
        m_global = nullptr;
    }
    clearBindings();
    m_compositor = nullptr;
}

void WpColorRepresentationGlobal::onSurfaceDestroyed(SurfaceId surfaceId)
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
}

bool WpColorRepresentationGlobal::postPixelFormatError(SurfaceId surfaceId, const char* message)
{
#ifdef PHOSPHOR_HAVE_COLOR_REPRESENTATION
    auto it = m_surfaceToRes.find(surfaceId);
    if (it == m_surfaceToRes.end() || !it->second) {
        return false;
    }
    wl_resource_post_error(it->second, WP_COLOR_REPRESENTATION_SURFACE_V1_ERROR_PIXEL_FORMAT, "%s",
                           message ? message : "incompatible pixel format and color representation");
    return true;
#else
    (void)surfaceId;
    (void)message;
    return false;
#endif
}

#ifdef PHOSPHOR_HAVE_COLOR_REPRESENTATION

void WpColorRepresentationGlobal::bindManager(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<WpColorRepresentationGlobal*>(data);
    if (!self) {
        return;
    }
    wl_resource* res = wl_resource_create(client, &wp_color_representation_manager_v1_interface,
                                          static_cast<int>(std::min(version, kMaxColorRepresentationVersion)), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static constexpr struct wp_color_representation_manager_v1_interface kMgrIface = {
        .destroy = &mgrDestroy,
        .get_surface = &mgrGetSurface,
    };
    wl_resource_set_implementation(res, &kMgrIface, self, nullptr);

    wp_color_representation_manager_v1_send_supported_alpha_mode(
        res, WP_COLOR_REPRESENTATION_SURFACE_V1_ALPHA_MODE_PREMULTIPLIED_ELECTRICAL);
    wp_color_representation_manager_v1_send_supported_alpha_mode(
        res, WP_COLOR_REPRESENTATION_SURFACE_V1_ALPHA_MODE_PREMULTIPLIED_OPTICAL);
    wp_color_representation_manager_v1_send_supported_alpha_mode(
        res, WP_COLOR_REPRESENTATION_SURFACE_V1_ALPHA_MODE_STRAIGHT);

    wp_color_representation_manager_v1_send_supported_coefficients_and_ranges(
        res, WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_IDENTITY, WP_COLOR_REPRESENTATION_SURFACE_V1_RANGE_FULL);
    wp_color_representation_manager_v1_send_supported_coefficients_and_ranges(
        res, WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_BT709, WP_COLOR_REPRESENTATION_SURFACE_V1_RANGE_LIMITED);
    wp_color_representation_manager_v1_send_supported_coefficients_and_ranges(
        res, WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_BT709, WP_COLOR_REPRESENTATION_SURFACE_V1_RANGE_FULL);
    wp_color_representation_manager_v1_send_supported_coefficients_and_ranges(
        res, WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_BT601, WP_COLOR_REPRESENTATION_SURFACE_V1_RANGE_LIMITED);
    wp_color_representation_manager_v1_send_supported_coefficients_and_ranges(
        res, WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_BT601, WP_COLOR_REPRESENTATION_SURFACE_V1_RANGE_FULL);
    wp_color_representation_manager_v1_send_supported_coefficients_and_ranges(
        res, WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_BT2020, WP_COLOR_REPRESENTATION_SURFACE_V1_RANGE_LIMITED);
    wp_color_representation_manager_v1_send_supported_coefficients_and_ranges(
        res, WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_BT2020, WP_COLOR_REPRESENTATION_SURFACE_V1_RANGE_FULL);

    wp_color_representation_manager_v1_send_done(res);
}

void WpColorRepresentationGlobal::mgrDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WpColorRepresentationGlobal::mgrGetSurface(wl_client* client, wl_resource* resource, std::uint32_t id,
                                                wl_resource* surfaceRes)
{
    auto* self = static_cast<WpColorRepresentationGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        return;
    }
    const SurfaceId surfId = self->m_compositor->surfaceIdFromResource(surfaceRes);
    if (!surfId.isValid()) {
        return;
    }
    if (self->m_surfaceToRes.find(surfId) != self->m_surfaceToRes.end()) {
        wl_resource_post_error(resource, WP_COLOR_REPRESENTATION_MANAGER_V1_ERROR_SURFACE_EXISTS,
                               "wl_surface already has a wp_color_representation_surface_v1 object");
        return;
    }

    wl_resource* surfRes = wl_resource_create(client, &wp_color_representation_surface_v1_interface,
                                              wl_resource_get_version(resource), id);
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

    static constexpr struct wp_color_representation_surface_v1_interface kSurfIface = {
        .destroy = &surfDestroy,
        .set_alpha_mode = &surfSetAlphaMode,
        .set_coefficients_and_range = &surfSetCoefficientsAndRange,
        .set_chroma_location = &surfSetChromaLocation,
    };
    wl_resource_set_implementation(surfRes, &kSurfIface, raw, [](wl_resource* r) {
        auto* b = static_cast<SurfaceBinding*>(wl_resource_get_user_data(r));
        if (!b || !b->owner) {
            return;
        }
        WpColorRepresentationGlobal* owner = b->owner;
        if (b->surface.isValid()) {
            if (owner->m_compositor) {
                owner->m_compositor->setSurfacePendingColorRepresentation(b->surface, ColorRepresentationState{});
            }
            if (auto it = owner->m_surfaceToRes.find(b->surface);
                it != owner->m_surfaceToRes.end() && it->second == r) {
                owner->m_surfaceToRes.erase(it);
            }
        }
        owner->m_surfaces.erase(r);
    });
}

void WpColorRepresentationGlobal::surfDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WpColorRepresentationGlobal::surfSetAlphaMode(wl_client*, wl_resource* resource, std::uint32_t alphaMode)
{
    auto* b = static_cast<SurfaceBinding*>(wl_resource_get_user_data(resource));
    if (!b || !b->owner || !b->owner->m_compositor) {
        return;
    }
    if (!b->surface.isValid()) {
        wl_resource_post_error(resource, WP_COLOR_REPRESENTATION_SURFACE_V1_ERROR_INERT,
                               "wp_color_representation_surface_v1 is inert");
        return;
    }
    AlphaMode mapped = AlphaMode::PremultipliedElectrical;
    switch (alphaMode) {
    case WP_COLOR_REPRESENTATION_SURFACE_V1_ALPHA_MODE_PREMULTIPLIED_ELECTRICAL:
        mapped = AlphaMode::PremultipliedElectrical;
        break;
    case WP_COLOR_REPRESENTATION_SURFACE_V1_ALPHA_MODE_PREMULTIPLIED_OPTICAL:
        mapped = AlphaMode::PremultipliedOptical;
        break;
    case WP_COLOR_REPRESENTATION_SURFACE_V1_ALPHA_MODE_STRAIGHT:
        mapped = AlphaMode::Straight;
        break;
    default:
        wl_resource_post_error(resource, WP_COLOR_REPRESENTATION_SURFACE_V1_ERROR_ALPHA_MODE, "unsupported alpha_mode");
        return;
    }
    b->pending.alphaMode = mapped;
    b->owner->m_compositor->setSurfacePendingColorRepresentation(b->surface, b->pending);
}

void WpColorRepresentationGlobal::surfSetCoefficientsAndRange(wl_client*, wl_resource* resource,
                                                              std::uint32_t coefficients, std::uint32_t range)
{
    auto* b = static_cast<SurfaceBinding*>(wl_resource_get_user_data(resource));
    if (!b || !b->owner || !b->owner->m_compositor) {
        return;
    }
    if (!b->surface.isValid()) {
        wl_resource_post_error(resource, WP_COLOR_REPRESENTATION_SURFACE_V1_ERROR_INERT,
                               "wp_color_representation_surface_v1 is inert");
        return;
    }
    ColorRange mappedRange = ColorRange::Full;
    if (range == WP_COLOR_REPRESENTATION_SURFACE_V1_RANGE_FULL) {
        mappedRange = ColorRange::Full;
    } else if (range == WP_COLOR_REPRESENTATION_SURFACE_V1_RANGE_LIMITED) {
        mappedRange = ColorRange::Limited;
    } else {
        wl_resource_post_error(resource, WP_COLOR_REPRESENTATION_SURFACE_V1_ERROR_COEFFICIENTS,
                               "unsupported color range");
        return;
    }

    YuvCoefficients mappedCoeff = YuvCoefficients::Identity;
    switch (coefficients) {
    case WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_IDENTITY:
        if (mappedRange != ColorRange::Full) {
            wl_resource_post_error(resource, WP_COLOR_REPRESENTATION_SURFACE_V1_ERROR_COEFFICIENTS,
                                   "identity coefficients require full range");
            return;
        }
        mappedCoeff = YuvCoefficients::Identity;
        break;
    case WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_BT709:
        mappedCoeff = YuvCoefficients::Bt709;
        break;
    case WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_BT601:
        mappedCoeff = YuvCoefficients::Bt601;
        break;
    case WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_BT2020:
        mappedCoeff = YuvCoefficients::Bt2020;
        break;
    default:
        wl_resource_post_error(resource, WP_COLOR_REPRESENTATION_SURFACE_V1_ERROR_COEFFICIENTS,
                               "unsupported matrix coefficients");
        return;
    }

    b->pending.coefficients = mappedCoeff;
    b->pending.range = mappedRange;
    b->pending.hasExplicitCoefficients = true;
    b->owner->m_compositor->setSurfacePendingColorRepresentation(b->surface, b->pending);
}

void WpColorRepresentationGlobal::surfSetChromaLocation(wl_client*, wl_resource* resource, std::uint32_t chromaLocation)
{
    auto* b = static_cast<SurfaceBinding*>(wl_resource_get_user_data(resource));
    if (!b || !b->owner || !b->owner->m_compositor) {
        return;
    }
    if (!b->surface.isValid()) {
        wl_resource_post_error(resource, WP_COLOR_REPRESENTATION_SURFACE_V1_ERROR_INERT,
                               "wp_color_representation_surface_v1 is inert");
        return;
    }
    ChromaLocation mapped = ChromaLocation::Type0;
    switch (chromaLocation) {
    case WP_COLOR_REPRESENTATION_SURFACE_V1_CHROMA_LOCATION_TYPE_0:
        mapped = ChromaLocation::Type0;
        break;
    case WP_COLOR_REPRESENTATION_SURFACE_V1_CHROMA_LOCATION_TYPE_1:
        mapped = ChromaLocation::Type1;
        break;
    case WP_COLOR_REPRESENTATION_SURFACE_V1_CHROMA_LOCATION_TYPE_2:
        mapped = ChromaLocation::Type2;
        break;
    case WP_COLOR_REPRESENTATION_SURFACE_V1_CHROMA_LOCATION_TYPE_3:
        mapped = ChromaLocation::Type3;
        break;
    case WP_COLOR_REPRESENTATION_SURFACE_V1_CHROMA_LOCATION_TYPE_4:
        mapped = ChromaLocation::Type4;
        break;
    case WP_COLOR_REPRESENTATION_SURFACE_V1_CHROMA_LOCATION_TYPE_5:
        mapped = ChromaLocation::Type5;
        break;
    default:
        wl_resource_post_error(resource, WP_COLOR_REPRESENTATION_SURFACE_V1_ERROR_CHROMA_LOCATION,
                               "invalid chroma location");
        return;
    }
    b->pending.chromaLocation = mapped;
    b->pending.hasExplicitChromaLocation = true;
    b->owner->m_compositor->setSurfacePendingColorRepresentation(b->surface, b->pending);
}

#endif // PHOSPHOR_HAVE_COLOR_REPRESENTATION

} // namespace Phosphor
