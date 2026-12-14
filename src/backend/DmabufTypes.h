// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cerrno>
#include <cstdint>

#include <linux/dma-buf.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace Phosphor {

/// One DRM fourcc + 64-bit format modifier pair negotiated between host and GPU.
struct DrmFormatModifier
{
    std::uint32_t drmFormat = 0;
    std::uint64_t modifier = 0;

    [[nodiscard]] bool operator==(const DrmFormatModifier& other) const noexcept = default;
};

/// One exported plane of a multi-plane or single-plane dma-buf image.
struct DmabufPlane
{
    int fd = -1;
    std::uint32_t offset = 0;
    std::uint32_t stride = 0;
};

constexpr std::uint64_t kDrmFormatModInvalid = 0x00ffffffffffffffULL;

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
