// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/DmabufTypes.h>
#include <backend/HeadlessBackend.h>
#include <backend/WaylandBackend.h>
#include <core/Compositor.h>
#include <gpu/DmabufSwapchain.h>
#include <gpu/GpuDevice.h>
#include <gpu/Renderer.h>
#include <qpa/PhosphorPlatformIntegration.h>

#include "linux-dmabuf-v1-server-protocol.h"
#ifdef PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ
#include "linux-drm-syncobj-v1-server-protocol.h"
#include <xf86drm.h>
#endif
#include "xdg-shell-client-protocol.h"
#include "xdg-shell-server-protocol.h"
#include <wayland-client.h>
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>

#include <drm_fourcc.h>

#include <QElapsedTimer>
#include <QGuiApplication>
#include <QImage>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTest>
#include <QtPlugin>

#include <atomic>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

Q_IMPORT_PLUGIN(PhosphorIntegrationPlugin)

using namespace Phosphor;

namespace {

class ScopedRuntimeDir
{
public:
    ScopedRuntimeDir()
        : m_dir(QStringLiteral("/tmp/phosphor-dmabuf-XXXXXX"))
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

void verifyPixelNear(const QImage& img, int x, int y, int expR, int expG, int expB, int expA, int tol = 3)
{
    QCOMPARE(img.format(), QImage::Format_RGBA8888_Premultiplied);
    QVERIFY2(x >= 0 && x < img.width() && y >= 0 && y < img.height(), "Pixel coordinate out of bounds");
    const uchar* px = img.constScanLine(y) + x * 4;
    QVERIFY2(std::abs(int(px[0]) - expR) <= tol && std::abs(int(px[1]) - expG) <= tol
                 && std::abs(int(px[2]) - expB) <= tol && std::abs(int(px[3]) - expA) <= tol,
             qPrintable(QStringLiteral("Pixel (%1,%2) = (%3,%4,%5,%6), expected (%7,%8,%9,%10) +/- %11")
                            .arg(x)
                            .arg(y)
                            .arg(px[0])
                            .arg(px[1])
                            .arg(px[2])
                            .arg(px[3])
                            .arg(expR)
                            .arg(expG)
                            .arg(expB)
                            .arg(expA)
                            .arg(tol)));
}

int createMemfdWithBytes(const void* data, std::size_t size)
{
    const int fd = ::memfd_create("phosphor-test-table", MFD_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    if (::ftruncate(fd, static_cast<off_t>(size)) != 0) {
        ::close(fd);
        return -1;
    }
    if (data && size > 0) {
        const ssize_t written = ::write(fd, data, size);
        if (written != static_cast<ssize_t>(size)) {
            ::close(fd);
            return -1;
        }
    }
    return fd;
}

/// Import a single-plane dma-buf fd into a temporary Vulkan VkImage and read it
/// back into a CPU QImage (RGBA8888_Premultiplied) to verify zero-copy GPU content.
bool importDmabufAndReadback(GpuDevice& device, int dmabufFd, std::int32_t width, std::int32_t height,
                             std::uint32_t drmFormat, std::uint64_t modifier, std::uint32_t offset,
                             std::uint32_t stride, QImage& outImage)
{
    if (!device.canExportDmabuf() || !device.rhi() || dmabufFd < 0 || width <= 0 || height <= 0) {
        return false;
    }

    VkFormat vkFormat = VK_FORMAT_B8G8R8A8_UNORM;
    QRhiTexture::Format qrhiFormat = QRhiTexture::BGRA8;
    if (drmFormat == DRM_FORMAT_XBGR8888 || drmFormat == DRM_FORMAT_ABGR8888) {
        vkFormat = VK_FORMAT_R8G8B8A8_UNORM;
        qrhiFormat = QRhiTexture::RGBA8;
    }

    const int dupFd = ::fcntl(dmabufFd, F_DUPFD_CLOEXEC, 0);
    if (dupFd < 0) {
        return false;
    }

    auto vkGetPhysMemProps = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
        device.getInstanceProcAddr("vkGetPhysicalDeviceMemoryProperties"));
    auto vkCreateImage = reinterpret_cast<PFN_vkCreateImage>(device.getDeviceProcAddr("vkCreateImage"));
    auto vkDestroyImage = reinterpret_cast<PFN_vkDestroyImage>(device.getDeviceProcAddr("vkDestroyImage"));
    auto vkGetImageMemReqs =
        reinterpret_cast<PFN_vkGetImageMemoryRequirements>(device.getDeviceProcAddr("vkGetImageMemoryRequirements"));
    auto vkGetMemFdProps =
        reinterpret_cast<PFN_vkGetMemoryFdPropertiesKHR>(device.getDeviceProcAddr("vkGetMemoryFdPropertiesKHR"));
    auto vkAllocMem = reinterpret_cast<PFN_vkAllocateMemory>(device.getDeviceProcAddr("vkAllocateMemory"));
    auto vkFreeMem = reinterpret_cast<PFN_vkFreeMemory>(device.getDeviceProcAddr("vkFreeMemory"));
    auto vkBindImgMem = reinterpret_cast<PFN_vkBindImageMemory>(device.getDeviceProcAddr("vkBindImageMemory"));
    if (!vkGetPhysMemProps || !vkCreateImage || !vkDestroyImage || !vkGetImageMemReqs || !vkGetMemFdProps || !vkAllocMem
        || !vkFreeMem || !vkBindImgMem) {
        ::close(dupFd);
        return false;
    }

    VkDevice vkDev = device.vkDevice();

    VkSubresourceLayout planeLayout{};
    planeLayout.offset = offset;
    planeLayout.rowPitch = stride;

    VkImageDrmFormatModifierExplicitCreateInfoEXT explicitMod{};
    explicitMod.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT;
    explicitMod.drmFormatModifier = modifier;
    explicitMod.drmFormatModifierPlaneCount = 1;
    explicitMod.pPlaneLayouts = &planeLayout;

    VkExternalMemoryImageCreateInfo extImgCi{};
    extImgCi.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    extImgCi.pNext = &explicitMod;
    extImgCi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;

    VkImageCreateInfo imgCi{};
    imgCi.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imgCi.pNext = &extImgCi;
    imgCi.imageType = VK_IMAGE_TYPE_2D;
    imgCi.format = vkFormat;
    imgCi.extent = {static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height), 1};
    imgCi.mipLevels = 1;
    imgCi.arrayLayers = 1;
    imgCi.samples = VK_SAMPLE_COUNT_1_BIT;
    imgCi.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    imgCi.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    imgCi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imgCi.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    VkImage vkImage = VK_NULL_HANDLE;
    if (vkCreateImage(vkDev, &imgCi, nullptr, &vkImage) != VK_SUCCESS) {
        ::close(dupFd);
        return false;
    }

    VkMemoryRequirements memReqs{};
    vkGetImageMemReqs(vkDev, vkImage, &memReqs);

    VkMemoryFdPropertiesKHR fdProps{};
    fdProps.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR;
    if (vkGetMemFdProps(vkDev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, dupFd, &fdProps) != VK_SUCCESS) {
        vkDestroyImage(vkDev, vkImage, nullptr);
        ::close(dupFd);
        return false;
    }

    const std::uint32_t validTypeBits = memReqs.memoryTypeBits & fdProps.memoryTypeBits;
    VkPhysicalDeviceMemoryProperties memProps{};
    vkGetPhysMemProps(device.physicalDevice(), &memProps);
    std::uint32_t memType = UINT32_MAX;
    for (std::uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
        if ((validTypeBits & (1u << i)) != 0) {
            memType = i;
            break;
        }
    }
    if (memType == UINT32_MAX) {
        vkDestroyImage(vkDev, vkImage, nullptr);
        ::close(dupFd);
        return false;
    }

    VkMemoryDedicatedAllocateInfo dedicatedAi{};
    dedicatedAi.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    dedicatedAi.image = vkImage;

    VkImportMemoryFdInfoKHR importFdInfo{};
    importFdInfo.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR;
    importFdInfo.pNext = &dedicatedAi;
    importFdInfo.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    importFdInfo.fd = dupFd;

    VkMemoryAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocInfo.pNext = &importFdInfo;
    allocInfo.allocationSize = memReqs.size;
    allocInfo.memoryTypeIndex = memType;

    VkDeviceMemory vkMem = VK_NULL_HANDLE;
    if (vkAllocMem(vkDev, &allocInfo, nullptr, &vkMem) != VK_SUCCESS) {
        vkDestroyImage(vkDev, vkImage, nullptr);
        ::close(dupFd);
        return false;
    }
    // Successful vkAllocateMemory with VkImportMemoryFdInfoKHR took ownership of dupFd.

    if (vkBindImgMem(vkDev, vkImage, vkMem, 0) != VK_SUCCESS) {
        vkDestroyImage(vkDev, vkImage, nullptr);
        vkFreeMem(vkDev, vkMem, nullptr);
        return false;
    }

    QRhi* rhi = device.rhi();
    auto tex = std::unique_ptr<QRhiTexture>(
        rhi->newTexture(qrhiFormat, QSize(width, height), 1, QRhiTexture::UsedAsTransferSource));
    if (!tex
        || !tex->createFrom(QRhiTexture::NativeTexture{
            reinterpret_cast<quint64>(vkImage),
            static_cast<int>(VK_IMAGE_LAYOUT_GENERAL),
        })) {
        tex.reset();
        vkDestroyImage(vkDev, vkImage, nullptr);
        vkFreeMem(vkDev, vkMem, nullptr);
        return false;
    }

    QRhiReadbackResult result;
    bool completed = false;
    result.completed = [&completed]() {
        completed = true;
    };

    QRhiCommandBuffer* cb = nullptr;
    if (rhi->beginOffscreenFrame(&cb) != QRhi::FrameOpSuccess || !cb) {
        tex.reset();
        vkDestroyImage(vkDev, vkImage, nullptr);
        vkFreeMem(vkDev, vkMem, nullptr);
        return false;
    }
    QRhiResourceUpdateBatch* batch = rhi->nextResourceUpdateBatch();
    batch->readBackTexture(QRhiReadbackDescription(tex.get()), &result);
    cb->resourceUpdate(batch);
    rhi->endOffscreenFrame();
    rhi->finish();

    tex.reset();
    vkDestroyImage(vkDev, vkImage, nullptr);
    vkFreeMem(vkDev, vkMem, nullptr);

    if (!completed || result.pixelSize != QSize(width, height)) {
        return false;
    }
    const qsizetype rowBytes = static_cast<qsizetype>(width) * 4;
    if (result.data.size() < rowBytes * height) {
        return false;
    }

    QImage img(width, height, QImage::Format_RGBA8888_Premultiplied);
    const auto* src = reinterpret_cast<const std::uint8_t*>(result.data.constData());
    const bool isBgra = (qrhiFormat == QRhiTexture::BGRA8);
    for (int y = 0; y < height; ++y) {
        const std::uint8_t* srcLine = src + static_cast<qsizetype>(y) * rowBytes;
        std::uint8_t* dstLine = img.scanLine(y);
        if (!isBgra) {
            std::memcpy(dstLine, srcLine, static_cast<std::size_t>(rowBytes));
        } else {
            for (int x = 0; x < width; ++x) {
                const std::size_t off = static_cast<std::size_t>(x) * 4;
                dstLine[off + 0] = srcLine[off + 2];
                dstLine[off + 1] = srcLine[off + 1];
                dstLine[off + 2] = srcLine[off + 0];
                dstLine[off + 3] = 0xFFu;
            }
        }
    }
    outImage = std::move(img);
    return true;
}

/// Minimal in-process Wayland host server advertising wl_compositor, wl_shm,
/// xdg_wm_base, and zwp_linux_dmabuf_v1 v4 (with linear format_table feedback)
/// to test WaylandBackend's Phase 3b zero-copy dma-buf presentation path.
struct MockDmabufHost
{
    struct CommittedDmabuf
    {
        int fd = -1;
        std::int32_t width = 0;
        std::int32_t height = 0;
        std::uint32_t drmFormat = 0;
        std::uint64_t modifier = 0;
        std::uint32_t offset = 0;
        std::uint32_t stride = 0;
    };

    struct ServerBuffer
    {
        MockDmabufHost* host = nullptr;
        wl_resource* resource = nullptr;
        bool isDmabuf = false;
        int fd = -1;
        std::int32_t width = 0;
        std::int32_t height = 0;
        std::uint32_t drmFormat = 0;
        std::uint64_t modifier = 0;
        std::uint32_t offset = 0;
        std::uint32_t stride = 0;
    };

    struct ServerParams
    {
        MockDmabufHost* host = nullptr;
        int fd = -1;
        std::uint32_t offset = 0;
        std::uint32_t stride = 0;
        std::uint64_t modifier = 0;
        bool hasPlane0 = false;
    };

    struct ServerSurface;
#ifdef PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ
    struct ServerSyncobjTimeline
    {
        MockDmabufHost* host = nullptr;
        std::uint32_t handle = 0;
    };

    struct ServerSyncobjSurface
    {
        MockDmabufHost* host = nullptr;
        ServerSurface* surface = nullptr;
        wl_resource* resource = nullptr;
        ServerSyncobjTimeline* pendingAcquireTimeline = nullptr;
        std::uint64_t pendingAcquirePoint = 0;
        bool hasPendingAcquire = false;
        ServerSyncobjTimeline* pendingReleaseTimeline = nullptr;
        std::uint64_t pendingReleasePoint = 0;
        bool hasPendingRelease = false;
    };
#endif

    struct ServerSurface
    {
        MockDmabufHost* host = nullptr;
        wl_resource* surfaceRes = nullptr;
        wl_resource* xdgSurfaceRes = nullptr;
        wl_resource* toplevelRes = nullptr;
        ServerBuffer* pendingBuffer = nullptr;
        wl_resource* pendingFrameCb = nullptr;
#ifdef PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ
        ServerSyncobjSurface* syncobjSurface = nullptr;
#endif
        bool initialConfigureSent = false;
    };

    wl_display* display = nullptr;
    std::string socketName;
    int wakeFd = -1;
    wl_event_source* wakeSource = nullptr;
    std::atomic<bool> running{false};
    std::thread thread;

    bool advertiseSyncobj = false;
    bool omitWlBufferReleaseOnSyncobj = true;
#ifdef PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ
    int serverDrmFd = -1;
#endif

    std::mutex mutex;
    std::vector<CommittedDmabuf> committedDmabufs;
    int shmCommits = 0;
    int dmabufBuffersDestroyed = 0;
    int syncobjCommits = 0;
    int syncobjProtocolErrors = 0;
    int syncobjSyncFailures = 0;
    wl_resource* activeXdgSurface = nullptr;
    wl_resource* activeToplevel = nullptr;
    wl_resource* activeDefaultFeedback = nullptr;
    std::int32_t pendingResizeW = 0;
    std::int32_t pendingResizeH = 0;
    bool pendingFeedbackUpdate = false;
    std::uint32_t nextSerial = 1;

    static void bufDestroy(wl_client*, wl_resource* res)
    {
        wl_resource_destroy(res);
    }
    static constexpr struct wl_buffer_interface kBufIface = {.destroy = bufDestroy};
    static void bufOnDestroy(wl_resource* res)
    {
        auto* sb = static_cast<ServerBuffer*>(wl_resource_get_user_data(res));
        if (sb) {
            if (sb->host && sb->isDmabuf) {
                std::lock_guard<std::mutex> lk(sb->host->mutex);
                ++sb->host->dmabufBuffersDestroyed;
            }
            if (sb->fd >= 0) {
                ::close(sb->fd);
            }
            delete sb;
        }
    }

    static void paramsDestroy(wl_client*, wl_resource* res)
    {
        wl_resource_destroy(res);
    }
    static void paramsAdd(wl_client*, wl_resource* res, std::int32_t fd, std::uint32_t planeIdx, std::uint32_t offset,
                          std::uint32_t stride, std::uint32_t modHi, std::uint32_t modLo)
    {
        auto* p = static_cast<ServerParams*>(wl_resource_get_user_data(res));
        if (p && planeIdx == 0) {
            if (p->fd >= 0) {
                ::close(p->fd);
            }
            p->fd = fd;
            p->offset = offset;
            p->stride = stride;
            p->modifier = (static_cast<std::uint64_t>(modHi) << 32) | static_cast<std::uint64_t>(modLo);
            p->hasPlane0 = true;
        } else if (fd >= 0) {
            ::close(fd);
        }
    }
    static void paramsCreate(wl_client*, wl_resource*, std::int32_t, std::int32_t, std::uint32_t, std::uint32_t)
    {
    }
    static void paramsCreateImmed(wl_client* client, wl_resource* res, std::uint32_t bufferId, std::int32_t width,
                                  std::int32_t height, std::uint32_t format, std::uint32_t)
    {
        auto* p = static_cast<ServerParams*>(wl_resource_get_user_data(res));
        wl_resource* bufRes = wl_resource_create(client, &wl_buffer_interface, 1, bufferId);
        auto* sb = new ServerBuffer();
        sb->host = p ? p->host : nullptr;
        sb->resource = bufRes;
        sb->isDmabuf = true;
        sb->width = width;
        sb->height = height;
        sb->drmFormat = format;
        if (p && p->hasPlane0) {
            sb->fd = p->fd;
            p->fd = -1;
            sb->offset = p->offset;
            sb->stride = p->stride;
            sb->modifier = p->modifier;
        }
        wl_resource_set_implementation(bufRes, &kBufIface, sb, bufOnDestroy);
    }
    static const struct zwp_linux_buffer_params_v1_interface& paramsIface() noexcept
    {
        static const struct zwp_linux_buffer_params_v1_interface iface = []() {
            struct zwp_linux_buffer_params_v1_interface v{};
            v.destroy = paramsDestroy;
            v.add = paramsAdd;
            v.create = paramsCreate;
            v.create_immed = paramsCreateImmed;
            return v;
        }();
        return iface;
    }
    static void paramsOnDestroy(wl_resource* res)
    {
        auto* p = static_cast<ServerParams*>(wl_resource_get_user_data(res));
        if (p) {
            if (p->fd >= 0) {
                ::close(p->fd);
            }
            delete p;
        }
    }

    static void feedbackDestroy(wl_client*, wl_resource* res)
    {
        wl_resource_destroy(res);
    }
    static constexpr struct zwp_linux_dmabuf_feedback_v1_interface kFeedbackIface = {
        .destroy = feedbackDestroy,
    };

    static void sendLinearFeedback(wl_resource* fbRes)
    {
        struct Entry
        {
            std::uint32_t format;
            std::uint32_t pad;
            std::uint64_t modifier;
        };
        const Entry table[2] = {
            {DRM_FORMAT_XRGB8888, 0, DRM_FORMAT_MOD_LINEAR},
            {DRM_FORMAT_ARGB8888, 0, DRM_FORMAT_MOD_LINEAR},
        };
        const int fd = createMemfdWithBytes(table, sizeof(table));
        if (fd < 0) {
            return;
        }
        zwp_linux_dmabuf_feedback_v1_send_format_table(fbRes, fd, static_cast<std::uint32_t>(sizeof(table)));
        ::close(fd);

        wl_array devArr;
        wl_array_init(&devArr);
        dev_t dummyDev = 0;
        if (void* ptr = wl_array_add(&devArr, sizeof(dummyDev))) {
            std::memcpy(ptr, &dummyDev, sizeof(dummyDev));
        }
        zwp_linux_dmabuf_feedback_v1_send_main_device(fbRes, &devArr);
        zwp_linux_dmabuf_feedback_v1_send_tranche_target_device(fbRes, &devArr);
        wl_array_release(&devArr);

        wl_array idxArr;
        wl_array_init(&idxArr);
        const std::uint16_t indices[2] = {0, 1};
        if (void* ptr = wl_array_add(&idxArr, sizeof(indices))) {
            std::memcpy(ptr, indices, sizeof(indices));
        }
        zwp_linux_dmabuf_feedback_v1_send_tranche_formats(fbRes, &idxArr);
        wl_array_release(&idxArr);

        zwp_linux_dmabuf_feedback_v1_send_tranche_flags(fbRes, 0);
        zwp_linux_dmabuf_feedback_v1_send_tranche_done(fbRes);
        zwp_linux_dmabuf_feedback_v1_send_done(fbRes);
    }

    static void dmabufDestroy(wl_client*, wl_resource* res)
    {
        wl_resource_destroy(res);
    }
    static void dmabufCreateParams(wl_client* client, wl_resource* res, std::uint32_t paramsId)
    {
        auto* host = static_cast<MockDmabufHost*>(wl_resource_get_user_data(res));
        wl_resource* pRes =
            wl_resource_create(client, &zwp_linux_buffer_params_v1_interface, wl_resource_get_version(res), paramsId);
        auto* p = new ServerParams();
        p->host = host;
        wl_resource_set_implementation(pRes, &paramsIface(), p, paramsOnDestroy);
    }
    static void feedbackOnDestroy(wl_resource* res)
    {
        auto* host = static_cast<MockDmabufHost*>(wl_resource_get_user_data(res));
        if (host) {
            std::lock_guard<std::mutex> lk(host->mutex);
            if (host->activeDefaultFeedback == res) {
                host->activeDefaultFeedback = nullptr;
            }
        }
    }
    static void sendTrancheUpdateWithoutTable(wl_resource* fbRes)
    {
        wl_array devArr;
        wl_array_init(&devArr);
        dev_t dummyDev = 0;
        if (void* ptr = wl_array_add(&devArr, sizeof(dummyDev))) {
            std::memcpy(ptr, &dummyDev, sizeof(dummyDev));
        }
        zwp_linux_dmabuf_feedback_v1_send_main_device(fbRes, &devArr);
        zwp_linux_dmabuf_feedback_v1_send_tranche_target_device(fbRes, &devArr);
        wl_array_release(&devArr);

        wl_array idxArr;
        wl_array_init(&idxArr);
        const std::uint16_t indices[1] = {0};
        if (void* ptr = wl_array_add(&idxArr, sizeof(indices))) {
            std::memcpy(ptr, indices, sizeof(indices));
        }
        zwp_linux_dmabuf_feedback_v1_send_tranche_formats(fbRes, &idxArr);
        wl_array_release(&idxArr);

        zwp_linux_dmabuf_feedback_v1_send_tranche_flags(fbRes, 0);
        zwp_linux_dmabuf_feedback_v1_send_tranche_done(fbRes);
        zwp_linux_dmabuf_feedback_v1_send_done(fbRes);
    }

    static void dmabufGetDefaultFeedback(wl_client* client, wl_resource* res, std::uint32_t id)
    {
        auto* host = static_cast<MockDmabufHost*>(wl_resource_get_user_data(res));
        wl_resource* fbRes =
            wl_resource_create(client, &zwp_linux_dmabuf_feedback_v1_interface, wl_resource_get_version(res), id);
        wl_resource_set_implementation(fbRes, &kFeedbackIface, host, feedbackOnDestroy);
        if (host) {
            std::lock_guard<std::mutex> lk(host->mutex);
            host->activeDefaultFeedback = fbRes;
        }
        sendLinearFeedback(fbRes);
    }
    static void dmabufGetSurfaceFeedback(wl_client* client, wl_resource* res, std::uint32_t id, wl_resource*)
    {
        wl_resource* fbRes =
            wl_resource_create(client, &zwp_linux_dmabuf_feedback_v1_interface, wl_resource_get_version(res), id);
        wl_resource_set_implementation(fbRes, &kFeedbackIface, nullptr, nullptr);
        sendLinearFeedback(fbRes);
    }
    static constexpr struct zwp_linux_dmabuf_v1_interface kDmabufIface = {
        .destroy = dmabufDestroy,
        .create_params = dmabufCreateParams,
        .get_default_feedback = dmabufGetDefaultFeedback,
        .get_surface_feedback = dmabufGetSurfaceFeedback,
    };
    static void bindDmabuf(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
    {
        wl_resource* res = wl_resource_create(client, &zwp_linux_dmabuf_v1_interface, std::min(version, 4u), id);
        wl_resource_set_implementation(res, &kDmabufIface, data, nullptr);
    }

#ifdef PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ
    static void syncobjTimelineDestroy(wl_client*, wl_resource* res)
    {
        wl_resource_destroy(res);
    }
    static constexpr struct wp_linux_drm_syncobj_timeline_v1_interface kSyncobjTimelineIface = {
        .destroy = syncobjTimelineDestroy,
    };
    static void syncobjTimelineOnDestroy(wl_resource* res)
    {
        auto* tl = static_cast<ServerSyncobjTimeline*>(wl_resource_get_user_data(res));
        if (tl) {
            if (tl->host && tl->host->serverDrmFd >= 0 && tl->handle != 0) {
                drmSyncobjDestroy(tl->host->serverDrmFd, tl->handle);
            }
            delete tl;
        }
    }

    static void syncobjSurfDestroy(wl_client*, wl_resource* res)
    {
        wl_resource_destroy(res);
    }
    static void syncobjSurfSetAcquire(wl_client*, wl_resource* res, wl_resource* tlRes, std::uint32_t ptHi,
                                      std::uint32_t ptLo)
    {
        auto* sss = static_cast<ServerSyncobjSurface*>(wl_resource_get_user_data(res));
        auto* tl = static_cast<ServerSyncobjTimeline*>(wl_resource_get_user_data(tlRes));
        if (sss) {
            sss->pendingAcquireTimeline = tl;
            sss->pendingAcquirePoint = (static_cast<std::uint64_t>(ptHi) << 32) | static_cast<std::uint64_t>(ptLo);
            sss->hasPendingAcquire = true;
        }
    }
    static void syncobjSurfSetRelease(wl_client*, wl_resource* res, wl_resource* tlRes, std::uint32_t ptHi,
                                      std::uint32_t ptLo)
    {
        auto* sss = static_cast<ServerSyncobjSurface*>(wl_resource_get_user_data(res));
        auto* tl = static_cast<ServerSyncobjTimeline*>(wl_resource_get_user_data(tlRes));
        if (sss) {
            sss->pendingReleaseTimeline = tl;
            sss->pendingReleasePoint = (static_cast<std::uint64_t>(ptHi) << 32) | static_cast<std::uint64_t>(ptLo);
            sss->hasPendingRelease = true;
        }
    }
    static constexpr struct wp_linux_drm_syncobj_surface_v1_interface kSyncobjSurfIface = {
        .destroy = syncobjSurfDestroy,
        .set_acquire_point = syncobjSurfSetAcquire,
        .set_release_point = syncobjSurfSetRelease,
    };
    static void syncobjSurfOnDestroy(wl_resource* res)
    {
        auto* sss = static_cast<ServerSyncobjSurface*>(wl_resource_get_user_data(res));
        if (sss) {
            if (sss->surface && sss->surface->syncobjSurface == sss) {
                sss->surface->syncobjSurface = nullptr;
            }
            delete sss;
        }
    }

    static void syncobjMgrDestroy(wl_client*, wl_resource* res)
    {
        wl_resource_destroy(res);
    }
    static void syncobjMgrGetSurface(wl_client* client, wl_resource* res, std::uint32_t id, wl_resource* surfRes)
    {
        auto* host = static_cast<MockDmabufHost*>(wl_resource_get_user_data(res));
        auto* ss = static_cast<ServerSurface*>(wl_resource_get_user_data(surfRes));
        wl_resource* sssRes = wl_resource_create(client, &wp_linux_drm_syncobj_surface_v1_interface, 1, id);
        auto* sss = new ServerSyncobjSurface();
        sss->host = host;
        sss->surface = ss;
        sss->resource = sssRes;
        if (ss) {
            ss->syncobjSurface = sss;
        }
        wl_resource_set_implementation(sssRes, &kSyncobjSurfIface, sss, syncobjSurfOnDestroy);
    }
    static void syncobjMgrImportTimeline(wl_client* client, wl_resource* res, std::uint32_t id, std::int32_t fd)
    {
        auto* host = static_cast<MockDmabufHost*>(wl_resource_get_user_data(res));
        wl_resource* tlRes = wl_resource_create(client, &wp_linux_drm_syncobj_timeline_v1_interface, 1, id);
        auto* tl = new ServerSyncobjTimeline();
        tl->host = host;
        if (host && host->serverDrmFd >= 0 && fd >= 0) {
            std::uint32_t h = 0;
            if (drmSyncobjFDToHandle(host->serverDrmFd, fd, &h) == 0) {
                tl->handle = h;
            }
        }
        if (fd >= 0) {
            ::close(fd);
        }
        wl_resource_set_implementation(tlRes, &kSyncobjTimelineIface, tl, syncobjTimelineOnDestroy);
    }
    static constexpr struct wp_linux_drm_syncobj_manager_v1_interface kSyncobjMgrIface = {
        .destroy = syncobjMgrDestroy,
        .get_surface = syncobjMgrGetSurface,
        .import_timeline = syncobjMgrImportTimeline,
    };
    static void bindSyncobjMgr(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
    {
        wl_resource* res =
            wl_resource_create(client, &wp_linux_drm_syncobj_manager_v1_interface, std::min(version, 1u), id);
        wl_resource_set_implementation(res, &kSyncobjMgrIface, data, nullptr);
    }
#endif

    // Minimal wl_shm for fallback verification.
    static void shmPoolCreateBuf(wl_client* client, wl_resource* res, std::uint32_t id, std::int32_t, std::int32_t w,
                                 std::int32_t h, std::int32_t, std::uint32_t)
    {
        auto* host = static_cast<MockDmabufHost*>(wl_resource_get_user_data(res));
        wl_resource* bufRes = wl_resource_create(client, &wl_buffer_interface, 1, id);
        auto* sb = new ServerBuffer();
        sb->host = host;
        sb->resource = bufRes;
        sb->isDmabuf = false;
        sb->width = w;
        sb->height = h;
        wl_resource_set_implementation(bufRes, &kBufIface, sb, bufOnDestroy);
    }
    static void shmPoolDestroy(wl_client*, wl_resource* res)
    {
        wl_resource_destroy(res);
    }
    static void shmPoolResize(wl_client*, wl_resource*, std::int32_t)
    {
    }
    static constexpr struct wl_shm_pool_interface kShmPoolIface = {
        .create_buffer = shmPoolCreateBuf,
        .destroy = shmPoolDestroy,
        .resize = shmPoolResize,
    };
    static void shmCreatePool(wl_client* client, wl_resource* res, std::uint32_t id, std::int32_t fd, std::int32_t)
    {
        if (fd >= 0) {
            ::close(fd);
        }
        wl_resource* poolRes = wl_resource_create(client, &wl_shm_pool_interface, 1, id);
        wl_resource_set_implementation(poolRes, &kShmPoolIface, wl_resource_get_user_data(res), nullptr);
    }
    static void shmRelease(wl_client*, wl_resource* res)
    {
        wl_resource_destroy(res);
    }
    static constexpr struct wl_shm_interface kShmIface = {
        .create_pool = shmCreatePool,
        .release = shmRelease,
    };
    static void bindShm(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
    {
        wl_resource* res = wl_resource_create(client, &wl_shm_interface, std::min(version, 2u), id);
        wl_resource_set_implementation(res, &kShmIface, data, nullptr);
        wl_shm_send_format(res, WL_SHM_FORMAT_ARGB8888);
        wl_shm_send_format(res, WL_SHM_FORMAT_XRGB8888);
    }

    // Minimal wl_compositor + wl_surface.
    static void surfDestroy(wl_client*, wl_resource* res)
    {
        wl_resource_destroy(res);
    }
    static void surfAttach(wl_client*, wl_resource* res, wl_resource* bufRes, std::int32_t, std::int32_t)
    {
        auto* ss = static_cast<ServerSurface*>(wl_resource_get_user_data(res));
        if (ss) {
            ss->pendingBuffer = bufRes ? static_cast<ServerBuffer*>(wl_resource_get_user_data(bufRes)) : nullptr;
        }
    }
    static void surfDamage(wl_client*, wl_resource*, std::int32_t, std::int32_t, std::int32_t, std::int32_t)
    {
    }
    static void surfFrame(wl_client* client, wl_resource* res, std::uint32_t cbId)
    {
        auto* ss = static_cast<ServerSurface*>(wl_resource_get_user_data(res));
        wl_resource* cb = wl_resource_create(client, &wl_callback_interface, 1, cbId);
        if (ss) {
            ss->pendingFrameCb = cb;
        }
    }
    static void surfSetOpaque(wl_client*, wl_resource*, wl_resource*)
    {
    }
    static void surfSetInput(wl_client*, wl_resource*, wl_resource*)
    {
    }
    static void surfCommit(wl_client*, wl_resource* res)
    {
        auto* ss = static_cast<ServerSurface*>(wl_resource_get_user_data(res));
        if (!ss || !ss->host) {
            return;
        }
        if (ss->xdgSurfaceRes && ss->toplevelRes && !ss->initialConfigureSent) {
            ss->initialConfigureSent = true;
            wl_array states;
            wl_array_init(&states);
            xdg_toplevel_send_configure(ss->toplevelRes, 0, 0, &states);
            wl_array_release(&states);
            xdg_surface_send_configure(ss->xdgSurfaceRes, ss->host->nextSerial++);
        }
        if (ss->pendingBuffer) {
            ServerBuffer* sb = ss->pendingBuffer;
            ss->pendingBuffer = nullptr;
            bool sendWlBufferRelease = true;
#ifdef PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ
            if (ServerSyncobjSurface* sss = ss->syncobjSurface) {
                const bool hasAcq = sss->hasPendingAcquire;
                const bool hasRel = sss->hasPendingRelease;
                ServerSyncobjTimeline* acqTl = sss->pendingAcquireTimeline;
                const std::uint64_t acqPt = sss->pendingAcquirePoint;
                ServerSyncobjTimeline* relTl = sss->pendingReleaseTimeline;
                const std::uint64_t relPt = sss->pendingReleasePoint;
                sss->hasPendingAcquire = false;
                sss->hasPendingRelease = false;
                sss->pendingAcquireTimeline = nullptr;
                sss->pendingReleaseTimeline = nullptr;

                if (!sb->isDmabuf) {
                    {
                        std::lock_guard<std::mutex> lk(ss->host->mutex);
                        ++ss->host->syncobjProtocolErrors;
                    }
                    wl_resource_post_error(sss->resource, WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_UNSUPPORTED_BUFFER,
                                           "non-dmabuf buffer committed on syncobj surface");
                    return;
                }
                if (!hasAcq || !acqTl) {
                    {
                        std::lock_guard<std::mutex> lk(ss->host->mutex);
                        ++ss->host->syncobjProtocolErrors;
                    }
                    wl_resource_post_error(sss->resource, WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_ACQUIRE_POINT,
                                           "missing acquire point");
                    return;
                }
                if (!hasRel || !relTl) {
                    {
                        std::lock_guard<std::mutex> lk(ss->host->mutex);
                        ++ss->host->syncobjProtocolErrors;
                    }
                    wl_resource_post_error(sss->resource, WP_LINUX_DRM_SYNCOBJ_SURFACE_V1_ERROR_NO_RELEASE_POINT,
                                           "missing release point");
                    return;
                }

                if (ss->host->serverDrmFd >= 0 && acqTl->handle != 0) {
                    struct timespec ts{};
                    ::clock_gettime(CLOCK_MONOTONIC, &ts);
                    const std::int64_t absTimeoutNs =
                        static_cast<std::int64_t>(ts.tv_sec) * 1'000'000'000LL + ts.tv_nsec + 1'000'000'000LL;
                    std::uint64_t pt = acqPt;
                    if (drmSyncobjTimelineWait(ss->host->serverDrmFd, &acqTl->handle, &pt, 1, absTimeoutNs,
                                               DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT, nullptr)
                        != 0) {
                        std::lock_guard<std::mutex> lk(ss->host->mutex);
                        ++ss->host->syncobjSyncFailures;
                    }
                }
                if (ss->host->serverDrmFd >= 0 && relTl->handle != 0) {
                    std::uint64_t pt = relPt;
                    if (drmSyncobjTimelineSignal(ss->host->serverDrmFd, &relTl->handle, &pt, 1) != 0) {
                        std::lock_guard<std::mutex> lk(ss->host->mutex);
                        ++ss->host->syncobjSyncFailures;
                    }
                }
                {
                    std::lock_guard<std::mutex> lk(ss->host->mutex);
                    ++ss->host->syncobjCommits;
                }
                if (ss->host->omitWlBufferReleaseOnSyncobj) {
                    sendWlBufferRelease = false;
                }
            }
#endif
            {
                std::lock_guard<std::mutex> lk(ss->host->mutex);
                if (sb->isDmabuf) {
                    CommittedDmabuf c{};
                    c.fd = sb->fd >= 0 ? ::fcntl(sb->fd, F_DUPFD_CLOEXEC, 0) : -1;
                    c.width = sb->width;
                    c.height = sb->height;
                    c.drmFormat = sb->drmFormat;
                    c.modifier = sb->modifier;
                    c.offset = sb->offset;
                    c.stride = sb->stride;
                    ss->host->committedDmabufs.push_back(c);
                } else {
                    ++ss->host->shmCommits;
                }
            }
            if (sendWlBufferRelease && sb->resource) {
                wl_buffer_send_release(sb->resource);
            }
        }
        if (ss->pendingFrameCb) {
            wl_callback_send_done(ss->pendingFrameCb, 16);
            wl_resource_destroy(ss->pendingFrameCb);
            ss->pendingFrameCb = nullptr;
        }
    }
    static void surfSetTransform(wl_client*, wl_resource*, std::int32_t)
    {
    }
    static void surfSetScale(wl_client*, wl_resource*, std::int32_t)
    {
    }
    static void surfDamageBuf(wl_client*, wl_resource*, std::int32_t, std::int32_t, std::int32_t, std::int32_t)
    {
    }
    static void surfOffset(wl_client*, wl_resource*, std::int32_t, std::int32_t)
    {
    }
    static const struct wl_surface_interface& surfIface() noexcept
    {
        static const struct wl_surface_interface iface = []() {
            struct wl_surface_interface v{};
            v.destroy = surfDestroy;
            v.attach = surfAttach;
            v.damage = surfDamage;
            v.frame = surfFrame;
            v.set_opaque_region = surfSetOpaque;
            v.set_input_region = surfSetInput;
            v.commit = surfCommit;
            v.set_buffer_transform = surfSetTransform;
            v.set_buffer_scale = surfSetScale;
            v.damage_buffer = surfDamageBuf;
            v.offset = surfOffset;
            return v;
        }();
        return iface;
    }
    static void surfOnDestroy(wl_resource* res)
    {
        auto* ss = static_cast<ServerSurface*>(wl_resource_get_user_data(res));
        if (ss) {
#ifdef PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ
            if (ss->syncobjSurface) {
                ss->syncobjSurface->surface = nullptr;
                ss->syncobjSurface = nullptr;
            }
#endif
            if (ss->toplevelRes) {
                wl_resource_set_user_data(ss->toplevelRes, nullptr);
            }
            if (ss->xdgSurfaceRes) {
                wl_resource_set_user_data(ss->xdgSurfaceRes, nullptr);
            }
            if (ss->host) {
                std::lock_guard<std::mutex> lk(ss->host->mutex);
                if (ss->host->activeXdgSurface == ss->xdgSurfaceRes) {
                    ss->host->activeXdgSurface = nullptr;
                }
                if (ss->host->activeToplevel == ss->toplevelRes) {
                    ss->host->activeToplevel = nullptr;
                }
            }
            delete ss;
        }
    }
    static void compCreateSurface(wl_client* client, wl_resource* res, std::uint32_t id)
    {
        auto* host = static_cast<MockDmabufHost*>(wl_resource_get_user_data(res));
        wl_resource* sRes = wl_resource_create(client, &wl_surface_interface, wl_resource_get_version(res), id);
        auto* ss = new ServerSurface();
        ss->host = host;
        ss->surfaceRes = sRes;
        wl_resource_set_implementation(sRes, &surfIface(), ss, surfOnDestroy);
    }
    static void compCreateRegion(wl_client* client, wl_resource*, std::uint32_t id)
    {
        wl_resource_create(client, &wl_region_interface, 1, id);
    }
    static const struct wl_compositor_interface& compIface() noexcept
    {
        static const struct wl_compositor_interface iface = []() {
            struct wl_compositor_interface v{};
            v.create_surface = compCreateSurface;
            v.create_region = compCreateRegion;
            return v;
        }();
        return iface;
    }
    static void bindComp(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
    {
        wl_resource* res = wl_resource_create(client, &wl_compositor_interface, std::min(version, 6u), id);
        wl_resource_set_implementation(res, &compIface(), data, nullptr);
    }

    // Minimal xdg_wm_base / xdg_surface / xdg_toplevel.
    static void tlDestroy(wl_client*, wl_resource* res)
    {
        wl_resource_destroy(res);
    }
    static void tlNoopStr(wl_client*, wl_resource*, const char*)
    {
    }
    static void tlNoopRes(wl_client*, wl_resource*, wl_resource*)
    {
    }
    static void tlNoopMenu(wl_client*, wl_resource*, wl_resource*, std::uint32_t, std::int32_t, std::int32_t)
    {
    }
    static void tlNoopMove(wl_client*, wl_resource*, wl_resource*, std::uint32_t)
    {
    }
    static void tlNoopResize(wl_client*, wl_resource*, wl_resource*, std::uint32_t, std::uint32_t)
    {
    }
    static void tlNoopSize(wl_client*, wl_resource*, std::int32_t, std::int32_t)
    {
    }
    static void tlNoopVoid(wl_client*, wl_resource*)
    {
    }
    static constexpr struct xdg_toplevel_interface kTlIface = {
        .destroy = tlDestroy,
        .set_parent = tlNoopRes,
        .set_title = tlNoopStr,
        .set_app_id = tlNoopStr,
        .show_window_menu = tlNoopMenu,
        .move = tlNoopMove,
        .resize = tlNoopResize,
        .set_max_size = tlNoopSize,
        .set_min_size = tlNoopSize,
        .set_maximized = tlNoopVoid,
        .unset_maximized = tlNoopVoid,
        .set_fullscreen = tlNoopRes,
        .unset_fullscreen = tlNoopVoid,
        .set_minimized = tlNoopVoid,
    };
    static void tlOnDestroy(wl_resource* res)
    {
        auto* ss = static_cast<ServerSurface*>(wl_resource_get_user_data(res));
        if (ss) {
            if (ss->toplevelRes == res) {
                ss->toplevelRes = nullptr;
            }
            if (ss->host) {
                std::lock_guard<std::mutex> lk(ss->host->mutex);
                if (ss->host->activeToplevel == res) {
                    ss->host->activeToplevel = nullptr;
                }
            }
        }
    }
    static void xsOnDestroy(wl_resource* res)
    {
        auto* ss = static_cast<ServerSurface*>(wl_resource_get_user_data(res));
        if (ss) {
            if (ss->xdgSurfaceRes == res) {
                ss->xdgSurfaceRes = nullptr;
            }
            if (ss->host) {
                std::lock_guard<std::mutex> lk(ss->host->mutex);
                if (ss->host->activeXdgSurface == res) {
                    ss->host->activeXdgSurface = nullptr;
                }
            }
        }
    }
    static void xsDestroy(wl_client*, wl_resource* res)
    {
        wl_resource_destroy(res);
    }
    static void xsGetToplevel(wl_client* client, wl_resource* res, std::uint32_t id)
    {
        auto* ss = static_cast<ServerSurface*>(wl_resource_get_user_data(res));
        wl_resource* tlRes = wl_resource_create(client, &xdg_toplevel_interface, wl_resource_get_version(res), id);
        wl_resource_set_implementation(tlRes, &kTlIface, ss, tlOnDestroy);
        if (ss) {
            ss->toplevelRes = tlRes;
            std::lock_guard<std::mutex> lk(ss->host->mutex);
            ss->host->activeToplevel = tlRes;
        }
    }
    static void xsGetPopup(wl_client*, wl_resource*, std::uint32_t, wl_resource*, wl_resource*)
    {
    }
    static void xsSetGeom(wl_client*, wl_resource*, std::int32_t, std::int32_t, std::int32_t, std::int32_t)
    {
    }
    static void xsAck(wl_client*, wl_resource*, std::uint32_t)
    {
    }
    static constexpr struct xdg_surface_interface kXsIface = {
        .destroy = xsDestroy,
        .get_toplevel = xsGetToplevel,
        .get_popup = xsGetPopup,
        .set_window_geometry = xsSetGeom,
        .ack_configure = xsAck,
    };
    static void wmDestroy(wl_client*, wl_resource* res)
    {
        wl_resource_destroy(res);
    }
    static void wmCreatePos(wl_client*, wl_resource*, std::uint32_t)
    {
    }
    static void wmGetXdgSurf(wl_client* client, wl_resource* res, std::uint32_t id, wl_resource* surfRes)
    {
        auto* ss = static_cast<ServerSurface*>(wl_resource_get_user_data(surfRes));
        wl_resource* xsRes = wl_resource_create(client, &xdg_surface_interface, wl_resource_get_version(res), id);
        wl_resource_set_implementation(xsRes, &kXsIface, ss, xsOnDestroy);
        if (ss) {
            ss->xdgSurfaceRes = xsRes;
            std::lock_guard<std::mutex> lk(ss->host->mutex);
            ss->host->activeXdgSurface = xsRes;
        }
    }
    static void wmPong(wl_client*, wl_resource*, std::uint32_t)
    {
    }
    static constexpr struct xdg_wm_base_interface kWmIface = {
        .destroy = wmDestroy,
        .create_positioner = wmCreatePos,
        .get_xdg_surface = wmGetXdgSurf,
        .pong = wmPong,
    };
    static void bindWm(wl_client* client, void* data, std::uint32_t version, std::uint32_t id)
    {
        wl_resource* res = wl_resource_create(client, &xdg_wm_base_interface, std::min(version, 6u), id);
        wl_resource_set_implementation(res, &kWmIface, data, nullptr);
    }

    static int onWakeFd(int fd, std::uint32_t, void* data)
    {
        std::uint64_t val = 0;
        (void)::read(fd, &val, sizeof(val));
        auto* host = static_cast<MockDmabufHost*>(data);
        if (!host) {
            return 0;
        }
        std::int32_t rw = 0;
        std::int32_t rh = 0;
        bool doFeedbackUpdate = false;
        wl_resource* xs = nullptr;
        wl_resource* tl = nullptr;
        wl_resource* defFb = nullptr;
        {
            std::lock_guard<std::mutex> lk(host->mutex);
            rw = host->pendingResizeW;
            rh = host->pendingResizeH;
            host->pendingResizeW = 0;
            host->pendingResizeH = 0;
            doFeedbackUpdate = host->pendingFeedbackUpdate;
            host->pendingFeedbackUpdate = false;
            xs = host->activeXdgSurface;
            tl = host->activeToplevel;
            defFb = host->activeDefaultFeedback;
        }
        if (doFeedbackUpdate && defFb) {
            sendTrancheUpdateWithoutTable(defFb);
            wl_display_flush_clients(host->display);
        }
        if (rw > 0 && rh > 0 && xs && tl) {
            wl_array states;
            wl_array_init(&states);
            xdg_toplevel_send_configure(tl, rw, rh, &states);
            wl_array_release(&states);
            xdg_surface_send_configure(xs, host->nextSerial++);
            wl_display_flush_clients(host->display);
        }
        return 0;
    }

    bool start()
    {
        display = wl_display_create();
        if (!display) {
            return false;
        }
        const char* sock = wl_display_add_socket_auto(display);
        if (!sock) {
            wl_display_destroy(display);
            display = nullptr;
            return false;
        }
        socketName = sock;
        wl_global_create(display, &wl_compositor_interface, 6, this, bindComp);
        wl_global_create(display, &wl_shm_interface, 2, this, bindShm);
        wl_global_create(display, &xdg_wm_base_interface, 6, this, bindWm);
        wl_global_create(display, &zwp_linux_dmabuf_v1_interface, 4, this, bindDmabuf);
#ifdef PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ
        if (advertiseSyncobj) {
            for (int i = 128; i < 136; ++i) {
                const std::string path = "/dev/dri/renderD" + std::to_string(i);
                const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
                if (fd < 0) {
                    continue;
                }
                std::uint64_t cap = 0;
                if (drmGetCap(fd, DRM_CAP_SYNCOBJ_TIMELINE, &cap) == 0 && cap != 0) {
                    serverDrmFd = fd;
                    break;
                }
                ::close(fd);
            }
            wl_global_create(display, &wp_linux_drm_syncobj_manager_v1_interface, 1, this, bindSyncobjMgr);
        }
#endif

        wakeFd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        wakeSource =
            wl_event_loop_add_fd(wl_display_get_event_loop(display), wakeFd, WL_EVENT_READABLE, onWakeFd, this);

        running.store(true, std::memory_order_release);
        thread = std::thread([this]() {
            wl_event_loop* loop = wl_display_get_event_loop(display);
            while (running.load(std::memory_order_acquire)) {
                wl_display_flush_clients(display);
                wl_event_loop_dispatch(loop, 10);
            }
            wl_display_flush_clients(display);
        });
        return true;
    }

    void requestResize(std::int32_t w, std::int32_t h)
    {
        {
            std::lock_guard<std::mutex> lk(mutex);
            pendingResizeW = w;
            pendingResizeH = h;
        }
        const std::uint64_t one = 1;
        (void)::write(wakeFd, &one, sizeof(one));
    }

    void requestFeedbackUpdateWithoutTable()
    {
        {
            std::lock_guard<std::mutex> lk(mutex);
            pendingFeedbackUpdate = true;
        }
        const std::uint64_t one = 1;
        (void)::write(wakeFd, &one, sizeof(one));
    }

    void stop()
    {
        running.store(false, std::memory_order_release);
        if (wakeFd >= 0) {
            const std::uint64_t one = 1;
            (void)::write(wakeFd, &one, sizeof(one));
        }
        if (thread.joinable()) {
            thread.join();
        }
        {
            std::lock_guard<std::mutex> lk(mutex);
            for (auto& c : committedDmabufs) {
                if (c.fd >= 0) {
                    ::close(c.fd);
                    c.fd = -1;
                }
            }
            committedDmabufs.clear();
        }
        if (wakeSource) {
            wl_event_source_remove(wakeSource);
            wakeSource = nullptr;
        }
        if (display) {
            wl_display_destroy(display);
            display = nullptr;
        }
        if (wakeFd >= 0) {
            ::close(wakeFd);
            wakeFd = -1;
        }
#ifdef PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ
        if (serverDrmFd >= 0) {
            ::close(serverDrmFd);
            serverDrmFd = -1;
        }
#endif
    }

    ~MockDmabufHost()
    {
        stop();
    }
};

} // namespace

class TestPhase3Dmabuf : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void cleanupTestCase();

    void dmabufSwapchainVulkanExportAndReadback();
    void nestedWaylandDmabufZeroCopyPresentationAndShmFallback();
    void nestedWaylandExplicitSyncobjProtocolAndNoRelease();

private:
    std::unique_ptr<ScopedRuntimeDir> m_runtimeDir;
    GpuDevice m_device;
};

void TestPhase3Dmabuf::initTestCase()
{
    m_runtimeDir = std::make_unique<ScopedRuntimeDir>();
    QVERIFY(m_runtimeDir->isValid());
    QCOMPARE(QGuiApplication::platformName(), QStringLiteral("phosphor"));
    QVERIFY2(m_device.initVulkan(/*enableValidation=*/true), qPrintable(m_device.lastError()));
    QCOMPARE(m_device.validationErrorCount(), std::uint64_t{0});
}

void TestPhase3Dmabuf::cleanupTestCase()
{
    QCOMPARE(m_device.validationErrorCount(), std::uint64_t{0});
    m_device.shutdown();
    m_runtimeDir.reset();
}

void TestPhase3Dmabuf::dmabufSwapchainVulkanExportAndReadback()
{
    if (!m_device.canExportDmabuf()) {
        QSKIP("Vulkan device lacks external_memory_dma_buf / image_drm_format_modifier");
    }

    DmabufSwapchain sc;
    const std::vector<DrmFormatModifier> linearPref = {
        {DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR},
        {DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR},
    };
    QVERIFY(sc.ensureSize(m_device, QSize(160, 120), linearPref));
    QVERIFY(sc.isValid());
    QCOMPARE(sc.pixelSize(), QSize(160, 120));
    QCOMPARE(sc.drmModifier(), std::uint64_t{DRM_FORMAT_MOD_LINEAR});

    DmabufSwapchain::Slot* slot = sc.acquireNext();
    QVERIFY(slot != nullptr);
    QVERIFY(slot->ownedFd >= 0);
    QVERIFY(slot->exportInfo.planeCount >= 1);
    QVERIFY(slot->exportInfo.planes[0].stride >= 160u * 4u);
    QVERIFY(sc.prepareSlotForRender(m_device, *slot));

    // Render solid cyan (0, 255, 255, 255) through a clear-load render target.
    // DmabufSwapchain slots use PreserveColorContents, so beginPass preserves undamaged pixels.
    QRhi* rhi = m_device.rhi();
    QRhiTextureRenderTargetDescription clearRtDesc;
    clearRtDesc.setColorAttachments({QRhiColorAttachment(slot->texture.get())});
    std::unique_ptr<QRhiRenderPassDescriptor> clearRp;
    auto clearRt = std::unique_ptr<QRhiTextureRenderTarget>(rhi->newTextureRenderTarget(clearRtDesc));
    clearRp.reset(clearRt->newCompatibleRenderPassDescriptor());
    clearRt->setRenderPassDescriptor(clearRp.get());
    QVERIFY(clearRt->create());

    QRhiCommandBuffer* cb = nullptr;
    QCOMPARE(rhi->beginOffscreenFrame(&cb), QRhi::FrameOpSuccess);
    cb->beginPass(clearRt.get(), QColor(0, 255, 255, 255), {1.0f, 0});
    cb->endPass();
    QCOMPARE(rhi->endOffscreenFrame(), QRhi::FrameOpSuccess);
    sc.markPresented(slot->index);

    int syncFd = -1;
    const auto syncFdGuard = qScopeGuard([&]() {
        if (syncFd >= 0) {
            ::close(syncFd);
            syncFd = -1;
        }
    });
    QVERIFY(sc.exportSlotAfterRender(m_device, *slot, syncFd));
    if (syncFd >= 0) {
        QVERIFY(waitSyncFile(syncFd, 1000));
        QVERIFY(importDmabufSyncFile(slot->ownedFd, syncFd, /*writeFence=*/true));
        // Import a read fence and confirm exportDmabufSyncFile(forWrite=true) exports it cleanly.
        QVERIFY(importDmabufSyncFile(slot->ownedFd, syncFd, /*writeFence=*/false));
        int forWriteFence = exportDmabufSyncFile(slot->ownedFd, /*forWrite=*/true);
        const auto forWriteGuard = qScopeGuard([&]() {
            if (forWriteFence >= 0) {
                ::close(forWriteFence);
            }
        });
        QVERIFY(forWriteFence >= 0);
        QVERIFY(waitSyncFile(forWriteFence, 1000));
    }

    QImage img;
    QVERIFY(sc.readbackLastPresented(m_device, img));
    QCOMPARE(img.size(), QSize(160, 120));
    verifyPixelNear(img, 40, 40, 0, 255, 255, 255);

    clearRt.reset();
    clearRp.reset();

    // Resizing must retire all 3 prior buffer keys.
    std::vector<std::uint64_t> retiredKeys;
    const auto collectRetired = [](void* userData, std::uint64_t key) {
        static_cast<std::vector<std::uint64_t>*>(userData)->push_back(key);
    };
    QVERIFY(sc.ensureSize(m_device, QSize(120, 80), linearPref, collectRetired, &retiredKeys));
    QCOMPARE(retiredKeys.size(), std::size_t{3});
    sc.reset();
    QCOMPARE(sc.drmModifier(), kDrmFormatModInvalid);
    QCOMPARE(m_device.validationErrorCount(), std::uint64_t{0});
}

void TestPhase3Dmabuf::nestedWaylandDmabufZeroCopyPresentationAndShmFallback()
{
    if (!m_device.canExportDmabuf()) {
        QSKIP("Vulkan device lacks external_memory_dma_buf / image_drm_format_modifier");
    }

    MockDmabufHost host;
    QVERIFY(host.start());

    // 1. Nested Phosphor with WaylandBackend + Renderer against dmabuf-capable host.
    Renderer renderer;
    QVERIFY(renderer.init(&m_device));
    const auto rendererGuard = qScopeGuard([&]() {
        renderer.shutdown();
    });

    std::vector<OutputSpec> specs;
    specs.push_back(OutputSpec{"WL-1", 160, 120, 60000, 0, 0, 1.0});
    auto backendPtr = std::make_unique<WaylandBackend>(std::move(specs), host.socketName);
    WaylandBackend* const waylandBackend = backendPtr.get();

    Compositor comp;
    const auto compGuard = qScopeGuard([&]() {
        comp.shutdown();
    });
    comp.setBackgroundColor({1.0f, 0.0f, 1.0f, 1.0f}); // Solid magenta
    QVERIFY(comp.init(std::move(backendPtr)));

    QVERIFY2(waylandBackend->supportsDmabufPresent(), "WaylandBackend did not enable dma-buf on v4 dmabuf host");
    QVERIFY(!waylandBackend->needsReadbackPresent());

    QCOMPARE(renderer.renderFrame(comp, 16, /*forceRenderAll=*/true), std::uint32_t{1});
    QCOMPARE(waylandBackend->dmabufFramesPresentedCount(), std::uint64_t{1});
    QCOMPARE(waylandBackend->shmFramesPresentedCount(), std::uint64_t{0});

    // Wait for host server thread to receive the committed dma-buf wl_buffer.
    QElapsedTimer deadline;
    deadline.start();
    MockDmabufHost::CommittedDmabuf received{};
    while (deadline.elapsed() < 3000) {
        (void)waylandBackend->dispatchEvents();
        {
            std::lock_guard<std::mutex> lk(host.mutex);
            if (!host.committedDmabufs.empty()) {
                received = host.committedDmabufs.back();
                received.fd = received.fd >= 0 ? ::fcntl(received.fd, F_DUPFD_CLOEXEC, 0) : -1;
                break;
            }
        }
        QTest::qWait(5);
    }
    const auto receivedFdGuard = qScopeGuard([&]() {
        if (received.fd >= 0) {
            ::close(received.fd);
        }
    });
    QVERIFY2(received.fd >= 0, "Host server did not receive committed dma-buf wl_buffer");
    QCOMPARE(received.width, 160);
    QCOMPARE(received.height, 120);
    QCOMPARE(received.drmFormat, std::uint32_t{DRM_FORMAT_XRGB8888});
    QCOMPARE(received.modifier, std::uint64_t{DRM_FORMAT_MOD_LINEAR});

    // Verify implicit write fence attached via DMA_BUF_IOCTL_IMPORT_SYNC_FILE signals cleanly.
    const int exportedWriteFence = exportDmabufSyncFile(received.fd, /*forWrite=*/false);
    const auto exportedFenceGuard = qScopeGuard([&]() {
        if (exportedWriteFence >= 0) {
            ::close(exportedWriteFence);
        }
    });
    if (exportedWriteFence >= 0) {
        QVERIFY(waitSyncFile(exportedWriteFence, 1000));
    }

    // Verify a second v4 feedback tranche update without resending format_table keeps
    // default feedback formats populated (drops from 2 initial entries to index {0} only).
    QCOMPARE(waylandBackend->preferredDmabufFormats(OutputId{}).size(), std::size_t{2});
    host.requestFeedbackUpdateWithoutTable();
    deadline.restart();
    std::vector<DrmFormatModifier> defaultFmts;
    while (deadline.elapsed() < 3000) {
        (void)waylandBackend->dispatchEvents();
        defaultFmts = waylandBackend->preferredDmabufFormats(OutputId{});
        if (defaultFmts.size() == 1) {
            break;
        }
        QTest::qWait(5);
    }
    QVERIFY(waylandBackend->supportsDmabufPresent());
    QCOMPARE(defaultFmts.size(), std::size_t{1});
    QCOMPARE(defaultFmts[0].drmFormat, std::uint32_t{DRM_FORMAT_XRGB8888});
    QCOMPARE(defaultFmts[0].modifier, std::uint64_t{DRM_FORMAT_MOD_LINEAR});

    // Import the received dma-buf fd into Vulkan and verify exact magenta pixels.
    QImage hostImported;
    QVERIFY(importDmabufAndReadback(m_device, received.fd, received.width, received.height, received.drmFormat,
                                    received.modifier, received.offset, received.stride, hostImported));
    verifyPixelNear(hostImported, 40, 40, 255, 0, 255, 255);

    // 2. Render a second frame after wl_buffer.release + frame callback, then trigger host resize to 112x84.
    deadline.restart();
    while (deadline.elapsed() < 2000) {
        (void)waylandBackend->dispatchEvents();
        OutputId oid;
        comp.outputs().forEach([&](OutputId id, const OutputHot&, const OutputCold&) {
            oid = id;
        });
        if (waylandBackend->canPresentOutput(oid)) {
            break;
        }
        QTest::qWait(5);
    }
    comp.setBackgroundColor({0.0f, 1.0f, 0.0f, 1.0f});
    comp.damageAllOutputs();
    QCOMPARE(renderer.renderFrame(comp, 32, /*forceRenderAll=*/false), std::uint32_t{1});
    QCOMPARE(waylandBackend->dmabufFramesPresentedCount(), std::uint64_t{2});

    // Trigger host resize to 112x84 and verify old dma-buf wl_buffers retire cleanly.
    host.requestResize(112, 84);
    bool resized = false;
    deadline.restart();
    while (deadline.elapsed() < 3000 && !resized) {
        (void)waylandBackend->dispatchEvents();
        comp.outputs().forEach([&](OutputId, const OutputHot& oh, const OutputCold&) {
            if (oh.pixelWidth == 112 && oh.pixelHeight == 84) {
                resized = true;
            }
        });
        QTest::qWait(5);
    }
    QVERIFY2(resized, "WaylandBackend did not resize output on host configure(112, 84)");
    QCOMPARE(renderer.renderFrame(comp, 48, /*forceRenderAll=*/true), std::uint32_t{1});

    deadline.restart();
    bool sawResizedDmabuf = false;
    while (deadline.elapsed() < 3000 && !sawResizedDmabuf) {
        (void)waylandBackend->dispatchEvents();
        {
            std::lock_guard<std::mutex> lk(host.mutex);
            for (const auto& c : host.committedDmabufs) {
                if (c.width == 112 && c.height == 84) {
                    sawResizedDmabuf = true;
                    break;
                }
            }
        }
        QTest::qWait(5);
    }
    QVERIFY2(sawResizedDmabuf, "Host server did not receive resized 112x84 dma-buf buffer");
    {
        std::lock_guard<std::mutex> lk(host.mutex);
        QVERIFY(host.dmabufBuffersDestroyed >= 1);
    }

    // 3. Verify explicit SHM readback fallback when forceShmPresent is enabled.
    Renderer shmRenderer;
    QVERIFY(shmRenderer.init(&m_device));
    const auto shmRendererGuard = qScopeGuard([&]() {
        shmRenderer.shutdown();
    });
    std::vector<OutputSpec> shmSpecs;
    shmSpecs.push_back(OutputSpec{"WL-SHM", 96, 64, 60000, 0, 0, 1.0});
    auto shmBackendPtr =
        std::make_unique<WaylandBackend>(std::move(shmSpecs), host.socketName, /*forceShmPresent=*/true);
    WaylandBackend* const shmBackend = shmBackendPtr.get();

    Compositor shmComp;
    const auto shmCompGuard = qScopeGuard([&]() {
        shmComp.shutdown();
    });
    QVERIFY(shmComp.init(std::move(shmBackendPtr)));
    QVERIFY(!shmBackend->supportsDmabufPresent());
    QVERIFY(shmBackend->needsReadbackPresent());
    QCOMPARE(shmRenderer.renderFrame(shmComp, 64, /*forceRenderAll=*/true), std::uint32_t{1});
    QCOMPARE(shmBackend->shmFramesPresentedCount(), std::uint64_t{1});
    QCOMPARE(shmBackend->dmabufFramesPresentedCount(), std::uint64_t{0});

    deadline.restart();
    int observedShmCommits = 0;
    while (deadline.elapsed() < 3000) {
        (void)shmBackend->dispatchEvents();
        {
            std::lock_guard<std::mutex> lk(host.mutex);
            observedShmCommits = host.shmCommits;
        }
        if (observedShmCommits >= 1) {
            break;
        }
        QTest::qWait(5);
    }
    QVERIFY2(observedShmCommits >= 1, "Host server did not receive SHM fallback commit");

    QCOMPARE(m_device.validationErrorCount(), std::uint64_t{0});
}

void TestPhase3Dmabuf::nestedWaylandExplicitSyncobjProtocolAndNoRelease()
{
#ifndef PHOSPHOR_HAVE_LINUX_DRM_SYNCOBJ
    QSKIP("Built without wp_linux_drm_syncobj_v1 support");
#else
    if (!m_device.canExportDmabuf()) {
        QSKIP("Vulkan device lacks external_memory_dma_buf / image_drm_format_modifier");
    }

    MockDmabufHost host;
    host.advertiseSyncobj = true;
    host.omitWlBufferReleaseOnSyncobj = true;
    QVERIFY(host.start());
    if (host.serverDrmFd < 0) {
        QSKIP("No DRM render node with DRM_CAP_SYNCOBJ_TIMELINE available");
    }

    Renderer renderer;
    QVERIFY(renderer.init(&m_device));
    const auto rendererGuard = qScopeGuard([&]() {
        renderer.shutdown();
    });

    std::vector<OutputSpec> specs;
    specs.push_back(OutputSpec{"WL-SYNC", 128, 96, 60000, 0, 0, 1.0});
    auto backendPtr = std::make_unique<WaylandBackend>(std::move(specs), host.socketName);
    WaylandBackend* const waylandBackend = backendPtr.get();

    Compositor comp;
    const auto compGuard = qScopeGuard([&]() {
        comp.shutdown();
    });
    QVERIFY(comp.init(std::move(backendPtr)));
    QVERIFY(waylandBackend->supportsDmabufPresent());

    OutputId oid;
    comp.outputs().forEach([&](OutputId id, const OutputHot&, const OutputCold&) {
        oid = id;
    });
    QVERIFY(oid.isValid());

    // Render 5 consecutive frames (> 3 swapchain slots) with NO wl_buffer.release from the host.
    // Explicit release timeline polling must unblock slots cleanly without starving or hanging.
    for (int frame = 0; frame < 5; ++frame) {
        comp.setBackgroundColor({static_cast<float>(frame % 2), 0.25f, 0.75f, 1.0f});
        comp.damageAllOutputs();
        QCOMPARE(renderer.renderFrame(comp, static_cast<std::uint32_t>((frame + 1) * 16),
                                      /*forceRenderAll=*/(frame == 0)),
                 std::uint32_t{1});

        QElapsedTimer deadline;
        deadline.start();
        while (deadline.elapsed() < 3000) {
            (void)waylandBackend->dispatchEvents();
            int commits = 0;
            {
                std::lock_guard<std::mutex> lk(host.mutex);
                commits = host.syncobjCommits;
            }
            if (commits >= frame + 1 && waylandBackend->canPresentOutput(oid)) {
                break;
            }
            QTest::qWait(5);
        }
    }
    QVERIFY(waylandBackend->hasExplicitSyncobj());
    QCOMPARE(waylandBackend->dmabufFramesPresentedCount(), std::uint64_t{5});
    {
        std::lock_guard<std::mutex> lk(host.mutex);
        QCOMPARE(host.syncobjProtocolErrors, 0);
        QCOMPARE(host.syncobjSyncFailures, 0);
        QCOMPARE(host.syncobjCommits, 5);
    }

    // Commit a dma-buf frame with renderDoneSyncFd == -1 on the same syncobj surface.
    // WaylandBackend must signal the acquire timeline point directly instead of raising no_acquire_point.
    DmabufSwapchain directSc;
    const std::vector<DrmFormatModifier> linearPref = {
        {DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR},
    };
    QVERIFY(directSc.ensureSize(m_device, QSize(128, 96), linearPref));
    DmabufSwapchain::Slot* directSlot = directSc.acquireNext();
    QVERIFY(directSlot != nullptr);
    DmabufExportInfo directInfo = directSlot->exportInfo;
    directInfo.bufferKey = 99999;
    OutputDamageRing::DamageList emptyDmg;
    QVERIFY(waylandBackend->presentDmabufFrame(oid, directInfo, /*renderDoneSyncFd=*/-1, emptyDmg));
    QElapsedTimer deadline;
    deadline.start();
    while (deadline.elapsed() < 3000) {
        (void)waylandBackend->dispatchEvents();
        int commits = 0;
        {
            std::lock_guard<std::mutex> lk(host.mutex);
            commits = host.syncobjCommits;
        }
        if (commits >= 6) {
            break;
        }
        QTest::qWait(5);
    }
    waylandBackend->retireDmabufBuffer(oid, directInfo.bufferKey);
    directSc.reset();
    {
        std::lock_guard<std::mutex> lk(host.mutex);
        QCOMPARE(host.syncobjProtocolErrors, 0);
        QCOMPARE(host.syncobjSyncFailures, 0);
        QCOMPARE(host.syncobjCommits, 6);
    }

    // Presenting SHM on the same surface must detach syncobjSurface cleanly (no unsupported_buffer error).
    std::vector<std::uint8_t> shmPixels(128u * 96u * 4u, 0xFFu);
    QVERIFY(waylandBackend->presentShmFrame(oid, shmPixels.data(), 128, 96, 128 * 4, emptyDmg));
    QVERIFY(!waylandBackend->hasExplicitSyncobj());
    deadline.restart();
    int shmObserved = 0;
    while (deadline.elapsed() < 3000) {
        (void)waylandBackend->dispatchEvents();
        {
            std::lock_guard<std::mutex> lk(host.mutex);
            shmObserved = host.shmCommits;
        }
        if (shmObserved >= 1) {
            break;
        }
        QTest::qWait(5);
    }
    QCOMPARE(shmObserved, 1);
    {
        std::lock_guard<std::mutex> lk(host.mutex);
        QCOMPARE(host.syncobjProtocolErrors, 0);
    }

    // Connecting with forceShmPresent=true against a syncobj host must also never raise protocol errors.
    Renderer shmRenderer;
    QVERIFY(shmRenderer.init(&m_device));
    const auto shmRendererGuard = qScopeGuard([&]() {
        shmRenderer.shutdown();
    });
    std::vector<OutputSpec> shmSpecs;
    shmSpecs.push_back(OutputSpec{"WL-SHM-SYNC", 96, 64, 60000, 0, 0, 1.0});
    auto shmBackendPtr =
        std::make_unique<WaylandBackend>(std::move(shmSpecs), host.socketName, /*forceShmPresent=*/true);
    WaylandBackend* const shmBackend = shmBackendPtr.get();
    Compositor shmComp;
    const auto shmCompGuard = qScopeGuard([&]() {
        shmComp.shutdown();
    });
    QVERIFY(shmComp.init(std::move(shmBackendPtr)));
    QCOMPARE(shmRenderer.renderFrame(shmComp, 96, /*forceRenderAll=*/true), std::uint32_t{1});
    deadline.restart();
    while (deadline.elapsed() < 3000) {
        (void)shmBackend->dispatchEvents();
        {
            std::lock_guard<std::mutex> lk(host.mutex);
            shmObserved = host.shmCommits;
        }
        if (shmObserved >= 2) {
            break;
        }
        QTest::qWait(5);
    }
    QCOMPARE(shmObserved, 2);
    {
        std::lock_guard<std::mutex> lk(host.mutex);
        QCOMPARE(host.syncobjProtocolErrors, 0);
    }
    QCOMPARE(m_device.validationErrorCount(), std::uint64_t{0});
#endif
}

int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("phosphor"));
    QGuiApplication app(argc, argv);
    TestPhase3Dmabuf tc;
    return QTest::qExec(&tc, argc, argv);
}

#include "test_phase3_dmabuf.moc"
