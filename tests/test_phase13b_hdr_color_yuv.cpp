// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <backend/drm/DrmBackend.h>
#include <backend/drm/KmsDevice.h>
#include <backend/drm/KmsHelpers.h>
#include <backend/drm/KmsOps.h>
#include <backend/drm/SeatSession.h>
#include <config/PhosphorConfig.h>
#include <core/ColorState.h>
#include <core/Compositor.h>
#include <gpu/GpuDevice.h>
#include <gpu/Renderer.h>
#include <gpu/SurfaceDecorationController.h>
#include <ipc/OutputsIpcTarget.h>

#include <PhosphorIpc/IpcRouter.h>
#include <PhosphorSurface/DecorationProfile.h>
#include <PhosphorSurface/DecorationProfileTree.h>

#include <QFile>
#include <QGuiApplication>
#include <QImage>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QtPlugin>

#include <drm_fourcc.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vulkan/vulkan.h>
#include <wayland-client.h>

#include "linux-dmabuf-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#ifdef PHOSPHOR_HAVE_COLOR_MANAGEMENT
#include "color-management-v1-client-protocol.h"
#endif
#ifdef PHOSPHOR_HAVE_COLOR_REPRESENTATION
#include "color-representation-v1-client-protocol.h"
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <vector>

Q_IMPORT_PLUGIN(PhosphorIntegrationPlugin)

using namespace Phosphor;

namespace {

class ScopedRuntimeDir
{
public:
    ScopedRuntimeDir()
        : m_dir(QStringLiteral("/tmp/test_phase13b-XXXXXX"))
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

struct ClientShmBuf
{
    wl_shm_pool* pool = nullptr;
    wl_buffer* buffer = nullptr;
    void* mapped = nullptr;
    std::size_t size = 0;
    int fd = -1;

    bool create(wl_shm* shm, std::int32_t w, std::int32_t h, std::uint32_t argbPixel)
    {
        reset();
        const std::int32_t stride = w * 4;
        size = static_cast<std::size_t>(stride) * static_cast<std::size_t>(h);
        fd = ::memfd_create("phosphor-13b-shm", MFD_CLOEXEC);
        if (fd < 0 || ::ftruncate(fd, static_cast<off_t>(size)) != 0) {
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
        return buffer != nullptr;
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
    }

    ~ClientShmBuf()
    {
        reset();
    }
};

struct ExportedPlaneDmabuf
{
    int fd = -1;
    std::uint32_t stride = 0;
    std::uint32_t offset = 0;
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

    ~ExportedPlaneDmabuf()
    {
        reset();
    }
};

template<typename FillFn>
bool createVulkanLinearPlane(GpuDevice& device, std::int32_t w, std::int32_t h, VkFormat vkFormat, FillFn&& fillRow,
                             ExportedPlaneDmabuf& out)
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
    imgCi.format = vkFormat;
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
        fillRow(base + static_cast<std::size_t>(y) * layout.rowPitch, y);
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
    out.stride = static_cast<std::uint32_t>(layout.rowPitch);
    out.offset = static_cast<std::uint32_t>(layout.offset);
    out.vkDevice = device.vkDevice();
    out.vkImage = img;
    out.vkMem = mem;
    out.destroyImage = vkDestroyImg;
    out.freeMemory = vkFreeMem;
    return true;
}

void pumpDisplay(Compositor& comp, wl_display* clientDpy, int iters = 10)
{
    for (int i = 0; i < iters; ++i) {
        if (clientDpy) {
            wl_display_flush(clientDpy);
        }
        comp.display().dispatchPending(0);
        comp.display().flushClients();
        if (clientDpy) {
            wl_display_dispatch_pending(clientDpy);
            if (wl_display_prepare_read(clientDpy) == 0) {
                struct pollfd pfd{};
                pfd.fd = wl_display_get_fd(clientDpy);
                pfd.events = POLLIN;
                if (::poll(&pfd, 1, 2) > 0) {
                    (void)wl_display_read_events(clientDpy);
                } else {
                    wl_display_cancel_read(clientDpy);
                }
            }
            wl_display_dispatch_pending(clientDpy);
        }
    }
}

struct TestClient
{
    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wl_compositor* compositor = nullptr;
    wl_subcompositor* subcompositor = nullptr;
    wl_shm* shm = nullptr;
    wl_output* output = nullptr;
    xdg_wm_base* xdgWmBase = nullptr;
    zwp_linux_dmabuf_v1* dmabuf = nullptr;
#ifdef PHOSPHOR_HAVE_COLOR_MANAGEMENT
    wp_color_manager_v1* colorMgr = nullptr;
    std::vector<std::uint32_t> cmIntents;
    std::vector<std::uint32_t> cmFeatures;
    std::vector<std::uint32_t> cmTfs;
    std::vector<std::uint32_t> cmPrimaries;
    bool cmDone = false;
#endif
#ifdef PHOSPHOR_HAVE_COLOR_REPRESENTATION
    wp_color_representation_manager_v1* colorRepMgr = nullptr;
    std::vector<std::uint32_t> crAlphaModes;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> crCoeffRanges;
    bool crDone = false;
#endif

    bool connect(Compositor& comp)
    {
        display = wl_display_connect(comp.display().socketName().c_str());
        if (!display) {
            return false;
        }
        registry = wl_display_get_registry(display);
        static constexpr struct wl_registry_listener kRegListener = {
            .global =
                [](void* data, wl_registry* reg, std::uint32_t name, const char* iface, std::uint32_t ver) {
                    auto* c = static_cast<TestClient*>(data);
                    if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
                        c->compositor = static_cast<wl_compositor*>(
                            wl_registry_bind(reg, name, &wl_compositor_interface, std::min(ver, 4u)));
                    } else if (std::strcmp(iface, wl_subcompositor_interface.name) == 0) {
                        c->subcompositor =
                            static_cast<wl_subcompositor*>(wl_registry_bind(reg, name, &wl_subcompositor_interface, 1));
                    } else if (std::strcmp(iface, wl_shm_interface.name) == 0) {
                        c->shm = static_cast<wl_shm*>(wl_registry_bind(reg, name, &wl_shm_interface, 1));
                    } else if (std::strcmp(iface, wl_output_interface.name) == 0 && !c->output) {
                        c->output = static_cast<wl_output*>(
                            wl_registry_bind(reg, name, &wl_output_interface, std::min(ver, 4u)));
                    } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0) {
                        c->xdgWmBase = static_cast<xdg_wm_base*>(
                            wl_registry_bind(reg, name, &xdg_wm_base_interface, std::min(ver, 2u)));
                        static constexpr struct xdg_wm_base_listener kWmListener = {
                            .ping =
                                [](void*, xdg_wm_base* wm, std::uint32_t serial) {
                                    xdg_wm_base_pong(wm, serial);
                                },
                        };
                        xdg_wm_base_add_listener(c->xdgWmBase, &kWmListener, c);
                    } else if (std::strcmp(iface, zwp_linux_dmabuf_v1_interface.name) == 0) {
                        c->dmabuf = static_cast<zwp_linux_dmabuf_v1*>(
                            wl_registry_bind(reg, name, &zwp_linux_dmabuf_v1_interface, std::min(ver, 4u)));
                    }
#ifdef PHOSPHOR_HAVE_COLOR_MANAGEMENT
                    else if (std::strcmp(iface, wp_color_manager_v1_interface.name) == 0) {
                        c->colorMgr = static_cast<wp_color_manager_v1*>(
                            wl_registry_bind(reg, name, &wp_color_manager_v1_interface, 1));
                        static constexpr struct wp_color_manager_v1_listener kCmListener = {
                            .supported_intent =
                                [](void* d, wp_color_manager_v1*, std::uint32_t v) {
                                    static_cast<TestClient*>(d)->cmIntents.push_back(v);
                                },
                            .supported_feature =
                                [](void* d, wp_color_manager_v1*, std::uint32_t v) {
                                    static_cast<TestClient*>(d)->cmFeatures.push_back(v);
                                },
                            .supported_tf_named =
                                [](void* d, wp_color_manager_v1*, std::uint32_t v) {
                                    static_cast<TestClient*>(d)->cmTfs.push_back(v);
                                },
                            .supported_primaries_named =
                                [](void* d, wp_color_manager_v1*, std::uint32_t v) {
                                    static_cast<TestClient*>(d)->cmPrimaries.push_back(v);
                                },
                            .done =
                                [](void* d, wp_color_manager_v1*) {
                                    static_cast<TestClient*>(d)->cmDone = true;
                                },
                        };
                        wp_color_manager_v1_add_listener(c->colorMgr, &kCmListener, c);
                    }
#endif
#ifdef PHOSPHOR_HAVE_COLOR_REPRESENTATION
                    else if (std::strcmp(iface, wp_color_representation_manager_v1_interface.name) == 0) {
                        c->colorRepMgr = static_cast<wp_color_representation_manager_v1*>(
                            wl_registry_bind(reg, name, &wp_color_representation_manager_v1_interface, 1));
                        static constexpr struct wp_color_representation_manager_v1_listener kCrListener = {
                            .supported_alpha_mode =
                                [](void* d, wp_color_representation_manager_v1*, std::uint32_t v) {
                                    static_cast<TestClient*>(d)->crAlphaModes.push_back(v);
                                },
                            .supported_coefficients_and_ranges =
                                [](void* d, wp_color_representation_manager_v1*, std::uint32_t coeff,
                                   std::uint32_t range) {
                                    static_cast<TestClient*>(d)->crCoeffRanges.emplace_back(coeff, range);
                                },
                            .done =
                                [](void* d, wp_color_representation_manager_v1*) {
                                    static_cast<TestClient*>(d)->crDone = true;
                                },
                        };
                        wp_color_representation_manager_v1_add_listener(c->colorRepMgr, &kCrListener, c);
                    }
#endif
                },
            .global_remove = [](void*, wl_registry*, std::uint32_t) { },
        };
        wl_registry_add_listener(registry, &kRegListener, this);
        pumpDisplay(comp, display, 15);
        return compositor != nullptr && shm != nullptr;
    }

    void disconnect()
    {
#ifdef PHOSPHOR_HAVE_COLOR_REPRESENTATION
        if (colorRepMgr) {
            wp_color_representation_manager_v1_destroy(colorRepMgr);
            colorRepMgr = nullptr;
        }
#endif
#ifdef PHOSPHOR_HAVE_COLOR_MANAGEMENT
        if (colorMgr) {
            wp_color_manager_v1_destroy(colorMgr);
            colorMgr = nullptr;
        }
#endif
        if (dmabuf) {
            zwp_linux_dmabuf_v1_destroy(dmabuf);
            dmabuf = nullptr;
        }
        if (xdgWmBase) {
            xdg_wm_base_destroy(xdgWmBase);
            xdgWmBase = nullptr;
        }
        if (output) {
            wl_output_destroy(output);
            output = nullptr;
        }
        if (shm) {
            wl_shm_destroy(shm);
            shm = nullptr;
        }
        if (compositor) {
            wl_compositor_destroy(compositor);
            compositor = nullptr;
        }
        if (subcompositor) {
            wl_subcompositor_destroy(subcompositor);
            subcompositor = nullptr;
        }
        if (registry) {
            wl_registry_destroy(registry);
            registry = nullptr;
        }
        if (display) {
            wl_display_disconnect(display);
            display = nullptr;
        }
    }

    ~TestClient()
    {
        disconnect();
    }
};

// Mock seat & KMS ops for DRM HDR + overlay plane + direct scanout color guard tests.
class MockSeatOps final : public ISeatOps
{
public:
    MockSeatOps()
    {
        int fds[2] = {-1, -1};
        if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, fds) == 0) {
            m_seatFd = fds[0];
            m_peerFd = fds[1];
        }
    }
    ~MockSeatOps() override
    {
        if (m_seatFd >= 0) {
            ::close(m_seatFd);
        }
        if (m_peerFd >= 0) {
            ::close(m_peerFd);
        }
    }
    bool open(const SeatSessionCallbacks& callbacks) override
    {
        m_callbacks = callbacks;
        if (m_callbacks.onEnableSeat) {
            m_enabled = true;
            m_callbacks.onEnableSeat(m_callbacks.userData);
        }
        return true;
    }
    void close() override
    {
        m_enabled = false;
    }
    int fd() const noexcept override
    {
        return m_seatFd;
    }
    std::string seatName() const override
    {
        return "seat0";
    }
    bool dispatch(int) override
    {
        if (!m_enabled && m_callbacks.onEnableSeat) {
            m_enabled = true;
            m_callbacks.onEnableSeat(m_callbacks.userData);
        }
        return true;
    }
    int openDevice(const char*, int& outFd) override
    {
        outFd = ::memfd_create("mock-drm-13b", MFD_CLOEXEC);
        return outFd >= 0 ? 1 : -1;
    }
    bool closeDevice(int) override
    {
        return true;
    }
    bool acknowledgeDisable() override
    {
        return true;
    }
    bool switchSession(int) override
    {
        return true;
    }

private:
    int m_seatFd = -1;
    int m_peerFd = -1;
    bool m_enabled = false;
    SeatSessionCallbacks m_callbacks;
};

struct RecordedCommit
{
    std::vector<AtomicPropUpdate> updates;
    std::uint32_t flags = 0;
};

class MockHdrKmsOps final : public IKmsOps
{
public:
    static constexpr std::uint32_t kConnId = 10;
    static constexpr std::uint32_t kCrtcId = 20;
    static constexpr std::uint32_t kPrimaryPlaneId = 30;
    static constexpr std::uint32_t kOverlayPlaneId = 31;
    static constexpr std::uint32_t kPropConnCrtcId = 100;
    static constexpr std::uint32_t kPropConnMaxBpc = 101;
    static constexpr std::uint32_t kPropConnHdrMeta = 102;
    static constexpr std::uint32_t kPropConnColorspace = 103;
    static constexpr std::uint32_t kPropConnLinkStatus = 1099;
    static constexpr std::uint32_t kPropCrtcActive = 200;
    static constexpr std::uint32_t kPropCrtcModeId = 201;
    static constexpr std::uint32_t kPropPlaneFbId = 300;
    static constexpr std::uint32_t kPropPlaneCrtcId = 301;
    static constexpr std::uint32_t kPropPlaneCrtcX = 302;
    static constexpr std::uint32_t kPropPlaneCrtcY = 303;
    static constexpr std::uint32_t kPropPlaneCrtcW = 304;
    static constexpr std::uint32_t kPropPlaneCrtcH = 305;
    static constexpr std::uint32_t kPropPlaneSrcX = 306;
    static constexpr std::uint32_t kPropPlaneSrcY = 307;
    static constexpr std::uint32_t kPropPlaneSrcW = 308;
    static constexpr std::uint32_t kPropPlaneSrcH = 309;
    static constexpr std::uint32_t kPropPlaneColorEncoding = 310;
    static constexpr std::uint32_t kPropPlaneColorRange = 311;
    static constexpr std::uint32_t kPropPlaneZpos = 312;

    std::vector<RecordedCommit> commits;
    std::unordered_map<std::uint32_t, std::vector<std::uint8_t>> liveBlobs;
    std::uint32_t nextBlobId = 500;
    std::uint32_t nextFbId = 700;
    std::uint32_t nextHandle = 900;
    std::vector<KmsPageFlipEvent> queuedFlips;
    bool failNextCommit = false;

    bool initCaps(int, std::uint32_t& outCursorW, std::uint32_t& outCursorH, bool& outAddFb2Modifiers,
                  bool& outTimestampMonotonic) override
    {
        outCursorW = 64;
        outCursorH = 64;
        outAddFb2Modifiers = true;
        outTimestampMonotonic = true;
        return true;
    }

    bool supportsAtomicAsyncPageFlip(int) override
    {
        return false;
    }

    bool probeResources(int, std::vector<KmsConnectorInfo>& outConnectors, std::vector<KmsCrtcInfo>& outCrtcs,
                        std::vector<KmsPlaneInfo>& outPlanes) override
    {
        outConnectors.clear();
        outCrtcs.clear();
        outPlanes.clear();

        KmsCrtcInfo crtc;
        crtc.crtcId = kCrtcId;
        crtc.pipeIndex = 0;
        crtc.props.active = kPropCrtcActive;
        crtc.props.modeId = kPropCrtcModeId;
        outCrtcs.push_back(crtc);

        KmsConnectorInfo conn;
        conn.connectorId = kConnId;
        conn.name = "DP-1";
        conn.connected = true;
        conn.possibleCrtcsMask = 1u;
        conn.props.crtcId = kPropConnCrtcId;
        conn.props.maxBpc = kPropConnMaxBpc;
        conn.props.hdrOutputMetadata = kPropConnHdrMeta;
        conn.props.colorspace = kPropConnColorspace;
        conn.props.linkStatus = kPropConnLinkStatus;
        conn.hasLinkStatus = true;
        conn.hasMaxBpc = true;
        conn.minBpc = 8;
        conn.maxBpc = 12;
        conn.hdrCapable = true;
        conn.hdrSupportsPq = true;
        conn.hdrMaxLuminanceNits = 1000.0f;
        conn.hdrMaxFallNits = 500.0f;
        conn.hdrMinLuminanceNits = 0.05f;
        conn.defaultColorspaceValue = 0;
        conn.bt2020RgbColorspaceValue = 9;
        conn.hasBt2020RgbColorspace = true;
        KmsMode mode;
        mode.width = 1920;
        mode.height = 1080;
        mode.refreshMilliHz = 240000;
        mode.preferred = true;
        mode.raw.hdisplay = 1920;
        mode.raw.vdisplay = 1080;
        mode.raw.vrefresh = 240;
        conn.modes.push_back(mode);
        outConnectors.push_back(conn);

        auto makePlane = [](std::uint32_t pid, KmsPlaneType type, std::vector<DrmFormatModifier> fmts) {
            KmsPlaneInfo p;
            p.planeId = pid;
            p.possibleCrtcsMask = 1u;
            p.type = type;
            p.formats = std::move(fmts);
            p.props.fbId = kPropPlaneFbId;
            p.props.crtcId = kPropPlaneCrtcId;
            p.props.crtcX = kPropPlaneCrtcX;
            p.props.crtcY = kPropPlaneCrtcY;
            p.props.crtcW = kPropPlaneCrtcW;
            p.props.crtcH = kPropPlaneCrtcH;
            p.props.srcX = kPropPlaneSrcX;
            p.props.srcY = kPropPlaneSrcY;
            p.props.srcW = kPropPlaneSrcW;
            p.props.srcH = kPropPlaneSrcH;
            p.props.colorEncoding = kPropPlaneColorEncoding;
            p.props.colorRange = kPropPlaneColorRange;
            p.props.zpos = kPropPlaneZpos;
            p.colorEncodingBt601 = 0;
            p.colorEncodingBt709 = 1;
            p.colorEncodingBt2020 = 2;
            p.hasColorEncodingBt601 = true;
            p.hasColorEncodingBt709 = true;
            p.hasColorEncodingBt2020 = true;
            p.colorRangeLimited = 0;
            p.colorRangeFull = 1;
            p.hasColorRangeLimited = true;
            p.hasColorRangeFull = true;
            p.hasZpos = true;
            p.zposImmutable = false;
            p.zposMin = 0;
            p.zposMax = 4;
            return p;
        };

        outPlanes.push_back(makePlane(kPrimaryPlaneId, KmsPlaneType::Primary,
                                      {
                                          {DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR},
                                          {DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR},
                                          {DRM_FORMAT_XBGR2101010, DRM_FORMAT_MOD_LINEAR},
                                          {DRM_FORMAT_XRGB2101010, DRM_FORMAT_MOD_LINEAR},
                                      }));
        outPlanes.push_back(makePlane(kOverlayPlaneId, KmsPlaneType::Overlay,
                                      {
                                          {DRM_FORMAT_NV12, DRM_FORMAT_MOD_LINEAR},
                                          {DRM_FORMAT_P010, DRM_FORMAT_MOD_LINEAR},
                                          {DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR},
                                      }));
        return true;
    }

    // This mock does not keep the routing.
    std::uint32_t connectorCrtc(int /*drmFd*/, const KmsConnectorInfo& /*connector*/) override
    {
        return 0;
    }

    std::uint32_t planeCrtc(int /*drmFd*/, std::uint32_t /*planeId*/) override
    {
        return 0;
    }

    bool createPropertyBlob(int, const void* data, std::size_t length, std::uint32_t& outBlobId) override
    {
        outBlobId = nextBlobId++;
        const auto* b = static_cast<const std::uint8_t*>(data);
        liveBlobs[outBlobId] = std::vector<std::uint8_t>(b, b + length);
        return true;
    }

    bool destroyPropertyBlob(int, std::uint32_t blobId) override
    {
        return liveBlobs.erase(blobId) > 0;
    }

    int atomicCommit(int, std::span<const AtomicPropUpdate> updates, std::uint32_t flags, void*) override
    {
        commits.push_back(RecordedCommit{std::vector<AtomicPropUpdate>(updates.begin(), updates.end()), flags});
        if (failNextCommit && (flags & DRM_MODE_ATOMIC_TEST_ONLY) == 0) {
            failNextCommit = false;
            return -EINVAL;
        }
        if ((flags & DRM_MODE_PAGE_FLIP_EVENT) != 0 && (flags & DRM_MODE_ATOMIC_TEST_ONLY) == 0) {
            queuedFlips.push_back(KmsPageFlipEvent{kCrtcId, 1'000'000'000ULL, 1});
        }
        return 0;
    }

    bool primeFdToHandle(int, int, std::uint32_t& outHandle) override
    {
        outHandle = nextHandle++;
        return true;
    }

    bool closeBufferHandle(int, std::uint32_t) override
    {
        return true;
    }

    bool addFb2(int, std::uint32_t, std::uint32_t, std::uint32_t, const std::array<std::uint32_t, 4>&,
                const std::array<std::uint32_t, 4>&, const std::array<std::uint32_t, 4>&,
                const std::array<std::uint64_t, 4>&, bool, std::uint32_t& outFbId) override
    {
        outFbId = nextFbId++;
        return true;
    }

    bool removeFb(int, std::uint32_t) override
    {
        return true;
    }

    bool createDumbBuffer(int, std::uint32_t, std::uint32_t, std::uint32_t, KmsDumbBuffer&) override
    {
        return false;
    }

    void destroyDumbBuffer(int, KmsDumbBuffer&) override
    {
    }

    bool handleDrmEvents(int, std::vector<KmsPageFlipEvent>& outFlips) override
    {
        outFlips.swap(queuedFlips);
        queuedFlips.clear();
        return true;
    }
};

} // namespace

class Phase13bHdrColorYuvTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void colorMathAndEdidHdrMetadata();
    void wpColorManagementProtocol();
    void wpColorRepresentationProtocol();
    void hdrLinearCompositingAndToneMapping();
    void multiPlaneYuvDmabufRendering();
    void drmHdrMetadataOverlayPlanesAndScanoutGuard();
    void configAndOutputsIpcHdr();
};

void Phase13bHdrColorYuvTest::colorMathAndEdidHdrMetadata()
{
    // 1. Bradford primaries matrix preserves white (1, 1, 1) -> (1, 1, 1) and maps sRGB red into BT.2020 gamut.
    const auto srgbTo2020 = computePrimariesMatrixStd140(namedPrimariesCoords(ColorPrimaries::Srgb),
                                                         namedPrimariesCoords(ColorPrimaries::Bt2020));
    const float wR = srgbTo2020[0] + srgbTo2020[4] + srgbTo2020[8];
    const float wG = srgbTo2020[1] + srgbTo2020[5] + srgbTo2020[9];
    const float wB = srgbTo2020[2] + srgbTo2020[6] + srgbTo2020[10];
    QVERIFY(std::abs(wR - 1.0f) < 1e-3f);
    QVERIFY(std::abs(wG - 1.0f) < 1e-3f);
    QVERIFY(std::abs(wB - 1.0f) < 1e-3f);
    // Pure sRGB red has positive R (~0.6274), positive G (~0.0691), tiny B (~0.0164) in BT.2020.
    QVERIFY(std::abs(srgbTo2020[0] - 0.6274f) < 0.01f);
    QVERIFY(std::abs(srgbTo2020[1] - 0.0691f) < 0.01f);
    QVERIFY(std::abs(srgbTo2020[2] - 0.0164f) < 0.01f);

    // 2. Direct scanout color matching guard.
    const ColorImageDescription sdr = makeDefaultSdrImageDescription(200.0f, 1);
    const ColorImageDescription hdr = makeHdrPqImageDescription(1000.0f, 500.0f, 0.05f, 200.0f, 2);
    QVERIFY(sdr.matchesForDirectScanout(makeDefaultSdrImageDescription(120.0f, 3)));
    QVERIFY(hdr.matchesForDirectScanout(makeHdrPqImageDescription(600.0f, 300.0f, 0.01f, 200.0f, 4)));
    QVERIFY(!sdr.matchesForDirectScanout(hdr));
    QVERIFY(!hdr.matchesForDirectScanout(sdr));

    // 3. CTA-861.3 EDID HDR Static Metadata Data Block parsing.
    std::array<std::uint8_t, 256> edid{};
    const std::uint8_t hdrMagic[8] = {0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};
    std::memcpy(edid.data(), hdrMagic, 8);
    edid[8] = 0x4C;
    edid[9] = 0x2D; // SAM
    edid[126] = 1; // 1 CTA extension block
    // CTA-861.3 block at byte 128.
    std::uint8_t* cta = edid.data() + 128;
    cta[0] = 0x02; // CTA tag
    cta[1] = 0x03; // Revision 3
    cta[2] = 12; // DTD offset -> 8 bytes of data blocks at bytes 4..11
    // Extended Tag (0x07 << 5 | len=6) + tag 0x06 (HDR Static Metadata)
    cta[4] = static_cast<std::uint8_t>((0x07u << 5) | 6u);
    cta[5] = 0x06; // HDR Static Metadata Data Block
    cta[6] = (1u << 2) | (1u << 3); // ST.2084 PQ + HLG
    cta[7] = 0x01; // Static Metadata Type 1
    cta[8] = 138; // ~997 nits (50 * 2^(138/32))
    cta[9] = 106; // ~497 nits
    cta[10] = 18; // ~0.05 nits

    const EdidMetadata parsed = parseEdidMetadata(edid);
    QVERIFY(parsed.valid);
    QVERIFY(parsed.hdrCapable);
    QVERIFY(parsed.hdrSupportsPq);
    QVERIFY(parsed.hdrSupportsHlg);
    QVERIFY(parsed.hdrMaxLuminanceNits > 950.0f && parsed.hdrMaxLuminanceNits < 1050.0f);
    QVERIFY(parsed.hdrMaxFallNits > 450.0f && parsed.hdrMaxFallNits < 550.0f);
    QVERIFY(parsed.hdrMinLuminanceNits > 0.01f && parsed.hdrMinLuminanceNits < 0.2f);

    // 4. Linux DRM hdr_output_metadata blob payload.
    const hdr_output_metadata blob = buildHdrOutputMetadataBlob(hdr);
    QCOMPARE(blob.metadata_type, 0u);
    QCOMPARE(blob.hdmi_metadata_type1.eotf, 2u); // ST.2084 PQ
    QCOMPARE(blob.hdmi_metadata_type1.display_primaries[0].x, 35400u); // 0.708 * 50000
    QCOMPARE(blob.hdmi_metadata_type1.max_display_mastering_luminance, 1000u);
    QCOMPARE(blob.hdmi_metadata_type1.max_cll, 1000u);
    QCOMPARE(blob.hdmi_metadata_type1.max_fall, 500u);
}

void Phase13bHdrColorYuvTest::wpColorManagementProtocol()
{
#ifndef PHOSPHOR_HAVE_COLOR_MANAGEMENT
    QSKIP("color-management-v1 protocol not available");
#else
    ScopedRuntimeDir rt;
    QVERIFY(rt.isValid());

    OutputSpec spec;
    spec.name = "HEADLESS-1";
    spec.width = 640;
    spec.height = 480;
    spec.hdrCapable = true;
    spec.hdrMaxLuminanceNits = 1000.0f;
    spec.hdrMaxFallNits = 500.0f;
    spec.hdrMinLuminanceNits = 0.05f;

    Compositor comp;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec})));
    QVERIFY(!comp.outputs().ids().empty());
    const OutputId outId = comp.outputs().ids().front();

    TestClient client;
    QVERIFY(client.connect(comp));
    QVERIFY(client.colorMgr != nullptr);
    QVERIFY(client.cmDone);
    QVERIFY(!client.cmIntents.empty());
    QVERIFY(!client.cmFeatures.empty());
    QVERIFY(!client.cmTfs.empty());
    QVERIFY(!client.cmPrimaries.empty());

    // 1. Output image description + get_information + image_description_changed on HDR toggle.
    wp_color_management_output_v1* cmOut = wp_color_manager_v1_get_output(client.colorMgr, client.output);
    int outChangedCount = 0;
    static constexpr struct wp_color_management_output_v1_listener kOutListener = {
        .image_description_changed =
            [](void* d, wp_color_management_output_v1*) {
                ++(*static_cast<int*>(d));
            },
    };
    wp_color_management_output_v1_add_listener(cmOut, &kOutListener, &outChangedCount);

    struct DescRecv
    {
        std::uint32_t identity = 0;
        bool ready = false;
        bool failed = false;
        std::uint32_t failCause = 0;
    };
    static constexpr struct wp_image_description_v1_listener kDescListener = {
        .failed =
            [](void* d, wp_image_description_v1*, std::uint32_t cause, const char*) {
                auto* r = static_cast<DescRecv*>(d);
                r->failed = true;
                r->failCause = cause;
            },
        .ready =
            [](void* d, wp_image_description_v1*, std::uint32_t id) {
                auto* r = static_cast<DescRecv*>(d);
                r->ready = true;
                r->identity = id;
            },
#ifdef WP_IMAGE_DESCRIPTION_V1_READY2_SINCE_VERSION
        .ready2 = [](void*, wp_image_description_v1*, std::uint32_t, std::uint32_t) { },
#endif
    };

    wp_image_description_v1* outDesc = wp_color_management_output_v1_get_image_description(cmOut);
    DescRecv outRecv{};
    wp_image_description_v1_add_listener(outDesc, &kDescListener, &outRecv);
    pumpDisplay(comp, client.display);
    QVERIFY(outRecv.ready);
    QVERIFY(outRecv.identity != 0);

    struct InfoRecv
    {
        std::uint32_t namedPrim = 0;
        std::uint32_t namedTf = 0;
        std::uint32_t refLum = 0;
        bool done = false;
    } infoRecv{};
    static constexpr struct wp_image_description_info_v1_listener kInfoListener = {
        .done =
            [](void* d, wp_image_description_info_v1*) {
                static_cast<InfoRecv*>(d)->done = true;
            },
        .icc_file =
            [](void*, wp_image_description_info_v1*, std::int32_t fd, std::uint32_t) {
                ::close(fd);
            },
        .primaries = [](void*, wp_image_description_info_v1*, std::int32_t, std::int32_t, std::int32_t, std::int32_t,
                        std::int32_t, std::int32_t, std::int32_t, std::int32_t) { },
        .primaries_named =
            [](void* d, wp_image_description_info_v1*, std::uint32_t p) {
                static_cast<InfoRecv*>(d)->namedPrim = p;
            },
        .tf_power = [](void*, wp_image_description_info_v1*, std::uint32_t) { },
        .tf_named =
            [](void* d, wp_image_description_info_v1*, std::uint32_t tf) {
                static_cast<InfoRecv*>(d)->namedTf = tf;
            },
        .luminances =
            [](void* d, wp_image_description_info_v1*, std::uint32_t, std::uint32_t, std::uint32_t ref) {
                static_cast<InfoRecv*>(d)->refLum = ref;
            },
        .target_primaries = [](void*, wp_image_description_info_v1*, std::int32_t, std::int32_t, std::int32_t,
                               std::int32_t, std::int32_t, std::int32_t, std::int32_t, std::int32_t) { },
        .target_luminance = [](void*, wp_image_description_info_v1*, std::uint32_t, std::uint32_t) { },
        .target_max_cll = [](void*, wp_image_description_info_v1*, std::uint32_t) { },
        .target_max_fall = [](void*, wp_image_description_info_v1*, std::uint32_t) { },
    };
    wp_image_description_info_v1* info = wp_image_description_v1_get_information(outDesc);
    wp_image_description_info_v1_add_listener(info, &kInfoListener, &infoRecv);
    pumpDisplay(comp, client.display);
    QVERIFY(infoRecv.done);
    QCOMPARE(infoRecv.namedPrim, static_cast<std::uint32_t>(WP_COLOR_MANAGER_V1_PRIMARIES_SRGB));
    QCOMPARE(infoRecv.namedTf, static_cast<std::uint32_t>(WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB));
    QCOMPARE(infoRecv.refLum, 200u);
    wp_image_description_info_v1_destroy(info);
    wp_image_description_v1_destroy(outDesc);

    // 2. Surface feedback + preferred_changed on HDR enable.
    wl_surface* surf = wl_compositor_create_surface(client.compositor);
    wp_color_management_surface_feedback_v1* fb = wp_color_manager_v1_get_surface_feedback(client.colorMgr, surf);
    std::uint32_t preferredId = 0;
    static constexpr struct wp_color_management_surface_feedback_v1_listener kFbListener = {
        .preferred_changed =
            [](void* d, wp_color_management_surface_feedback_v1*, std::uint32_t id) {
                *static_cast<std::uint32_t*>(d) = id;
            },
#ifdef WP_COLOR_MANAGEMENT_SURFACE_FEEDBACK_V1_PREFERRED_CHANGED2_SINCE_VERSION
        .preferred_changed2 = [](void*, wp_color_management_surface_feedback_v1*, std::uint32_t, std::uint32_t) { },
#endif
    };
    wp_color_management_surface_feedback_v1_add_listener(fb, &kFbListener, &preferredId);
    pumpDisplay(comp, client.display);

    QVERIFY(comp.setOutputHdr(outId, true));
    pumpDisplay(comp, client.display);
    QCOMPARE(outChangedCount, 1);
    QVERIFY(preferredId != 0);

    wp_image_description_v1* prefDesc = wp_color_management_surface_feedback_v1_get_preferred_parametric(fb);
    DescRecv prefRecv{};
    wp_image_description_v1_add_listener(prefDesc, &kDescListener, &prefRecv);
    pumpDisplay(comp, client.display);
    QVERIFY(prefRecv.ready);
    QCOMPARE(prefRecv.identity, preferredId);

    InfoRecv hdrInfo{};
    wp_image_description_info_v1* hdrInfoObj = wp_image_description_v1_get_information(prefDesc);
    wp_image_description_info_v1_add_listener(hdrInfoObj, &kInfoListener, &hdrInfo);
    pumpDisplay(comp, client.display);
    QVERIFY(hdrInfo.done);
    QCOMPARE(hdrInfo.namedPrim, static_cast<std::uint32_t>(WP_COLOR_MANAGER_V1_PRIMARIES_BT2020));
    QCOMPARE(hdrInfo.namedTf, static_cast<std::uint32_t>(WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ));
    wp_image_description_info_v1_destroy(hdrInfoObj);
    wp_image_description_v1_destroy(prefDesc);

    // 3. Parametric creator -> set_image_description on surface -> double-buffered commit.
    wp_image_description_creator_params_v1* params = wp_color_manager_v1_create_parametric_creator(client.colorMgr);
    wp_image_description_creator_params_v1_set_primaries_named(params, WP_COLOR_MANAGER_V1_PRIMARIES_BT2020);
    wp_image_description_creator_params_v1_set_tf_named(params, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ);
    wp_image_description_creator_params_v1_set_max_cll(params, 1000);
    wp_image_description_creator_params_v1_set_max_fall(params, 400);
    wp_image_description_v1* pqDesc = wp_image_description_creator_params_v1_create(params);
    DescRecv pqRecv{};
    wp_image_description_v1_add_listener(pqDesc, &kDescListener, &pqRecv);
    pumpDisplay(comp, client.display);
    QVERIFY(pqRecv.ready);

    wp_color_management_surface_v1* cmSurf = wp_color_manager_v1_get_surface(client.colorMgr, surf);
    wp_color_management_surface_v1_set_image_description(cmSurf, pqDesc, WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL);
    wl_surface_commit(surf);
    pumpDisplay(comp, client.display);

    QVERIFY(!comp.surfaces().ids().empty());
    const SurfaceId sid = comp.surfaces().ids().front();
    const SurfaceHot* sh = comp.surfaces().hot(sid);
    QVERIFY(sh != nullptr);
    QVERIFY(sh->committed.hasColorDescription);
    QCOMPARE(sh->committed.colorDescription.primaries, ColorPrimaries::Bt2020);
    QCOMPARE(sh->committed.colorDescription.transfer, TransferFunction::St2084Pq);
    QCOMPARE(sh->committed.colorDescription.maxCll, 1000u);
    QCOMPARE(sh->committed.colorDescription.maxFall, 400u);

    // Regression: ST.2084 PQ ignores max_lum in set_luminances in BOTH request orders.
    {
        wp_image_description_creator_params_v1* p1 = wp_color_manager_v1_create_parametric_creator(client.colorMgr);
        wp_image_description_creator_params_v1_set_tf_named(p1, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ);
        wp_image_description_creator_params_v1_set_primaries_named(p1, WP_COLOR_MANAGER_V1_PRIMARIES_BT2020);
        wp_image_description_creator_params_v1_set_luminances(p1, 50, 0, 203);
        wp_image_description_v1* d1 = wp_image_description_creator_params_v1_create(p1);
        DescRecv r1{};
        wp_image_description_v1_add_listener(d1, &kDescListener, &r1);

        wp_image_description_creator_params_v1* p2 = wp_color_manager_v1_create_parametric_creator(client.colorMgr);
        wp_image_description_creator_params_v1_set_luminances(p2, 50, 0, 203);
        wp_image_description_creator_params_v1_set_tf_named(p2, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ);
        wp_image_description_creator_params_v1_set_primaries_named(p2, WP_COLOR_MANAGER_V1_PRIMARIES_BT2020);
        wp_image_description_v1* d2 = wp_image_description_creator_params_v1_create(p2);
        DescRecv r2{};
        wp_image_description_v1_add_listener(d2, &kDescListener, &r2);

        pumpDisplay(comp, client.display);
        QVERIFY(r1.ready);
        QVERIFY(r2.ready);
        QCOMPARE(wl_display_get_error(client.display), 0);
        wp_image_description_v1_destroy(d2);
        wp_image_description_v1_destroy(d1);
    }

    // Regression: idempotent setOutputHdr must not emit spurious image_description_changed or preferred_changed.
    {
        const int beforeOutChanged = outChangedCount;
        const std::uint32_t beforeFbId = preferredId;
        const bool curHdr = comp.outputs().hot(outId)->hdrEnabled;
        QVERIFY(comp.setOutputHdr(outId, curHdr));
        pumpDisplay(comp, client.display);
        QCOMPARE(outChangedCount, beforeOutChanged);
        QCOMPARE(preferredId, beforeFbId);
    }

    // Regression: removing an HDR output must notify surface feedback with the SDR fallback identity.
    {
        QVERIFY(comp.setOutputHdr(outId, true));
        pumpDisplay(comp, client.display);
        const std::uint32_t hdrPrefId = preferredId;
        QVERIFY(comp.removeOutput(outId));
        pumpDisplay(comp, client.display);
        QVERIFY(preferredId != 0);
        QVERIFY(preferredId != hdrPrefId);
    }

    // Degenerate custom primaries fail gracefully with UNSUPPORTED (not a protocol error).
    wp_image_description_creator_params_v1* badParams = wp_color_manager_v1_create_parametric_creator(client.colorMgr);
    wp_image_description_creator_params_v1_set_tf_named(badParams, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_SRGB);
    wp_image_description_creator_params_v1_set_primaries(badParams, 0, 0, 0, 0, 0, 0, 0, 0);
    wp_image_description_v1* badDesc = wp_image_description_creator_params_v1_create(badParams);
    DescRecv badRecv{};
    wp_image_description_v1_add_listener(badDesc, &kDescListener, &badRecv);
    pumpDisplay(comp, client.display);
    QVERIFY(badRecv.failed);
    QCOMPARE(badRecv.failCause, static_cast<std::uint32_t>(WP_IMAGE_DESCRIPTION_V1_CAUSE_UNSUPPORTED));
    QCOMPARE(wl_display_get_error(client.display), 0);

    wp_image_description_v1_destroy(badDesc);
    wp_image_description_v1_destroy(pqDesc);
    wp_color_management_surface_v1_destroy(cmSurf);
    wp_color_management_surface_feedback_v1_destroy(fb);
    wp_color_management_output_v1_destroy(cmOut);
    wl_surface_destroy(surf);
    pumpDisplay(comp, client.display);
    QCOMPARE(wl_display_get_error(client.display), 0);

    // 4. Protocol error check: duplicate wp_color_management_surface_v1 raises SURFACE_EXISTS.
    {
        TestClient errClient;
        QVERIFY(errClient.connect(comp));
        QVERIFY(errClient.colorMgr != nullptr);
        wl_surface* es = wl_compositor_create_surface(errClient.compositor);
        wp_color_management_surface_v1* s1 = wp_color_manager_v1_get_surface(errClient.colorMgr, es);
        wp_color_management_surface_v1* s2 = wp_color_manager_v1_get_surface(errClient.colorMgr, es);
        pumpDisplay(comp, errClient.display);
        const wl_interface* errIface = nullptr;
        const std::uint32_t errCode = wl_display_get_protocol_error(errClient.display, &errIface, nullptr);
        QVERIFY(errIface != nullptr);
        QCOMPARE(errCode, static_cast<std::uint32_t>(WP_COLOR_MANAGER_V1_ERROR_SURFACE_EXISTS));
        wp_color_management_surface_v1_destroy(s2);
        wp_color_management_surface_v1_destroy(s1);
        wl_surface_destroy(es);
    }

    // 5. Protocol error check: create_icc_creator raises UNSUPPORTED_FEATURE.
    {
        TestClient errClient;
        QVERIFY(errClient.connect(comp));
        QVERIFY(errClient.colorMgr != nullptr);
        wp_image_description_creator_icc_v1* icc = wp_color_manager_v1_create_icc_creator(errClient.colorMgr);
        pumpDisplay(comp, errClient.display);
        const wl_interface* errIface = nullptr;
        const std::uint32_t errCode = wl_display_get_protocol_error(errClient.display, &errIface, nullptr);
        QVERIFY(errIface != nullptr);
        QCOMPARE(errCode, static_cast<std::uint32_t>(WP_COLOR_MANAGER_V1_ERROR_UNSUPPORTED_FEATURE));
        wp_image_description_creator_icc_v1_destroy(icc);
    }

    client.disconnect();
    comp.shutdown();
#endif
}

void Phase13bHdrColorYuvTest::wpColorRepresentationProtocol()
{
#ifndef PHOSPHOR_HAVE_COLOR_REPRESENTATION
    QSKIP("color-representation-v1 protocol not available");
#else
    ScopedRuntimeDir rt;
    QVERIFY(rt.isValid());

    OutputSpec spec;
    spec.name = "HEADLESS-1";
    spec.width = 640;
    spec.height = 480;

    Compositor comp;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec})));

    TestClient client;
    QVERIFY(client.connect(comp));
    QVERIFY(client.colorRepMgr != nullptr);
    QVERIFY(client.crDone);
    QVERIFY(client.crAlphaModes.size() == 3);
    QVERIFY(client.crCoeffRanges.size() >= 7);

    // Valid straight alpha + identity/full on an RGB SHM buffer.
    wl_surface* surf = wl_compositor_create_surface(client.compositor);
    wp_color_representation_surface_v1* crSurf =
        wp_color_representation_manager_v1_get_surface(client.colorRepMgr, surf);
    wp_color_representation_surface_v1_set_alpha_mode(crSurf, WP_COLOR_REPRESENTATION_SURFACE_V1_ALPHA_MODE_STRAIGHT);
    wp_color_representation_surface_v1_set_coefficients_and_range(
        crSurf, WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_IDENTITY,
        WP_COLOR_REPRESENTATION_SURFACE_V1_RANGE_FULL);
    ClientShmBuf shmBuf;
    QVERIFY(shmBuf.create(client.shm, 32, 32, 0x80FF0000u));
    wl_surface_attach(surf, shmBuf.buffer, 0, 0);
    wl_surface_commit(surf);
    pumpDisplay(comp, client.display);
    QCOMPARE(wl_display_get_error(client.display), 0);

    QVERIFY(!comp.surfaces().ids().empty());
    const SurfaceId sid = comp.surfaces().ids().front();
    const SurfaceHot* sh = comp.surfaces().hot(sid);
    QVERIFY(sh != nullptr);
    QCOMPARE(sh->committed.colorRepresentation.alphaMode, AlphaMode::Straight);
    QCOMPARE(sh->committed.colorRepresentation.coefficients, YuvCoefficients::Identity);

    wp_color_representation_surface_v1_destroy(crSurf);
    wl_surface_destroy(surf);
    pumpDisplay(comp, client.display);
    QCOMPARE(wl_display_get_error(client.display), 0);

    // Protocol error: committing YUV coefficients (BT.709) on an RGB SHM buffer raises PIXEL_FORMAT.
    {
        TestClient errClient;
        QVERIFY(errClient.connect(comp));
        QVERIFY(errClient.colorRepMgr != nullptr);
        wl_surface* es = wl_compositor_create_surface(errClient.compositor);
        wp_color_representation_surface_v1* ecr =
            wp_color_representation_manager_v1_get_surface(errClient.colorRepMgr, es);
        wp_color_representation_surface_v1_set_coefficients_and_range(
            ecr, WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_BT709,
            WP_COLOR_REPRESENTATION_SURFACE_V1_RANGE_LIMITED);
        ClientShmBuf rgbBuf;
        QVERIFY(rgbBuf.create(errClient.shm, 16, 16, 0xFFFFFFFFu));
        wl_surface_attach(es, rgbBuf.buffer, 0, 0);
        wl_surface_commit(es);
        pumpDisplay(comp, errClient.display);
        const wl_interface* errIface = nullptr;
        const std::uint32_t errCode = wl_display_get_protocol_error(errClient.display, &errIface, nullptr);
        QVERIFY(errIface != nullptr);
        QCOMPARE(errCode, static_cast<std::uint32_t>(WP_COLOR_REPRESENTATION_SURFACE_V1_ERROR_PIXEL_FORMAT));
        wp_color_representation_surface_v1_destroy(ecr);
        wl_surface_destroy(es);
    }

    // Regression: split RGB attach + BT.709 across two synchronized subsurface commits must still
    // trigger PIXEL_FORMAT when the queued commits apply on parent commit.
    {
        TestClient qClient;
        QVERIFY(qClient.connect(comp));
        QVERIFY(qClient.subcompositor != nullptr);
        QVERIFY(qClient.colorRepMgr != nullptr);
        wl_surface* parent = wl_compositor_create_surface(qClient.compositor);
        wl_surface* child = wl_compositor_create_surface(qClient.compositor);
        wl_subsurface* sub = wl_subcompositor_get_subsurface(qClient.subcompositor, child, parent);
        wl_subsurface_set_sync(sub);
        wp_color_representation_surface_v1* ccr =
            wp_color_representation_manager_v1_get_surface(qClient.colorRepMgr, child);
        ClientShmBuf qBuf;
        QVERIFY(qBuf.create(qClient.shm, 16, 16, 0xFFFFFFFFu));
        // Commit 1 (queued behind parent): attach RGB buffer.
        wl_surface_attach(child, qBuf.buffer, 0, 0);
        wl_surface_commit(child);
        // Commit 2 (queued behind Commit 1): set YUV coefficients without re-attaching buffer.
        wp_color_representation_surface_v1_set_coefficients_and_range(
            ccr, WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_BT709,
            WP_COLOR_REPRESENTATION_SURFACE_V1_RANGE_LIMITED);
        wl_surface_commit(child);
        pumpDisplay(comp, qClient.display);
        QCOMPARE(wl_display_get_error(qClient.display), 0);
        // Parent commit unlocks both commits -> Commit 2 fails PIXEL_FORMAT against Commit 1's RGB buffer.
        wl_surface_commit(parent);
        pumpDisplay(comp, qClient.display);
        const wl_interface* errIface = nullptr;
        const std::uint32_t errCode = wl_display_get_protocol_error(qClient.display, &errIface, nullptr);
        QVERIFY(errIface != nullptr);
        QCOMPARE(errCode, static_cast<std::uint32_t>(WP_COLOR_REPRESENTATION_SURFACE_V1_ERROR_PIXEL_FORMAT));
        wp_color_representation_surface_v1_destroy(ccr);
        wl_subsurface_destroy(sub);
        wl_surface_destroy(child);
        wl_surface_destroy(parent);
    }

    shmBuf.reset();
    client.disconnect();
    comp.shutdown();
#endif
}

void Phase13bHdrColorYuvTest::hdrLinearCompositingAndToneMapping()
{
#ifndef PHOSPHOR_HAVE_COLOR_MANAGEMENT
    QSKIP("color-management-v1 protocol not available");
#else
    ScopedRuntimeDir rt;
    QVERIFY(rt.isValid());

    OutputSpec spec;
    spec.name = "HEADLESS-HDR";
    spec.width = 160;
    spec.height = 120;
    spec.hdrCapable = true;
    spec.hdrMaxLuminanceNits = 1000.0f;
    spec.hdrMaxFallNits = 500.0f;
    spec.hdrMinLuminanceNits = 0.05f;

    Compositor comp;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec})));
    QVERIFY(!comp.outputs().ids().empty());
    const OutputId outId = comp.outputs().ids().front();

    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true, /*requireDmabuf=*/false)) {
        QSKIP("Vulkan device unavailable");
    }
    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    renderer.attachCompositor(comp);
    auto detachGuard = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
    });
    renderer.onOutputAdded(outId, spec.width, spec.height);

    TestClient client;
    QVERIFY(client.connect(comp));
    QVERIFY(client.xdgWmBase != nullptr);
    QVERIFY(client.colorMgr != nullptr);

    // Create an xdg_toplevel surface carrying ST.2084 PQ BT.2020 HDR content.
    wl_surface* surf = wl_compositor_create_surface(client.compositor);
    xdg_surface* xsurf = xdg_wm_base_get_xdg_surface(client.xdgWmBase, surf);
    xdg_toplevel* xtop = xdg_surface_get_toplevel(xsurf);
    bool configured = false;
    static constexpr struct xdg_surface_listener kXsurfListener = {
        .configure =
            [](void* d, xdg_surface* xs, std::uint32_t serial) {
                xdg_surface_ack_configure(xs, serial);
                *static_cast<bool*>(d) = true;
            },
    };
    xdg_surface_add_listener(xsurf, &kXsurfListener, &configured);
    wl_surface_commit(surf);
    pumpDisplay(comp, client.display);
    QVERIFY(configured);

    // Attach PQ BT.2020 image description (max=1000 nits, ref=203 nits).
    wp_image_description_creator_params_v1* params = wp_color_manager_v1_create_parametric_creator(client.colorMgr);
    wp_image_description_creator_params_v1_set_primaries_named(params, WP_COLOR_MANAGER_V1_PRIMARIES_BT2020);
    wp_image_description_creator_params_v1_set_tf_named(params, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ);
    wp_image_description_v1* pqDesc = wp_image_description_creator_params_v1_create(params);
    wp_color_management_surface_v1* cmSurf = wp_color_manager_v1_get_surface(client.colorMgr, surf);
    pumpDisplay(comp, client.display);
    wp_color_management_surface_v1_set_image_description(cmSurf, pqDesc, WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL);

    // Create a 3-band PQ SHM image: left=PQ 100 nits (~0.508 -> 130), mid=PQ 400 nits (~0.653 -> 167), right=PQ 1000
    // nits (~0.752 -> 192).
    ClientShmBuf pqBuf;
    QVERIFY(pqBuf.create(client.shm, 120, 80, 0xFF000000u));
    auto* px = static_cast<std::uint32_t*>(pqBuf.mapped);
    for (int y = 0; y < 80; ++y) {
        for (int x = 0; x < 120; ++x) {
            const std::uint8_t v = (x < 40) ? 130u : ((x < 80) ? 167u : 192u);
            px[y * 120 + x] = 0xFF000000u | (std::uint32_t{v} << 16) | (std::uint32_t{v} << 8) | v;
        }
    }
    wl_surface_attach(surf, pqBuf.buffer, 0, 0);
    wl_surface_damage_buffer(surf, 0, 0, 120, 80);
    wl_surface_commit(surf);
    pumpDisplay(comp, client.display);

    // Place view at (0, 0) for deterministic sampling.
    QVERIFY(!comp.views().ids().empty());
    const ViewId vid = comp.views().ids().front();
    comp.setViewGeometry(vid, RectI{0, 0, 120, 80});
    comp.damageAllOutputs();

    // 1. SDR output: PQ HDR surface must run color_quad.frag with HDR->SDR tone mapping.
    renderer.renderFrame(comp, 16, /*forceRenderAll=*/true);
    QVERIFY(renderer.stats().colorManagedDraws > 0);
    QCOMPARE(renderer.stats().hdrFramesRendered, 0ULL);

    QImage sdrImg;
    QVERIFY(renderer.captureOutput(comp, outId, sdrImg));
    QCOMPARE(sdrImg.width(), 160);
    QCOMPARE(sdrImg.height(), 120);
    const int lumLow = qRed(sdrImg.pixel(20, 40));
    const int lumMid = qRed(sdrImg.pixel(60, 40));
    const int lumHigh = qRed(sdrImg.pixel(100, 40));
    // Tone mapping preserves strict monotonic brightness without clipping mid and high together.
    QVERIFY2(
        lumLow > 80 && lumLow < lumMid && lumMid < lumHigh && lumHigh <= 255,
        qPrintable(
            QStringLiteral("Unexpected HDR->SDR tone-mapped luma: %1, %2, %3").arg(lumLow).arg(lumMid).arg(lumHigh)));

    // 2. Enable HDR on the output: compositing switches to RGBA16F linear + hdr_encode pass.
    QVERIFY(comp.setOutputHdr(outId, true));
    renderer.renderFrame(comp, 32, /*forceRenderAll=*/true);
    QVERIFY(renderer.stats().hdrFramesRendered > 0);

    QImage hdrSwapImg;
    QVERIFY(renderer.captureOutput(comp, outId, hdrSwapImg));
    const int pqLow = qRed(hdrSwapImg.pixel(20, 40));
    const int pqMid = qRed(hdrSwapImg.pixel(60, 40));
    const int pqHigh = qRed(hdrSwapImg.pixel(100, 40));
    // PQ-encoded output preserves monotonic luminance ordering through the RGBA16F + hdr_encode pipeline.
    QVERIFY2(pqLow > 90 && pqLow < pqMid && pqMid < pqHigh,
             qPrintable(QStringLiteral("Unexpected HDR PQ output luma: %1, %2, %3").arg(pqLow).arg(pqMid).arg(pqHigh)));

    // 3. Verify ext_image_copy_capture_v1 capture hook on an HDR output runs hdr_encode SDR tone-mapping
    //    (producing SDR sRGB values rather than raw PQ swapchain bytes).
    std::vector<std::uint8_t> capRgba(static_cast<std::size_t>(spec.width) * static_cast<std::size_t>(spec.height) * 4u,
                                      0u);
    QVERIFY(comp.imageCaptureHooks().captureOutputRgba != nullptr);
    QVERIFY(comp.imageCaptureHooks().captureOutputRgba(comp.imageCaptureHooks().userData, outId,
                                                       /*paintCursors=*/false, capRgba.data(), spec.width, spec.height,
                                                       spec.width * 4));
    const auto capRedAt = [&](int x, int y) {
        return static_cast<int>(
            capRgba[(static_cast<std::size_t>(y) * static_cast<std::size_t>(spec.width) + static_cast<std::size_t>(x))
                    * 4u]);
    };
    const int capLow = capRedAt(20, 40);
    const int capMid = capRedAt(60, 40);
    const int capHigh = capRedAt(100, 40);
    // The middle and the high gray are above the white of SDR content, which is 255 in a capture. So both are white.
    QVERIFY2(capLow > 80 && capLow < capMid && capMid == 255 && capHigh == 255,
             qPrintable(
                 QStringLiteral("Unexpected HDR->SDR capture luma: %1, %2, %3").arg(capLow).arg(capMid).arg(capHigh)));

    QCOMPARE(gpu.validationErrorCount(), 0ULL);

    wp_color_management_surface_v1_destroy(cmSurf);
    wp_image_description_v1_destroy(pqDesc);
    xdg_toplevel_destroy(xtop);
    xdg_surface_destroy(xsurf);
    wl_surface_destroy(surf);
    pumpDisplay(comp, client.display);
    pqBuf.reset();
    client.disconnect();
    renderer.detachCompositor(comp);
    renderer.shutdown();
    gpu.shutdown();
    comp.shutdown();
#endif
}

void Phase13bHdrColorYuvTest::multiPlaneYuvDmabufRendering()
{
    ScopedRuntimeDir rt;
    QVERIFY(rt.isValid());

    OutputSpec spec;
    spec.name = "HEADLESS-YUV";
    spec.width = 128;
    spec.height = 128;

    Compositor comp;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{spec})));
    QVERIFY(!comp.outputs().ids().empty());
    const OutputId outId = comp.outputs().ids().front();

    GpuDevice gpu;
    if (!gpu.initVulkan(/*enableValidation=*/true, /*requireDmabuf=*/true) || !gpu.canImportDmabuf()
        || !gpu.canExportDmabuf()) {
        QSKIP("Vulkan dma-buf import/export unavailable");
    }
    Renderer renderer;
    QVERIFY(renderer.init(&gpu));
    renderer.attachCompositor(comp);
    auto detachGuard = qScopeGuard([&]() {
        renderer.detachCompositor(comp);
    });
    renderer.onOutputAdded(outId, spec.width, spec.height);

    // Verify NV12 and P010 are advertised by ClientDmabufPool when supported.
    const auto formats = renderer.dmabufPool().queryImportableFormats();
    const bool hasNv12 = std::any_of(formats.begin(), formats.end(), [](const DrmFormatModifier& fm) {
        return fm.drmFormat == DRM_FORMAT_NV12 && fm.modifier == DRM_FORMAT_MOD_LINEAR;
    });
    const bool hasP010 = std::any_of(formats.begin(), formats.end(), [](const DrmFormatModifier& fm) {
        return fm.drmFormat == DRM_FORMAT_P010 && fm.modifier == DRM_FORMAT_MOD_LINEAR;
    });
    if (!hasNv12) {
        QSKIP("Vulkan linear R8/RG8 dma-buf import not supported on this device");
    }

    TestClient client;
    QVERIFY(client.connect(comp));
    QVERIFY(client.dmabuf != nullptr);
    QVERIFY(client.xdgWmBase != nullptr);
#ifdef PHOSPHOR_HAVE_COLOR_REPRESENTATION
    QVERIFY(client.colorRepMgr != nullptr);
#endif

    // Allocate a 64x64 NV12 buffer representing BT.709 limited-range pure green (R=0, G=1, B=0):
    // Y = 16 + round(219 * 0.7152) = 173, Cb = 128 - round(112 * 0.7152 / 0.9278) = 42, Cr = 128 - round(112 * 0.7152 /
    // 0.7874) = 26.
    ExportedPlaneDmabuf yPlane;
    ExportedPlaneDmabuf uvPlane;
    QVERIFY(createVulkanLinearPlane(
        gpu, 64, 64, VK_FORMAT_R8_UNORM,
        [](std::uint8_t* row, std::int32_t) {
            std::memset(row, 173, 64);
        },
        yPlane));
    QVERIFY(createVulkanLinearPlane(
        gpu, 32, 32, VK_FORMAT_R8G8_UNORM,
        [](std::uint8_t* row, std::int32_t) {
            for (int x = 0; x < 32; ++x) {
                row[x * 2 + 0] = 42;
                row[x * 2 + 1] = 26;
            }
        },
        uvPlane));

    zwp_linux_buffer_params_v1* params = zwp_linux_dmabuf_v1_create_params(client.dmabuf);
    const std::uint32_t modHi = static_cast<std::uint32_t>(DRM_FORMAT_MOD_LINEAR >> 32);
    const std::uint32_t modLo = static_cast<std::uint32_t>(DRM_FORMAT_MOD_LINEAR & 0xFFFFFFFFu);
    zwp_linux_buffer_params_v1_add(params, yPlane.fd, 0, yPlane.offset, yPlane.stride, modHi, modLo);
    zwp_linux_buffer_params_v1_add(params, uvPlane.fd, 1, uvPlane.offset, uvPlane.stride, modHi, modLo);
    wl_buffer* nv12Buf = zwp_linux_buffer_params_v1_create_immed(params, 64, 64, DRM_FORMAT_NV12, 0);
    zwp_linux_buffer_params_v1_destroy(params);
    QVERIFY(nv12Buf != nullptr);

    wl_surface* surf = wl_compositor_create_surface(client.compositor);
    xdg_surface* xsurf = xdg_wm_base_get_xdg_surface(client.xdgWmBase, surf);
    xdg_toplevel* xtop = xdg_surface_get_toplevel(xsurf);
    bool configured = false;
    static constexpr struct xdg_surface_listener kXsurfListener = {
        .configure =
            [](void* d, xdg_surface* xs, std::uint32_t serial) {
                xdg_surface_ack_configure(xs, serial);
                *static_cast<bool*>(d) = true;
            },
    };
    xdg_surface_add_listener(xsurf, &kXsurfListener, &configured);
    wl_surface_commit(surf);
    pumpDisplay(comp, client.display);
    QVERIFY(configured);

#ifdef PHOSPHOR_HAVE_COLOR_REPRESENTATION
    wp_color_representation_surface_v1* crSurf =
        wp_color_representation_manager_v1_get_surface(client.colorRepMgr, surf);
    wp_color_representation_surface_v1_set_coefficients_and_range(crSurf,
                                                                  WP_COLOR_REPRESENTATION_SURFACE_V1_COEFFICIENTS_BT709,
                                                                  WP_COLOR_REPRESENTATION_SURFACE_V1_RANGE_LIMITED);
#endif
    wl_surface_attach(surf, nv12Buf, 0, 0);
    wl_surface_damage_buffer(surf, 0, 0, 64, 64);
    wl_surface_commit(surf);
    pumpDisplay(comp, client.display);

    QVERIFY(!comp.views().ids().empty());
    comp.setViewGeometry(comp.views().ids().front(), RectI{0, 0, 64, 64});
    comp.damageAllOutputs();

    renderer.renderFrame(comp, 16, /*forceRenderAll=*/true);
    QVERIFY(renderer.stats().yuvDraws > 0);

    QImage nv12Img;
    QVERIFY(renderer.captureOutput(comp, outId, nv12Img));
    const QRgb gPx = nv12Img.pixel(32, 32);
    QVERIFY2(qRed(gPx) < 25 && qGreen(gPx) > 225 && qBlue(gPx) < 25,
             qPrintable(QStringLiteral("NV12 BT.709 green mismatch: rgb=(%1,%2,%3)")
                            .arg(qRed(gPx))
                            .arg(qGreen(gPx))
                            .arg(qBlue(gPx))));

    // The shader that converts YUV does not tilt. A tilted window is narrower, and it has the same color.
    {
        const QRgb background = nv12Img.pixel(100, 100);
        Transform3DState tilt;
        tilt.view = comp.views().ids().front();
        tilt.active = true;
        tilt.rotateYDeg = 60.0f;
        comp.setViewTransform3D(tilt.view, tilt);
        renderer.renderFrame(comp, 24, /*forceRenderAll=*/true);
        QImage tilted;
        QVERIFY(renderer.captureOutput(comp, outId, tilted));
        QCOMPARE(tilted.pixel(4, 32), background);
        QCOMPARE(tilted.pixel(60, 32), background);
        QCOMPARE(tilted.pixel(32, 32), gPx);
        comp.clearViewTransform3D(tilt.view);
    }

    // The views of the desktop build their own draws. A strip that does not scroll shows the window at its place.
    {
        StripScrollState strip;
        strip.active = true;
        comp.setOutputStripScrollState(outId, strip);
        QVERIFY(comp.activeStripScrollForOutput(outId) != nullptr);
        renderer.renderFrame(comp, 32, /*forceRenderAll=*/true);
        QImage inStrip;
        QVERIFY(renderer.captureOutput(comp, outId, inStrip));
        QVERIFY2(inStrip.pixel(32, 32) == gPx, qPrintable(QColor(inStrip.pixel(32, 32)).name()));
        comp.setOutputStripScrollState(outId, StripScrollState{});
    }

    // A shader pack reads the window as an RGB picture.
    {
        const QString pack = QStringLiteral("border-rgb");
        SurfaceDecorationController decorations;
        decorations.attach(comp, renderer);
        const auto detach = qScopeGuard([&] {
            decorations.detach();
        });
        decorations.addPackSearchPath(QStringLiteral(PHOSPHOR_SURFACE_PACKS_DIR));
        QVERIFY(decorations.requestBakePack(pack) != 0);
        QVERIFY(renderer.shaderBaker().waitForIdle());
        PhosphorSurfaceShaders::DecorationProfile profile;
        profile.chain = QStringList{pack};
        PhosphorSurfaceShaders::DecorationProfileTree tree;
        tree.setOverride(QStringLiteral("window"), profile);
        decorations.setDecorationTree(tree);
        comp.setViewServerDecorations(comp.views().ids().front(), false);
        renderer.renderFrame(comp, 40, /*forceRenderAll=*/true);
        QCOMPARE_GT(decorations.augmentedChainCount(), std::uint64_t{0});
        QImage decorated;
        QVERIFY(renderer.captureOutput(comp, outId, decorated));
        QVERIFY2(decorated.pixel(32, 32) == gPx, qPrintable(QColor(decorated.pixel(32, 32)).name()));
    }

    // Also test 10-bit P010 BT.709 limited-range pure red (R=1, G=0, B=0) when R16/RG16 dmabuf import is supported.
    if (hasP010) {
        // 10-bit BT.709 limited red: Y = 64 + round(876*0.2126)=250, Cb = 512 - round(448*0.2126/0.9278)=409, Cr = 960.
        // MSB-aligned in 16-bit LE: val << 6.
        static constexpr std::uint16_t y16 = static_cast<std::uint16_t>(250u << 6);
        static constexpr std::uint16_t cb16 = static_cast<std::uint16_t>(409u << 6);
        static constexpr std::uint16_t cr16 = static_cast<std::uint16_t>(960u << 6);
        ExportedPlaneDmabuf p010Y;
        ExportedPlaneDmabuf p010Uv;
        QVERIFY(createVulkanLinearPlane(
            gpu, 64, 64, VK_FORMAT_R16_UNORM,
            [](std::uint8_t* row, std::int32_t) {
                auto* r16 = reinterpret_cast<std::uint16_t*>(row);
                std::fill(r16, r16 + 64, y16);
            },
            p010Y));
        QVERIFY(createVulkanLinearPlane(
            gpu, 32, 32, VK_FORMAT_R16G16_UNORM,
            [](std::uint8_t* row, std::int32_t) {
                auto* rg16 = reinterpret_cast<std::uint16_t*>(row);
                for (int x = 0; x < 32; ++x) {
                    rg16[x * 2 + 0] = cb16;
                    rg16[x * 2 + 1] = cr16;
                }
            },
            p010Uv));

        zwp_linux_buffer_params_v1* p2 = zwp_linux_dmabuf_v1_create_params(client.dmabuf);
        zwp_linux_buffer_params_v1_add(p2, p010Y.fd, 0, p010Y.offset, p010Y.stride, modHi, modLo);
        zwp_linux_buffer_params_v1_add(p2, p010Uv.fd, 1, p010Uv.offset, p010Uv.stride, modHi, modLo);
        wl_buffer* p010Buf = zwp_linux_buffer_params_v1_create_immed(p2, 64, 64, DRM_FORMAT_P010, 0);
        zwp_linux_buffer_params_v1_destroy(p2);
        QVERIFY(p010Buf != nullptr);

        wl_surface_attach(surf, p010Buf, 0, 0);
        wl_surface_damage_buffer(surf, 0, 0, 64, 64);
        wl_surface_commit(surf);
        pumpDisplay(comp, client.display);

        renderer.renderFrame(comp, 32, /*forceRenderAll=*/true);
        QImage p010Img;
        QVERIFY(renderer.captureOutput(comp, outId, p010Img));
        const QRgb rPx = p010Img.pixel(32, 32);
        QVERIFY2(qRed(rPx) > 225 && qGreen(rPx) < 25 && qBlue(rPx) < 25,
                 qPrintable(QStringLiteral("P010 BT.709 red mismatch: rgb=(%1,%2,%3)")
                                .arg(qRed(rPx))
                                .arg(qGreen(rPx))
                                .arg(qBlue(rPx))));
        wl_buffer_destroy(p010Buf);
        pumpDisplay(comp, client.display);
    }

    QCOMPARE(gpu.validationErrorCount(), 0ULL);

#ifdef PHOSPHOR_HAVE_COLOR_REPRESENTATION
    wp_color_representation_surface_v1_destroy(crSurf);
#endif
    wl_buffer_destroy(nv12Buf);
    xdg_toplevel_destroy(xtop);
    xdg_surface_destroy(xsurf);
    wl_surface_destroy(surf);
    pumpDisplay(comp, client.display);
    client.disconnect();
    renderer.detachCompositor(comp);
    renderer.shutdown();
    yPlane.reset();
    uvPlane.reset();
    gpu.shutdown();
    comp.shutdown();
}

void Phase13bHdrColorYuvTest::drmHdrMetadataOverlayPlanesAndScanoutGuard()
{
    ScopedRuntimeDir rt;
    QVERIFY(rt.isValid());

    auto kmsOps = std::make_unique<MockHdrKmsOps>();
    MockHdrKmsOps* rawOps = kmsOps.get();

    DrmBackendOptions opts;
    opts.preferredCardPath = "/dev/dri/card0";
    opts.enableUdev = false;
    opts.enableLibinput = false;
    opts.seatOps = std::make_unique<MockSeatOps>();
    opts.kmsOps = std::move(kmsOps);

    auto drm = std::make_unique<DrmBackend>(std::move(opts));
    DrmBackend* rawDrm = drm.get();

    Compositor comp;
    QVERIFY(comp.init(std::move(drm)));
    QCOMPARE(comp.outputs().ids().size(), std::size_t{1});
    const OutputId outId = comp.outputs().ids().front();

    const OutputHot* oh = comp.outputs().hot(outId);
    QVERIFY(oh != nullptr);
    QVERIFY(oh->hdrCapable);
    QCOMPARE(oh->hdrMaxLuminanceNits, 1000.0f);
    QVERIFY(rawDrm->supportsHdr(outId));
    QVERIFY(rawDrm->supportsOverlayPlanes(outId));
    QVERIFY(!rawDrm->overlayPlaneFormats(outId).empty());

    // Submit an initial primary frame so currentFbId is active.
    DmabufExportInfo primaryBuf{};
    primaryBuf.bufferKey = 1001;
    primaryBuf.width = 1920;
    primaryBuf.height = 1080;
    primaryBuf.drmFormat = DRM_FORMAT_XRGB8888;
    primaryBuf.modifier = DRM_FORMAT_MOD_LINEAR;
    primaryBuf.planeCount = 1;
    primaryBuf.planes[0] = {10, 0, 1920 * 4};
    QVERIFY(rawDrm->presentDmabufFrame(outId, primaryBuf, -1, {}));
    QVERIFY(rawDrm->dispatchPageFlips());

    // A hotplug changed the mode, and the frame on the screen has the old size. HDR waits for the next frame.
    KmsOutput* const kmsOut = rawDrm->kms().findOutputById(outId);
    QVERIFY(kmsOut != nullptr);
    const KmsMode shownMode = kmsOut->currentMode;
    kmsOut->currentMode.width = 1280;
    kmsOut->currentMode.height = 720;
    rawOps->commits.clear();
    QVERIFY(rawDrm->setOutputHdr(outId, true, {}));
    QVERIFY(rawOps->commits.empty());
    QVERIFY(kmsOut->hdrUpdatePending);
    kmsOut->currentMode = shownMode;
    // The modeset for HDR also resets a link that went bad.
    kmsOut->clearLinkStatus = true;
    QVERIFY(rawDrm->setOutputHdr(outId, false, {}));
    QVERIFY(!kmsOut->hdrUpdatePending);
    QVERIFY(!kmsOut->clearLinkStatus);
    const std::vector<AtomicPropUpdate>& updates = rawOps->commits.back().updates;
    QVERIFY(std::any_of(updates.begin(), updates.end(), [](const AtomicPropUpdate& u) {
        return u.objectId == MockHdrKmsOps::kConnId && u.propId == MockHdrKmsOps::kPropConnLinkStatus
            && u.value == DRM_MODE_LINK_STATUS_GOOD;
    }));

    // 1. Enable HDR -> commits HDR_OUTPUT_METADATA blob + Colorspace=BT2020_RGB + max bpc >= 10.
    rawOps->commits.clear();
    QVERIFY(comp.setOutputHdr(outId, true));
    QVERIFY(comp.outputs().hot(outId)->hdrEnabled);

    bool sawHdrMetaBlob = false;
    bool sawBt2020Colorspace = false;
    bool sawTenBpc = false;
    std::uint32_t committedHdrBlobId = 0;
    for (const RecordedCommit& c : rawOps->commits) {
        if ((c.flags & DRM_MODE_ATOMIC_TEST_ONLY) != 0) {
            continue;
        }
        for (const AtomicPropUpdate& u : c.updates) {
            if (u.objectId == MockHdrKmsOps::kConnId && u.propId == MockHdrKmsOps::kPropConnHdrMeta && u.value != 0) {
                sawHdrMetaBlob = true;
                committedHdrBlobId = static_cast<std::uint32_t>(u.value);
            }
            if (u.objectId == MockHdrKmsOps::kConnId && u.propId == MockHdrKmsOps::kPropConnColorspace
                && u.value == 9u) {
                sawBt2020Colorspace = true;
            }
            if (u.objectId == MockHdrKmsOps::kConnId && u.propId == MockHdrKmsOps::kPropConnMaxBpc && u.value >= 10u) {
                sawTenBpc = true;
            }
        }
    }
    QVERIFY(sawHdrMetaBlob);
    QVERIFY(sawBt2020Colorspace);
    QVERIFY(sawTenBpc);
    QVERIFY(rawOps->liveBlobs.contains(committedHdrBlobId));

    // 2. Direct scanout colorimetry mismatch guard:
    // Create a fullscreen opaque dma-buf surface with default SDR sRGB -> MUST be rejected on HDR output!
    comp.setDmabufConfig(0, {},
                         {{DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR}, {DRM_FORMAT_NV12, DRM_FORMAT_MOD_LINEAR}}, {});
    TestClient scanoutClient;
    QVERIFY(scanoutClient.connect(comp));
    QVERIFY(scanoutClient.dmabuf != nullptr);
    QVERIFY(scanoutClient.xdgWmBase != nullptr);
    const int scanoutFd = ::memfd_create("scanout-guard", MFD_CLOEXEC);
    QVERIFY(scanoutFd >= 0);
    QCOMPARE(::ftruncate(scanoutFd, static_cast<off_t>(1920) * 1080 * 4), 0);
    zwp_linux_buffer_params_v1* dmParams = zwp_linux_dmabuf_v1_create_params(scanoutClient.dmabuf);
    const std::uint32_t linModHi = static_cast<std::uint32_t>(DRM_FORMAT_MOD_LINEAR >> 32);
    const std::uint32_t linModLo = static_cast<std::uint32_t>(DRM_FORMAT_MOD_LINEAR & 0xFFFFFFFFu);
    zwp_linux_buffer_params_v1_add(dmParams, scanoutFd, 0, 0, 1920 * 4, linModHi, linModLo);
    wl_buffer* scanoutWlBuf = zwp_linux_buffer_params_v1_create_immed(dmParams, 1920, 1080, DRM_FORMAT_XRGB8888, 0);
    zwp_linux_buffer_params_v1_destroy(dmParams);
    ::close(scanoutFd);
    QVERIFY(scanoutWlBuf != nullptr);

    wl_surface* scanoutSurf = wl_compositor_create_surface(scanoutClient.compositor);
    xdg_surface* scanoutXsurf = xdg_wm_base_get_xdg_surface(scanoutClient.xdgWmBase, scanoutSurf);
    xdg_toplevel* scanoutXtop = xdg_surface_get_toplevel(scanoutXsurf);
    bool scanoutConfigured = false;
    static constexpr struct xdg_surface_listener kScanoutXsurfListener = {
        .configure =
            [](void* d, xdg_surface* xs, std::uint32_t serial) {
                xdg_surface_ack_configure(xs, serial);
                *static_cast<bool*>(d) = true;
            },
    };
    xdg_surface_add_listener(scanoutXsurf, &kScanoutXsurfListener, &scanoutConfigured);
    wl_surface_commit(scanoutSurf);
    pumpDisplay(comp, scanoutClient.display);
    QVERIFY(scanoutConfigured);

    wl_surface_attach(scanoutSurf, scanoutWlBuf, 0, 0);
    wl_surface_commit(scanoutSurf);
    pumpDisplay(comp, scanoutClient.display);
    QVERIFY(!comp.views().ids().empty());
    comp.setViewGeometry(comp.views().ids().front(), RectI{0, 0, 1920, 1080});
    QVERIFY(!comp.surfaces().ids().empty());
    const SurfaceId surfId = comp.surfaces().ids().front();

    const DirectScanoutPlan sdrOnHdr = comp.evaluateOutputDirectScanout(outId);
    QCOMPARE(sdrOnHdr.status, DirectScanoutStatus::Ineligible);

    // Now set matching PQ BT.2020 image description on the surface -> direct scanout MUST become Candidate!
    const ColorImageDescription pqSurfDesc = makeHdrPqImageDescription(1000.0f, 500.0f, 0.05f, 200.0f, 99);
    comp.setSurfacePendingColorDescription(surfId, pqSurfDesc, RenderIntent::Perceptual);
    wl_surface_commit(scanoutSurf);
    pumpDisplay(comp, scanoutClient.display);
    const DirectScanoutPlan hdrOnHdr = comp.evaluateOutputDirectScanout(outId);
    QCOMPARE(hdrOnHdr.status, DirectScanoutStatus::Candidate);

    wl_buffer_destroy(scanoutWlBuf);
    xdg_toplevel_destroy(scanoutXtop);
    xdg_surface_destroy(scanoutXsurf);
    wl_surface_destroy(scanoutSurf);
    pumpDisplay(comp, scanoutClient.display);
    scanoutClient.disconnect();

    // 3. Hardware overlay plane staging + atomic primary+overlay commit + COLOR_ENCODING/COLOR_RANGE/zpos.
    OverlayPlaneBuffer ovBuf{};
    ovBuf.dmabuf.bufferKey = 2002;
    ovBuf.dmabuf.width = 640;
    ovBuf.dmabuf.height = 360;
    ovBuf.dmabuf.drmFormat = DRM_FORMAT_NV12;
    ovBuf.dmabuf.modifier = DRM_FORMAT_MOD_LINEAR;
    ovBuf.dmabuf.planeCount = 2;
    ovBuf.dmabuf.planes[0] = {11, 0, 640};
    ovBuf.dmabuf.planes[1] = {11, 640 * 360, 640};
    ovBuf.crtcX = 100;
    ovBuf.crtcY = 100;
    ovBuf.crtcW = 640;
    ovBuf.crtcH = 360;
    ovBuf.srcW16 = 640u << 16;
    ovBuf.srcH16 = 360u << 16;
    ovBuf.yuvCoefficients = YuvCoefficients::Bt709;
    ovBuf.colorRange = ColorRange::Limited;
    ovBuf.zpos = 1;

    QVERIFY(rawDrm->testOverlayPlane(outId, ovBuf));
    QVERIFY(rawDrm->stageOverlayPlane(outId, ovBuf, -1));

    rawOps->commits.clear();
    QVERIFY(rawDrm->presentDmabufFrame(outId, primaryBuf, -1, {}));
    bool sawOverlayFb = false;
    bool sawOverlayColorEncoding = false;
    bool sawOverlayColorRange = false;
    bool sawOverlayZpos = false;
    for (const RecordedCommit& c : rawOps->commits) {
        if ((c.flags & DRM_MODE_ATOMIC_TEST_ONLY) != 0) {
            continue;
        }
        for (const AtomicPropUpdate& u : c.updates) {
            if (u.objectId == MockHdrKmsOps::kOverlayPlaneId && u.propId == MockHdrKmsOps::kPropPlaneFbId
                && u.value != 0) {
                sawOverlayFb = true;
            }
            if (u.objectId == MockHdrKmsOps::kOverlayPlaneId && u.propId == MockHdrKmsOps::kPropPlaneColorEncoding
                && u.value == 1u) {
                sawOverlayColorEncoding = true;
            }
            if (u.objectId == MockHdrKmsOps::kOverlayPlaneId && u.propId == MockHdrKmsOps::kPropPlaneColorRange
                && u.value == 0u) {
                sawOverlayColorRange = true;
            }
            if (u.objectId == MockHdrKmsOps::kOverlayPlaneId && u.propId == MockHdrKmsOps::kPropPlaneZpos
                && u.value == 1u) {
                sawOverlayZpos = true;
            }
        }
    }
    QVERIFY(sawOverlayFb);
    QVERIFY(sawOverlayColorEncoding);
    QVERIFY(sawOverlayColorRange);
    QVERIFY(sawOverlayZpos);
    QVERIFY(rawDrm->dispatchPageFlips());

    // Disable HDR -> clears HDR_OUTPUT_METADATA to 0, restores Default colorspace, destroys old blob.
    rawOps->commits.clear();
    QVERIFY(comp.setOutputHdr(outId, false));
    QVERIFY(!comp.outputs().hot(outId)->hdrEnabled);
    QVERIFY(!rawOps->liveBlobs.contains(committedHdrBlobId));
    bool sawClearedHdrMeta = false;
    bool sawDefaultColorspace = false;
    for (const RecordedCommit& c : rawOps->commits) {
        if ((c.flags & DRM_MODE_ATOMIC_TEST_ONLY) != 0) {
            continue;
        }
        for (const AtomicPropUpdate& u : c.updates) {
            if (u.objectId == MockHdrKmsOps::kConnId && u.propId == MockHdrKmsOps::kPropConnHdrMeta && u.value == 0) {
                sawClearedHdrMeta = true;
            }
            if (u.objectId == MockHdrKmsOps::kConnId && u.propId == MockHdrKmsOps::kPropConnColorspace
                && u.value == 0) {
                sawDefaultColorspace = true;
            }
        }
    }
    QVERIFY(sawClearedHdrMeta);
    QVERIFY(sawDefaultColorspace);

    // Regression: failed KMS HDR commit must roll back desiredHdrEnabled / hdrUpdatePending so the next
    // presentDmabufFrame does not secretly push HDR_OUTPUT_METADATA into KMS while Compositor stays SDR.
    rawOps->commits.clear();
    rawOps->failNextCommit = true;
    QVERIFY(!comp.setOutputHdr(outId, true));
    QVERIFY(!comp.outputs().hot(outId)->hdrEnabled);
    rawOps->commits.clear();
    QVERIFY(rawDrm->presentDmabufFrame(outId, primaryBuf, -1, {}));
    for (const RecordedCommit& c : rawOps->commits) {
        if ((c.flags & DRM_MODE_ATOMIC_TEST_ONLY) != 0) {
            continue;
        }
        for (const AtomicPropUpdate& u : c.updates) {
            QVERIFY(
                !(u.objectId == MockHdrKmsOps::kConnId && u.propId == MockHdrKmsOps::kPropConnHdrMeta && u.value != 0));
        }
    }
    QVERIFY(rawDrm->dispatchPageFlips());

    comp.shutdown();
}

void Phase13bHdrColorYuvTest::configAndOutputsIpcHdr()
{
    ScopedRuntimeDir rt;
    QVERIFY(rt.isValid());

    QTemporaryDir cfgDir;
    QVERIFY(cfgDir.isValid());
    const QString cfgPath = cfgDir.filePath(QStringLiteral("config.json"));
    {
        QFile f(cfgPath);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(R"({"display":{"hdr":true,"sdrBrightnessNits":260}})");
    }

    PhosphorConfigManager cfgMgr(cfgPath);
    QVERIFY(cfgMgr.reload());
    QCOMPARE(cfgMgr.data().hdr, true);
    QCOMPARE(cfgMgr.data().sdrBrightnessNits, 260.0);

    OutputSpec hdrSpec;
    hdrSpec.name = "DP-HDR";
    hdrSpec.width = 1920;
    hdrSpec.height = 1080;
    hdrSpec.hdrCapable = true;
    hdrSpec.hdrMaxLuminanceNits = 1000.0f;

    OutputSpec sdrSpec;
    sdrSpec.name = "DP-SDR";
    sdrSpec.width = 1280;
    sdrSpec.height = 720;
    sdrSpec.hdrCapable = false;

    Compositor comp;
    QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{hdrSpec, sdrSpec})));
    cfgMgr.applyTo(comp);

    const OutputId hdrOut = comp.outputByName("DP-HDR");
    const OutputId sdrOut = comp.outputByName("DP-SDR");
    QVERIFY(comp.outputs().hot(hdrOut)->hdrEnabled);
    QCOMPARE(comp.outputs().hot(hdrOut)->sdrBrightnessNits, 260.0f);
    QVERIFY(!comp.outputs().hot(sdrOut)->hdrEnabled);

    PhosphorIpc::IpcRouter router;
    OutputsIpcTarget target(&comp, nullptr, &router);
    QSignalSpy changedSpy(&target, &OutputsIpcTarget::outputChanged);

    const QVariantList list = target.list();
    QCOMPARE(list.size(), 2);
    const QVariantMap first = list.first().toMap();
    QCOMPARE(first.value(QStringLiteral("hdrCapable")).toBool(), true);
    QCOMPARE(first.value(QStringLiteral("hdrEnabled")).toBool(), true);
    QCOMPARE(first.value(QStringLiteral("hdrMaxLuminanceNits")).toDouble(), 1000.0);
    QCOMPARE(first.value(QStringLiteral("sdrBrightnessNits")).toDouble(), 260.0);

    // Reject enabling HDR on non-HDR output.
    QVERIFY(!target.setHdr(QStringLiteral("DP-SDR"), true));
    // Toggle HDR off on HDR-capable output.
    QVERIFY(target.setHdr(QStringLiteral("DP-HDR"), false));
    QVERIFY(!comp.outputs().hot(hdrOut)->hdrEnabled);
    QCOMPARE(changedSpy.count(), 1);

    // Validate SDR brightness bounds (80..600) and non-finite rejection.
    QVERIFY(!target.setSdrBrightness(QStringLiteral("DP-HDR"), 50.0));
    QVERIFY(!target.setSdrBrightness(QStringLiteral("DP-HDR"), 900.0));
    QVERIFY(!comp.setOutputSdrBrightness(hdrOut, std::numeric_limits<float>::quiet_NaN()));
    QCOMPARE(comp.outputs().hot(hdrOut)->sdrBrightnessNits, 260.0f);
    QVERIFY(target.setSdrBrightness(QStringLiteral("DP-HDR"), 320.0));
    QCOMPARE(comp.outputs().hot(hdrOut)->sdrBrightnessNits, 320.0f);
    QCOMPARE(changedSpy.count(), 2);
    // Regression: idempotent IPC calls must not emit spurious outputChanged signals.
    QVERIFY(target.setHdr(QStringLiteral("DP-HDR"), false));
    QVERIFY(target.setSdrBrightness(QStringLiteral("DP-HDR"), 320.0));
    QCOMPARE(changedSpy.count(), 2);

    comp.shutdown();
}

int main(int argc, char* argv[])
{
    qputenv("QT_QPA_PLATFORM", "phosphor");
    QGuiApplication app(argc, argv);
    Phase13bHdrColorYuvTest tc;
    return QTest::qExec(&tc, argc, argv);
}

#include "test_phase13b_hdr_color_yuv.moc"
