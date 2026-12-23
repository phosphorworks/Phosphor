// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/DmabufTypes.h>
#include <backend/HeadlessBackend.h>
#include <core/Compositor.h>
#include <gpu/GpuDevice.h>
#include <gpu/PixelReadback.h>
#include <gpu/Renderer.h>
#include <qpa/PhosphorPlatformIntegration.h>

#include "linux-dmabuf-v1-client-protocol.h"
#include "presentation-time-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#ifdef PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ
#include "linux-drm-syncobj-v1-client-protocol.h"
#endif
#ifdef PHOSPHOR_HAVE_FIFO_V1
#include "fifo-v1-client-protocol.h"
#endif
#ifdef PHOSPHOR_HAVE_COMMIT_TIMING_V1
#include "commit-timing-v1-client-protocol.h"
#endif
#ifdef PHOSPHOR_HAVE_ALPHA_MODIFIER_V1
#include "alpha-modifier-v1-client-protocol.h"
#endif

#include <wayland-client.h>
#include <xf86drm.h>

#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QImage>
#include <QProcess>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QElapsedTimer>
#include <QTest>
#include <QtPlugin>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <limits>
#include <linux/udmabuf.h>
#include <memory>
#include <optional>
#include <poll.h>
#include <string>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

Q_IMPORT_PLUGIN(PhosphorIntegrationPlugin)

using namespace Phosphor;

namespace {

[[nodiscard]] std::int64_t absMonotonicTimeoutNs(std::int64_t deltaNs) noexcept
{
    struct timespec ts{};
    if (::clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return deltaNs;
    }
    return static_cast<std::int64_t>(ts.tv_sec) * 1'000'000'000LL + static_cast<std::int64_t>(ts.tv_nsec) + deltaNs;
}

class ScopedRuntimeDir
{
public:
    ScopedRuntimeDir()
        : m_dir(QStringLiteral("/tmp/test_phase5_dmabuf-XXXXXX"))
    {
        if (m_dir.isValid()) {
            const QByteArray path = m_dir.path().toUtf8();
            ::chmod(path.constData(), 0700);
            m_hadPrev = qEnvironmentVariableIsSet("XDG_RUNTIME_DIR");
            m_prev = qgetenv("XDG_RUNTIME_DIR");
            qputenv("XDG_RUNTIME_DIR", path);
        }
    }

    ~ScopedRuntimeDir()
    {
        if (m_hadPrev) {
            qputenv("XDG_RUNTIME_DIR", m_prev);
        } else {
            qunsetenv("XDG_RUNTIME_DIR");
        }
    }

    [[nodiscard]] bool isValid() const noexcept
    {
        return m_dir.isValid();
    }

private:
    QTemporaryDir m_dir;
    QByteArray m_prev;
    bool m_hadPrev = false;
};

struct TestShmBuffer
{
    wl_shm_pool* pool = nullptr;
    wl_buffer* buffer = nullptr;
    void* mapped = nullptr;
    std::size_t size = 0;
    int fd = -1;
    bool released = false;

    static void onBufferRelease(void* data, wl_buffer*)
    {
        static_cast<TestShmBuffer*>(data)->released = true;
    }

    static constexpr struct wl_buffer_listener kBufListener = {
        .release = &TestShmBuffer::onBufferRelease,
    };

    bool create(wl_shm* shm, std::int32_t w, std::int32_t h, std::uint32_t argbPixel)
    {
        reset();
        const std::int32_t stride = w * 4;
        size = static_cast<std::size_t>(stride) * static_cast<std::size_t>(h);
        fd = ::memfd_create("phosphor-phase5-shm", MFD_CLOEXEC);
        if (fd < 0) {
            return false;
        }
        if (::ftruncate(fd, static_cast<off_t>(size)) != 0) {
            reset();
            return false;
        }
        mapped = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (mapped == MAP_FAILED) {
            mapped = nullptr;
            reset();
            return false;
        }
        auto* px = static_cast<std::uint32_t*>(mapped);
        std::fill(px, px + static_cast<std::size_t>(w) * static_cast<std::size_t>(h), argbPixel);
        pool = wl_shm_create_pool(shm, fd, static_cast<std::int32_t>(size));
        buffer = wl_shm_pool_create_buffer(pool, 0, w, h, stride, WL_SHM_FORMAT_ARGB8888);
        if (!buffer) {
            reset();
            return false;
        }
        wl_buffer_add_listener(buffer, &kBufListener, this);
        return true;
    }

    void reset()
    {
        if (buffer) {
            wl_buffer_destroy(buffer);
            buffer = nullptr;
        }
        if (pool) {
            wl_shm_pool_destroy(pool);
            pool = nullptr;
        }
        if (mapped) {
            ::munmap(mapped, size);
            mapped = nullptr;
        }
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
        size = 0;
        released = false;
    }

    ~TestShmBuffer()
    {
        reset();
    }
};

struct ExportedTestDmabuf
{
    int fd = -1;
    std::int32_t width = 0;
    std::int32_t height = 0;
    std::uint32_t stride = 0;
    std::uint32_t offset = 0;
    std::uint32_t drmFormat = DRM_FORMAT_ARGB8888;
    std::uint64_t modifier = DRM_FORMAT_MOD_LINEAR;

    // Optional Vulkan backing objects when allocated via Vulkan export.
    VkDevice vkDevice = VK_NULL_HANDLE;
    VkImage vkImage = VK_NULL_HANDLE;
    VkDeviceMemory vkMem = VK_NULL_HANDLE;
    PFN_vkDestroyImage destroyImage = nullptr;
    PFN_vkFreeMemory freeMemory = nullptr;

    void reset() noexcept
    {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
        if (vkDevice != VK_NULL_HANDLE) {
            if (vkImage != VK_NULL_HANDLE && destroyImage) {
                destroyImage(vkDevice, vkImage, nullptr);
            }
            if (vkMem != VK_NULL_HANDLE && freeMemory) {
                freeMemory(vkDevice, vkMem, nullptr);
            }
        }
        vkDevice = VK_NULL_HANDLE;
        vkImage = VK_NULL_HANDLE;
        vkMem = VK_NULL_HANDLE;
    }

    ~ExportedTestDmabuf()
    {
        reset();
    }
};

bool createVulkanLinearDmabuf(GpuDevice& device, std::int32_t w, std::int32_t h, std::uint32_t bgraPixel,
                              ExportedTestDmabuf& out)
{
    out.reset();
    if (!device.canExportDmabuf()) {
        return false;
    }

    auto devProc = [&](const char* name) {
        return device.getDeviceProcAddr(name);
    };
    auto instProc = [&](const char* name) {
        return device.getInstanceProcAddr(name);
    };

    auto vkCreateImg = reinterpret_cast<PFN_vkCreateImage>(devProc("vkCreateImage"));
    auto vkDestroyImg = reinterpret_cast<PFN_vkDestroyImage>(devProc("vkDestroyImage"));
    auto vkGetMemReqs = reinterpret_cast<PFN_vkGetImageMemoryRequirements>(devProc("vkGetImageMemoryRequirements"));
    auto vkGetPhysMem =
        reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(instProc("vkGetPhysicalDeviceMemoryProperties"));
    auto vkAllocMem = reinterpret_cast<PFN_vkAllocateMemory>(devProc("vkAllocateMemory"));
    auto vkFreeMem = reinterpret_cast<PFN_vkFreeMemory>(devProc("vkFreeMemory"));
    auto vkBindImg = reinterpret_cast<PFN_vkBindImageMemory>(devProc("vkBindImageMemory"));
    auto vkMapMem = reinterpret_cast<PFN_vkMapMemory>(devProc("vkMapMemory"));
    auto vkUnmapMem = reinterpret_cast<PFN_vkUnmapMemory>(devProc("vkUnmapMemory"));
    auto vkGetSubres = reinterpret_cast<PFN_vkGetImageSubresourceLayout>(devProc("vkGetImageSubresourceLayout"));
    auto vkGetMemFd = reinterpret_cast<PFN_vkGetMemoryFdKHR>(devProc("vkGetMemoryFdKHR"));

    if (!vkCreateImg || !vkDestroyImg || !vkGetMemReqs || !vkGetPhysMem || !vkAllocMem || !vkFreeMem || !vkBindImg
        || !vkMapMem || !vkUnmapMem || !vkGetSubres || !vkGetMemFd) {
        return false;
    }

    const std::uint64_t linearMod = DRM_FORMAT_MOD_LINEAR;
    VkImageDrmFormatModifierListCreateInfoEXT modList{};
    modList.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT;
    modList.drmFormatModifierCount = 1;
    modList.pDrmFormatModifiers = &linearMod;

    VkExternalMemoryImageCreateInfo extImg{};
    extImg.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    extImg.pNext = &modList;
    extImg.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;

    VkImageCreateInfo imgCi{};
    imgCi.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imgCi.pNext = &extImg;
    imgCi.imageType = VK_IMAGE_TYPE_2D;
    imgCi.format = VK_FORMAT_B8G8R8A8_UNORM;
    imgCi.extent = {static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h), 1};
    imgCi.mipLevels = 1;
    imgCi.arrayLayers = 1;
    imgCi.samples = VK_SAMPLE_COUNT_1_BIT;
    imgCi.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    imgCi.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    imgCi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imgCi.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    VkImage img = VK_NULL_HANDLE;
    if (vkCreateImg(device.vkDevice(), &imgCi, nullptr, &img) != VK_SUCCESS) {
        return false;
    }

    VkMemoryRequirements memReqs{};
    vkGetMemReqs(device.vkDevice(), img, &memReqs);

    VkPhysicalDeviceMemoryProperties memProps{};
    vkGetPhysMem(device.physicalDevice(), &memProps);

    std::uint32_t memType = UINT32_MAX;
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (std::uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
        if ((memReqs.memoryTypeBits & (1u << i)) != 0 && (memProps.memoryTypes[i].propertyFlags & want) == want) {
            memType = i;
            break;
        }
    }
    if (memType == UINT32_MAX) {
        vkDestroyImg(device.vkDevice(), img, nullptr);
        return false;
    }

    VkMemoryDedicatedAllocateInfo dedAlloc{};
    dedAlloc.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    dedAlloc.image = img;

    VkExportMemoryAllocateInfo exportAlloc{};
    exportAlloc.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
    exportAlloc.pNext = &dedAlloc;
    exportAlloc.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;

    VkMemoryAllocateInfo allocCi{};
    allocCi.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocCi.pNext = &exportAlloc;
    allocCi.allocationSize = memReqs.size;
    allocCi.memoryTypeIndex = memType;

    VkDeviceMemory mem = VK_NULL_HANDLE;
    if (vkAllocMem(device.vkDevice(), &allocCi, nullptr, &mem) != VK_SUCCESS) {
        vkDestroyImg(device.vkDevice(), img, nullptr);
        return false;
    }
    if (vkBindImg(device.vkDevice(), img, mem, 0) != VK_SUCCESS) {
        vkFreeMem(device.vkDevice(), mem, nullptr);
        vkDestroyImg(device.vkDevice(), img, nullptr);
        return false;
    }

    VkImageSubresource sub{};
    sub.aspectMask = VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT;
    VkSubresourceLayout layout{};
    vkGetSubres(device.vkDevice(), img, &sub, &layout);

    void* ptr = nullptr;
    if (vkMapMem(device.vkDevice(), mem, 0, memReqs.size, 0, &ptr) != VK_SUCCESS || !ptr) {
        vkFreeMem(device.vkDevice(), mem, nullptr);
        vkDestroyImg(device.vkDevice(), img, nullptr);
        return false;
    }
    auto* base = static_cast<std::uint8_t*>(ptr) + layout.offset;
    for (std::int32_t y = 0; y < h; ++y) {
        auto* row = reinterpret_cast<std::uint32_t*>(base + static_cast<std::size_t>(y) * layout.rowPitch);
        std::fill(row, row + w, bgraPixel);
    }
    vkUnmapMem(device.vkDevice(), mem);

    VkMemoryGetFdInfoKHR fdInfo{};
    fdInfo.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR;
    fdInfo.memory = mem;
    fdInfo.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    int dmabufFd = -1;
    if (vkGetMemFd(device.vkDevice(), &fdInfo, &dmabufFd) != VK_SUCCESS || dmabufFd < 0) {
        vkFreeMem(device.vkDevice(), mem, nullptr);
        vkDestroyImg(device.vkDevice(), img, nullptr);
        return false;
    }

    out.fd = dmabufFd;
    out.width = w;
    out.height = h;
    out.stride = static_cast<std::uint32_t>(layout.rowPitch);
    out.offset = static_cast<std::uint32_t>(layout.offset);
    out.drmFormat = DRM_FORMAT_ARGB8888;
    out.modifier = DRM_FORMAT_MOD_LINEAR;
    out.vkDevice = device.vkDevice();
    out.vkImage = img;
    out.vkMem = mem;
    out.destroyImage = vkDestroyImg;
    out.freeMemory = vkFreeMem;
    return true;
}

bool createUdmabuf(std::int32_t w, std::int32_t h, std::uint32_t bgraPixel, ExportedTestDmabuf& out)
{
    out.reset();
    const int udmabufDev = ::open("/dev/udmabuf", O_RDWR | O_CLOEXEC);
    if (udmabufDev < 0) {
        return false;
    }
    const auto devGuard = qScopeGuard([udmabufDev]() {
        ::close(udmabufDev);
    });

    const std::uint32_t stride = static_cast<std::uint32_t>(w) * 4u;
    const std::size_t rawSize = static_cast<std::size_t>(stride) * static_cast<std::size_t>(h);
    const std::size_t pageSize = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
    const std::size_t alignedSize = ((rawSize + pageSize - 1) / pageSize) * pageSize;

    const int memfd = ::memfd_create("phosphor-test-udmabuf", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (memfd < 0) {
        return false;
    }
    const auto memGuard = qScopeGuard([memfd]() {
        ::close(memfd);
    });
    if (::ftruncate(memfd, static_cast<off_t>(alignedSize)) != 0) {
        return false;
    }
    void* ptr = ::mmap(nullptr, alignedSize, PROT_READ | PROT_WRITE, MAP_SHARED, memfd, 0);
    if (ptr == MAP_FAILED) {
        return false;
    }
    auto* px = static_cast<std::uint32_t*>(ptr);
    std::fill(px, px + static_cast<std::size_t>(w) * static_cast<std::size_t>(h), bgraPixel);
    ::munmap(ptr, alignedSize);

    if (::fcntl(memfd, F_ADD_SEALS, F_SEAL_SHRINK) != 0) {
        return false;
    }

    struct udmabuf_create createArg{};
    createArg.memfd = static_cast<std::uint32_t>(memfd);
    createArg.flags = UDMABUF_FLAGS_CLOEXEC;
    createArg.offset = 0;
    createArg.size = alignedSize;
    const int dmaFd = ::ioctl(udmabufDev, UDMABUF_CREATE, &createArg);
    if (dmaFd < 0) {
        return false;
    }

    out.fd = dmaFd;
    out.width = w;
    out.height = h;
    out.stride = stride;
    out.offset = 0;
    out.drmFormat = DRM_FORMAT_ARGB8888;
    out.modifier = DRM_FORMAT_MOD_LINEAR;
    return true;
}

/// Renders until a frame is done. The renderer skips a frame while the GPU works on the frames before it, and a commit
/// waits for the fence of its buffer. Other programs use the GPU too, so both can take some time.
bool renderWhenReady(Renderer& renderer, Compositor& comp, std::uint32_t timestampMs)
{
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < 5000) {
        if (renderer.renderFrame(comp, timestampMs) >= 1u) {
            return true;
        }
        comp.display().dispatchPending(1);
    }
    return false;
}

bool createTestDmabuf(GpuDevice& device, std::int32_t w, std::int32_t h, std::uint32_t bgraPixel,
                      ExportedTestDmabuf& out)
{
    if (createVulkanLinearDmabuf(device, w, h, bgraPixel, out)) {
        return true;
    }
    return createUdmabuf(w, h, bgraPixel, out);
}

struct Phase5Client
{
    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wl_compositor* compositor = nullptr;
    wl_shm* shm = nullptr;
    xdg_wm_base* xdgBase = nullptr;
    wl_output* output = nullptr;
    zwp_linux_dmabuf_v1* dmabuf = nullptr;
    wp_presentation* presentation = nullptr;
#ifdef PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ
    wp_linux_drm_syncobj_manager_v1* syncObjMgr = nullptr;
#endif
#ifdef PHOSPHOR_HAVE_FIFO_V1
    wp_fifo_manager_v1* fifoMgr = nullptr;
#endif
#ifdef PHOSPHOR_HAVE_COMMIT_TIMING_V1
    wp_commit_timing_manager_v1* commitTimingMgr = nullptr;
#endif
#ifdef PHOSPHOR_HAVE_ALPHA_MODIFIER_V1
    wp_alpha_modifier_v1* alphaModifierMgr = nullptr;
#endif

    wl_surface* surface = nullptr;
    xdg_surface* xdgSurface = nullptr;
    xdg_toplevel* xdgToplevel = nullptr;
    bool xdgConfigured = false;
    std::uint32_t presentationClockId = 0xFFFFFFFFu;

    // Feedback tracking
    bool gotMainDevice = false;
    bool gotFormatTable = false;
    bool gotTrancheDone = false;
    bool feedbackDone = false;
    std::size_t formatTableCount = 0;
    std::size_t trancheFormatCount = 0;

    static void regGlobal(void* data, wl_registry* reg, std::uint32_t name, const char* iface, std::uint32_t ver)
    {
        auto* c = static_cast<Phase5Client*>(data);
        if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
            c->compositor =
                static_cast<wl_compositor*>(wl_registry_bind(reg, name, &wl_compositor_interface, std::min(ver, 6u)));
        } else if (std::strcmp(iface, wl_shm_interface.name) == 0) {
            c->shm = static_cast<wl_shm*>(wl_registry_bind(reg, name, &wl_shm_interface, 1));
        } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0) {
            c->xdgBase =
                static_cast<xdg_wm_base*>(wl_registry_bind(reg, name, &xdg_wm_base_interface, std::min(ver, 6u)));
            static constexpr struct xdg_wm_base_listener kWm = {
                .ping =
                    [](void*, xdg_wm_base* wm, std::uint32_t serial) {
                        xdg_wm_base_pong(wm, serial);
                    },
            };
            xdg_wm_base_add_listener(c->xdgBase, &kWm, c);
        } else if (std::strcmp(iface, wl_output_interface.name) == 0 && !c->output) {
            c->output = static_cast<wl_output*>(wl_registry_bind(reg, name, &wl_output_interface, std::min(ver, 4u)));
        } else if (std::strcmp(iface, zwp_linux_dmabuf_v1_interface.name) == 0) {
            c->dmabuf = static_cast<zwp_linux_dmabuf_v1*>(
                wl_registry_bind(reg, name, &zwp_linux_dmabuf_v1_interface, std::min(ver, 5u)));
        } else if (std::strcmp(iface, wp_presentation_interface.name) == 0) {
            c->presentation = static_cast<wp_presentation*>(
                wl_registry_bind(reg, name, &wp_presentation_interface, std::min(ver, 2u)));
            static constexpr struct wp_presentation_listener kPres = {
                .clock_id =
                    [](void* d, wp_presentation*, std::uint32_t clk) {
                        static_cast<Phase5Client*>(d)->presentationClockId = clk;
                    },
            };
            wp_presentation_add_listener(c->presentation, &kPres, c);
        }
#ifdef PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ
        else if (std::strcmp(iface, wp_linux_drm_syncobj_manager_v1_interface.name) == 0) {
            c->syncObjMgr = static_cast<wp_linux_drm_syncobj_manager_v1*>(
                wl_registry_bind(reg, name, &wp_linux_drm_syncobj_manager_v1_interface, 1));
        }
#endif
#ifdef PHOSPHOR_HAVE_FIFO_V1
        else if (std::strcmp(iface, wp_fifo_manager_v1_interface.name) == 0) {
            c->fifoMgr =
                static_cast<wp_fifo_manager_v1*>(wl_registry_bind(reg, name, &wp_fifo_manager_v1_interface, 1));
        }
#endif
#ifdef PHOSPHOR_HAVE_COMMIT_TIMING_V1
        else if (std::strcmp(iface, wp_commit_timing_manager_v1_interface.name) == 0) {
            c->commitTimingMgr = static_cast<wp_commit_timing_manager_v1*>(
                wl_registry_bind(reg, name, &wp_commit_timing_manager_v1_interface, 1));
        }
#endif
#ifdef PHOSPHOR_HAVE_ALPHA_MODIFIER_V1
        else if (std::strcmp(iface, wp_alpha_modifier_v1_interface.name) == 0) {
            c->alphaModifierMgr =
                static_cast<wp_alpha_modifier_v1*>(wl_registry_bind(reg, name, &wp_alpha_modifier_v1_interface, 1));
        }
#endif
    }

    static constexpr struct wl_registry_listener kRegListener = {
        .global = &regGlobal,
        .global_remove = [](void*, wl_registry*, std::uint32_t) { },
    };

    void pump(Compositor& comp, int rounds = 3)
    {
        for (int i = 0; i < rounds; ++i) {
            if (display) {
                wl_display_flush(display);
            }
            comp.display().dispatchPending(0);
            comp.display().flushClients();
            if (display) {
                while (wl_display_prepare_read(display) != 0) {
                    wl_display_dispatch_pending(display);
                }
                struct pollfd pfd{};
                pfd.fd = wl_display_get_fd(display);
                pfd.events = POLLIN;
                if (::poll(&pfd, 1, 2) > 0) {
                    wl_display_read_events(display);
                    wl_display_dispatch_pending(display);
                } else {
                    wl_display_cancel_read(display);
                }
            }
        }
    }

    bool connect(const std::string& socketName, Compositor& comp)
    {
        display = wl_display_connect(socketName.c_str());
        if (!display) {
            return false;
        }
        registry = wl_display_get_registry(display);
        wl_registry_add_listener(registry, &kRegListener, this);
        pump(comp, 4);
        return compositor && xdgBase && presentation;
    }

    bool createConfiguredToplevel(Compositor& comp)
    {
        surface = wl_compositor_create_surface(compositor);
        xdgSurface = xdg_wm_base_get_xdg_surface(xdgBase, surface);
        static constexpr struct xdg_surface_listener kXdgSurf = {
            .configure =
                [](void* d, xdg_surface* xs, std::uint32_t serial) {
                    xdg_surface_ack_configure(xs, serial);
                    static_cast<Phase5Client*>(d)->xdgConfigured = true;
                },
        };
        xdg_surface_add_listener(xdgSurface, &kXdgSurf, this);
        xdgToplevel = xdg_surface_get_toplevel(xdgSurface);
        static const struct xdg_toplevel_listener kTl = {
            .configure = [](void*, xdg_toplevel*, std::int32_t, std::int32_t, wl_array*) { },
            .close = [](void*, xdg_toplevel*) { },
            .configure_bounds = [](void*, xdg_toplevel*, std::int32_t, std::int32_t) { },
            .wm_capabilities = [](void*, xdg_toplevel*, wl_array*) { },
        };
        xdg_toplevel_add_listener(xdgToplevel, &kTl, this);
        wl_surface_commit(surface);
        pump(comp, 4);
        return xdgConfigured;
    }

    ~Phase5Client()
    {
        if (xdgToplevel) {
            xdg_toplevel_destroy(xdgToplevel);
        }
        if (xdgSurface) {
            xdg_surface_destroy(xdgSurface);
        }
        if (surface) {
            wl_surface_destroy(surface);
        }
#ifdef PHOSPHOR_HAVE_ALPHA_MODIFIER_V1
        if (alphaModifierMgr) {
            wp_alpha_modifier_v1_destroy(alphaModifierMgr);
        }
#endif
#ifdef PHOSPHOR_HAVE_COMMIT_TIMING_V1
        if (commitTimingMgr) {
            wp_commit_timing_manager_v1_destroy(commitTimingMgr);
        }
#endif
#ifdef PHOSPHOR_HAVE_FIFO_V1
        if (fifoMgr) {
            wp_fifo_manager_v1_destroy(fifoMgr);
        }
#endif
#ifdef PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ
        if (syncObjMgr) {
            wp_linux_drm_syncobj_manager_v1_destroy(syncObjMgr);
        }
#endif
        if (presentation) {
            wp_presentation_destroy(presentation);
        }
        if (dmabuf) {
            zwp_linux_dmabuf_v1_destroy(dmabuf);
        }
        if (output) {
            wl_output_destroy(output);
        }
        if (xdgBase) {
            xdg_wm_base_destroy(xdgBase);
        }
        if (shm) {
            wl_shm_destroy(shm);
        }
        if (compositor) {
            wl_compositor_destroy(compositor);
        }
        if (registry) {
            wl_registry_destroy(registry);
        }
        if (display) {
            wl_display_disconnect(display);
        }
    }
};

struct DmabufWlBufferHandle
{
    wl_buffer* buffer = nullptr;
    bool released = false;

    static void onBufferRelease(void* d, wl_buffer*)
    {
        static_cast<DmabufWlBufferHandle*>(d)->released = true;
    }

    static constexpr struct wl_buffer_listener kListener = {
        .release = &DmabufWlBufferHandle::onBufferRelease,
    };

    void attachListener()
    {
        if (buffer) {
            wl_buffer_add_listener(buffer, &kListener, this);
        }
    }

    ~DmabufWlBufferHandle()
    {
        if (buffer) {
            wl_buffer_destroy(buffer);
        }
    }
};

} // namespace

class TestPhase5DmabufSync : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void dmabufFeedbackImportRenderAndReleaseBarriers();
    void explicitSyncTimelineAcquireAndRelease();
    void fifoBarrierBlocksUntilPresentAndUnblocksOccluded();
    void commitTimingDelaysUntilMonotonicDeadline();
    void presentationFeedbackPresentedAndDiscarded();
    void frameTickPresentsOnVblankGridWithRefreshCounter();
    void commitTimingReleasesForThePredictedPresentTime();
    void frameCallbackWaitsForATickOfItsOutputAndKeepsTheClockAwake();
    void fifoSwapchainWithTimedCommitsPresentsEachFrame();
    void alphaModifierBlendsSurfaceAndResetsOnDestroy();
    void directScanoutReleaseReacquireAndSwapchainReadback();
    void recordedOutputComposesWithoutPlanes_data();
    void recordedOutputComposesWithoutPlanes();
    void readbackConvertsTheSwapchainFormats();
    void recordedHdrOutputKeepsItsFrames_data();
    void recordedHdrOutputKeepsItsFrames();
    void vkcubeWaylandClientRendersOnHeadlessVulkan();
};

void TestPhase5DmabufSync::dmabufFeedbackImportRenderAndReleaseBarriers()
{
    ScopedRuntimeDir rtDir;
    QVERIFY(rtDir.isValid());

    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true)) {
        QSKIP("Vulkan device unavailable for Phase 5 dma-buf test");
    }
    const auto gpuGuard = qScopeGuard([&]() {
        gpu.shutdown();
    });
    if (!gpu.canImportDmabuf()) {
        QSKIP("Vulkan device lacks external_memory_dma_buf / drm_format_modifier");
    }

    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    const auto renGuard = qScopeGuard([&]() {
        renderer.shutdown();
    });

    Compositor comp;
    std::vector<OutputSpec> specs{OutputSpec{"HEADLESS-1", 128, 128, 60000, 0, 0, 1.0}};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    renderer.attachCompositor(comp);
    const auto compGuard = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
        comp.shutdown();
    });
    const OutputId outId = comp.outputs().ids().front();
    renderer.onOutputAdded(outId, 128, 128);

    Phase5Client client;
    QVERIFY(client.connect(comp.display().socketName(), comp));
    QVERIFY(client.dmabuf != nullptr);
    QVERIFY(client.createConfiguredToplevel(comp));

    // 1. Verify zwp_linux_dmabuf_feedback_v1 delivers main_device, sealed format_table, tranche, done.
    zwp_linux_dmabuf_feedback_v1* fb = zwp_linux_dmabuf_v1_get_default_feedback(client.dmabuf);
    static constexpr struct zwp_linux_dmabuf_feedback_v1_listener kFbListener = {
        .done =
            [](void* d, zwp_linux_dmabuf_feedback_v1*) {
                static_cast<Phase5Client*>(d)->feedbackDone = true;
            },
        .format_table =
            [](void* d, zwp_linux_dmabuf_feedback_v1*, std::int32_t fd, std::uint32_t size) {
                auto* c = static_cast<Phase5Client*>(d);
                bool ok = (fd >= 0 && size >= 16 && (size % 16) == 0);
                if (ok) {
                    const int seals = ::fcntl(fd, F_GET_SEALS);
                    ok = (seals >= 0 && (seals & F_SEAL_SHRINK) != 0);
                    void* map = ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
                    if (map == MAP_FAILED) {
                        ok = false;
                    } else {
                        ::munmap(map, size);
                    }
                }
                if (fd >= 0) {
                    ::close(fd);
                }
                c->gotFormatTable = ok;
                c->formatTableCount = ok ? (size / 16) : 0;
            },
        .main_device =
            [](void* d, zwp_linux_dmabuf_feedback_v1*, wl_array* dev) {
                static_cast<Phase5Client*>(d)->gotMainDevice = (dev && dev->size == sizeof(dev_t));
            },
        .tranche_done =
            [](void* d, zwp_linux_dmabuf_feedback_v1*) {
                static_cast<Phase5Client*>(d)->gotTrancheDone = true;
            },
        .tranche_target_device = [](void*, zwp_linux_dmabuf_feedback_v1*, wl_array*) { },
        .tranche_formats =
            [](void* d, zwp_linux_dmabuf_feedback_v1*, wl_array* indices) {
                if (indices) {
                    static_cast<Phase5Client*>(d)->trancheFormatCount = indices->size / sizeof(std::uint16_t);
                }
            },
        .tranche_flags = [](void*, zwp_linux_dmabuf_feedback_v1*, std::uint32_t) { },
    };
    zwp_linux_dmabuf_feedback_v1_add_listener(fb, &kFbListener, &client);
    client.pump(comp);
    zwp_linux_dmabuf_feedback_v1_destroy(fb);

    QVERIFY(client.feedbackDone);
    QVERIFY(client.gotMainDevice);
    QVERIFY(client.gotFormatTable);
    QVERIFY(client.gotTrancheDone);
    QVERIFY(client.formatTableCount > 0);
    QCOMPARE(client.trancheFormatCount, client.formatTableCount);

    // 2. Verify params.create fails BEFORE first commit when Vulkan import rejects a non-dmabuf fd.
    ExportedTestDmabuf greenDmabuf;
    if (!createTestDmabuf(gpu, 64, 64, 0xFF20CC40u, greenDmabuf)) {
        QSKIP("Could not allocate exportable linear dma-buf on this Vulkan driver");
    }
    bool asyncCreateFailed = false;
    const int bogusMemFd = ::memfd_create("phosphor-bogus-dmabuf", MFD_CLOEXEC);
    QVERIFY(bogusMemFd >= 0);
    QCOMPARE(::ftruncate(bogusMemFd, 64 * 64 * 4), 0);
    const auto bogusFdGuard = qScopeGuard([bogusMemFd]() {
        ::close(bogusMemFd);
    });

    zwp_linux_buffer_params_v1* badParams = zwp_linux_dmabuf_v1_create_params(client.dmabuf);
    static constexpr struct zwp_linux_buffer_params_v1_listener kBadListener = {
        .created =
            [](void*, zwp_linux_buffer_params_v1*, wl_buffer* b) {
                wl_buffer_destroy(b);
            },
        .failed =
            [](void* d, zwp_linux_buffer_params_v1*) {
                *static_cast<bool*>(d) = true;
            },
    };
    zwp_linux_buffer_params_v1_add_listener(badParams, &kBadListener, &asyncCreateFailed);
    zwp_linux_buffer_params_v1_add(badParams, bogusMemFd, 0, 0, 64 * 4,
                                   static_cast<std::uint32_t>(DRM_FORMAT_MOD_LINEAR >> 32),
                                   static_cast<std::uint32_t>(DRM_FORMAT_MOD_LINEAR & 0xFFFFFFFFu));
    zwp_linux_buffer_params_v1_create(badParams, 64, 64, DRM_FORMAT_ARGB8888, 0);
    client.pump(comp);
    zwp_linux_buffer_params_v1_destroy(badParams);
    QVERIFY(asyncCreateFailed);

    // 3. Import valid green ARGB8888 dma-buf via create_immed, render, and verify pixels.
    DmabufWlBufferHandle greenBuf;
    {
        zwp_linux_buffer_params_v1* p = zwp_linux_dmabuf_v1_create_params(client.dmabuf);
        zwp_linux_buffer_params_v1_add(p, greenDmabuf.fd, 0, greenDmabuf.offset, greenDmabuf.stride,
                                       static_cast<std::uint32_t>(greenDmabuf.modifier >> 32),
                                       static_cast<std::uint32_t>(greenDmabuf.modifier & 0xFFFFFFFFu));
        greenBuf.buffer =
            zwp_linux_buffer_params_v1_create_immed(p, greenDmabuf.width, greenDmabuf.height, greenDmabuf.drmFormat, 0);
        zwp_linux_buffer_params_v1_destroy(p);
        greenBuf.attachListener();
    }
    wl_surface_attach(client.surface, greenBuf.buffer, 0, 0);
    wl_surface_damage_buffer(client.surface, 0, 0, 64, 64);
    wl_surface_commit(client.surface);
    client.pump(comp);

    QCOMPARE(renderer.dmabufPool().stats().importedCount, std::uint64_t{1});
    QVERIFY(renderer.renderFrame(comp, 16) >= 1);
    QCOMPARE(renderer.dmabufPool().stats().acquireBarriersSubmitted, std::uint64_t{1});
    QVERIFY(!greenBuf.released); // Still latched as current buffer.

    QImage img1;
    QVERIFY(renderer.captureOutput(comp, outId, img1));
    const QRgb px1 = img1.pixel(32, 32);
    QCOMPARE(qRed(px1), 0x20);
    QCOMPARE(qGreen(px1), 0xCC);
    QCOMPARE(qBlue(px1), 0x40);

    // 4. Replace with blue dma-buf -> verify release barrier + wl_buffer.release on greenBuf.
    ExportedTestDmabuf blueDmabuf;
    QVERIFY(createTestDmabuf(gpu, 64, 64, 0xFF3050E0u, blueDmabuf));
    DmabufWlBufferHandle blueBuf;
    {
        zwp_linux_buffer_params_v1* p = zwp_linux_dmabuf_v1_create_params(client.dmabuf);
        zwp_linux_buffer_params_v1_add(p, blueDmabuf.fd, 0, blueDmabuf.offset, blueDmabuf.stride,
                                       static_cast<std::uint32_t>(blueDmabuf.modifier >> 32),
                                       static_cast<std::uint32_t>(blueDmabuf.modifier & 0xFFFFFFFFu));
        blueBuf.buffer =
            zwp_linux_buffer_params_v1_create_immed(p, blueDmabuf.width, blueDmabuf.height, blueDmabuf.drmFormat, 0);
        zwp_linux_buffer_params_v1_destroy(p);
        blueBuf.attachListener();
    }
    wl_surface_attach(client.surface, blueBuf.buffer, 0, 0);
    wl_surface_damage_buffer(client.surface, 0, 0, 64, 64);
    wl_surface_commit(client.surface);
    client.pump(comp);

    QVERIFY(renderWhenReady(renderer, comp, 32));
    client.pump(comp, 5);
    QVERIFY(renderer.dmabufPool().stats().releaseBarriersSubmitted >= 1);
    for (int i = 0; i < 500 && !greenBuf.released; ++i) {
        client.pump(comp);
    }
    QVERIFY(greenBuf.released);

    QImage img2;
    QVERIFY(renderer.captureOutput(comp, outId, img2));
    const QRgb px2 = img2.pixel(32, 32);
    QCOMPARE(qRed(px2), 0x30);
    QCOMPARE(qGreen(px2), 0x50);
    QCOMPARE(qBlue(px2), 0xE0);

    // 5. Commit a third dma-buf and supersede it BEFORE rendering -> immediate CPU release.
    ExportedTestDmabuf neverSampledDmabuf;
    QVERIFY(createTestDmabuf(gpu, 64, 64, 0xFFE02020u, neverSampledDmabuf));
    DmabufWlBufferHandle neverSampledBuf;
    {
        zwp_linux_buffer_params_v1* p = zwp_linux_dmabuf_v1_create_params(client.dmabuf);
        zwp_linux_buffer_params_v1_add(p, neverSampledDmabuf.fd, 0, neverSampledDmabuf.offset,
                                       neverSampledDmabuf.stride,
                                       static_cast<std::uint32_t>(neverSampledDmabuf.modifier >> 32),
                                       static_cast<std::uint32_t>(neverSampledDmabuf.modifier & 0xFFFFFFFFu));
        neverSampledBuf.buffer = zwp_linux_buffer_params_v1_create_immed(
            p, neverSampledDmabuf.width, neverSampledDmabuf.height, neverSampledDmabuf.drmFormat, 0);
        zwp_linux_buffer_params_v1_destroy(p);
        neverSampledBuf.attachListener();
    }
    wl_surface_attach(client.surface, neverSampledBuf.buffer, 0, 0);
    wl_surface_commit(client.surface);
    client.pump(comp);
    wl_surface_attach(client.surface, blueBuf.buffer, 0, 0);
    wl_surface_commit(client.surface);
    client.pump(comp);
    QVERIFY(neverSampledBuf.released);
    QVERIFY(renderer.dmabufPool().stats().cpuImmediateReleases >= 1);

    QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
}

void TestPhase5DmabufSync::explicitSyncTimelineAcquireAndRelease()
{
#ifndef PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ
    QSKIP("wayland-protocols lacks linux-drm-syncobj-v1");
#else
    ScopedRuntimeDir rtDir;
    QVERIFY(rtDir.isValid());

    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true)) {
        QSKIP("Vulkan device unavailable");
    }
    const auto gpuGuard = qScopeGuard([&]() {
        gpu.shutdown();
    });
    if (!gpu.canImportDmabuf()) {
        QSKIP("Vulkan device lacks dma-buf import");
    }

    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    const auto renGuard = qScopeGuard([&]() {
        renderer.shutdown();
    });

    Compositor comp;
    std::vector<OutputSpec> specs{OutputSpec{"HEADLESS-1", 128, 128, 60000, 0, 0, 1.0}};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    renderer.attachCompositor(comp);
    const auto compGuard = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
        comp.shutdown();
    });

    if (comp.syncObj().drmFd() < 0) {
        QSKIP("No DRM render node available for syncobj ioctls");
    }
    const OutputId outId = comp.outputs().ids().front();
    renderer.onOutputAdded(outId, 128, 128);

    Phase5Client client;
    QVERIFY(client.connect(comp.display().socketName(), comp));
    QVERIFY(client.dmabuf != nullptr);
    QVERIFY(client.syncObjMgr != nullptr);
    QVERIFY(client.createConfiguredToplevel(comp));

    // Create a client-side DRM syncobj timeline on the same DRM render node.
    const int clientDrmFd = ::fcntl(comp.syncObj().drmFd(), F_DUPFD_CLOEXEC, 0);
    QVERIFY(clientDrmFd >= 0);
    const auto drmGuard = qScopeGuard([clientDrmFd]() {
        ::close(clientDrmFd);
    });

    std::uint32_t syncHandle = 0;
    QCOMPARE(drmSyncobjCreate(clientDrmFd, 0, &syncHandle), 0);
    const auto handleGuard = qScopeGuard([clientDrmFd, syncHandle]() {
        (void)drmSyncobjDestroy(clientDrmFd, syncHandle);
    });

    int timelineFd = -1;
    QCOMPARE(drmSyncobjHandleToFD(clientDrmFd, syncHandle, &timelineFd), 0);
    QVERIFY(timelineFd >= 0);

    wp_linux_drm_syncobj_timeline_v1* timeline =
        wp_linux_drm_syncobj_manager_v1_import_timeline(client.syncObjMgr, timelineFd);
    ::close(timelineFd);
    wp_linux_drm_syncobj_surface_v1* syncSurf =
        wp_linux_drm_syncobj_manager_v1_get_surface(client.syncObjMgr, client.surface);
    const auto syncCleanup = qScopeGuard([&]() {
        wp_linux_drm_syncobj_surface_v1_destroy(syncSurf);
        wp_linux_drm_syncobj_timeline_v1_destroy(timeline);
    });

    ExportedTestDmabuf dma1;
    ExportedTestDmabuf dma2;
    if (!createTestDmabuf(gpu, 64, 64, 0xFF10AA90u, dma1) || !createTestDmabuf(gpu, 64, 64, 0xFF9020AAu, dma2)) {
        QSKIP("Could not allocate test dma-bufs");
    }

    auto makeBuf = [&](const ExportedTestDmabuf& d, DmabufWlBufferHandle& h) {
        zwp_linux_buffer_params_v1* p = zwp_linux_dmabuf_v1_create_params(client.dmabuf);
        zwp_linux_buffer_params_v1_add(p, d.fd, 0, d.offset, d.stride, static_cast<std::uint32_t>(d.modifier >> 32),
                                       static_cast<std::uint32_t>(d.modifier & 0xFFFFFFFFu));
        h.buffer = zwp_linux_buffer_params_v1_create_immed(p, d.width, d.height, d.drmFormat, 0);
        zwp_linux_buffer_params_v1_destroy(p);
        h.attachListener();
    };

    DmabufWlBufferHandle buf1;
    DmabufWlBufferHandle buf2;
    makeBuf(dma1, buf1);
    makeBuf(dma2, buf2);

    // Commit buf1 with unsignaled acquire point = 1 and release point = 2.
    wl_surface_attach(client.surface, buf1.buffer, 0, 0);
    wl_surface_damage_buffer(client.surface, 0, 0, 64, 64);
    wp_linux_drm_syncobj_surface_v1_set_acquire_point(syncSurf, timeline, 0, 1);
    wp_linux_drm_syncobj_surface_v1_set_release_point(syncSurf, timeline, 0, 2);
    wl_surface_commit(client.surface);
    client.pump(comp);

    // Surface must NOT be mapped while acquire point 1 is unsignaled!
    const SurfaceId surfId = comp.surfaces().ids().front();
    QVERIFY(!comp.surfaces().hot(surfId)->committed.mapped);
    QCOMPARE(comp.commitQueues().pendingCount(surfId), std::size_t{1});

    // Signal acquire point 1 on the timeline -> eventfd fires -> commit applies!
    std::uint64_t pt1 = 1;
    QCOMPARE(drmSyncobjTimelineSignal(clientDrmFd, &syncHandle, &pt1, 1), 0);
    for (int i = 0; i < 20 && !comp.surfaces().hot(surfId)->committed.mapped; ++i) {
        comp.display().dispatchPending(5);
    }
    QVERIFY(comp.surfaces().hot(surfId)->committed.mapped);

    // Render frame so buf1 is sampled by the GPU.
    QVERIFY(renderer.renderFrame(comp, 16) >= 1);

    // Release point 2 must NOT be signaled yet while buf1 is still active.
    std::uint64_t pt2 = 2;
    QVERIFY(drmSyncobjTimelineWait(clientDrmFd, &syncHandle, &pt2, 1, 0, 0, nullptr) != 0);

    // Signal acquire point 3 immediately, then commit buf2 (acquire=3, release=4) to replace buf1.
    std::uint64_t pt3 = 3;
    QCOMPARE(drmSyncobjTimelineSignal(clientDrmFd, &syncHandle, &pt3, 1), 0);
    wl_surface_attach(client.surface, buf2.buffer, 0, 0);
    wl_surface_damage_buffer(client.surface, 0, 0, 64, 64);
    wp_linux_drm_syncobj_surface_v1_set_acquire_point(syncSurf, timeline, 0, 3);
    wp_linux_drm_syncobj_surface_v1_set_release_point(syncSurf, timeline, 0, 4);
    wl_surface_commit(client.surface);
    client.pump(comp);

    // Render next frame -> submits release barrier for buf1 and transfers render-done fence to pt=2!
    QVERIFY(renderWhenReady(renderer, comp, 32));
    client.pump(comp, 5);
    QCOMPARE(
        drmSyncobjTimelineWait(clientDrmFd, &syncHandle, &pt2, 1, absMonotonicTimeoutNs(1'000'000'000LL), 0, nullptr),
        0);
    for (int i = 0; i < 500 && !buf1.released; ++i) {
        client.pump(comp);
    }
    QVERIFY(buf1.released);

    // Regression: destroying wp_linux_drm_syncobj_timeline_v1 after set_acquire/release_point
    // must NOT drop the pending acquire wait or the release signal (linux-drm-syncobj-v1.xml).
    std::uint32_t ephemeralHandle = 0;
    QCOMPARE(drmSyncobjCreate(clientDrmFd, 0, &ephemeralHandle), 0);
    const auto ephHandleGuard = qScopeGuard([clientDrmFd, ephemeralHandle]() {
        (void)drmSyncobjDestroy(clientDrmFd, ephemeralHandle);
    });
    int ephFd = -1;
    QCOMPARE(drmSyncobjHandleToFD(clientDrmFd, ephemeralHandle, &ephFd), 0);
    wp_linux_drm_syncobj_timeline_v1* ephTl = wp_linux_drm_syncobj_manager_v1_import_timeline(client.syncObjMgr, ephFd);
    ::close(ephFd);

    wl_surface_attach(client.surface, buf1.buffer, 0, 0);
    wl_surface_damage_buffer(client.surface, 0, 0, 64, 64);
    wp_linux_drm_syncobj_surface_v1_set_acquire_point(syncSurf, ephTl, 0, 10);
    wp_linux_drm_syncobj_surface_v1_set_release_point(syncSurf, ephTl, 0, 11);
    wp_linux_drm_syncobj_timeline_v1_destroy(ephTl);
    wl_surface_commit(client.surface);
    client.pump(comp);
    QCOMPARE(comp.commitQueues().pendingCount(surfId), std::size_t{1});

    std::uint64_t pt10 = 10;
    QCOMPARE(drmSyncobjTimelineSignal(clientDrmFd, &ephemeralHandle, &pt10, 1), 0);
    for (int i = 0; i < 20 && comp.commitQueues().pendingCount(surfId) > 0; ++i) {
        comp.display().dispatchPending(5);
    }
    QCOMPARE(comp.commitQueues().pendingCount(surfId), std::size_t{0});
    QVERIFY(renderWhenReady(renderer, comp, 48));

    // Replace buf1 again -> release point 11 on the destroyed client timeline object must still signal!
    std::uint64_t pt5 = 5;
    QCOMPARE(drmSyncobjTimelineSignal(clientDrmFd, &syncHandle, &pt5, 1), 0);
    wl_surface_attach(client.surface, buf2.buffer, 0, 0);
    wl_surface_damage_buffer(client.surface, 0, 0, 64, 64);
    wp_linux_drm_syncobj_surface_v1_set_acquire_point(syncSurf, timeline, 0, 5);
    wp_linux_drm_syncobj_surface_v1_set_release_point(syncSurf, timeline, 0, 6);
    wl_surface_commit(client.surface);
    client.pump(comp);
    QVERIFY(renderWhenReady(renderer, comp, 64));
    client.pump(comp, 5);
    std::uint64_t pt11 = 11;
    QCOMPARE(drmSyncobjTimelineWait(clientDrmFd, &ephemeralHandle, &pt11, 1, absMonotonicTimeoutNs(1'000'000'000LL), 0,
                                    nullptr),
             0);

    QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
#endif
}

void TestPhase5DmabufSync::fifoBarrierBlocksUntilPresentAndUnblocksOccluded()
{
#ifndef PHOSPHOR_HAVE_FIFO_V1
    QSKIP("wayland-protocols lacks fifo-v1");
#else
    ScopedRuntimeDir rtDir;
    QVERIFY(rtDir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{OutputSpec{"HEADLESS-1", 320, 240, 60000, 0, 0, 1.0}};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    const auto guard = qScopeGuard([&]() {
        comp.shutdown();
    });
    const OutputId outId = comp.outputs().ids().front();

    Phase5Client client;
    QVERIFY(client.connect(comp.display().socketName(), comp));
    QVERIFY(client.fifoMgr != nullptr);
    QVERIFY(client.createConfiguredToplevel(comp));

    wp_fifo_v1* fifo = wp_fifo_manager_v1_get_fifo(client.fifoMgr, client.surface);
    const auto fifoGuard = qScopeGuard([fifo]() {
        wp_fifo_v1_destroy(fifo);
    });

    TestShmBuffer b1;
    TestShmBuffer b2;
    TestShmBuffer b3;
    QVERIFY(b1.create(client.shm, 64, 64, 0xFFFF0000u));
    QVERIFY(b2.create(client.shm, 80, 64, 0xFF00FF00u));
    QVERIFY(b3.create(client.shm, 96, 64, 0xFF0000FFu));

    // Commit 1: map with set_barrier -> applies immediately and arms barrier.
    wl_surface_attach(client.surface, b1.buffer, 0, 0);
    wp_fifo_v1_set_barrier(fifo);
    wl_surface_commit(client.surface);
    client.pump(comp);
    comp.runVisibilityAndDamage();

    const SurfaceId sid = comp.surfaces().ids().front();
    QCOMPARE(comp.surfaces().hot(sid)->committed.surfaceWidth, 64);
    QVERIFY(comp.surfaces().hot(sid)->committed.fifoBarrierActive);

    // Commit 2: wait_barrier + set_barrier (width 80) -> stays queued behind barrier!
    wl_surface_attach(client.surface, b2.buffer, 0, 0);
    wp_fifo_v1_wait_barrier(fifo);
    wp_fifo_v1_set_barrier(fifo);
    wl_surface_commit(client.surface);
    // Commit 3: wait_barrier (width 96) -> also queued behind commit 2!
    wl_surface_attach(client.surface, b3.buffer, 0, 0);
    wp_fifo_v1_wait_barrier(fifo);
    wl_surface_commit(client.surface);
    client.pump(comp);

    QCOMPARE(comp.surfaces().hot(sid)->committed.surfaceWidth, 64);
    QCOMPARE(comp.commitQueues().pendingCount(sid), std::size_t{2});

    // First output presentation unlocks commit 2 (width 80) and stops at commit 2's set_barrier!
    comp.commitOutputFrame(outId, 1, 16'000'000ULL);
    QCOMPARE(comp.surfaces().hot(sid)->committed.surfaceWidth, 80);
    QCOMPARE(comp.commitQueues().pendingCount(sid), std::size_t{1});
    QVERIFY(comp.surfaces().hot(sid)->committed.fifoBarrierActive);

    // Second output presentation unlocks commit 3 (width 96)!
    comp.commitOutputFrame(outId, 2, 32'000'000ULL);
    QCOMPARE(comp.surfaces().hot(sid)->committed.surfaceWidth, 96);
    QCOMPARE(comp.commitQueues().pendingCount(sid), std::size_t{0});
    QVERIFY(!comp.surfaces().hot(sid)->committed.fifoBarrierActive);

    // Occluded surface with active barrier still makes progress on finishFrame().
    comp.surfaces().hot(sid)->committed.visible = false;
    wl_surface_attach(client.surface, b1.buffer, 0, 0);
    wp_fifo_v1_set_barrier(fifo);
    wl_surface_commit(client.surface);
    wl_surface_attach(client.surface, b2.buffer, 0, 0);
    wp_fifo_v1_wait_barrier(fifo);
    wl_surface_commit(client.surface);
    client.pump(comp);
    QCOMPARE(comp.surfaces().hot(sid)->committed.surfaceWidth, 64);
    comp.finishFrame(48);
    QCOMPARE(comp.surfaces().hot(sid)->committed.surfaceWidth, 80);

    // Regression: pipelined set_barrier behind a commit timer must still gate a subsequent wait_barrier.
#ifdef PHOSPHOR_HAVE_COMMIT_TIMING_V1
    if (client.commitTimingMgr) {
        comp.surfaces().hot(sid)->committed.visible = true;
        const std::uint64_t baseNs = 20'000'000'000ULL;
        comp.setClockOverrideNs(baseNs);
        wp_commit_timer_v1* timer = wp_commit_timing_manager_v1_get_timer(client.commitTimingMgr, client.surface);
        const auto timerGuard = qScopeGuard([timer]() {
            wp_commit_timer_v1_destroy(timer);
        });
        const std::uint64_t tFuture = baseNs + 40'000'000ULL;
        wl_surface_attach(client.surface, b1.buffer, 0, 0);
        wp_commit_timer_v1_set_timestamp(timer, static_cast<std::uint32_t>((tFuture / 1'000'000'000ULL) >> 32),
                                         static_cast<std::uint32_t>((tFuture / 1'000'000'000ULL) & 0xFFFFFFFFu),
                                         static_cast<std::uint32_t>(tFuture % 1'000'000'000ULL));
        wp_fifo_v1_set_barrier(fifo);
        wl_surface_commit(client.surface);
        wl_surface_attach(client.surface, b3.buffer, 0, 0);
        wp_fifo_v1_wait_barrier(fifo);
        wl_surface_commit(client.surface);
        client.pump(comp);
        QCOMPARE(comp.surfaces().hot(sid)->committed.surfaceWidth, 80);
        // Once timer expires, Commit 1 (width 64) applies and arms barrier; Commit 2 (width 96) stays gated!
        comp.setClockOverrideNs(tFuture);
        comp.applyCommits();
        QCOMPARE(comp.surfaces().hot(sid)->committed.surfaceWidth, 64);
        QCOMPARE(comp.commitQueues().pendingCount(sid), std::size_t{1});
        // Next output presentation unlocks Commit 2 (width 96).
        comp.commitOutputFrame(outId, 3, tFuture + 16'000'000ULL);
        QCOMPARE(comp.surfaces().hot(sid)->committed.surfaceWidth, 96);

        // Regression: follower wait_barrier after a multi-locked wait_barrier (without set_barrier)
        // must unlock cleanly once the multi-locked commit's timer expires.
        const std::uint64_t tFuture2 = tFuture + 60'000'000ULL;
        wl_surface_attach(client.surface, b1.buffer, 0, 0);
        wp_fifo_v1_set_barrier(fifo);
        wl_surface_commit(client.surface);
        // Commit B: wait_barrier + future timer (no set_barrier).
        wl_surface_attach(client.surface, b2.buffer, 0, 0);
        wp_commit_timer_v1_set_timestamp(timer, static_cast<std::uint32_t>((tFuture2 / 1'000'000'000ULL) >> 32),
                                         static_cast<std::uint32_t>((tFuture2 / 1'000'000'000ULL) & 0xFFFFFFFFu),
                                         static_cast<std::uint32_t>(tFuture2 % 1'000'000'000ULL));
        wp_fifo_v1_wait_barrier(fifo);
        wl_surface_commit(client.surface);
        // Commit C: follower wait_barrier behind Commit B.
        wl_surface_attach(client.surface, b3.buffer, 0, 0);
        wp_fifo_v1_wait_barrier(fifo);
        wl_surface_commit(client.surface);
        client.pump(comp);
        QCOMPARE(comp.surfaces().hot(sid)->committed.surfaceWidth, 64);
        // Refresh clears barrier and removes Commit B's FIFO lock, but Commit B is still timed.
        comp.commitOutputFrame(outId, 4, tFuture + 32'000'000ULL);
        QCOMPARE(comp.surfaces().hot(sid)->committed.surfaceWidth, 64);
        QCOMPARE(comp.commitQueues().pendingCount(sid), std::size_t{2});
        // Once Commit B's timer expires, Commit B applies without set_barrier and unlocks Commit C!
        comp.setClockOverrideNs(tFuture2);
        comp.applyCommits();
        QCOMPARE(comp.surfaces().hot(sid)->committed.surfaceWidth, 96);
        QCOMPARE(comp.commitQueues().pendingCount(sid), std::size_t{0});
    }
#endif
#endif
}

void TestPhase5DmabufSync::commitTimingDelaysUntilMonotonicDeadline()
{
#ifndef PHOSPHOR_HAVE_COMMIT_TIMING_V1
    QSKIP("wayland-protocols lacks commit-timing-v1");
#else
    ScopedRuntimeDir rtDir;
    QVERIFY(rtDir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{OutputSpec{"HEADLESS-1", 320, 240, 60000, 0, 0, 1.0}};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    const auto guard = qScopeGuard([&]() {
        comp.shutdown();
    });

    const std::uint64_t t0 = 10'000'000'000ULL;
    comp.setClockOverrideNs(t0);

    Phase5Client client;
    QVERIFY(client.connect(comp.display().socketName(), comp));
    QVERIFY(client.commitTimingMgr != nullptr);
    QVERIFY(client.createConfiguredToplevel(comp));

    wp_commit_timer_v1* timer = wp_commit_timing_manager_v1_get_timer(client.commitTimingMgr, client.surface);
    const auto timerGuard = qScopeGuard([timer]() {
        wp_commit_timer_v1_destroy(timer);
    });

    TestShmBuffer b1;
    TestShmBuffer b2;
    QVERIFY(b1.create(client.shm, 64, 64, 0xFFFF0000u));
    QVERIFY(b2.create(client.shm, 100, 64, 0xFF00FF00u));

    wl_surface_attach(client.surface, b1.buffer, 0, 0);
    wl_surface_commit(client.surface);
    client.pump(comp);

    const SurfaceId sid = comp.surfaces().ids().front();
    QCOMPARE(comp.surfaces().hot(sid)->committed.surfaceWidth, 64);

    // Schedule commit 2 for t0 + 50ms.
    const std::uint64_t targetNs = t0 + 50'000'000ULL;
    const std::uint64_t sec = targetNs / 1'000'000'000ULL;
    const std::uint32_t nsec = static_cast<std::uint32_t>(targetNs % 1'000'000'000ULL);
    wl_surface_attach(client.surface, b2.buffer, 0, 0);
    wp_commit_timer_v1_set_timestamp(timer, static_cast<std::uint32_t>(sec >> 32),
                                     static_cast<std::uint32_t>(sec & 0xFFFFFFFFu), nsec);
    wl_surface_commit(client.surface);
    client.pump(comp);

    // Still before deadline at t0 + 20ms.
    comp.setClockOverrideNs(t0 + 20'000'000ULL);
    comp.applyCommits();
    QCOMPARE(comp.surfaces().hot(sid)->committed.surfaceWidth, 64);
    QCOMPARE(comp.commitTiming().pendingTimerCount(), std::size_t{1});

    // At deadline t0 + 50ms -> commit applies!
    comp.setClockOverrideNs(targetNs);
    comp.applyCommits();
    QCOMPARE(comp.surfaces().hot(sid)->committed.surfaceWidth, 100);
    QCOMPARE(comp.commitTiming().pendingTimerCount(), std::size_t{0});
#endif
}

void TestPhase5DmabufSync::presentationFeedbackPresentedAndDiscarded()
{
    ScopedRuntimeDir rtDir;
    QVERIFY(rtDir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{OutputSpec{"HEADLESS-1", 320, 240, 60000, 0, 0, 1.0}};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    const auto guard = qScopeGuard([&]() {
        comp.shutdown();
    });
    const OutputId outId = comp.outputs().ids().front();

    Phase5Client client;
    QVERIFY(client.connect(comp.display().socketName(), comp));
    QCOMPARE(client.presentationClockId, static_cast<std::uint32_t>(CLOCK_MONOTONIC));
    QVERIFY(client.createConfiguredToplevel(comp));

    TestShmBuffer b1;
    TestShmBuffer b2;
    QVERIFY(b1.create(client.shm, 64, 64, 0xFFFF0000u));
    QVERIFY(b2.create(client.shm, 64, 64, 0xFF00FF00u));

    struct FeedbackResult
    {
        bool gotSyncOutput = false;
        bool presented = false;
        bool discarded = false;
        std::uint64_t timeNs = 0;
        std::uint32_t refreshNs = 0;
        std::uint64_t seq = 0;
        std::uint32_t flags = 0;
    };
    static constexpr struct wp_presentation_feedback_listener kFb = {
        .sync_output =
            [](void* d, struct wp_presentation_feedback*, wl_output* o) {
                static_cast<FeedbackResult*>(d)->gotSyncOutput = (o != nullptr);
            },
        .presented =
            [](void* d, struct wp_presentation_feedback*, std::uint32_t tvSecHi, std::uint32_t tvSecLo,
               std::uint32_t tvNsec, std::uint32_t refresh, std::uint32_t seqHi, std::uint32_t seqLo,
               std::uint32_t flags) {
                auto* r = static_cast<FeedbackResult*>(d);
                r->presented = true;
                r->timeNs = (((static_cast<std::uint64_t>(tvSecHi) << 32) | tvSecLo) * 1'000'000'000ULL) + tvNsec;
                r->refreshNs = refresh;
                r->seq = (static_cast<std::uint64_t>(seqHi) << 32) | seqLo;
                r->flags = flags;
            },
        .discarded =
            [](void* d, struct wp_presentation_feedback*) {
                static_cast<FeedbackResult*>(d)->discarded = true;
            },
    };

    FeedbackResult r1;
    struct wp_presentation_feedback* fb1 = wp_presentation_feedback(client.presentation, client.surface);
    const auto fb1Guard = qScopeGuard([fb1]() {
        wp_presentation_feedback_destroy(fb1);
    });
    wp_presentation_feedback_add_listener(fb1, &kFb, &r1);
    wl_surface_attach(client.surface, b1.buffer, 0, 0);
    wl_surface_commit(client.surface);
    client.pump(comp);

    // Supersede commit 1 before presentation -> fb1 must receive discarded.
    FeedbackResult r2;
    struct wp_presentation_feedback* fb2 = wp_presentation_feedback(client.presentation, client.surface);
    const auto fb2Guard = qScopeGuard([fb2]() {
        wp_presentation_feedback_destroy(fb2);
    });
    wp_presentation_feedback_add_listener(fb2, &kFb, &r2);
    wl_surface_attach(client.surface, b2.buffer, 0, 0);
    wl_surface_commit(client.surface);
    client.pump(comp);
    comp.runVisibilityAndDamage();

    QVERIFY(r1.discarded);
    QVERIFY(!r1.presented);
    QVERIFY(!r2.discarded);
    QVERIFY(!r2.presented);

    const std::uint64_t presentNs = 5'123'456'789ULL;
    comp.commitOutputFrame(outId, 1, presentNs);
    client.pump(comp);

    QVERIFY(r2.gotSyncOutput);
    QVERIFY(r2.presented);
    QCOMPARE(r2.timeNs, presentNs);
    QVERIFY(r2.refreshNs >= 16'000'000u && r2.refreshNs <= 17'000'000u);
    QCOMPARE(r2.seq, std::uint64_t{1});
    QVERIFY((r2.flags & WP_PRESENTATION_FEEDBACK_KIND_VSYNC) != 0);
}

namespace {

struct PacingFeedback
{
    bool presented = false;
    std::uint64_t timeNs = 0;
    std::uint32_t refreshNs = 0;
    std::uint64_t seq = 0;
};

constexpr struct wp_presentation_feedback_listener kPacingFeedbackListener = {
    .sync_output = [](void*, struct wp_presentation_feedback*, wl_output*) { },
    .presented =
        [](void* d, struct wp_presentation_feedback* fb, std::uint32_t tvSecHi, std::uint32_t tvSecLo,
           std::uint32_t tvNsec, std::uint32_t refresh, std::uint32_t seqHi, std::uint32_t seqLo, std::uint32_t) {
            auto* r = static_cast<PacingFeedback*>(d);
            r->presented = true;
            r->timeNs = (((static_cast<std::uint64_t>(tvSecHi) << 32) | tvSecLo) * 1'000'000'000ULL) + tvNsec;
            r->refreshNs = refresh;
            r->seq = (static_cast<std::uint64_t>(seqHi) << 32) | seqLo;
            wp_presentation_feedback_destroy(fb);
        },
    .discarded =
        [](void*, struct wp_presentation_feedback* fb) {
            wp_presentation_feedback_destroy(fb);
        },
};

} // namespace

void TestPhase5DmabufSync::frameTickPresentsOnVblankGridWithRefreshCounter()
{
    ScopedRuntimeDir rtDir;
    QVERIFY(rtDir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{OutputSpec{"HEADLESS-1", 320, 240, 60000, 0, 0, 1.0}};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    const auto guard = qScopeGuard([&]() {
        comp.shutdown();
    });
    const OutputId outId = comp.outputs().ids().front();
    const std::uint64_t period = comp.outputScheduler(outId)->refreshPeriodNs;
    QCOMPARE(period, std::uint64_t{16'666'666});
    QCOMPARE(comp.outputScheduler(outId)->pacing, FramePacing::VirtualVblank);

    // The frame clock arms at the next vblank of the grid, whatever the current time is.
    const std::uint64_t base = 600'000 * period;
    comp.setClockOverrideNs(base + 5'000'000ULL);
    QCOMPARE(comp.nextFrameTickNs(comp.currentMonotonicNs()), base + period);
    QCOMPARE(comp.nextFrameTickNs(base + period), base + 2 * period);

    Phase5Client client;
    QVERIFY(client.connect(comp.display().socketName(), comp));
    QVERIFY(client.createConfiguredToplevel(comp));
    TestShmBuffer buffers[2];
    QVERIFY(buffers[0].create(client.shm, 64, 64, 0xFFFF0000u));
    QVERIFY(buffers[1].create(client.shm, 64, 64, 0xFF00FF00u));

    // One frame of the client at each of these vblanks. Each tick wakes a little late.
    const std::uint64_t vblanks[] = {1, 2, 4, 7, 8};
    const std::uint64_t lateness[] = {150'000, 900'000, 20'000, 2'400'000, 600'000};
    PacingFeedback results[5];
    for (int i = 0; i < 5; ++i) {
        struct wp_presentation_feedback* fb = wp_presentation_feedback(client.presentation, client.surface);
        wp_presentation_feedback_add_listener(fb, &kPacingFeedbackListener, &results[i]);
        wl_surface_attach(client.surface, buffers[i % 2].buffer, 0, 0);
        wl_surface_damage_buffer(client.surface, 0, 0, 64, 64);
        wl_surface_commit(client.surface);
        client.pump(comp);

        const std::uint64_t vblank = base + vblanks[i] * period;
        const std::uint64_t now = vblank + lateness[i];
        comp.setClockOverrideNs(now);
        comp.beginFrameTick(now);
        QVERIFY(comp.isOutputDueThisTick(outId));
        comp.applyCommits();
        comp.runVisibilityAndDamage();
        comp.commitOutputFrame(outId, 1, comp.framePresentTimeNs(outId, now));
        QVERIFY2(!comp.isOutputDueThisTick(outId), "one vblank must show one frame only");
        comp.finishFrame(static_cast<std::uint32_t>(now / 1'000'000ULL));
        comp.endFrameTick();
        client.pump(comp);

        QVERIFY(results[i].presented);
        QVERIFY2(results[i].timeNs == vblank, "the present time is not the vblank of the tick");
        QCOMPARE(results[i].refreshNs, static_cast<std::uint32_t>(period));
    }
    // The sequence counts refreshes: it advances by the number of vblanks between two frames.
    for (int i = 1; i < 5; ++i) {
        QCOMPARE(results[i].seq - results[i - 1].seq, vblanks[i] - vblanks[i - 1]);
        QCOMPARE(results[i].timeNs - results[i - 1].timeNs, (vblanks[i] - vblanks[i - 1]) * period);
    }
}

void TestPhase5DmabufSync::fifoSwapchainWithTimedCommitsPresentsEachFrame()
{
#if !defined(PHOSPHOR_HAVE_COMMIT_TIMING_V1) || !defined(PHOSPHOR_HAVE_FIFO_V1)
    QSKIP("wayland-protocols lacks commit-timing-v1 or fifo-v1");
#else
    ScopedRuntimeDir rtDir;
    QVERIFY(rtDir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{OutputSpec{"HEADLESS-1", 320, 240, 60000, 0, 0, 1.0}};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    const auto guard = qScopeGuard([&]() {
        comp.shutdown();
    });
    const OutputId outId = comp.outputs().ids().front();
    const std::uint64_t period = comp.outputScheduler(outId)->refreshPeriodNs;
    const std::uint64_t base = 600'000 * period;
    comp.setClockOverrideNs(base + 1'000'000ULL);

    Phase5Client client;
    QVERIFY(client.connect(comp.display().socketName(), comp));
    QVERIFY(client.commitTimingMgr != nullptr && client.fifoMgr != nullptr);
    QVERIFY(client.createConfiguredToplevel(comp));
    wp_commit_timer_v1* const timer = wp_commit_timing_manager_v1_get_timer(client.commitTimingMgr, client.surface);
    wp_fifo_v1* const fifo = wp_fifo_manager_v1_get_fifo(client.fifoMgr, client.surface);
    const auto protoGuard = qScopeGuard([&]() {
        wp_fifo_v1_destroy(fifo);
        wp_commit_timer_v1_destroy(timer);
    });
    TestShmBuffer bufs[3];
    for (TestShmBuffer& b : bufs) {
        QVERIFY(b.create(client.shm, 64, 64, 0xFF336699u));
    }

    struct Frame
    {
        bool presented = false;
        bool discarded = false;
        std::uint64_t timeNs = 0;
        std::uint64_t targetNs = 0;
    };
    static constexpr struct wp_presentation_feedback_listener kListener = {
        .sync_output = [](void*, struct wp_presentation_feedback*, wl_output*) { },
        .presented =
            [](void* d, struct wp_presentation_feedback* fb, std::uint32_t tvSecHi, std::uint32_t tvSecLo,
               std::uint32_t tvNsec, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t) {
                auto* f = static_cast<Frame*>(d);
                f->presented = true;
                f->timeNs = (((static_cast<std::uint64_t>(tvSecHi) << 32) | tvSecLo) * 1'000'000'000ULL) + tvNsec;
                wp_presentation_feedback_destroy(fb);
            },
        .discarded =
            [](void* d, struct wp_presentation_feedback* fb) {
                static_cast<Frame*>(d)->discarded = true;
                wp_presentation_feedback_destroy(fb);
            },
    };
    // What a Mesa FIFO swapchain sends for one image: the content commit with a barrier and a target
    // time, then an empty commit that waits for the barrier.
    constexpr int kFrames = 24;
    Frame frames[kFrames];
    const auto present = [&](int index, std::uint64_t targetNs) {
        frames[index].targetNs = targetNs;
        const std::uint64_t sec = targetNs / 1'000'000'000ULL;
        wl_surface_attach(client.surface, bufs[index % 3].buffer, 0, 0);
        wl_surface_damage_buffer(client.surface, 0, 0, 64, 64);
        if (targetNs != 0) {
            wp_commit_timer_v1_set_timestamp(timer, static_cast<std::uint32_t>(sec >> 32),
                                             static_cast<std::uint32_t>(sec & 0xFFFFFFFFu),
                                             static_cast<std::uint32_t>(targetNs % 1'000'000'000ULL));
        }
        wp_presentation_feedback_add_listener(wp_presentation_feedback(client.presentation, client.surface), &kListener,
                                              &frames[index]);
        wp_fifo_v1_set_barrier(fifo);
        wp_fifo_v1_wait_barrier(fifo);
        wl_surface_commit(client.surface);
        wp_fifo_v1_wait_barrier(fifo);
        wl_surface_commit(client.surface);
        client.pump(comp);
    };
    const auto tick = [&](std::uint64_t vblank) {
        const std::uint64_t nowNs = vblank + 200'000ULL;
        comp.setClockOverrideNs(nowNs);
        comp.beginFrameTick(nowNs);
        comp.applyCommits();
        comp.runVisibilityAndDamage();
        comp.commitOutputFrame(outId, 1, comp.framePresentTimeNs(outId, nowNs));
        comp.finishFrame(static_cast<std::uint32_t>(nowNs / 1'000'000ULL));
        comp.endFrameTick();
        client.pump(comp);
    };

    // The client keeps two images in flight. Each image targets the second vblank after its commit,
    // less 0.5 ms, as the swapchain does for a client that draws one image for each refresh.
    present(0, 0);
    for (int k = 1; k < kFrames; ++k) {
        present(k, base + static_cast<std::uint64_t>(k + 1) * period - 500'000ULL);
        tick(base + static_cast<std::uint64_t>(k) * period);
    }
    tick(base + static_cast<std::uint64_t>(kFrames) * period);
    tick(base + static_cast<std::uint64_t>(kFrames + 1) * period);

    // FIFO: no image is dropped, and each one shows at the first vblank at or after its target.
    for (int k = 1; k < kFrames; ++k) {
        QVERIFY2(!frames[k].discarded, qPrintable(QStringLiteral("image %1 was dropped").arg(k)));
        QVERIFY2(frames[k].presented, qPrintable(QStringLiteral("image %1 was not presented").arg(k)));
        QVERIFY(frames[k].timeNs >= frames[k].targetNs);
        QCOMPARE(frames[k].timeNs, base + static_cast<std::uint64_t>(k + 1) * period);
    }
#endif
}

void TestPhase5DmabufSync::frameCallbackWaitsForATickOfItsOutputAndKeepsTheClockAwake()
{
    ScopedRuntimeDir rtDir;
    QVERIFY(rtDir.isValid());

    // A 60 Hz output and a 30 Hz output. The frame clock ticks for each of them.
    Compositor comp;
    std::vector<OutputSpec> specs{OutputSpec{"HEADLESS-1", 320, 240, 60000, 0, 0, 1.0},
                                  OutputSpec{"HEADLESS-2", 320, 240, 30000, 320, 0, 1.0}};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    const auto guard = qScopeGuard([&]() {
        comp.shutdown();
    });
    RenderCompatibilityConfig render = comp.renderCompatibilityConfig();
    render.vfrIdle = true;
    comp.setRenderCompatibilityConfig(render);
    OutputId fastOut;
    OutputId slowOut;
    comp.outputs().forEach([&](OutputId id, const OutputHot& oh, const OutputCold&) {
        (oh.refreshMilliHz == 30000 ? slowOut : fastOut) = id;
    });
    QVERIFY(fastOut.isValid() && slowOut.isValid());
    const std::uint64_t slowPeriod = comp.outputScheduler(slowOut)->refreshPeriodNs;
    const std::uint64_t base = 300'000 * slowPeriod;
    comp.setClockOverrideNs(base + 1'000'000ULL);

    Phase5Client client;
    QVERIFY(client.connect(comp.display().socketName(), comp));
    QVERIFY(client.createConfiguredToplevel(comp));
    TestShmBuffer buf;
    QVERIFY(buf.create(client.shm, 64, 64, 0xFFFF0000u));
    wl_surface_attach(client.surface, buf.buffer, 0, 0);
    wl_surface_commit(client.surface);
    client.pump(comp);
    const ViewId vid = comp.views().ids().front();
    QVERIFY(comp.setViewGeometry(vid, RectI{400, 40, 64, 64})); // on the 30 Hz output
    const SurfaceId sid = comp.surfaces().ids().front();

    int callbacksDone = 0;
    static constexpr wl_callback_listener kFrameListener{
        [](void* data, wl_callback* cb, std::uint32_t) {
            ++*static_cast<int*>(data);
            wl_callback_destroy(cb);
        },
    };
    const auto tick = [&](std::uint64_t nowNs) {
        comp.setClockOverrideNs(nowNs);
        comp.beginFrameTick(nowNs);
        comp.applyCommits();
        comp.runVisibilityAndDamage();
        for (const OutputId oid : {fastOut, slowOut}) {
            if (comp.isOutputDueThisTick(oid)) {
                comp.commitOutputFrame(oid, 1, comp.framePresentTimeNs(oid, nowNs));
            }
        }
        comp.finishFrame(static_cast<std::uint32_t>(nowNs / 1'000'000ULL));
        const bool mayStepDown = comp.frameClockMayStepDown(0);
        comp.endFrameTick();
        client.pump(comp);
        return mayStepDown;
    };
    // Settle: one tick that serves both outputs.
    (void)tick(base + 2 * slowPeriod + 100'000ULL);
    QCOMPARE(comp.surfaces().hot(sid)->committed.primaryOutput, slowOut);

    // The client asks for a frame callback, with no new content.
    wl_callback_add_listener(wl_surface_frame(client.surface), &kFrameListener, &callbacksDone);
    wl_surface_commit(client.surface);
    client.pump(comp);

    // A tick of the 60 Hz output only: the callback waits, and the clock must not step down.
    const std::uint64_t fastOnly = comp.outputScheduler(fastOut)->vblankAfter(base + 2 * slowPeriod + 100'000ULL);
    QVERIFY(fastOnly < comp.outputScheduler(slowOut)->vblankAfter(base + 2 * slowPeriod + 100'000ULL));
    const bool steppedDownEarly = tick(fastOnly + 100'000ULL);
    QCOMPARE(callbacksDone, 0);
    QVERIFY2(!steppedDownEarly, "the frame clock stepped down while a frame callback waited for its output");

    // The tick of the 30 Hz output delivers it. Then the clock may step down.
    const bool mayStepDown = tick(base + 3 * slowPeriod + 100'000ULL);
    QCOMPARE(callbacksDone, 1);
    QVERIFY(mayStepDown);

    // A page flip of the output delivers a waiting callback too (the per-output flush of KMS).
    // The clock may step down after the next tick, also when no callback is pending then.
    wl_callback_add_listener(wl_surface_frame(client.surface), &kFrameListener, &callbacksDone);
    wl_surface_commit(client.surface);
    client.pump(comp);
    const std::uint64_t after = base + 3 * slowPeriod + 100'000ULL;
    const std::uint64_t fastOnly2 = comp.outputScheduler(fastOut)->vblankAfter(after);
    QVERIFY(fastOnly2 < comp.outputScheduler(slowOut)->vblankAfter(after));
    QVERIFY(!tick(fastOnly2 + 100'000ULL));
    QCOMPARE(callbacksDone, 1);
    comp.onBackendPageFlipped(slowOut, fastOnly2 + 2'000'000ULL, 1, 0, /*primaryPlaneFlipped=*/true);
    client.pump(comp);
    QCOMPARE(callbacksDone, 2);
    const std::uint64_t fastOnly3 = comp.outputScheduler(fastOut)->vblankAfter(fastOnly2 + 2'000'000ULL);
    if (fastOnly3 < comp.outputScheduler(slowOut)->vblankAfter(fastOnly2 + 2'000'000ULL)) {
        QVERIFY2(tick(fastOnly3 + 100'000ULL), "the frame clock stayed awake with no frame callback pending");
    }
}

void TestPhase5DmabufSync::commitTimingReleasesForThePredictedPresentTime()
{
#ifndef PHOSPHOR_HAVE_COMMIT_TIMING_V1
    QSKIP("wayland-protocols lacks commit-timing-v1");
#else
    ScopedRuntimeDir rtDir;
    QVERIFY(rtDir.isValid());

    Compositor comp;
    std::vector<OutputSpec> specs{OutputSpec{"HEADLESS-1", 320, 240, 60000, 0, 0, 1.0}};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    const auto guard = qScopeGuard([&]() {
        comp.shutdown();
    });
    const OutputId outId = comp.outputs().ids().front();
    OutputFrameScheduler* const sched = comp.outputScheduler(outId);
    QVERIFY(sched != nullptr);
    const std::uint64_t period = sched->refreshPeriodNs;
    const std::uint64_t base = 600'000 * period;
    comp.setClockOverrideNs(base + 1'000'000ULL);

    Phase5Client client;
    QVERIFY(client.connect(comp.display().socketName(), comp));
    QVERIFY(client.commitTimingMgr != nullptr);
    QVERIFY(client.createConfiguredToplevel(comp));
    wp_commit_timer_v1* timer = wp_commit_timing_manager_v1_get_timer(client.commitTimingMgr, client.surface);
    const auto timerGuard = qScopeGuard([timer]() {
        wp_commit_timer_v1_destroy(timer);
    });

    TestShmBuffer bufs[5];
    const std::int32_t widths[5] = {64, 72, 80, 88, 96};
    for (int i = 0; i < 5; ++i) {
        QVERIFY(bufs[i].create(client.shm, widths[i], 64, 0xFF000000u | static_cast<std::uint32_t>(i * 40)));
    }
    const auto commitAt = [&](int index, std::uint64_t targetNs) {
        const std::uint64_t sec = targetNs / 1'000'000'000ULL;
        wl_surface_attach(client.surface, bufs[index].buffer, 0, 0);
        wp_commit_timer_v1_set_timestamp(timer, static_cast<std::uint32_t>(sec >> 32),
                                         static_cast<std::uint32_t>(sec & 0xFFFFFFFFu),
                                         static_cast<std::uint32_t>(targetNs % 1'000'000'000ULL));
        wl_surface_commit(client.surface);
        client.pump(comp);
    };
    const SurfaceId sid = [&]() {
        wl_surface_attach(client.surface, bufs[0].buffer, 0, 0);
        wl_surface_commit(client.surface);
        client.pump(comp);
        return comp.surfaces().ids().front();
    }();
    const auto width = [&]() {
        return comp.surfaces().hot(sid)->committed.surfaceWidth;
    };
    // One frame tick. Returns the width of the surface in the frame that the tick presents.
    const auto tick = [&](std::uint64_t nowNs) {
        comp.setClockOverrideNs(nowNs);
        comp.beginFrameTick(nowNs);
        comp.applyCommits();
        comp.runVisibilityAndDamage();
        const std::int32_t presentedWidth = width();
        comp.commitOutputFrame(outId, 1, comp.framePresentTimeNs(outId, nowNs));
        comp.finishFrame(static_cast<std::uint32_t>(nowNs / 1'000'000ULL));
        comp.endFrameTick();
        client.pump(comp);
        return presentedWidth;
    };
    QCOMPARE(tick(base + period), 64);

    // 1. Virtual vblank. A FIFO Vulkan swapchain targets the vblank after the last present, less
    //    0.5 ms. The tick of that vblank applies the commit, and it presents the commit at the vblank.
    commitAt(1, base + 2 * period - 500'000ULL);
    QCOMPARE(width(), 64);
    QCOMPARE(comp.commitTiming().pendingTimerCount(), std::size_t{1});
    QCOMPARE(tick(base + 2 * period + 300'000ULL), 72);
    QCOMPARE(sched->lastFrameTimeNs, base + 2 * period);

    // 2. Not before the target: a tick that wakes late does not take a commit whose target is after
    //    the vblank of the tick. The next tick takes it.
    commitAt(2, base + 3 * period + 200'000ULL);
    QVERIFY2(tick(base + 3 * period + 900'000ULL) == 72,
             "the frame of a vblank took a commit whose target is after that vblank");
    QCOMPARE(tick(base + 4 * period + 100'000ULL), 80);
    QCOMPARE(comp.commitTiming().pendingTimerCount(), std::size_t{0});

    // 3. KMS pacing: a frame that starts now presents at the next vblank. A commit whose target is
    //    at or before that vblank is ready at once. A wait for the target time itself loses one frame.
    sched->pacing = FramePacing::PageFlip;
    const std::uint64_t flip = base + 10 * period + 123'456ULL;
    sched->onVblank(flip);
    comp.setClockOverrideNs(flip + 2'000'000ULL);
    QCOMPARE(comp.predictedPresentNs(sid, flip + 2'000'000ULL), flip + period);
    commitAt(3, flip + period - 500'000ULL);
    QVERIFY2(width() == 88, "a commit for the next vblank waited for its target time");
    QCOMPARE(comp.commitTiming().pendingTimerCount(), std::size_t{0});

    // A target after the next vblank waits, until a frame can present at or after it.
    commitAt(4, flip + period + 500'000ULL);
    QCOMPARE(width(), 88);
    QCOMPARE(comp.commitTiming().pendingTimerCount(), std::size_t{1});
    comp.setClockOverrideNs(flip + period / 2);
    comp.applyCommits();
    QCOMPARE(width(), 88);
    comp.setClockOverrideNs(flip + period + 1'000'000ULL);
    comp.applyCommits();
    QCOMPARE(width(), 96);
#endif
}

void TestPhase5DmabufSync::alphaModifierBlendsSurfaceAndResetsOnDestroy()
{
#ifndef PHOSPHOR_HAVE_ALPHA_MODIFIER_V1
    QSKIP("wayland-protocols lacks alpha-modifier-v1");
#else
    ScopedRuntimeDir rtDir;
    QVERIFY(rtDir.isValid());

    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true)) {
        QSKIP("Vulkan device unavailable");
    }
    const auto gpuGuard = qScopeGuard([&]() {
        gpu.shutdown();
    });

    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    const auto renGuard = qScopeGuard([&]() {
        renderer.shutdown();
    });

    Compositor comp;
    std::vector<OutputSpec> specs{OutputSpec{"HEADLESS-1", 128, 128, 60000, 0, 0, 1.0}};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    const auto compGuard = qScopeGuard([&]() {
        comp.shutdown();
    });
    comp.setBackgroundColor({0.0f, 0.0f, 0.0f, 1.0f});
    const OutputId outId = comp.outputs().ids().front();
    renderer.onOutputAdded(outId, 128, 128);

    Phase5Client client;
    QVERIFY(client.connect(comp.display().socketName(), comp));
    QVERIFY(client.alphaModifierMgr != nullptr);
    QVERIFY(client.createConfiguredToplevel(comp));

    TestShmBuffer whiteBuf;
    QVERIFY(whiteBuf.create(client.shm, 64, 64, 0xFFFFFFFFu));

    wp_alpha_modifier_surface_v1* alphaSurf = wp_alpha_modifier_v1_get_surface(client.alphaModifierMgr, client.surface);
    const auto alphaGuard = qScopeGuard([&alphaSurf]() {
        if (alphaSurf) {
            wp_alpha_modifier_surface_v1_destroy(alphaSurf);
            alphaSurf = nullptr;
        }
    });
    wp_alpha_modifier_surface_v1_set_multiplier(alphaSurf, std::numeric_limits<std::uint32_t>::max() / 2u);
    wl_surface_attach(client.surface, whiteBuf.buffer, 0, 0);
    wl_surface_damage_buffer(client.surface, 0, 0, 64, 64);
    wl_surface_commit(client.surface);
    client.pump(comp);

    QVERIFY(renderer.renderFrame(comp, 16) >= 1);
    QImage halfImg;
    QVERIFY(renderer.captureOutput(comp, outId, halfImg));
    const QRgb halfPx = halfImg.pixel(32, 32);
    QVERIFY2(qRed(halfPx) >= 120 && qRed(halfPx) <= 135, qPrintable(QString::number(qRed(halfPx))));
    QVERIFY2(qGreen(halfPx) >= 120 && qGreen(halfPx) <= 135, qPrintable(QString::number(qGreen(halfPx))));
    QVERIFY2(qBlue(halfPx) >= 120 && qBlue(halfPx) <= 135, qPrintable(QString::number(qBlue(halfPx))));

    // Destroying wp_alpha_modifier_surface_v1 resets multiplier back to 1.0 on next commit.
    wp_alpha_modifier_surface_v1_destroy(alphaSurf);
    alphaSurf = nullptr;
    wl_surface_commit(client.surface);
    client.pump(comp);

    QVERIFY(renderWhenReady(renderer, comp, 32));
    QImage fullImg;
    QVERIFY(renderer.captureOutput(comp, outId, fullImg));
    const QRgb fullPx = fullImg.pixel(32, 32);
    QCOMPARE(qRed(fullPx), 255);
    QCOMPARE(qGreen(fullPx), 255);
    QCOMPARE(qBlue(fullPx), 255);
    QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
#endif
}

namespace {

/// Headless outputs whose primary plane, and optionally an overlay plane, take any linear client dma-buf. It counts
/// the frames that put a client buffer on a plane. With overlay planes, it also takes the composed frames as dma-bufs,
/// as a KMS device does, because the renderer stages overlays only on that path.
class ScanoutTestBackend final : public IBackend
{
public:
    ScanoutTestBackend(std::vector<OutputSpec> specs, bool overlayPlanes)
        : m_specs(std::move(specs))
        , m_overlayPlanes(overlayPlanes)
    {
    }

    [[nodiscard]] std::string_view name() const noexcept override
    {
        return "scanout-test";
    }

    [[nodiscard]] bool start(Compositor& compositor) override
    {
        for (const OutputSpec& spec : m_specs) {
            const OutputId id = compositor.addOutput(spec);
            if (!id.isValid()) {
                return false;
            }
            m_outputIds.push_back(id);
        }
        return true;
    }

    void stop(Compositor& compositor) override
    {
        for (const OutputId id : m_outputIds) {
            compositor.removeOutput(id);
        }
        m_outputIds.clear();
    }

    [[nodiscard]] bool supportsDirectScanout(OutputId) const noexcept override
    {
        return true;
    }

    [[nodiscard]] std::vector<DrmFormatModifier> scanoutDmabufFormats(OutputId) const override
    {
        return {DrmFormatModifier{DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR},
                DrmFormatModifier{DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR}};
    }

    [[nodiscard]] bool testDirectScanout(OutputId, const DirectScanoutBuffer&) override
    {
        return true;
    }

    bool presentDirectScanout(OutputId, const DirectScanoutBuffer&, int acquireSyncFd,
                              const OutputDamageRing::DamageList&, bool) override
    {
        if (acquireSyncFd >= 0) {
            ::close(acquireSyncFd);
        }
        ++planeFrames;
        return true;
    }

    [[nodiscard]] bool supportsOverlayPlanes(OutputId) const noexcept override
    {
        return m_overlayPlanes;
    }

    [[nodiscard]] bool supportsDmabufPresent() const noexcept override
    {
        return m_overlayPlanes;
    }

    [[nodiscard]] std::vector<DrmFormatModifier> preferredDmabufFormats(OutputId outputId) const override
    {
        return m_overlayPlanes ? scanoutDmabufFormats(outputId) : std::vector<DrmFormatModifier>{};
    }

    bool presentDmabufFrame(OutputId, const DmabufExportInfo&, int renderDoneSyncFd,
                            const OutputDamageRing::DamageList&, bool) override
    {
        if (renderDoneSyncFd >= 0) {
            ::close(renderDoneSyncFd);
        }
        return true;
    }

    [[nodiscard]] std::vector<DrmFormatModifier> overlayPlaneFormats(OutputId outputId) const override
    {
        return scanoutDmabufFormats(outputId);
    }

    [[nodiscard]] bool testOverlayPlane(OutputId, const OverlayPlaneBuffer&) override
    {
        return true;
    }

    bool stageOverlayPlane(OutputId, const OverlayPlaneBuffer&, int acquireSyncFd) override
    {
        if (acquireSyncFd >= 0) {
            ::close(acquireSyncFd);
        }
        ++planeFrames;
        return true;
    }

    int planeFrames = 0;

private:
    std::vector<OutputSpec> m_specs;
    std::vector<OutputId> m_outputIds;
    bool m_overlayPlanes = false;
};

} // namespace

namespace {

/// A backend that presents dma-buf frames of one 10-bit format and supports HDR on its outputs.
class HdrPresentTestBackend final : public IBackend
{
public:
    HdrPresentTestBackend(OutputSpec spec, std::uint32_t drmFormat)
        : m_spec(std::move(spec))
        , m_drmFormat(drmFormat)
    {
    }

    [[nodiscard]] std::string_view name() const noexcept override
    {
        return "hdr-present-test";
    }

    [[nodiscard]] bool start(Compositor& compositor) override
    {
        m_outputId = compositor.addOutput(m_spec);
        return m_outputId.isValid();
    }

    void stop(Compositor& compositor) override
    {
        compositor.removeOutput(m_outputId);
    }

    [[nodiscard]] bool supportsDmabufPresent() const noexcept override
    {
        return true;
    }

    [[nodiscard]] std::vector<DrmFormatModifier> preferredDmabufFormats(OutputId) const override
    {
        return {DrmFormatModifier{m_drmFormat, DRM_FORMAT_MOD_LINEAR},
                DrmFormatModifier{DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR}};
    }

    bool presentDmabufFrame(OutputId, const DmabufExportInfo& info, int renderDoneSyncFd,
                            const OutputDamageRing::DamageList&, bool) override
    {
        if (renderDoneSyncFd >= 0) {
            ::close(renderDoneSyncFd);
        }
        lastPresentedFormat = info.drmFormat;
        return true;
    }

    [[nodiscard]] bool supportsHdr(OutputId) const noexcept override
    {
        return true;
    }

    bool setOutputHdr(OutputId, bool, const ColorImageDescription&) override
    {
        return true;
    }

    std::uint32_t lastPresentedFormat = 0;

private:
    OutputSpec m_spec;
    std::uint32_t m_drmFormat = 0;
    OutputId m_outputId;
};

} // namespace

void TestPhase5DmabufSync::readbackConvertsTheSwapchainFormats()
{
    // The conversion runs without a GPU, so it runs also where no 10-bit dma-buf can be exported.
    QVERIFY(isSwizzled10BitDrmFormat(DRM_FORMAT_XRGB2101010));
    QVERIFY(isSwizzled10BitDrmFormat(DRM_FORMAT_ARGB2101010));
    QVERIFY(!isSwizzled10BitDrmFormat(DRM_FORMAT_XBGR2101010));
    QVERIFY(!isSwizzled10BitDrmFormat(DRM_FORMAT_XRGB8888));

    // One column of two rows. The top source row is 1, 2, 3, 4 and the bottom one is 5, 6, 7, 8.
    const std::uint8_t rows8[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    std::uint8_t out[8] = {};
    QVERIFY(convertReadbackToRgba(rows8, sizeof(rows8), QRhiTexture::RGBA8, false, false, 1, 2, out, 4));
    QCOMPARE(QByteArray(reinterpret_cast<const char*>(out), 8), QByteArray("\x01\x02\x03\x04\x05\x06\x07\x08", 8));
    QVERIFY(convertReadbackToRgba(rows8, sizeof(rows8), QRhiTexture::RGBA8, false, true, 1, 2, out, 4));
    QCOMPARE(QByteArray(reinterpret_cast<const char*>(out), 8), QByteArray("\x05\x06\x07\x08\x01\x02\x03\x04", 8));
    QVERIFY(convertReadbackToRgba(rows8, sizeof(rows8), QRhiTexture::BGRA8, false, false, 1, 2, out, 4));
    QCOMPARE(QByteArray(reinterpret_cast<const char*>(out), 8), QByteArray("\x03\x02\x01\x04\x07\x06\x05\x08", 8));

    // RGB10A2 keeps the top 8 bits of each channel and makes the pixel opaque. The swizzle swaps red and blue.
    const std::uint32_t packed = 0x3FFu | (0x200u << 10) | (0x004u << 20);
    std::uint8_t rows10[4];
    std::memcpy(rows10, &packed, 4);
    QVERIFY(convertReadbackToRgba(rows10, sizeof(rows10), QRhiTexture::RGB10A2, false, false, 1, 1, out, 4));
    QCOMPARE(QByteArray(reinterpret_cast<const char*>(out), 4), QByteArray("\xFF\x80\x01\xFF", 4));
    QVERIFY(convertReadbackToRgba(rows10, sizeof(rows10), QRhiTexture::RGB10A2, true, false, 1, 1, out, 4));
    QCOMPARE(QByteArray(reinterpret_cast<const char*>(out), 4), QByteArray("\x01\x80\xFF\xFF", 4));

    // Other formats, too few bytes and a short destination row fail.
    QVERIFY(!convertReadbackToRgba(rows8, sizeof(rows8), QRhiTexture::RGBA16F, false, false, 1, 1, out, 4));
    QVERIFY(!convertReadbackToRgba(rows8, 4, QRhiTexture::RGBA8, false, false, 1, 2, out, 4));
    QVERIFY(!convertReadbackToRgba(rows8, sizeof(rows8), QRhiTexture::RGBA8, false, false, 2, 1, out, 4));
}

void TestPhase5DmabufSync::recordedHdrOutputKeepsItsFrames_data()
{
    // The swapchain texture of both formats is RGB10A2. XRGB2101010 keeps red and blue in the other order.
    QTest::addColumn<std::uint32_t>("drmFormat");
    QTest::newRow("XBGR2101010") << std::uint32_t{DRM_FORMAT_XBGR2101010};
    QTest::newRow("XRGB2101010") << std::uint32_t{DRM_FORMAT_XRGB2101010};
}

void TestPhase5DmabufSync::recordedHdrOutputKeepsItsFrames()
{
    QFETCH(const std::uint32_t, drmFormat);
    ScopedRuntimeDir rtDir;
    QVERIFY(rtDir.isValid());
    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true)) {
        QSKIP("Vulkan device unavailable for Phase 5 dma-buf test");
    }
    const auto gpuGuard = qScopeGuard([&]() {
        gpu.shutdown();
    });
    if (!gpu.canExportDmabuf()) {
        QSKIP("Vulkan device lacks dma-buf export support");
    }
    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    const auto renGuard = qScopeGuard([&]() {
        renderer.shutdown();
    });
    OutputSpec spec{"HDR-1", 64, 48, 60000, 0, 0, 1.0};
    spec.hdrCapable = true;
    spec.hdrMaxLuminanceNits = 1000.0f;
    spec.hdrMaxFallNits = 500.0f;
    auto backendOwner = std::make_unique<HdrPresentTestBackend>(spec, drmFormat);
    HdrPresentTestBackend* const backend = backendOwner.get();
    Compositor comp;
    QVERIFY(comp.init(std::move(backendOwner)));
    renderer.attachCompositor(comp);
    const auto compGuard = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
        comp.shutdown();
    });
    // Red and blue differ, so a swapped pair shows.
    comp.setBackgroundColor({0.8f, 0.3f, 0.1f, 1.0f});
    const OutputId outId = comp.outputs().ids().front();
    renderer.onOutputAdded(outId, 64, 48);
    QVERIFY(comp.setOutputHdr(outId, true));
    std::uint32_t ts = 16;
    QVERIFY(renderer.renderFrame(comp, ts += 16, /*forceRenderAll=*/true) >= 1u);
    if (backend->lastPresentedFormat != drmFormat) {
        QSKIP("The Vulkan device cannot export this 10-bit format");
    }

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("hdr.rgba"));
    const Renderer::RecordingInfo info = renderer.startRecording(comp, outId, path);
    QVERIFY2(info.ok, qPrintable(info.error));
    constexpr int kFrames = 3;
    for (int i = 0; i < kFrames; ++i) {
        // More than one refresh period between frames, so each frame has a slot of its own in the stream.
        QTest::qWait(25);
        QVERIFY(renderer.renderFrame(comp, ts += 16, /*forceRenderAll=*/true) >= 1u);
        if (i == 1) {
            // A capture of an HDR output renders offscreen and tone-maps to SDR. The recording keeps the presented
            // frame.
            std::vector<std::uint8_t> captured(std::size_t{64} * 48 * 4);
            QVERIFY(comp.imageCaptureHooks().captureOutputRgba(comp.imageCaptureHooks().userData, outId,
                                                               /*paintCursors=*/false, captured.data(), 64, 48,
                                                               64 * 4));
        }
    }
    QImage presented;
    QVERIFY(renderer.captureOutput(comp, outId, presented));
    QCOMPARE(presented.size(), QSize(64, 48));
    const std::optional<Renderer::StoppedRecording> stopped = renderer.stopRecording(comp, "HDR-1");
    QVERIFY(stopped.has_value());
    QVERIFY2(stopped->stats.error.isEmpty(), qPrintable(stopped->stats.error));
    QCOMPARE(stopped->stats.framesPresented, std::uint64_t{kFrames});

    // Every frame of the stream is the presented frame, which captureOutput() reads from the swapchain.
    QFile stream(path);
    QVERIFY(stream.open(QIODevice::ReadOnly));
    const QByteArray all = stream.readAll();
    const qsizetype frameBytes = qsizetype{64} * 48 * 4;
    QVERIFY(all.size() >= frameBytes);
    QCOMPARE(all.size() % frameBytes, 0);
    const QImage expected = presented.convertToFormat(QImage::Format_RGBA8888_Premultiplied);
    for (qsizetype offset = 0; offset < all.size(); offset += frameBytes) {
        for (int y = 0; y < 48; ++y) {
            QVERIFY2(std::memcmp(all.constData() + offset + qsizetype{y} * 64 * 4, expected.constScanLine(y), 64 * 4)
                         == 0,
                     qPrintable(QStringLiteral("frame %1 row %2 differs from the presented frame")
                                    .arg(offset / frameBytes)
                                    .arg(y)));
        }
    }
    const auto* const center = reinterpret_cast<const uchar*>(all.constData()) + (24 * 64 + 32) * 4;
    QVERIFY2(center[0] > center[2], qPrintable(QStringLiteral("red %1, blue %2").arg(center[0]).arg(center[2])));
    QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
}

void TestPhase5DmabufSync::recordedOutputComposesWithoutPlanes_data()
{
    // A client buffer that covers the output goes to the primary plane. One that covers a part of a grey output
    // goes to an overlay plane.
    QTest::addColumn<bool>("overlay");
    QTest::newRow("direct scanout") << false;
    QTest::newRow("overlay plane") << true;
}

void TestPhase5DmabufSync::recordedOutputComposesWithoutPlanes()
{
    QFETCH(const bool, overlay);
    ScopedRuntimeDir rtDir;
    QVERIFY(rtDir.isValid());
    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true)) {
        QSKIP("Vulkan device unavailable for Phase 5 dma-buf test");
    }
    const auto gpuGuard = qScopeGuard([&]() {
        gpu.shutdown();
    });
    if (!gpu.canImportDmabuf() || (overlay && !gpu.canExportDmabuf())) {
        QSKIP("Vulkan device lacks dma-buf import/export support");
    }
    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    const auto renGuard = qScopeGuard([&]() {
        renderer.shutdown();
    });
    Compositor comp;
    const std::int32_t outputSize = overlay ? 128 : 64;
    auto backendOwner = std::make_unique<ScanoutTestBackend>(
        std::vector<OutputSpec>{OutputSpec{"SCANOUT-1", outputSize, outputSize, 60000, 0, 0, 1.0}}, overlay);
    ScanoutTestBackend* const backend = backendOwner.get();
    QVERIFY(comp.init(std::move(backendOwner)));
    renderer.attachCompositor(comp);
    const auto compGuard = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
        comp.shutdown();
    });
    comp.setDecorationMode(DecorationMode::ClientSide);
    comp.setBackgroundColor({0.2f, 0.2f, 0.2f, 1.0f});
    const OutputId outId = comp.outputs().ids().front();
    renderer.onOutputAdded(outId, outputSize, outputSize);

    Phase5Client client;
    QVERIFY(client.connect(comp.display().socketName(), comp));
    QVERIFY(client.dmabuf != nullptr);
    QVERIFY(client.createConfiguredToplevel(comp));
    ExportedTestDmabuf pixels;
    if (!createTestDmabuf(gpu, 64, 64, 0xFF3050E0u, pixels)) {
        QSKIP("Could not allocate exportable linear dma-buf on this Vulkan driver");
    }
    DmabufWlBufferHandle buffer;
    {
        zwp_linux_buffer_params_v1* p = zwp_linux_dmabuf_v1_create_params(client.dmabuf);
        zwp_linux_buffer_params_v1_add(p, pixels.fd, 0, pixels.offset, pixels.stride,
                                       static_cast<std::uint32_t>(pixels.modifier >> 32),
                                       static_cast<std::uint32_t>(pixels.modifier & 0xFFFFFFFFu));
        buffer.buffer = zwp_linux_buffer_params_v1_create_immed(p, pixels.width, pixels.height, pixels.drmFormat, 0);
        zwp_linux_buffer_params_v1_destroy(p);
        buffer.attachListener();
    }
    wl_region* const opaque = wl_compositor_create_region(client.compositor);
    wl_region_add(opaque, 0, 0, 64, 64);
    wl_surface_set_opaque_region(client.surface, opaque);
    wl_region_destroy(opaque);
    const auto commitFrame = [&]() {
        wl_surface_attach(client.surface, buffer.buffer, 0, 0);
        wl_surface_damage_buffer(client.surface, 0, 0, 64, 64);
        wl_surface_commit(client.surface);
        client.pump(comp);
    };
    commitFrame();
    QCOMPARE(comp.views().size(), std::size_t{1});
    QVERIFY(comp.setViewGeometry(comp.views().ids().front(), RectI{0, 0, 64, 64}));

    // Without a recording, the opaque dma-buf goes to a plane.
    std::uint32_t ts = 16;
    for (int i = 0; i < 3 && backend->planeFrames == 0; ++i) {
        commitFrame();
        (void)renderer.renderFrame(comp, ts += 16);
    }
    QVERIFY(backend->planeFrames > 0);

    if (overlay) {
        // A blur beside the window reads its pixels, so the window stays in the picture. A blur far away does not.
        const NodeId blurNode = comp.scene().createNode(NodeKind::Blur, comp.layerRoot(2), "blur");
        BlurParams blur;
        blur.strength = 1.0f;
        blur.radiusPx = 4;
        comp.scene().setBlurParams(blurNode, blur);
        const auto usesPlane = [&](const RectI& blurRect) {
            comp.scene().setGeometry(blurNode, blurRect);
            commitFrame();
            const int before = backend->planeFrames;
            const bool shown = renderWhenReady(renderer, comp, ts += 16);
            return shown ? std::optional(backend->planeFrames > before) : std::nullopt;
        };
        QCOMPARE(usesPlane(RectI{66, 0, 20, 40}), std::optional(false));
        QCOMPARE(usesPlane(RectI{100, 90, 20, 20}), std::optional(true));
        comp.scene().setEnabled(blurNode, false);

        // The indicator of a tab group can be over another window. An indicator elsewhere does not matter.
        const ViewId window = comp.views().ids().front();
        const auto addView = [&](const RectI& geometry) {
            const XdgToplevelId toplevel =
                comp.createXdgToplevel(comp.createXdgSurface(comp.createSurface(nullptr), nullptr), nullptr);
            const ViewId view = comp.xdgToplevels().hot(toplevel)->view;
            ViewHot* const hot = comp.views().hot(view);
            hot->output = outId;
            hot->workspace = comp.activeWorkspace();
            hot->geometry = geometry;
            hot->mapped = true;
            return view;
        };
        const ViewId owner = addView(RectI{70, 70, 50, 50});
        const TabGroupId elsewhere = comp.createTabGroup(owner);
        QVERIFY(comp.addViewToTabGroup(elsewhere, addView(RectI{70, 70, 50, 50})));
        QCOMPARE(usesPlane(RectI{}), std::optional(true));
        // An indicator below the window is covered. The same indicator above the window is not. It is at the left of
        // the content of its own window.
        comp.views().hot(owner)->geometry = RectI{18, 0, 64, 64};
        comp.raiseView(owner);
        QCOMPARE(usesPlane(RectI{}), std::optional(false));
        comp.raiseView(window);
        QCOMPARE(usesPlane(RectI{}), std::optional(true));
        comp.views().hot(owner)->geometry = RectI{70, 70, 50, 50};
        const TabGroupId group = comp.createTabGroup(window);
        const ViewId second = addView(RectI{0, 0, 64, 64});
        QVERIFY(comp.addViewToTabGroup(group, second));
        // The indicator of the window itself has its own gap beside the content.
        QCOMPARE(usesPlane(RectI{}), std::optional(true));
        QVERIFY(comp.removeViewFromTabGroup(second));
        QCOMPARE(usesPlane(RectI{}), std::optional(true));
        QVERIFY(comp.removeViewFromTabGroup(owner));
        comp.scene().destroyNode(blurNode);
    }

    // A recording reads the swapchain, so each frame composes and the stream shows the client.
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("scanout.rgba"));
    const Renderer::RecordingInfo info = renderer.startRecording(comp, outId, path);
    QVERIFY2(info.ok, qPrintable(info.error));
    const int planeFramesBefore = backend->planeFrames;
    constexpr int kFrames = 3;
    for (int i = 0; i < kFrames; ++i) {
        commitFrame();
        QVERIFY(renderWhenReady(renderer, comp, ts += 16));
    }
    QCOMPARE(backend->planeFrames, planeFramesBefore);
    const std::optional<Renderer::StoppedRecording> stopped = renderer.stopRecording(comp, "SCANOUT-1");
    QVERIFY(stopped.has_value());
    QVERIFY2(stopped->stats.error.isEmpty(), qPrintable(stopped->stats.error));
    QCOMPARE(stopped->stats.framesPresented, std::uint64_t{kFrames});
    QFile stream(path);
    QVERIFY(stream.open(QIODevice::ReadOnly));
    const qsizetype frameBytes = qsizetype{outputSize} * outputSize * 4;
    const QByteArray frame = stream.read(frameBytes);
    QCOMPARE(frame.size(), frameBytes);
    const auto* const center = reinterpret_cast<const uchar*>(frame.constData()) + (32 * outputSize + 32) * 4;
    QCOMPARE(int(center[0]), 0x30);
    QCOMPARE(int(center[1]), 0x50);
    QCOMPARE(int(center[2]), 0xE0);
    QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
}

void TestPhase5DmabufSync::directScanoutReleaseReacquireAndSwapchainReadback()
{
    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true)) {
        QSKIP("Vulkan device unavailable for Phase 5 dma-buf test");
    }
    const auto gpuGuard = qScopeGuard([&]() {
        gpu.shutdown();
    });
    if (!gpu.canImportDmabuf() || !gpu.canExportDmabuf()) {
        QSKIP("Vulkan device lacks dma-buf import/export support");
    }

    // 1. Verify DmabufSwapchain non-blocking acquire/export + immediate readbackLastPresented().
    DmabufSwapchain swapchain;
    const std::vector<DrmFormatModifier> preferred{
        DrmFormatModifier{DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR},
        DrmFormatModifier{DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR},
    };
    QVERIFY(swapchain.ensureSize(gpu, QSize(32, 32), preferred));
    const auto scGuard = qScopeGuard([&]() {
        swapchain.reset();
    });

    DmabufSwapchain::Slot* slot = swapchain.acquireNext();
    QVERIFY(slot != nullptr);
    QVERIFY(swapchain.prepareSlotForRender(gpu, *slot));
    int exportSyncFd = -1;
    QVERIFY(swapchain.exportSlotAfterRender(gpu, *slot, exportSyncFd));
    if (exportSyncFd >= 0) {
        ::close(exportSyncFd);
    }
    swapchain.markPresented(slot->index);

    // Immediate readback after exportSlotAfterRender must wait internally and succeed.
    QImage readback;
    QVERIFY(swapchain.readbackLastPresented(gpu, readback));
    QCOMPARE(readback.size(), QSize(32, 32));

    // 2. Verify ClientDmabufPool::releaseForDirectScanout -> unmodified re-acquire -> collectCompleted.
    ClientDmabufPool pool;
    QVERIFY(pool.init(&gpu));
    const auto poolGuard = qScopeGuard([&]() {
        pool.shutdown();
    });

    ClientDmabufDesc desc{};
    desc.width = slot->exportInfo.width;
    desc.height = slot->exportInfo.height;
    desc.drmFormat = slot->exportInfo.drmFormat;
    desc.modifier = slot->exportInfo.modifier;
    desc.planeCount = slot->exportInfo.planeCount;
    for (std::uint32_t i = 0; i < desc.planeCount && i < 4; ++i) {
        desc.planes[i] = slot->exportInfo.planes[i];
    }

    const BufferId bid = BufferId::pack(1, 1);
    QVERIFY(pool.importBuffer(bid, desc));
    const std::vector<BufferId> toAcquire{bid};
    QVERIFY(pool.acquireBuffersForFrame(toAcquire));
    QVERIFY(pool.entry(bid) != nullptr);
    QVERIFY(pool.entry(bid)->acquired);
    QVERIFY(!pool.entry(bid)->unmodifiedOnNextAcquire);

    int scanoutSyncFd = -1;
    QVERIFY(pool.releaseForDirectScanout(bid, scanoutSyncFd));
    if (scanoutSyncFd >= 0) {
        ::close(scanoutSyncFd);
    }
    QVERIFY(!pool.entry(bid)->acquired);
    QVERIFY(pool.entry(bid)->unmodifiedOnNextAcquire);
    QCOMPARE(pool.stats().directScanoutReleasesSubmitted, std::uint64_t{1});

    QVERIFY(pool.acquireBuffersForFrame(toAcquire));
    QVERIFY(pool.entry(bid)->acquired);
    QVERIFY(!pool.entry(bid)->unmodifiedOnNextAcquire);
    if (gpu.capabilities().hasAcquireUnmodified) {
        QCOMPARE(pool.stats().acquireUnmodifiedBarriersSubmitted, std::uint64_t{1});
    } else {
        QCOMPARE(pool.stats().acquireUnmodifiedBarriersSubmitted, std::uint64_t{0});
    }

    pool.destroyBuffer(bid, 5);
    QVERIFY(gpu.submitFrameDoneFence(5));
    gpu.rhi()->finish();
    pool.collectCompleted(gpu.pollCompletedFrameSerial());
    QCOMPARE(pool.importedBufferCount(), std::size_t{0});
    QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
}

void TestPhase5DmabufSync::vkcubeWaylandClientRendersOnHeadlessVulkan()
{
    const QString vkcubeBin = QStandardPaths::findExecutable(QStringLiteral("vkcube"));
    if (vkcubeBin.isEmpty()) {
        QSKIP("vkcube not found in PATH");
    }

    ScopedRuntimeDir rtDir;
    QVERIFY(rtDir.isValid());

    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true)) {
        QSKIP("Vulkan device unavailable");
    }
    const auto gpuGuard = qScopeGuard([&]() {
        gpu.shutdown();
    });
    if (!gpu.canImportDmabuf()) {
        QSKIP("Vulkan device lacks dma-buf import");
    }

    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    const auto renGuard = qScopeGuard([&]() {
        renderer.shutdown();
    });

    Compositor comp;
    std::vector<OutputSpec> specs{OutputSpec{"HEADLESS-1", 256, 256, 60000, 0, 0, 1.0}};
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
    renderer.attachCompositor(comp);
    const auto compGuard = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
        comp.shutdown();
    });
    comp.setBackgroundColor({0.0f, 0.0f, 0.0f, 1.0f});
    const OutputId outId = comp.outputs().ids().front();
    renderer.onOutputAdded(outId, 256, 256);

    QProcess vkcube;
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("WAYLAND_DISPLAY"), QString::fromStdString(comp.display().socketName()));
    env.remove(QStringLiteral("DISPLAY"));
    vkcube.setProcessEnvironment(env);
    vkcube.start(vkcubeBin,
                 {QStringLiteral("--wsi"), QStringLiteral("wayland"), QStringLiteral("--width"), QStringLiteral("128"),
                  QStringLiteral("--height"), QStringLiteral("128"), QStringLiteral("--c"), QStringLiteral("4")});
    const auto procGuard = qScopeGuard([&]() {
        if (vkcube.state() != QProcess::NotRunning) {
            vkcube.terminate();
            if (!vkcube.waitForFinished(1000)) {
                vkcube.kill();
                vkcube.waitForFinished(1000);
            }
        }
    });
    QVERIFY(vkcube.waitForStarted(5000));

    bool sawNonBlackFrame = false;
    const auto checkNonBlackFrame = [&]() {
        if (sawNonBlackFrame) {
            return;
        }
        QImage frame;
        if (renderer.captureOutput(comp, outId, frame) && !frame.isNull()) {
            for (int y = 0; y < 128 && !sawNonBlackFrame; y += 8) {
                for (int x = 0; x < 128; x += 8) {
                    const QRgb px = frame.pixel(x, y);
                    if (qRed(px) > 10 || qGreen(px) > 10 || qBlue(px) > 10) {
                        sawNonBlackFrame = true;
                        break;
                    }
                }
            }
        }
    };
    for (int step = 0; step < 300; ++step) {
        comp.display().dispatchPending(10);
        const std::uint32_t rendered = renderer.renderFrame(comp, static_cast<std::uint32_t>((step + 1) * 16));
        if (rendered > 0) {
            checkNonBlackFrame();
        }
        if (vkcube.waitForFinished(0)) {
            comp.display().dispatchPending(0);
            if (renderer.renderFrame(comp, static_cast<std::uint32_t>((step + 2) * 16)) > 0) {
                checkNonBlackFrame();
            }
            break;
        }
    }

    if (vkcube.state() == QProcess::NotRunning && vkcube.exitCode() != 0 && !sawNonBlackFrame) {
        const QString errOut = QString::fromUtf8(vkcube.readAllStandardError()).trimmed();
        if (errOut.contains(QLatin1String("VK_KHR_wayland_surface")) || errOut.contains(QLatin1String("wsi"))) {
            QSKIP(qPrintable(QStringLiteral("vkcube lacks Wayland WSI support: %1").arg(errOut)));
        }
        QFAIL(qPrintable(QStringLiteral("vkcube exited with code %1: %2").arg(vkcube.exitCode()).arg(errOut)));
    }
    // Mesa Wayland WSI presents via wl_shm for software Vulkan (lavapipe) because
    // CPU devices expose no DRM render node. Hardware DRM GPUs present via dma-buf.
    const bool expectDmabufWsi =
        gpu.capabilities().deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU && gpu.capabilities().hasPhysicalDeviceDrm;
    if (expectDmabufWsi) {
        QVERIFY2(renderer.dmabufPool().stats().importedCount > 0, "vkcube did not import any dma-bufs");
    }
    QVERIFY2(sawNonBlackFrame, "vkcube rendered only black pixels");
    QCOMPARE(gpu.validationErrorCount(), std::uint64_t{0});
}

int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("phosphor"));
    QGuiApplication app(argc, argv);
    TestPhase5DmabufSync tc;
    return QTest::qExec(&tc, argc, argv);
}

#include "test_phase5_dmabuf_sync.moc"
