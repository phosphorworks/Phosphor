// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/FramePlan.h>
#include <gpu/AsyncShaderBaker.h>
#include <gpu/GpuDevice.h>
#include <gpu/UserTextureCache.h>

#include <PhosphorAnimation/AnimationUniformExtension.h>
#include <PhosphorPointer/PointerShaderUniforms.h>
#include <PhosphorPointer/PointerUniformExtension.h>
#include <PhosphorRendering/ShaderPass.h>
#include <PhosphorShaders/BaseUniforms.h>
#include <PhosphorSurface/SurfaceShaderUniforms.h>
#include <PhosphorSurface/SurfaceUniformProfile.h>

#include <QImage>
#include <QVector>

// QRhi: Qt ships the rhi/ headers only in its private include directory, and no public API covers them.
#include <rhi/qrhi.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <unordered_map>
#include <vector>

namespace Phosphor {

/// What the target of a pack is, and what its output can show.
struct PackOutputColor
{
    bool isLinear = false; ///< The linear scene of an HDR output. Otherwise the target holds sRGB values.
    bool isWide = false; ///< The target holds highlights above SDR white.
    float peak = 1.0f; ///< The brightest white relative to SDR white.
    /// From linear light with sRGB primaries to the primaries of a linear target, as a std140 mat3.
    std::array<float, 12> matrix{1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f};
};

/// Lookup callback provided by Renderer so CustomShaderRenderer can bind live client or external GPU textures.
struct CustomTextureLookup
{
    void* userData = nullptr;
    /// Resolve a Wayland SurfaceId or BufferId into a live QRhiTexture* and optional QRhiSampler*.
    bool (*resolveSurface)(void* userData, SurfaceId surfaceId, BufferId bufferId, QRhiTexture** outTex,
                           QRhiSampler** outSampler) = nullptr;
    bool (*resolveExternal)(void* userData, std::uint64_t externalId, QRhiTexture** outTex,
                            QRhiSampler** outSampler) = nullptr;
    bool (*resolveOffscreen)(void* userData, std::uint32_t targetId, QRhiTexture** outTex,
                             QRhiSampler** outSampler) = nullptr;
    bool (*resolveStaticBackdrop)(void* userData, QRhiTexture** outTex, QRhiSampler** outSampler) = nullptr;
    /// Resolve the output's shared Dual-Kawase blurred backdrop texture for Tier 1 lifted glass packs.
    bool (*resolveSharedBlurredBackdrop)(void* userData, QRhiTexture** outTex, QRhiSampler** outSampler) = nullptr;
    /// Resolve a compositor-managed XCursor or fallback cursor sprite texture for PointerTrailPass.
    bool (*resolveCursorSprite)(void* userData, std::uint32_t shape, double scale, QRhiTexture** outTex,
                                QRhiSampler** outSampler) = nullptr;
};

/// Pipeline cache key for single-pass custom shaders.
struct CustomPipelineKey
{
    std::uint64_t programId = 0;
    std::uint64_t programGeneration = 0;
    QVector<quint32> rpFormat;
    CustomShaderBlendMode blendMode = CustomShaderBlendMode::PremultipliedAlpha;
    std::uint16_t gridSubdivisions = 1;

    [[nodiscard]] bool operator==(const CustomPipelineKey&) const noexcept = default;
};

struct CustomPipelineKeyHash
{
    [[nodiscard]] std::size_t operator()(const CustomPipelineKey& k) const noexcept;
};

/**
 * @brief QRhi custom shader pipeline manager for animation, surface, fullscreen, and pointer passes.
 *
 * Reads prebaked QShaders from AsyncShaderBaker with zero main-thread QShaderBaker calls.
 * Caches single-pass pipelines by (programId, programGeneration, rpFormat, blendMode, gridSubdivisions).
 * Caches NxN tessellated meshes, uploads uAudioSpectrum and LRU user textures, delegates multipass
 * packs to pooled ShaderPass instances, and recovers across GPU device loss.
 */
class CustomShaderRenderer
{
public:
    /// Prepared per-draw execution record for one output pass (stored in pre-reserved member vector).
    struct PreparedCustomDraw
    {
        std::size_t drawIndex = 0; ///< Index into OutputFramePlan::draws
        std::uint64_t programId = 0;
        std::uint64_t programGeneration = 0;
        std::uint64_t instanceKey = 0;
        std::uint16_t gridSubdivisions = 1;
        CustomShaderBlendMode blendMode = CustomShaderBlendMode::PremultipliedAlpha;
        RectI dstPixels;
        std::uint32_t uboSlot = 0;
        std::size_t srbSlot = 0;
        QRhiGraphicsPipeline* pipeline = nullptr;
        bool isMultipass = false;
        bool ready = false;
    };

    CustomShaderRenderer();
    ~CustomShaderRenderer();

    CustomShaderRenderer(const CustomShaderRenderer&) = delete;
    CustomShaderRenderer& operator=(const CustomShaderRenderer&) = delete;
    CustomShaderRenderer(CustomShaderRenderer&&) = delete;
    CustomShaderRenderer& operator=(CustomShaderRenderer&&) = delete;

    /// Initialize GPU resources on @p device.
    bool init(GpuDevice* device);

    /// Release all GPU resources while preserving CPU-side baked shaders, user texture keys, and audio data.
    void onBeforeDeviceReset();

    /// Re-initialize GPU resources after GpuDevice::recreate().
    bool onAfterDeviceReset(GpuDevice* device);

    /// Full teardown (stops worker baker and frees all CPU and GPU state).
    void shutdown();

    /// Update the shared audio spectrum bars bound at binding 10 (uAudioSpectrum).
    void setAudioSpectrum(std::span<const float> spectrum);

    /// Prepare per-frame multi-output UBO/SRB cursors, pin cached user textures, and retire idle passes.
    /// Call once per Renderer frame before QRhi::beginOffscreenFrame().
    bool beginFrame(const FramePlan& plan, std::uint64_t frameSerial);

    /// Clear any cached SRB or multipass bindings referencing @p texture before @p texture is destroyed.
    void invalidateExternalTexture(QRhiTexture* texture);

    /// Prepare all custom shader draws in @p plan outside an active render pass.
    /// Uploads dirty grids, user textures, audio spectrum, dynamic UBOs, and runs multipass buffer passes.
    /// Returns true if any custom draw is ready to render in this pass.
    bool prepareFrameDraws(const OutputFramePlan& plan, QRhiCommandBuffer* cb, QRhiRenderTarget* rt,
                           QRhiRenderPassDescriptor* rpDesc, const PackOutputColor& outputColor,
                           const CustomTextureLookup& texLookup, std::uint64_t frameSerial);

    /// Prepare all custom shader draws in an offscreen pass @p plan outside an active render pass.
    bool prepareOffscreenDraws(const OffscreenPassPlan& plan, QRhiCommandBuffer* cb, QRhiRenderTarget* rt,
                               QRhiRenderPassDescriptor* rpDesc, const PackOutputColor& outputColor,
                               const CustomTextureLookup& texLookup, std::uint64_t frameSerial);

    /// Emit one prepared custom shader draw (corresponding to @p drawIndex in @p plan.draws) inside an active pass.
    bool emitCustomDraw(std::size_t drawIndex, QRhiCommandBuffer* cb, QRhiRenderTarget* rt,
                        QRhiRenderPassDescriptor* rpDesc, std::int32_t targetPixelW, std::int32_t targetPixelH,
                        const RectI& scissorPx);

    /// Retire a cached multipass ShaderPass instance safely once the GPU finishes referencing it.
    void releaseInstance(std::uint64_t instanceKey);

    [[nodiscard]] AsyncShaderBaker& baker() noexcept
    {
        return m_baker;
    }
    [[nodiscard]] const AsyncShaderBaker& baker() const noexcept
    {
        return m_baker;
    }
    [[nodiscard]] UserTextureCache& userTextures() noexcept
    {
        return m_userTextures;
    }
    [[nodiscard]] const UserTextureCache& userTextures() const noexcept
    {
        return m_userTextures;
    }

    [[nodiscard]] std::size_t cachedPipelineCount() const noexcept
    {
        return m_pipelines.size();
    }
    [[nodiscard]] std::size_t cachedGridMeshCount() const noexcept
    {
        return m_gridMeshes.size();
    }
    [[nodiscard]] std::size_t multipassInstanceCount() const noexcept
    {
        return m_multipassSlots.size();
    }
    [[nodiscard]] std::uint64_t pipelineCacheHits() const noexcept
    {
        return m_pipelineCacheHits;
    }
    [[nodiscard]] std::uint64_t pipelineCacheMisses() const noexcept
    {
        return m_pipelineCacheMisses;
    }

    /// How many multipass shader instances hold buffers now (for diagnostics and tests).
    [[nodiscard]] std::size_t multipassSlotCount() const noexcept
    {
        return m_multipassSlots.size();
    }

private:
    struct GridMesh
    {
        std::unique_ptr<QRhiBuffer> vbo;
        std::unique_ptr<QRhiBuffer> ibo;
        std::uint32_t indexCount = 0;
        bool uploaded = false;
    };

    struct SrbSlot
    {
        std::unique_ptr<QRhiShaderResourceBindings> srb;
        QRhiBuffer* ubo = nullptr;
        QRhiTexture* audioTex = nullptr;
        std::array<QRhiTexture*, 4> userTex{nullptr, nullptr, nullptr, nullptr};
        std::array<QRhiSampler*, 4> userSamplers{nullptr, nullptr, nullptr, nullptr};
        QRhiTexture* backdropTex = nullptr;
        QRhiSampler* backdropSampler = nullptr;
        QRhiTexture* sharedBlurTex = nullptr;
        QRhiSampler* sharedBlurSampler = nullptr;
    };

    struct MultipassSlot
    {
        std::unique_ptr<PhosphorRendering::ShaderPass> pass;
        std::shared_ptr<PhosphorAnimation::AnimationUniformExtension> extension;
        std::shared_ptr<PhosphorPointerShaders::PointerUniformExtension> pointerExtension;
        CustomShaderUniformProfile uniformProfile = CustomShaderUniformProfile::Animation;
        std::array<QRhiTexture*, 4> boundUserTex{nullptr, nullptr, nullptr, nullptr};
        QRhiTexture* boundBackdropTex = nullptr;
        std::uint64_t programId = 0;
        std::uint64_t programGeneration = 0;
        std::uint64_t lastUsedFrame = 0;
    };

    struct RetiredMultipass
    {
        std::unique_ptr<PhosphorRendering::ShaderPass> pass;
        std::uint64_t retireFrameSerial = 0;
    };

    static constexpr std::size_t kCombinedUboBytes = sizeof(PhosphorShaders::BaseUniforms)
        + static_cast<std::size_t>(PhosphorAnimation::AnimationUniformExtension::kExtensionBytes); // 1392
    static_assert(sizeof(PhosphorShaders::BaseUniforms) + sizeof(PhosphorPointerShaders::PointerUniformsTail)
                  <= kCombinedUboBytes);
    static constexpr std::uint64_t kMultipassIdleRetireFrames = 120u;

    bool ensureBaseGpuResources();
    bool ensureUboCapacity(std::size_t drawCount, std::uint64_t frameSerial);
    GridMesh* ensureGridMesh(std::uint16_t subdivisions, QRhiResourceUpdateBatch* batch, bool& outUploadedNow);
    QRhiGraphicsPipeline* ensurePipeline(const CustomPipelineKey& key, QRhiRenderPassDescriptor* rpDesc,
                                         const BakedShaderProgram& prog, std::uint64_t frameSerial);
    bool ensureSinglePassSrb(std::size_t slotIndex, QRhiTexture* const userTex[4], QRhiSampler* const userSamplers[4],
                             QRhiTexture* backdropTex, QRhiSampler* backdropSampler, QRhiTexture* sharedBlurTex,
                             QRhiSampler* sharedBlurSampler, std::uint64_t frameSerial);
    bool uploadAudioSpectrumIfDirty(QRhi* rhi, QRhiResourceUpdateBatch* batch, std::uint64_t frameSerial);
    void drainRetiredMultipass(std::uint64_t completedGpuSerial);
    void fillSinglePassUbo(const CustomShaderDrawData& data, std::span<const PointerTrailDrawData> pointerTrails,
                           float itemOpacity, const PackOutputColor& outputColor, bool backdropBound,
                           bool userTex0Bound, const std::array<float, 4>& dateVec,
                           const std::array<QSize, 4>& texSizes, int audioBars, char* dstBytes) const;
    bool prepareDrawList(std::span<const QuadDrawItem> draws, std::span<const CustomShaderDrawData> customDraws,
                         std::span<const PointerTrailDrawData> pointerTrails, std::uint32_t outputKeyRaw,
                         double planScale, const PackOutputColor& outputColor, QRhiCommandBuffer* cb,
                         QRhiRenderTarget* rt, QRhiRenderPassDescriptor* rpDesc, const CustomTextureLookup& texLookup,
                         std::uint64_t frameSerial);
    void resolveSlotTextures(const QuadDrawItem& item, const CustomShaderDrawData& data,
                             const CustomTextureLookup& texLookup, double planScale, std::uint64_t frameSerial,
                             QRhiTexture* outUserTex[4], QRhiSampler* outUserSamplers[4],
                             std::array<QSize, 4>& outTexSizes, QRhiTexture*& outBackdropTex,
                             QRhiSampler*& outBackdropSampler, QRhiTexture*& outSharedBlurTex,
                             QRhiSampler*& outSharedBlurSampler);

    GpuDevice* m_device = nullptr;
    AsyncShaderBaker m_baker;
    UserTextureCache m_userTextures;

    std::unique_ptr<QRhiTexture> m_dummyTexture;
    std::unique_ptr<QRhiSampler> m_dummySampler;
    bool m_dummyUploaded = false;

    std::unique_ptr<QRhiTexture> m_audioTexture;
    std::unique_ptr<QRhiSampler> m_audioSampler;
    QVector<float> m_audioSpectrum;
    QImage m_audioUploadImage;
    bool m_audioDirty = true;

    std::unique_ptr<QRhiBuffer> m_ubo;
    std::vector<char> m_uboStaging;
    std::uint32_t m_uboStride = 0;
    std::size_t m_uboCapacityDraws = 0;

    std::unique_ptr<QRhiShaderResourceBindings> m_singlePassLayoutSrb;
    std::vector<SrbSlot> m_srbPool;

    std::unordered_map<std::uint16_t, GridMesh> m_gridMeshes;
    std::unordered_map<CustomPipelineKey, std::unique_ptr<QRhiGraphicsPipeline>, CustomPipelineKeyHash> m_pipelines;
    std::unordered_map<std::uint64_t, MultipassSlot> m_multipassSlots;
    std::vector<RetiredMultipass> m_retiredMultipass;

    // Monotonic per-frame cursors across all outputs encoded in one command buffer.
    std::uint32_t m_frameUboCursor = 0;
    std::size_t m_frameSrbCursor = 0;
    std::uint64_t m_lastFrameSerial = 0;
    std::unordered_map<std::uint64_t, std::uint32_t> m_frameMultipassKeyCounts;

    // Pre-reserved per-output working arrays (zero steady-state heap allocations).
    std::vector<PreparedCustomDraw> m_preparedDraws;
    std::vector<std::int32_t> m_drawIndexToPrepared;

    std::uint64_t m_pipelineCacheHits = 0;
    std::uint64_t m_pipelineCacheMisses = 0;
};

} // namespace Phosphor
