// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/WlrGammaControl.h>

#include <core/Compositor.h>

#include "wlr-gamma-control-unstable-v1-server-protocol.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <vector>

namespace Phosphor {
namespace {

bool readExactGammaFd(int fd, std::size_t expectedBytes, std::vector<std::uint16_t>& outSamples)
{
    struct stat st{};
    if (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
        if (st.st_size < 0 || static_cast<std::uint64_t>(st.st_size) != static_cast<std::uint64_t>(expectedBytes)) {
            return false;
        }
    }

    std::vector<std::uint8_t> raw(expectedBytes + 1, 0);
    std::size_t total = 0;
    while (total < expectedBytes + 1) {
        const ssize_t n = ::pread(fd, raw.data() + total, (expectedBytes + 1) - total, static_cast<off_t>(total));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == ESPIPE) {
                // Non-seekable FD (e.g. pipe): read non-blocking so a stalled peer
                // cannot block the compositor main loop.
                const int fl = ::fcntl(fd, F_GETFL, 0);
                if (fl >= 0 && (fl & O_NONBLOCK) == 0) {
                    (void)::fcntl(fd, F_SETFL, fl | O_NONBLOCK);
                }
                total = 0;
                while (total < expectedBytes + 1) {
                    const ssize_t rn = ::read(fd, raw.data() + total, (expectedBytes + 1) - total);
                    if (rn < 0) {
                        if (errno == EINTR) {
                            continue;
                        }
                        if (errno == EAGAIN || errno == EWOULDBLOCK) {
                            break;
                        }
                        return false;
                    }
                    if (rn == 0) {
                        break;
                    }
                    total += static_cast<std::size_t>(rn);
                }
                break;
            }
            return false;
        }
        if (n == 0) {
            break;
        }
        total += static_cast<std::size_t>(n);
    }

    if (total != expectedBytes) {
        return false;
    }

    outSamples.resize(expectedBytes / sizeof(std::uint16_t));
    std::memcpy(outSamples.data(), raw.data(), expectedBytes);
    return true;
}

} // namespace

WlrGammaControlGlobal::~WlrGammaControlGlobal()
{
    destroy();
}

bool WlrGammaControlGlobal::init(Compositor& compositor, wl_display* display)
{
    m_compositor = &compositor;
    m_global = wl_global_create(display, &zwlr_gamma_control_manager_v1_interface, static_cast<int>(Version), this,
                                &WlrGammaControlGlobal::bind);
    return m_global != nullptr;
}

void WlrGammaControlGlobal::destroy()
{
    if (m_global) {
        wl_global_destroy(m_global);
        m_global = nullptr;
    }
    m_compositor = nullptr;
}

void WlrGammaControlGlobal::clearBindings()
{
    m_activeByOutput.clear();
    m_bindings.clear();
}

void WlrGammaControlGlobal::onOutputRemoved(OutputId outputId)
{
    const auto it = m_activeByOutput.find(outputId);
    if (it == m_activeByOutput.end()) {
        return;
    }
    wl_resource* const res = it->second;
    m_activeByOutput.erase(it);
    if (const auto bit = m_bindings.find(res); bit != m_bindings.end() && bit->second) {
        bit->second->active = false;
        bit->second->output = OutputId{};
        zwlr_gamma_control_v1_send_failed(res);
    }
}

void WlrGammaControlGlobal::bind(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<WlrGammaControlGlobal*>(data);
    if (!self || !self->m_compositor) {
        wl_client_post_no_memory(client);
        return;
    }
    if (!self->m_compositor->isClientPrivileged(client)) {
        wl_client_post_implementation_error(client,
                                            "zwlr_gamma_control_manager_v1 is restricted to privileged clients");
        return;
    }
    const std::uint32_t clamped = std::min(version, Version);
    wl_resource* const res =
        wl_resource_create(client, &zwlr_gamma_control_manager_v1_interface, static_cast<int>(clamped), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    static const struct zwlr_gamma_control_manager_v1_interface kMgrIface = {
        .get_gamma_control = &WlrGammaControlGlobal::managerGetGammaControl,
        .destroy = &WlrGammaControlGlobal::managerDestroy,
    };
    wl_resource_set_implementation(res, &kMgrIface, self, nullptr);
}

void WlrGammaControlGlobal::managerGetGammaControl(wl_client* client, wl_resource* resource, std::uint32_t id,
                                                   wl_resource* outputRes)
{
    auto* self = static_cast<WlrGammaControlGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        return;
    }
    wl_resource* const gcRes =
        wl_resource_create(client, &zwlr_gamma_control_v1_interface, wl_resource_get_version(resource), id);
    if (!gcRes) {
        wl_client_post_no_memory(client);
        return;
    }

    const OutputId outputId = self->m_compositor->outputManager().outputIdFromResource(outputRes);
    const bool outputAlive = outputId.isValid() && self->m_compositor->outputs().alive(outputId);
    const bool alreadyClaimed = outputAlive && (self->m_activeByOutput.find(outputId) != self->m_activeByOutput.end());
    const bool canControl = outputAlive && !alreadyClaimed;

    constexpr std::uint32_t kMaxGammaSize = 16384;
    const std::uint32_t hwGammaSize =
        (canControl && self->m_compositor->backend() && self->m_compositor->backend()->supportsHardwareGamma(outputId))
        ? self->m_compositor->backend()->hardwareGammaSize(outputId)
        : 0;
    const std::uint32_t effectiveGammaSize =
        (hwGammaSize > 0 && hwGammaSize <= kMaxGammaSize) ? hwGammaSize : DefaultGammaSize;

    auto binding = std::make_unique<GammaBinding>(
        GammaBinding{self, gcRes, canControl ? outputId : OutputId{}, effectiveGammaSize, canControl});
    GammaBinding* const raw = binding.get();
    self->m_bindings.emplace(gcRes, std::move(binding));
    if (canControl) {
        self->m_activeByOutput.emplace(outputId, gcRes);
    }

    static const struct zwlr_gamma_control_v1_interface kGcIface = {
        .set_gamma = &WlrGammaControlGlobal::gammaSetGamma,
        .destroy = &WlrGammaControlGlobal::gammaDestroy,
    };
    wl_resource_set_implementation(gcRes, &kGcIface, raw, [](wl_resource* r) {
        auto* b = static_cast<GammaBinding*>(wl_resource_get_user_data(r));
        if (!b || !b->owner) {
            return;
        }
        WlrGammaControlGlobal* const owner = b->owner;
        if (b->active && b->output.isValid()) {
            const auto it = owner->m_activeByOutput.find(b->output);
            if (it != owner->m_activeByOutput.end() && it->second == r) {
                owner->m_activeByOutput.erase(it);
                if (owner->m_compositor) {
                    (void)owner->m_compositor->clearOutputGammaLut(b->output);
                }
            }
        }
        owner->m_bindings.erase(r);
    });

    if (!canControl) {
        zwlr_gamma_control_v1_send_failed(gcRes);
        return;
    }
    zwlr_gamma_control_v1_send_gamma_size(gcRes, effectiveGammaSize);
}

void WlrGammaControlGlobal::managerDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlrGammaControlGlobal::gammaSetGamma(wl_client*, wl_resource* resource, std::int32_t fd)
{
    auto* b = static_cast<GammaBinding*>(wl_resource_get_user_data(resource));
    if (!b || !b->owner || !b->owner->m_compositor) {
        if (fd >= 0) {
            ::close(fd);
        }
        return;
    }
    if (!b->active || !b->output.isValid()) {
        if (fd >= 0) {
            ::close(fd);
        }
        return;
    }
    if (fd < 0) {
        wl_resource_post_error(resource, ZWLR_GAMMA_CONTROL_V1_ERROR_INVALID_GAMMA, "invalid gamma table fd");
        return;
    }

    const std::size_t lutSize = b->gammaSize;
    const std::size_t expectedBytes = lutSize * 3 * sizeof(std::uint16_t);
    std::vector<std::uint16_t> samples;
    const bool ok = readExactGammaFd(fd, expectedBytes, samples);
    ::close(fd);

    if (!ok || samples.size() != lutSize * 3) {
        wl_resource_post_error(resource, ZWLR_GAMMA_CONTROL_V1_ERROR_INVALID_GAMMA,
                               "gamma table fd size does not match 3 * gamma_size * sizeof(uint16_t)");
        return;
    }

    std::vector<std::uint16_t> red(samples.begin(), samples.begin() + static_cast<std::ptrdiff_t>(lutSize));
    std::vector<std::uint16_t> green(samples.begin() + static_cast<std::ptrdiff_t>(lutSize),
                                     samples.begin() + static_cast<std::ptrdiff_t>(lutSize * 2));
    std::vector<std::uint16_t> blue(samples.begin() + static_cast<std::ptrdiff_t>(lutSize * 2), samples.end());

    if (!b->owner->m_compositor->setOutputGammaLut(b->output, std::move(red), std::move(green), std::move(blue))) {
        const OutputId failedOutput = b->output;
        b->active = false;
        b->owner->m_activeByOutput.erase(failedOutput);
        b->output = OutputId{};
        (void)b->owner->m_compositor->clearOutputGammaLut(failedOutput);
        zwlr_gamma_control_v1_send_failed(resource);
    }
}

void WlrGammaControlGlobal::gammaDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

} // namespace Phosphor
