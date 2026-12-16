// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <gpu/GpuDevice.h>
#include <gpu/GpuTrace.h>

#if defined(PHOSPHOR_TRACY_ENABLED) && defined(TRACY_ENABLE)
#include <QLoggingCategory>
#include <QVulkanInstance>

#include <cstring>
#include <vector>
#endif

namespace Phosphor {

#if defined(PHOSPHOR_TRACY_ENABLED) && defined(TRACY_ENABLE)
namespace {

Q_LOGGING_CATEGORY(lcPhosphorGpuTrace, "phosphor.gpu.trace")

thread_local PFN_vkGetDeviceProcAddr g_tracyInitRawGetDeviceProcAddr = nullptr;

// Work around Tracy 0.15.0 leaving VkCtx::m_vkGetCalibratedTimestampsEXT uninitialized
// when TRACY_VK_USE_SYMBOL_TABLE is enabled and calibrated=false. Passing calibrated=true
// with this filter guarantees m_vkGetCalibratedTimestampsEXT is deterministically set to
// nullptr while GpuDevice does not enable VK_EXT_calibrated_timestamps.
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL tracyFilteredGetDeviceProcAddr(VkDevice device, const char* name)
{
    if (!g_tracyInitRawGetDeviceProcAddr || !name) {
        return nullptr;
    }
    if (std::strcmp(name, "vkGetCalibratedTimestampsEXT") == 0) {
        return nullptr;
    }
    return g_tracyInitRawGetDeviceProcAddr(device, name);
}

} // namespace

GpuTraceScope::GpuTraceScope(GpuTraceContext& ctx, QRhiCommandBuffer* cb,
                             const tracy::SourceLocationData* srcloc) noexcept
    : m_ctx(&ctx)
    , m_cb(cb)
#ifdef TRACY_ON_DEMAND
    , m_connectionId(tracy::GetProfiler().ConnectionId())
#endif
{
    if (!ctx.isActive() || !cb || !srcloc) {
        return;
    }
#ifdef TRACY_ON_DEMAND
    if (!tracy::GetProfiler().IsConnected()) {
        return;
    }
#endif

    cb->beginExternal();
    const VkCommandBuffer vkCb = GpuTraceContext::commandBufferFrom(cb);
    if (vkCb != VK_NULL_HANDLE) {
        const auto queryId = ctx.tracyCtx()->NextQueryId();
        ctx.writeTimestamp(vkCb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queryId);

        auto* item = tracy::Profiler::QueueSerial();
        tracy::MemWrite(&item->hdr.type, tracy::QueueType::GpuZoneBeginSerial);
        tracy::MemWrite(&item->gpuZoneBegin.cpuTime, tracy::Profiler::GetTime());
        tracy::MemWrite(&item->gpuZoneBegin.srcloc, reinterpret_cast<std::uint64_t>(srcloc));
        tracy::MemWrite(&item->gpuZoneBegin.thread, tracy::GetThreadHandle());
        tracy::MemWrite(&item->gpuZoneBegin.queryId, static_cast<std::uint16_t>(queryId));
        tracy::MemWrite(&item->gpuZoneBegin.context, static_cast<std::uint8_t>(ctx.tracyCtx()->GetId()));
        tracy::Profiler::QueueSerialFinish();

        ctx.recordEmittedZone();
        m_active = true;
    }
    cb->endExternal();
}

GpuTraceScope::~GpuTraceScope() noexcept
{
    if (!m_active || !m_ctx || !m_ctx->isActive() || !m_cb) {
        return;
    }

    m_cb->beginExternal();
    const VkCommandBuffer vkCb = GpuTraceContext::commandBufferFrom(m_cb);
    if (vkCb != VK_NULL_HANDLE) {
        const auto queryId = m_ctx->tracyCtx()->NextQueryId();
        m_ctx->writeTimestamp(vkCb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queryId);

#ifdef TRACY_ON_DEMAND
        if (tracy::GetProfiler().ConnectionId() == m_connectionId) {
#endif
            auto* item = tracy::Profiler::QueueSerial();
            tracy::MemWrite(&item->hdr.type, tracy::QueueType::GpuZoneEndSerial);
            tracy::MemWrite(&item->gpuZoneEnd.cpuTime, tracy::Profiler::GetTime());
            tracy::MemWrite(&item->gpuZoneEnd.thread, tracy::GetThreadHandle());
            tracy::MemWrite(&item->gpuZoneEnd.queryId, static_cast<std::uint16_t>(queryId));
            tracy::MemWrite(&item->gpuZoneEnd.context, static_cast<std::uint8_t>(m_ctx->tracyCtx()->GetId()));
            tracy::Profiler::QueueSerialFinish();
#ifdef TRACY_ON_DEMAND
        }
#endif
    }
    m_cb->endExternal();
}
#endif

GpuTraceContext::~GpuTraceContext()
{
    shutdown(nullptr);
}

bool GpuTraceContext::init(GpuDevice& device)
{
    // Tear down any existing context on the previous owning device first.
    shutdown(nullptr);
    m_emittedZoneCount = 0;

#if defined(PHOSPHOR_TRACY_ENABLED) && defined(TRACY_ENABLE)
    if (!device.isVulkan() || !device.vulkanInstance() || device.vulkanInstance()->vkInstance() == VK_NULL_HANDLE
        || device.physicalDevice() == VK_NULL_HANDLE || device.vkDevice() == VK_NULL_HANDLE
        || device.graphicsQueue() == VK_NULL_HANDLE) {
        return false;
    }

    const VkInstance instance = device.vulkanInstance()->vkInstance();
    const VkPhysicalDevice physDev = device.physicalDevice();
    const VkDevice vkDev = device.vkDevice();
    const VkQueue queue = device.graphicsQueue();
    const std::uint32_t queueFamily = device.graphicsQueueFamily();

    const PFN_vkGetInstanceProcAddr getInstProc = device.vkGetInstanceProcAddrFn();
    const PFN_vkGetDeviceProcAddr getDevProc = device.vkGetDeviceProcAddrFn();
    if (!getInstProc || !getDevProc) {
        return false;
    }

    auto getQueueFamilyProps = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
        getInstProc(instance, "vkGetPhysicalDeviceQueueFamilyProperties"));
    auto getPhysProps =
        reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(getInstProc(instance, "vkGetPhysicalDeviceProperties"));
    if (!getQueueFamilyProps || !getPhysProps) {
        return false;
    }

    VkPhysicalDeviceProperties physProps{};
    getPhysProps(physDev, &physProps);
    if (physProps.limits.timestampPeriod <= 0.0f) {
        qCInfo(lcPhosphorGpuTrace) << "Skip Tracy Vulkan GPU context because the device reports zero timestampPeriod";
        return false;
    }

    std::uint32_t qfCount = 0;
    getQueueFamilyProps(physDev, &qfCount, nullptr);
    if (queueFamily >= qfCount) {
        return false;
    }
    std::vector<VkQueueFamilyProperties> qfProps(qfCount);
    getQueueFamilyProps(physDev, &qfCount, qfProps.data());
    if (qfProps[queueFamily].timestampValidBits == 0) {
        qCInfo(lcPhosphorGpuTrace)
            << "Skip Tracy Vulkan GPU context because the graphics queue lacks timestamp queries";
        return false;
    }

    auto createPool = reinterpret_cast<PFN_vkCreateCommandPool>(getDevProc(vkDev, "vkCreateCommandPool"));
    auto destroyPool = reinterpret_cast<PFN_vkDestroyCommandPool>(getDevProc(vkDev, "vkDestroyCommandPool"));
    auto allocCmdBufs = reinterpret_cast<PFN_vkAllocateCommandBuffers>(getDevProc(vkDev, "vkAllocateCommandBuffers"));
    auto freeCmdBufs = reinterpret_cast<PFN_vkFreeCommandBuffers>(getDevProc(vkDev, "vkFreeCommandBuffers"));
    auto cmdWriteTs = reinterpret_cast<PFN_vkCmdWriteTimestamp>(getDevProc(vkDev, "vkCmdWriteTimestamp"));
    if (!createPool || !destroyPool || !allocCmdBufs || !freeCmdBufs || !cmdWriteTs) {
        return false;
    }

    // Drain any queued QRhi work on graphicsQueue before TracyVkContext submits directly to it.
    if (device.rhi()) {
        device.rhi()->finish();
    }

    VkCommandPoolCreateInfo poolCi{};
    poolCi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolCi.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT | VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolCi.queueFamilyIndex = queueFamily;

    VkCommandPool initPool = VK_NULL_HANDLE;
    if (createPool(vkDev, &poolCi, nullptr, &initPool) != VK_SUCCESS || initPool == VK_NULL_HANDLE) {
        qCWarning(lcPhosphorGpuTrace) << "Failed to create transient command pool for Tracy Vulkan init";
        return false;
    }

    VkCommandBufferAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    allocInfo.commandPool = initPool;
    allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocInfo.commandBufferCount = 1;

    VkCommandBuffer initCmd = VK_NULL_HANDLE;
    if (allocCmdBufs(vkDev, &allocInfo, &initCmd) != VK_SUCCESS || initCmd == VK_NULL_HANDLE) {
        destroyPool(vkDev, initPool, nullptr);
        qCWarning(lcPhosphorGpuTrace) << "Failed to allocate init command buffer for Tracy Vulkan context";
        return false;
    }

    g_tracyInitRawGetDeviceProcAddr = getDevProc;
    m_ctx = TracyVkContextCalibrated(instance, physDev, vkDev, queue, initCmd, getInstProc,
                                     &tracyFilteredGetDeviceProcAddr);
    g_tracyInitRawGetDeviceProcAddr = nullptr;

    if (m_ctx) {
        m_device = &device;
        m_deviceGeneration = device.deviceGeneration();
        m_vkCmdWriteTimestamp = cmdWriteTs;
        static constexpr char kContextName[] = "Phosphor Vulkan";
        TracyVkContextName(m_ctx, kContextName, static_cast<std::uint16_t>(sizeof(kContextName) - 1));
        qCInfo(lcPhosphorGpuTrace) << "Tracy Vulkan GPU profiling context initialized";
    }

    freeCmdBufs(vkDev, initPool, 1, &initCmd);
    destroyPool(vkDev, initPool, nullptr);
    return isActive();
#else
    (void)device;
    return false;
#endif
}

void GpuTraceContext::shutdown(GpuDevice* device)
{
#if defined(PHOSPHOR_TRACY_ENABLED) && defined(TRACY_ENABLE)
    if (!m_ctx) {
        m_device = nullptr;
        m_deviceGeneration = 0;
        m_vkCmdWriteTimestamp = nullptr;
        return;
    }
    GpuDevice* const owner = device ? device : m_device;
    const bool deviceAlive =
        owner && owner->vkDevice() != VK_NULL_HANDLE && owner->deviceGeneration() == m_deviceGeneration;
    if (deviceAlive) {
        if (owner->rhi()) {
            owner->rhi()->finish();
        }
        TracyVkDestroy(m_ctx);
    }
    m_ctx = nullptr;
    m_device = nullptr;
    m_deviceGeneration = 0;
    m_vkCmdWriteTimestamp = nullptr;
#else
    (void)device;
#endif
}

void GpuTraceContext::collect(QRhiCommandBuffer* cb)
{
#if defined(PHOSPHOR_TRACY_ENABLED) && defined(TRACY_ENABLE)
    if (!isActive() || !cb) {
        return;
    }
    cb->beginExternal();
    const VkCommandBuffer vkCb = commandBufferFrom(cb);
    if (vkCb != VK_NULL_HANDLE) {
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#endif
        TracyVkCollect(m_ctx, vkCb);
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif
    }
    cb->endExternal();
#else
    (void)cb;
#endif
}

} // namespace Phosphor
