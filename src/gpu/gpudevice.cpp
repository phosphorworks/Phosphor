// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <gpu/GpuDevice.h>

#include <QLoggingCategory>
#include <QVersionNumber>

#include <cstring>
#include <set>
#include <string>
#include <sys/stat.h>
#include <sys/sysmacros.h>

namespace Phosphor {

namespace {

Q_LOGGING_CATEGORY(lcPhosphorGpu, "phosphor.gpu")

bool hasExtension(const std::vector<VkExtensionProperties>& exts, const char* name)
{
    for (const VkExtensionProperties& e : exts) {
        if (std::strcmp(e.extensionName, name) == 0) {
            return true;
        }
    }
    return false;
}

} // namespace

GpuDevice::~GpuDevice()
{
    shutdown();
}

VKAPI_ATTR VkBool32 VKAPI_CALL GpuDevice::debugCallback(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                                        VkDebugUtilsMessageTypeFlagsEXT /*type*/,
                                                        const VkDebugUtilsMessengerCallbackDataEXT* callbackData,
                                                        void* userData)
{
    auto* self = static_cast<GpuDevice*>(userData);
    const char* msg = (callbackData && callbackData->pMessage) ? callbackData->pMessage : "(no message)";
    if ((severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) != 0) {
        if (self) {
            self->m_validationErrors.fetch_add(1, std::memory_order_release);
        }
        qCCritical(lcPhosphorGpu) << "Vulkan validation ERROR:" << msg;
    } else if ((severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) != 0) {
        qCWarning(lcPhosphorGpu) << "Vulkan validation WARNING:" << msg;
    }
    return VK_FALSE;
}

bool GpuDevice::initNull()
{
    shutdown();
    m_lastInitWasVulkan = false;
    QRhiNullInitParams params;
    m_rhi.reset(QRhi::create(QRhi::Null, &params));
    if (!m_rhi) {
        m_lastError = QStringLiteral("Failed to create QRhi::Null");
        return false;
    }
    m_caps = GpuDeviceCapabilities{};
    m_caps.deviceName = QStringLiteral("Null");
    m_isVulkan = false;
    ++m_deviceGeneration;
    return true;
}

bool GpuDevice::recreate()
{
    if (m_lastInitWasVulkan) {
        return initVulkan(m_lastEnableValidation, m_lastPreferSoftware, m_lastRequiredDrmDev);
    }
    return initNull();
}

bool GpuDevice::initVulkan(bool enableValidation, bool preferSoftware, dev_t requiredDrmDev)
{
    shutdown();
    m_lastInitWasVulkan = true;
    m_lastEnableValidation = enableValidation;
    m_lastPreferSoftware = preferSoftware;
    m_lastRequiredDrmDev = requiredDrmDev;
    m_lastError.clear();
    m_validationErrors.store(0, std::memory_order_release);

    m_vkInstance = std::make_unique<QVulkanInstance>();
    m_vkInstance->setApiVersion(QVersionNumber(1, 2, 0));

    const bool wantValidation = enableValidation || qEnvironmentVariableIntValue("PHOSPHOR_VK_VALIDATION") != 0;
    bool validationLayerAvailable = false;
    bool debugUtilsAvailable = false;

    if (wantValidation) {
        for (const QVulkanLayer& layer : m_vkInstance->supportedLayers()) {
            if (layer.name == QByteArrayLiteral("VK_LAYER_KHRONOS_validation")) {
                validationLayerAvailable = true;
                break;
            }
        }
        for (const QVulkanExtension& ext : m_vkInstance->supportedExtensions()) {
            if (ext.name == QByteArrayLiteral(VK_EXT_DEBUG_UTILS_EXTENSION_NAME)) {
                debugUtilsAvailable = true;
                break;
            }
        }
        if (validationLayerAvailable) {
            m_vkInstance->setLayers({QByteArrayLiteral("VK_LAYER_KHRONOS_validation")});
            if (debugUtilsAvailable) {
                m_vkInstance->setExtensions({QByteArrayLiteral(VK_EXT_DEBUG_UTILS_EXTENSION_NAME)});
            }
        }
    }

    if (!m_vkInstance->create()) {
        m_lastError = QStringLiteral("QVulkanInstance::create() failed (VkResult=%1)")
                          .arg(static_cast<int>(m_vkInstance->errorCode()));
        shutdown();
        return false;
    }

    const VkInstance vkInst = m_vkInstance->vkInstance();
    auto getProc = [&](const char* name) {
        return m_vkInstance->getInstanceProcAddr(name);
    };

    if (validationLayerAvailable && debugUtilsAvailable) {
        auto createMessenger =
            reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(getProc("vkCreateDebugUtilsMessengerEXT"));
        m_destroyDebugMessenger =
            reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(getProc("vkDestroyDebugUtilsMessengerEXT"));
        if (createMessenger && m_destroyDebugMessenger) {
            VkDebugUtilsMessengerCreateInfoEXT ci{};
            ci.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
            ci.messageSeverity =
                VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
            ci.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT
                | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
            ci.pfnUserCallback = &GpuDevice::debugCallback;
            ci.pUserData = this;
            if (createMessenger(vkInst, &ci, nullptr, &m_debugMessenger) == VK_SUCCESS) {
                m_caps.validationEnabled = true;
            }
        }
    }

    auto vkEnumPhysDevs = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(getProc("vkEnumeratePhysicalDevices"));
    auto vkGetPhysProps = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(getProc("vkGetPhysicalDeviceProperties"));
    auto vkGetQueueProps = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
        getProc("vkGetPhysicalDeviceQueueFamilyProperties"));
    auto vkEnumDevExts =
        reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(getProc("vkEnumerateDeviceExtensionProperties"));
    auto vkCreateDev = reinterpret_cast<PFN_vkCreateDevice>(getProc("vkCreateDevice"));
    m_vkGetDeviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(getProc("vkGetDeviceProcAddr"));
    m_vkDestroyDevice = reinterpret_cast<PFN_vkDestroyDevice>(getProc("vkDestroyDevice"));
    m_vkDeviceWaitIdle = reinterpret_cast<PFN_vkDeviceWaitIdle>(getProc("vkDeviceWaitIdle"));

    if (!vkEnumPhysDevs || !vkGetPhysProps || !vkGetQueueProps || !vkEnumDevExts || !vkCreateDev
        || !m_vkGetDeviceProcAddr || !m_vkDestroyDevice || !m_vkDeviceWaitIdle) {
        m_lastError = QStringLiteral("Required Vulkan instance entry points missing");
        shutdown();
        return false;
    }

    std::uint32_t devCount = 0;
    if (vkEnumPhysDevs(vkInst, &devCount, nullptr) != VK_SUCCESS || devCount == 0) {
        m_lastError = QStringLiteral("No Vulkan physical devices found");
        shutdown();
        return false;
    }
    std::vector<VkPhysicalDevice> physDevs(devCount);
    if (vkEnumPhysDevs(vkInst, &devCount, physDevs.data()) != VK_SUCCESS) {
        m_lastError = QStringLiteral("vkEnumeratePhysicalDevices failed");
        shutdown();
        return false;
    }

    // Score available physical devices. When requiredDrmDev is non-zero (DRM
    // backend), match the KMS device via VK_EXT_physical_device_drm. Otherwise,
    // prefer a discrete or integrated GPU (or CPU/lavapipe when preferSoftware is set).
    auto vkGetPhysProps2 =
        reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(getProc("vkGetPhysicalDeviceProperties2"));
    int bestScore = -1;
    VkPhysicalDevice chosenDev = VK_NULL_HANDLE;
    std::uint32_t chosenQueueFamily = 0;
    VkPhysicalDeviceProperties chosenProps{};

    for (VkPhysicalDevice dev : physDevs) {
        VkPhysicalDeviceProperties props{};
        vkGetPhysProps(dev, &props);

        std::uint32_t qCount = 0;
        vkGetQueueProps(dev, &qCount, nullptr);
        std::vector<VkQueueFamilyProperties> qProps(qCount);
        vkGetQueueProps(dev, &qCount, qProps.data());

        std::uint32_t gfxFamily = UINT32_MAX;
        for (std::uint32_t q = 0; q < qCount; ++q) {
            if ((qProps[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0 && qProps[q].queueCount > 0) {
                gfxFamily = q;
                break;
            }
        }
        if (gfxFamily == UINT32_MAX) {
            continue;
        }

        if (requiredDrmDev != 0) {
            std::uint32_t devExtCount = 0;
            vkEnumDevExts(dev, nullptr, &devExtCount, nullptr);
            std::vector<VkExtensionProperties> devExts(devExtCount);
            if (devExtCount > 0) {
                vkEnumDevExts(dev, nullptr, &devExtCount, devExts.data());
            }
            if (!vkGetPhysProps2 || !hasExtension(devExts, VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME)) {
                continue;
            }
            VkPhysicalDeviceDrmPropertiesEXT drmProps{};
            drmProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT;
            VkPhysicalDeviceProperties2 props2{};
            props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            props2.pNext = &drmProps;
            vkGetPhysProps2(dev, &props2);

            const bool matchesPrimary = drmProps.hasPrimary
                && makedev(static_cast<unsigned int>(drmProps.primaryMajor),
                           static_cast<unsigned int>(drmProps.primaryMinor))
                    == requiredDrmDev;
            const bool matchesRender = drmProps.hasRender
                && makedev(static_cast<unsigned int>(drmProps.renderMajor),
                           static_cast<unsigned int>(drmProps.renderMinor))
                    == requiredDrmDev;
            if (!matchesPrimary && !matchesRender) {
                continue;
            }
        }

        int score = 10;
        if (preferSoftware) {
            score = (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) ? 100 : 10;
        } else {
            switch (props.deviceType) {
            case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:
                score = 100;
                break;
            case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU:
                score = 80;
                break;
            case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:
                score = 40;
                break;
            case VK_PHYSICAL_DEVICE_TYPE_CPU:
                score = 20;
                break;
            default:
                score = 10;
                break;
            }
        }
        if (score > bestScore) {
            bestScore = score;
            chosenDev = dev;
            chosenQueueFamily = gfxFamily;
            chosenProps = props;
        }
    }

    if (chosenDev == VK_NULL_HANDLE) {
        if (requiredDrmDev != 0) {
            m_lastError = QStringLiteral("No Vulkan physical device matches DRM device %1:%2")
                              .arg(major(requiredDrmDev))
                              .arg(minor(requiredDrmDev));
        } else {
            m_lastError = QStringLiteral("No Vulkan physical device with a graphics queue found");
        }
        shutdown();
        return false;
    }

    m_physicalDevice = chosenDev;
    m_graphicsQueueFamily = chosenQueueFamily;
    m_caps.deviceName = QString::fromUtf8(chosenProps.deviceName);
    m_caps.deviceType = chosenProps.deviceType;

    // Query device extensions and enable the suite's interop extensions when available
    // (workspace#32 section 2: lavapipe lacks physical_device_drm & acquire_unmodified,
    // and headless does not require DRM).
    std::uint32_t extCount = 0;
    vkEnumDevExts(m_physicalDevice, nullptr, &extCount, nullptr);
    std::vector<VkExtensionProperties> availExts(extCount);
    if (extCount > 0) {
        vkEnumDevExts(m_physicalDevice, nullptr, &extCount, availExts.data());
    }

    std::vector<const char*> enabledExts;
    auto maybeEnable = [&](const char* extName, bool& flag) {
        if (hasExtension(availExts, extName)) {
            enabledExts.push_back(extName);
            flag = true;
        }
    };

    maybeEnable(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, m_caps.hasExternalMemoryFd);
    maybeEnable(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME, m_caps.hasExternalMemoryDmabuf);
    maybeEnable(VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME, m_caps.hasDrmFormatModifier);
    maybeEnable(VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME, m_caps.hasImageFormatList);
    maybeEnable(VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME, m_caps.hasQueueFamilyForeign);
    maybeEnable(VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME, m_caps.hasExternalSemaphoreFd);
    maybeEnable(VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME, m_caps.hasPhysicalDeviceDrm);
#ifdef VK_EXT_EXTERNAL_MEMORY_ACQUIRE_UNMODIFIED_EXTENSION_NAME
    maybeEnable(VK_EXT_EXTERNAL_MEMORY_ACQUIRE_UNMODIFIED_EXTENSION_NAME, m_caps.hasAcquireUnmodified);
#endif

    // Ensure prerequisite extensions for external memory/semaphore when present.
    const auto ensurePrereq = [&](const char* name) {
        if (!hasExtension(availExts, name)) {
            return;
        }
        for (const char* existing : enabledExts) {
            if (std::strcmp(existing, name) == 0) {
                return;
            }
        }
        enabledExts.push_back(name);
    };
    ensurePrereq(VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME);
    ensurePrereq(VK_KHR_EXTERNAL_SEMAPHORE_EXTENSION_NAME);
    ensurePrereq(VK_KHR_BIND_MEMORY_2_EXTENSION_NAME);
    ensurePrereq(VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME);
    ensurePrereq(VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME);
    ensurePrereq(VK_KHR_MAINTENANCE1_EXTENSION_NAME);

    const float queuePriority = 1.0f;
    VkDeviceQueueCreateInfo queueCi{};
    queueCi.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    queueCi.queueFamilyIndex = m_graphicsQueueFamily;
    queueCi.queueCount = 1;
    queueCi.pQueuePriorities = &queuePriority;

    VkPhysicalDeviceVulkan12Features vk12Features{};
    vk12Features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    bool enableVk12Timeline = false;
    if (chosenProps.apiVersion >= VK_API_VERSION_1_2) {
        if (auto vkGetFeatures2 =
                reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(getProc("vkGetPhysicalDeviceFeatures2"))) {
            VkPhysicalDeviceVulkan12Features supportedVk12{};
            supportedVk12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
            VkPhysicalDeviceFeatures2 supportedFeatures2{};
            supportedFeatures2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
            supportedFeatures2.pNext = &supportedVk12;
            vkGetFeatures2(m_physicalDevice, &supportedFeatures2);
            if (supportedVk12.timelineSemaphore == VK_TRUE) {
                vk12Features.timelineSemaphore = VK_TRUE;
                enableVk12Timeline = true;
            }
        }
    }

    VkDeviceCreateInfo devCi{};
    devCi.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    devCi.pNext = enableVk12Timeline ? &vk12Features : nullptr;
    devCi.queueCreateInfoCount = 1;
    devCi.pQueueCreateInfos = &queueCi;
    devCi.enabledExtensionCount = static_cast<std::uint32_t>(enabledExts.size());
    devCi.ppEnabledExtensionNames = enabledExts.empty() ? nullptr : enabledExts.data();

    const VkResult devRes = vkCreateDev(m_physicalDevice, &devCi, nullptr, &m_vkDevice);
    if (devRes != VK_SUCCESS || m_vkDevice == VK_NULL_HANDLE) {
        m_lastError = QStringLiteral("vkCreateDevice failed (VkResult=%1)").arg(static_cast<int>(devRes));
        shutdown();
        return false;
    }

    if (auto vkGetDevQueue =
            reinterpret_cast<PFN_vkGetDeviceQueue>(m_vkGetDeviceProcAddr(m_vkDevice, "vkGetDeviceQueue"))) {
        vkGetDevQueue(m_vkDevice, m_graphicsQueueFamily, 0, &m_graphicsQueue);
    }

    m_vkCreateFence = reinterpret_cast<PFN_vkCreateFence>(m_vkGetDeviceProcAddr(m_vkDevice, "vkCreateFence"));
    m_vkDestroyFence = reinterpret_cast<PFN_vkDestroyFence>(m_vkGetDeviceProcAddr(m_vkDevice, "vkDestroyFence"));
    m_vkGetFenceStatus = reinterpret_cast<PFN_vkGetFenceStatus>(m_vkGetDeviceProcAddr(m_vkDevice, "vkGetFenceStatus"));
    m_vkResetFences = reinterpret_cast<PFN_vkResetFences>(m_vkGetDeviceProcAddr(m_vkDevice, "vkResetFences"));
    m_vkQueueSubmit = reinterpret_cast<PFN_vkQueueSubmit>(m_vkGetDeviceProcAddr(m_vkDevice, "vkQueueSubmit"));
    if (!m_vkCreateFence || !m_vkDestroyFence || !m_vkGetFenceStatus || !m_vkResetFences || !m_vkQueueSubmit) {
        m_lastError = QStringLiteral("Required Vulkan fence/queue functions missing on VkDevice");
        shutdown();
        return false;
    }
    VkFenceCreateInfo fenceCi{};
    fenceCi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    for (RenderDoneFenceSlot& slot : m_frameDoneFences) {
        const VkResult fenceRes = m_vkCreateFence(m_vkDevice, &fenceCi, nullptr, &slot.fence);
        if (fenceRes != VK_SUCCESS || slot.fence == VK_NULL_HANDLE) {
            m_lastError = QStringLiteral("vkCreateFence failed (VkResult=%1)").arg(static_cast<int>(fenceRes));
            shutdown();
            return false;
        }
        slot.frameSerial = 0;
        slot.inFlight = false;
    }
    m_completedGpuFrameSerial = 0;
    m_deviceLost = false;

    // Wrap Phosphor's own VkDevice into QRhi::Vulkan via QRhiVulkanNativeHandles.
    QRhiVulkanInitParams rhiParams;
    rhiParams.inst = m_vkInstance.get();
    QRhiVulkanNativeHandles nativeHandles{};
    nativeHandles.physDev = m_physicalDevice;
    nativeHandles.dev = m_vkDevice;
    nativeHandles.gfxQueueFamilyIdx = m_graphicsQueueFamily;
    nativeHandles.gfxQueueIdx = 0;

    m_rhi.reset(QRhi::create(QRhi::Vulkan, &rhiParams, {}, &nativeHandles));
    if (!m_rhi) {
        m_lastError = QStringLiteral("QRhi::create(QRhi::Vulkan) failed with imported VkDevice");
        shutdown();
        return false;
    }

    m_isVulkan = true;
    ++m_deviceGeneration;

    // Resolve DRM primary and render node dev_t and path for zwp_linux_dmabuf_feedback_v1
    // and wp_linux_drm_syncobj_manager_v1 (workspace#6, #32).
    if (m_caps.hasPhysicalDeviceDrm) {
        if (vkGetPhysProps2) {
            VkPhysicalDeviceDrmPropertiesEXT drmProps{};
            drmProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT;
            VkPhysicalDeviceProperties2 props2{};
            props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            props2.pNext = &drmProps;
            vkGetPhysProps2(m_physicalDevice, &props2);
            if (drmProps.hasPrimary) {
                m_caps.drmPrimaryNodeDev = makedev(static_cast<unsigned int>(drmProps.primaryMajor),
                                                   static_cast<unsigned int>(drmProps.primaryMinor));
            }
            if (drmProps.hasRender) {
                m_caps.drmRenderNodeDev = makedev(static_cast<unsigned int>(drmProps.renderMajor),
                                                  static_cast<unsigned int>(drmProps.renderMinor));
                const std::string directPath = "/dev/dri/renderD" + std::to_string(drmProps.renderMinor);
                struct stat directSt{};
                if (::stat(directPath.c_str(), &directSt) == 0 && directSt.st_rdev == m_caps.drmRenderNodeDev) {
                    m_caps.drmRenderNodePath = QString::fromStdString(directPath);
                } else {
                    for (int idx = 128; idx < 192; ++idx) {
                        const std::string candidate = "/dev/dri/renderD" + std::to_string(idx);
                        struct stat st{};
                        if (::stat(candidate.c_str(), &st) == 0 && st.st_rdev == m_caps.drmRenderNodeDev) {
                            m_caps.drmRenderNodePath = QString::fromStdString(candidate);
                            break;
                        }
                    }
                }
            }
        }
    }
    if (m_caps.drmRenderNodePath.isEmpty()) {
        // Fallback for software devices (e.g. lavapipe) when a DRM render node exists on the host.
        for (int idx = 128; idx < 192; ++idx) {
            const std::string candidate = "/dev/dri/renderD" + std::to_string(idx);
            struct stat st{};
            if (::stat(candidate.c_str(), &st) == 0) {
                m_caps.drmRenderNodePath = QString::fromStdString(candidate);
                if (m_caps.drmRenderNodeDev == 0) {
                    m_caps.drmRenderNodeDev = st.st_rdev;
                }
                break;
            }
        }
    }

    qCInfo(lcPhosphorGpu) << "GpuDevice initialized on Vulkan device:" << m_caps.deviceName
                          << "queueFamily:" << m_graphicsQueueFamily << "validation:" << m_caps.validationEnabled;
    return true;
}

void GpuDevice::shutdown()
{
    // Strict teardown order (workspace#32 section 9):
    // 1. Wait idle & flush all deferred QRhi resources before destroying QRhi.
    if (m_rhi) {
        m_rhi->finish();
    }
    m_deferredDestroy.flushAll();

    // 2. Destroy QRhi (does not destroy our imported VkDevice).
    m_rhi.reset();

    // 3. Destroy Phosphor's own VkDevice.
    if (m_vkDevice != VK_NULL_HANDLE) {
        if (m_vkDeviceWaitIdle) {
            m_vkDeviceWaitIdle(m_vkDevice);
        }
        destroyFrameDoneFences();
        if (m_vkDestroyDevice) {
            m_vkDestroyDevice(m_vkDevice, nullptr);
        }
        m_vkDevice = VK_NULL_HANDLE;
    }

    // 4. Destroy Vulkan debug messenger and QVulkanInstance last.
    if (m_debugMessenger != VK_NULL_HANDLE && m_destroyDebugMessenger && m_vkInstance && m_vkInstance->vkInstance()) {
        m_destroyDebugMessenger(m_vkInstance->vkInstance(), m_debugMessenger, nullptr);
        m_debugMessenger = VK_NULL_HANDLE;
    }
    m_destroyDebugMessenger = nullptr;
    m_vkGetDeviceProcAddr = nullptr;
    m_vkDestroyDevice = nullptr;
    m_vkDeviceWaitIdle = nullptr;
    m_vkCreateFence = nullptr;
    m_vkDestroyFence = nullptr;
    m_vkGetFenceStatus = nullptr;
    m_vkResetFences = nullptr;
    m_vkQueueSubmit = nullptr;
    m_completedGpuFrameSerial = 0;
    m_deviceLost = false;
    m_graphicsQueue = VK_NULL_HANDLE;
    m_physicalDevice = VK_NULL_HANDLE;
    m_graphicsQueueFamily = 0;
    m_vkInstance.reset();
    m_caps = GpuDeviceCapabilities{};
    m_isVulkan = false;
}

PFN_vkVoidFunction GpuDevice::getDeviceProcAddr(const char* name) const noexcept
{
    if (!m_vkGetDeviceProcAddr || m_vkDevice == VK_NULL_HANDLE || !name) {
        return nullptr;
    }
    return m_vkGetDeviceProcAddr(m_vkDevice, name);
}

PFN_vkVoidFunction GpuDevice::getInstanceProcAddr(const char* name) const noexcept
{
    if (!m_vkInstance || !name) {
        return nullptr;
    }
    return m_vkInstance->getInstanceProcAddr(name);
}

PFN_vkGetInstanceProcAddr GpuDevice::vkGetInstanceProcAddrFn() const noexcept
{
    if (!m_vkInstance) {
        return nullptr;
    }
    return reinterpret_cast<PFN_vkGetInstanceProcAddr>(m_vkInstance->getInstanceProcAddr("vkGetInstanceProcAddr"));
}

void GpuDevice::destroyFrameDoneFences() noexcept
{
    for (RenderDoneFenceSlot& slot : m_frameDoneFences) {
        if (slot.fence != VK_NULL_HANDLE && m_vkDestroyFence && m_vkDevice != VK_NULL_HANDLE) {
            m_vkDestroyFence(m_vkDevice, slot.fence, nullptr);
        }
        slot.fence = VK_NULL_HANDLE;
        slot.frameSerial = 0;
        slot.inFlight = false;
    }
}

std::uint64_t GpuDevice::pollCompletedFrameSerial() noexcept
{
    if (!m_isVulkan || m_vkDevice == VK_NULL_HANDLE || !m_vkGetFenceStatus || !m_vkResetFences) {
        return m_completedGpuFrameSerial;
    }
    for (RenderDoneFenceSlot& slot : m_frameDoneFences) {
        if (!slot.inFlight || slot.fence == VK_NULL_HANDLE) {
            continue;
        }
        const VkResult status = m_vkGetFenceStatus(m_vkDevice, slot.fence);
        if (status == VK_SUCCESS) {
            if (slot.frameSerial > m_completedGpuFrameSerial) {
                m_completedGpuFrameSerial = slot.frameSerial;
            }
            (void)m_vkResetFences(m_vkDevice, 1, &slot.fence);
            slot.inFlight = false;
            slot.frameSerial = 0;
        } else if (status == VK_ERROR_DEVICE_LOST) {
            m_deviceLost = true;
            slot.inFlight = false;
            slot.frameSerial = 0;
        }
    }
    return m_completedGpuFrameSerial;
}

std::uint64_t GpuDevice::inFlightFrameCount() const noexcept
{
    std::uint64_t count = 0;
    for (const RenderDoneFenceSlot& slot : m_frameDoneFences) {
        if (slot.inFlight) {
            ++count;
        }
    }
    return count;
}

bool GpuDevice::canStartNextFrame(std::uint64_t maxFramesInFlight) noexcept
{
    if (!m_isVulkan || m_vkDevice == VK_NULL_HANDLE || m_graphicsQueue == VK_NULL_HANDLE) {
        return true;
    }
    (void)pollCompletedFrameSerial();
    if (m_deviceLost) {
        return true;
    }
    return inFlightFrameCount() < maxFramesInFlight;
}

bool GpuDevice::submitFrameDoneFence(std::uint64_t frameSerial) noexcept
{
    if (frameSerial == 0) {
        return false;
    }
    if (!m_isVulkan || m_vkDevice == VK_NULL_HANDLE || m_graphicsQueue == VK_NULL_HANDLE || !m_vkQueueSubmit) {
        if (frameSerial > m_completedGpuFrameSerial) {
            m_completedGpuFrameSerial = frameSerial;
        }
        return true;
    }
    (void)pollCompletedFrameSerial();
    if (m_deviceLost) {
        return false;
    }
    RenderDoneFenceSlot* chosen = nullptr;
    for (RenderDoneFenceSlot& slot : m_frameDoneFences) {
        if (!slot.inFlight && slot.fence != VK_NULL_HANDLE) {
            chosen = &slot;
            break;
        }
    }
    if (!chosen) {
        return false;
    }
    const VkResult subRes = m_vkQueueSubmit(m_graphicsQueue, 0, nullptr, chosen->fence);
    if (subRes != VK_SUCCESS) {
        if (subRes == VK_ERROR_DEVICE_LOST) {
            m_deviceLost = true;
        }
        return false;
    }
    chosen->frameSerial = frameSerial;
    chosen->inFlight = true;
    return true;
}

void GpuDevice::markGpuCompletedUpTo(std::uint64_t frameSerial) noexcept
{
    (void)pollCompletedFrameSerial();
    if (frameSerial > m_completedGpuFrameSerial) {
        m_completedGpuFrameSerial = frameSerial;
    }
}

} // namespace Phosphor
