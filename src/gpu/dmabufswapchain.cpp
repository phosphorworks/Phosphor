// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <gpu/DmabufSwapchain.h>

#include <QLoggingCategory>

#include <drm_fourcc.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <utility>

namespace Phosphor {

namespace {

Q_LOGGING_CATEGORY(lcPhosphorDmabuf, "phosphor.gpu.dmabuf")

struct FormatCandidate
{
    std::uint32_t drmFormat;
    VkFormat vkFormat;
    QRhiTexture::Format qrhiFormat;
};

constexpr FormatCandidate kSupportedFormats8Bit[] = {
    {DRM_FORMAT_XRGB8888, VK_FORMAT_B8G8R8A8_UNORM, QRhiTexture::BGRA8},
    {DRM_FORMAT_ARGB8888, VK_FORMAT_B8G8R8A8_UNORM, QRhiTexture::BGRA8},
    {DRM_FORMAT_XBGR8888, VK_FORMAT_R8G8B8A8_UNORM, QRhiTexture::RGBA8},
    {DRM_FORMAT_ABGR8888, VK_FORMAT_R8G8B8A8_UNORM, QRhiTexture::RGBA8},
};

constexpr FormatCandidate kSupportedFormats10Bit[] = {
    {DRM_FORMAT_XBGR2101010, VK_FORMAT_A2B10G10R10_UNORM_PACK32, QRhiTexture::RGB10A2},
    {DRM_FORMAT_ABGR2101010, VK_FORMAT_A2B10G10R10_UNORM_PACK32, QRhiTexture::RGB10A2},
    {DRM_FORMAT_XRGB2101010, VK_FORMAT_A2B10G10R10_UNORM_PACK32, QRhiTexture::RGB10A2},
    {DRM_FORMAT_ARGB2101010, VK_FORMAT_A2B10G10R10_UNORM_PACK32, QRhiTexture::RGB10A2},
    {DRM_FORMAT_XRGB8888, VK_FORMAT_B8G8R8A8_UNORM, QRhiTexture::BGRA8},
    {DRM_FORMAT_ARGB8888, VK_FORMAT_B8G8R8A8_UNORM, QRhiTexture::BGRA8},
    {DRM_FORMAT_XBGR8888, VK_FORMAT_R8G8B8A8_UNORM, QRhiTexture::RGBA8},
    {DRM_FORMAT_ABGR8888, VK_FORMAT_R8G8B8A8_UNORM, QRhiTexture::RGBA8},
};

constexpr VkFormatFeatureFlags kRequiredFeatures = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT
    | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT
    | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;

constexpr VkImageUsageFlags kImageUsage =
    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;

std::uint32_t findMemoryTypeIndex(const VkPhysicalDeviceMemoryProperties& props, std::uint32_t typeBits,
                                  VkMemoryPropertyFlags preferredFlags) noexcept
{
    for (std::uint32_t i = 0; i < props.memoryTypeCount; ++i) {
        if ((typeBits & (1u << i)) != 0 && (props.memoryTypes[i].propertyFlags & preferredFlags) == preferredFlags) {
            return i;
        }
    }
    for (std::uint32_t i = 0; i < props.memoryTypeCount; ++i) {
        if ((typeBits & (1u << i)) != 0) {
            return i;
        }
    }
    return UINT32_MAX;
}

} // namespace

DmabufSwapchain::~DmabufSwapchain()
{
    reset();
}

bool DmabufSwapchain::loadProcs(GpuDevice& device)
{
    auto instProc = [&](const char* name) {
        return device.getInstanceProcAddr(name);
    };
    auto devProc = [&](const char* name) {
        return device.getDeviceProcAddr(name);
    };

    m_vk.getPhysFormatProps2 =
        reinterpret_cast<PFN_vkGetPhysicalDeviceFormatProperties2>(instProc("vkGetPhysicalDeviceFormatProperties2"));
    m_vk.getPhysImageFormatProps2 = reinterpret_cast<PFN_vkGetPhysicalDeviceImageFormatProperties2>(
        instProc("vkGetPhysicalDeviceImageFormatProperties2"));
    m_vk.getPhysMemProps =
        reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(instProc("vkGetPhysicalDeviceMemoryProperties"));
    m_vk.getPhysExtSemProps = reinterpret_cast<PFN_vkGetPhysicalDeviceExternalSemaphoreProperties>(
        instProc("vkGetPhysicalDeviceExternalSemaphoreProperties"));

    m_vk.createImage = reinterpret_cast<PFN_vkCreateImage>(devProc("vkCreateImage"));
    m_vk.destroyImage = reinterpret_cast<PFN_vkDestroyImage>(devProc("vkDestroyImage"));
    m_vk.getImageMemReqs = reinterpret_cast<PFN_vkGetImageMemoryRequirements>(devProc("vkGetImageMemoryRequirements"));
    m_vk.allocateMemory = reinterpret_cast<PFN_vkAllocateMemory>(devProc("vkAllocateMemory"));
    m_vk.freeMemory = reinterpret_cast<PFN_vkFreeMemory>(devProc("vkFreeMemory"));
    m_vk.bindImageMemory = reinterpret_cast<PFN_vkBindImageMemory>(devProc("vkBindImageMemory"));
    m_vk.getImageSubresourceLayout =
        reinterpret_cast<PFN_vkGetImageSubresourceLayout>(devProc("vkGetImageSubresourceLayout"));
    m_vk.getImageDrmModProps = reinterpret_cast<PFN_vkGetImageDrmFormatModifierPropertiesEXT>(
        devProc("vkGetImageDrmFormatModifierPropertiesEXT"));
    m_vk.getMemoryFd = reinterpret_cast<PFN_vkGetMemoryFdKHR>(devProc("vkGetMemoryFdKHR"));
    m_vk.createCmdPool = reinterpret_cast<PFN_vkCreateCommandPool>(devProc("vkCreateCommandPool"));
    m_vk.destroyCmdPool = reinterpret_cast<PFN_vkDestroyCommandPool>(devProc("vkDestroyCommandPool"));
    m_vk.allocCmdBufs = reinterpret_cast<PFN_vkAllocateCommandBuffers>(devProc("vkAllocateCommandBuffers"));
    m_vk.beginCmdBuf = reinterpret_cast<PFN_vkBeginCommandBuffer>(devProc("vkBeginCommandBuffer"));
    m_vk.endCmdBuf = reinterpret_cast<PFN_vkEndCommandBuffer>(devProc("vkEndCommandBuffer"));
    m_vk.resetCmdBuf = reinterpret_cast<PFN_vkResetCommandBuffer>(devProc("vkResetCommandBuffer"));
    m_vk.cmdPipelineBarrier = reinterpret_cast<PFN_vkCmdPipelineBarrier>(devProc("vkCmdPipelineBarrier"));
    m_vk.createFence = reinterpret_cast<PFN_vkCreateFence>(devProc("vkCreateFence"));
    m_vk.destroyFence = reinterpret_cast<PFN_vkDestroyFence>(devProc("vkDestroyFence"));
    m_vk.getFenceStatus = reinterpret_cast<PFN_vkGetFenceStatus>(devProc("vkGetFenceStatus"));
    m_vk.waitForFences = reinterpret_cast<PFN_vkWaitForFences>(devProc("vkWaitForFences"));
    m_vk.resetFences = reinterpret_cast<PFN_vkResetFences>(devProc("vkResetFences"));
    m_vk.createSemaphore = reinterpret_cast<PFN_vkCreateSemaphore>(devProc("vkCreateSemaphore"));
    m_vk.destroySemaphore = reinterpret_cast<PFN_vkDestroySemaphore>(devProc("vkDestroySemaphore"));
    m_vk.getSemaphoreFd = reinterpret_cast<PFN_vkGetSemaphoreFdKHR>(devProc("vkGetSemaphoreFdKHR"));
    m_vk.queueSubmit = reinterpret_cast<PFN_vkQueueSubmit>(devProc("vkQueueSubmit"));
    m_vk.queueWaitIdle = reinterpret_cast<PFN_vkQueueWaitIdle>(devProc("vkQueueWaitIdle"));

    return m_vk.getPhysFormatProps2 && m_vk.getPhysImageFormatProps2 && m_vk.getPhysMemProps && m_vk.createImage
        && m_vk.destroyImage && m_vk.getImageMemReqs && m_vk.allocateMemory && m_vk.freeMemory && m_vk.bindImageMemory
        && m_vk.getImageSubresourceLayout && m_vk.getImageDrmModProps && m_vk.getMemoryFd && m_vk.createCmdPool
        && m_vk.destroyCmdPool && m_vk.allocCmdBufs && m_vk.beginCmdBuf && m_vk.endCmdBuf && m_vk.resetCmdBuf
        && m_vk.cmdPipelineBarrier && m_vk.createFence && m_vk.destroyFence && m_vk.getFenceStatus && m_vk.waitForFences
        && m_vk.resetFences && m_vk.createSemaphore && m_vk.destroySemaphore && m_vk.queueSubmit && m_vk.queueWaitIdle;
}

bool DmabufSwapchain::ensureSize(GpuDevice& device, const QSize& size,
                                 const std::vector<DrmFormatModifier>& preferredFormats, RetireFn onRetire,
                                 void* retireUserData, bool prefer10Bit, bool forBlitDestination)
{
    if (!device.canExportDmabuf() || !device.rhi() || device.graphicsQueue() == VK_NULL_HANDLE || size.isEmpty()) {
        return false;
    }
    if (m_pixelSize == size && m_prefer10Bit == prefer10Bit && m_forBlitDestination == forBlitDestination && isValid()
        && m_device == &device) {
        return true;
    }

    reset(onRetire, retireUserData);

    if (!loadProcs(device)) {
        return false;
    }

    m_device = &device;
    m_vkDevice = device.vkDevice();

    const VkFormatFeatureFlags requiredFeatures =
        kRequiredFeatures | (forBlitDestination ? VkFormatFeatureFlags{VK_FORMAT_FEATURE_TRANSFER_DST_BIT} : 0u);
    const VkImageUsageFlags imageUsage =
        kImageUsage | (forBlitDestination ? VkImageUsageFlags{VK_IMAGE_USAGE_TRANSFER_DST_BIT} : 0u);

    // Query exportable Vulkan DRM modifiers for each supported format and intersect
    // with the host's preferred (drmFormat, modifier) list.
    const FormatCandidate* chosenFmt = nullptr;
    std::vector<std::uint64_t> chosenModifiers;
    std::vector<VkDrmFormatModifierPropertiesEXT> chosenModProps;

    const auto queryExportableModifiers = [&](VkFormat vkFormat,
                                              std::vector<VkDrmFormatModifierPropertiesEXT>& outProps) {
        outProps.clear();
        VkDrmFormatModifierPropertiesListEXT modList{};
        modList.sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT;
        VkFormatProperties2 fmtProps2{};
        fmtProps2.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
        fmtProps2.pNext = &modList;
        m_vk.getPhysFormatProps2(device.physicalDevice(), vkFormat, &fmtProps2);
        if (modList.drmFormatModifierCount == 0) {
            return;
        }
        std::vector<VkDrmFormatModifierPropertiesEXT> raw(modList.drmFormatModifierCount);
        modList.pDrmFormatModifierProperties = raw.data();
        m_vk.getPhysFormatProps2(device.physicalDevice(), vkFormat, &fmtProps2);

        for (const auto& mp : raw) {
            if ((mp.drmFormatModifierTilingFeatures & requiredFeatures) != requiredFeatures) {
                continue;
            }
            if (mp.drmFormatModifierPlaneCount == 0 || mp.drmFormatModifierPlaneCount > 4) {
                continue;
            }

            VkPhysicalDeviceImageDrmFormatModifierInfoEXT drmModInfo{};
            drmModInfo.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT;
            drmModInfo.drmFormatModifier = mp.drmFormatModifier;
            drmModInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

            VkPhysicalDeviceExternalImageFormatInfo extInfo{};
            extInfo.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO;
            extInfo.pNext = &drmModInfo;
            extInfo.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;

            VkPhysicalDeviceImageFormatInfo2 imgFmtInfo{};
            imgFmtInfo.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2;
            imgFmtInfo.pNext = &extInfo;
            imgFmtInfo.format = vkFormat;
            imgFmtInfo.type = VK_IMAGE_TYPE_2D;
            imgFmtInfo.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
            imgFmtInfo.usage = imageUsage;

            VkExternalImageFormatProperties extProps{};
            extProps.sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES;
            VkImageFormatProperties2 imgFmtProps{};
            imgFmtProps.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2;
            imgFmtProps.pNext = &extProps;

            if (m_vk.getPhysImageFormatProps2(device.physicalDevice(), &imgFmtInfo, &imgFmtProps) != VK_SUCCESS) {
                continue;
            }
            const auto extFlags = extProps.externalMemoryProperties.externalMemoryFeatures;
            if ((extFlags & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT) == 0) {
                continue;
            }
            if (static_cast<std::uint32_t>(size.width()) > imgFmtProps.imageFormatProperties.maxExtent.width
                || static_cast<std::uint32_t>(size.height()) > imgFmtProps.imageFormatProperties.maxExtent.height) {
                continue;
            }
            outProps.push_back(mp);
        }
    };

    const FormatCandidate* const candidates = prefer10Bit ? kSupportedFormats10Bit : kSupportedFormats8Bit;
    const std::size_t candidateCount =
        prefer10Bit ? std::size(kSupportedFormats10Bit) : std::size(kSupportedFormats8Bit);

    // Order candidate formats by preferredFormats priority when provided, while keeping
    // 10-bit candidates ahead of 8-bit candidates when prefer10Bit is true.
    std::vector<const FormatCandidate*> orderedCandidates;
    orderedCandidates.reserve(candidateCount);
    const auto findCandidate = [&](std::uint32_t drmFmt) -> const FormatCandidate* {
        for (std::size_t ci = 0; ci < candidateCount; ++ci) {
            if (candidates[ci].drmFormat == drmFmt) {
                return &candidates[ci];
            }
        }
        return nullptr;
    };
    const auto is10BitFormat = [](std::uint32_t drmFmt) noexcept {
        return drmFmt == DRM_FORMAT_XBGR2101010 || drmFmt == DRM_FORMAT_ABGR2101010 || drmFmt == DRM_FORMAT_XRGB2101010
            || drmFmt == DRM_FORMAT_ARGB2101010;
    };
    const auto appendUniqueCandidate = [&](const FormatCandidate* cand) {
        if (!cand) {
            return;
        }
        if (std::find(orderedCandidates.begin(), orderedCandidates.end(), cand) == orderedCandidates.end()) {
            orderedCandidates.push_back(cand);
        }
    };
    if (!preferredFormats.empty()) {
        if (prefer10Bit) {
            for (const DrmFormatModifier& hp : preferredFormats) {
                if (is10BitFormat(hp.drmFormat)) {
                    appendUniqueCandidate(findCandidate(hp.drmFormat));
                }
            }
        }
        for (const DrmFormatModifier& hp : preferredFormats) {
            appendUniqueCandidate(findCandidate(hp.drmFormat));
        }
    } else {
        for (std::size_t ci = 0; ci < candidateCount; ++ci) {
            orderedCandidates.push_back(&candidates[ci]);
        }
    }

    for (const FormatCandidate* const candPtr : orderedCandidates) {
        const FormatCandidate& cand = *candPtr;
        std::vector<VkDrmFormatModifierPropertiesEXT> availProps;
        queryExportableModifiers(cand.vkFormat, availProps);
        if (availProps.empty()) {
            continue;
        }

        std::vector<std::uint64_t> intersected;
        if (preferredFormats.empty()) {
            for (const auto& mp : availProps) {
                intersected.push_back(mp.drmFormatModifier);
            }
        } else {
            bool hostAcceptsImplicit = false;
            for (const DrmFormatModifier& hp : preferredFormats) {
                if (hp.drmFormat != cand.drmFormat) {
                    continue;
                }
                if (hp.modifier == DRM_FORMAT_MOD_INVALID) {
                    hostAcceptsImplicit = true;
                    continue;
                }
                for (const auto& mp : availProps) {
                    if (mp.drmFormatModifier == hp.modifier) {
                        if (std::find(intersected.begin(), intersected.end(), hp.modifier) == intersected.end()) {
                            intersected.push_back(hp.modifier);
                        }
                        break;
                    }
                }
            }
            if (intersected.empty() && hostAcceptsImplicit) {
                // Host only advertised implicit modifier; prefer LINEAR when exportable.
                for (const auto& mp : availProps) {
                    if (mp.drmFormatModifier == DRM_FORMAT_MOD_LINEAR) {
                        intersected.push_back(DRM_FORMAT_MOD_LINEAR);
                        break;
                    }
                }
            }
        }

        if (!intersected.empty()) {
            chosenFmt = &cand;
            chosenModifiers = std::move(intersected);
            chosenModProps = std::move(availProps);
            break;
        }
    }

    if (!chosenFmt || chosenModifiers.empty()) {
        qCWarning(lcPhosphorDmabuf) << "No compatible exportable Vulkan DRM format/modifier pair found";
        reset();
        return false;
    }

    VkCommandPoolCreateInfo poolCi{};
    poolCi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolCi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolCi.queueFamilyIndex = device.graphicsQueueFamily();
    if (m_vk.createCmdPool(m_vkDevice, &poolCi, nullptr, &m_cmdPool) != VK_SUCCESS) {
        reset();
        return false;
    }

    for (std::size_t i = 0; i < BufferCount; ++i) {
        m_slots[i].index = i;
        if (!allocateSlot(device, m_slots[i], size, chosenFmt->drmFormat, chosenFmt->vkFormat, chosenFmt->qrhiFormat,
                          imageUsage, chosenModifiers, chosenModProps)) {
            reset(onRetire, retireUserData);
            return false;
        }
    }

    bool supportsBlitDst = false;
    const std::uint64_t actualMod = m_slots[0].exportInfo.modifier;
    for (const auto& mp : chosenModProps) {
        if (mp.drmFormatModifier == actualMod) {
            supportsBlitDst = (mp.drmFormatModifierTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT) != 0;
            break;
        }
    }

    m_pixelSize = size;
    m_drmFormat = chosenFmt->drmFormat;
    m_vkFormat = chosenFmt->vkFormat;
    m_qrhiFormat = chosenFmt->qrhiFormat;
    m_prefer10Bit = prefer10Bit;
    m_forBlitDestination = forBlitDestination;
    m_supportsBlitDst = supportsBlitDst;
    m_nextAcquire = 0;
    m_lastPresented = 0;
    m_hasPresented = false;
    return true;
}

bool DmabufSwapchain::allocateSlot(GpuDevice& device, Slot& slot, const QSize& size, std::uint32_t drmFormat,
                                   VkFormat vkFormat, QRhiTexture::Format qrhiFormat, VkImageUsageFlags imageUsage,
                                   const std::vector<std::uint64_t>& candidateModifiers,
                                   const std::vector<VkDrmFormatModifierPropertiesEXT>& modProps)
{
    VkImageDrmFormatModifierListCreateInfoEXT modListCi{};
    modListCi.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT;
    modListCi.drmFormatModifierCount = static_cast<std::uint32_t>(candidateModifiers.size());
    modListCi.pDrmFormatModifiers = candidateModifiers.data();

    VkExternalMemoryImageCreateInfo extImgCi{};
    extImgCi.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    extImgCi.pNext = &modListCi;
    extImgCi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;

    VkImageCreateInfo imgCi{};
    imgCi.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imgCi.pNext = &extImgCi;
    imgCi.imageType = VK_IMAGE_TYPE_2D;
    imgCi.format = vkFormat;
    imgCi.extent = {static_cast<std::uint32_t>(size.width()), static_cast<std::uint32_t>(size.height()), 1};
    imgCi.mipLevels = 1;
    imgCi.arrayLayers = 1;
    imgCi.samples = VK_SAMPLE_COUNT_1_BIT;
    imgCi.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    imgCi.usage = imageUsage;
    imgCi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imgCi.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    if (m_vk.createImage(m_vkDevice, &imgCi, nullptr, &slot.vkImage) != VK_SUCCESS) {
        return false;
    }

    VkMemoryRequirements memReqs{};
    m_vk.getImageMemReqs(m_vkDevice, slot.vkImage, &memReqs);

    VkPhysicalDeviceMemoryProperties memProps{};
    m_vk.getPhysMemProps(device.physicalDevice(), &memProps);
    const std::uint32_t memType =
        findMemoryTypeIndex(memProps, memReqs.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (memType == UINT32_MAX) {
        destroySlot(slot);
        return false;
    }

    VkMemoryDedicatedAllocateInfo dedicatedAi{};
    dedicatedAi.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    dedicatedAi.image = slot.vkImage;

    VkExportMemoryAllocateInfo exportAi{};
    exportAi.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
    exportAi.pNext = &dedicatedAi;
    exportAi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;

    VkMemoryAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocInfo.pNext = &exportAi;
    allocInfo.allocationSize = memReqs.size;
    allocInfo.memoryTypeIndex = memType;

    if (m_vk.allocateMemory(m_vkDevice, &allocInfo, nullptr, &slot.vkMemory) != VK_SUCCESS) {
        destroySlot(slot);
        return false;
    }
    if (m_vk.bindImageMemory(m_vkDevice, slot.vkImage, slot.vkMemory, 0) != VK_SUCCESS) {
        destroySlot(slot);
        return false;
    }

    VkImageDrmFormatModifierPropertiesEXT actualMod{};
    actualMod.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT;
    if (m_vk.getImageDrmModProps(m_vkDevice, slot.vkImage, &actualMod) != VK_SUCCESS) {
        destroySlot(slot);
        return false;
    }

    std::uint32_t planeCount = 1;
    for (const auto& mp : modProps) {
        if (mp.drmFormatModifier == actualMod.drmFormatModifier) {
            planeCount = mp.drmFormatModifierPlaneCount;
            break;
        }
    }
    if (planeCount == 0 || planeCount > 4) {
        destroySlot(slot);
        return false;
    }

    VkMemoryGetFdInfoKHR getFdInfo{};
    getFdInfo.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR;
    getFdInfo.memory = slot.vkMemory;
    getFdInfo.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    if (m_vk.getMemoryFd(m_vkDevice, &getFdInfo, &slot.ownedFd) != VK_SUCCESS || slot.ownedFd < 0) {
        destroySlot(slot);
        return false;
    }

    slot.bufferKey = s_nextBufferKey.fetch_add(1, std::memory_order_relaxed);
    slot.exportInfo = DmabufExportInfo{};
    slot.exportInfo.bufferKey = slot.bufferKey;
    slot.exportInfo.width = size.width();
    slot.exportInfo.height = size.height();
    slot.exportInfo.drmFormat = drmFormat;
    slot.exportInfo.modifier = actualMod.drmFormatModifier;
    slot.exportInfo.planeCount = planeCount;

    static constexpr VkImageAspectFlagBits kPlaneAspects[4] = {
        VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT,
        VK_IMAGE_ASPECT_MEMORY_PLANE_1_BIT_EXT,
        VK_IMAGE_ASPECT_MEMORY_PLANE_2_BIT_EXT,
        VK_IMAGE_ASPECT_MEMORY_PLANE_3_BIT_EXT,
    };
    for (std::uint32_t p = 0; p < planeCount; ++p) {
        VkImageSubresource sub{};
        sub.aspectMask = kPlaneAspects[p];
        sub.mipLevel = 0;
        sub.arrayLayer = 0;
        VkSubresourceLayout layout{};
        m_vk.getImageSubresourceLayout(m_vkDevice, slot.vkImage, &sub, &layout);
        if (layout.offset > std::numeric_limits<std::uint32_t>::max()
            || layout.rowPitch > std::numeric_limits<std::uint32_t>::max()) {
            destroySlot(slot);
            return false;
        }
        slot.exportInfo.planes[p].fd = slot.ownedFd;
        slot.exportInfo.planes[p].offset = static_cast<std::uint32_t>(layout.offset);
        slot.exportInfo.planes[p].stride = static_cast<std::uint32_t>(layout.rowPitch);
    }

    // Wrap the exported VkImage into a QRhiTexture + PreserveColorContents render target.
    // Store each QRhi wrapper directly on slot so destroySlot() tears them down
    // before vkDestroyImage/vkFreeMemory on any error path.
    QRhi* rhi = device.rhi();
    slot.texture = std::unique_ptr<QRhiTexture>(
        rhi->newTexture(qrhiFormat, size, 1, QRhiTexture::RenderTarget | QRhiTexture::UsedAsTransferSource));
    if (!slot.texture
        || !slot.texture->createFrom(QRhiTexture::NativeTexture{
            reinterpret_cast<quint64>(slot.vkImage),
            static_cast<int>(VK_IMAGE_LAYOUT_UNDEFINED),
        })) {
        destroySlot(slot);
        return false;
    }

    QRhiTextureRenderTargetDescription rtDesc;
    rtDesc.setColorAttachments({QRhiColorAttachment(slot.texture.get())});
    slot.renderTarget = std::unique_ptr<QRhiTextureRenderTarget>(rhi->newTextureRenderTarget(rtDesc));
    if (!slot.renderTarget) {
        destroySlot(slot);
        return false;
    }
    slot.renderTarget->setFlags(QRhiTextureRenderTarget::PreserveColorContents);

    slot.renderPassDesc =
        std::unique_ptr<QRhiRenderPassDescriptor>(slot.renderTarget->newCompatibleRenderPassDescriptor());
    if (!slot.renderPassDesc) {
        destroySlot(slot);
        return false;
    }
    slot.renderTarget->setRenderPassDescriptor(slot.renderPassDesc.get());
    if (!slot.renderTarget->create()) {
        destroySlot(slot);
        return false;
    }

    VkCommandBufferAllocateInfo cbAi{};
    cbAi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbAi.commandPool = m_cmdPool;
    cbAi.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbAi.commandBufferCount = 2;
    VkCommandBuffer cbs[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    if (m_vk.allocCmdBufs(m_vkDevice, &cbAi, cbs) != VK_SUCCESS) {
        destroySlot(slot);
        return false;
    }
    slot.exportCmdBuf = cbs[0];
    slot.acquireCmdBuf = cbs[1];

    VkFenceCreateInfo fenceCi{};
    fenceCi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    if (m_vk.createFence(m_vkDevice, &fenceCi, nullptr, &slot.exportFence) != VK_SUCCESS
        || m_vk.createFence(m_vkDevice, &fenceCi, nullptr, &slot.acquireFence) != VK_SUCCESS) {
        destroySlot(slot);
        return false;
    }

    if (device.capabilities().hasExternalSemaphoreFd && m_vk.getSemaphoreFd && m_vk.getPhysExtSemProps) {
        VkPhysicalDeviceExternalSemaphoreInfo extSemInfo{};
        extSemInfo.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO;
        extSemInfo.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
        VkExternalSemaphoreProperties extSemProps{};
        extSemProps.sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES;
        m_vk.getPhysExtSemProps(device.physicalDevice(), &extSemInfo, &extSemProps);
        if ((extSemProps.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT) != 0) {
            VkExportSemaphoreCreateInfo exportSemCi{};
            exportSemCi.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO;
            exportSemCi.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
            VkSemaphoreCreateInfo semCi{};
            semCi.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
            semCi.pNext = &exportSemCi;
            if (m_vk.createSemaphore(m_vkDevice, &semCi, nullptr, &slot.exportSemaphore) != VK_SUCCESS) {
                slot.exportSemaphore = VK_NULL_HANDLE;
            }
        }
    }

    slot.exportFenceSubmitted = false;
    slot.acquireFenceSubmitted = false;
    slot.exportedToForeign = false;
    return true;
}

void DmabufSwapchain::destroySlot(Slot& slot)
{
    slot.renderTarget.reset();
    slot.renderPassDesc.reset();
    slot.texture.reset();

    if (m_vkDevice != VK_NULL_HANDLE) {
        if (slot.exportSemaphore != VK_NULL_HANDLE && m_vk.destroySemaphore) {
            m_vk.destroySemaphore(m_vkDevice, slot.exportSemaphore, nullptr);
            slot.exportSemaphore = VK_NULL_HANDLE;
        }
        if (slot.exportFence != VK_NULL_HANDLE && m_vk.destroyFence) {
            m_vk.destroyFence(m_vkDevice, slot.exportFence, nullptr);
            slot.exportFence = VK_NULL_HANDLE;
        }
        if (slot.acquireFence != VK_NULL_HANDLE && m_vk.destroyFence) {
            m_vk.destroyFence(m_vkDevice, slot.acquireFence, nullptr);
            slot.acquireFence = VK_NULL_HANDLE;
        }
        if (slot.vkImage != VK_NULL_HANDLE && m_vk.destroyImage) {
            m_vk.destroyImage(m_vkDevice, slot.vkImage, nullptr);
            slot.vkImage = VK_NULL_HANDLE;
        }
        if (slot.vkMemory != VK_NULL_HANDLE && m_vk.freeMemory) {
            m_vk.freeMemory(m_vkDevice, slot.vkMemory, nullptr);
            slot.vkMemory = VK_NULL_HANDLE;
        }
    }

    if (slot.ownedFd >= 0) {
        ::close(slot.ownedFd);
        slot.ownedFd = -1;
    }
    slot.exportCmdBuf = VK_NULL_HANDLE;
    slot.acquireCmdBuf = VK_NULL_HANDLE;
    slot.exportFenceSubmitted = false;
    slot.acquireFenceSubmitted = false;
    slot.exportedToForeign = false;
    slot.exportInfo = DmabufExportInfo{};
    slot.bufferKey = 0;
    slot.index = 0;
}

void DmabufSwapchain::reset(RetireFn onRetire, void* retireUserData)
{
    if (m_device && m_device->rhi()) {
        m_device->rhi()->finish();
    }
    if (m_device && m_device->graphicsQueue() != VK_NULL_HANDLE && m_vk.queueWaitIdle) {
        m_vk.queueWaitIdle(m_device->graphicsQueue());
    }
    for (auto& slot : m_slots) {
        if (onRetire && slot.bufferKey != 0) {
            onRetire(retireUserData, slot.bufferKey);
        }
        destroySlot(slot);
    }
    if (m_cmdPool != VK_NULL_HANDLE && m_vkDevice != VK_NULL_HANDLE && m_vk.destroyCmdPool) {
        m_vk.destroyCmdPool(m_vkDevice, m_cmdPool, nullptr);
        m_cmdPool = VK_NULL_HANDLE;
    }
    m_pixelSize = QSize();
    m_drmFormat = 0;
    m_vkFormat = VK_FORMAT_UNDEFINED;
    m_nextAcquire = 0;
    m_lastPresented = 0;
    m_hasPresented = false;
    m_prefer10Bit = false;
    m_forBlitDestination = false;
    m_supportsBlitDst = false;
    m_acquireUnmodifiedBarriers = 0;
    m_deviceLost = false;
    m_device = nullptr;
    m_vkDevice = VK_NULL_HANDLE;
}

bool DmabufSwapchain::isSlotReadyReadOnly(const Slot& slot) const noexcept
{
    if (m_vkDevice == VK_NULL_HANDLE || !m_vk.getFenceStatus) {
        return false;
    }
    if (slot.acquireFenceSubmitted) {
        const VkResult st = m_vk.getFenceStatus(m_vkDevice, slot.acquireFence);
        if (st == VK_ERROR_DEVICE_LOST) {
            m_deviceLost = true;
            return false;
        }
        if (st != VK_SUCCESS) {
            return false;
        }
    }
    if (slot.exportFenceSubmitted) {
        const VkResult st = m_vk.getFenceStatus(m_vkDevice, slot.exportFence);
        if (st == VK_ERROR_DEVICE_LOST) {
            m_deviceLost = true;
            return false;
        }
        if (st != VK_SUCCESS) {
            return false;
        }
    }
    if (slot.exportedToForeign && slot.ownedFd >= 0) {
        const int readSyncFd = exportDmabufSyncFile(slot.ownedFd, /*forWrite=*/true);
        if (readSyncFd >= 0) {
            const bool ready = waitSyncFile(readSyncFd, /*timeoutMs=*/0);
            ::close(readSyncFd);
            if (!ready) {
                return false;
            }
        }
    }
    return true;
}

bool DmabufSwapchain::isSlotReadyForRender(Slot& slot) noexcept
{
    if (m_vkDevice == VK_NULL_HANDLE || !m_vk.getFenceStatus || !m_vk.resetFences) {
        return false;
    }
    if (slot.acquireFenceSubmitted) {
        const VkResult st = m_vk.getFenceStatus(m_vkDevice, slot.acquireFence);
        if (st == VK_ERROR_DEVICE_LOST) {
            m_deviceLost = true;
            return false;
        }
        if (st != VK_SUCCESS) {
            return false;
        }
        if (m_vk.resetFences(m_vkDevice, 1, &slot.acquireFence) != VK_SUCCESS) {
            return false;
        }
        slot.acquireFenceSubmitted = false;
    }
    if (slot.exportFenceSubmitted) {
        const VkResult st = m_vk.getFenceStatus(m_vkDevice, slot.exportFence);
        if (st == VK_ERROR_DEVICE_LOST) {
            m_deviceLost = true;
            return false;
        }
        if (st != VK_SUCCESS) {
            return false;
        }
        if (m_vk.resetFences(m_vkDevice, 1, &slot.exportFence) != VK_SUCCESS) {
            return false;
        }
        slot.exportFenceSubmitted = false;
    }
    if (slot.exportedToForeign && slot.ownedFd >= 0) {
        const int readSyncFd = exportDmabufSyncFile(slot.ownedFd, /*forWrite=*/true);
        if (readSyncFd >= 0) {
            const bool ready = waitSyncFile(readSyncFd, /*timeoutMs=*/0);
            ::close(readSyncFd);
            if (!ready) {
                return false;
            }
        }
    }
    return true;
}

bool DmabufSwapchain::waitForSlotReadyBlocking(Slot& slot) noexcept
{
    if (m_vkDevice == VK_NULL_HANDLE || !m_vk.waitForFences || !m_vk.resetFences) {
        return false;
    }
    if (slot.exportedToForeign && slot.ownedFd >= 0) {
        const int readSyncFd = exportDmabufSyncFile(slot.ownedFd, /*forWrite=*/true);
        if (readSyncFd >= 0) {
            (void)waitSyncFile(readSyncFd, 1000);
            ::close(readSyncFd);
        }
    }
    if (slot.acquireFenceSubmitted) {
        const VkResult wr = m_vk.waitForFences(m_vkDevice, 1, &slot.acquireFence, VK_TRUE, UINT64_MAX);
        if (wr == VK_ERROR_DEVICE_LOST) {
            m_deviceLost = true;
            return false;
        }
        if (wr != VK_SUCCESS || m_vk.resetFences(m_vkDevice, 1, &slot.acquireFence) != VK_SUCCESS) {
            return false;
        }
        slot.acquireFenceSubmitted = false;
    }
    if (slot.exportFenceSubmitted) {
        const VkResult wr = m_vk.waitForFences(m_vkDevice, 1, &slot.exportFence, VK_TRUE, UINT64_MAX);
        if (wr == VK_ERROR_DEVICE_LOST) {
            m_deviceLost = true;
            return false;
        }
        if (wr != VK_SUCCESS || m_vk.resetFences(m_vkDevice, 1, &slot.exportFence) != VK_SUCCESS) {
            return false;
        }
        slot.exportFenceSubmitted = false;
    }
    return true;
}

bool DmabufSwapchain::hasFreeSlot(BusyFn isBusy, void* busyUserData) const noexcept
{
    if (!isValid()) {
        return false;
    }
    for (std::size_t attempt = 0; attempt < BufferCount; ++attempt) {
        const std::size_t idx = (m_nextAcquire + attempt) % BufferCount;
        const Slot& slot = m_slots[idx];
        if ((!isBusy || !isBusy(busyUserData, slot.bufferKey)) && isSlotReadyReadOnly(slot)) {
            return true;
        }
    }
    return false;
}

DmabufSwapchain::Slot* DmabufSwapchain::acquireNext(BusyFn isBusy, void* busyUserData) noexcept
{
    if (!isValid()) {
        return nullptr;
    }
    for (std::size_t attempt = 0; attempt < BufferCount; ++attempt) {
        const std::size_t idx = (m_nextAcquire + attempt) % BufferCount;
        Slot& slot = m_slots[idx];
        if ((!isBusy || !isBusy(busyUserData, slot.bufferKey)) && isSlotReadyForRender(slot)) {
            m_nextAcquire = (idx + 1) % BufferCount;
            return &slot;
        }
    }
    return nullptr;
}

bool DmabufSwapchain::prepareSlotForRender(GpuDevice& device, Slot& slot)
{
    if (!slot.texture || slot.vkImage == VK_NULL_HANDLE || device.graphicsQueue() == VK_NULL_HANDLE) {
        return false;
    }

    // Non-blocking readiness check: verify host read fences and previous barrier
    // fences have already signaled so the main thread never stalls on the GPU.
    if (!isSlotReadyForRender(slot)) {
        return false;
    }

    if (!slot.exportedToForeign) {
        return true;
    }

    // Re-acquire image ownership from VK_QUEUE_FAMILY_FOREIGN_EXT back to our
    // graphics queue before QRhi begins its render pass or transfer readback.
    if (device.capabilities().hasQueueFamilyForeign) {
        if (m_vk.resetCmdBuf(slot.acquireCmdBuf, 0) != VK_SUCCESS) {
            return false;
        }
        VkCommandBufferBeginInfo beginInfo{};
        beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (m_vk.beginCmdBuf(slot.acquireCmdBuf, &beginInfo) != VK_SUCCESS) {
            return false;
        }

#ifdef VK_EXT_EXTERNAL_MEMORY_ACQUIRE_UNMODIFIED_EXTENSION_NAME
        VkExternalMemoryAcquireUnmodifiedEXT acquireUnmodified{};
        acquireUnmodified.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_ACQUIRE_UNMODIFIED_EXT;
        acquireUnmodified.acquireUnmodifiedMemory = VK_TRUE;
#endif

        VkImageMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
#ifdef VK_EXT_EXTERNAL_MEMORY_ACQUIRE_UNMODIFIED_EXTENSION_NAME
        if (device.capabilities().hasAcquireUnmodified && !m_forBlitDestination) {
            barrier.pNext = &acquireUnmodified;
        }
#endif
        barrier.srcAccessMask = 0;
        barrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
            | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
        barrier.dstQueueFamilyIndex = device.graphicsQueueFamily();
        barrier.image = slot.vkImage;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

        m_vk.cmdPipelineBarrier(slot.acquireCmdBuf, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                                nullptr, 0, nullptr, 1, &barrier);
        if (m_vk.endCmdBuf(slot.acquireCmdBuf) != VK_SUCCESS) {
            return false;
        }

        VkSubmitInfo submit{};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &slot.acquireCmdBuf;
        const VkResult subRes = m_vk.queueSubmit(device.graphicsQueue(), 1, &submit, slot.acquireFence);
        if (subRes != VK_SUCCESS) {
            if (subRes == VK_ERROR_DEVICE_LOST) {
                m_deviceLost = true;
            }
            return false;
        }
        slot.acquireFenceSubmitted = true;
#ifdef VK_EXT_EXTERNAL_MEMORY_ACQUIRE_UNMODIFIED_EXTENSION_NAME
        if (device.capabilities().hasAcquireUnmodified && !m_forBlitDestination) {
            ++m_acquireUnmodifiedBarriers;
        }
#endif
    }

    slot.texture->setNativeLayout(static_cast<int>(VK_IMAGE_LAYOUT_GENERAL));
    slot.exportedToForeign = false;
    return true;
}

bool DmabufSwapchain::exportSlotAfterRender(GpuDevice& device, Slot& slot, int& outSyncFd)
{
    outSyncFd = -1;
    if (!slot.texture || slot.vkImage == VK_NULL_HANDLE || device.graphicsQueue() == VK_NULL_HANDLE) {
        return false;
    }

    if (slot.exportFenceSubmitted) {
        const VkResult st = m_vk.getFenceStatus(m_vkDevice, slot.exportFence);
        if (st == VK_ERROR_DEVICE_LOST) {
            m_deviceLost = true;
            return false;
        }
        if (st != VK_SUCCESS || m_vk.resetFences(m_vkDevice, 1, &slot.exportFence) != VK_SUCCESS) {
            return false;
        }
        slot.exportFenceSubmitted = false;
    }

    const VkImageLayout oldLayout = static_cast<VkImageLayout>(slot.texture->nativeTexture().layout);
    if (m_vk.resetCmdBuf(slot.exportCmdBuf, 0) != VK_SUCCESS) {
        return false;
    }
    VkCommandBufferBeginInfo beginInfo{};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (m_vk.beginCmdBuf(slot.exportCmdBuf, &beginInfo) != VK_SUCCESS) {
        return false;
    }

    VkImageMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = 0;
    barrier.oldLayout = oldLayout;
    barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    if (device.capabilities().hasQueueFamilyForeign) {
        barrier.srcQueueFamilyIndex = device.graphicsQueueFamily();
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
    } else {
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    }
    barrier.image = slot.vkImage;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    m_vk.cmdPipelineBarrier(slot.exportCmdBuf,
                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    if (m_vk.endCmdBuf(slot.exportCmdBuf) != VK_SUCCESS) {
        return false;
    }

    const bool exportSyncFile = (slot.exportSemaphore != VK_NULL_HANDLE && m_vk.getSemaphoreFd != nullptr);
    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &slot.exportCmdBuf;
    if (exportSyncFile) {
        submit.signalSemaphoreCount = 1;
        submit.pSignalSemaphores = &slot.exportSemaphore;
    }

    const VkResult subRes = m_vk.queueSubmit(device.graphicsQueue(), 1, &submit, slot.exportFence);
    if (subRes != VK_SUCCESS) {
        if (subRes == VK_ERROR_DEVICE_LOST) {
            m_deviceLost = true;
        }
        return false;
    }
    slot.exportFenceSubmitted = true;
    slot.texture->setNativeLayout(static_cast<int>(VK_IMAGE_LAYOUT_GENERAL));
    slot.exportedToForeign = true;

    if (exportSyncFile) {
        VkSemaphoreGetFdInfoKHR semFdInfo{};
        semFdInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR;
        semFdInfo.semaphore = slot.exportSemaphore;
        semFdInfo.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
        int syncFd = -1;
        if (m_vk.getSemaphoreFd(m_vkDevice, &semFdInfo, &syncFd) == VK_SUCCESS && syncFd >= 0) {
            outSyncFd = syncFd;
            return true;
        }
    }

    // Fallback when sync_file semaphore export is unavailable or failed: wait for
    // completion on the GPU before handing the dma-buf to the host.
    const VkResult waitRes = m_vk.waitForFences(m_vkDevice, 1, &slot.exportFence, VK_TRUE, UINT64_MAX);
    if (waitRes == VK_ERROR_DEVICE_LOST) {
        m_deviceLost = true;
    }
    const bool fenceOk = (waitRes == VK_SUCCESS) && (m_vk.resetFences(m_vkDevice, 1, &slot.exportFence) == VK_SUCCESS);
    if (fenceOk) {
        slot.exportFenceSubmitted = false;
    }
    if (exportSyncFile && fenceOk && slot.exportSemaphore != VK_NULL_HANDLE) {
        // SYNC_FD transference only resets the binary semaphore on success.
        // Destroy the signaled semaphore so subsequent frames stay on the fence-wait fallback.
        if (m_vk.destroySemaphore) {
            m_vk.destroySemaphore(m_vkDevice, slot.exportSemaphore, nullptr);
        }
        slot.exportSemaphore = VK_NULL_HANDLE;
    }
    return fenceOk;
}

void DmabufSwapchain::markSlotExportedToForeign(std::size_t slotIndex) noexcept
{
    if (slotIndex >= BufferCount) {
        return;
    }
    Slot& slot = m_slots[slotIndex];
    if (slot.texture) {
        slot.texture->setNativeLayout(static_cast<int>(VK_IMAGE_LAYOUT_GENERAL));
    }
    slot.exportedToForeign = true;
}

void DmabufSwapchain::markPresented(std::size_t slotIndex) noexcept
{
    if (slotIndex >= BufferCount) {
        return;
    }
    m_lastPresented = slotIndex;
    m_hasPresented = true;
}

const DmabufSwapchain::Slot* DmabufSwapchain::lastPresented() const noexcept
{
    if (!isValid() || !m_hasPresented) {
        return nullptr;
    }
    return &m_slots[m_lastPresented];
}

bool DmabufSwapchain::readbackLastPresented(GpuDevice& device, QImage& outImage)
{
    if (!isValid() || !m_hasPresented || !device.rhi()) {
        return false;
    }
    Slot& slot = m_slots[m_lastPresented];
    if (!slot.texture) {
        return false;
    }

    const bool wasForeign = slot.exportedToForeign;
    if (!waitForSlotReadyBlocking(slot)) {
        return false;
    }
    if (wasForeign && !prepareSlotForRender(device, slot)) {
        return false;
    }

    QRhi* rhi = device.rhi();
    QRhiReadbackResult result;
    bool completed = false;
    result.completed = [&completed]() {
        completed = true;
    };

    auto restoreForeign = [&]() {
        if (!wasForeign) {
            return;
        }
        int syncFd = -1;
        if (exportSlotAfterRender(device, slot, syncFd) && syncFd >= 0) {
            (void)waitSyncFile(syncFd, 1000);
            ::close(syncFd);
        }
    };

    QRhiCommandBuffer* cb = nullptr;
    if (rhi->beginOffscreenFrame(&cb) != QRhi::FrameOpSuccess || !cb) {
        restoreForeign();
        return false;
    }
    QRhiResourceUpdateBatch* batch = rhi->nextResourceUpdateBatch();
    batch->readBackTexture(QRhiReadbackDescription(slot.texture.get()), &result);
    cb->resourceUpdate(batch);
    rhi->endOffscreenFrame();
    rhi->finish();

    restoreForeign();

    if (!completed || result.pixelSize.isEmpty()) {
        return false;
    }

    const int width = result.pixelSize.width();
    const int height = result.pixelSize.height();
    const qsizetype rowBytes = static_cast<qsizetype>(width) * 4;
    if (result.data.size() < rowBytes * height) {
        return false;
    }

    QImage img(width, height, QImage::Format_RGBA8888_Premultiplied);
    const auto* src = reinterpret_cast<const std::uint8_t*>(result.data.constData());
    const bool flipY = rhi->isYUpInFramebuffer();
    const bool isBgra = (m_qrhiFormat == QRhiTexture::BGRA8);
    const bool isRgb10A2 = (m_qrhiFormat == QRhiTexture::RGB10A2);
    const bool swizzle10Rb = (m_drmFormat == DRM_FORMAT_XRGB2101010 || m_drmFormat == DRM_FORMAT_ARGB2101010);
    for (int y = 0; y < height; ++y) {
        const int srcRow = flipY ? (height - 1 - y) : y;
        const std::uint8_t* srcLine = src + static_cast<qsizetype>(srcRow) * rowBytes;
        std::uint8_t* dstLine = img.scanLine(y);
        if (isRgb10A2) {
            for (int x = 0; x < width; ++x) {
                std::uint32_t packed = 0;
                std::memcpy(&packed, srcLine + static_cast<std::size_t>(x) * 4, 4);
                const std::uint32_t c0 = (packed & 0x3FFu) >> 2;
                const std::uint32_t c1 = ((packed >> 10) & 0x3FFu) >> 2;
                const std::uint32_t c2 = ((packed >> 20) & 0x3FFu) >> 2;
                const std::size_t off = static_cast<std::size_t>(x) * 4;
                dstLine[off + 0] = static_cast<std::uint8_t>(swizzle10Rb ? c2 : c0);
                dstLine[off + 1] = static_cast<std::uint8_t>(c1);
                dstLine[off + 2] = static_cast<std::uint8_t>(swizzle10Rb ? c0 : c2);
                dstLine[off + 3] = 255u;
            }
        } else if (!isBgra) {
            std::memcpy(dstLine, srcLine, static_cast<std::size_t>(rowBytes));
        } else {
            for (int x = 0; x < width; ++x) {
                const std::size_t off = static_cast<std::size_t>(x) * 4;
                dstLine[off + 0] = srcLine[off + 2]; // R
                dstLine[off + 1] = srcLine[off + 1]; // G
                dstLine[off + 2] = srcLine[off + 0]; // B
                dstLine[off + 3] = srcLine[off + 3]; // A
            }
        }
    }

    outImage = std::move(img);
    return true;
}

} // namespace Phosphor
