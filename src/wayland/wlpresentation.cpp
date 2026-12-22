// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/WlPresentation.h>

#include <core/Compositor.h>

#include "presentation-time-server-protocol.h"

#include <wayland-server-core.h>

#include <algorithm>
#include <ctime>

namespace Phosphor {

namespace {

#if defined(WP_PRESENTATION_FEEDBACK_KIND_FIXED_RATE_SINCE_VERSION)                                                    \
    && defined(WP_PRESENTATION_FEEDBACK_KIND_VARIABLE_RATE_SINCE_VERSION)
constexpr std::uint32_t kMaxPresentationVersion = 3;
#else
constexpr std::uint32_t kMaxPresentationVersion = 2;
#endif

} // namespace

WlPresentationGlobal::~WlPresentationGlobal()
{
    shutdown();
}

bool WlPresentationGlobal::init(Compositor* compositor, wl_display* display)
{
    shutdown();
    if (!compositor || !display) {
        return false;
    }
    m_compositor = compositor;
    const std::uint32_t maxVer =
        std::min<std::uint32_t>(kMaxPresentationVersion, static_cast<std::uint32_t>(wp_presentation_interface.version));
    m_global = wl_global_create(display, &wp_presentation_interface, static_cast<int>(maxVer), this, &bindPresentation);
    return m_global != nullptr;
}

void WlPresentationGlobal::shutdown()
{
    for (auto& [res, _] : m_feedbackBindings) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_feedbackBindings.clear();
    if (m_global) {
        wl_global_destroy(m_global);
        m_global = nullptr;
    }
    m_compositor = nullptr;
}

void WlPresentationGlobal::sendPresented(const std::vector<PresentationFeedbackId>& feedbacks, OutputId outputId,
                                         std::uint64_t presentTimeNs, std::uint32_t refreshNs, std::uint64_t seq,
                                         std::uint32_t flags)
{
    if (!m_compositor) {
        return;
    }
    const std::uint64_t tvSec = presentTimeNs / 1'000'000'000ULL;
    const auto tvSecHi = static_cast<std::uint32_t>(tvSec >> 32);
    const auto tvSecLo = static_cast<std::uint32_t>(tvSec & 0xFFFFFFFFu);
    const auto tvNsec = static_cast<std::uint32_t>(presentTimeNs % 1'000'000'000ULL);
    const auto seqHi = static_cast<std::uint32_t>(seq >> 32);
    const auto seqLo = static_cast<std::uint32_t>(seq & 0xFFFFFFFFu);

    for (const PresentationFeedbackId fid : feedbacks) {
        const PresentationFeedbackCold* const fc = m_compositor->presentationFeedbacks().cold(fid);
        wl_resource* const res = fc ? fc->resource : nullptr;
        if (!res) {
            m_compositor->destroyPresentationFeedback(fid);
            continue;
        }
        if (outputId.isValid()) {
            const auto outResources =
                m_compositor->outputManager().outputResourcesForClient(outputId, wl_resource_get_client(res));
            for (wl_resource* const outRes : outResources) {
                wp_presentation_feedback_send_sync_output(res, outRes);
            }
        }
        std::uint32_t resFlags = flags;
        std::uint32_t resRefreshNs = refreshNs;
#if defined(WP_PRESENTATION_FEEDBACK_KIND_FIXED_RATE_SINCE_VERSION)                                                    \
    && defined(WP_PRESENTATION_FEEDBACK_KIND_VARIABLE_RATE_SINCE_VERSION)
        constexpr std::uint32_t kV3Flags =
            WP_PRESENTATION_FEEDBACK_KIND_FIXED_RATE | WP_PRESENTATION_FEEDBACK_KIND_VARIABLE_RATE;
        if (wl_resource_get_version(res) < WP_PRESENTATION_FEEDBACK_KIND_FIXED_RATE_SINCE_VERSION) {
            if ((resFlags & WP_PRESENTATION_FEEDBACK_KIND_VARIABLE_RATE) != 0) {
                resRefreshNs = 0u;
            }
            resFlags &= ~kV3Flags;
        } else if (resRefreshNs == 0u) {
            resFlags &= ~kV3Flags;
        }
#endif
        wp_presentation_feedback_send_presented(res, tvSecHi, tvSecLo, tvNsec, resRefreshNs, seqHi, seqLo, resFlags);
        m_compositor->destroyPresentationFeedback(fid);
        m_feedbackBindings.erase(res);
        wl_resource_set_user_data(res, nullptr);
        wl_resource_destroy(res);
    }
}

void WlPresentationGlobal::sendDiscarded(const std::vector<PresentationFeedbackId>& feedbacks)
{
    if (!m_compositor) {
        return;
    }
    for (const PresentationFeedbackId fid : feedbacks) {
        const PresentationFeedbackCold* const fc = m_compositor->presentationFeedbacks().cold(fid);
        wl_resource* const res = fc ? fc->resource : nullptr;
        if (!res) {
            m_compositor->destroyPresentationFeedback(fid);
            continue;
        }
        wp_presentation_feedback_send_discarded(res);
        m_compositor->destroyPresentationFeedback(fid);
        m_feedbackBindings.erase(res);
        wl_resource_set_user_data(res, nullptr);
        wl_resource_destroy(res);
    }
}

void WlPresentationGlobal::bindPresentation(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<WlPresentationGlobal*>(data);
    if (!self) {
        return;
    }
    const std::uint32_t maxVer =
        std::min<std::uint32_t>(kMaxPresentationVersion, static_cast<std::uint32_t>(wp_presentation_interface.version));
    wl_resource* res =
        wl_resource_create(client, &wp_presentation_interface, static_cast<int>(std::min(version, maxVer)), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }

    static constexpr struct wp_presentation_interface kPresIface = {
        .destroy = &presentationDestroy,
        .feedback = &presentationFeedback,
    };
    wl_resource_set_implementation(res, &kPresIface, self, nullptr);
    wp_presentation_send_clock_id(res, static_cast<std::uint32_t>(CLOCK_MONOTONIC));
}

void WlPresentationGlobal::presentationDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlPresentationGlobal::presentationFeedback(wl_client* client, wl_resource* resource, wl_resource* surfaceRes,
                                                std::uint32_t callbackId)
{
    auto* self = static_cast<WlPresentationGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        return;
    }
    const SurfaceId surfId = self->m_compositor->surfaceIdFromResource(surfaceRes);
    SurfaceCold* const sc = self->m_compositor->surfaces().cold(surfId);
    if (!sc) {
        return;
    }

    wl_resource* fbRes =
        wl_resource_create(client, &wp_presentation_feedback_interface, wl_resource_get_version(resource), callbackId);
    if (!fbRes) {
        wl_client_post_no_memory(client);
        return;
    }

    const PresentationFeedbackId fid = self->m_compositor->createPresentationFeedback(surfId, fbRes);
    if (!fid.isValid()) {
        wl_resource_destroy(fbRes);
        wl_client_post_no_memory(client);
        return;
    }

    auto binding = std::make_unique<FeedbackBinding>();
    binding->owner = self;
    binding->id = fid;
    FeedbackBinding* raw = binding.get();
    self->m_feedbackBindings[fbRes] = std::move(binding);
    wl_resource_set_implementation(fbRes, nullptr, raw, [](wl_resource* r) {
        auto* b = static_cast<FeedbackBinding*>(wl_resource_get_user_data(r));
        if (!b || !b->owner) {
            return;
        }
        WlPresentationGlobal* owner = b->owner;
        const PresentationFeedbackId id = b->id;
        owner->m_feedbackBindings.erase(r);
        if (owner->m_compositor && id.isValid()) {
            owner->m_compositor->destroyPresentationFeedback(id);
        }
    });

    sc->pending.presentationFeedbacks.push_back(fid);
}

} // namespace Phosphor
