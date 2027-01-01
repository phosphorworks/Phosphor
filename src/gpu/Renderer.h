// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/FramePlan.h>
#include <core/Handle.h>
#include <gpu/ClientDmabufPool.h>
#include <gpu/CustomShaderRenderer.h>
#include <gpu/DmabufSwapchain.h>
#include <gpu/GpuDevice.h>
#include <gpu/GpuTrace.h>
#include <gpu/HeadlessSwapchain.h>
#include <gpu/OutputRecorder.h>
#include <gpu/RenderTargetPool.h>
#include <gpu/SecondaryGpuBlitter.h>
#include <gpu/TargetColors.h>

#include <QImage>
#include <QVector>

#include <rhi/qrhi.h>
#include <rhi/qshader.h>

#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <string>
#include <vector>

namespace Phosphor {

class Compositor;
enum class CaptureDmabufResult : std::uint8_t;
struct ImageCaptureDmabufRedaction;

/// What the renderer holds on the GPU, by owner. The bytes are an estimate from size and format, so they
/// leave out row padding and mip levels. Client buffers belong to the clients and count as imports only.
struct GpuMemoryStats
{
    struct Bucket
    {
        std::uint32_t count = 0;
        std::uint64_t bytes = 0;
    };
    Bucket renderTargetPool; ///< Pooled offscreen targets with their depth buffers
    Bucket staticBlurCaches; ///< The unblurred and blurred backdrop of each output
    Bucket snapshots; ///< Frozen textures of closing and animated views
    Bucket surfaceTextures; ///< Uploaded wl_shm client content
    Bucket headlessSwapchains; ///< Images and depth buffers of headless outputs
    Bucket externalTextures; ///< Textures that other owners registered (decoration chain caches among them)
    std::uint32_t multipassSlots = 0; ///< Live multipass shader instances (their buffers are not counted)
    std::uint32_t clientDmabufImports = 0;
    std::uint32_t deferredDestroyPending = 0;
};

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
    std::uint64_t staticBlurCacheRebuilds = 0;
    std::uint64_t staticBlurFastDraws = 0;
    std::uint64_t liveBlurDraws = 0;
    std::uint64_t crossfadeLayers = 0; ///< Render passes that mix the old and the new picture of windows
    std::uint64_t analyticShadowDraws = 0;
    std::uint64_t wobblyDraws = 0;
    std::uint64_t hdrFramesRendered = 0;
    std::uint64_t colorManagedDraws = 0;
    std::uint64_t packPictures = 0; ///< Render passes that make a picture that a shader pack can read
    std::uint64_t yuvDraws = 0;
    std::uint64_t overlayPlaneFrames = 0;
    std::uint64_t secondaryGpuBlitFrames = 0;
    std::uint64_t framesDeferredGpuBusy = 0;
    std::uint64_t dmabufCaptures = 0;
};

/// What an animation pack draws of a window.
enum class PackDraw : std::uint8_t {
    None,
    Morph, ///< The change of its size
    TabSwitch,
    Other, ///< The window at rest: an open, a focus or a move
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
 *   - Caches graphics pipelines by (renderPassFormat, kind, blendEnabled)
 *     so opaque draws run with BLEND_MODE_NONE.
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

    [[nodiscard]] SecondaryGpuBlitter& secondaryGpuBlitter() noexcept
    {
        return m_secondaryGpuBlitter;
    }

    [[nodiscard]] const SecondaryGpuBlitter& secondaryGpuBlitter() const noexcept
    {
        return m_secondaryGpuBlitter;
    }

    [[nodiscard]] bool isInitialized() const noexcept
    {
        return m_initialized;
    }

    [[nodiscard]] bool isGpuTraceActive() const noexcept
    {
        return m_gpuTrace.isActive();
    }

    [[nodiscard]] std::uint64_t gpuTraceEmittedZoneCount() const noexcept
    {
        return m_gpuTrace.emittedZoneCount();
    }

    [[nodiscard]] GpuDevice* device() const noexcept
    {
        return m_device;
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
    /// Returns a monotonic non-zero external texture ID (0 if uninitialized). @p color says what the pixels are.
    /// Without it, they are sRGB.
    [[nodiscard]] std::uint64_t registerExternalTexture(QRhiTexture* texture, bool yInverted = false,
                                                        std::optional<ColorImageDescription> color = std::nullopt);
    /// The same picture as the one of @p id, with colors that sRGB cannot hold. An HDR output draws it in place of the
    /// sRGB one. The renderer owns @p texture until the ID goes away.
    void addWidePicture(std::uint64_t id, std::unique_ptr<QRhiTexture> texture, bool yInverted,
                        const ColorImageDescription& color);
    /// True if an HDR output can get colors from the texture that sRGB cannot hold.
    [[nodiscard]] bool externalTextureHasWideColors(std::uint64_t id) const noexcept;
    void updateExternalTexture(std::uint64_t id, QRhiTexture* texture, bool yInverted = false);
    void unregisterExternalTexture(std::uint64_t id);

    /// Borrow the committed GPU texture for a mapped view (SHM or imported dma-buf),
    /// or nullptr when unavailable. Used for zero-copy in-process thumbnails.
    [[nodiscard]] QRhiTexture* surfaceTextureForView(const Compositor& compositor, ViewId viewId) const noexcept;

    /// Draw @p viewId upright into a texture of its own, now, with its decoration when @p decorations is true. Null
    /// when the view has no content. Do not call it while a frame records.
    [[nodiscard]] std::unique_ptr<QRhiTexture> captureViewPicture(Compositor& compositor, ViewId viewId,
                                                                  bool decorations, SnapshotCaptureResult& outResult);

    /// Execute one full compositor frame: applyCommits -> visibility/damage ->
    /// render damaged outputs -> commitOutputFrame -> finishFrame.
    /// Returns the number of outputs that performed GPU rendering.
    std::uint32_t renderFrame(Compositor& compositor, std::uint32_t timestampMs, bool forceRenderAll = false);

    /// Execute an explicit FramePlan into the target output's swapchain
    /// (useful for offscreen-pass and custom plan tests).
    [[nodiscard]] bool executeFramePlan(Compositor& compositor, const FramePlan& plan, std::uint64_t presentTimeNs);

    /// Capture the last presented framebuffer of @p outputId into @p outImage.
    /// When the output has no frame yet, or the host of a windowed session still holds the last one, this presents a
    /// new frame and captures that one.
    [[nodiscard]] bool captureOutput(Compositor& compositor, OutputId outputId, QImage& outImage);

    /// Result of startRecording().
    struct RecordingInfo
    {
        bool ok = false;
        QString error;
        std::int32_t width = 0;
        std::int32_t height = 0;
        std::uint32_t refreshMilliHz = 0;
    };

    /// Test mode: stream each presented frame of @p outputId to @p path as raw RGBA8888 at the output's refresh
    /// rate (see OutputRecorder). The command buffer of each recorded frame also copies the frame into a staging
    /// texture, and the read-back of that copy runs at the start of the next renderFrame(). So it waits neither for
    /// the rendering of the frame nor for the release of the presented buffer. A recorded output uses neither direct
    /// scanout nor overlay planes, so that every frame goes through a swapchain buffer.
    [[nodiscard]] RecordingInfo startRecording(Compositor& compositor, OutputId outputId, const QString& path);

    /// Result of stopRecording().
    struct StoppedRecording
    {
        std::string output;
        OutputRecorder::Stats stats;
    };
    /// Stop the recording of the output named @p outputName, or of the only recording when the name is empty. A
    /// recording that ended by itself (an error, a mode change, a removed output) still answers with its totals.
    [[nodiscard]] std::optional<StoppedRecording> stopRecording(Compositor& compositor, const std::string& outputName);

    using PlanAugmentCallback = void (*)(void* userData, const Compositor& compositor, OutputFramePlan& plan);
    using FramePlanAugmentCallback = void (*)(void* userData, const Compositor& compositor, FramePlan& framePlan,
                                              OutputFramePlan& outputPlan);
    using SurfaceCompositeCaptureCallback = bool (*)(void* userData, Compositor& compositor, ViewId viewId,
                                                     SnapshotCaptureFlags flags, SnapshotCaptureResult* outResult);

    /// Register an optional callback invoked after an output frame plan is built so
    /// animation legs and pointer trail passes can append custom shader draw items before GPU execution.
    void setPlanAugmentCallback(PlanAugmentCallback cb, void* userData) noexcept
    {
        m_planAugmentCb = cb;
        m_planAugmentUserData = userData;
    }

    /// Register an optional surface decoration callback invoked before m_planAugmentCb
    /// with access to both FramePlan (to emit offscreen chain passes) and OutputFramePlan.
    void setSurfaceAugmentCallback(FramePlanAugmentCallback cb, void* userData) noexcept
    {
        m_surfaceAugmentCb = cb;
        m_surfaceAugmentUserData = userData;
    }

    using PackDrawsViewCallback = PackDraw (*)(void* userData, const Compositor& compositor, ViewId viewId);

    using PackDrawsMorphCallback = bool (*)(void* userData, const Compositor& compositor, ViewId viewId,
                                            LayoutCrossfadeKind kind);

    using PackDrawsTabSwitchCallback = bool (*)(void* userData, const Compositor& compositor, ViewId viewId);

    /// Register the answers to packDrawsView(), to SnapshotHooks::packDrawsMorph and to
    /// SnapshotHooks::packDrawsTabSwitch. The animation controller gives them.
    void setPackDrawsCallbacks(PackDrawsViewCallback cb, PackDrawsMorphCallback morphCb,
                               PackDrawsTabSwitchCallback tabSwitchCb, void* userData) noexcept
    {
        m_packDrawsViewCb = cb;
        m_packDrawsMorphCb = morphCb;
        m_packDrawsTabSwitchCb = tabSwitchCb;
        m_packDrawsViewUserData = userData;
    }

    /// What an animation pack draws of @p viewId now. The pack then needs the decorated window as one picture.
    [[nodiscard]] PackDraw packDrawsView(const Compositor& compositor, ViewId viewId) const
    {
        return m_packDrawsViewCb ? m_packDrawsViewCb(m_packDrawsViewUserData, compositor, viewId) : PackDraw::None;
    }

    /// Register an optional callback invoked by captureViewCompositeToTexture() when
    /// IncludeDecorations is set so close ghosts and animations receive decorated surface composites.
    void setSurfaceCompositeCaptureCallback(SurfaceCompositeCaptureCallback cb, void* userData) noexcept
    {
        m_surfaceCaptureCb = cb;
        m_surfaceCaptureUserData = userData;
    }

    /// Register an optional pre-frame callback for SurfaceDecorationController (syncs SsdChromeCache
    /// without conflicting with setPreFrameCallback used by in-process QML overlays).
    void setSurfacePreFrameCallback(PreFrameCallback cb, void* userData) noexcept
    {
        m_surfacePreFrameCb = cb;
        m_surfacePreFrameUserData = userData;
    }

    /// Register optional device-reset callbacks for SurfaceDecorationController (releases GPU caches
    /// cleanly on device loss without conflicting with setDeviceResetCallbacks).
    void setSurfaceDeviceResetCallbacks(BeforeDeviceResetCallback beforeCb, AfterDeviceResetCallback afterCb,
                                        void* userData) noexcept
    {
        m_surfaceBeforeDeviceResetCb = beforeCb;
        m_surfaceAfterDeviceResetCb = afterCb;
        m_surfaceDeviceResetUserData = userData;
    }

    /// Register an optional pre-frame callback for PointerTrailController (updates pointer liveness,
    /// hardware cursor override, and damage before visibility and cursor sync).
    void setPointerPreFrameCallback(PreFrameCallback cb, void* userData) noexcept
    {
        m_pointerPreFrameCb = cb;
        m_pointerPreFrameUserData = userData;
    }

    /// Register an optional plan-augment callback for PointerTrailController (emits below/above
    /// pointer shader passes around the cursor draw item).
    void setPointerAugmentCallback(PlanAugmentCallback cb, void* userData) noexcept
    {
        m_pointerAugmentCb = cb;
        m_pointerAugmentUserData = userData;
    }

    /// Register optional device-reset callbacks for PointerTrailController.
    void setPointerDeviceResetCallbacks(BeforeDeviceResetCallback beforeCb, AfterDeviceResetCallback afterCb,
                                        void* userData) noexcept
    {
        m_pointerBeforeDeviceResetCb = beforeCb;
        m_pointerAfterDeviceResetCb = afterCb;
        m_pointerDeviceResetUserData = userData;
    }

    /// Register a composable FramePlan pass stage executed in deterministic PassStageKind order
    /// during renderFrame(). Returns a monotonic stage ID for removePassStage().
    [[nodiscard]] std::uint64_t addPassStage(PassStageKind kind, FramePlanAugmentCallback cb, void* userData);
    bool removePassStage(std::uint64_t stageId);

    [[nodiscard]] const RenderTargetPool& renderTargetPool() const noexcept
    {
        return m_rtPool;
    }

    /// Total active on-demand depth-stencil attachments across swapchains and pooled targets (0 when 2D idle).
    [[nodiscard]] std::size_t activeDepthAttachmentCount() const noexcept;

    /// Current monotonic frame serial (useful for deferred GPU resource retirement).
    [[nodiscard]] std::uint64_t frameSerial() const noexcept
    {
        return m_frameSerial;
    }

    /// Monotonic frame serial at which @p externalId last received a completed offscreen GPU copy (0 if none).
    [[nodiscard]] std::uint64_t externalTextureCopySerial(std::uint64_t externalId) const noexcept
    {
        const auto it = m_externalTextureCopySerial.find(externalId);
        return (it != m_externalTextureCopySerial.end()) ? it->second : 0;
    }

    /// Surface a FrameOpDeviceLost observed by a GPU cache subsystem outside submitFramePlan().
    void markDeviceLost() noexcept
    {
        m_pendingDeviceLost = true;
        ++m_stats.deviceLostCount;
    }

    /// Ensure the per-output static backdrop texture (BACKGROUND + BOTTOM) is cached for @p outputId.
    [[nodiscard]] bool hasStaticBackdropTexture(OutputId outputId) const noexcept
    {
        const auto it = m_staticBlurCaches.find(outputId);
        return it != m_staticBlurCaches.end() && it->second.valid && it->second.noBlurTex != nullptr;
    }

    /// Register a host-owned snapshot texture into Renderer's owned snapshot pool so Compositor
    /// snapshot release hooks destroy it cleanly when a ghost or crossfade completes.
    [[nodiscard]] std::uint64_t adoptOwnedSnapshotTexture(std::unique_ptr<QRhiTexture> texture, bool yInverted = false);

    [[nodiscard]] CustomShaderRenderer& customShaders() noexcept
    {
        return m_customShaders;
    }

    [[nodiscard]] const CustomShaderRenderer& customShaders() const noexcept
    {
        return m_customShaders;
    }

    [[nodiscard]] AsyncShaderBaker& shaderBaker() noexcept
    {
        return m_customShaders.baker();
    }

    [[nodiscard]] UserTextureCache& userTextureCache() noexcept
    {
        return m_customShaders.userTextures();
    }

    void setAudioSpectrum(std::span<const float> spectrum)
    {
        m_customShaders.setAudioSpectrum(spectrum);
    }

    [[nodiscard]] const RendererStats& stats() const noexcept
    {
        return m_stats;
    }

    /// Count what the renderer holds on the GPU now (for the test dump and for memory profiles).
    [[nodiscard]] GpuMemoryStats gpuMemoryStats() const;

    void resetStats() noexcept
    {
        m_stats = RendererStats{};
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

    struct alignas(16) WobblyParamsStd140
    {
        float ctrlX[16];
        float ctrlY[16];
        float outputSizePx[4];
        float srcUv[4];
        std::int32_t flags[4];
    };
    static_assert(sizeof(WobblyParamsStd140) == 176);

    struct alignas(16) ColorParamsStd140
    {
        // First 144 bytes match QuadParamsStd140 identically for shared quad.vert.
        float dstRectPx[4];
        float outputSizePx[4];
        float srcUv[4];
        float colorRgba[4];
        float cornerRadiiPx[4];
        std::int32_t flags[4];
        float cutoutRectPx[4];
        float cutoutRadiiPx[4];
        float shadowParams[4];
        // Color management / YUV / HDR encode parameters (112 bytes -> 256 bytes total).
        float primariesCol0[4];
        float primariesCol1[4];
        float primariesCol2[4];
        std::int32_t colorFlags[4];
        float srcLuminance[4];
        float dstLuminance[4];
        float colorExtra[4];
    };
    static_assert(sizeof(ColorParamsStd140) == 256);

    struct alignas(16) Quad3DParamsStd140
    {
        float modelMatrix[16];
        float dstRectPx[4];
        float outputSizePx[4];
        float cameraParams[4];
        float srcUv[4];
        float colorRgba[4];
        float cornerRadiiPx[4];
        std::int32_t flags[4];
        float primaries[3][4]; ///< From sRGB to the primaries of a linear target
    };
    static_assert(sizeof(Quad3DParamsStd140) == 224);

    enum class PipelineKind : std::uint8_t {
        Solid = 0,
        Textured = 1,
        GammaLut = 2,
        BoxShadow = 3,
        KawaseDown = 4,
        KawaseUp = 5,
        BlurComposite = 6,
        Wobbly = 7,
        ColorTextured = 8,
        YuvTextured = 9,
        HdrEncode = 10,
        AccessibilityZoom = 11,
        Quad3DCullBack = 12,
        Quad3DNoCull = 13,
    };

    /// What a pack reads.
    enum class PackSource : std::uint8_t {
        Surface = 0,
        External = 1,
        Offscreen = 2,
        StaticBackdrop = 3,
        StaticBlur = 4,
    };

    struct StaticBlurCacheEntry
    {
        std::unique_ptr<QRhiTexture> noBlurTex;
        std::unique_ptr<QRhiRenderPassDescriptor> noBlurRpDesc;
        std::unique_ptr<QRhiTextureRenderTarget> noBlurRt;
        std::unique_ptr<QRhiTexture> blurTex;
        std::unique_ptr<QRhiRenderPassDescriptor> blurRpDesc;
        std::unique_ptr<QRhiTextureRenderTarget> blurRt;
        QSize pixelSize;
        QRhiTexture::Format format = QRhiTexture::RGBA8;
        std::uint64_t cachedRevision = 0;
        std::uint16_t cachedRadiusPx = 0;
        long settingsRadiusPx = 0; ///< The blur radius of the settings when the cache was made
        bool valid = false;

        /// A pack cannot read the linear cache of an HDR output. It gets a copy, which stays until the cache changes.
        struct PackCopy
        {
            std::unique_ptr<QRhiTexture> texture;
            std::unique_ptr<QRhiRenderPassDescriptor> rpDesc;
            std::unique_ptr<QRhiTextureRenderTarget> target;
            std::uint64_t contentSerial = 0; ///< Of the cache when the copy was made
        };
        PackCopy noBlurForPacks;
        PackCopy blurForPacks;
        std::uint64_t contentSerial = 0; ///< Counts the rebuilds
        TargetColors colors;
        bool hasWideContent = false; ///< A surface in the cache has colors that sRGB cannot hold

        [[nodiscard]] PackCopy& copyForPacks(PackSource source) noexcept
        {
            return source == PackSource::StaticBlur ? blurForPacks : noBlurForPacks;
        }

        /// The colors of the copies for the packs.
        [[nodiscard]] TargetColors colorsForPacks() const
        {
            return hasWideContent ? colors.ofPackPictures() : TargetColors{};
        }

        /// Whether a pack that reads pictures in @p wanted can read the copies. A window capture is sRGB, or has the
        /// colors of another output, so it needs a picture of its own.
        [[nodiscard]] bool canServe(const TargetColors& wanted) const
        {
            const std::optional<ColorImageDescription> own = colorsForPacks().description();
            return wanted.takesUnchanged(own ? &*own : nullptr);
        }

        /// Whether the cache can serve a frame that asks for @p radiusPx. A frame asks only for what its damage
        /// touches, so one that asks for less uses the wider blur. Else two users with different radii would make the
        /// cache again in every frame. A change of the settings is a new revision, which starts with the radius asked
        /// for.
        [[nodiscard]] bool fits(const QSize& size, QRhiTexture::Format wanted, std::uint64_t revision,
                                std::uint16_t radiusPx) const noexcept
        {
            return valid && pixelSize == size && format == wanted && cachedRevision == revision
                && cachedRadiusPx >= radiusPx;
        }
    };

    struct PendingSnapshotCopy
    {
        std::uint64_t externalId = 0;
        SurfaceId sourceSurface;
        QRhiTexture* sourceTex = nullptr;
        QRhiTexture* dstTex = nullptr;
    };

    struct SurfaceTextureEntry
    {
        std::unique_ptr<QRhiTexture> texture;
        std::unique_ptr<QRhiShaderResourceBindings> srb;
        QRhiTexture::Format format = QRhiTexture::RGBA8;
        std::int32_t width = 0;
        std::int32_t height = 0;
        std::uint64_t uploadedSerial = 0;
        std::uint64_t srbUboGeneration = 0;
        std::uint64_t lastUsedFrame = 0;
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
        bool srbLinearSampler = false;
    };

    struct ExternalTextureEntry
    {
        QRhiTexture* texture = nullptr;
        std::unique_ptr<QRhiShaderResourceBindings> srb;
        std::uint64_t srbUboGeneration = 0;
        bool yInverted = false;
        std::optional<ColorImageDescription> color; ///< Of the pixels. Nothing stands for sRGB.
        /// How the pixels of a raw copy of a client buffer differ from premultiplied RGBA. The draws of such a copy
        /// have the flags already, so only the pictures for packs use them.
        QuadFormatFlags formatFlags = QuadFormatFlags::None;
    };

    /// The picture of an external texture that fits one target best.
    struct ExternalPicture
    {
        ExternalTextureEntry* entry = nullptr;
        const ColorImageDescription* color = nullptr; ///< Null for sRGB
    };

    /// See addWidePicture().
    struct WidePicture
    {
        std::unique_ptr<QRhiTexture> texture;
        ExternalTextureEntry entry;
    };

    /// What a draw does with the pixels below it.
    enum class DrawBlend : std::uint8_t {
        Replace = 0,
        Over = 1,
        Add = 2,
        Fade = 3, ///< Multiplies the pixels below by 1 - alpha, and adds no color.
        DepthOnly = 4, ///< Changes no color. A tilted draw gives its depth.
    };

    struct PipelineKey
    {
        QVector<quint32> rpFormat;
        PipelineKind kind = PipelineKind::Solid;
        DrawBlend blend = DrawBlend::Replace;

        [[nodiscard]] bool operator==(const PipelineKey& other) const noexcept
        {
            return kind == other.kind && blend == other.blend && rpFormat == other.rpFormat;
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
        QRhiTexture* blurMaskTex = nullptr;
        std::uint32_t uboSlot = 0;
        std::uint32_t liveKawaseFirstSlot = 0;
        std::uint32_t liveKawasePassCount = 0;
        std::size_t planDrawIndex = 0;
        std::optional<std::uint32_t> depthUboSlot; ///< Set when the solid pixels of a tilted draw hide what is behind
        bool blendEnabled = false;
        DrawBlend blend = DrawBlend::Over; ///< Only when blendEnabled is true
        bool useColorShader = false;
        bool useYuvShader = false;
        bool isCustomShader = false;
        bool quad3dBackfaceCull = true;
        bool useWhiteFallback = false;
    };

    /// The target of an offscreen pass in this frame.
    struct OffscreenTarget
    {
        PooledRenderTarget* rt = nullptr;
        TargetColors colors;
        OutputId colorOutput; ///< The output that the colors are for
        std::optional<ColorImageDescription> description; ///< Of the pixels. Nothing stands for sRGB.
        bool hasCoverageAlpha = false; ///< See OffscreenPassPlan

        [[nodiscard]] const ColorImageDescription* source() const noexcept
        {
            return description ? &*description : nullptr;
        }
    };
    using OffscreenTargets = std::unordered_map<std::uint32_t, OffscreenTarget>; ///< By the ID in the plan

    /// The pass that a pack draws into, as far as it decides what the pack reads.
    struct PackReader
    {
        TargetColors colors; ///< Of the pictures that the pack gets
        OutputId colorOutput;
        OutputId backdropOutput;
    };

    struct PackPictureKey
    {
        PackSource source = PackSource::Surface;
        std::uint64_t id = 0;
        OutputId colors; ///< The HDR output that the picture is for. Invalid for an sRGB picture.
        bool isStaticCopy = false; ///< The copy of a static backdrop that stays in its cache

        [[nodiscard]] bool operator==(const PackPictureKey&) const noexcept = default;
    };

    /// A picture that a pack reads in place of a texture with another encoding or format. It lives for one frame, but
    /// the copy of a static backdrop for its own output stays in the cache.
    struct PackPicture
    {
        PackPictureKey key;
        OutputId staticCacheOutput; ///< Only for a static backdrop
        QuadDrawItem item;
        PreparedDraw draw;
        QRhiTexture* source = nullptr; ///< Null when the draw has the texture of a window
        QRhiTexture* texture = nullptr;
        QRhiTextureRenderTarget* target = nullptr;
        QRhiRenderPassDescriptor* rpDesc = nullptr;
        bool isReady = false;
    };
    using PackPictures = std::deque<PackPicture>; ///< The draws point at their items, so no picture moves.

    /// Where the pixels of a target are in a layer.
    struct LayerPlace
    {
        QPoint offset; ///< The place of the top-left pixel of the target in the layer
        QSize size; ///< The size of the layer
    };

    /// The draws of the old and the new picture of one view. See QuadDrawItem::crossfadeView.
    struct Crossfade
    {
        std::size_t begin = 0; ///< The first draw of the plan
        std::size_t end = 0;
        float progress = 1.0f;
        /// All draws of the new picture are parts of one texture, so its share can go into their opacity.
        bool newIsOneTexture = true;
        PooledRenderTarget* layer =
            nullptr; ///< Where the two pictures are mixed. Without one, there is nothing to mix.
        bool ownLayer =
            false; ///< The layer holds only this crossfade, and its draws have the coordinates of the layer.
        bool hidesFarther = false; ///< See QuadDrawItem::hidesFarther
        RectI rect; ///< The pixels of the target that belong to this crossfade
        LayerPlace place;
        /// What the renderer draws for a tilted or a wobbling window in place of the draws of the plan: the flat window
        /// in its own layer. The mix gets the tilt or the mesh. Empty for other windows.
        std::vector<QuadDrawItem> flatDraws;
        WobblyMeshPixels mesh; ///< The mesh of the mix
        std::vector<WobblyMeshPixels> drawMeshes; ///< The mesh of each of the flatDraws, when no layer is the mix
        std::vector<PreparedDraw> newDraws;
        std::vector<PreparedDraw> oldDraws;
        QuadDrawItem fadeItem; ///< Gives the new picture its share, when it has more than one texture.
        std::uint32_t fadeUboSlot = 0;
        QuadDrawItem mixItem; ///< Draws the layer.

        /// The size of the target that the draws have the coordinates of.
        [[nodiscard]] QSize drawSize(const QSize& targetSize) const noexcept
        {
            return ownLayer ? place.size : targetSize;
        }

        /// The pixels of this crossfade in the coordinates of its draws.
        [[nodiscard]] RectI drawRect() const noexcept
        {
            return ownLayer ? RectI{0, 0, rect.width, rect.height} : rect;
        }

        /// A draw over all of the new picture gives it its share. The whole share needs none.
        [[nodiscard]] bool fadesNewDraws() const noexcept
        {
            return !newIsOneTexture && progress < 1.0f;
        }

        /// What the opacity of the draws of the new picture is multiplied by.
        [[nodiscard]] float newDrawOpacity() const noexcept
        {
            return newIsOneTexture ? progress : 1.0f;
        }
    };

    struct AcquiredTarget
    {
        HeadlessSwapchain* headlessSwapchain = nullptr;
        HeadlessSwapchain::Slot* headlessSlot = nullptr;
        DmabufSwapchain* dmabufSwapchain = nullptr;
        DmabufSwapchain::Slot* dmabufSlot = nullptr;
        PooledRenderTarget* captureTarget = nullptr;
        QRhiReadbackResult* captureReadback = nullptr;
        bool isSecondaryGpu = false;

        [[nodiscard]] bool isCaptureTarget() const noexcept
        {
            return captureTarget != nullptr;
        }

        [[nodiscard]] QRhiTexture* texture() const noexcept
        {
            if (captureTarget) {
                return captureTarget->texture.get();
            }
            return dmabufSlot ? dmabufSlot->texture.get() : (headlessSlot ? headlessSlot->texture.get() : nullptr);
        }

        [[nodiscard]] QRhiTextureRenderTarget* renderTarget() const noexcept
        {
            if (captureTarget) {
                return captureTarget->renderTarget.get();
            }
            return dmabufSlot ? dmabufSlot->renderTarget.get()
                              : (headlessSlot ? headlessSlot->renderTarget.get() : nullptr);
        }

        [[nodiscard]] QRhiRenderPassDescriptor* renderPassDesc() const noexcept
        {
            if (captureTarget) {
                return captureTarget->renderPassDesc.get();
            }
            return dmabufSlot ? dmabufSlot->renderPassDesc.get()
                              : (headlessSlot ? headlessSlot->renderPassDesc.get() : nullptr);
        }

        [[nodiscard]] std::uint64_t bufferKey() const noexcept
        {
            return dmabufSlot ? dmabufSlot->bufferKey : (headlessSlot ? headlessSlot->bufferKey : 0);
        }

        [[nodiscard]] bool isValid() const noexcept
        {
            return (captureTarget != nullptr && captureTarget->renderTarget != nullptr)
                || (dmabufSwapchain && dmabufSlot) || (headlessSwapchain && headlessSlot);
        }
    };

    [[nodiscard]] bool loadShaders();
    [[nodiscard]] bool ensureUboCapacity(std::size_t requiredDraws);
    [[nodiscard]] bool ensureSurfaceSrb(SurfaceTextureEntry& entry);
    [[nodiscard]] bool ensureDmabufSrb(ClientDmabufPool::ImportedEntry& entry);
    [[nodiscard]] bool ensureDmabufYuvSrb(ClientDmabufPool::ImportedEntry& entry);
    [[nodiscard]] bool ensureExternalSrb(ExternalTextureEntry& entry);
    [[nodiscard]] GammaLutEntry* uploadOutputGammaLut(Compositor& compositor, OutputId outputId, QRhiCommandBuffer* cb);
    [[nodiscard]] bool ensureGammaSrb(GammaLutEntry& entry, const PooledRenderTarget& sceneRt,
                                      bool useLinearSampler = false);
    [[nodiscard]] QRhiGraphicsPipeline* pipelineFor(QRhiRenderPassDescriptor* rpDesc, PipelineKind kind,
                                                    DrawBlend blend);
    [[nodiscard]] QRhiGraphicsPipeline* pipelineFor(QRhiRenderPassDescriptor* rpDesc, PipelineKind kind,
                                                    bool blendEnabled)
    {
        return pipelineFor(rpDesc, kind, blendEnabled ? DrawBlend::Over : DrawBlend::Replace);
    }
    [[nodiscard]] SurfaceTextureEntry* uploadSurfaceShm(Compositor& compositor, SurfaceId surfaceId,
                                                        QRhiCommandBuffer* cb);
    [[nodiscard]] SurfaceTextureEntry* uploadCursorSprite(const Compositor& compositor, std::uint32_t shape,
                                                          double scale, QRhiCommandBuffer* cb);
    [[nodiscard]] bool ensureStaticBlurCacheTargets(StaticBlurCacheEntry& cache, const QSize& size,
                                                    QRhiTexture::Format format);
    void releaseStaticBlurCache(StaticBlurCacheEntry& cache);
    [[nodiscard]] bool ensurePackCopy(StaticBlurCacheEntry::PackCopy& copy, const QSize& size,
                                      QRhiTexture::Format format);
    void releasePackCopy(StaticBlurCacheEntry::PackCopy& copy);
    /// Notes the format and the colors of a raw copy of the buffer of @p surface.
    void describeRawSnapshot(std::uint64_t id, const Compositor& compositor, SurfaceId surface);
    [[nodiscard]] ExternalPicture externalPictureFor(std::uint64_t id, const TargetColors& target);
    /// Gives @p draw the texture of the client buffer of @p item. False when there is none.
    [[nodiscard]] bool bindClientTexture(const Compositor& compositor, const QuadDrawItem& item, PreparedDraw& draw);
    /// Writes the uniforms of a flat draw that converts its pixels to @p target, and picks the shader. @p source says
    /// what the pixels are when @p item does not.
    void pushFlatDraw(QuadDrawItem item, const ColorImageDescription* source, const TargetColors& target,
                      const QSize& targetSize, PreparedDraw& draw, std::uint32_t& nextUboSlot);
    /// Adds the pictures that the packs of one pass need to @p pictures, with their uniforms.
    void planPackPictures(const Compositor& compositor, std::span<const QuadDrawItem> draws,
                          std::span<const CustomShaderDrawData> customDraws, const PackReader& reader,
                          const OffscreenTargets& offscreenTargets, PackPictures& pictures, std::uint32_t& nextUboSlot);
    [[nodiscard]] bool encodeKawaseChain(QRhiCommandBuffer* cb, QRhiTexture* srcTex, QRhiTextureRenderTarget* dstRt,
                                         QRhiRenderPassDescriptor* dstRpDesc, const QSize& fullSize,
                                         std::uint32_t passCount, std::uint32_t firstUboSlot);
    void fillKawaseUboSlots(const QSize& fullSize, std::uint16_t radiusPx, std::uint32_t passCount,
                            std::uint32_t& nextUboSlot);
    void fillBlurCompositeParams(const QuadDrawItem& item, std::int32_t rtWidth, std::int32_t rtHeight, bool hasMaskTex,
                                 QuadParamsStd140& outParams) const noexcept;
    void fillWobblyParams(const QuadDrawItem& item, const WobblyMeshPixels& mesh, std::int32_t rtWidth,
                          std::int32_t rtHeight, WobblyParamsStd140& outParams) const noexcept;
    /// The draw of @p params again, for DrawBlend::DepthOnly.
    [[nodiscard]] std::uint32_t pushDepthUbo(Quad3DParamsStd140 params, std::uint32_t& nextUboSlot);
    void fillQuad3DParams(const QuadDrawItem& item, const Quad3DData& data, std::int32_t rtWidth, std::int32_t rtHeight,
                          Quad3DParamsStd140& outParams) const noexcept;
    /// Tells the shader of a tilted draw how to get from the pixels of @p source to @p target.
    void setQuad3DColors(const ColorImageDescription* source, const TargetColors& target,
                         Quad3DParamsStd140& params) const noexcept;
    static std::uint64_t handleCaptureViewSnapshot(void* userData, ViewId viewId);
    static void handleReleaseSnapshot(void* userData, std::uint64_t textureId);
    static bool handlePackDrawsMorph(void* userData, ViewId viewId, LayoutCrossfadeKind kind);
    static bool handlePackDrawsTabSwitch(void* userData, ViewId viewId);
    static bool handleCaptureViewComposite(void* userData, ViewId viewId, SnapshotCaptureFlags flags,
                                           SnapshotCaptureResult* outResult);
    [[nodiscard]] bool captureViewCompositeToTexture(Compositor& compositor, ViewId viewId, SnapshotCaptureFlags flags,
                                                     SnapshotCaptureResult& outResult);
    /// See SnapshotCaptureFlags::AsShown.
    [[nodiscard]] bool captureShownViewToTexture(Compositor& compositor, ViewId viewId, SnapshotCaptureFlags flags,
                                                 SnapshotCaptureResult& outResult);
    /// A new texture with the pixels of @p part of @p source. What is outside the source is transparent.
    [[nodiscard]] std::unique_ptr<QRhiTexture> copyPart(QRhiTexture& source, const RectI& part);
    static bool handleCaptureOutputRgba(void* userData, OutputId outputId, bool paintCursors, std::uint8_t* dstRgba,
                                        std::int32_t width, std::int32_t height, std::int32_t dstStride);
    static bool handleCaptureViewRgba(void* userData, ViewId viewId, std::uint8_t* dstRgba, std::int32_t width,
                                      std::int32_t height, std::int32_t dstStride);
    static bool handleCaptureCursorRgba(void* userData, std::uint8_t* dstRgba, std::int32_t width, std::int32_t height,
                                        std::int32_t dstStride);
    static CaptureDmabufResult handleCaptureOutputDmabuf(void* userData, OutputId outputId, bool paintCursors,
                                                         BufferId dstBuffer, const ClientDmabufDesc& dstDesc,
                                                         const ImageCaptureDmabufRedaction& redaction);
    static CaptureDmabufResult handleCaptureViewDmabuf(void* userData, ViewId viewId, BufferId dstBuffer,
                                                       const ClientDmabufDesc& dstDesc,
                                                       const ImageCaptureDmabufRedaction& redaction);
    static CaptureDmabufResult handleCaptureCursorDmabuf(void* userData, BufferId dstBuffer,
                                                         const ClientDmabufDesc& dstDesc);
    [[nodiscard]] CaptureDmabufResult blitTextureToCaptureDmabuf(
        QRhiTexture* srcTex, bool swizzleSrcRb, BufferId dstBuffer, const ClientDmabufDesc& dstDesc,
        const ImageCaptureDmabufRedaction& redaction, QuadFormatFlags extraFormatFlags = QuadFormatFlags::None,
        std::int32_t bufferTransform = 0, const QColor* solidClearOverride = nullptr, bool srcIsFramebuffer = true);
    [[nodiscard]] PooledRenderTarget* renderOutputOffscreenToTarget(Compositor& compositor, OutputId outputId,
                                                                    bool paintCursors, std::int32_t width,
                                                                    std::int32_t height,
                                                                    QRhiReadbackResult* optionalReadback);
    [[nodiscard]] PooledRenderTarget* renderViewOffscreenToTarget(Compositor& compositor, ViewId viewId,
                                                                  std::int32_t width, std::int32_t height,
                                                                  QRhiReadbackResult* optionalReadback);
    /// Read @p texture (RGBA8, BGRA8 or RGB10A2) back into RGBA8888 at @p dstRgba, top row first. @p swizzle10Rb
    /// swaps red and blue of an RGB10A2 texture that holds an XRGB2101010 or ARGB2101010 buffer.
    [[nodiscard]] bool readbackTextureToRgba(QRhiTexture* texture, std::uint8_t* dstRgba, std::int32_t width,
                                             std::int32_t height, std::int32_t dstStride, bool swizzle10Rb = false);
    [[nodiscard]] bool tryReadbackSwapchainToRgba(Compositor& compositor, OutputId outputId, std::uint8_t* dstRgba,
                                                  std::int32_t width, std::int32_t height, std::int32_t dstStride);
    [[nodiscard]] bool renderOutputOffscreenCapture(Compositor& compositor, OutputId outputId, bool paintCursors,
                                                    std::uint8_t* dstRgba, std::int32_t width, std::int32_t height,
                                                    std::int32_t dstStride);
    [[nodiscard]] bool renderViewOffscreenCapture(Compositor& compositor, ViewId viewId, std::uint8_t* dstRgba,
                                                  std::int32_t width, std::int32_t height, std::int32_t dstStride);
    [[nodiscard]] bool renderDmabufTextureToRgba(ClientDmabufPool::ImportedEntry& entry, QuadFormatFlags formatFlags,
                                                 std::int32_t bufferTransform, std::uint8_t* dstRgba,
                                                 std::int32_t width, std::int32_t height, std::int32_t dstStride,
                                                 const ColorImageDescription* colorDesc = nullptr,
                                                 RenderIntent renderIntent = RenderIntent::Perceptual,
                                                 const ColorRepresentationState* colorRep = nullptr);
    static bool handleImportDmabuf(void* userData, BufferId bufferId, const ClientDmabufDesc& desc);
    static void handleDestroyDmabuf(void* userData, BufferId bufferId);
    static bool handleQueueDmabufRelease(void* userData, BufferId bufferId, SyncTimelineId releaseTimeline,
                                         std::uint64_t releasePoint, bool releaseOwnership);
    void fillQuadParams(const QuadDrawItem& item, std::int32_t rtWidth, std::int32_t rtHeight,
                        QuadParamsStd140& outParams) const noexcept;
    void fillColorParams(const QuadDrawItem& item, const TargetColors& target, std::int32_t rtWidth,
                         std::int32_t rtHeight, bool isYuv, ColorParamsStd140& outParams, std::int32_t bufferWidth = 0,
                         std::int32_t bufferHeight = 0) const noexcept;
    void fillHdrEncodeParams(const OutputFramePlan& outPlan, bool encodeToSrgbCapture, bool swizzleRb,
                             ColorParamsStd140& outParams) const noexcept;
    /// With @p place, the pass is on a layer that holds a part of the target. The draw and the scissor keep the
    /// coordinates of the target.
    void emitDraw(QRhiCommandBuffer* cb, QRhiRenderPassDescriptor* rpDesc, std::int32_t rtWidth, std::int32_t rtHeight,
                  const PreparedDraw& draw, QRhiShaderResourceBindings* overrideSrb, const RectI& scissorTopLeft,
                  const LayerPlace* place = nullptr);
    /// The bindings of a wobbly draw. They live until the end of the frame.
    [[nodiscard]] QRhiShaderResourceBindings* makeWobblySrb(const PreparedDraw& draw);
    /// The crossfades in @p draws, each with its layer and the part of @p clip that it changes. A layer has the size of
    /// the target, and it holds as many crossfades as it has room for. A tilted or wobbling window has a layer of its
    /// own, which @p output keeps for the next frame. @p sharedKey keeps the first shared layer, for a target whose
    /// size changes in each frame.
    [[nodiscard]] std::vector<Crossfade> planCrossfades(const Compositor& compositor,
                                                        std::span<const QuadDrawItem> draws,
                                                        std::span<const WobblyMeshPixels> meshes,
                                                        const QSize& targetSize, const RectI& clip, OutputId output,
                                                        const TargetColors& target, OffscreenCacheKey sharedKey = {});
    /// Moves the draws of each crossfade that has a layer out of @p draws. One draw of the layer takes their place.
    void takeCrossfadeDraws(std::vector<Crossfade>& crossfades, std::vector<PreparedDraw>& draws,
                            std::span<const Quad3DData> tilts, const QSize& targetSize, const TargetColors& target,
                            std::uint32_t& nextUboSlot);
    /// Mixes the pictures in the layers. Call it between two render passes.
    void encodeCrossfades(QRhiCommandBuffer* cb, const std::vector<Crossfade>& crossfades, const QSize& targetSize);
    [[nodiscard]] std::uint32_t submitFramePlan(Compositor& compositor, const FramePlan& plan,
                                                const std::vector<AcquiredTarget>& preAcquiredTargets,
                                                std::uint64_t presentTimeNs,
                                                std::vector<std::size_t>* presentedPassIndices = nullptr,
                                                bool* outSubmitted = nullptr);

    GpuDevice* m_device = nullptr;
    RenderTargetPool m_rtPool;
    ClientDmabufPool m_dmabufPool;
    SecondaryGpuBlitter m_secondaryGpuBlitter;
    std::unordered_map<OutputId, std::unique_ptr<HeadlessSwapchain>> m_swapchains;
    std::unordered_map<OutputId, std::unique_ptr<DmabufSwapchain>> m_dmabufSwapchains;
    std::unordered_set<OutputId> m_secondaryGpuOutputs;
    std::unordered_map<OutputId, QSize> m_dmabufFailedSizes;
    std::unordered_set<OutputId> m_lastPresentedWasDirectScanout;
    std::unordered_set<OutputId> m_lastPresentedUsedOverlay;

    /// A copy of a rendered frame. The swapchain buffer itself can belong to a host compositor or a display
    /// controller until a newer frame replaces it, so a read-back reads this copy instead.
    struct StagedFrame
    {
        std::unique_ptr<QRhiTexture> texture;
        bool swizzle10Rb = false; ///< The texture holds an XRGB2101010 or ARGB2101010 buffer
    };
    struct OutputRecording
    {
        std::unique_ptr<OutputRecorder> recorder;
        std::string output;
        std::uint32_t refreshMilliHz = 0; ///< 0 while the output does not know its refresh rate
        bool hdrEnabled = false;
        StagedFrame staging; ///< The last rendered frame
        bool staged = false; ///< The frame of this renderFrame() went into staging
        bool stageFailed = false; ///< A frame could not go into staging, so the stream would miss it
        bool pending = false; ///< A presented frame waits for its read-back
        std::uint64_t pendingPresentNs = 0;
    };
    /// Record a copy of @p source into @p staging. False when the texture cannot be made.
    [[nodiscard]] bool stageFrame(QRhiCommandBuffer* cb, QRhiTexture* source, bool swizzle10Rb, StagedFrame& staging);
    void releaseStagedFrame(StagedFrame& staging);
    /// Read @p texture back into an RGBA8888 premultiplied image, top row first.
    [[nodiscard]] bool readBackTexture(QRhiTexture* texture, bool swizzle10Rb, QImage& outImage);
    /// Read back the frames that the last renderFrame() presented on recorded outputs, and end the recordings
    /// whose stream failed or whose output changed its mode.
    void readBackPendingRecordings(Compositor& compositor);
    /// Read back the pending frame of one recording from its staging texture. False when a pending frame could not
    /// be read.
    [[nodiscard]] bool readBackPendingRecording(OutputRecording& rec);
    /// End the recording of @p outputId at @p endNs. @p reason becomes the error when the stream had none.
    void endRecording(OutputId outputId, std::uint64_t endNs, const QString& reason);
    /// True while the frames of @p outputId are copied, for a recording or for one capture. Such a frame is composited
    /// in full.
    [[nodiscard]] bool stagesFrames(OutputId outputId) const noexcept
    {
        return m_recordings.contains(outputId) || (m_frameCapture && m_frameCapture->output == outputId);
    }
    /// True while the host of a windowed session holds the last frame of @p outputId. The host gives it back only when
    /// it has the next frame, so a read-back that waits for it stops the session.
    [[nodiscard]] bool hostHoldsLastFrame(const Compositor& compositor, OutputId outputId) const;
    /// Present a frame on @p outputId now and read a copy of it back.
    [[nodiscard]] bool captureNextFrame(Compositor& compositor, OutputId outputId, QImage& outImage);
    /// Read back the swapchain buffer that @p outputId presented last (test.capture). False for overlay frames.
    /// @p waitForHost is false when no newer frame comes, because the host keeps the last one until then.
    [[nodiscard]] bool readbackLastPresented(Compositor& compositor, OutputId outputId, QImage& outImage,
                                             bool waitForHost = true);
    std::unordered_map<OutputId, OutputRecording> m_recordings;
    struct FrameCapture
    {
        OutputId output;
        StagedFrame staging;
        bool staged = false;
    };
    std::optional<FrameCapture> m_frameCapture; ///< Set only during captureNextFrame()
    /// Recordings that ended before test.recordStop asked for them.
    std::vector<StoppedRecording> m_endedRecordings;
    std::unordered_set<OutputId> m_lastPresentedHadPointerTrail;
    std::unordered_map<OutputId, RectI> m_lastOverlayRectPx;
    std::unordered_map<SurfaceId, SurfaceTextureEntry> m_surfaceTextures;
    std::unordered_map<std::uint64_t, SurfaceTextureEntry> m_cursorSpriteTextures;
    std::unordered_map<OutputId, GammaLutEntry> m_outputGammaLuts;
    std::unordered_map<OutputId, StaticBlurCacheEntry> m_staticBlurCaches;
    std::unordered_map<std::uint64_t, ExternalTextureEntry> m_externalTextures;
    std::unordered_map<std::uint64_t, std::uint64_t> m_externalTextureCopySerial;
    std::vector<std::uint64_t> m_frameCopiedExternalIds;
    std::unordered_map<std::uint64_t, std::unique_ptr<QRhiTexture>> m_ownedSnapshots;
    /// By the ID of the sRGB snapshot. HDR outputs with other colors have a picture each.
    std::unordered_map<std::uint64_t, std::vector<WidePicture>> m_widePictures;
    std::vector<PendingSnapshotCopy> m_pendingSnapshotCopies;
    Compositor* m_attachedCompositor = nullptr;
    std::uint64_t m_nextExternalTextureId = 1;
    PreFrameCallback m_preFrameCb = nullptr;
    void* m_preFrameUserData = nullptr;
    BeforeDeviceResetCallback m_beforeDeviceResetCb = nullptr;
    AfterDeviceResetCallback m_afterDeviceResetCb = nullptr;
    void* m_deviceResetUserData = nullptr;
    PlanAugmentCallback m_planAugmentCb = nullptr;
    void* m_planAugmentUserData = nullptr;
    PackDrawsViewCallback m_packDrawsViewCb = nullptr;
    PackDrawsMorphCallback m_packDrawsMorphCb = nullptr;
    PackDrawsTabSwitchCallback m_packDrawsTabSwitchCb = nullptr;
    void* m_packDrawsViewUserData = nullptr;
    FramePlanAugmentCallback m_surfaceAugmentCb = nullptr;
    void* m_surfaceAugmentUserData = nullptr;
    SurfaceCompositeCaptureCallback m_surfaceCaptureCb = nullptr;
    void* m_surfaceCaptureUserData = nullptr;
    PreFrameCallback m_surfacePreFrameCb = nullptr;
    void* m_surfacePreFrameUserData = nullptr;
    BeforeDeviceResetCallback m_surfaceBeforeDeviceResetCb = nullptr;
    AfterDeviceResetCallback m_surfaceAfterDeviceResetCb = nullptr;
    void* m_surfaceDeviceResetUserData = nullptr;
    PreFrameCallback m_pointerPreFrameCb = nullptr;
    void* m_pointerPreFrameUserData = nullptr;
    PlanAugmentCallback m_pointerAugmentCb = nullptr;
    void* m_pointerAugmentUserData = nullptr;
    BeforeDeviceResetCallback m_pointerBeforeDeviceResetCb = nullptr;
    AfterDeviceResetCallback m_pointerAfterDeviceResetCb = nullptr;
    void* m_pointerDeviceResetUserData = nullptr;
    struct RegisteredPassStage
    {
        std::uint64_t id = 0;
        PassStageKind kind = PassStageKind::Custom;
        FramePlanAugmentCallback callback = nullptr;
        void* userData = nullptr;
    };
    std::vector<RegisteredPassStage> m_passStages;
    struct MeshReport
    {
        ViewId view;
        std::optional<bool> drawnByShader; ///< Empty if the plan does not have the main surface
    };
    std::vector<MeshReport> m_meshReports; ///< From the last run of the pass stages. See applyMeshReports().
    std::uint64_t m_nextPassStageId = 1;
    void runRegisteredPassStages(const Compositor& compositor, FramePlan& framePlan, OutputFramePlan& outputPlan);
    /// Reports for each mesh if a shader took over the main surface of its window. @p before and @p after have the
    /// windows with that surface on the mesh before and after the pass stages.
    void reportMeshes(const Compositor& compositor, std::span<const ViewId> before, std::span<const ViewId> after);
    /// Gives the reports to the compositor. True when the output then needs a new plan.
    bool applyMeshReports(Compositor& compositor, OutputId output);
    /// True while the output shows a workspace switch, an overview, the desktop peek or a strip that scrolls.
    [[nodiscard]] static bool isDesktopMoving(const Compositor& compositor, OutputId output) noexcept;
    static void buildMovingDesktopPlan(const Compositor& compositor, OutputId output, FrameArena& arena,
                                       FramePlan& framePlan);
    /// Runs the pass stages for the last output of @p framePlan, which buildMovingDesktopPlan() made with the offscreen
    /// passes from @p firstOffscreen on.
    void runMovingDesktopStages(const Compositor& compositor, FrameArena& arena, FramePlan& framePlan,
                                std::size_t firstOffscreen, bool paintCursors);
    /// Adds the plan of an output whose desktop moves to @p framePlan, with the pass stages. False when the output
    /// shows nothing.
    bool planMovingDesktop(Compositor& compositor, OutputId output, FramePlan& framePlan);
    /// Runs the pass stages for the windows in the offscreen pass @p passIndex, the picture of a desktop: their
    /// decoration and their animation packs.
    void runDesktopPictureStages(const Compositor& compositor, FrameArena& arena, FramePlan& framePlan,
                                 std::size_t passIndex, OutputFramePlan& outputPlan);
    void decorateWindows(const Compositor& compositor, FramePlan& framePlan, OutputFramePlan& outputPlan);
    /// Plans the blurred backdrop of the output again when @p outputPlan needs it and the cache does not fit.
    void requestStaticBlurCache(const Compositor& compositor, FrameArena& arena, OutputFramePlan& outputPlan);
    /// Builds the plan of one output for the buffer @p bufferKey, with the pass stages.
    void planOutput(Compositor& compositor, OutputId output, FramePlan& framePlan, OutputFramePlan& outputPlan,
                    std::uint64_t bufferKey);
    CustomShaderRenderer m_customShaders;
    GpuTraceContext m_gpuTrace;
    bool m_pendingDeviceLost = false;
    std::vector<BufferId> m_frameDmabufScratch;
    std::vector<AcquiredTarget> m_acquiredTargetsScratch;
    std::vector<std::size_t> m_presentedPassIndicesScratch;
    /// The serial of the last scene frame of each output. A capture moves m_frameSerial too, so this
    /// is what tells the idle trim which pooled targets the scene still uses.
    std::vector<RenderTargetPool::OutputSceneFrame> m_lastSceneFrames;

    QShader m_quadVert;
    QShader m_quadFrag;
    QShader m_solidVert;
    QShader m_solidFrag;
    QShader m_gammaFrag;
    QShader m_boxShadowFrag;
    QShader m_kawaseDownFrag;
    QShader m_kawaseUpFrag;
    QShader m_blurCompositeFrag;
    QShader m_wobblyVert;
    QShader m_wobblyFrag;
    QShader m_colorQuadFrag;
    QShader m_hdrEncodeFrag;
    QShader m_yuvQuadFrag;
    QShader m_accessibilityZoomFrag;
    QShader m_quad3dVert;
    QShader m_quad3dFrag;

    std::unique_ptr<QRhiBuffer> m_quadVbo;
    std::unique_ptr<QRhiBuffer> m_wobblyVbo;
    std::uint32_t m_wobblyVertexCount = 0;
    std::unique_ptr<QRhiTexture> m_whiteFallbackTex;
    std::unique_ptr<QRhiSampler> m_sampler;
    std::unique_ptr<QRhiSampler> m_nearestSampler;
    std::unique_ptr<QRhiShaderResourceBindings> m_solidLayoutSrb;
    std::unique_ptr<QRhiShaderResourceBindings> m_texturedLayoutSrb;
    std::unique_ptr<QRhiShaderResourceBindings> m_gammaLayoutSrb;
    std::unique_ptr<QRhiShaderResourceBindings> m_blurCompositeLayoutSrb;
    std::unique_ptr<QRhiShaderResourceBindings> m_wobblyLayoutSrb;
    std::unique_ptr<QRhiShaderResourceBindings> m_yuvLayoutSrb;

    std::unique_ptr<QRhiBuffer> m_ubo;
    std::unique_ptr<QRhiShaderResourceBindings> m_solidSrb;
    std::unique_ptr<QRhiShaderResourceBindings> m_whiteFallbackSrb;
    std::uint32_t m_uboStride = 256;
    std::size_t m_uboCapacityDraws = 0;
    std::uint64_t m_uboGeneration = 0;
    std::vector<std::byte> m_uboStaging;

    std::vector<PipelineEntry> m_pipelines;
    std::unique_ptr<QRhiRenderPassDescriptor> m_compositeCompatRpDesc;
    std::unique_ptr<QRhiRenderPassDescriptor> m_wideCompatRpDesc;
    std::vector<std::unique_ptr<QRhiShaderResourceBindings>> m_transientOffscreenSrbs;

    RendererStats m_stats{};
    std::uint64_t m_frameSerial = 0;
    bool m_staticUploaded = false;
    bool m_initialized = false;
};

} // namespace Phosphor
