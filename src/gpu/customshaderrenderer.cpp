// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <gpu/CustomShaderRenderer.h>

#include <core/Trace.h>

#include <PhosphorShaders/ShaderBindings.h>

#include <QColor>
#include <QDateTime>
#include <QPointF>
#include <QRectF>
#include <QSizeF>
#include <QVector4D>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace Phosphor {

namespace {

std::uint64_t mixKey64(std::uint64_t a, std::uint64_t b) noexcept
{
    std::uint64_t h = a ^ (b + 0x9e3779b97f4a7c15ULL + (a << 6u) + (a >> 2u));
    h = (h ^ (h >> 30u)) * 0xbf58476d1ce4e5b9ULL;
    h = (h ^ (h >> 27u)) * 0x94d049bb133111ebULL;
    return h ^ (h >> 31u);
}

/// The key of the multipass buffers that hold highlights, for the draw with the key @p key.
std::uint64_t wideKeyOf(std::uint64_t key) noexcept
{
    return mixKey64(key, 0x77696465ULL) | (1ULL << 63u);
}

[[nodiscard]] std::uint32_t alignUpU32(std::uint32_t value, std::uint32_t alignment) noexcept
{
    if (alignment <= 1u) {
        return value;
    }
    return ((value + alignment - 1u) / alignment) * alignment;
}

[[nodiscard]] std::size_t hashCombine(std::size_t seed, std::size_t v) noexcept
{
    return seed ^ (v + 0x9e3779b97f4a7c15ULL + (seed << 6u) + (seed >> 2u));
}

[[nodiscard]] std::uint16_t clampGridSubdivisions(std::uint16_t raw) noexcept
{
    return std::clamp<std::uint16_t>(raw, 1u, CustomShaderDrawData::kMaxGridSubdivisions);
}

[[nodiscard]] float clampUnitChannel(float v) noexcept
{
    return std::isfinite(v) ? std::clamp(v, 0.0f, 1.0f) : 0.0f;
}

[[nodiscard]] PhosphorRendering::DrawViewport toDrawViewport(const RectI& dstPixels, const RectI& scissorPx,
                                                             std::int32_t targetW, std::int32_t targetH) noexcept
{
    const RectI clipped = dstPixels.intersected(scissorPx);
    if (clipped.isEmpty() || targetW <= 0 || targetH <= 0) {
        return {};
    }
    const std::int32_t clampedX0 = std::clamp<std::int32_t>(clipped.x, 0, targetW);
    const std::int32_t clampedY0 = std::clamp<std::int32_t>(clipped.y, 0, targetH);
    const std::int32_t clampedX1 = std::clamp<std::int32_t>(clipped.x + clipped.width, clampedX0, targetW);
    const std::int32_t clampedY1 = std::clamp<std::int32_t>(clipped.y + clipped.height, clampedY0, targetH);
    const std::int32_t scW = clampedX1 - clampedX0;
    const std::int32_t scH = clampedY1 - clampedY0;
    if (scW <= 0 || scH <= 0) {
        return {};
    }
    // QRhiViewport and QRhiScissor always use bottom-left Y-up coordinates across all backends.
    PhosphorRendering::DrawViewport out;
    out.viewport = QRect(dstPixels.x, targetH - (dstPixels.y + dstPixels.height), dstPixels.width, dstPixels.height);
    out.scissor = QRect(clampedX0, targetH - clampedY1, scW, scH);
    return out;
}

[[nodiscard]] std::array<float, 4> currentLocalDateVec()
{
    const QDateTime now = QDateTime::currentDateTime();
    return {
        static_cast<float>(now.date().year()),
        static_cast<float>(now.date().month()),
        static_cast<float>(now.date().day()),
        static_cast<float>(now.time().msecsSinceStartOfDay()) / 1000.0f,
    };
}

} // namespace

std::size_t CustomPipelineKeyHash::operator()(const CustomPipelineKey& k) const noexcept
{
    std::size_t h = std::hash<std::uint64_t>{}(k.programId);
    h = hashCombine(h, std::hash<std::uint64_t>{}(k.programGeneration));
    for (quint32 word : k.rpFormat) {
        h = hashCombine(h, std::hash<quint32>{}(word));
    }
    h = hashCombine(h, std::hash<std::uint8_t>{}(static_cast<std::uint8_t>(k.blendMode)));
    h = hashCombine(h, std::hash<std::uint16_t>{}(k.gridSubdivisions));
    return h;
}

CustomShaderRenderer::CustomShaderRenderer()
{
    m_preparedDraws.reserve(64);
    m_drawIndexToPrepared.reserve(256);
    m_srbPool.reserve(64);
}

CustomShaderRenderer::~CustomShaderRenderer()
{
    shutdown();
}

bool CustomShaderRenderer::init(GpuDevice* device)
{
    onBeforeDeviceReset();
    if (!device || !device->isValid() || !device->rhi()) {
        return false;
    }
    m_device = device;
    if (!ensureBaseGpuResources()) {
        onBeforeDeviceReset();
        return false;
    }
    return true;
}

void CustomShaderRenderer::onBeforeDeviceReset()
{
    m_pipelines.clear();
    m_srbPool.clear();
    m_gridMeshes.clear();
    for (auto& [key, slot] : m_multipassSlots) {
        if (slot.pass) {
            slot.pass->releaseResources();
        }
    }
    m_multipassSlots.clear();
    for (auto& retired : m_retiredMultipass) {
        if (retired.pass) {
            retired.pass->releaseResources();
        }
    }
    m_retiredMultipass.clear();
    m_singlePassLayoutSrb.reset();
    m_ubo.reset();
    m_uboCapacityDraws = 0;
    m_uboStride = 0;
    m_audioSampler.reset();
    m_audioTexture.reset();
    m_audioDirty = true;
    m_dummySampler.reset();
    m_dummyTexture.reset();
    m_dummyUploaded = false;
    m_userTextures.onBeforeDeviceReset();
    m_preparedDraws.clear();
    m_drawIndexToPrepared.clear();
    m_frameUboCursor = 0;
    m_frameSrbCursor = 0;
    m_frameMultipassKeyCounts.clear();
    m_device = nullptr;
}

bool CustomShaderRenderer::onAfterDeviceReset(GpuDevice* device)
{
    return init(device);
}

void CustomShaderRenderer::shutdown()
{
    onBeforeDeviceReset();
    m_userTextures.clear();
    m_baker.stop();
}

void CustomShaderRenderer::setAudioSpectrum(std::span<const float> spectrum)
{
    const int count = static_cast<int>(spectrum.size());
    m_audioSpectrum.resize(count);
    for (int i = 0; i < count; ++i) {
        m_audioSpectrum[i] = spectrum[static_cast<std::size_t>(i)];
    }
    m_audioDirty = true;
}

void CustomShaderRenderer::drainRetiredMultipass(std::uint64_t completedGpuSerial)
{
    std::size_t write = 0;
    for (std::size_t i = 0; i < m_retiredMultipass.size(); ++i) {
        if (m_retiredMultipass[i].retireFrameSerial <= completedGpuSerial) {
            if (m_retiredMultipass[i].pass) {
                m_retiredMultipass[i].pass->releaseResources();
            }
            m_retiredMultipass[i].pass.reset();
        } else {
            if (write != i) {
                m_retiredMultipass[write] = std::move(m_retiredMultipass[i]);
            }
            ++write;
        }
    }
    m_retiredMultipass.resize(write);
}

bool CustomShaderRenderer::beginFrame(const FramePlan& plan, std::uint64_t frameSerial)
{
    m_frameUboCursor = 0;
    m_frameSrbCursor = 0;
    m_lastFrameSerial = frameSerial;
    m_frameMultipassKeyCounts.clear();

    if (!m_device || !m_device->rhi()) {
        return false;
    }

    const std::uint64_t completedSerial = m_device->completedGpuFrameSerial();
    drainRetiredMultipass(completedSerial);

    // Retire multipass ShaderPass instances that have been idle well past GPU completion.
    for (auto it = m_multipassSlots.begin(); it != m_multipassSlots.end();) {
        if (frameSerial > it->second.lastUsedFrame + kMultipassIdleRetireFrames
            && it->second.lastUsedFrame <= completedSerial) {
            if (it->second.pass) {
                it->second.pass->releaseResources();
            }
            it = m_multipassSlots.erase(it);
        } else {
            ++it;
        }
    }

    // Count total single-pass custom draws across all offscreen and output passes and pin cached textures.
    std::size_t totalSinglePassDraws = 0;
    auto countPassDraws = [&](std::span<const QuadDrawItem> draws, std::span<const CustomShaderDrawData> customDraws) {
        for (const CustomShaderDrawData& cd : customDraws) {
            for (int i = 0; i < 4; ++i) {
                if (cd.userTextureIsCached[static_cast<std::size_t>(i)]
                    && cd.userTextureHandles[static_cast<std::size_t>(i)] != 0) {
                    m_userTextures.touch(cd.userTextureHandles[static_cast<std::size_t>(i)], frameSerial);
                }
            }
        }
        for (const QuadDrawItem& item : draws) {
            if (isCustomShaderDrawOp(item.op) && item.customShaderIndex >= 0
                && static_cast<std::size_t>(item.customShaderIndex) < customDraws.size()) {
                const CustomShaderDrawData& cd = customDraws[static_cast<std::size_t>(item.customShaderIndex)];
                if (cd.bufferCount == 0 && !cd.bufferFeedback) {
                    ++totalSinglePassDraws;
                }
            }
        }
    };
    for (const OffscreenPassPlan& off : plan.offscreenPasses) {
        countPassDraws(off.draws, off.customShaderDraws);
    }
    for (const OutputFramePlan& out : plan.outputPasses) {
        countPassDraws(out.draws, out.customShaderDraws);
    }

    if (totalSinglePassDraws > 0 && !ensureUboCapacity(totalSinglePassDraws, frameSerial)) {
        return false;
    }
    return true;
}

void CustomShaderRenderer::invalidateExternalTexture(QRhiTexture* texture)
{
    if (!texture) {
        return;
    }
    for (SrbSlot& slot : m_srbPool) {
        bool hit = (slot.backdropTex == texture || slot.sharedBlurTex == texture || slot.audioTex == texture);
        for (QRhiTexture* t : slot.userTex) {
            if (t == texture) {
                hit = true;
                break;
            }
        }
        if (!hit) {
            continue;
        }
        if (slot.srb && m_device) {
            m_device->deferredDestroy().enqueue(std::move(slot.srb), m_lastFrameSerial);
        } else {
            slot.srb.reset();
        }
        slot.ubo = nullptr;
        slot.audioTex = nullptr;
        slot.userTex.fill(nullptr);
        slot.userSamplers.fill(nullptr);
        slot.backdropTex = nullptr;
        slot.backdropSampler = nullptr;
        slot.sharedBlurTex = nullptr;
        slot.sharedBlurSampler = nullptr;
    }

    for (auto& [key, slot] : m_multipassSlots) {
        if (!slot.pass) {
            continue;
        }
        for (int i = 0; i < 4; ++i) {
            if (slot.boundUserTex[static_cast<std::size_t>(i)] == texture) {
                slot.pass->clearExternalUserTexture(i);
                slot.boundUserTex[static_cast<std::size_t>(i)] = nullptr;
            }
        }
        if (slot.boundBackdropTex == texture) {
            slot.pass->clearExternalBackdropTexture();
            slot.boundBackdropTex = nullptr;
        }
    }
}

bool CustomShaderRenderer::ensureBaseGpuResources()
{
    if (!m_device || !m_device->rhi()) {
        return false;
    }
    QRhi* const rhi = m_device->rhi();

    const std::uint32_t align = static_cast<std::uint32_t>(std::max(1, rhi->ubufAlignment()));
    m_uboStride = alignUpU32(static_cast<std::uint32_t>(kCombinedUboBytes), align);

    m_dummyTexture.reset(rhi->newTexture(QRhiTexture::RGBA8, QSize(1, 1), 1, QRhiTexture::Flags{}));
    if (!m_dummyTexture || !m_dummyTexture->create()) {
        return false;
    }
    m_dummySampler.reset(rhi->newSampler(QRhiSampler::Linear, QRhiSampler::Linear, QRhiSampler::None,
                                         QRhiSampler::ClampToEdge, QRhiSampler::ClampToEdge));
    if (!m_dummySampler || !m_dummySampler->create()) {
        return false;
    }
    m_dummyUploaded = false;

    m_audioTexture.reset(rhi->newTexture(QRhiTexture::RGBA8, QSize(1, 1), 1, QRhiTexture::Flags{}));
    if (!m_audioTexture || !m_audioTexture->create()) {
        return false;
    }
    m_audioSampler.reset(rhi->newSampler(QRhiSampler::Linear, QRhiSampler::Linear, QRhiSampler::None,
                                         QRhiSampler::ClampToEdge, QRhiSampler::ClampToEdge));
    if (!m_audioSampler || !m_audioSampler->create()) {
        return false;
    }
    m_audioDirty = true;

    if (!ensureUboCapacity(64, m_lastFrameSerial)) {
        return false;
    }

    // Build layout SRB matching PhosphorShaders::Bindings:
    // 0 = UBO (Vert+Frag), 2..9 = iChannel0..7, 10 = uAudioSpectrum, 11..14 = uTexture0..3, 15 = uBackdrop, 16 =
    // uDepth.
    const auto uboStages = QRhiShaderResourceBinding::VertexStage | QRhiShaderResourceBinding::FragmentStage;
    QVector<QRhiShaderResourceBinding> layoutBindings;
    layoutBindings.reserve(16);
    layoutBindings.append(QRhiShaderResourceBinding::uniformBufferWithDynamicOffset(
        0, uboStages, nullptr, static_cast<quint32>(kCombinedUboBytes)));
    for (int ch = 0; ch < PhosphorShaders::kMaxBufferPasses; ++ch) {
        layoutBindings.append(QRhiShaderResourceBinding::sampledTexture(
            PhosphorShaders::Bindings::kChannelBase + ch, QRhiShaderResourceBinding::FragmentStage, nullptr, nullptr));
    }
    layoutBindings.append(QRhiShaderResourceBinding::sampledTexture(
        PhosphorShaders::Bindings::kAudioSpectrum, QRhiShaderResourceBinding::FragmentStage, nullptr, nullptr));
    for (int u = 0; u < PhosphorShaders::Bindings::kUserTextureCount; ++u) {
        layoutBindings.append(QRhiShaderResourceBinding::sampledTexture(PhosphorShaders::Bindings::kUserTextureBase + u,
                                                                        QRhiShaderResourceBinding::FragmentStage,
                                                                        nullptr, nullptr));
    }
    layoutBindings.append(QRhiShaderResourceBinding::sampledTexture(
        PhosphorShaders::Bindings::kWallpaper, QRhiShaderResourceBinding::FragmentStage, nullptr, nullptr));
    layoutBindings.append(QRhiShaderResourceBinding::sampledTexture(
        PhosphorShaders::Bindings::kDepth, QRhiShaderResourceBinding::FragmentStage, nullptr, nullptr));

    m_singlePassLayoutSrb.reset(rhi->newShaderResourceBindings());
    m_singlePassLayoutSrb->setBindings(layoutBindings.cbegin(), layoutBindings.cend());
    return m_singlePassLayoutSrb->create();
}

bool CustomShaderRenderer::ensureUboCapacity(std::size_t drawCount, std::uint64_t frameSerial)
{
    if (!m_device || !m_device->rhi()) {
        return false;
    }
    if (m_ubo && drawCount <= m_uboCapacityDraws) {
        return true;
    }
    QRhi* const rhi = m_device->rhi();
    std::size_t nextCap = std::max<std::size_t>(64u, m_uboCapacityDraws);
    while (nextCap < drawCount) {
        nextCap *= 2u;
    }
    const std::size_t totalBytes = nextCap * static_cast<std::size_t>(m_uboStride);
    auto nextBuf = std::unique_ptr<QRhiBuffer>(
        rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, static_cast<quint32>(totalBytes)));
    if (!nextBuf || !nextBuf->create()) {
        return false;
    }
    if (m_ubo) {
        m_device->deferredDestroy().enqueue(std::move(m_ubo), frameSerial);
    }
    m_ubo = std::move(nextBuf);
    m_uboCapacityDraws = nextCap;
    m_uboStaging.resize(totalBytes, 0);
    // Defer destruction of old SRBs referencing the replaced UBO.
    for (SrbSlot& slot : m_srbPool) {
        if (slot.srb) {
            m_device->deferredDestroy().enqueue(std::move(slot.srb), frameSerial);
        }
        slot.ubo = nullptr;
    }
    return true;
}

CustomShaderRenderer::GridMesh*
CustomShaderRenderer::ensureGridMesh(std::uint16_t subdivisions, QRhiResourceUpdateBatch* batch, bool& outUploadedNow)
{
    outUploadedNow = false;
    if (!m_device || !m_device->rhi()) {
        return nullptr;
    }
    const std::uint16_t n = clampGridSubdivisions(subdivisions);
    auto it = m_gridMeshes.find(n);
    if (it != m_gridMeshes.end() && it->second.uploaded) {
        return &it->second;
    }

    QRhi* const rhi = m_device->rhi();
    GridMesh& mesh = m_gridMeshes[n];
    const std::uint32_t vertsPerSide = static_cast<std::uint32_t>(n) + 1u;
    const std::uint32_t vertexBytes = vertsPerSide * vertsPerSide * 4u * static_cast<std::uint32_t>(sizeof(float));
    const std::uint32_t indexCount = static_cast<std::uint32_t>(n) * static_cast<std::uint32_t>(n) * 6u;
    const std::uint32_t indexBytes = indexCount * static_cast<std::uint32_t>(sizeof(quint16));

    if (!mesh.vbo) {
        mesh.vbo.reset(rhi->newBuffer(QRhiBuffer::Immutable, QRhiBuffer::VertexBuffer, vertexBytes));
        if (!mesh.vbo || !mesh.vbo->create()) {
            mesh.vbo.reset();
            return nullptr;
        }
    }
    if (!mesh.ibo) {
        mesh.ibo.reset(rhi->newBuffer(QRhiBuffer::Immutable, QRhiBuffer::IndexBuffer, indexBytes));
        if (!mesh.ibo || !mesh.ibo->create()) {
            mesh.ibo.reset();
            return nullptr;
        }
    }
    mesh.indexCount = indexCount;

    if (!mesh.uploaded) {
        if (!batch) {
            return nullptr;
        }
        // Bit-identical to ShaderPass: NDC [-1, 1] position + [0, 1] texCoord with v = 0 at clip y = -1.
        std::vector<float> verts;
        verts.reserve(static_cast<std::size_t>(vertsPerSide) * static_cast<std::size_t>(vertsPerSide) * 4u);
        for (std::uint32_t row = 0; row <= n; ++row) {
            const float t = static_cast<float>(row) / static_cast<float>(n);
            for (std::uint32_t col = 0; col <= n; ++col) {
                const float s = static_cast<float>(col) / static_cast<float>(n);
                verts.push_back(-1.0f + 2.0f * s);
                verts.push_back(-1.0f + 2.0f * t);
                verts.push_back(s);
                verts.push_back(t);
            }
        }
        std::vector<quint16> indices;
        indices.reserve(indexCount);
        for (std::uint32_t row = 0; row < n; ++row) {
            for (std::uint32_t col = 0; col < n; ++col) {
                const auto tl = static_cast<quint16>(row * vertsPerSide + col);
                const auto tr = static_cast<quint16>(tl + 1u);
                const auto bl = static_cast<quint16>(tl + vertsPerSide);
                const auto br = static_cast<quint16>(bl + 1u);
                indices.push_back(tl);
                indices.push_back(tr);
                indices.push_back(bl);
                indices.push_back(tr);
                indices.push_back(br);
                indices.push_back(bl);
            }
        }
        batch->uploadStaticBuffer(mesh.vbo.get(), verts.data());
        batch->uploadStaticBuffer(mesh.ibo.get(), indices.data());
        mesh.uploaded = true;
        outUploadedNow = true;
    }
    return &mesh;
}

QRhiGraphicsPipeline* CustomShaderRenderer::ensurePipeline(const CustomPipelineKey& key,
                                                           QRhiRenderPassDescriptor* rpDesc,
                                                           const BakedShaderProgram& prog, std::uint64_t frameSerial)
{
    if (const auto it = m_pipelines.find(key); it != m_pipelines.end()) {
        ++m_pipelineCacheHits;
        return it->second.get();
    }
    ++m_pipelineCacheMisses;

    if (!m_device || !m_device->rhi() || !m_singlePassLayoutSrb || !rpDesc || !prog.vertexShader.isValid()
        || !prog.fragmentShader.isValid()) {
        return nullptr;
    }

    // Retire superseded pipeline generations for this programId through DeferredDestroyQueue.
    for (auto it = m_pipelines.begin(); it != m_pipelines.end();) {
        if (it->first.programId == key.programId && it->first.programGeneration < key.programGeneration) {
            m_device->deferredDestroy().enqueue(std::move(it->second), frameSerial);
            it = m_pipelines.erase(it);
        } else {
            ++it;
        }
    }

    QRhi* const rhi = m_device->rhi();
    auto pipe = std::unique_ptr<QRhiGraphicsPipeline>(rhi->newGraphicsPipeline());
    pipe->setTopology(QRhiGraphicsPipeline::Triangles);
    pipe->setShaderStages({
        {QRhiShaderStage::Vertex, prog.vertexShader},
        {QRhiShaderStage::Fragment, prog.fragmentShader},
    });

    QRhiVertexInputLayout inputLayout;
    inputLayout.setBindings({{4 * sizeof(float)}});
    inputLayout.setAttributes({
        {0, 0, QRhiVertexInputAttribute::Float2, 0},
        {0, 1, QRhiVertexInputAttribute::Float2, 2 * sizeof(float)},
    });
    pipe->setVertexInputLayout(inputLayout);
    pipe->setShaderResourceBindings(m_singlePassLayoutSrb.get());
    pipe->setRenderPassDescriptor(rpDesc);

    QRhiGraphicsPipeline::TargetBlend blend;
    blend.enable = (key.blendMode == CustomShaderBlendMode::PremultipliedAlpha);
    blend.srcColor = QRhiGraphicsPipeline::One;
    blend.dstColor = QRhiGraphicsPipeline::OneMinusSrcAlpha;
    blend.srcAlpha = QRhiGraphicsPipeline::One;
    blend.dstAlpha = QRhiGraphicsPipeline::OneMinusSrcAlpha;
    pipe->setTargetBlends({blend});
    pipe->setFlags(QRhiGraphicsPipeline::UsesScissor);

    if (!pipe->create()) {
        return nullptr;
    }
    QRhiGraphicsPipeline* const raw = pipe.get();
    m_pipelines.emplace(key, std::move(pipe));
    return raw;
}

bool CustomShaderRenderer::ensureSinglePassSrb(std::size_t slotIndex, QRhiTexture* const userTex[4],
                                               QRhiSampler* const userSamplers[4], QRhiTexture* backdropTex,
                                               QRhiSampler* backdropSampler, QRhiTexture* sharedBlurTex,
                                               QRhiSampler* sharedBlurSampler, std::uint64_t frameSerial)
{
    if (!m_device || !m_device->rhi() || !m_ubo || !m_dummyTexture || !m_dummySampler || !m_audioTexture
        || !m_audioSampler) {
        return false;
    }
    if (slotIndex >= m_srbPool.size()) {
        m_srbPool.resize(slotIndex + 1u);
    }
    SrbSlot& slot = m_srbPool[slotIndex];

    QRhiTexture* const effectiveBackdrop = backdropTex ? backdropTex : m_dummyTexture.get();
    QRhiSampler* const effectiveBackdropSampler =
        (backdropTex && backdropSampler) ? backdropSampler : m_dummySampler.get();
    QRhiTexture* const effectiveSharedBlur = sharedBlurTex ? sharedBlurTex : m_dummyTexture.get();
    QRhiSampler* const effectiveSharedBlurSampler =
        (sharedBlurTex && sharedBlurSampler) ? sharedBlurSampler : m_dummySampler.get();

    std::array<QRhiTexture*, 4> effectiveTex{};
    std::array<QRhiSampler*, 4> effectiveSamplers{};
    for (int i = 0; i < 4; ++i) {
        effectiveTex[static_cast<std::size_t>(i)] = userTex[i] ? userTex[i] : m_dummyTexture.get();
        effectiveSamplers[static_cast<std::size_t>(i)] =
            (userTex[i] && userSamplers[i]) ? userSamplers[i] : m_dummySampler.get();
    }

    if (slot.srb && slot.ubo == m_ubo.get() && slot.audioTex == m_audioTexture.get() && slot.userTex == effectiveTex
        && slot.userSamplers == effectiveSamplers && slot.backdropTex == effectiveBackdrop
        && slot.backdropSampler == effectiveBackdropSampler && slot.sharedBlurTex == effectiveSharedBlur
        && slot.sharedBlurSampler == effectiveSharedBlurSampler) {
        return true;
    }

    QRhi* const rhi = m_device->rhi();
    // Never mutate an SRB in place while an earlier frame or output pass may reference its VkDescriptorSet.
    auto nextSrb = std::unique_ptr<QRhiShaderResourceBindings>(rhi->newShaderResourceBindings());
    const auto uboStages = QRhiShaderResourceBinding::VertexStage | QRhiShaderResourceBinding::FragmentStage;
    QVector<QRhiShaderResourceBinding> bindings;
    bindings.reserve(16);
    bindings.append(QRhiShaderResourceBinding::uniformBufferWithDynamicOffset(0, uboStages, m_ubo.get(),
                                                                              static_cast<quint32>(kCombinedUboBytes)));
    for (int ch = 0; ch < PhosphorShaders::kMaxBufferPasses; ++ch) {
        QRhiTexture* const chTex = (ch == 6) ? effectiveSharedBlur : m_dummyTexture.get();
        QRhiSampler* const chSampler = (ch == 6) ? effectiveSharedBlurSampler : m_dummySampler.get();
        bindings.append(QRhiShaderResourceBinding::sampledTexture(
            PhosphorShaders::Bindings::kChannelBase + ch, QRhiShaderResourceBinding::FragmentStage, chTex, chSampler));
    }
    bindings.append(QRhiShaderResourceBinding::sampledTexture(PhosphorShaders::Bindings::kAudioSpectrum,
                                                              QRhiShaderResourceBinding::FragmentStage,
                                                              m_audioTexture.get(), m_audioSampler.get()));
    for (int u = 0; u < 4; ++u) {
        bindings.append(QRhiShaderResourceBinding::sampledTexture(
            PhosphorShaders::Bindings::kUserTextureBase + u, QRhiShaderResourceBinding::FragmentStage,
            effectiveTex[static_cast<std::size_t>(u)], effectiveSamplers[static_cast<std::size_t>(u)]));
    }
    bindings.append(QRhiShaderResourceBinding::sampledTexture(PhosphorShaders::Bindings::kWallpaper,
                                                              QRhiShaderResourceBinding::FragmentStage,
                                                              effectiveBackdrop, effectiveBackdropSampler));
    bindings.append(QRhiShaderResourceBinding::sampledTexture(PhosphorShaders::Bindings::kDepth,
                                                              QRhiShaderResourceBinding::FragmentStage,
                                                              m_dummyTexture.get(), m_dummySampler.get()));

    nextSrb->setBindings(bindings.cbegin(), bindings.cend());
    if (!nextSrb->create()) {
        return false;
    }
    if (slot.srb) {
        m_device->deferredDestroy().enqueue(std::move(slot.srb), frameSerial);
    }
    slot.srb = std::move(nextSrb);
    slot.ubo = m_ubo.get();
    slot.audioTex = m_audioTexture.get();
    slot.userTex = effectiveTex;
    slot.userSamplers = effectiveSamplers;
    slot.backdropTex = effectiveBackdrop;
    slot.backdropSampler = effectiveBackdropSampler;
    slot.sharedBlurTex = effectiveSharedBlur;
    slot.sharedBlurSampler = effectiveSharedBlurSampler;
    return true;
}

bool CustomShaderRenderer::uploadAudioSpectrumIfDirty(QRhi* rhi, QRhiResourceUpdateBatch* batch,
                                                      std::uint64_t frameSerial)
{
    if (!m_audioDirty || !rhi || !batch || !m_audioTexture) {
        return false;
    }
    const int deviceMax = std::max(1, rhi->resourceLimit(QRhi::TextureSizeMax));
    const int bars = std::min(static_cast<int>(m_audioSpectrum.size()), deviceMax);
    const QSize targetSize = bars > 0 ? QSize(bars, 1) : QSize(1, 1);
    if (m_audioTexture->pixelSize() != targetSize) {
        auto resized = std::unique_ptr<QRhiTexture>(rhi->newTexture(QRhiTexture::RGBA8, targetSize));
        if (!resized || !resized->create()) {
            return false;
        }
        invalidateExternalTexture(m_audioTexture.get());
        if (m_device) {
            m_device->deferredDestroy().enqueue(std::move(m_audioTexture), frameSerial);
        }
        m_audioTexture = std::move(resized);
    }

    if (m_audioUploadImage.width() != targetSize.width() || m_audioUploadImage.height() != 1
        || m_audioUploadImage.format() != QImage::Format_RGBA8888) {
        m_audioUploadImage = QImage(targetSize.width(), 1, QImage::Format_RGBA8888);
    }
    uchar* dst = m_audioUploadImage.bits();
    if (!dst) {
        return false;
    }
    if (bars > 0) {
        for (int i = 0; i < bars; ++i) {
            const float raw = m_audioSpectrum[i];
            const float v = std::isfinite(raw) ? std::clamp(raw, 0.0f, 1.0f) : 0.0f;
            dst[0] = static_cast<uchar>(std::lround(v * 255.0f));
            dst[1] = 0;
            dst[2] = 0;
            dst[3] = 255;
            dst += 4;
        }
    } else {
        dst[0] = 0;
        dst[1] = 0;
        dst[2] = 0;
        dst[3] = 0;
    }
    batch->uploadTexture(m_audioTexture.get(), m_audioUploadImage);
    m_audioDirty = false;
    return true;
}

void CustomShaderRenderer::fillSinglePassUbo(const CustomShaderDrawData& data,
                                             std::span<const PointerTrailDrawData> pointerTrails, float itemOpacity,
                                             const PackOutputColor& outputColor, bool backdropBound, bool userTex0Bound,
                                             const std::array<float, 4>& dateVec, const std::array<QSize, 4>& texSizes,
                                             int audioBars, char* dstBytes) const
{
    const float ySign = (m_device && m_device->rhi() && m_device->rhi()->isYUpInNDC()) ? -1.0f : 1.0f;

    if (data.uniformProfile == CustomShaderUniformProfile::Surface) {
        PhosphorSurfaceShaders::SurfaceUniforms surf{};
        std::memset(&surf, 0, sizeof(surf));

        surf.qt_Matrix[0] = data.windowClipTransform[0];
        surf.qt_Matrix[5] = ySign * data.windowClipTransform[1];
        surf.qt_Matrix[10] = 1.0f;
        surf.qt_Matrix[12] = data.windowClipTransform[2];
        surf.qt_Matrix[13] = ySign * data.windowClipTransform[3];
        surf.qt_Matrix[15] = 1.0f;
        surf.qt_Opacity = data.surfaceOpacity * itemOpacity;

        surf.uSurfaceScale = data.surfaceScale > 0.01f ? data.surfaceScale : 1.0f;
        surf.uSurfaceFocused = (data.surfaceFocusedAmount >= 0.0f) ? std::clamp(data.surfaceFocusedAmount, 0.0f, 1.0f)
                                                                   : (data.surfaceFocused ? 1.0f : 0.0f);
        surf.iTime = data.time;
        surf.uSurfaceSize[0] = std::max(1.0f, data.resolution[0]);
        surf.uSurfaceSize[1] = std::max(1.0f, data.resolution[1]);
        surf.uSurfaceFrameTopLeft[0] = data.surfaceFrameTopLeft[0];
        surf.uSurfaceFrameTopLeft[1] = data.surfaceFrameTopLeft[1];
        surf.uSurfaceFrameSize[0] = data.surfaceFrameSize[0] >= 1.0f ? data.surfaceFrameSize[0] : surf.uSurfaceSize[0];
        surf.uSurfaceFrameSize[1] = data.surfaceFrameSize[1] >= 1.0f ? data.surfaceFrameSize[1] : surf.uSurfaceSize[1];
        surf.uHasBackdrop = (data.hasBackdrop && backdropBound) ? 1.0f : 0.0f;
        surf.uSurfacePad0 = 0.0f;

        for (int i = 0; i < 8; ++i) {
            std::memcpy(surf.customParams[i], data.customParams[static_cast<std::size_t>(i)].data(), 4 * sizeof(float));
        }
        for (int i = 0; i < 16; ++i) {
            std::memcpy(surf.customColors[i], data.customColors[static_cast<std::size_t>(i)].data(), 4 * sizeof(float));
        }
        surf.iAudioSpectrumSize = data.needsAudio ? audioBars : 0;
        surf.iMouse[0] = data.mouse[0];
        surf.iMouse[1] = data.mouse[1];
        surf.iMouse[2] = data.mouse[2];
        surf.iMouse[3] = data.mouse[3];
        for (int i = 0; i < 4; ++i) {
            surf.iTextureResolution[i][0] =
                static_cast<float>(std::max(0, texSizes[static_cast<std::size_t>(i)].width()));
            surf.iTextureResolution[i][1] =
                static_cast<float>(std::max(0, texSizes[static_cast<std::size_t>(i)].height()));
        }
        std::memcpy(surf.uBackdropRect, data.backdropRect.data(), sizeof(surf.uBackdropRect));
        surf.uOutputInfo[0] = outputColor.isLinear ? 1.0f : 0.0f;
        surf.uOutputInfo[1] = outputColor.peak;
        std::memcpy(surf.uOutputColorMatrix, outputColor.matrix.data(), sizeof(surf.uOutputColorMatrix));

        std::memcpy(dstBytes, &surf, sizeof(surf));
        return;
    }

    PhosphorShaders::BaseUniforms base{};
    std::memset(&base, 0, sizeof(base));

    // Column-major affine clip transform: identity on standard draws, window-to-output clip remap for geometryGrid.
    base.qt_Matrix[0] = data.windowClipTransform[0];
    base.qt_Matrix[5] = ySign * data.windowClipTransform[1];
    base.qt_Matrix[10] = 1.0f;
    base.qt_Matrix[12] = data.windowClipTransform[2];
    base.qt_Matrix[13] = ySign * data.windowClipTransform[3];
    base.qt_Matrix[15] = 1.0f;
    base.qt_Opacity = data.surfaceOpacity * itemOpacity;

    base.iResolution[0] = std::max(1.0f, data.resolution[0]);
    base.iResolution[1] = std::max(1.0f, data.resolution[1]);
    base.iTime = data.time;
    base.iTimeDelta = data.timeDelta;
    base.iFrame = data.frame;
    base.iMouse[0] = data.mouse[0];
    base.iMouse[1] = data.mouse[1];
    base.iMouse[2] = data.mouse[2];
    base.iMouse[3] = data.mouse[3];
    std::memcpy(base.iDate, dateVec.data(), sizeof(base.iDate));

    base.iAudioSpectrumSize = data.needsAudio ? audioBars : 0;
    base.iFlipBufferY = 1;

    for (int i = 0; i < 8; ++i) {
        std::memcpy(base.customParams[i], data.customParams[static_cast<std::size_t>(i)].data(), 4 * sizeof(float));
    }
    for (int i = 0; i < 16; ++i) {
        std::memcpy(base.customColors[i], data.customColors[static_cast<std::size_t>(i)].data(), 4 * sizeof(float));
    }
    for (int i = 0; i < 4; ++i) {
        base.iTextureResolution[i][0] = static_cast<float>(std::max(0, texSizes[static_cast<std::size_t>(i)].width()));
        base.iTextureResolution[i][1] = static_cast<float>(std::max(0, texSizes[static_cast<std::size_t>(i)].height()));
    }
    base.iIsReversed = data.isReversed ? 1 : 0;
    base.iLegSeed = data.legSeed;

    std::memcpy(dstBytes, &base, sizeof(base));

    if (data.uniformProfile == CustomShaderUniformProfile::Pointer) {
        PhosphorPointerShaders::PointerUniformsTail tail{};
        std::memset(&tail, 0, sizeof(tail));
        constexpr float kNever = static_cast<float>(PhosphorPointerShaders::PointerShaderContract::kNeverSeconds);
        tail.uPointerPress[2] = kNever;
        tail.uPointerRelease[2] = kNever;
        tail.uPointerState[1] = kNever;
        tail.uPointerState[2] = 1.0f;
        tail.uOutputInfo[0] = outputColor.isLinear ? 1.0f : 0.0f;
        tail.uOutputInfo[1] = outputColor.peak;
        std::memcpy(tail.uOutputColorMatrix, outputColor.matrix.data(), sizeof(tail.uOutputColorMatrix));
        if (data.pointerTrailIndex >= 0 && static_cast<std::size_t>(data.pointerTrailIndex) < pointerTrails.size()) {
            const PointerTrailDrawData& pt = pointerTrails[static_cast<std::size_t>(data.pointerTrailIndex)];
            std::memcpy(tail.uPointerVelocity, pt.velocity.data(), sizeof(tail.uPointerVelocity));
            std::memcpy(tail.uPointerPress, pt.press.data(), sizeof(tail.uPointerPress));
            std::memcpy(tail.uPointerRelease, pt.release.data(), sizeof(tail.uPointerRelease));
            std::memcpy(tail.uPointerState, pt.state.data(), sizeof(tail.uPointerState));
            std::memcpy(tail.uCursorRect, pt.cursorRect.data(), sizeof(tail.uCursorRect));
            std::memcpy(tail.uPointerFlags, pt.flags.data(), sizeof(tail.uPointerFlags));
            tail.uPointerFlags[0] = (pt.hasSprite && userTex0Bound) ? 1.0f : 0.0f;
            for (int i = 0; i < PhosphorPointerShaders::PointerShaderContract::kMaxTrailPoints; ++i) {
                std::memcpy(tail.uPointerTrail[i], pt.trail[static_cast<std::size_t>(i)].data(), 4 * sizeof(float));
            }
        }
        std::memcpy(dstBytes + sizeof(PhosphorShaders::BaseUniforms), &tail, sizeof(tail));
        return;
    }

    PhosphorAnimation::AnimationUniformExtension ext;
    ext.setISurfaceScreenPos(QVector4D(data.surfaceScreenPos[0], data.surfaceScreenPos[1], data.surfaceScreenPos[2],
                                       data.surfaceScreenPos[3]));
    ext.setIAnchorSize(QSizeF(data.anchorSize[0], data.anchorSize[1]));
    ext.setIAnchorPosInFbo(QPointF(data.anchorPosInFbo[0], data.anchorPosInFbo[1]));
    ext.setIAnchorRectInTexture(QVector4D(data.anchorRectInTexture[0], data.anchorRectInTexture[1],
                                          data.anchorRectInTexture[2], data.anchorRectInTexture[3]));
    ext.setILayerRectInTexture(QVector4D(data.layerRectInTexture[0], data.layerRectInTexture[1],
                                         data.layerRectInTexture[2], data.layerRectInTexture[3]));
    ext.setIOldAnchorRectInTexture(QVector4D(data.oldAnchorRectInTexture[0], data.oldAnchorRectInTexture[1],
                                             data.oldAnchorRectInTexture[2], data.oldAnchorRectInTexture[3]));
    ext.setISwitchDelta(QVector4D(data.switchDelta[0], data.switchDelta[1], data.switchDelta[2], data.switchDelta[3]));
    ext.setIStripMotion(QVector4D(data.stripMotion[0], data.stripMotion[1], data.stripMotion[2], data.stripMotion[3]));
    ext.setIStripRect(QVector4D(data.stripRect[0], data.stripRect[1], data.stripRect[2], data.stripRect[3]));
    ext.setIStripAxis(QVector2D(data.stripAxis[0], data.stripAxis[1]));
    ext.setIFromRect(QVector4D(data.fromRect[0], data.fromRect[1], data.fromRect[2], data.fromRect[3]));
    ext.setIToRect(QVector4D(data.toRect[0], data.toRect[1], data.toRect[2], data.toRect[3]));
    ext.setIOldWindowOpacity(data.oldWindowOpacity);
    ext.setIHasOldWindow(data.hasOldWindow);
    ext.setIIconRect(QVector4D(data.iconRect[0], data.iconRect[1], data.iconRect[2], data.iconRect[3]));
    QVector<QVector2D> trailVec;
    trailVec.reserve(16);
    QVector<QVector2D> meshVec;
    meshVec.reserve(16);
    for (int i = 0; i < 16; ++i) {
        const auto& tp = data.moveTrail[static_cast<std::size_t>(i)];
        const auto& mp = data.moveMesh[static_cast<std::size_t>(i)];
        trailVec.append(QVector2D(tp[0], tp[1]));
        meshVec.append(QVector2D(mp[0], mp[1]));
    }
    ext.setIMoveTrail(trailVec);
    ext.setIMoveMesh(meshVec);
    ext.setIWindowOpacity(data.windowOpacity);
    ext.setIHasSurfaceLayer(data.hasSurfaceLayer);
    ext.setIOutputLinearColor(outputColor.isLinear);
    ext.setIOutputPeak(outputColor.peak);
    ext.setIOutputColorMatrix(outputColor.matrix);
    ext.write(dstBytes, static_cast<int>(sizeof(PhosphorShaders::BaseUniforms)));
}

void CustomShaderRenderer::resolveSlotTextures(const QuadDrawItem& item, const CustomShaderDrawData& data,
                                               const CustomTextureLookup& texLookup, double planScale,
                                               std::uint64_t frameSerial, QRhiTexture* outUserTex[4],
                                               QRhiSampler* outUserSamplers[4], std::array<QSize, 4>& outTexSizes,
                                               QRhiTexture*& outBackdropTex, QRhiSampler*& outBackdropSampler,
                                               QRhiTexture*& outSharedBlurTex, QRhiSampler*& outSharedBlurSampler)
{
    for (int i = 0; i < 4; ++i) {
        outUserTex[i] = nullptr;
        outUserSamplers[i] = nullptr;
        outTexSizes[static_cast<std::size_t>(i)] = QSize(0, 0);
    }
    outBackdropTex = nullptr;
    outBackdropSampler = nullptr;
    outSharedBlurTex = nullptr;
    outSharedBlurSampler = nullptr;

    // Slot 0 (uTexture0 / binding 11): live surface texture, else compositor cursor sprite,
    // else offscreen target, else external sourceTextureId, else userTextureHandles[0].
    if (item.surface.isValid() && texLookup.resolveSurface) {
        (void)texLookup.resolveSurface(texLookup.userData, item.surface, item.buffer, &outUserTex[0],
                                       &outUserSamplers[0]);
    }
    if (!outUserTex[0] && item.cursorShape != 0 && texLookup.resolveCursorSprite) {
        (void)texLookup.resolveCursorSprite(texLookup.userData, item.cursorShape, planScale, &outUserTex[0],
                                            &outUserSamplers[0]);
    }
    if (!outUserTex[0] && data.sourceOffscreenTargetId != 0 && texLookup.resolveOffscreen) {
        (void)texLookup.resolveOffscreen(texLookup.userData, data.sourceOffscreenTargetId, &outUserTex[0],
                                         &outUserSamplers[0]);
    }
    if (!outUserTex[0] && data.sourceTextureId != 0 && texLookup.resolveExternal) {
        (void)texLookup.resolveExternal(texLookup.userData, data.sourceTextureId, &outUserTex[0], &outUserSamplers[0]);
    }

    for (int i = 0; i < 4; ++i) {
        if (outUserTex[i]) {
            outTexSizes[static_cast<std::size_t>(i)] = outUserTex[i]->pixelSize();
            continue;
        }
        const std::uint32_t offTargetId = data.userTextureOffscreenTargets[static_cast<std::size_t>(i)];
        if (offTargetId != 0 && texLookup.resolveOffscreen) {
            if (texLookup.resolveOffscreen(texLookup.userData, offTargetId, &outUserTex[i], &outUserSamplers[i])
                && outUserTex[i]) {
                outTexSizes[static_cast<std::size_t>(i)] = outUserTex[i]->pixelSize();
                continue;
            }
        }
        const std::uint64_t handle = data.userTextureHandles[static_cast<std::size_t>(i)];
        if (handle == 0) {
            continue;
        }
        if (data.userTextureIsCached[static_cast<std::size_t>(i)]) {
            const ResolvedUserTexture resolved = m_userTextures.resolve(handle, frameSerial);
            outUserTex[i] = resolved.texture;
            outUserSamplers[i] = resolved.sampler;
            outTexSizes[static_cast<std::size_t>(i)] = resolved.pixelSize;
        } else if (texLookup.resolveExternal) {
            if (texLookup.resolveExternal(texLookup.userData, handle, &outUserTex[i], &outUserSamplers[i])
                && outUserTex[i]) {
                outTexSizes[static_cast<std::size_t>(i)] = outUserTex[i]->pixelSize();
            }
        }
    }

    if (data.needsBackdrop) {
        if (data.useSharedBlurredBackdrop && texLookup.resolveSharedBlurredBackdrop) {
            (void)texLookup.resolveSharedBlurredBackdrop(texLookup.userData, &outSharedBlurTex, &outSharedBlurSampler);
        }
        if (data.backdropOffscreenTargetId != 0 && texLookup.resolveOffscreen) {
            (void)texLookup.resolveOffscreen(texLookup.userData, data.backdropOffscreenTargetId, &outBackdropTex,
                                             &outBackdropSampler);
        }
        if (!outBackdropTex && data.useStaticBackdrop && texLookup.resolveStaticBackdrop) {
            (void)texLookup.resolveStaticBackdrop(texLookup.userData, &outBackdropTex, &outBackdropSampler);
        }
        if (!outBackdropTex && data.backdropTextureId != 0 && texLookup.resolveExternal) {
            (void)texLookup.resolveExternal(texLookup.userData, data.backdropTextureId, &outBackdropTex,
                                            &outBackdropSampler);
        }
    }
}

bool CustomShaderRenderer::prepareFrameDraws(const OutputFramePlan& plan, QRhiCommandBuffer* cb, QRhiRenderTarget* rt,
                                             QRhiRenderPassDescriptor* rpDesc, const PackOutputColor& outputColor,
                                             const CustomTextureLookup& texLookup, std::uint64_t frameSerial)
{
    PHOSPHOR_ZONE_SCOPED_N("CustomShaderRenderer::prepareFrameDraws");
    return prepareDrawList(plan.draws, plan.customShaderDraws, plan.pointerTrailDraws, plan.output.raw, plan.scale,
                           outputColor, cb, rt, rpDesc, texLookup, frameSerial);
}

bool CustomShaderRenderer::prepareOffscreenDraws(const OffscreenPassPlan& plan, QRhiCommandBuffer* cb,
                                                 QRhiRenderTarget* rt, QRhiRenderPassDescriptor* rpDesc,
                                                 const PackOutputColor& outputColor,
                                                 const CustomTextureLookup& texLookup, std::uint64_t frameSerial)
{
    PHOSPHOR_ZONE_SCOPED_N("CustomShaderRenderer::prepareOffscreenDraws");
    return prepareDrawList(plan.draws, plan.customShaderDraws, {}, plan.targetId | (1u << 30u), plan.scale, outputColor,
                           cb, rt, rpDesc, texLookup, frameSerial);
}

bool CustomShaderRenderer::prepareDrawList(std::span<const QuadDrawItem> draws,
                                           std::span<const CustomShaderDrawData> customDraws,
                                           std::span<const PointerTrailDrawData> pointerTrails,
                                           std::uint32_t outputKeyRaw, double planScale,
                                           const PackOutputColor& outputColor, QRhiCommandBuffer* cb,
                                           QRhiRenderTarget* rt, QRhiRenderPassDescriptor* rpDesc,
                                           const CustomTextureLookup& texLookup, std::uint64_t frameSerial)
{
    m_preparedDraws.clear();
    m_drawIndexToPrepared.assign(draws.size(), -1);
    m_lastFrameSerial = frameSerial;

    if (!m_device || !m_device->rhi() || !cb || !rt || !rpDesc || customDraws.empty()) {
        return false;
    }

    // Pin all cached user textures for this pass before uploadDirty() triggers any LRU eviction.
    for (const CustomShaderDrawData& cd : customDraws) {
        for (int i = 0; i < 4; ++i) {
            if (cd.userTextureIsCached[static_cast<std::size_t>(i)]
                && cd.userTextureHandles[static_cast<std::size_t>(i)] != 0) {
                m_userTextures.touch(cd.userTextureHandles[static_cast<std::size_t>(i)], frameSerial);
            }
        }
    }

    QRhi* const rhi = m_device->rhi();
    QRhiResourceUpdateBatch* uploadBatch = rhi->nextResourceUpdateBatch();
    if (!uploadBatch) {
        return false;
    }
    bool batchUsed = false;

    if (!m_dummyUploaded && m_dummyTexture) {
        constexpr std::uint8_t kZeroPx[4] = {0, 0, 0, 0};
        QRhiTextureSubresourceUploadDescription sub(kZeroPx, sizeof(kZeroPx));
        sub.setSourceSize(QSize(1, 1));
        uploadBatch->uploadTexture(m_dummyTexture.get(),
                                   QRhiTextureUploadDescription({QRhiTextureUploadEntry(0, 0, sub)}));
        m_dummyUploaded = true;
        batchUsed = true;
    }

    const std::uint64_t completedSerial = m_device->completedGpuFrameSerial();
    if (m_userTextures.uploadDirty(rhi, uploadBatch, frameSerial, &m_device->deferredDestroy(), completedSerial,
                                   [this](QRhiTexture* retired) {
                                       invalidateExternalTexture(retired);
                                   })) {
        batchUsed = true;
    }
    if (uploadAudioSpectrumIfDirty(rhi, uploadBatch, frameSerial)) {
        batchUsed = true;
    }

    // Clamp published audio bar count to the actually bound texture width to prevent out-of-bounds texelFetch.
    const int audioBars = (m_audioTexture && !m_audioSpectrum.isEmpty())
        ? std::min<int>(m_audioTexture->pixelSize().width(), static_cast<int>(m_audioSpectrum.size()))
        : 0;
    const std::array<float, 4> dateVec = currentLocalDateVec();
    const QVector<quint32> rpFormat = rpDesc->serializedFormat();

    const std::uint32_t startUboSlot = m_frameUboCursor;
    bool anyReady = false;

    for (std::size_t drawIdx = 0; drawIdx < draws.size(); ++drawIdx) {
        const QuadDrawItem& item = draws[drawIdx];
        if (!isCustomShaderDrawOp(item.op)) {
            continue;
        }
        if (item.customShaderIndex < 0 || static_cast<std::size_t>(item.customShaderIndex) >= customDraws.size()) {
            continue;
        }
        const CustomShaderDrawData& data = customDraws[static_cast<std::size_t>(item.customShaderIndex)];
        const std::optional<BakedShaderProgram> progOpt = m_baker.lookup(data.programId);
        if (!progOpt || progOpt->state != ShaderBakeState::Ready) {
            continue;
        }
        const BakedShaderProgram& prog = *progOpt;

        QRhiTexture* userTex[4] = {};
        QRhiSampler* userSamplers[4] = {};
        std::array<QSize, 4> texSizes{};
        QRhiTexture* backdropTex = nullptr;
        QRhiSampler* backdropSampler = nullptr;
        QRhiTexture* sharedBlurTex = nullptr;
        QRhiSampler* sharedBlurSampler = nullptr;
        resolveSlotTextures(item, data, texLookup, planScale, frameSerial, userTex, userSamplers, texSizes, backdropTex,
                            backdropSampler, sharedBlurTex, sharedBlurSampler);

        const bool isMultipass = (data.bufferCount > 0 || data.bufferFeedback || !prog.bufferShaders.isEmpty());
        if (!isMultipass) {
            if (!uploadBatch) {
                uploadBatch = rhi->nextResourceUpdateBatch();
                if (!uploadBatch) {
                    continue;
                }
            }
            if (static_cast<std::size_t>(m_frameUboCursor) >= m_uboCapacityDraws) {
                continue;
            }
            const std::uint16_t gridN = clampGridSubdivisions(data.gridSubdivisions);
            bool gridUploadedNow = false;
            if (!ensureGridMesh(gridN, uploadBatch, gridUploadedNow)) {
                continue;
            }
            if (gridUploadedNow) {
                batchUsed = true;
            }

            const CustomPipelineKey pipeKey{
                prog.programId, prog.generation, rpFormat, data.blendMode, gridN,
            };
            QRhiGraphicsPipeline* const pipe = ensurePipeline(pipeKey, rpDesc, prog, frameSerial);
            if (!pipe) {
                continue;
            }
            const std::size_t srbSlot = m_frameSrbCursor++;
            if (!ensureSinglePassSrb(srbSlot, userTex, userSamplers, backdropTex, backdropSampler, sharedBlurTex,
                                     sharedBlurSampler, frameSerial)) {
                continue;
            }
            const std::uint32_t uboSlot = m_frameUboCursor++;
            char* const uboDst = m_uboStaging.data() + static_cast<std::size_t>(uboSlot) * m_uboStride;
            const bool backdropBound =
                data.useSharedBlurredBackdrop ? (sharedBlurTex != nullptr) : (backdropTex != nullptr);
            fillSinglePassUbo(data, pointerTrails, item.opacity, outputColor, backdropBound, userTex[0] != nullptr,
                              dateVec, texSizes, audioBars, uboDst);

            PreparedCustomDraw prep;
            prep.drawIndex = drawIdx;
            prep.programId = prog.programId;
            prep.programGeneration = prog.generation;
            prep.gridSubdivisions = gridN;
            prep.blendMode = data.blendMode;
            prep.dstPixels = item.dstPixels;
            prep.uboSlot = uboSlot;
            prep.srbSlot = srbSlot;
            prep.pipeline = pipe;
            prep.isMultipass = false;
            prep.ready = true;
            m_drawIndexToPrepared[drawIdx] = static_cast<std::int32_t>(m_preparedDraws.size());
            m_preparedDraws.push_back(prep);
            anyReady = true;
        } else {
            // Flush pending static/texture uploads before ShaderPass executes its own offscreen buffer passes.
            if (batchUsed && uploadBatch) {
                cb->resourceUpdate(uploadBatch);
                uploadBatch = nullptr;
                batchUsed = false;
            }

            const std::uint64_t plainKey =
                data.instanceKey != 0 ? data.instanceKey : (mixKey64(prog.programId, outputKeyRaw) | (1ULL << 63u));
            // A capture in sRGB must not make the half-float buffers of the same draw on an HDR output again.
            const std::uint64_t baseInstKey = outputColor.isWide ? wideKeyOf(plainKey) : plainKey;
            const std::uint32_t occurrence = m_frameMultipassKeyCounts[baseInstKey]++;
            const std::uint64_t instKey = occurrence == 0
                ? baseInstKey
                : (mixKey64(baseInstKey, static_cast<std::uint64_t>(occurrence)) | (1ULL << 63u));
            MultipassSlot& slot = m_multipassSlots[instKey];
            if (!slot.pass || slot.uniformProfile != data.uniformProfile) {
                if (slot.pass) {
                    m_retiredMultipass.push_back(RetiredMultipass{std::move(slot.pass), frameSerial});
                    slot.extension.reset();
                    slot.pointerExtension.reset();
                    slot.programId = 0;
                    slot.programGeneration = 0;
                }
                slot.uniformProfile = data.uniformProfile;
                if (data.uniformProfile == CustomShaderUniformProfile::Surface) {
                    slot.pass = std::make_unique<PhosphorRendering::ShaderPass>(
                        std::make_unique<PhosphorSurfaceShaders::SurfaceUniformProfile>());
                    slot.extension.reset();
                    slot.pointerExtension.reset();
                } else if (data.uniformProfile == CustomShaderUniformProfile::Pointer) {
                    slot.pass = std::make_unique<PhosphorRendering::ShaderPass>();
                    slot.extension.reset();
                    slot.pointerExtension = std::make_shared<PhosphorPointerShaders::PointerUniformExtension>();
                    slot.pass->setUniformExtension(slot.pointerExtension);
                } else {
                    slot.pass = std::make_unique<PhosphorRendering::ShaderPass>();
                    slot.extension = std::make_shared<PhosphorAnimation::AnimationUniformExtension>();
                    slot.pointerExtension.reset();
                    slot.pass->setUniformExtension(slot.extension);
                }
            }
            if (slot.programId != prog.programId || slot.programGeneration != prog.generation) {
                if (!slot.pass->setBakedShaders(prog.vertexShader, prog.fragmentShader)) {
                    continue;
                }
                if (!slot.pass->setBakedBufferShaders(prog.bufferShaders)) {
                    continue;
                }
                slot.programId = prog.programId;
                slot.programGeneration = prog.generation;
            }
            slot.lastUsedFrame = frameSerial;

            PhosphorRendering::ShaderPass& pass = *slot.pass;
            pass.setBlendMode(data.blendMode == CustomShaderBlendMode::OpaqueReplace
                                  ? PhosphorRendering::ShaderPass::BlendMode::OpaqueReplace
                                  : PhosphorRendering::ShaderPass::BlendMode::PremultipliedAlpha);
            pass.setGridSubdivisions(static_cast<int>(clampGridSubdivisions(data.gridSubdivisions)));
            pass.setBufferFeedback(data.bufferFeedback);
            pass.setBufferScale(data.bufferScale > 0.0f ? static_cast<qreal>(data.bufferScale) : 1.0);
            if (data.bufferScaleCount > 0) {
                QList<qreal> scales;
                const int n = std::min<int>(8, static_cast<int>(data.bufferScaleCount));
                scales.reserve(n);
                for (int s = 0; s < n; ++s) {
                    scales.append(static_cast<qreal>(data.bufferScales[static_cast<std::size_t>(s)]));
                }
                pass.setBufferScales(scales);
            } else {
                pass.setBufferScales(QList<qreal>{});
            }
            // Else the buffer passes cut off the highlights.
            pass.setHalfFloatBuffers(data.halfFloatBuffers || outputColor.isWide);
            pass.setOutputColor(outputColor.isLinear, outputColor.peak, outputColor.matrix);
            pass.setTime(static_cast<double>(data.time));
            pass.setTimeDelta(data.timeDelta);
            pass.setFrame(data.frame);
            const float resW = std::max(1.0f, data.resolution[0]);
            const float resH = std::max(1.0f, data.resolution[1]);
            pass.setResolution(resW, resH);
            pass.setMousePosition(QPointF(data.mouse[0], data.mouse[1]));
            pass.setIsReversed(data.isReversed);
            pass.setLegSeed(data.legSeed);
            pass.setSurfaceOpacity(data.surfaceOpacity);
            pass.setSurfaceScale(data.surfaceScale > 0.01f ? data.surfaceScale : static_cast<float>(planScale));
            const bool focusedBool =
                (data.surfaceFocusedAmount >= 0.0f) ? (data.surfaceFocusedAmount >= 0.5f) : data.surfaceFocused;
            pass.setSurfaceFocused(focusedBool);
            pass.setSurfaceSize(resW, resH);
            pass.setSurfaceFrameTopLeft(data.surfaceFrameTopLeft[0], data.surfaceFrameTopLeft[1]);
            pass.setSurfaceFrameSize(data.surfaceFrameSize[0] >= 1.0f ? data.surfaceFrameSize[0] : resW,
                                     data.surfaceFrameSize[1] >= 1.0f ? data.surfaceFrameSize[1] : resH);
            pass.setBackdropRect(data.backdropRect[0], data.backdropRect[1], data.backdropRect[2],
                                 data.backdropRect[3]);
            for (int i = 0; i < 8; ++i) {
                const auto& p = data.customParams[static_cast<std::size_t>(i)];
                pass.setCustomParams(i, QVector4D(p[0], p[1], p[2], p[3]));
            }
            for (int i = 0; i < 16; ++i) {
                const auto& c = data.customColors[static_cast<std::size_t>(i)];
                pass.setCustomColor(i,
                                    QColor::fromRgbF(clampUnitChannel(c[0]), clampUnitChannel(c[1]),
                                                     clampUnitChannel(c[2]), clampUnitChannel(c[3])));
            }
            if (data.needsAudio) {
                pass.setAudioSpectrum(m_audioSpectrum);
            } else {
                pass.setAudioSpectrum({});
            }
            for (int i = 0; i < 4; ++i) {
                if (userTex[i]) {
                    pass.setExternalUserTexture(i, userTex[i], userSamplers[i]);
                    slot.boundUserTex[static_cast<std::size_t>(i)] = userTex[i];
                } else {
                    pass.clearExternalUserTexture(i);
                    slot.boundUserTex[static_cast<std::size_t>(i)] = nullptr;
                }
            }
            if (backdropTex) {
                pass.setExternalBackdropTexture(backdropTex, backdropSampler);
                slot.boundBackdropTex = backdropTex;
            } else {
                pass.clearExternalBackdropTexture();
                slot.boundBackdropTex = nullptr;
            }

            if (slot.extension) {
                slot.extension->setISurfaceScreenPos(QVector4D(data.surfaceScreenPos[0], data.surfaceScreenPos[1],
                                                               data.surfaceScreenPos[2], data.surfaceScreenPos[3]));
                slot.extension->setIAnchorSize(QSizeF(data.anchorSize[0], data.anchorSize[1]));
                slot.extension->setIAnchorPosInFbo(QPointF(data.anchorPosInFbo[0], data.anchorPosInFbo[1]));
                slot.extension->setIAnchorRectInTexture(
                    QVector4D(data.anchorRectInTexture[0], data.anchorRectInTexture[1], data.anchorRectInTexture[2],
                              data.anchorRectInTexture[3]));
                slot.extension->setILayerRectInTexture(QVector4D(data.layerRectInTexture[0], data.layerRectInTexture[1],
                                                                 data.layerRectInTexture[2],
                                                                 data.layerRectInTexture[3]));
                slot.extension->setIOldAnchorRectInTexture(
                    QVector4D(data.oldAnchorRectInTexture[0], data.oldAnchorRectInTexture[1],
                              data.oldAnchorRectInTexture[2], data.oldAnchorRectInTexture[3]));
                slot.extension->setISwitchDelta(
                    QVector4D(data.switchDelta[0], data.switchDelta[1], data.switchDelta[2], data.switchDelta[3]));
                slot.extension->setIStripMotion(
                    QVector4D(data.stripMotion[0], data.stripMotion[1], data.stripMotion[2], data.stripMotion[3]));
                slot.extension->setIStripRect(
                    QVector4D(data.stripRect[0], data.stripRect[1], data.stripRect[2], data.stripRect[3]));
                slot.extension->setIStripAxis(QVector2D(data.stripAxis[0], data.stripAxis[1]));
                slot.extension->setIFromRect(
                    QVector4D(data.fromRect[0], data.fromRect[1], data.fromRect[2], data.fromRect[3]));
                slot.extension->setIToRect(QVector4D(data.toRect[0], data.toRect[1], data.toRect[2], data.toRect[3]));
                slot.extension->setIOldWindowOpacity(data.oldWindowOpacity);
                slot.extension->setIHasOldWindow(data.hasOldWindow);
                slot.extension->setIIconRect(
                    QVector4D(data.iconRect[0], data.iconRect[1], data.iconRect[2], data.iconRect[3]));
                QVector<QVector2D> trailVec;
                trailVec.reserve(16);
                QVector<QVector2D> meshVec;
                meshVec.reserve(16);
                for (int i = 0; i < 16; ++i) {
                    const auto& tp = data.moveTrail[static_cast<std::size_t>(i)];
                    const auto& mp = data.moveMesh[static_cast<std::size_t>(i)];
                    trailVec.append(QVector2D(tp[0], tp[1]));
                    meshVec.append(QVector2D(mp[0], mp[1]));
                }
                slot.extension->setIMoveTrail(trailVec);
                slot.extension->setIMoveMesh(meshVec);
                slot.extension->setIWindowOpacity(data.windowOpacity);
                slot.extension->setIHasSurfaceLayer(data.hasSurfaceLayer);
                slot.extension->setIOutputLinearColor(outputColor.isLinear);
                slot.extension->setIOutputPeak(outputColor.peak);
                slot.extension->setIOutputColorMatrix(outputColor.matrix);
            }

            if (slot.pointerExtension) {
                PhosphorPointerShaders::PointerFrameState fs;
                if (data.pointerTrailIndex >= 0
                    && static_cast<std::size_t>(data.pointerTrailIndex) < pointerTrails.size()) {
                    const PointerTrailDrawData& pt = pointerTrails[static_cast<std::size_t>(data.pointerTrailIndex)];
                    fs.velocity = QVector2D(pt.velocity[0], pt.velocity[1]);
                    fs.filteredSpeed = static_cast<double>(pt.velocity[3]);
                    fs.pressPos = QPointF(pt.press[0], pt.press[1]);
                    fs.pressSecondsSince = static_cast<double>(pt.press[2]);
                    fs.pressButton = static_cast<int>(std::lround(pt.press[3]));
                    fs.releasePos = QPointF(pt.release[0], pt.release[1]);
                    fs.releaseSecondsSince = static_cast<double>(pt.release[2]);
                    fs.releaseButton = static_cast<int>(std::lround(pt.release[3]));
                    fs.buttons = static_cast<int>(std::lround(pt.state[0]));
                    fs.idleSeconds = static_cast<double>(pt.state[1]);
                    fs.scale = static_cast<double>(pt.state[2] > 0.0f ? pt.state[2] : 1.0f);
                    fs.trailCount = std::clamp(static_cast<int>(std::lround(pt.state[3])), 0,
                                               PhosphorPointerShaders::PointerShaderContract::kMaxTrailPoints);
                    fs.cursorRect = QRectF(pt.cursorRect[0], pt.cursorRect[1], pt.cursorRect[2], pt.cursorRect[3]);
                    fs.hasSprite = pt.hasSprite && (userTex[0] != nullptr);
                    fs.pressSeed = pt.flags[2];
                    fs.releaseSeed = pt.flags[3];
                    for (int i = 0; i < fs.trailCount; ++i) {
                        const auto& tp = pt.trail[static_cast<std::size_t>(i)];
                        fs.trail[static_cast<std::size_t>(i)] = QVector4D(tp[0], tp[1], tp[2], tp[3]);
                    }
                    slot.pointerExtension->setReachLogicalPx(static_cast<double>(pt.reachLogicalPx));
                }
                slot.pointerExtension->apply(fs);
                slot.pointerExtension->setOutputColor(outputColor.isLinear, outputColor.peak, outputColor.matrix);
            }

            const QRectF passRect(item.dstPixels.x, item.dstPixels.y, item.dstPixels.width, item.dstPixels.height);
            pass.prepare(rhi, cb, rt, passRect, item.opacity);
            if (!pass.isReadyToRender()) {
                continue;
            }

            PreparedCustomDraw prep;
            prep.drawIndex = drawIdx;
            prep.programId = prog.programId;
            prep.programGeneration = prog.generation;
            prep.instanceKey = instKey;
            prep.gridSubdivisions = clampGridSubdivisions(data.gridSubdivisions);
            prep.blendMode = data.blendMode;
            prep.dstPixels = item.dstPixels;
            prep.isMultipass = true;
            prep.ready = true;
            m_drawIndexToPrepared[drawIdx] = static_cast<std::int32_t>(m_preparedDraws.size());
            m_preparedDraws.push_back(prep);
            anyReady = true;
        }
    }

    const std::uint32_t uploadedSlots = m_frameUboCursor - startUboSlot;
    if (uploadedSlots > 0) {
        if (!uploadBatch) {
            uploadBatch = rhi->nextResourceUpdateBatch();
        }
        if (uploadBatch) {
            const std::size_t byteOffset = static_cast<std::size_t>(startUboSlot) * m_uboStride;
            const quint32 byteSize = static_cast<quint32>(uploadedSlots * m_uboStride);
            uploadBatch->updateDynamicBuffer(m_ubo.get(), static_cast<quint32>(byteOffset), byteSize,
                                             m_uboStaging.data() + byteOffset);
            batchUsed = true;
        } else {
            // Without a UBO upload batch, skip emitting single-pass draws that would read stale bytes.
            for (PreparedCustomDraw& prep : m_preparedDraws) {
                if (!prep.isMultipass) {
                    prep.ready = false;
                }
            }
        }
    }

    if (uploadBatch) {
        if (batchUsed) {
            cb->resourceUpdate(uploadBatch);
        } else {
            uploadBatch->release();
        }
    }
    return anyReady;
}

bool CustomShaderRenderer::emitCustomDraw(std::size_t drawIndex, QRhiCommandBuffer* cb, QRhiRenderTarget* rt,
                                          QRhiRenderPassDescriptor* rpDesc, std::int32_t targetPixelW,
                                          std::int32_t targetPixelH, const RectI& scissorPx)
{
    PHOSPHOR_ZONE_SCOPED_N("CustomShaderRenderer::emitCustomDraw");
    if (!m_device || !m_device->rhi() || !cb || !rt || !rpDesc || drawIndex >= m_drawIndexToPrepared.size()) {
        return false;
    }
    const std::int32_t prepIdx = m_drawIndexToPrepared[drawIndex];
    if (prepIdx < 0 || static_cast<std::size_t>(prepIdx) >= m_preparedDraws.size()) {
        return false;
    }
    const PreparedCustomDraw& prep = m_preparedDraws[static_cast<std::size_t>(prepIdx)];
    if (!prep.ready || prep.dstPixels.isEmpty()) {
        return false;
    }

    const RectI clipped = prep.dstPixels.intersected(scissorPx);
    if (clipped.isEmpty()) {
        return false;
    }
    if (prep.isMultipass) {
        const auto it = m_multipassSlots.find(prep.instanceKey);
        if (it == m_multipassSlots.end() || !it->second.pass || !it->second.pass->isReadyToRender()) {
            return false;
        }
        const PhosphorRendering::DrawViewport vp =
            toDrawViewport(prep.dstPixels, scissorPx, targetPixelW, targetPixelH);
        if (vp.scissor.isEmpty() || vp.viewport.isEmpty()) {
            return false;
        }
        it->second.pass->render(cb, rt, vp);
        return true;
    }

    if (!prep.pipeline) {
        return false;
    }
    const auto git = m_gridMeshes.find(prep.gridSubdivisions);
    if (git == m_gridMeshes.end() || !git->second.uploaded || !git->second.vbo || !git->second.ibo) {
        return false;
    }
    if (prep.srbSlot >= m_srbPool.size() || !m_srbPool[prep.srbSlot].srb) {
        return false;
    }

    // QRhiViewport and QRhiScissor always use bottom-left Y-up coordinates across all backends.
    const float vpX = static_cast<float>(prep.dstPixels.x);
    const float vpY = static_cast<float>(targetPixelH - (prep.dstPixels.y + prep.dstPixels.height));
    const float vpW = static_cast<float>(prep.dstPixels.width);
    const float vpH = static_cast<float>(prep.dstPixels.height);

    const std::int32_t clampedX0 = std::clamp<std::int32_t>(clipped.x, 0, targetPixelW);
    const std::int32_t clampedY0 = std::clamp<std::int32_t>(clipped.y, 0, targetPixelH);
    const std::int32_t clampedX1 = std::clamp<std::int32_t>(clipped.x + clipped.width, clampedX0, targetPixelW);
    const std::int32_t clampedY1 = std::clamp<std::int32_t>(clipped.y + clipped.height, clampedY0, targetPixelH);
    const std::int32_t scW = clampedX1 - clampedX0;
    const std::int32_t scH = clampedY1 - clampedY0;
    if (scW <= 0 || scH <= 0) {
        return false;
    }
    const std::int32_t scX = clampedX0;
    const std::int32_t scY = targetPixelH - clampedY1;

    const QRhiCommandBuffer::DynamicOffset dynOff(0, prep.uboSlot * m_uboStride);
    cb->setGraphicsPipeline(prep.pipeline);
    cb->setViewport(QRhiViewport(vpX, vpY, vpW, vpH));
    cb->setScissor(QRhiScissor(scX, scY, scW, scH));
    cb->setShaderResources(m_srbPool[prep.srbSlot].srb.get(), 1, &dynOff);
    const QRhiCommandBuffer::VertexInput vbufBinding(git->second.vbo.get(), 0);
    cb->setVertexInput(0, 1, &vbufBinding, git->second.ibo.get(), 0, QRhiCommandBuffer::IndexUInt16);
    cb->drawIndexed(git->second.indexCount);
    return true;
}

void CustomShaderRenderer::releaseInstance(std::uint64_t instanceKey)
{
    for (const std::uint64_t key : {instanceKey, wideKeyOf(instanceKey)}) {
        const auto it = m_multipassSlots.find(key);
        if (it == m_multipassSlots.end()) {
            continue;
        }
        if (it->second.pass) {
            if (m_device && it->second.lastUsedFrame > m_device->completedGpuFrameSerial()) {
                m_retiredMultipass.push_back(RetiredMultipass{std::move(it->second.pass), it->second.lastUsedFrame});
            } else {
                it->second.pass->releaseResources();
            }
        }
        m_multipassSlots.erase(it);
    }
}

} // namespace Phosphor
