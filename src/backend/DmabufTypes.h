// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Handle.h>

#include <array>
#include <cerrno>
#include <cstdint>

#include <drm_fourcc.h>
#include <linux/dma-buf.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <unistd.h>

namespace Phosphor {

constexpr std::uint32_t kDmabufFlagYInvert = 1u << 0;
constexpr std::uint32_t kDmabufFlagInterlaced = 1u << 1;
constexpr std::uint32_t kDmabufFlagBottomFirst = 1u << 2;

/// One DRM fourcc + 64-bit format modifier pair negotiated between host and GPU.
struct DrmFormatModifier
{
    std::uint32_t drmFormat = 0;
    std::uint64_t modifier = 0;

    [[nodiscard]] bool operator==(const DrmFormatModifier& other) const noexcept = default;
};

/// One exported or imported plane of a multi-plane or single-plane dma-buf image.
struct DmabufPlane
{
    int fd = -1;
    std::uint32_t offset = 0;
    std::uint32_t stride = 0;
};

constexpr std::uint64_t kDrmFormatModInvalid = 0x00ffffffffffffffULL;

/// Client-supplied dma-buf buffer parameters (zwp_linux_buffer_params_v1).
struct ClientDmabufDesc
{
    std::int32_t width = 0;
    std::int32_t height = 0;
    std::uint32_t drmFormat = 0;
    std::uint64_t modifier = kDrmFormatModInvalid;
    std::uint32_t flags = 0;
    std::uint32_t planeCount = 0;
    std::array<DmabufPlane, 4> planes{};
    bool hasSamplingDevice = false;
    dev_t samplingDevice = 0;

    void closeFds() noexcept
    {
        for (std::uint32_t i = 0; i < 4; ++i) {
            if (planes[i].fd >= 0) {
                ::close(planes[i].fd);
                planes[i].fd = -1;
            }
        }
        planeCount = 0;
    }
};

/// Plain function-pointer hooks connecting Qt-free core Wayland dmabuf handling
/// to the Vulkan/QRhi client dmabuf importer and release barrier tracker.
struct DmabufBackendHooks
{
    void* userData = nullptr;
    /// Import and validate a client dma-buf at params.create / create_immed time
    /// (cached on BufferId). Does not take ownership of fds in @p desc.
    bool (*importDmabuf)(void* userData, BufferId bufferId, const ClientDmabufDesc& desc) = nullptr;
    /// Notify renderer that a BufferId was destroyed.
    void (*destroyDmabuf)(void* userData, BufferId bufferId) = nullptr;
    /// Queue an asynchronous GPU release barrier (or fence-only timeline signal when
    /// @p releaseOwnership is false) for a previously sampled buffer.
    /// Returns true if the renderer will invoke Compositor::completeDmabufRelease();
    /// returns false if the buffer was never sampled and may release immediately on CPU.
    bool (*queueDmabufRelease)(void* userData, BufferId bufferId, SyncTimelineId releaseTimeline,
                               std::uint64_t releasePoint, bool releaseOwnership) = nullptr;
};

[[nodiscard]] inline bool isDrmFormatOpaque(std::uint32_t drmFormat) noexcept
{
    switch (drmFormat) {
    case DRM_FORMAT_XRGB8888:
    case DRM_FORMAT_XBGR8888:
    case DRM_FORMAT_RGBX8888:
    case DRM_FORMAT_BGRX8888:
    case DRM_FORMAT_XRGB2101010:
    case DRM_FORMAT_XBGR2101010:
    case DRM_FORMAT_RGBX1010102:
    case DRM_FORMAT_BGRX1010102:
    case DRM_FORMAT_XBGR16161616F:
    case DRM_FORMAT_XRGB16161616F:
    case DRM_FORMAT_NV12:
    case DRM_FORMAT_P010:
    case DRM_FORMAT_YUV420:
    case DRM_FORMAT_YVU420:
        return true;
    default:
        return false;
    }
}

[[nodiscard]] inline bool isDrmFormatYuv(std::uint32_t drmFormat) noexcept
{
    switch (drmFormat) {
    case DRM_FORMAT_NV12:
    case DRM_FORMAT_P010:
    case DRM_FORMAT_YUV420:
    case DRM_FORMAT_YVU420:
        return true;
    default:
        return false;
    }
}

/// Non-owning descriptor of a GPU-exported dma-buf swapchain image.
/// The swapchain owns the underlying file descriptors until retired.
struct DmabufExportInfo
{
    std::uint64_t bufferKey = 0;
    std::int32_t width = 0;
    std::int32_t height = 0;
    std::uint32_t drmFormat = 0;
    std::uint64_t modifier = kDrmFormatModInvalid;
    std::uint32_t planeCount = 0;
    std::array<DmabufPlane, 4> planes{};
};

/// Attach @p syncFd to @p dmabufFd as an implicit read or write fence via
/// DMA_BUF_IOCTL_IMPORT_SYNC_FILE. Does not take ownership of either fd.
[[nodiscard]] inline bool importDmabufSyncFile(int dmabufFd, int syncFd, bool writeFence) noexcept
{
    if (dmabufFd < 0 || syncFd < 0) {
        return false;
    }
    struct dma_buf_import_sync_file arg{};
    arg.flags = writeFence ? DMA_BUF_SYNC_WRITE : DMA_BUF_SYNC_READ;
    arg.fd = syncFd;
    while (::ioctl(dmabufFd, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &arg) != 0) {
        if (errno == EINTR) {
            continue;
        }
        return false;
    }
    return true;
}

/// Extract a sync_file fd for an upcoming access to @p dmabufFd via
/// DMA_BUF_IOCTL_EXPORT_SYNC_FILE.
/// When @p forWrite is true, exports DMA_BUF_SYNC_RW (waits on all prior
/// readers and writers before writing). When @p forWrite is false, exports
/// DMA_BUF_SYNC_READ (waits on prior writers only before reading).
/// Caller owns the returned fd (or -1 on error / unsupported kernel).
[[nodiscard]] inline int exportDmabufSyncFile(int dmabufFd, bool forWrite) noexcept
{
    if (dmabufFd < 0) {
        return -1;
    }
    struct dma_buf_export_sync_file arg{};
    arg.flags = forWrite ? DMA_BUF_SYNC_RW : DMA_BUF_SYNC_READ;
    arg.fd = -1;
    while (::ioctl(dmabufFd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &arg) != 0) {
        if (errno == EINTR) {
            continue;
        }
        return -1;
    }
    return arg.fd;
}

/// Wait for a kernel sync_file fd to signal, bounded by @p timeoutMs.
[[nodiscard]] inline bool waitSyncFile(int syncFd, int timeoutMs = 1000) noexcept
{
    if (syncFd < 0) {
        return true;
    }
    struct pollfd pfd{};
    pfd.fd = syncFd;
    pfd.events = POLLIN;
    while (true) {
        const int rc = ::poll(&pfd, 1, timeoutMs);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        return rc > 0 && (pfd.revents & (POLLIN | POLLERR)) != 0;
    }
}

} // namespace Phosphor
