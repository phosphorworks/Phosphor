// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>

#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

struct wl_client;
struct wl_display;
struct wl_global;
struct wl_resource;

namespace Phosphor {

class Compositor;

/**
 * @brief Server implementation of wp_presentation (up to version 3).
 *
 * Advertises CLOCK_MONOTONIC, tracks per-surface wp_presentation_feedback
 * handles through the commit queue, delivers sync_output + presented on output
 * presentation, and delivers discarded on superseded/unmapped/destroyed commits.
 */
class WlPresentationGlobal
{
public:
    WlPresentationGlobal() = default;
    ~WlPresentationGlobal();

    WlPresentationGlobal(const WlPresentationGlobal&) = delete;
    WlPresentationGlobal& operator=(const WlPresentationGlobal&) = delete;

    [[nodiscard]] bool init(Compositor* compositor, wl_display* display);
    void shutdown();

    void sendPresented(const std::vector<PresentationFeedbackId>& feedbacks, OutputId outputId,
                       std::uint64_t presentTimeNs, std::uint32_t refreshNs, std::uint64_t seq, std::uint32_t flags);

    void sendDiscarded(const std::vector<PresentationFeedbackId>& feedbacks);

private:
    struct FeedbackBinding
    {
        WlPresentationGlobal* owner = nullptr;
        PresentationFeedbackId id;
    };

    static void bindPresentation(wl_client* client, void* data, std::uint32_t version, std::uint32_t id);
    static void presentationDestroy(wl_client* client, wl_resource* resource);
    static void presentationFeedback(wl_client* client, wl_resource* resource, wl_resource* surfaceRes,
                                     std::uint32_t callbackId);

    Compositor* m_compositor = nullptr;
    wl_global* m_global = nullptr;
    std::unordered_map<wl_resource*, std::unique_ptr<FeedbackBinding>> m_feedbackBindings;
};

} // namespace Phosphor
