// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <wayland/WlDmabuf.h>

#include <core/Compositor.h>

#include "linux-dmabuf-v1-server-protocol.h"

#include <wayland-server-core.h>
#include <wayland-server-protocol.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <limits>
#include <sys/mman.h>
#include <unistd.h>

namespace Phosphor {

namespace {

#if defined(ZWP_LINUX_BUFFER_PARAMS_V1_SET_SAMPLING_DEVICE_SINCE_VERSION)                                              \
    && defined(ZWP_LINUX_DMABUF_FEEDBACK_V1_TRANCHE_FLAGS_SAMPLING_SINCE_VERSION)
constexpr std::uint32_t kMaxDmabufVersion = 6;
#else
constexpr std::uint32_t kMaxDmabufVersion = 5;
#endif
constexpr std::uint32_t kKnownDmabufFlags = ZWP_LINUX_BUFFER_PARAMS_V1_FLAGS_Y_INVERT
    | ZWP_LINUX_BUFFER_PARAMS_V1_FLAGS_INTERLACED | ZWP_LINUX_BUFFER_PARAMS_V1_FLAGS_BOTTOM_FIRST;

struct FormatTableEntry
{
    std::uint32_t format = 0;
    std::uint32_t pad = 0;
    std::uint64_t modifier = 0;
};
static_assert(sizeof(FormatTableEntry) == 16);

[[nodiscard]] std::uint32_t maxDmabufVersion() noexcept
{
    return std::min<std::uint32_t>(kMaxDmabufVersion,
                                   static_cast<std::uint32_t>(zwp_linux_dmabuf_v1_interface.version));
}

} // namespace

WlDmabufGlobal::~WlDmabufGlobal()
{
    shutdown();
}

bool WlDmabufGlobal::init(Compositor* compositor, wl_display* display)
{
    const dev_t savedDev = m_mainDeviceId;
    std::vector<DrmFormatModifier> savedFormats = std::move(m_formats);
    shutdown();
    if (!compositor || !display) {
        return false;
    }
    m_compositor = compositor;
    m_display = display;
    m_mainDeviceId = savedDev;
    m_formats = std::move(savedFormats);

    // Publish zwp_linux_dmabuf_v1 only once a GPU importer configures formats via
    // setFeedbackConfig(), so null-RHI / SHM-only hosts keep clients on wl_shm.
    if (!m_formats.empty()) {
        m_global = wl_global_create(display, &zwp_linux_dmabuf_v1_interface, static_cast<int>(maxDmabufVersion()), this,
                                    &bindDmabuf);
        return m_global != nullptr;
    }
    return true;
}

void WlDmabufGlobal::shutdown()
{
    for (auto& [res, _] : m_paramsBindings) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_paramsBindings.clear();

    for (auto& [res, _] : m_feedbackBindings) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_feedbackBindings.clear();

    for (auto& [res, _] : m_bufferBindings) {
        wl_resource_set_user_data(res, nullptr);
    }
    m_bufferBindings.clear();

    if (m_global) {
        wl_global_destroy(m_global);
        m_global = nullptr;
    }
    m_formats.clear();
    m_knownScanoutFormats.clear();
    m_surfaceScanoutTranches.clear();
    m_defaultFeedbackRevision = 1;
    m_mainDeviceId = 0;
    m_display = nullptr;
    m_compositor = nullptr;
}

void WlDmabufGlobal::setFeedbackConfig(dev_t mainDeviceId, std::vector<DrmFormatModifier> formats)
{
    // Deduplicate (format, modifier) pairs (linux-dmabuf-v1 forbids duplicates in a tranche).
    std::vector<DrmFormatModifier> uniqueFormats;
    uniqueFormats.reserve(formats.size());
    for (const DrmFormatModifier& fm : formats) {
        if (std::find(uniqueFormats.begin(), uniqueFormats.end(), fm) == uniqueFormats.end()) {
            uniqueFormats.push_back(fm);
        }
    }

    const bool changed = (m_mainDeviceId != mainDeviceId || m_formats != uniqueFormats);
    m_mainDeviceId = mainDeviceId;
    m_formats = std::move(uniqueFormats);
    if (changed) {
        ++m_defaultFeedbackRevision;
    }

    if (!m_global && m_display && !m_formats.empty()) {
        m_global = wl_global_create(m_display, &zwp_linux_dmabuf_v1_interface, static_cast<int>(maxDmabufVersion()),
                                    this, &bindDmabuf);
    }
    if (changed && !m_formats.empty()) {
        for (auto& [res, binding] : m_feedbackBindings) {
            if (binding && !binding->inert && res) {
                sendFeedback(res, binding.get());
            }
        }
    }
}

void WlDmabufGlobal::setSurfaceScanoutTranche(SurfaceId surfaceId, bool active, dev_t targetDeviceId,
                                              std::span<const DrmFormatModifier> scanoutFormats)
{
    if (!surfaceId.isValid()) {
        return;
    }

    std::vector<DrmFormatModifier> uniqueScanout;
    if (active) {
        uniqueScanout.reserve(scanoutFormats.size());
        for (const DrmFormatModifier& fm : scanoutFormats) {
            if (std::find(uniqueScanout.begin(), uniqueScanout.end(), fm) == uniqueScanout.end()) {
                uniqueScanout.push_back(fm);
            }
            if (std::find(m_knownScanoutFormats.begin(), m_knownScanoutFormats.end(), fm)
                == m_knownScanoutFormats.end()) {
                m_knownScanoutFormats.push_back(fm);
            }
        }
    }
    const bool effectiveActive = active && !uniqueScanout.empty();
    const dev_t effectiveDev = effectiveActive ? (targetDeviceId != 0 ? targetDeviceId : m_mainDeviceId) : 0;

    auto& entry = m_surfaceScanoutTranches[surfaceId];
    const bool changed =
        (entry.active != effectiveActive || entry.targetDeviceId != effectiveDev || entry.formats != uniqueScanout);
    if (!changed) {
        return;
    }
    entry.active = effectiveActive;
    entry.targetDeviceId = effectiveDev;
    entry.formats = std::move(uniqueScanout);
    ++entry.revision;

    if (!effectiveActive) {
        // Keep entry with active=false and bumped revision so duplicate suppression tracks the deactivation.
        entry.formats.clear();
    }

    if (m_formats.empty()) {
        return;
    }
    for (auto& [res, binding] : m_feedbackBindings) {
        if (binding && !binding->inert && binding->isSurfaceFeedback && binding->surface == surfaceId && res) {
            sendFeedback(res, binding.get());
        }
    }
}

bool WlDmabufGlobal::isFormatAdvertised(const DrmFormatModifier& fm) const noexcept
{
    if (std::find(m_formats.begin(), m_formats.end(), fm) != m_formats.end()) {
        return true;
    }
    if (std::find(m_knownScanoutFormats.begin(), m_knownScanoutFormats.end(), fm) != m_knownScanoutFormats.end()) {
        return true;
    }
    for (const auto& [_, tr] : m_surfaceScanoutTranches) {
        if (tr.active && std::find(tr.formats.begin(), tr.formats.end(), fm) != tr.formats.end()) {
            return true;
        }
    }
    return false;
}

bool WlDmabufGlobal::isScanoutOnlyFormat(const DrmFormatModifier& fm) const noexcept
{
    if (std::find(m_formats.begin(), m_formats.end(), fm) != m_formats.end()) {
        return false;
    }
    if (std::find(m_knownScanoutFormats.begin(), m_knownScanoutFormats.end(), fm) != m_knownScanoutFormats.end()) {
        return true;
    }
    for (const auto& [_, tr] : m_surfaceScanoutTranches) {
        if (tr.active && std::find(tr.formats.begin(), tr.formats.end(), fm) != tr.formats.end()) {
            return true;
        }
    }
    return false;
}

void WlDmabufGlobal::onSurfaceDestroyed(SurfaceId surfaceId)
{
    if (!surfaceId.isValid()) {
        return;
    }
    m_surfaceScanoutTranches.erase(surfaceId);
    for (auto& [res, binding] : m_feedbackBindings) {
        if (binding && binding->isSurfaceFeedback && binding->surface == surfaceId) {
            binding->surface = SurfaceId{};
            binding->inert = true;
        }
    }
}

BufferId WlDmabufGlobal::bufferIdFromResource(wl_resource* resource) const noexcept
{
    if (!resource) {
        return {};
    }
    auto it = m_bufferBindings.find(resource);
    if (it == m_bufferBindings.end() || !it->second) {
        return {};
    }
    return it->second->bufferId;
}

int WlDmabufGlobal::createSealedFormatTableFd(const std::vector<DrmFormatModifier>& tableFormats,
                                              std::uint32_t& outByteSize) const noexcept
{
    outByteSize = 0;
    const std::size_t count = std::min<std::size_t>(tableFormats.size(), 65535);
    if (count == 0) {
        return -1;
    }
    const std::size_t byteSize = count * sizeof(FormatTableEntry);
    const int fd = ::memfd_create("phosphor-dmabuf-formats", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0) {
        return -1;
    }

    std::vector<FormatTableEntry> table(count);
    for (std::size_t i = 0; i < count; ++i) {
        table[i].format = tableFormats[i].drmFormat;
        table[i].pad = 0;
        table[i].modifier = tableFormats[i].modifier;
    }

    const auto* bytes = reinterpret_cast<const std::uint8_t*>(table.data());
    std::size_t written = 0;
    while (written < byteSize) {
        const ssize_t rc = ::write(fd, bytes + written, byteSize - written);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            ::close(fd);
            return -1;
        }
        if (rc == 0) {
            ::close(fd);
            return -1;
        }
        written += static_cast<std::size_t>(rc);
    }
    if (::lseek(fd, 0, SEEK_SET) < 0) {
        ::close(fd);
        return -1;
    }
    (void)::fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL);
    outByteSize = static_cast<std::uint32_t>(byteSize);
    return fd;
}

void WlDmabufGlobal::sendFeedback(wl_resource* feedbackRes, FeedbackBinding* binding)
{
    if (!feedbackRes || m_formats.empty()) {
        return;
    }

    bool scanoutActive = false;
    dev_t scanoutDev = 0;
    std::uint64_t scanoutRev = 0;
    const std::vector<DrmFormatModifier>* scanoutFormats = nullptr;
    if (binding && binding->isSurfaceFeedback && !binding->inert && binding->surface.isValid()) {
        if (const auto it = m_surfaceScanoutTranches.find(binding->surface); it != m_surfaceScanoutTranches.end()) {
            scanoutActive = it->second.active && !it->second.formats.empty();
            scanoutDev = scanoutActive ? it->second.targetDeviceId : 0;
            scanoutRev = it->second.revision;
            if (scanoutActive) {
                scanoutFormats = &it->second.formats;
            }
        }
    }

    // Suppress duplicate feedback events when neither default nor scanout tranches changed.
    if (binding && binding->hasSentFeedback && binding->lastSentDefaultRev == m_defaultFeedbackRevision
        && binding->lastSentScanoutActive == scanoutActive && binding->lastSentScanoutDevice == scanoutDev
        && (!scanoutActive || binding->lastSentScanoutRev == scanoutRev)) {
        return;
    }

    // Build combined deduplicated format table (default formats + optional plane-only scanout formats).
    std::vector<DrmFormatModifier> combinedFormats;
    combinedFormats.reserve(m_formats.size() + (scanoutFormats ? scanoutFormats->size() : 0));
    std::vector<std::uint16_t> defaultIndices;
    defaultIndices.reserve(m_formats.size());
    std::vector<std::uint16_t> scanoutIndices;

    auto internFormat = [&](const DrmFormatModifier& fm, std::uint16_t& outIdx) -> bool {
        const auto it = std::find(combinedFormats.begin(), combinedFormats.end(), fm);
        if (it != combinedFormats.end()) {
            outIdx = static_cast<std::uint16_t>(std::distance(combinedFormats.begin(), it));
            return true;
        }
        if (combinedFormats.size() >= 65535) {
            return false;
        }
        outIdx = static_cast<std::uint16_t>(combinedFormats.size());
        combinedFormats.push_back(fm);
        return true;
    };

    if (scanoutFormats) {
        scanoutIndices.reserve(scanoutFormats->size());
        for (const DrmFormatModifier& fm : *scanoutFormats) {
            std::uint16_t idx = 0;
            if (internFormat(fm, idx)) {
                scanoutIndices.push_back(idx);
            }
        }
    }
    for (const DrmFormatModifier& fm : m_formats) {
        std::uint16_t idx = 0;
        if (internFormat(fm, idx)) {
            defaultIndices.push_back(idx);
        }
    }

    std::uint32_t tableSize = 0;
    const int tableFd = createSealedFormatTableFd(combinedFormats, tableSize);
    if (tableFd < 0 || tableSize == 0) {
        wl_client_post_no_memory(wl_resource_get_client(feedbackRes));
        return;
    }

    bool sendMainDevice = true;
#ifdef ZWP_LINUX_DMABUF_FEEDBACK_V1_TRANCHE_FLAGS_SAMPLING_SINCE_VERSION
    if (wl_resource_get_version(feedbackRes) >= ZWP_LINUX_DMABUF_FEEDBACK_V1_TRANCHE_FLAGS_SAMPLING_SINCE_VERSION) {
        sendMainDevice = false;
    }
#endif
    if (sendMainDevice) {
        wl_array mainDevArr;
        wl_array_init(&mainDevArr);
        if (void* ptr = wl_array_add(&mainDevArr, sizeof(dev_t))) {
            std::memcpy(ptr, &m_mainDeviceId, sizeof(dev_t));
        }
        zwp_linux_dmabuf_feedback_v1_send_main_device(feedbackRes, &mainDevArr);
        wl_array_release(&mainDevArr);
    }
    zwp_linux_dmabuf_feedback_v1_send_format_table(feedbackRes, tableFd, tableSize);
    ::close(tableFd);

    auto emitTranche = [&](dev_t targetDev, std::uint32_t flags, const std::vector<std::uint16_t>& indices) {
        wl_array devArr;
        wl_array_init(&devArr);
        if (void* ptr = wl_array_add(&devArr, sizeof(dev_t))) {
            std::memcpy(ptr, &targetDev, sizeof(dev_t));
        }
        wl_array idxArr;
        wl_array_init(&idxArr);
        for (const std::uint16_t idx : indices) {
            if (void* p = wl_array_add(&idxArr, sizeof(std::uint16_t))) {
                std::memcpy(p, &idx, sizeof(std::uint16_t));
            }
        }
        zwp_linux_dmabuf_feedback_v1_send_tranche_target_device(feedbackRes, &devArr);
        zwp_linux_dmabuf_feedback_v1_send_tranche_flags(feedbackRes, flags);
        zwp_linux_dmabuf_feedback_v1_send_tranche_formats(feedbackRes, &idxArr);
        zwp_linux_dmabuf_feedback_v1_send_tranche_done(feedbackRes);
        wl_array_release(&idxArr);
        wl_array_release(&devArr);
    };

    if (scanoutActive && !scanoutIndices.empty()) {
        emitTranche(scanoutDev, ZWP_LINUX_DMABUF_FEEDBACK_V1_TRANCHE_FLAGS_SCANOUT, scanoutIndices);
    }
    std::uint32_t defaultTrancheFlags = 0;
#ifdef ZWP_LINUX_DMABUF_FEEDBACK_V1_TRANCHE_FLAGS_SAMPLING_SINCE_VERSION
    if (wl_resource_get_version(feedbackRes) >= ZWP_LINUX_DMABUF_FEEDBACK_V1_TRANCHE_FLAGS_SAMPLING_SINCE_VERSION) {
        defaultTrancheFlags |= ZWP_LINUX_DMABUF_FEEDBACK_V1_TRANCHE_FLAGS_SAMPLING;
    }
#endif
    emitTranche(m_mainDeviceId, defaultTrancheFlags, defaultIndices);
    zwp_linux_dmabuf_feedback_v1_send_done(feedbackRes);

    if (binding) {
        binding->hasSentFeedback = true;
        binding->lastSentDefaultRev = m_defaultFeedbackRevision;
        binding->lastSentScanoutActive = scanoutActive;
        binding->lastSentScanoutDevice = scanoutDev;
        binding->lastSentScanoutRev = scanoutRev;
    }
}

void WlDmabufGlobal::bindDmabuf(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
{
    auto* self = static_cast<WlDmabufGlobal*>(data);
    if (!self) {
        return;
    }
    const std::uint32_t boundVer = std::min(version, maxDmabufVersion());
    wl_resource* res = wl_resource_create(client, &zwp_linux_dmabuf_v1_interface, static_cast<int>(boundVer), id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }

    static constexpr struct zwp_linux_dmabuf_v1_interface kDmabufIface = {
        .destroy = &dmabufDestroy,
        .create_params = &dmabufCreateParams,
        .get_default_feedback = &dmabufGetDefaultFeedback,
        .get_surface_feedback = &dmabufGetSurfaceFeedback,
    };
    wl_resource_set_implementation(res, &kDmabufIface, self, nullptr);

    // Versions 1-3 advertise formats/modifiers directly on bind (v4+ uses feedback objects).
    if (boundVer < ZWP_LINUX_DMABUF_V1_GET_DEFAULT_FEEDBACK_SINCE_VERSION) {
        std::vector<std::uint32_t> sentFormats;
        for (const DrmFormatModifier& fm : self->m_formats) {
            if (std::find(sentFormats.begin(), sentFormats.end(), fm.drmFormat) == sentFormats.end()) {
                zwp_linux_dmabuf_v1_send_format(res, fm.drmFormat);
                sentFormats.push_back(fm.drmFormat);
            }
            if (boundVer >= ZWP_LINUX_DMABUF_V1_MODIFIER_SINCE_VERSION) {
                zwp_linux_dmabuf_v1_send_modifier(res, fm.drmFormat, static_cast<std::uint32_t>(fm.modifier >> 32),
                                                  static_cast<std::uint32_t>(fm.modifier & 0xFFFFFFFFu));
            }
        }
    }
}

void WlDmabufGlobal::dmabufDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlDmabufGlobal::dmabufCreateParams(wl_client* client, wl_resource* resource, std::uint32_t paramsId)
{
    auto* self = static_cast<WlDmabufGlobal*>(wl_resource_get_user_data(resource));
    if (!self) {
        return;
    }
    wl_resource* paramsRes =
        wl_resource_create(client, &zwp_linux_buffer_params_v1_interface, wl_resource_get_version(resource), paramsId);
    if (!paramsRes) {
        wl_client_post_no_memory(client);
        return;
    }

    auto binding = std::make_unique<ParamsBinding>();
    binding->owner = self;
    ParamsBinding* raw = binding.get();
    self->m_paramsBindings[paramsRes] = std::move(binding);

    static const struct zwp_linux_buffer_params_v1_interface kParamsIface = []() {
        struct zwp_linux_buffer_params_v1_interface v{};
        v.destroy = &paramsDestroy;
        v.add = &paramsAdd;
        v.create = &paramsCreate;
        v.create_immed = &paramsCreateImmed;
#ifdef ZWP_LINUX_BUFFER_PARAMS_V1_SET_SAMPLING_DEVICE_SINCE_VERSION
        v.set_sampling_device = &paramsSetSamplingDevice;
#endif
        return v;
    }();
    wl_resource_set_implementation(paramsRes, &kParamsIface, raw, [](wl_resource* r) {
        if (auto* b = static_cast<ParamsBinding*>(wl_resource_get_user_data(r)); b && b->owner) {
            b->owner->m_paramsBindings.erase(r);
        }
    });
}

void WlDmabufGlobal::dmabufGetDefaultFeedback(wl_client* client, wl_resource* resource, std::uint32_t id)
{
    auto* self = static_cast<WlDmabufGlobal*>(wl_resource_get_user_data(resource));
    if (!self) {
        return;
    }
    wl_resource* fbRes =
        wl_resource_create(client, &zwp_linux_dmabuf_feedback_v1_interface, wl_resource_get_version(resource), id);
    if (!fbRes) {
        wl_client_post_no_memory(client);
        return;
    }

    auto binding = std::make_unique<FeedbackBinding>();
    binding->owner = self;
    FeedbackBinding* raw = binding.get();
    self->m_feedbackBindings[fbRes] = std::move(binding);

    static constexpr struct zwp_linux_dmabuf_feedback_v1_interface kFbIface = {
        .destroy = &feedbackDestroy,
    };
    wl_resource_set_implementation(fbRes, &kFbIface, raw, [](wl_resource* r) {
        if (auto* b = static_cast<FeedbackBinding*>(wl_resource_get_user_data(r)); b && b->owner) {
            b->owner->m_feedbackBindings.erase(r);
        }
    });

    self->sendFeedback(fbRes, raw);
}

void WlDmabufGlobal::dmabufGetSurfaceFeedback(wl_client* client, wl_resource* resource, std::uint32_t id,
                                              wl_resource* surfaceRes)
{
    auto* self = static_cast<WlDmabufGlobal*>(wl_resource_get_user_data(resource));
    if (!self || !self->m_compositor) {
        return;
    }
    wl_resource* fbRes =
        wl_resource_create(client, &zwp_linux_dmabuf_feedback_v1_interface, wl_resource_get_version(resource), id);
    if (!fbRes) {
        wl_client_post_no_memory(client);
        return;
    }

    auto binding = std::make_unique<FeedbackBinding>();
    binding->owner = self;
    binding->surface = self->m_compositor->surfaceIdFromResource(surfaceRes);
    binding->isSurfaceFeedback = true;
    binding->inert = !binding->surface.isValid();
    FeedbackBinding* raw = binding.get();
    self->m_feedbackBindings[fbRes] = std::move(binding);

    static constexpr struct zwp_linux_dmabuf_feedback_v1_interface kFbIface = {
        .destroy = &feedbackDestroy,
    };
    wl_resource_set_implementation(fbRes, &kFbIface, raw, [](wl_resource* r) {
        if (auto* b = static_cast<FeedbackBinding*>(wl_resource_get_user_data(r)); b && b->owner) {
            b->owner->m_feedbackBindings.erase(r);
        }
    });

    self->sendFeedback(fbRes, raw);
}

void WlDmabufGlobal::paramsDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlDmabufGlobal::paramsAdd(wl_client*, wl_resource* resource, std::int32_t fd, std::uint32_t planeIdx,
                               std::uint32_t offset, std::uint32_t stride, std::uint32_t modifierHi,
                               std::uint32_t modifierLo)
{
    auto* bind = static_cast<ParamsBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner) {
        if (fd >= 0) {
            ::close(fd);
        }
        return;
    }
    if (bind->used) {
        if (fd >= 0) {
            ::close(fd);
        }
        wl_resource_post_error(resource, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED,
                               "params object already used to create a buffer");
        return;
    }
    if (planeIdx >= 4) {
        if (fd >= 0) {
            ::close(fd);
        }
        wl_resource_post_error(resource, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_IDX, "plane index %u out of range",
                               planeIdx);
        return;
    }
    if ((bind->planeMask & (1u << planeIdx)) != 0) {
        if (fd >= 0) {
            ::close(fd);
        }
        wl_resource_post_error(resource, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_SET, "plane %u already set", planeIdx);
        return;
    }
    if (fd < 0) {
        wl_resource_post_error(resource, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INCOMPLETE, "invalid negative dma-buf fd");
        return;
    }

    const std::uint64_t modifier =
        (static_cast<std::uint64_t>(modifierHi) << 32) | static_cast<std::uint64_t>(modifierLo);
    if (bind->hasModifier && bind->desc.modifier != modifier) {
        ::close(fd);
        wl_resource_post_error(resource, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_FORMAT,
                               "mismatched modifiers across planes");
        return;
    }

    bind->hasModifier = true;
    bind->desc.modifier = modifier;
    bind->desc.planes[planeIdx].fd = fd;
    bind->desc.planes[planeIdx].offset = offset;
    bind->desc.planes[planeIdx].stride = stride;
    bind->planeMask |= (1u << planeIdx);
}

bool WlDmabufGlobal::validateParams(wl_resource* paramsRes, ParamsBinding& params, std::int32_t width,
                                    std::int32_t height, std::uint32_t format, std::uint32_t flags,
                                    bool immediate) const
{
    if (params.used) {
        wl_resource_post_error(paramsRes, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED,
                               "params object already used to create a buffer");
        return false;
    }
    params.used = true;

    if (params.planeMask == 0) {
        wl_resource_post_error(paramsRes, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INCOMPLETE, "no planes added to params");
        return false;
    }

    std::uint32_t planeCount = 0;
    while (planeCount < 4 && (params.planeMask & (1u << planeCount)) != 0) {
        ++planeCount;
    }
    const std::uint32_t expectedMask = (1u << planeCount) - 1u;
    if (params.planeMask != expectedMask) {
        wl_resource_post_error(paramsRes, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INCOMPLETE,
                               "non-contiguous plane indices in params");
        return false;
    }
    params.desc.planeCount = planeCount;

    if (width <= 0 || height <= 0) {
        wl_resource_post_error(paramsRes, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_DIMENSIONS,
                               "invalid dma-buf dimensions %dx%d", width, height);
        return false;
    }

    // Starting from v4, linux-dmabuf-v1 requires INVALID_FORMAT for unadvertised (format, modifier).
    if (wl_resource_get_version(paramsRes) >= 4 && !m_formats.empty()) {
        const DrmFormatModifier requested{format, params.desc.modifier};
        if (!isFormatAdvertised(requested)) {
            wl_resource_post_error(paramsRes, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_FORMAT,
                                   "format 0x%x with modifier 0x%llx was not advertised", format,
                                   static_cast<unsigned long long>(params.desc.modifier));
            return false;
        }
    }

    // Check plane offset/stride arithmetic and dma-buf file size where seekable.
    const bool isLinear = (params.desc.modifier == DRM_FORMAT_MOD_LINEAR
                           || (params.desc.modifier == kDrmFormatModInvalid && planeCount == 1));
    for (std::uint32_t i = 0; i < planeCount; ++i) {
        const DmabufPlane& p = params.desc.planes[i];
        if (p.fd < 0 || p.stride == 0) {
            wl_resource_post_error(paramsRes, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_OUT_OF_BOUNDS,
                                   "invalid plane %u fd or zero stride", i);
            return false;
        }
        std::uint64_t requiredBytes = static_cast<std::uint64_t>(p.offset) + static_cast<std::uint64_t>(p.stride);
        if (isLinear && i == 0) {
            const std::uint64_t planeBytes = static_cast<std::uint64_t>(p.stride) * static_cast<std::uint64_t>(height);
            if (planeBytes > std::numeric_limits<std::uint64_t>::max() - static_cast<std::uint64_t>(p.offset)) {
                wl_resource_post_error(paramsRes, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_OUT_OF_BOUNDS,
                                       "plane 0 offset + stride * height overflow");
                return false;
            }
            requiredBytes = static_cast<std::uint64_t>(p.offset) + planeBytes;
        }
        const off_t fdSize = ::lseek(p.fd, 0, SEEK_END);
        if (fdSize >= 0) {
            (void)::lseek(p.fd, 0, SEEK_SET);
            if (static_cast<std::uint64_t>(fdSize) < requiredBytes) {
                wl_resource_post_error(paramsRes, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_OUT_OF_BOUNDS,
                                       "plane %u exceeds dma-buf size", i);
                return false;
            }
        }
    }

    // Reject unknown or unsupported interlaced flags.
    if ((flags & ~kKnownDmabufFlags) != 0
        || (flags & (ZWP_LINUX_BUFFER_PARAMS_V1_FLAGS_INTERLACED | ZWP_LINUX_BUFFER_PARAMS_V1_FLAGS_BOTTOM_FIRST))
            != 0) {
        if (immediate) {
            wl_resource_post_error(paramsRes, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_WL_BUFFER,
                                   "unsupported dma-buf flags 0x%x", flags);
        } else {
            zwp_linux_buffer_params_v1_send_failed(paramsRes);
        }
        return false;
    }

    return true;
}

wl_resource* WlDmabufGlobal::createDmabufWlBuffer(wl_client* client, std::uint32_t bufferIdHint, ParamsBinding& params,
                                                  std::int32_t width, std::int32_t height, std::uint32_t format,
                                                  std::uint32_t flags, bool immediate, wl_resource* paramsRes)
{
    if (!m_compositor) {
        return nullptr;
    }

    params.desc.width = width;
    params.desc.height = height;
    params.desc.drmFormat = format;
    params.desc.flags = flags;

    wl_resource* bufRes = wl_resource_create(client, &wl_buffer_interface, 1, bufferIdHint);
    if (!bufRes) {
        wl_client_post_no_memory(client);
        return nullptr;
    }

    // Transfer plane fd ownership into the compositor's BufferCold record and run
    // immediate Vulkan import validation (workspace#32: fail before first commit).
    ClientDmabufDesc transferred = params.desc;
    for (std::uint32_t i = 0; i < 4; ++i) {
        params.desc.planes[i].fd = -1;
    }
    params.desc.planeCount = 0;

    const BufferId bufId = m_compositor->createDmabufBuffer(std::move(transferred), bufRes);
    if (!bufId.isValid()) {
        wl_resource_destroy(bufRes);
        if (immediate) {
            wl_resource_post_error(paramsRes, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_WL_BUFFER,
                                   "dma-buf import failed");
        } else {
            zwp_linux_buffer_params_v1_send_failed(paramsRes);
        }
        return nullptr;
    }

    auto binding = std::make_unique<BufferBinding>();
    binding->owner = this;
    binding->bufferId = bufId;
    BufferBinding* raw = binding.get();
    m_bufferBindings[bufRes] = std::move(binding);

    static constexpr struct wl_buffer_interface kBufIface = {
        .destroy = &bufferDestroy,
    };
    wl_resource_set_implementation(bufRes, &kBufIface, raw, [](wl_resource* r) {
        auto* b = static_cast<BufferBinding*>(wl_resource_get_user_data(r));
        if (!b || !b->owner) {
            return;
        }
        WlDmabufGlobal* owner = b->owner;
        const BufferId id = b->bufferId;
        owner->m_bufferBindings.erase(r);
        if (owner->m_compositor && id.isValid()) {
            owner->m_compositor->destroyBuffer(id);
        }
    });

    return bufRes;
}

void WlDmabufGlobal::paramsCreate(wl_client* client, wl_resource* resource, std::int32_t width, std::int32_t height,
                                  std::uint32_t format, std::uint32_t flags)
{
    auto* bind = static_cast<ParamsBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner) {
        return;
    }
    if (!bind->owner->validateParams(resource, *bind, width, height, format, flags, /*immediate=*/false)) {
        bind->desc.closeFds();
        return;
    }
    wl_resource* bufRes = bind->owner->createDmabufWlBuffer(client, /*bufferIdHint=*/0, *bind, width, height, format,
                                                            flags, /*immediate=*/false, resource);
    if (bufRes) {
        zwp_linux_buffer_params_v1_send_created(resource, bufRes);
    }
}

void WlDmabufGlobal::paramsCreateImmed(wl_client* client, wl_resource* resource, std::uint32_t bufferId,
                                       std::int32_t width, std::int32_t height, std::uint32_t format,
                                       std::uint32_t flags)
{
    auto* bind = static_cast<ParamsBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner) {
        return;
    }
    if (!bind->owner->validateParams(resource, *bind, width, height, format, flags, /*immediate=*/true)) {
        bind->desc.closeFds();
        return;
    }
    (void)bind->owner->createDmabufWlBuffer(client, bufferId, *bind, width, height, format, flags, /*immediate=*/true,
                                            resource);
}

void WlDmabufGlobal::paramsSetSamplingDevice(wl_client*, wl_resource* resource, wl_array* device)
{
    auto* bind = static_cast<ParamsBinding*>(wl_resource_get_user_data(resource));
    if (!bind || !bind->owner) {
        return;
    }
    if (bind->used) {
        wl_resource_post_error(resource, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED,
                               "params object already used to create a buffer");
        return;
    }
#ifdef ZWP_LINUX_BUFFER_PARAMS_V1_SET_SAMPLING_DEVICE_SINCE_VERSION
    if (!device || device->size != sizeof(dev_t)) {
        wl_resource_post_error(resource, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_DEV_T_SIZE,
                               "sampling device array size %zu does not match sizeof(dev_t) (%zu)",
                               device ? device->size : std::size_t{0}, sizeof(dev_t));
        return;
    }
    dev_t dev = 0;
    std::memcpy(&dev, device->data, sizeof(dev_t));
    bind->desc.hasSamplingDevice = true;
    bind->desc.samplingDevice = dev;
#else
    (void)device;
#endif
}

void WlDmabufGlobal::feedbackDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void WlDmabufGlobal::bufferDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

} // namespace Phosphor
