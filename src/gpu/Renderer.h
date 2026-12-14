// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/FramePlan.h>
#include <core/Handle.h>
#include <gpu/ClientDmabufPool.h>
#include <gpu/DmabufSwapchain.h>
#include <gpu/GpuDevice.h>
#include <gpu/HeadlessSwapchain.h>
#include <gpu/RenderTargetPool.h>

#include <QImage>
#include <QVector>

#include <rhi/qrhi.h>
#include <rhi/qshader.h>

#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

namespace Phosphor {

class Compositor;

struct RendererStats
{
    std::uint64_t framesRendered = 0;
    std::uint64_t outputsPresented = 0;
    std::uint64_t outputsSkippedNoDamage = 0;
    std::uint64_t drawsSubmitted = 0;
    std::uint64_t backgroundClearsSubmitted = 0;
    std::uint64_t backgroundClearsCulled = 0;
    std::uint64_t shmUploads = 0;
    std::uint64_t shmPartialRectsUploaded = 0;
    std::uint64_t deviceLostCount = 0;
    std::uint64_t deviceRecoveries = 0;
    std::uint64_t directScanoutFrames = 0;
};

/**
 * @brief Minimal QRhi compositor renderer (workspace#32 section 2).
 *
 * Consumes OutputFramePlan / FramePlan built in the compositor's FrameArena:
 *   - Uploads dirty wl_shm surfaces into per-surface QRhiTextures using
 *     SIGBUS-guarded zero-copy QByteArray::fromRawData views and immediately
 *     releases the client wl_buffer once copied into QRhi's staging buffer.
 *   - Packs all draw uniforms into one dynamic aligned UBO (zero per-draw
 *     SRB allocations in steady state).
 *   - Caches graphics pipelines by (renderPassFormat, textured, blendEnabled,
 *     gammaLut) so opaque draws run with BLEND_MODE_NONE.
 *   - Preserves undamaged swapchain pixels with PreserveColorContents and
 *     clips draws to damage scissor rects.
 *   - Supports pooled offscreen passes (minimal frame graph) and CPU readback
 *     of the last presented frame for tests and test.capture IPC.
 */
class Renderer
{
public:
    Renderer() = default;
    ~Renderer();

    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    [[nodiscard]] bool init(GpuDevice* device);
    void shutdown();

    /// Wire client dma-buf import, feedback formats, and release barriers into @p compositor.
    void attachCompositor(Compositor& compositor);
    void detachCompositor(Compositor& compositor) noexcept;

    [[nodiscard]] const ClientDmabufPool& dmabufPool() const noexcept
    {
        return m_dmabufPool;
    }

    [[nodiscard]] bool isInitialized() const noexcept
    {
        return m_initialized;
    }

    /// Notify renderer of compositor entity lifecycle changes.
    void onOutputAdded(OutputId id, std::int32_t pixelWidth, std::int32_t pixelHeight);
    void onOutputUpdated(OutputId id, std::int32_t pixelWidth, std::int32_t pixelHeight);
    void onOutputRemoved(OutputId id);
    void onSurfaceDestroyed(SurfaceId id);

    /// Optional callback invoked inside renderFrame() after applyCommits() and
    /// before visibility/damage planning (used to sync in-process QQuickRenderControl overlays).
    using PreFrameCallback = void (*)(void* userData, std::uint32_t timestampMs);
    void setPreFrameCallback(PreFrameCallback cb, void* userData) noexcept
    {
        m_preFrameCb = cb;
        m_preFrameUserData = userData;
    }

    /// Optional callbacks invoked before GPU teardown and after recovery finishes
    /// during device-loss recovery (used to release and rebind overlay QRhi state).
    using BeforeDeviceResetCallback = void (*)(void* userData);
    using AfterDeviceResetCallback = void (*)(void* userData, bool recovered);
    void setDeviceResetCallbacks(BeforeDeviceResetCallback beforeCb, AfterDeviceResetCallback afterCb,
                                 void* userData) noexcept
    {
        m_beforeDeviceResetCb = beforeCb;
        m_afterDeviceResetCb = afterCb;
        m_deviceResetUserData = userData;
    }

    /// Execute full GPU device-loss recovery (workspace#32 section 2).
    /// Recreates VkDevice and QRhi, re-imports cached client dma-bufs, marks live
    /// SHM textures lost, invalidates output buffers, and sends configure to mapped views.
    [[nodiscard]] bool recoverFromDeviceLoss(Compositor& compositor);
    /// Register a host-owned QRhiTexture (such as an offscreen QQuickRenderControl
    /// overlay target) for sampling by DrawOpKind::ExternalTexture scene nodes.
    /// Returns a monotonic non-zero external texture ID (0 if uninitialized).
    [[nodiscard]] std::uint64_t registerExternalTexture(QRhiTexture* texture, bool yInverted = false);
    void updateExternalTexture(std::uint64_t id, QRhiTexture* texture, bool yInverted = false);
    void unregisterExternalTexture(std::uint64_t id);

    /// Borrow the committed GPU texture for a mapped view (SHM or imported dma-buf),
    /// or nullptr when unavailable. Used for zero-copy in-process thumbnails.
    [[nodiscard]] QRhiTexture* surfaceTextureForView(const Compositor& compositor, ViewId viewId) const noexcept;

    /// Execute one full compositor frame: applyCommits -> visibility/damage ->
    /// render damaged outputs -> commitOutputFrame -> finishFrame.
    /// Returns the number of outputs that performed GPU rendering.
    std::uint32_t renderFrame(Compositor& compositor, std::uint32_t timestampMs, bool forceRenderAll = false);

    /// Execute an explicit FramePlan into the target output's swapchain
    /// (useful for offscreen-pass and custom plan tests).
    [[nodiscard]] bool executeFramePlan(Compositor& compositor, const FramePlan& plan, std::uint64_t presentTimeNs);

    /// Capture the last presented framebuffer of @p outputId into @p outImage.
    /// If the output has not been rendered yet, forces one frame first.
    [[nodiscard]] bool captureOutput(Compositor& compositor, OutputId outputId, QImage& outImage);

    [[nodiscard]] const RendererStats& stats() const noexcept
    {
        return m_stats;
    }

    void resetStats() noexcept
    {
        m_stats = RendererStats{};
    }

    [[nodiscard]] std::uint64_t frameSerial() const noexcept
    {
        return m_frameSerial;
    }

    [[nodiscard]] std::size_t surfaceTextureCount() const noexcept
    {
        return m_surfaceTextures.size();
    }

private:
    struct alignas(16) QuadParamsStd140
    {
        float dstRectPx[4];
        float outputSizePx[4];
        float srcUv[4];
        float colorRgba[4];
        float cornerRadiiPx[4];
        std::int32_t flags[4];
        float cutoutRectPx[4];
        float cutoutRadiiPx[4];
        float shadowParams[4];
    };
    static_assert(sizeof(QuadParamsStd140) == 144);

    struct SurfaceTextureEntry
    {
        std::unique_ptr<QRhiTexture> texture;
        std::unique_ptr<QRhiShaderResourceBindings> srb;
        QRhiTexture::Format format = QRhiTexture::RGBA8;
        std::int32_t width = 0;
        std::int32_t height = 0;
        std::uint64_t uploadedSerial = 0;
        std::uint64_t srbUboGeneration = 0;
    };

    struct GammaLutEntry
    {
        std::unique_ptr<QRhiTexture> texture;
        std::unique_ptr<QRhiShaderResourceBindings> srb;
        std::int32_t lutSize = 0;
        std::uint64_t uploadedGeneration = 0;
        std::uint64_t srbUboGeneration = 0;
        std::uint32_t srbSceneTargetId = 0;
        QRhiTexture* srbSceneTexture = nullptr;
    };

    struct ExternalTextureEntry
    {
        QRhiTexture* texture = nullptr;
        std::unique_ptr<QRhiShaderResourceBindings> srb;
        std::uint64_t srbUboGeneration = 0;
        bool yInverted = false;
    };

    struct PipelineKey
    {
        QVector<quint32> rpFormat;
        bool textured = false;
        bool blendEnabled = false;
        bool gammaLut = false;

        [[nodiscard]] bool operator==(const PipelineKey& other) const noexcept
        {
            return textured == other.textured && blendEnabled == other.blendEnabled && gammaLut == other.gammaLut
                && rpFormat == other.rpFormat;
        }
    };

    struct PipelineEntry
    {
        PipelineKey key;
        std::unique_ptr<QRhiGraphicsPipeline> pipeline;
    };

    struct PreparedDraw
    {
        const QuadDrawItem* item = nullptr;
        SurfaceTextureEntry* surfaceTex = nullptr;
        ClientDmabufPool::ImportedEntry* dmabufTex = nullptr;
        ExternalTextureEntry* externalTex = nullptr;
        PooledRenderTarget* offscreenSrc = nullptr;
        std::uint32_t uboSlot = 0;
        bool blendEnabled = false;
    };

    struct AcquiredTarget
    {
        HeadlessSwapchain* headlessSwapchain = nullptr;
        HeadlessSwapchain::Slot* headlessSlot = nullptr;
        DmabufSwapchain* dmabufSwapchain = nullptr;
        DmabufSwapchain::Slot* dmabufSlot = nullptr;

        [[nodiscard]] QRhiTextureRenderTarget* renderTarget() const noexcept
        {
            return dmabufSlot ? dmabufSlot->renderTarget.get()
                              : (headlessSlot ? headlessSlot->renderTarget.get() : nullptr);
        }

        [[nodiscard]] QRhiRenderPassDescriptor* renderPassDesc() const noexcept
        {
            return dmabufSlot ? dmabufSlot->renderPassDesc.get()
                              : (headlessSlot ? headlessSlot->renderPassDesc.get() : nullptr);
        }

        [[nodiscard]] std::uint64_t bufferKey() const noexcept
        {
            return dmabufSlot ? dmabufSlot->bufferKey : (headlessSlot ? headlessSlot->bufferKey : 0);
        }

        [[nodiscard]] bool isValid() const noexcept
        {
            return (dmabufSwapchain && dmabufSlot) || (headlessSwapchain && headlessSlot);
        }
    };

    [[nodiscard]] bool loadShaders();
    [[nodiscard]] bool ensureUboCapacity(std::size_t requiredDraws);
    [[nodiscard]] bool ensureSurfaceSrb(SurfaceTextureEntry& entry);
    [[nodiscard]] bool ensureDmabufSrb(ClientDmabufPool::ImportedEntry& entry);
    [[nodiscard]] bool ensureExternalSrb(ExternalTextureEntry& entry);
    [[nodiscard]] GammaLutEntry* uploadOutputGammaLut(Compositor& compositor, OutputId outputId, QRhiCommandBuffer* cb);
    [[nodiscard]] bool ensureGammaSrb(GammaLutEntry& entry, const PooledRenderTarget& sceneRt);
    [[nodiscard]] QRhiGraphicsPipeline* pipelineFor(QRhiRenderPassDescriptor* rpDesc, bool textured, bool blendEnabled,
                                                    bool gammaLut = false);
    [[nodiscard]] SurfaceTextureEntry* uploadSurfaceShm(Compositor& compositor, SurfaceId surfaceId,
                                                        QRhiCommandBuffer* cb);
    static bool handleImportDmabuf(void* userData, BufferId bufferId, const ClientDmabufDesc& desc);
    static void handleDestroyDmabuf(void* userData, BufferId bufferId);
    static bool handleQueueDmabufRelease(void* userData, BufferId bufferId, SyncTimelineId releaseTimeline,
                                         std::uint64_t releasePoint, bool releaseOwnership);
    void fillQuadParams(const QuadDrawItem& item, std::int32_t rtWidth, std::int32_t rtHeight,
                        QuadParamsStd140& outParams) const noexcept;
    void emitDraw(QRhiCommandBuffer* cb, QRhiRenderPassDescriptor* rpDesc, std::int32_t rtWidth, std::int32_t rtHeight,
                  const PreparedDraw& draw, QRhiShaderResourceBindings* overrideSrb, const RectI& scissorTopLeft);
    [[nodiscard]] std::uint32_t submitFramePlan(Compositor& compositor, const FramePlan& plan,
                                                const std::vector<AcquiredTarget>& preAcquiredTargets,
                                                std::uint64_t presentTimeNs,
                                                std::vector<std::size_t>* presentedPassIndices = nullptr);

    GpuDevice* m_device = nullptr;
    RenderTargetPool m_rtPool;
    ClientDmabufPool m_dmabufPool;
    std::unordered_map<OutputId, std::unique_ptr<HeadlessSwapchain>> m_swapchains;
    std::unordered_map<OutputId, std::unique_ptr<DmabufSwapchain>> m_dmabufSwapchains;
    std::unordered_map<OutputId, QSize> m_dmabufFailedSizes;
    std::unordered_map<SurfaceId, SurfaceTextureEntry> m_surfaceTextures;
    std::unordered_map<OutputId, GammaLutEntry> m_outputGammaLuts;
    std::unordered_map<std::uint64_t, ExternalTextureEntry> m_externalTextures;
    std::uint64_t m_nextExternalTextureId = 1;
    PreFrameCallback m_preFrameCb = nullptr;
    void* m_preFrameUserData = nullptr;
    BeforeDeviceResetCallback m_beforeDeviceResetCb = nullptr;
    AfterDeviceResetCallback m_afterDeviceResetCb = nullptr;
    void* m_deviceResetUserData = nullptr;
    bool m_pendingDeviceLost = false;
    std::vector<BufferId> m_frameDmabufScratch;
    std::vector<AcquiredTarget> m_acquiredTargetsScratch;
    std::vector<std::size_t> m_presentedPassIndicesScratch;

    QShader m_quadVert;
    QShader m_quadFrag;
    QShader m_solidVert;
    QShader m_solidFrag;
    QShader m_gammaFrag;

    std::unique_ptr<QRhiBuffer> m_quadVbo;
    std::unique_ptr<QRhiSampler> m_sampler;
    std::unique_ptr<QRhiSampler> m_nearestSampler;
    std::unique_ptr<QRhiShaderResourceBindings> m_solidLayoutSrb;
    std::unique_ptr<QRhiShaderResourceBindings> m_texturedLayoutSrb;
    std::unique_ptr<QRhiShaderResourceBindings> m_gammaLayoutSrb;

    std::unique_ptr<QRhiBuffer> m_ubo;
    std::unique_ptr<QRhiShaderResourceBindings> m_solidSrb;
    std::uint32_t m_uboStride = 256;
    std::size_t m_uboCapacityDraws = 0;
    std::uint64_t m_uboGeneration = 0;
    std::vector<std::byte> m_uboStaging;

    std::vector<PipelineEntry> m_pipelines;
    std::vector<std::unique_ptr<QRhiShaderResourceBindings>> m_transientOffscreenSrbs;

    RendererStats m_stats{};
    std::uint64_t m_frameSerial = 0;
    bool m_staticUploaded = false;
    bool m_initialized = false;
};

} // namespace Phosphor
