// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <gpu/Renderer.h>
#include <gpu/PixelReadback.h>

#include <core/Compositor.h>
#include <core/DecorationStyle.h>

#include <QFile>
#include <QLoggingCategory>
#include <QScopeGuard>

#include <wayland-server-core.h>
#include <wayland-server-protocol.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <limits>

namespace Phosphor {

namespace {

Q_LOGGING_CATEGORY(lcPhosphorRenderer, "phosphor.gpu.renderer")

[[nodiscard]] float srgbToLinearScalar(float c) noexcept
{
    c = std::clamp(c, 0.0f, 1.0f);
    return (c <= 0.04045f) ? (c / 12.92f) : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

[[nodiscard]] float linearToSrgbScalar(float c) noexcept
{
    c = std::clamp(c, 0.0f, 1.0f);
    return (c <= 0.0031308f) ? (c * 12.92f) : (1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f);
}

/// What a pack that draws into a target must know about it.
[[nodiscard]] PackOutputColor packOutputColor(const TargetColors& target) noexcept
{
    PackOutputColor color;
    color.isLinear = target.isLinear();
    color.isWide = target.isWide();
    color.peak = target.peak();
    if (target.isLinear()) {
        color.matrix =
            computePrimariesMatrixStd140(namedPrimariesCoords(ColorPrimaries::Srgb), target.output.primariesCoords);
    }
    return color;
}

[[nodiscard]] std::array<float, 4> convertSolidColorForOutput(const QuadDrawItem& item,
                                                              const TargetColors& target) noexcept
{
    const bool effectiveHdr = target.isWide();
    std::array<float, 4> rgba = item.colorRgba;
    const float a = std::clamp(rgba[3], 0.0f, 1.0f);
    if (a <= 1e-6f) {
        return {0.0f, 0.0f, 0.0f, 0.0f};
    }

    const ColorImageDescription srcDesc =
        item.hasColorDescription ? item.colorDescription : makeDefaultSdrImageDescription(80.0f, 1);
    const float srcRef = std::max(srcDesc.referenceLuminanceNits, 1.0f);
    const float dispScale = std::max(srcDesc.maxLuminanceNits, 1.0f) / srcRef;
    const float dstRef = std::max(target.sdrBrightnessNits, 1.0f);
    const float dstMax = effectiveHdr ? std::max(target.output.maxLuminanceNits, dstRef) : dstRef;
    const float dstPeakRel = effectiveHdr ? std::max(dstMax / dstRef, 1.0f) : 1.0f;

    auto decodeCh = [&](float v) noexcept -> float {
        if (!std::isfinite(v)) {
            return 0.0f;
        }
        switch (srcDesc.transfer) {
        case TransferFunction::Srgb:
        case TransferFunction::CompoundPower24:
            return srgbToLinearScalar(v) * dispScale;
        case TransferFunction::ExtLinear:
            if (srcDesc.isWindowsScRgb) {
                return (v * 80.0f) / (effectiveHdr ? dstRef : srcRef);
            }
            return v * dispScale;
        case TransferFunction::Gamma22:
            return std::copysign(std::pow(std::min(std::abs(v), 100.0f), 2.2f), v) * dispScale;
        case TransferFunction::Gamma28:
            return std::copysign(std::pow(std::min(std::abs(v), 100.0f), 2.8f), v) * dispScale;
        case TransferFunction::Bt1886:
            return std::pow(std::clamp(v, 0.0f, 100.0f), 2.4f) * dispScale;
        case TransferFunction::St2084Pq: {
            constexpr float kM1 = 0.1593017578125f;
            constexpr float kM2 = 78.84375f;
            constexpr float kC1 = 0.8359375f;
            constexpr float kC2 = 18.8515625f;
            constexpr float kC3 = 18.6875f;
            const float p = std::pow(std::clamp(v, 0.0f, 1.0f), 1.0f / kM2);
            const float num = std::max(p - kC1, 0.0f);
            const float den = std::max(kC2 - kC3 * p, 1e-6f);
            const float denom = (srcDesc.isWindowsBt2100 && effectiveHdr) ? dstRef : srcRef;
            return (10000.0f * std::pow(num / den, 1.0f / kM1)) / denom;
        }
        case TransferFunction::ExtSrgb: {
            const float ax = std::min(std::abs(v), 100.0f);
            const float lin = (ax <= 0.04045f) ? (ax / 12.92f) : std::pow((ax + 0.055f) / 1.055f, 2.4f);
            return std::copysign(lin, v) * dispScale;
        }
        case TransferFunction::CustomPower: {
            const float expVal = std::clamp(srcDesc.customPower, 1.0f, 10.0f);
            return std::copysign(std::pow(std::min(std::abs(v), 10.0f), expVal), v) * dispScale;
        }
        case TransferFunction::Hlg:
        default:
            return srgbToLinearScalar(v) * dispScale;
        }
    };

    auto decodeRgb = [&](float rIn, float gIn, float bIn) noexcept -> std::array<float, 3> {
        if (srcDesc.transfer == TransferFunction::Hlg) {
            auto hlgInv = [](float e) noexcept {
                const float c = std::isfinite(e) ? std::clamp(e, 0.0f, 1.0f) : 0.0f;
                return (c <= 0.5f) ? ((c * c) / 3.0f)
                                   : ((std::exp((c - 0.55991073f) / 0.17883277f) + 0.28466892f) / 12.0f);
            };
            const float sr = hlgInv(rIn);
            const float sg = hlgInv(gIn);
            const float sb = hlgInv(bIn);
            const float ys = std::max(0.2627f * sr + 0.6780f * sg + 0.0593f * sb, 1e-6f);
            const float scale = (1000.0f * std::pow(ys, 0.2f)) / srcRef;
            return {sr * scale, sg * scale, sb * scale};
        }
        return {decodeCh(rIn), decodeCh(gIn), decodeCh(bIn)};
    };

    const float invA = 1.0f / a;
    std::array<float, 3> lin{0.0f, 0.0f, 0.0f};
    if (item.colorRepresentation.alphaMode == AlphaMode::PremultipliedElectrical) {
        lin = decodeRgb(rgba[0] * invA, rgba[1] * invA, rgba[2] * invA);
    } else if (item.colorRepresentation.alphaMode == AlphaMode::PremultipliedOptical) {
        lin = decodeRgb(rgba[0], rgba[1], rgba[2]);
        lin[0] *= invA;
        lin[1] *= invA;
        lin[2] *= invA;
    } else {
        lin = decodeRgb(rgba[0], rgba[1], rgba[2]);
    }

    const ColorPrimariesCoords dstPrim =
        effectiveHdr ? target.output.primariesCoords : namedPrimariesCoords(ColorPrimaries::Srgb);
    const bool adaptWhitePoint =
        (item.renderIntent != RenderIntent::Absolute && item.renderIntent != RenderIntent::AbsoluteNoAdaptation);
    const std::array<float, 12> m = computePrimariesMatrixStd140(srcDesc.primariesCoords, dstPrim, adaptWhitePoint);
    float r = std::max(0.0f, m[0] * lin[0] + m[4] * lin[1] + m[8] * lin[2]);
    float g = std::max(0.0f, m[1] * lin[0] + m[5] * lin[1] + m[9] * lin[2]);
    float b = std::max(0.0f, m[2] * lin[0] + m[6] * lin[1] + m[10] * lin[2]);

    const float peakNits = (srcDesc.hasMasteringDisplay && srcDesc.masteringMaxLuminanceNits > 0.0f)
        ? srcDesc.masteringMaxLuminanceNits
        : srcDesc.maxLuminanceNits;
    const bool windowsAbsHdr = srcDesc.isWindowsScRgb || srcDesc.isWindowsBt2100;
    const float srcPeakRel = (windowsAbsHdr && effectiveHdr)
        ? std::max(peakNits / dstRef, 1.0f)
        : (srcDesc.isHdr() ? std::max(peakNits / srcRef, 1.0f) : 1.0f);
    if (srcPeakRel > dstPeakRel * 1.01f) {
        const float y =
            effectiveHdr ? (0.2627f * r + 0.6780f * g + 0.0593f * b) : (0.2126f * r + 0.7152f * g + 0.0722f * b);
        if (item.renderIntent == RenderIntent::Relative || item.renderIntent == RenderIntent::Absolute
            || item.renderIntent == RenderIntent::AbsoluteNoAdaptation) {
            if (y > dstPeakRel && y > 1e-6f) {
                const float s = dstPeakRel / y;
                r *= s;
                g *= s;
                b *= s;
            }
        } else {
            const float knee = (dstPeakRel <= 1.05f) ? 0.5f : (0.75f * dstPeakRel);
            if (y > knee && y > 1e-6f) {
                const float span = std::max(dstPeakRel - knee, 1e-4f);
                const float excess = y - knee;
                const float mappedY = knee + span * (1.0f - span / (excess + span));
                const float s = mappedY / y;
                r *= s;
                g *= s;
                b *= s;
            }
        }
    }

    if (target.encoding == PassColors::ExtendedSrgb) {
        const std::array<float, 12> encode =
            computePrimariesMatrixStd140(dstPrim, namedPrimariesCoords(ColorPrimaries::Srgb));
        const auto channel = [&](std::size_t row) {
            const float linear = encode[row] * r + encode[4 + row] * g + encode[8 + row] * b;
            const float c = std::min(std::abs(linear), 65504.0f);
            const float encoded = c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
            return std::copysign(encoded, linear) * a;
        };
        return {channel(0), channel(1), channel(2), a};
    }
    if (effectiveHdr) {
        return {std::clamp(r, 0.0f, 65504.0f) * a, std::clamp(g, 0.0f, 65504.0f) * a, std::clamp(b, 0.0f, 65504.0f) * a,
                a};
    }
    return {linearToSrgbScalar(r) * a, linearToSrgbScalar(g) * a, linearToSrgbScalar(b) * a, a};
}

/// @p rgba, a premultiplied sRGB color, as the values that @p target holds.
[[nodiscard]] std::array<float, 4> colorInTarget(const std::array<float, 4>& rgba, const TargetColors& target) noexcept
{
    if (!target.isLinear()) {
        return rgba;
    }
    QuadDrawItem item;
    item.colorRgba = rgba;
    return convertSolidColorForOutput(item, target);
}

/// The color that a pass of the scene starts with. Nothing shows through it.
[[nodiscard]] QColor backgroundIn(const std::array<float, 4>& bg, const TargetColors& target) noexcept
{
    const std::array<float, 4> c = colorInTarget({bg[0], bg[1], bg[2], 1.0f}, target);
    return QColor::fromRgbF(c[0], c[1], c[2], 1.0f);
}

/// True if the pixels of a draw need a conversion before they can go into @p target. @p source is what the picture of
/// another pass or of a cache holds. Without one, the pixels are what @p item says.
[[nodiscard]] bool needsColorShader(const QuadDrawItem& item, const ColorImageDescription* source,
                                    const TargetColors& target)
{
    if (source) {
        return !target.takesUnchanged(source);
    }
    return target.isLinear() || hasWideColors(item)
        || item.colorRepresentation.alphaMode != AlphaMode::PremultipliedElectrical;
}

/// How the pixels of the buffer of a client differ from premultiplied RGBA.
[[nodiscard]] QuadFormatFlags clientFormatFlags(const CommittedSurfaceHot& committed) noexcept
{
    QuadFormatFlags flags = QuadFormatFlags::None;
    if (committed.isShm) {
        if (committed.shmFormat == WL_SHM_FORMAT_XRGB8888 || committed.shmFormat == WL_SHM_FORMAT_XBGR8888) {
            flags = flags | QuadFormatFlags::IgnoreAlpha;
        }
    } else if (committed.isDmabuf) {
        if (isDrmFormatOpaque(committed.drmFormat)) {
            flags = flags | QuadFormatFlags::IgnoreAlpha;
        }
        if (isSwizzled10BitDrmFormat(committed.drmFormat)) {
            flags = flags | QuadFormatFlags::SwizzleRB;
        }
        if ((committed.dmabufFlags & kDmabufFlagYInvert) != 0) {
            flags = flags | QuadFormatFlags::YInvert;
        }
    }
    return flags;
}

[[nodiscard]] bool hasEightBitChannels(QRhiTexture::Format format) noexcept
{
    return format == QRhiTexture::RGBA8 || format == QRhiTexture::BGRA8 || format == QRhiTexture::R8
        || format == QRhiTexture::RG8;
}

[[nodiscard]] bool hasRoundedCorners(const std::array<std::uint16_t, 4>& radii) noexcept
{
    return radii[0] != 0 || radii[1] != 0 || radii[2] != 0 || radii[3] != 0;
}

[[nodiscard]] std::uint32_t alignUp(std::uint32_t value, std::uint32_t alignment) noexcept
{
    if (alignment <= 1) {
        return value;
    }
    return ((value + alignment - 1) / alignment) * alignment;
}

[[nodiscard]] QShader loadQsbShader(const QString& resourcePath)
{
    QFile file(resourcePath);
    if (!file.open(QIODevice::ReadOnly)) {
        qCWarning(lcPhosphorRenderer) << "Failed to open baked shader:" << resourcePath;
        return {};
    }
    return QShader::fromSerialized(file.readAll());
}

[[nodiscard]] RectI clampToTarget(const RectI& rect, std::int32_t width, std::int32_t height) noexcept
{
    return rect.intersected(RectI{0, 0, width, height});
}

/// The part of @p area that the draw can change. See QuadDrawItem::cropPixels.
[[nodiscard]] RectI croppedTo(const QuadDrawItem& item, const RectI& area) noexcept
{
    return item.cropPixels.isEmpty() ? area : area.intersected(item.cropPixels);
}

/// The smallest rect around the pixels of an RGBA8888 image that are not fully transparent.
[[nodiscard]] RectI visibleBounds(const QImage& image)
{
    RectI bounds;
    for (int y = 0; y < image.height(); ++y) {
        const auto* const line = image.constScanLine(y);
        int first = 0;
        int end = image.width();
        while (first < end && line[first * 4 + 3] == 0) {
            ++first;
        }
        while (end > first && line[end * 4 - 1] == 0) {
            --end;
        }
        bounds = bounds.united(RectI{first, y, end - first, end > first ? 1 : 0});
    }
    return bounds;
}

[[nodiscard]] QRhiScissor toRhiScissor(const RectI& topLeftRect, std::int32_t rtHeight) noexcept
{
    // Qt RHI scissor coordinates use bottom-left origin; QRhiVulkan converts to top-left.
    const int yBottom = rtHeight - (topLeftRect.y + topLeftRect.height);
    return QRhiScissor(topLeftRect.x, yBottom, topLeftRect.width, topLeftRect.height);
}

constexpr float kUnitQuadVertices[8] = {
    0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f,
};

constexpr int kWobblyGridDivs = 12;
/// A pooled target that no frame used for this long is retired on a tick that renders nothing.
constexpr std::uint32_t kPoolIdleExpireMs = 2000;

[[nodiscard]] std::vector<float> buildWobblyGridVertices()
{
    std::vector<float> verts;
    verts.reserve(static_cast<std::size_t>(kWobblyGridDivs * kWobblyGridDivs * 6 * 2));
    const float inv = 1.0f / static_cast<float>(kWobblyGridDivs);
    for (int gy = 0; gy < kWobblyGridDivs; ++gy) {
        const float v0 = static_cast<float>(gy) * inv;
        const float v1 = static_cast<float>(gy + 1) * inv;
        for (int gx = 0; gx < kWobblyGridDivs; ++gx) {
            const float u0 = static_cast<float>(gx) * inv;
            const float u1 = static_cast<float>(gx + 1) * inv;
            // Two triangles per cell.
            verts.push_back(u0);
            verts.push_back(v0);
            verts.push_back(u1);
            verts.push_back(v0);
            verts.push_back(u0);
            verts.push_back(v1);

            verts.push_back(u1);
            verts.push_back(v0);
            verts.push_back(u1);
            verts.push_back(v1);
            verts.push_back(u0);
            verts.push_back(v1);
        }
    }
    return verts;
}

/// The error of a recording that a lost GPU device ended.
QString deviceLostReason()
{
    return QStringLiteral("the GPU device was lost");
}

} // namespace

Renderer::~Renderer()
{
    shutdown();
}

bool Renderer::loadShaders()
{
    m_quadVert = loadQsbShader(QStringLiteral(":/phosphor/shaders/quad.vert.qsb"));
    m_quadFrag = loadQsbShader(QStringLiteral(":/phosphor/shaders/quad.frag.qsb"));
    m_solidVert = loadQsbShader(QStringLiteral(":/phosphor/shaders/solid.vert.qsb"));
    m_solidFrag = loadQsbShader(QStringLiteral(":/phosphor/shaders/solid.frag.qsb"));
    m_gammaFrag = loadQsbShader(QStringLiteral(":/phosphor/shaders/gamma.frag.qsb"));
    m_boxShadowFrag = loadQsbShader(QStringLiteral(":/phosphor/shaders/box_shadow.frag.qsb"));
    m_kawaseDownFrag = loadQsbShader(QStringLiteral(":/phosphor/shaders/kawase_down.frag.qsb"));
    m_kawaseUpFrag = loadQsbShader(QStringLiteral(":/phosphor/shaders/kawase_up.frag.qsb"));
    m_blurCompositeFrag = loadQsbShader(QStringLiteral(":/phosphor/shaders/blur_composite.frag.qsb"));
    m_wobblyVert = loadQsbShader(QStringLiteral(":/phosphor/shaders/wobbly.vert.qsb"));
    m_wobblyFrag = loadQsbShader(QStringLiteral(":/phosphor/shaders/wobbly.frag.qsb"));
    m_colorQuadFrag = loadQsbShader(QStringLiteral(":/phosphor/shaders/color_quad.frag.qsb"));
    m_hdrEncodeFrag = loadQsbShader(QStringLiteral(":/phosphor/shaders/hdr_encode.frag.qsb"));
    m_yuvQuadFrag = loadQsbShader(QStringLiteral(":/phosphor/shaders/yuv_quad.frag.qsb"));
    m_accessibilityZoomFrag = loadQsbShader(QStringLiteral(":/phosphor/shaders/accessibility_zoom.frag.qsb"));
    m_quad3dVert = loadQsbShader(QStringLiteral(":/phosphor/shaders/quad3d.vert.qsb"));
    m_quad3dFrag = loadQsbShader(QStringLiteral(":/phosphor/shaders/quad3d.frag.qsb"));
    return m_quadVert.isValid() && m_quadFrag.isValid() && m_solidVert.isValid() && m_solidFrag.isValid()
        && m_gammaFrag.isValid() && m_boxShadowFrag.isValid() && m_kawaseDownFrag.isValid() && m_kawaseUpFrag.isValid()
        && m_blurCompositeFrag.isValid() && m_wobblyVert.isValid() && m_wobblyFrag.isValid()
        && m_colorQuadFrag.isValid() && m_hdrEncodeFrag.isValid() && m_yuvQuadFrag.isValid()
        && m_accessibilityZoomFrag.isValid() && m_quad3dVert.isValid() && m_quad3dFrag.isValid();
}

std::size_t Renderer::activeDepthAttachmentCount() const noexcept
{
    std::size_t count = m_rtPool.depthAttachmentCount();
    for (const auto& [outId, sc] : m_swapchains) {
        if (sc) {
            count += sc->activeDepthAttachmentCount();
        }
    }
    return count;
}

bool Renderer::init(GpuDevice* device)
{
    shutdown();
    if (!device || !device->isValid() || !device->rhi()) {
        return false;
    }

    m_device = device;
    QRhi* rhi = m_device->rhi();

    if (!loadShaders()) {
        shutdown();
        return false;
    }

    const std::size_t maxUboSize = std::max(
        {sizeof(QuadParamsStd140), sizeof(WobblyParamsStd140), sizeof(ColorParamsStd140), sizeof(Quad3DParamsStd140)});
    m_uboStride =
        alignUp(static_cast<std::uint32_t>(maxUboSize), static_cast<std::uint32_t>(std::max(1, rhi->ubufAlignment())));

    m_quadVbo.reset(rhi->newBuffer(QRhiBuffer::Immutable, QRhiBuffer::VertexBuffer, sizeof(kUnitQuadVertices)));
    if (!m_quadVbo || !m_quadVbo->create()) {
        shutdown();
        return false;
    }

    m_wobblyVertexCount = static_cast<std::uint32_t>(kWobblyGridDivs * kWobblyGridDivs * 6);
    m_wobblyVbo.reset(rhi->newBuffer(QRhiBuffer::Immutable, QRhiBuffer::VertexBuffer,
                                     static_cast<quint32>(m_wobblyVertexCount * 2 * sizeof(float))));
    if (!m_wobblyVbo || !m_wobblyVbo->create()) {
        shutdown();
        return false;
    }

    m_whiteFallbackTex.reset(rhi->newTexture(QRhiTexture::RGBA8, QSize(1, 1), 1, {}));
    if (!m_whiteFallbackTex || !m_whiteFallbackTex->create()) {
        shutdown();
        return false;
    }

    m_sampler.reset(rhi->newSampler(QRhiSampler::Linear, QRhiSampler::Linear, QRhiSampler::None,
                                    QRhiSampler::ClampToEdge, QRhiSampler::ClampToEdge));
    if (!m_sampler || !m_sampler->create()) {
        shutdown();
        return false;
    }

    m_nearestSampler.reset(rhi->newSampler(QRhiSampler::Nearest, QRhiSampler::Nearest, QRhiSampler::None,
                                           QRhiSampler::ClampToEdge, QRhiSampler::ClampToEdge));
    if (!m_nearestSampler || !m_nearestSampler->create()) {
        shutdown();
        return false;
    }

    const auto uboStages = QRhiShaderResourceBinding::VertexStage | QRhiShaderResourceBinding::FragmentStage;

    // Layout SRBs define descriptor set layouts for cached graphics pipelines.
    m_solidLayoutSrb.reset(rhi->newShaderResourceBindings());
    m_solidLayoutSrb->setBindings({
        QRhiShaderResourceBinding::uniformBufferWithDynamicOffset(0, uboStages, nullptr, sizeof(QuadParamsStd140)),
    });
    if (!m_solidLayoutSrb->create()) {
        shutdown();
        return false;
    }

    m_texturedLayoutSrb.reset(rhi->newShaderResourceBindings());
    m_texturedLayoutSrb->setBindings({
        QRhiShaderResourceBinding::uniformBufferWithDynamicOffset(0, uboStages, nullptr, sizeof(ColorParamsStd140)),
        QRhiShaderResourceBinding::sampledTexture(1, QRhiShaderResourceBinding::FragmentStage, nullptr, nullptr),
    });
    if (!m_texturedLayoutSrb->create()) {
        shutdown();
        return false;
    }

    m_gammaLayoutSrb.reset(rhi->newShaderResourceBindings());
    m_gammaLayoutSrb->setBindings({
        QRhiShaderResourceBinding::uniformBufferWithDynamicOffset(0, uboStages, nullptr, sizeof(QuadParamsStd140)),
        QRhiShaderResourceBinding::sampledTexture(1, QRhiShaderResourceBinding::FragmentStage, nullptr, nullptr),
        QRhiShaderResourceBinding::sampledTexture(2, QRhiShaderResourceBinding::FragmentStage, nullptr, nullptr),
    });
    if (!m_gammaLayoutSrb->create()) {
        shutdown();
        return false;
    }

    m_blurCompositeLayoutSrb.reset(rhi->newShaderResourceBindings());
    m_blurCompositeLayoutSrb->setBindings({
        QRhiShaderResourceBinding::uniformBufferWithDynamicOffset(0, uboStages, nullptr, sizeof(QuadParamsStd140)),
        QRhiShaderResourceBinding::sampledTexture(1, QRhiShaderResourceBinding::FragmentStage, nullptr, nullptr),
        QRhiShaderResourceBinding::sampledTexture(2, QRhiShaderResourceBinding::FragmentStage, nullptr, nullptr),
        QRhiShaderResourceBinding::sampledTexture(3, QRhiShaderResourceBinding::FragmentStage, nullptr, nullptr),
    });
    if (!m_blurCompositeLayoutSrb->create()) {
        shutdown();
        return false;
    }

    m_wobblyLayoutSrb.reset(rhi->newShaderResourceBindings());
    m_wobblyLayoutSrb->setBindings({
        QRhiShaderResourceBinding::uniformBufferWithDynamicOffset(0, uboStages, nullptr, sizeof(WobblyParamsStd140)),
        QRhiShaderResourceBinding::sampledTexture(1, QRhiShaderResourceBinding::FragmentStage, nullptr, nullptr),
    });
    if (!m_wobblyLayoutSrb->create()) {
        shutdown();
        return false;
    }

    m_yuvLayoutSrb.reset(rhi->newShaderResourceBindings());
    m_yuvLayoutSrb->setBindings({
        QRhiShaderResourceBinding::uniformBufferWithDynamicOffset(0, uboStages, nullptr, sizeof(ColorParamsStd140)),
        QRhiShaderResourceBinding::sampledTexture(1, QRhiShaderResourceBinding::FragmentStage, nullptr, nullptr),
        QRhiShaderResourceBinding::sampledTexture(2, QRhiShaderResourceBinding::FragmentStage, nullptr, nullptr),
        QRhiShaderResourceBinding::sampledTexture(3, QRhiShaderResourceBinding::FragmentStage, nullptr, nullptr),
    });
    if (!m_yuvLayoutSrb->create()) {
        shutdown();
        return false;
    }

    if (!ensureUboCapacity(256)) {
        shutdown();
        return false;
    }

    if (m_device->canImportDmabuf()) {
        (void)m_dmabufPool.init(m_device);
    }

    if (!m_customShaders.init(m_device)) {
        shutdown();
        return false;
    }

    (void)m_gpuTrace.init(*m_device);

    m_staticUploaded = false;
    m_initialized = true;
    return true;
}

void Renderer::attachCompositor(Compositor& compositor)
{
    if (!m_initialized || !m_device) {
        return;
    }
    m_attachedCompositor = &compositor;
    const SnapshotHooks snapHooks{
        this,
        &Renderer::handleCaptureViewSnapshot,
        &Renderer::handleReleaseSnapshot,
        &Renderer::handleCaptureViewComposite,
        &Renderer::handlePackDrawsMorph,
        &Renderer::handlePackDrawsTabSwitch,
    };
    compositor.setSnapshotHooks(snapHooks);

    const ImageCaptureHooks captureHooks{
        this,
        &Renderer::handleCaptureOutputRgba,
        &Renderer::handleCaptureViewRgba,
        &Renderer::handleCaptureCursorRgba,
        &Renderer::handleCaptureOutputDmabuf,
        &Renderer::handleCaptureViewDmabuf,
        &Renderer::handleCaptureCursorDmabuf,
    };
    compositor.setImageCaptureHooks(captureHooks);

    if (!m_dmabufPool.isInitialized()) {
        compositor.setImageCaptureDmabufConfig(0, {});
        return;
    }
    const auto formats = m_dmabufPool.queryImportableFormats();
    const QByteArray pathUtf8 = m_device->capabilities().drmRenderNodePath.toUtf8();
    const std::string_view renderPath(pathUtf8.constData(), static_cast<std::size_t>(pathUtf8.size()));
    const DmabufBackendHooks hooks{
        this,
        &Renderer::handleImportDmabuf,
        &Renderer::handleDestroyDmabuf,
        &Renderer::handleQueueDmabufRelease,
    };
    compositor.setDmabufConfig(m_device->capabilities().drmRenderNodeDev, renderPath, formats, hooks);

    const dev_t captureDev = m_device->capabilities().drmRenderNodeDev != 0
        ? m_device->capabilities().drmRenderNodeDev
        : m_device->capabilities().drmPrimaryNodeDev;
    if (captureDev != 0) {
        compositor.setImageCaptureDmabufConfig(captureDev, m_dmabufPool.queryCaptureDestinationFormats());
    } else {
        compositor.setImageCaptureDmabufConfig(0, {});
    }
}

void Renderer::detachCompositor(Compositor& compositor) noexcept
{
    compositor.setSnapshotHooks(SnapshotHooks{});
    compositor.setImageCaptureDmabufConfig(0, {});
    compositor.setImageCaptureHooks(ImageCaptureHooks{});
    compositor.clearDmabufHooks();
    if (m_attachedCompositor == &compositor) {
        for (auto& [_, entry] : m_cursorSpriteTextures) {
            if (entry.texture) {
                m_customShaders.invalidateExternalTexture(entry.texture.get());
            }
            if (m_device) {
                m_device->deferredDestroy().enqueue(std::move(entry.srb), m_frameSerial);
                m_device->deferredDestroy().enqueue(std::move(entry.texture), m_frameSerial);
            }
        }
        m_cursorSpriteTextures.clear();
        m_attachedCompositor = nullptr;
    }
}

std::uint64_t Renderer::handleCaptureViewSnapshot(void* userData, ViewId viewId)
{
    auto* self = static_cast<Renderer*>(userData);
    if (!self || !self->m_initialized || !self->m_device || !self->m_device->rhi() || !self->m_attachedCompositor) {
        return 0;
    }
    const ViewHot* const vh = self->m_attachedCompositor->views().hot(viewId);
    if (!vh || !vh->surface.isValid()) {
        return 0;
    }
    QRhiTexture* const srcTex = self->surfaceTextureForView(*self->m_attachedCompositor, viewId);
    if (!srcTex || !srcTex->flags().testFlag(QRhiTexture::UsedAsTransferSource)) {
        return 0;
    }
    const QSize sz = srcTex->pixelSize();
    if (sz.width() <= 0 || sz.height() <= 0) {
        return 0;
    }
    auto copyTex = std::unique_ptr<QRhiTexture>(
        self->m_device->rhi()->newTexture(srcTex->format(), sz, 1, QRhiTexture::UsedAsTransferSource));
    if (!copyTex || !copyTex->create()) {
        return 0;
    }
    QRhiTexture* const dstRaw = copyTex.get();
    const std::uint64_t extId = self->registerExternalTexture(dstRaw, /*yInverted=*/false);
    if (extId == 0) {
        return 0;
    }
    self->describeRawSnapshot(extId, *self->m_attachedCompositor, vh->surface);
    self->m_ownedSnapshots.emplace(extId, std::move(copyTex));
    self->m_pendingSnapshotCopies.push_back(PendingSnapshotCopy{extId, vh->surface, srcTex, dstRaw});
    return extId;
}

std::unique_ptr<QRhiTexture> Renderer::captureViewPicture(Compositor& compositor, ViewId viewId, bool decorations,
                                                          SnapshotCaptureResult& outResult)
{
    SnapshotCaptureFlags flags = SnapshotCaptureFlags::Immediate | SnapshotCaptureFlags::Upright;
    if (decorations) {
        flags = flags | SnapshotCaptureFlags::IncludeDecorations;
    }
    if (!captureViewCompositeToTexture(compositor, viewId, flags, outResult)) {
        return nullptr;
    }
    unregisterExternalTexture(outResult.textureId);
    auto snapshot = m_ownedSnapshots.extract(outResult.textureId);
    outResult.textureId = 0;
    return snapshot.empty() ? nullptr : std::move(snapshot.mapped());
}

void Renderer::handleReleaseSnapshot(void* userData, std::uint64_t textureId)
{
    auto* self = static_cast<Renderer*>(userData);
    if (!self || textureId == 0) {
        return;
    }
    self->m_pendingSnapshotCopies.erase(std::remove_if(self->m_pendingSnapshotCopies.begin(),
                                                       self->m_pendingSnapshotCopies.end(),
                                                       [textureId](const PendingSnapshotCopy& c) {
                                                           return c.externalId == textureId;
                                                       }),
                                        self->m_pendingSnapshotCopies.end());
    self->unregisterExternalTexture(textureId);
    if (auto it = self->m_ownedSnapshots.find(textureId); it != self->m_ownedSnapshots.end()) {
        if (self->m_device) {
            self->m_device->deferredDestroy().enqueue(std::move(it->second), self->m_frameSerial);
        }
        self->m_ownedSnapshots.erase(it);
    }
}

bool Renderer::handlePackDrawsMorph(void* userData, ViewId viewId, LayoutCrossfadeKind kind)
{
    const auto* const self = static_cast<const Renderer*>(userData);
    return self && self->m_packDrawsMorphCb && self->m_attachedCompositor
        && self->m_packDrawsMorphCb(self->m_packDrawsViewUserData, *self->m_attachedCompositor, viewId, kind);
}

bool Renderer::handlePackDrawsTabSwitch(void* userData, ViewId viewId)
{
    const auto* const self = static_cast<const Renderer*>(userData);
    return self && self->m_packDrawsTabSwitchCb && self->m_attachedCompositor
        && self->m_packDrawsTabSwitchCb(self->m_packDrawsViewUserData, *self->m_attachedCompositor, viewId);
}

bool Renderer::handleCaptureViewComposite(void* userData, ViewId viewId, SnapshotCaptureFlags flags,
                                          SnapshotCaptureResult* outResult)
{
    auto* self = static_cast<Renderer*>(userData);
    if (!self || !outResult || !self->m_attachedCompositor) {
        return false;
    }
    return self->captureViewCompositeToTexture(*self->m_attachedCompositor, viewId, flags, *outResult);
}

bool Renderer::captureViewCompositeToTexture(Compositor& compositor, ViewId viewId, SnapshotCaptureFlags flags,
                                             SnapshotCaptureResult& outResult)
{
    outResult = SnapshotCaptureResult{};
    if (!m_initialized || !m_device || !m_device->rhi()) {
        return false;
    }
    const ViewHot* const vh = compositor.views().hot(viewId);
    if (!vh || !vh->viewRootNode.isValid() || vh->geometry.isEmpty()) {
        return false;
    }

    if (hasSnapshotCaptureFlag(flags, SnapshotCaptureFlags::AsShown)) {
        return captureShownViewToTexture(compositor, viewId, flags, outResult);
    }

    const bool immediate = hasSnapshotCaptureFlag(flags, SnapshotCaptureFlags::Immediate);
    const bool includeDecorations = hasSnapshotCaptureFlag(flags, SnapshotCaptureFlags::IncludeDecorations);
    if (includeDecorations && m_surfaceCaptureCb
        && m_surfaceCaptureCb(m_surfaceCaptureUserData, compositor, viewId, flags, &outResult)) {
        return true;
    }
    if (hasSnapshotCaptureFlag(flags, SnapshotCaptureFlags::InMorph)) {
        return false;
    }
    const bool hasDecorations = includeDecorations && !vh->ssdBounds.isEmpty();
    const RectI frameRect = vh->geometry;
    // The canvas holds what the view draws: the frame (the xdg window geometry), the client-side shadows of the
    // surface tree around it, and the server-side decoration when asked for.
    const RectI visualRect = compositor.viewVisualBounds(viewId, frameRect);
    const RectI canvasRect = hasDecorations ? visualRect.united(vh->ssdBounds) : visualRect;
    if (canvasRect.isEmpty()) {
        return false;
    }

    const SurfaceHot* const rootSh = vh->surface.isValid() ? compositor.surfaces().hot(vh->surface) : nullptr;
    bool hasSubsurfaces = false;
    if (rootSh && rootSh->containerNode.isValid()) {
        if (const NodeHot* const ch = compositor.scene().hot(rootSh->containerNode)) {
            int enabledChildren = 0;
            for (NodeId child = ch->firstChild; child.isValid();) {
                const NodeHot* const cnh = compositor.scene().hot(child);
                if (!cnh) {
                    break;
                }
                if (hasNodeFlag(cnh->flags, NodeFlags::Enabled) && !hasNodeFlag(cnh->flags, NodeFlags::KeepsSize)) {
                    ++enabledChildren;
                }
                child = cnh->nextSibling;
            }
            hasSubsurfaces = (enabledChildren > 1);
        }
    }

    QRhi* const rhi = m_device->rhi();
    const auto computeClientFormatFlags = [&compositor](SurfaceId surface, const SurfaceHot& sh) noexcept {
        return clientFormatFlags(sh.committed)
            | (opaqueRegionCoversSurface(compositor, surface) ? QuadFormatFlags::IgnoreAlpha : QuadFormatFlags::None);
    };

    // Fast zero-render-pass GPU copy when the view is plain, undecorated, single-surface,
    // and its committed texture is already live and transfer-copyable.
    const bool plainEligible = !hasSnapshotCaptureFlag(flags, SnapshotCaptureFlags::Upright) && !hasDecorations
        && !hasSubsurfaces && !vh->croppedLateClient && !vh->shaded && rootSh && rootSh->committed.mapped
        && !rootSh->committed.isSinglePixel && !rootSh->committed.shmUploadNeeded
        && !rootSh->committed.hasViewportSource && rootSh->committed.alphaMultiplier >= 0.999f
        && !(rootSh->committed.hasColorDescription && !rootSh->committed.colorDescription.isDefaultSrgb())
        && rootSh->committed.colorRepresentation.alphaMode == AlphaMode::PremultipliedElectrical;
    QRhiTexture* const plainSrcTex = plainEligible ? surfaceTextureForView(compositor, viewId) : nullptr;
    if (plainSrcTex && plainSrcTex->flags().testFlag(QRhiTexture::UsedAsTransferSource)
        && plainSrcTex->pixelSize().width() > 0 && plainSrcTex->pixelSize().height() > 0) {
        if (immediate && rhi->isRecordingFrame()) {
            return false;
        }
        auto copyTex = std::unique_ptr<QRhiTexture>(
            rhi->newTexture(plainSrcTex->format(), plainSrcTex->pixelSize(), 1, QRhiTexture::UsedAsTransferSource));
        if (copyTex && copyTex->create()) {
            QRhiTexture* const dstRaw = copyTex.get();
            bool copied = false;
            if (immediate) {
                QRhiCommandBuffer* cb = nullptr;
                const QRhi::FrameOpResult beginRes = rhi->beginOffscreenFrame(&cb);
                if (beginRes == QRhi::FrameOpSuccess && cb) {
                    QRhiResourceUpdateBatch* batch = rhi->nextResourceUpdateBatch();
                    batch->copyTexture(dstRaw, plainSrcTex);
                    cb->resourceUpdate(batch);
                    m_gpuTrace.collect(cb);

                    const QRhi::FrameOpResult endRes = rhi->endOffscreenFrame();
                    if (endRes == QRhi::FrameOpSuccess) {
                        rhi->finish();
                        m_device->markGpuCompletedUpTo(m_frameSerial);
                        copied = true;
                    } else if (endRes == QRhi::FrameOpDeviceLost) {
                        m_pendingDeviceLost = true;
                        ++m_stats.deviceLostCount;
                    }
                } else if (beginRes == QRhi::FrameOpDeviceLost) {
                    m_pendingDeviceLost = true;
                    ++m_stats.deviceLostCount;
                }
            } else {
                copied = true;
            }
            if (copied) {
                const std::uint64_t extId = registerExternalTexture(dstRaw, /*yInverted=*/false);
                if (extId != 0) {
                    describeRawSnapshot(extId, compositor, vh->surface);
                    m_ownedSnapshots.emplace(extId, std::move(copyTex));
                    if (!immediate) {
                        m_pendingSnapshotCopies.push_back(PendingSnapshotCopy{extId, vh->surface, plainSrcTex, dstRaw});
                    }
                    outResult.textureId = extId;
                    outResult.canvasRect = compositor.viewSurfaceRect(viewId, frameRect);
                    outResult.frameRect = frameRect;
                    outResult.bufferTransform = rootSh->committed.bufferTransform;
                    outResult.formatFlags = computeClientFormatFlags(vh->surface, *rootSh);
                    outResult.isComposite = false;
                    return true;
                }
            }
        }
    }

    // Full decorated composite offscreen render pass (client surface + SSD + subsurfaces).
    if (rhi->isRecordingFrame()) {
        return false;
    }

    double effScale = 1.0;
    if (const OutputHot* const oh = compositor.outputs().hot(vh->output); oh && oh->fractionalScale > 0.01) {
        effScale = oh->fractionalScale;
    }
    const std::int32_t maxTex = std::max<std::int32_t>(1, rhi->resourceLimit(QRhi::TextureSizeMax));
    const std::int32_t pixW = std::clamp<std::int32_t>(
        static_cast<std::int32_t>(std::lround(static_cast<double>(canvasRect.width) * effScale)), 1, maxTex);
    const std::int32_t pixH = std::clamp<std::int32_t>(
        static_cast<std::int32_t>(std::lround(static_cast<double>(canvasRect.height) * effScale)), 1, maxTex);

    FrameArena captureArena;
    auto entries = captureArena.makeVector<DrawListEntry>(32);
    const NodeId flattenRoot = includeDecorations
        ? vh->viewRootNode
        : (rootSh && rootSh->containerNode.isValid() ? rootSh->containerNode : vh->viewRootNode);

    // Compute the offset from flattenRoot's parent to global logical space before flattening.
    // viewRootNode sits under m_layerWindows at (0, 0), while containerNode sits under viewRootNode.
    std::int32_t rootParentOffsetX = 0;
    std::int32_t rootParentOffsetY = 0;
    if (flattenRoot != vh->viewRootNode) {
        const RectI rootGlobal = compositor.scene().globalGeometry(flattenRoot);
        const NodeHot* const fnh = compositor.scene().hot(flattenRoot);
        if (fnh) {
            rootParentOffsetX = rootGlobal.x - fnh->localGeometry.x;
            rootParentOffsetY = rootGlobal.y - fnh->localGeometry.y;
        }
    }
    compositor.scene().flatten(flattenRoot, canvasRect.translated(-rootParentOffsetX, -rootParentOffsetY), entries);

    const bool analyticShadows = compositor.effectsConfig().analyticShadows;
    std::vector<QuadDrawItem> items;
    items.reserve(entries.size());
    for (const DrawListEntry& e : entries) {
        if (e.kind == NodeKind::Snapshot || e.kind == NodeKind::Blur) {
            continue;
        }
        if (e.kind == NodeKind::Surface && e.keepsSize) {
            continue; // A popup stays on its own above the captured window.
        }
        const RectI globalGeom = e.globalGeometry.translated(rootParentOffsetX, rootParentOffsetY);
        const RectI clipped = globalGeom.intersected(canvasRect);
        if (clipped.isEmpty()) {
            continue;
        }
        std::array<float, 4> uv = e.srcUv;
        if (clipped != globalGeom && globalGeom.width > 0 && globalGeom.height > 0) {
            const float invW = 1.0f / static_cast<float>(globalGeom.width);
            const float invH = 1.0f / static_cast<float>(globalGeom.height);
            const float t0x = static_cast<float>(clipped.x - globalGeom.x) * invW;
            const float t0y = static_cast<float>(clipped.y - globalGeom.y) * invH;
            const float t1x = static_cast<float>(clipped.right64() - globalGeom.x) * invW;
            const float t1y = static_cast<float>(clipped.bottom64() - globalGeom.y) * invH;
            const float du = uv[2] - uv[0];
            const float dv = uv[3] - uv[1];
            uv = {uv[0] + t0x * du, uv[1] + t0y * dv, uv[0] + t1x * du, uv[1] + t1y * dv};
        }

        const double sx = static_cast<double>(clipped.x - canvasRect.x) * effScale;
        const double sy = static_cast<double>(clipped.y - canvasRect.y) * effScale;
        const double ex = static_cast<double>(clipped.right64() - canvasRect.x) * effScale;
        const double ey = static_cast<double>(clipped.bottom64() - canvasRect.y) * effScale;
        const RectI dstPx =
            RectI::fromEdges(static_cast<std::int64_t>(std::lround(sx)), static_cast<std::int64_t>(std::lround(sy)),
                             static_cast<std::int64_t>(std::lround(ex)), static_cast<std::int64_t>(std::lround(ey)));
        if (dstPx.isEmpty()) {
            continue;
        }

        QuadDrawItem item;
        item.node = e.node;
        item.dstPixels = dstPx;
        item.srcUv = uv;
        item.opacity = e.opacity;
        item.analyticShadow = analyticShadows;
        for (std::size_t c = 0; c < 4; ++c) {
            item.cornerRadiiPx[c] = static_cast<std::uint16_t>(
                std::clamp<long>(std::lround(static_cast<double>(e.cornerRadii[c]) * effScale), 0, 65535));
        }
        item.cornerReachPx = static_cast<std::int32_t>(std::lround(e.cornerReach * effScale));
        if (!e.cutoutGlobalGeometry.isEmpty()) {
            const RectI cutoutGlobal = e.cutoutGlobalGeometry.translated(rootParentOffsetX, rootParentOffsetY);
            const double csx = static_cast<double>(cutoutGlobal.x - canvasRect.x) * effScale;
            const double csy = static_cast<double>(cutoutGlobal.y - canvasRect.y) * effScale;
            const double cex = static_cast<double>(cutoutGlobal.right64() - canvasRect.x) * effScale;
            const double cey = static_cast<double>(cutoutGlobal.bottom64() - canvasRect.y) * effScale;
            const RectI cutoutPx = RectI::fromEdges(
                static_cast<std::int64_t>(std::lround(csx)), static_cast<std::int64_t>(std::lround(csy)),
                static_cast<std::int64_t>(std::lround(cex)), static_cast<std::int64_t>(std::lround(cey)));
            if (!cutoutPx.isEmpty()) {
                item.cutoutPixels = cutoutPx;
                for (std::size_t c = 0; c < 4; ++c) {
                    item.cutoutCornerRadiiPx[c] = static_cast<std::uint16_t>(std::clamp<long>(
                        std::lround(static_cast<double>(e.cutoutCornerRadii[c]) * effScale), 0, 65535));
                }
            }
        }
        if (e.shadowSoftness > 0.0f) {
            item.shadowSoftnessPx = static_cast<float>(static_cast<double>(e.shadowSoftness) * effScale);
            item.shadowOffsetPx[0] = static_cast<float>(static_cast<double>(e.shadowOffset[0]) * effScale);
            item.shadowOffsetPx[1] = static_cast<float>(static_cast<double>(e.shadowOffset[1]) * effScale);
        }

        if (e.kind == NodeKind::Rect) {
            item.op = DrawOpKind::SolidRect;
            item.colorRgba = e.colorRgba;
            item.opaque = (e.shadowSoftness <= 0.0f && e.cutoutGlobalGeometry.isEmpty() && e.opacity >= 0.999f
                           && e.colorRgba[3] >= 0.999f);
            items.push_back(item);
        } else if (e.kind == NodeKind::Overlay && e.externalTextureId != 0) {
            item.op = DrawOpKind::ExternalTexture;
            item.externalTextureId = e.externalTextureId;
            item.opaque = false;
            items.push_back(item);
        } else if (e.kind == NodeKind::Surface && e.surface.isValid()) {
            const SurfaceHot* const sh = compositor.surfaces().hot(e.surface);
            if (!sh || !sh->committed.mapped) {
                continue;
            }
            if (sh->committed.isSinglePixel) {
                item.op = DrawOpKind::SolidRect;
                item.colorRgba = sh->committed.singlePixelRgba;
                item.opaque = (item.opacity >= 0.999f && sh->committed.singlePixelRgba[3] >= 0.999f);
                item.hasColorDescription = sh->committed.hasColorDescription;
                item.colorDescription = sh->committed.colorDescription;
                item.renderIntent = sh->committed.renderIntent;
                item.colorRepresentation = sh->committed.colorRepresentation;
                items.push_back(item);
            } else {
                item.op = DrawOpKind::TexturedSurface;
                item.surface = e.surface;
                item.buffer = sh->committed.buffer;
                item.bufferTransform = sh->committed.bufferTransform;
                item.opaque = hasNodeFlag(e.flags, NodeFlags::Opaque) && item.opacity >= 0.999f;
                if (sh->committed.hasViewportSource && sh->committed.bufferWidth > 0
                    && sh->committed.bufferHeight > 0) {
                    const double bScale = static_cast<double>(std::max<std::int32_t>(1, sh->committed.bufferScale));
                    double baseW = static_cast<double>(sh->committed.bufferWidth) / bScale;
                    double baseH = static_cast<double>(sh->committed.bufferHeight) / bScale;
                    if (sh->committed.bufferTransform == WL_OUTPUT_TRANSFORM_90
                        || sh->committed.bufferTransform == WL_OUTPUT_TRANSFORM_270
                        || sh->committed.bufferTransform == WL_OUTPUT_TRANSFORM_FLIPPED_90
                        || sh->committed.bufferTransform == WL_OUTPUT_TRANSFORM_FLIPPED_270) {
                        std::swap(baseW, baseH);
                    }
                    if (baseW > 0.0 && baseH > 0.0) {
                        const float vu0 = static_cast<float>(sh->committed.viewportSrcX / baseW);
                        const float vv0 = static_cast<float>(sh->committed.viewportSrcY / baseH);
                        const float vu1 =
                            static_cast<float>((sh->committed.viewportSrcX + sh->committed.viewportSrcW) / baseW);
                        const float vv1 =
                            static_cast<float>((sh->committed.viewportSrcY + sh->committed.viewportSrcH) / baseH);
                        const float vw = vu1 - vu0;
                        const float vhh = vv1 - vv0;
                        item.srcUv = {
                            vu0 + uv[0] * vw,
                            vv0 + uv[1] * vhh,
                            vu0 + uv[2] * vw,
                            vv0 + uv[3] * vhh,
                        };
                    }
                }
                item.formatFlags = computeClientFormatFlags(e.surface, *sh);
                item.drmFormat = sh->committed.drmFormat;
                item.hasColorDescription = sh->committed.hasColorDescription;
                item.colorDescription = sh->committed.colorDescription;
                item.renderIntent = sh->committed.renderIntent;
                item.colorRepresentation = sh->committed.colorRepresentation;
                items.push_back(item);
            }
        }
    }

    if (items.empty()) {
        return false;
    }

    struct CaptureTarget
    {
        std::unique_ptr<QRhiTexture> texture;
        std::unique_ptr<QRhiTextureRenderTarget> target;
        QRhiRenderPassDescriptor* rpDesc = nullptr;
        TargetColors colors;
        std::vector<PreparedDraw> draws;
    };
    const auto createTarget = [&](CaptureTarget& target, QRhiTexture::Format format,
                                  std::unique_ptr<QRhiRenderPassDescriptor>& rpDesc) {
        target.texture.reset(rhi->newTexture(format, QSize(pixW, pixH), 1,
                                             QRhiTexture::RenderTarget | QRhiTexture::UsedAsTransferSource));
        if (!target.texture || !target.texture->create()) {
            return false;
        }
        target.target.reset(rhi->newTextureRenderTarget({target.texture.get()}));
        if (!target.target) {
            return false;
        }
        if (!rpDesc) {
            rpDesc.reset(target.target->newCompatibleRenderPassDescriptor());
        }
        target.rpDesc = rpDesc.get();
        target.target->setRenderPassDescriptor(rpDesc.get());
        return rpDesc && target.target->create();
    };
    std::vector<CaptureTarget> targets(1);
    if (!createTarget(targets.front(), QRhiTexture::RGBA8, m_compositeCompatRpDesc)) {
        return false;
    }

    // An animation shader and an SDR output read the sRGB picture. An HDR output draws one that lost no colors.
    const bool isForReadback = hasSnapshotCaptureFlag(flags, SnapshotCaptureFlags::Upright);
    // Two HDR outputs can show the same window with other values, so each kind of output has a picture of its own.
    if (!isForReadback && std::ranges::any_of(items, hasWideColors)) {
        // A shader pack reads extended sRGB. Only a picture with subsurfaces needs linear light, which blends them as
        // the scene does.
        const PassColors encoding = items.size() == 1 ? PassColors::ExtendedSrgb : PassColors::Scene;
        compositor.outputs().forEach([&](OutputId, const OutputHot& output, const OutputCold&) {
            const TargetColors colors = TargetColors::ofPass(&output, encoding);
            CaptureTarget wide;
            if (!output.enabled || !colors.isWide()
                || std::ranges::any_of(targets,
                                       [&](const CaptureTarget& other) {
                                           const auto description = other.colors.description();
                                           return description && colors.takesUnchanged(&*description);
                                       })
                || !createTarget(wide, QRhiTexture::RGBA16F, m_wideCompatRpDesc)) {
                return;
            }
            wide.colors = colors;
            targets.push_back(std::move(wide));
        });
    }

    ++m_frameSerial;
    if (!ensureUboCapacity(items.size() * targets.size())) {
        return false;
    }

    if (m_dmabufPool.isInitialized()) {
        m_frameDmabufScratch.clear();
        for (const auto& item : items) {
            if (item.op == DrawOpKind::TexturedSurface && item.buffer.isValid() && m_dmabufPool.entry(item.buffer)) {
                m_frameDmabufScratch.push_back(item.buffer);
            }
        }
        if (!m_frameDmabufScratch.empty()) {
            (void)m_dmabufPool.acquireBuffersForFrame(m_frameDmabufScratch);
        }
    }

    QRhiCommandBuffer* cb = nullptr;
    const QRhi::FrameOpResult beginRes = rhi->beginOffscreenFrame(&cb);
    if (beginRes != QRhi::FrameOpSuccess || !cb) {
        if (beginRes == QRhi::FrameOpDeviceLost) {
            m_pendingDeviceLost = true;
            ++m_stats.deviceLostCount;
        }
        return false;
    }

    if (!m_staticUploaded) {
        QRhiResourceUpdateBatch* initBatch = rhi->nextResourceUpdateBatch();
        initBatch->uploadStaticBuffer(m_quadVbo.get(), kUnitQuadVertices);
        const std::vector<float> wobblyVerts = buildWobblyGridVertices();
        initBatch->uploadStaticBuffer(m_wobblyVbo.get(), wobblyVerts.data());
        constexpr std::uint8_t kWhitePixel[4] = {255, 255, 255, 255};
        QRhiTextureSubresourceUploadDescription whiteSub(kWhitePixel, sizeof(kWhitePixel));
        whiteSub.setSourceSize(QSize(1, 1));
        initBatch->uploadTexture(m_whiteFallbackTex.get(),
                                 QRhiTextureUploadDescription({QRhiTextureUploadEntry(0, 0, whiteSub)}));
        cb->resourceUpdate(initBatch);
        m_staticUploaded = true;
    }

    for (const auto& item : items) {
        if (item.op == DrawOpKind::TexturedSurface && item.surface.isValid()
            && !(item.buffer.isValid() && m_dmabufPool.entry(item.buffer))) {
            (void)uploadSurfaceShm(compositor, item.surface, cb);
        }
    }

    std::uint32_t nextUboSlot = 0;
    const auto prepare = [&](const QuadDrawItem& item, CaptureTarget& target) {
        PreparedDraw pd;
        pd.item = &item;
        pd.blendEnabled = !item.opaque || item.opacity < 0.999f || hasRoundedCorners(item.cornerRadiiPx)
            || item.shadowSoftnessPx > 0.0f || !item.cutoutPixels.isEmpty();
        const ColorImageDescription* source = nullptr;
        if (item.op == DrawOpKind::TexturedSurface) {
            if (!bindClientTexture(compositor, item, pd)) {
                return;
            }
        } else if (item.op == DrawOpKind::ExternalTexture) {
            const ExternalPicture picture = externalPictureFor(item.externalTextureId, target.colors);
            if (!picture.entry || !ensureExternalSrb(*picture.entry)) {
                return;
            }
            pd.externalTex = picture.entry;
            source = picture.color;
        }
        QuadDrawItem uboItem = item;
        if (pd.externalTex && pd.externalTex->yInverted) {
            uboItem.formatFlags = uboItem.formatFlags | QuadFormatFlags::YInvert;
        }
        pushFlatDraw(uboItem, source, target.colors, QSize(pixW, pixH), pd, nextUboSlot);
        target.draws.push_back(pd);
    };
    for (CaptureTarget& target : targets) {
        target.draws.reserve(items.size());
        for (const QuadDrawItem& item : items) {
            prepare(item, target);
        }
    }

    if (targets.front().draws.empty()) {
        if (rhi->endOffscreenFrame() == QRhi::FrameOpDeviceLost) {
            m_pendingDeviceLost = true;
            ++m_stats.deviceLostCount;
        }
        return false;
    }

    if (nextUboSlot > 0) {
        QRhiResourceUpdateBatch* uboBatch = rhi->nextResourceUpdateBatch();
        uboBatch->updateDynamicBuffer(m_ubo.get(), 0, static_cast<quint32>(nextUboSlot * m_uboStride),
                                      m_uboStaging.data());
        cb->resourceUpdate(uboBatch);
    }

    const RectI fullScissor{0, 0, pixW, pixH};
    for (const CaptureTarget& target : targets) {
        cb->beginPass(target.target.get(), QColor(0, 0, 0, 0), {1.0f, 0});
        for (const PreparedDraw& draw : target.draws) {
            emitDraw(cb, target.rpDesc, pixW, pixH, draw, nullptr, fullScissor);
        }
        cb->endPass();
    }

    m_gpuTrace.collect(cb);

    const QRhi::FrameOpResult endRes = rhi->endOffscreenFrame();
    if (endRes != QRhi::FrameOpSuccess) {
        if (endRes == QRhi::FrameOpDeviceLost) {
            m_pendingDeviceLost = true;
            ++m_stats.deviceLostCount;
        }
        return false;
    }
    rhi->finish();
    m_device->markGpuCompletedUpTo(m_frameSerial);

    const std::uint64_t extId =
        registerExternalTexture(targets.front().texture.get(), /*yInverted=*/rhi->isYUpInFramebuffer());
    if (extId == 0) {
        return false;
    }
    m_ownedSnapshots.emplace(extId, std::move(targets.front().texture));
    for (CaptureTarget& target : targets | std::views::drop(1)) {
        addWidePicture(extId, std::move(target.texture), rhi->isYUpInFramebuffer(), *target.colors.description());
    }
    outResult.textureId = extId;
    outResult.canvasRect = canvasRect;
    outResult.frameRect = frameRect;
    outResult.bufferTransform = 0;
    outResult.formatFlags = QuadFormatFlags::None;
    outResult.isComposite = true;
    return true;
}

bool Renderer::captureShownViewToTexture(Compositor& compositor, ViewId viewId, SnapshotCaptureFlags flags,
                                         SnapshotCaptureResult& outResult)
{
    QRhi* const rhi = m_device->rhi();
    const ViewHot* const vh = compositor.views().hot(viewId);
    if (!vh || rhi->isRecordingFrame()) {
        return false;
    }

    // Each output draws the window on its own, with the stages of a frame.
    struct Part
    {
        OutputId output;
        const OutputHot* hot = nullptr;
        OutputFramePlan plan;
        RectI reachPx; ///< What the draws reach, in the pixels of the output. It can go past the output.
        std::uint32_t targetId = 0;
    };
    FrameArena arena;
    FramePlan plan(arena.resource());
    std::vector<Part> parts;
    std::optional<ViewLayer> layer;
    bool drawsAnywhere = false;
    std::vector<OutputId> outputs(compositor.outputs().ids().begin(), compositor.outputs().ids().end());
    // The output of the window comes first. The edges of the picture are at its pixels.
    std::ranges::stable_partition(outputs, [&](OutputId id) {
        return id == vh->output;
    });
    for (const OutputId outputId : outputs) {
        const OutputHot* const oh = compositor.outputs().hot(outputId);
        if (!oh || !oh->enabled || !oh->powerOn || oh->pixelWidth <= 0 || oh->pixelHeight <= 0
            || oh->fractionalScale <= 0.01) {
            continue;
        }
        OutputFramePlan outPlan(arena.resource());
        outPlan.isOffscreenCapture = true;
        outPlan.onlyView = viewId;
        OutputDamageRing::DamageList all;
        all.add(oh->logicalGeometry);
        buildOutputFramePlan(compositor, outputId, all, SoftwareCursorState{}, DebugRenderMode::None,
                             compositor.backgroundColor(), arena, outPlan);
        if (!outPlan.isOnlyViewShown && !parts.empty()) {
            continue;
        }
        if (m_surfaceAugmentCb) {
            m_surfaceAugmentCb(m_surfaceAugmentUserData, compositor, plan, outPlan);
        }
        if (m_planAugmentCb) {
            m_planAugmentCb(m_planAugmentUserData, compositor, outPlan);
        }
        bool hasBackdrop = false;
        const auto takeOnlyView = [&] {
            // The glass of the window has its backdrop now, so nothing needs the draws behind the window.
            hasBackdrop = true;
            const std::size_t behind = std::min(outPlan.firstDrawOfOnlyView, outPlan.draws.size());
            outPlan.draws.erase(outPlan.draws.begin(), outPlan.draws.begin() + static_cast<std::ptrdiff_t>(behind));
        };
        const std::vector<RegisteredPassStage> stages = m_passStages;
        for (const RegisteredPassStage& stage : stages) {
            if (!stage.callback || stage.kind == PassStageKind::Pointer) {
                continue;
            }
            if (!hasBackdrop && stage.kind > PassStageKind::SurfaceDecoration) {
                takeOnlyView();
            }
            stage.callback(stage.userData, compositor, plan, outPlan);
        }
        if (!hasBackdrop) {
            takeOnlyView();
        }
        outResult.isPrivate = outResult.isPrivate || (outPlan.hasBackdropOfOnlyView && outPlan.isPrivateBehindOnlyView);
        if (outPlan.draws.empty()) {
            continue;
        }

        RectI reachPx;
        for (const QuadDrawItem& item : outPlan.draws) {
            if (item.op == DrawOpKind::Quad3D) {
                return false; // Only an output pass has the depth for a tilted window.
            }
            const bool isPackDraw = isCustomShaderDrawOp(item.op) && item.customShaderIndex >= 0
                && static_cast<std::size_t>(item.customShaderIndex) < outPlan.customShaderDraws.size();
            drawsAnywhere = drawsAnywhere
                || (isPackDraw
                    && outPlan.customShaderDraws[static_cast<std::size_t>(item.customShaderIndex)].fboExtent
                        == CustomShaderFboExtent::Surface);
            const bool isOnMesh = item.wobblyMeshIndex >= 0 && !isCustomShaderDrawOp(item.op);
            reachPx =
                reachPx.united(croppedTo(item,
                                         isOnMesh ? outPlan.wobblyMeshes[static_cast<std::size_t>(item.wobblyMeshIndex)]
                                                        .partOf(item.dstPixels)
                                                        .bounds()
                                                  : item.dstPixels));
        }
        if (const auto own = std::ranges::find(outPlan.viewLayers, viewId, &ViewLayer::view);
            own != outPlan.viewLayers.end()) {
            layer = *own;
        }
        parts.push_back({.output = outputId, .hot = oh, .plan = std::move(outPlan), .reachPx = reachPx});
    }
    if (drawsAnywhere) {
        // The pack draws on the whole output, so it cannot draw anything outside it.
        std::erase_if(parts, [](const Part& part) {
            return !part.plan.isOnlyViewShown;
        });
    }
    if (parts.empty()) {
        return false;
    }

    const std::int32_t maxSize = rhi->resourceLimit(QRhi::TextureSizeMax);
    std::uint32_t nextTargetId = 0;
    for (const OffscreenPassPlan& pass : plan.offscreenPasses) {
        nextTargetId = std::max(nextTargetId, pass.targetId);
    }
    for (Part& part : parts) {
        if (drawsAnywhere) {
            part.reachPx = {0, 0, part.hot->pixelWidth, part.hot->pixelHeight};
        }
        if (part.reachPx.isEmpty() || part.reachPx.width > maxSize || part.reachPx.height > maxSize) {
            return false;
        }
        part.targetId = ++nextTargetId;
        OffscreenPassPlan& pass = plan.offscreenPasses.emplace_back(arena.resource());
        pass.output = part.output;
        pass.colors = part.hot->hdrEnabled ? PassColors::Scene : PassColors::Srgb;
        pass.targetId = part.targetId;
        pass.pixelWidth = part.reachPx.width;
        pass.pixelHeight = part.reachPx.height;
        pass.scale = part.hot->fractionalScale;
        pass.draws = std::move(part.plan.draws);
        pass.customShaderDraws = std::move(part.plan.customShaderDraws);
        pass.wobblyMeshes = std::move(part.plan.wobblyMeshes);
        const std::int32_t dx = -part.reachPx.x;
        const std::int32_t dy = -part.reachPx.y;
        for (QuadDrawItem& item : pass.draws) {
            item.dstPixels = item.dstPixels.translated(dx, dy);
            item.cutoutPixels = item.cutoutPixels.isEmpty() ? item.cutoutPixels : item.cutoutPixels.translated(dx, dy);
            item.cropPixels = item.cropPixels.isEmpty() ? item.cropPixels : item.cropPixels.translated(dx, dy);
        }
        for (WobblyMeshPixels& mesh : pass.wobblyMeshes) {
            mesh.translate(dx, dy);
        }
    }

    // The window with its title bar and its border keeps them at their size while its content stretches.
    const RectI shown = compositor.shownGeometry(viewId);
    RectI frame = shown;
    if (layer && !layer->frameLogical.isEmpty()) {
        const std::int32_t side = std::max(0, vh->geometry.x - layer->frameLogical.x);
        const std::int32_t top = std::max(0, vh->geometry.y - layer->frameLogical.y);
        frame = RectI::fromEdges(shown.x - side, shown.y - top, shown.right64() + side, shown.bottom64() + side);
    }

    const RectI mainPlace = parts.front().hot->logicalGeometry;
    const double scale = parts.front().hot->fractionalScale;
    // Where the target of a part is, in the pixels of the first output.
    const auto placeOf = [&](const Part& part) {
        const double ratio = scale / part.hot->fractionalScale;
        const double left = (part.hot->logicalGeometry.x - mainPlace.x) * scale + part.reachPx.x * ratio;
        const double top = (part.hot->logicalGeometry.y - mainPlace.y) * scale + part.reachPx.y * ratio;
        return RectI::fromEdges(std::llround(left), std::llround(top), std::llround(left + part.reachPx.width * ratio),
                                std::llround(top + part.reachPx.height * ratio));
    };
    RectI drawnPx;
    for (const Part& part : parts) {
        drawnPx = drawnPx.united(placeOf(part));
    }

    // The packs expect the picture to reach equally far past opposite sides of the window.
    const bool hasMargin = !hasSnapshotCaptureFlag(flags, SnapshotCaptureFlags::WithoutMargin);
    const auto canvasAround = [&](ExactRect content) {
        if (hasMargin) {
            const double beside = std::max({frame.x - content.x, content.x + content.width - frame.right64(), 0.0});
            const double above = std::max({frame.y - content.y, content.y + content.height - frame.bottom64(), 0.0});
            content = {frame.x - beside, frame.y - above, frame.width + 2.0 * beside, frame.height + 2.0 * above};
        }
        const double marginPx = hasMargin ? 2.0 : 0.0;
        const auto floorPx = [&](double logical) {
            return static_cast<std::int64_t>(std::floor(logical * scale + ExactRect::kNoise) - marginPx);
        };
        const auto ceilPx = [&](double logical) {
            return static_cast<std::int64_t>(std::ceil(logical * scale - ExactRect::kNoise) + marginPx);
        };
        return RectI::fromEdges(floorPx(content.x - mainPlace.x), floorPx(content.y - mainPlace.y),
                                ceilPx(content.x + content.width - mainPlace.x),
                                ceilPx(content.y + content.height - mainPlace.y));
    };
    const auto toLogical = [&](const RectI& px) {
        return ExactRect{mainPlace.x + px.x / scale, mainPlace.y + px.y / scale, px.width / scale, px.height / scale};
    };
    const auto isTooLarge = [maxSize](const RectI& px) {
        return px.isEmpty() || px.width > maxSize || px.height > maxSize;
    };
    // The pixels that a pack drew on the whole output are known only after the draw. See below.
    constexpr std::int32_t kBlock = 4;
    const auto blocks = [](std::int32_t length) {
        return (length + kBlock - 1) / kBlock * kBlock;
    };
    RectI canvasPx = drawsAnywhere ? RectI{drawnPx.x, drawnPx.y, blocks(drawnPx.width), blocks(drawnPx.height)}
                                   : canvasAround(toLogical(drawnPx));
    if (isTooLarge(canvasPx)) {
        return false;
    }

    // One picture in sRGB, and one for each HDR output that shows the window.
    struct Picture
    {
        std::unique_ptr<QRhiTexture> texture;
        OutputId wideOutput;
        std::uint64_t temporaryId = 0;
    };
    std::vector<Picture> pictures;
    const auto unregister = qScopeGuard([&] {
        for (const Picture& picture : pictures) {
            unregisterExternalTexture(picture.temporaryId);
        }
    });
    const bool isYUp = rhi->isYUpInFramebuffer();
    const auto newPass = [&](QRhiTexture::Format format, const QSize& size, OutputId wideOutput) -> OffscreenPassPlan* {
        Picture picture;
        picture.wideOutput = wideOutput;
        picture.texture.reset(rhi->newTexture(format, size, 1, QRhiTexture::UsedAsTransferSource));
        if (!picture.texture || !picture.texture->create()) {
            return nullptr;
        }
        picture.temporaryId = registerExternalTexture(picture.texture.get(), isYUp);
        if (picture.temporaryId == 0) {
            return nullptr;
        }
        OffscreenPassPlan& pass = plan.offscreenPasses.emplace_back(arena.resource());
        pass.output = parts.front().output;
        pass.colors = wideOutput.isValid() ? PassColors::ExtendedSrgb : PassColors::Srgb;
        pass.colorOutput = wideOutput;
        pass.targetId = ++nextTargetId;
        pass.pixelWidth = size.width();
        pass.pixelHeight = size.height();
        pass.scale = scale;
        pass.copyToExternalTextureId = picture.temporaryId;
        pictures.push_back(std::move(picture));
        return &pass;
    };
    const auto drawTarget = [](OffscreenPassPlan& pass, std::uint32_t targetId, const RectI& dst, const RectI& crop) {
        QuadDrawItem item;
        item.op = DrawOpKind::OffscreenTexture;
        item.offscreenTargetId = targetId;
        item.dstPixels = dst;
        item.cropPixels = crop;
        item.opaque = false;
        pass.draws.push_back(item);
    };
    const auto addPicture = [&](const Part& own, OutputId wideOutput) {
        OffscreenPassPlan* const pass = newPass(wideOutput.isValid() ? QRhiTexture::RGBA16F : QRhiTexture::RGBA8,
                                                QSize(canvasPx.width, canvasPx.height), wideOutput);
        if (!pass) {
            return false;
        }
        // A part has the whole window, unless a pack draws it on each output. Outputs that mirror each other show the
        // same place, and the picture has each place one time.
        OutputDamageRing::DamageList rest;
        rest.add(RectI{0, 0, canvasPx.width, canvasPx.height});
        const auto add = [&](const Part& part) {
            const RectI dst = placeOf(part).translated(-canvasPx.x, -canvasPx.y);
            for (std::size_t i = 0; i < rest.size(); ++i) {
                if (const RectI crop = rest[i].intersected(dst); !crop.isEmpty()) {
                    drawTarget(*pass, part.targetId, dst, crop);
                }
            }
            rest.subtract(dst);
        };
        add(own);
        for (const Part& part : parts) {
            if (drawsAnywhere && &part != &own) {
                add(part);
            }
        }
        return true;
    };
    if (!addPicture(parts.front(), {})) {
        return false;
    }
    const std::uint32_t srgbTargetId = nextTargetId;
    for (const Part& part : parts) {
        if (part.hot->hdrEnabled && !addPicture(part, part.output)) {
            return false;
        }
    }
    if (drawsAnywhere) {
        // Two steps to a quarter of the size. Each pixel is the mean of a block, so no content is lost.
        const QSize half(canvasPx.width / 2, canvasPx.height / 2);
        OffscreenPassPlan& pass = plan.offscreenPasses.emplace_back(arena.resource());
        pass.output = parts.front().output;
        pass.targetId = ++nextTargetId;
        pass.pixelWidth = half.width();
        pass.pixelHeight = half.height();
        pass.scale = scale;
        drawTarget(pass, srgbTargetId, RectI{0, 0, half.width(), half.height()}, {});
        const std::uint32_t halfTargetId = nextTargetId;
        OffscreenPassPlan* const small = newPass(QRhiTexture::RGBA8, half / 2, {});
        if (!small) {
            return false;
        }
        drawTarget(*small, halfTargetId, RectI{0, 0, half.width() / 2, half.height() / 2}, {});
    }

    if (!executeFramePlan(compositor, plan, /*presentTimeNs=*/0)
        || std::ranges::any_of(pictures, [this](const Picture& picture) {
               return externalTextureCopySerial(picture.temporaryId) == 0;
           })) {
        return false;
    }

    bool isWindowFrame = true;
    if (drawsAnywhere) {
        QImage small;
        if (!readBackTexture(pictures.back().texture.get(), /*swizzle10Rb=*/false, small)) {
            return false;
        }
        unregisterExternalTexture(pictures.back().temporaryId);
        pictures.pop_back();
        RectI content = visibleBounds(small);
        if (!content.isEmpty()) {
            // The blocks tell where to look for the exact edges, so that only this part comes back from the GPU.
            const RectI around =
                RectI{content.x * kBlock, content.y * kBlock, content.width * kBlock, content.height * kBlock}
                    .outset(kBlock)
                    .intersected(RectI{0, 0, canvasPx.width, canvasPx.height});
            const std::unique_ptr<QRhiTexture> texture = copyPart(*pictures.front().texture, around);
            QImage whole;
            if (!texture || !readBackTexture(texture.get(), /*swizzle10Rb=*/false, whole)) {
                return false;
            }
            content = visibleBounds(whole).translated(canvasPx.x + around.x, canvasPx.y + around.y);
        }
        // The window at rest in its place, with the shadow and the glow of its decoration.
        ExactRect place = ExactRect::from(frame);
        if (layer && !layer->canvasLogical.isEmpty()) {
            const ExactRect& around = layer->canvasLogical;
            const RectI& rest = layer->frameLogical;
            place = {frame.x + around.x - rest.x, frame.y + around.y - rest.y, frame.width + around.width - rest.width,
                     frame.height + around.height - rest.height};
        }
        const ExactRect found = content.isEmpty() ? place : toLogical(content);
        // A pack can show the window far from its place. Then the picture itself is the window of the next animation.
        const double right = found.x + found.width;
        const double bottom = found.y + found.height;
        const double near = 2.0; // For a soft edge
        const double lean = std::abs((frame.x - found.x) - (right - frame.right64()));
        const double rise = std::abs((frame.y - found.y) - (bottom - frame.bottom64()));
        isWindowFrame = found.x <= frame.x + near && right >= frame.right64() - near && found.y <= frame.y + near
            && bottom >= frame.bottom64() - near && lean <= frame.width / 4.0 + near
            && rise <= frame.height / 4.0 + near;
        ExactRect exact = found;
        if (isWindowFrame) {
            const double x = std::min(found.x, place.x);
            const double y = std::min(found.y, place.y);
            exact = {x, y, std::max(right, place.x + place.width) - x, std::max(bottom, place.y + place.height) - y};
        } else {
            frame = found.roundedOut();
        }
        const RectI wholePx = canvasPx;
        canvasPx = canvasAround(exact);
        if (isTooLarge(canvasPx)) {
            return false;
        }
        for (Picture& picture : pictures) {
            std::unique_ptr<QRhiTexture> part = copyPart(*picture.texture, canvasPx.translated(-wholePx.x, -wholePx.y));
            if (!part) {
                return false;
            }
            unregisterExternalTexture(picture.temporaryId);
            picture.temporaryId = 0;
            picture.texture = std::move(part);
        }
    }
    if (hasSnapshotCaptureFlag(flags, SnapshotCaptureFlags::Immediate)) {
        rhi->finish();
    }
    const std::uint64_t id = adoptOwnedSnapshotTexture(std::move(pictures.front().texture), isYUp);
    if (id == 0) {
        return false;
    }
    for (Picture& picture : pictures | std::views::drop(1)) {
        addWidePicture(id, std::move(picture.texture), isYUp,
                       *TargetColors::ofPass(compositor.outputs().hot(picture.wideOutput), PassColors::ExtendedSrgb)
                            .description());
    }
    outResult.textureId = id;
    outResult.canvasExact = toLogical(canvasPx);
    outResult.canvasRect = outResult.canvasExact.roundedOut();
    outResult.frameRect = frame;
    outResult.contentRect = !isWindowFrame || frame == shown ? RectI{} : shown;
    outResult.hasOpacity = true;
    outResult.isComposite = true;
    return true;
}

std::unique_ptr<QRhiTexture> Renderer::copyPart(QRhiTexture& source, const RectI& part)
{
    QRhi* const rhi = m_device->rhi();
    const QSize size(part.width, part.height);
    std::unique_ptr<QRhiTexture> texture(
        rhi->newTexture(source.format(), size, 1, QRhiTexture::RenderTarget | QRhiTexture::UsedAsTransferSource));
    if (!texture || !texture->create()) {
        return nullptr;
    }
    // The part can reach past the source. It is transparent there.
    const std::unique_ptr<QRhiTextureRenderTarget> target(
        rhi->newTextureRenderTarget(QRhiTextureRenderTargetDescription(QRhiColorAttachment(texture.get()))));
    const std::unique_ptr<QRhiRenderPassDescriptor> pass(target->newCompatibleRenderPassDescriptor());
    target->setRenderPassDescriptor(pass.get());
    const auto isDone = [this](QRhi::FrameOpResult result) {
        if (result == QRhi::FrameOpDeviceLost) {
            m_pendingDeviceLost = true;
            ++m_stats.deviceLostCount;
        }
        return result == QRhi::FrameOpSuccess;
    };
    QRhiCommandBuffer* cb = nullptr;
    if (!target->create() || !isDone(rhi->beginOffscreenFrame(&cb)) || !cb) {
        return nullptr;
    }
    QRhiResourceUpdateBatch* const copy = rhi->nextResourceUpdateBatch();
    const QSize sourceSize = source.pixelSize();
    if (const RectI from = part.intersected(RectI{0, 0, sourceSize.width(), sourceSize.height()}); !from.isEmpty()) {
        const RectI to = from.translated(-part.x, -part.y);
        const bool isYUp = rhi->isYUpInFramebuffer();
        QRhiTextureCopyDescription description;
        description.setPixelSize(QSize(from.width, from.height));
        description.setSourceTopLeft(QPoint(from.x, isYUp ? sourceSize.height() - from.y - from.height : from.y));
        description.setDestinationTopLeft(QPoint(to.x, isYUp ? size.height() - to.y - to.height : to.y));
        copy->copyTexture(texture.get(), &source, description);
    }
    cb->beginPass(target.get(), QColor(0, 0, 0, 0), {1.0f, 0});
    cb->endPass(copy);
    return isDone(rhi->endOffscreenFrame()) ? std::move(texture) : nullptr;
}

std::uint64_t Renderer::adoptOwnedSnapshotTexture(std::unique_ptr<QRhiTexture> texture, bool yInverted)
{
    if (!m_initialized || !texture) {
        return 0;
    }
    QRhiTexture* const raw = texture.get();
    const std::uint64_t extId = registerExternalTexture(raw, yInverted);
    if (extId == 0) {
        return 0;
    }
    m_ownedSnapshots.emplace(extId, std::move(texture));
    return extId;
}

bool Renderer::handleImportDmabuf(void* userData, BufferId bufferId, const ClientDmabufDesc& desc)
{
    auto* self = static_cast<Renderer*>(userData);
    return self && self->m_dmabufPool.importBuffer(bufferId, desc);
}

void Renderer::handleDestroyDmabuf(void* userData, BufferId bufferId)
{
    if (auto* self = static_cast<Renderer*>(userData)) {
        if (ClientDmabufPool::ImportedEntry* dm = self->m_dmabufPool.entry(bufferId); dm && dm->texture) {
            self->m_customShaders.invalidateExternalTexture(dm->texture.get());
        }
        self->m_dmabufPool.destroyBuffer(bufferId, self->m_frameSerial);
    }
}

bool Renderer::handleQueueDmabufRelease(void* userData, BufferId bufferId, SyncTimelineId releaseTimeline,
                                        std::uint64_t releasePoint, bool releaseOwnership)
{
    auto* self = static_cast<Renderer*>(userData);
    return self && self->m_dmabufPool.queueRelease(bufferId, releaseTimeline, releasePoint, releaseOwnership);
}

GpuMemoryStats Renderer::gpuMemoryStats() const
{
    GpuMemoryStats out;
    const auto add = [](GpuMemoryStats::Bucket& bucket, const QRhiTexture* texture) {
        if (texture) {
            ++bucket.count;
            bucket.bytes += estimatedTextureBytes(texture->pixelSize(), texture->format());
        }
    };
    out.renderTargetPool.count = static_cast<std::uint32_t>(m_rtPool.size());
    out.renderTargetPool.bytes = m_rtPool.estimatedBytes();
    for (const auto& [outputId, cache] : m_staticBlurCaches) {
        add(out.staticBlurCaches, cache.noBlurTex.get());
        add(out.staticBlurCaches, cache.blurTex.get());
        add(out.staticBlurCaches, cache.noBlurForPacks.texture.get());
        add(out.staticBlurCaches, cache.blurForPacks.texture.get());
    }
    for (const auto& [id, texture] : m_ownedSnapshots) {
        add(out.snapshots, texture.get());
    }
    for (const auto& [id, pictures] : m_widePictures) {
        for (const WidePicture& picture : pictures) {
            add(out.snapshots, picture.texture.get());
        }
    }
    for (const auto& [surfaceId, entry] : m_surfaceTextures) {
        add(out.surfaceTextures, entry.texture.get());
    }
    for (const auto& [outputId, swapchain] : m_swapchains) {
        if (swapchain) {
            // The color images. The depth buffer is lazy, and this count leaves it out.
            out.headlessSwapchains.count += static_cast<std::uint32_t>(HeadlessSwapchain::BufferCount);
            out.headlessSwapchains.bytes +=
                estimatedTextureBytes(swapchain->pixelSize(), QRhiTexture::RGBA8) * HeadlessSwapchain::BufferCount;
        }
    }
    for (const auto& [id, entry] : m_externalTextures) {
        add(out.externalTextures, entry.texture);
    }
    out.multipassSlots = static_cast<std::uint32_t>(m_customShaders.multipassSlotCount());
    out.clientDmabufImports = static_cast<std::uint32_t>(m_dmabufPool.importedBufferCount());
    out.deferredDestroyPending = m_device ? static_cast<std::uint32_t>(m_device->deferredDestroy().pendingCount()) : 0;
    return out;
}

void Renderer::shutdown()
{
    while (!m_recordings.empty()) {
        // The last frame shows once.
        endRecording(m_recordings.begin()->first, 0, QStringLiteral("the compositor stopped"));
    }
    if (m_device) {
        if (m_device->rhi()) {
            m_device->rhi()->finish();
        }
        // Flush deferred SRBs/textures referencing m_sampler/m_ubo before destroying them.
        m_device->deferredDestroy().flushAll();
    }

    m_gpuTrace.shutdown(m_device);
    m_dmabufPool.shutdown();
    m_customShaders.onBeforeDeviceReset();
    m_transientOffscreenSrbs.clear();
    m_pipelines.clear();
    m_compositeCompatRpDesc.reset();
    m_wideCompatRpDesc.reset();
    m_pendingSnapshotCopies.clear();
    m_staticBlurCaches.clear();
    m_outputGammaLuts.clear();
    m_externalTextures.clear();
    m_externalTextureCopySerial.clear();
    m_frameCopiedExternalIds.clear();
    m_ownedSnapshots.clear();
    m_widePictures.clear();
    m_cursorSpriteTextures.clear();
    m_surfaceTextures.clear();
    m_secondaryGpuBlitter.shutdown();
    m_secondaryGpuOutputs.clear();
    m_dmabufSwapchains.clear();
    m_swapchains.clear();
    m_rtPool.clear(
        [](void* ud, QRhiTexture* tex) {
            if (auto* cs = static_cast<CustomShaderRenderer*>(ud)) {
                cs->invalidateExternalTexture(tex);
            }
        },
        &m_customShaders);

    m_whiteFallbackSrb.reset();
    m_solidSrb.reset();
    m_ubo.reset();
    m_yuvLayoutSrb.reset();
    m_wobblyLayoutSrb.reset();
    m_blurCompositeLayoutSrb.reset();
    m_gammaLayoutSrb.reset();
    m_texturedLayoutSrb.reset();
    m_solidLayoutSrb.reset();
    m_nearestSampler.reset();
    m_sampler.reset();
    m_whiteFallbackTex.reset();
    m_wobblyVbo.reset();
    m_quadVbo.reset();
    m_wobblyVertexCount = 0;
    m_attachedCompositor = nullptr;

    m_uboStaging.clear();
    m_dmabufFailedSizes.clear();
    m_lastPresentedWasDirectScanout.clear();
    m_lastPresentedUsedOverlay.clear();
    m_lastPresentedHadPointerTrail.clear();
    m_lastOverlayRectPx.clear();
    m_frameDmabufScratch.clear();
    m_acquiredTargetsScratch.clear();
    m_presentedPassIndicesScratch.clear();
    m_uboCapacityDraws = 0;
    m_uboGeneration = 0;
    m_nextExternalTextureId = 1;
    m_preFrameCb = nullptr;
    m_preFrameUserData = nullptr;
    m_beforeDeviceResetCb = nullptr;
    m_afterDeviceResetCb = nullptr;
    m_deviceResetUserData = nullptr;
    m_planAugmentCb = nullptr;
    m_planAugmentUserData = nullptr;
    m_surfaceAugmentCb = nullptr;
    m_surfaceAugmentUserData = nullptr;
    m_surfaceCaptureCb = nullptr;
    m_surfaceCaptureUserData = nullptr;
    m_surfacePreFrameCb = nullptr;
    m_surfacePreFrameUserData = nullptr;
    m_surfaceBeforeDeviceResetCb = nullptr;
    m_surfaceAfterDeviceResetCb = nullptr;
    m_surfaceDeviceResetUserData = nullptr;
    m_pointerPreFrameCb = nullptr;
    m_pointerPreFrameUserData = nullptr;
    m_pointerAugmentCb = nullptr;
    m_pointerAugmentUserData = nullptr;
    m_pointerBeforeDeviceResetCb = nullptr;
    m_pointerAfterDeviceResetCb = nullptr;
    m_pointerDeviceResetUserData = nullptr;
    m_passStages.clear();
    m_pendingDeviceLost = false;
    m_staticUploaded = false;
    m_initialized = false;
    m_device = nullptr;
}

std::uint64_t Renderer::addPassStage(PassStageKind kind, FramePlanAugmentCallback cb, void* userData)
{
    if (!cb) {
        return 0;
    }
    const std::uint64_t id = m_nextPassStageId++;
    m_passStages.push_back(RegisteredPassStage{
        .id = id,
        .kind = kind,
        .callback = cb,
        .userData = userData,
    });
    std::sort(m_passStages.begin(), m_passStages.end(),
              [](const RegisteredPassStage& a, const RegisteredPassStage& b) noexcept {
                  if (a.kind != b.kind) {
                      return static_cast<std::uint8_t>(a.kind) < static_cast<std::uint8_t>(b.kind);
                  }
                  return a.id < b.id;
              });
    return id;
}

bool Renderer::removePassStage(std::uint64_t stageId)
{
    if (stageId == 0) {
        return false;
    }
    const std::size_t before = m_passStages.size();
    m_passStages.erase(std::remove_if(m_passStages.begin(), m_passStages.end(),
                                      [stageId](const RegisteredPassStage& stage) {
                                          return stage.id == stageId;
                                      }),
                       m_passStages.end());
    return m_passStages.size() != before;
}

/// Adds the views whose main surface @p draws show on its mesh.
static void addViewsOnMesh(const Compositor& compositor, std::span<const QuadDrawItem> draws,
                           std::vector<ViewId>& views)
{
    for (const QuadDrawItem& draw : draws) {
        if (draw.wobblyMeshIndex < 0 || isCustomShaderDrawOp(draw.op)) {
            continue;
        }
        const ViewHot* const vh = compositor.views().hot(draw.crossfadeView);
        if (vh && draw.surface.isValid() && vh->surface == draw.surface
            && !std::ranges::contains(views, draw.crossfadeView)) {
            views.push_back(draw.crossfadeView);
        }
    }
}

void Renderer::reportMeshes(const Compositor& compositor, std::span<const ViewId> before, std::span<const ViewId> after)
{
    m_meshReports.clear();
    for (const WobblyMesh& mesh : compositor.activeWobblyMeshes()) {
        MeshReport& report = m_meshReports.emplace_back(mesh.view);
        if (std::ranges::contains(before, mesh.view)) {
            report.drawnByShader = !std::ranges::contains(after, mesh.view);
        }
    }
}

bool Renderer::applyMeshReports(Compositor& compositor, OutputId output)
{
    bool changesMesh = false;
    for (const MeshReport& report : m_meshReports) {
        changesMesh |= compositor.setWobblyMeshDrawnByShader(report.view, output, report.drawnByShader);
    }
    return changesMesh;
}

void Renderer::runRegisteredPassStages(const Compositor& compositor, FramePlan& framePlan, OutputFramePlan& outputPlan)
{
    std::vector<ViewId> before;
    addViewsOnMesh(compositor, outputPlan.draws, before);
    if (m_surfaceAugmentCb) {
        m_surfaceAugmentCb(m_surfaceAugmentUserData, compositor, framePlan, outputPlan);
    }
    if (m_planAugmentCb) {
        m_planAugmentCb(m_planAugmentUserData, compositor, outputPlan);
    }
    const std::vector<RegisteredPassStage> stages = m_passStages;
    for (const RegisteredPassStage& stage : stages) {
        if (stage.callback) {
            stage.callback(stage.userData, compositor, framePlan, outputPlan);
        }
    }
    if (m_pointerAugmentCb) {
        m_pointerAugmentCb(m_pointerAugmentUserData, compositor, outputPlan);
    }
    std::vector<ViewId> after;
    addViewsOnMesh(compositor, outputPlan.draws, after);
    reportMeshes(compositor, before, after);
}

bool Renderer::isDesktopMoving(const Compositor& compositor, OutputId output) noexcept
{
    return compositor.isWorkspaceStreamActiveForOutput(output) || compositor.isDesktopPeekActive()
        || compositor.activeStripScrollForOutput(output) != nullptr;
}

void Renderer::buildMovingDesktopPlan(const Compositor& compositor, OutputId output, FrameArena& arena,
                                      FramePlan& framePlan)
{
    if (compositor.isWorkspaceStreamActiveForOutput(output)) {
        compositor.buildWorkspaceStreamPlan(output, arena, framePlan);
    } else if (compositor.isDesktopPeekActive()) {
        compositor.buildDesktopPeekPlan(output, arena, framePlan);
    } else {
        compositor.buildStripScrollPlan(output, arena, framePlan);
    }
}

void Renderer::decorateWindows(const Compositor& compositor, FramePlan& framePlan, OutputFramePlan& outputPlan)
{
    if (m_surfaceAugmentCb) {
        m_surfaceAugmentCb(m_surfaceAugmentUserData, compositor, framePlan, outputPlan);
    }
    const std::vector<RegisteredPassStage> stages = m_passStages;
    for (const RegisteredPassStage& stage : stages) {
        if (stage.callback && stage.kind == PassStageKind::SurfaceDecoration) {
            stage.callback(stage.userData, compositor, framePlan, outputPlan);
        }
    }
}

void Renderer::runDesktopPictureStages(const Compositor& compositor, FrameArena& arena, FramePlan& framePlan,
                                       std::size_t passIndex, OutputFramePlan& outputPlan)
{
    OutputFramePlan picture(arena.resource());
    {
        OffscreenPassPlan& pass = framePlan.offscreenPasses[passIndex];
        picture.output = pass.output;
        picture.pixelWidth = pass.pixelWidth;
        picture.pixelHeight = pass.pixelHeight;
        picture.scale = pass.scale;
        picture.hdrEnabled = outputPlan.hdrEnabled;
        picture.sdrBrightnessNits = outputPlan.sdrBrightnessNits;
        picture.colorDescription = outputPlan.colorDescription;
        picture.backgroundColor = pass.clearColor;
        picture.isOffscreenCapture = outputPlan.isOffscreenCapture;
        picture.isDesktopPicture = true;
        picture.windowShiftX = pass.windowShiftX;
        picture.windowShiftY = pass.windowShiftY;
        picture.stripShifts = std::move(pass.stripShifts);
        picture.renderDamagePx.add(RectI{0, 0, pass.pixelWidth, pass.pixelHeight});
        picture.draws = std::move(pass.draws);
        picture.customShaderDraws = std::move(pass.customShaderDraws);
        picture.wobblyMeshes = std::move(pass.wobblyMeshes);
        picture.quad3Ds = std::move(pass.quad3Ds);
        picture.blurClipRectsPx = std::move(pass.blurClipRectsPx);
    }
    decorateWindows(compositor, framePlan, picture);
    const std::vector<RegisteredPassStage> stages = m_passStages;
    for (const RegisteredPassStage& stage : stages) {
        if (stage.callback && stage.kind == PassStageKind::Animation) {
            stage.callback(stage.userData, compositor, framePlan, picture);
        }
    }
    // The stage adds passes, so the pass can be in another place of the memory now.
    OffscreenPassPlan& pass = framePlan.offscreenPasses[passIndex];
    pass.draws = std::move(picture.draws);
    pass.customShaderDraws = std::move(picture.customShaderDraws);
    pass.wobblyMeshes = std::move(picture.wobblyMeshes);
    pass.quad3Ds = std::move(picture.quad3Ds);
    pass.blurClipRectsPx = std::move(picture.blurClipRectsPx);
    if (picture.hasStaticBlur) {
        outputPlan.hasStaticBlur = true;
        outputPlan.staticBlurCacheRevision = picture.staticBlurCacheRevision;
        outputPlan.maxStaticBlurRadiusPx = std::max(outputPlan.maxStaticBlurRadiusPx, picture.maxStaticBlurRadiusPx);
    }
}

void Renderer::runMovingDesktopStages(const Compositor& compositor, FrameArena& arena, FramePlan& framePlan,
                                      std::size_t firstOffscreen, bool paintCursors)
{
    OutputFramePlan& outputPlan = framePlan.outputPasses.back();
    const std::size_t builtPasses = framePlan.offscreenPasses.size();
    const auto viewsOnMesh = [&] {
        std::vector<ViewId> views;
        addViewsOnMesh(compositor, outputPlan.draws, views);
        for (std::size_t p = firstOffscreen; p < builtPasses; ++p) {
            addViewsOnMesh(compositor, framePlan.offscreenPasses[p].draws, views);
        }
        return views;
    };
    const std::vector<ViewId> before = viewsOnMesh();
    for (std::size_t p = firstOffscreen; p < builtPasses; ++p) {
        if (framePlan.offscreenPasses[p].isDesktopPicture) {
            runDesktopPictureStages(compositor, arena, framePlan, p, outputPlan);
        }
    }
    if (outputPlan.hasFloatingWindows) {
        decorateWindows(compositor, framePlan, outputPlan);
    }
    if (m_planAugmentCb) {
        m_planAugmentCb(m_planAugmentUserData, compositor, outputPlan);
    }
    const std::vector<RegisteredPassStage> stages = m_passStages;
    for (const RegisteredPassStage& stage : stages) {
        if (stage.callback && stage.kind != PassStageKind::SurfaceDecoration
            && (paintCursors || stage.kind != PassStageKind::Pointer)) {
            stage.callback(stage.userData, compositor, framePlan, outputPlan);
        }
    }
    if (paintCursors && m_pointerAugmentCb) {
        m_pointerAugmentCb(m_pointerAugmentUserData, compositor, outputPlan);
    }
    reportMeshes(compositor, before, viewsOnMesh());
    // The picture of a moving desktop is never the buffer of one window.
    outputPlan.directScanoutEligible = false;
    outputPlan.directScanout.status = DirectScanoutStatus::Ineligible;
    outputPlan.overlayPlane.eligible = false;
    for (std::size_t p = firstOffscreen; p < framePlan.offscreenPasses.size(); ++p) {
        if (!framePlan.offscreenPasses[p].isDesktopPicture) {
            continue;
        }
        for (const QuadDrawItem& item : framePlan.offscreenPasses[p].draws) {
            if (item.op == DrawOpKind::BlurBackdrop && item.blur.optimizedStaticBackdrop && item.blur.isActive()) {
                outputPlan.hasStaticBlur = true;
                outputPlan.staticBlurCacheRevision = compositor.staticBackdropRevision();
                outputPlan.maxStaticBlurRadiusPx = std::max(outputPlan.maxStaticBlurRadiusPx, item.blur.radiusPx);
            }
        }
    }
    requestStaticBlurCache(compositor, arena, outputPlan);
}

bool Renderer::planMovingDesktop(Compositor& compositor, OutputId output, FramePlan& framePlan)
{
    const std::size_t offscreenCount = framePlan.offscreenPasses.size();
    const std::size_t outputCount = framePlan.outputPasses.size();
    for (int attempt = 0;; ++attempt) {
        buildMovingDesktopPlan(compositor, output, compositor.frameArena(), framePlan);
        if (framePlan.outputPasses.size() == outputCount) {
            return false;
        }
        runMovingDesktopStages(compositor, compositor.frameArena(), framePlan, offscreenCount, /*paintCursors=*/true);
        // When a shader takes over a window, its subsurfaces leave the mesh.
        if (!applyMeshReports(compositor, output) || attempt == 2) {
            return true;
        }
        while (framePlan.offscreenPasses.size() > offscreenCount) {
            framePlan.offscreenPasses.pop_back();
        }
        framePlan.outputPasses.pop_back();
    }
}

void Renderer::requestStaticBlurCache(const Compositor& compositor, FrameArena& arena, OutputFramePlan& outputPlan)
{
    if (!outputPlan.hasStaticBlur) {
        return;
    }
    const auto cache = m_staticBlurCaches.find(outputPlan.output);
    const QRhiTexture::Format format = outputPlan.hdrEnabled ? QRhiTexture::RGBA16F : QRhiTexture::RGBA8;
    if (cache == m_staticBlurCaches.end()
        || !cache->second.fits(QSize(outputPlan.pixelWidth, outputPlan.pixelHeight), format,
                               outputPlan.staticBlurCacheRevision, outputPlan.maxStaticBlurRadiusPx)) {
        compositor.buildStaticBackdropDraws(outputPlan.output, arena, outputPlan.staticBackdropDraws);
        outputPlan.rebuildStaticBlurCache = true;
    }
}

void Renderer::planOutput(Compositor& compositor, OutputId output, FramePlan& framePlan, OutputFramePlan& outputPlan,
                          std::uint64_t bufferKey)
{
    const std::size_t offscreenCountBefore = framePlan.offscreenPasses.size();
    compositor.buildOutputPlan(output, bufferKey, outputPlan);
    if (!m_surfaceAugmentCb && !m_planAugmentCb && !m_pointerAugmentCb && m_passStages.empty()
        && !compositor.hasWobblyMeshes()) {
        return;
    }
    // A shader can make the damage larger, and then it can take over a window. Each of them needs a new plan.
    for (int attempt = 0;; ++attempt) {
        const bool wasFullDamage = outputPlan.hasFullDamage();
        runRegisteredPassStages(compositor, framePlan, outputPlan);
        const bool isFullNow = !wasFullDamage && outputPlan.hasFullDamage();
        const bool changesMesh = !isFullNow && applyMeshReports(compositor, output);
        if ((!isFullNow && !changesMesh) || attempt == 2) {
            return;
        }
        if (isFullNow) {
            // A surface-extent shader expanded partial damage to full output.
            // Rebuild the plan with full output damage so undamaged windows and panels stay visible.
            if (const OutputHot* const oh = compositor.outputs().hot(output)) {
                compositor.damageGlobalRect(oh->logicalGeometry);
            }
        }
        while (framePlan.offscreenPasses.size() > offscreenCountBefore) {
            framePlan.offscreenPasses.pop_back();
        }
        outputPlan.draws.clear();
        outputPlan.debugOverlays.clear();
        outputPlan.staticBackdropDraws.clear();
        outputPlan.wobblyMeshes.clear();
        outputPlan.quad3Ds.clear();
        outputPlan.needsDepthBuffer = false;
        outputPlan.customShaderDraws.clear();
        outputPlan.pointerTrailDraws.clear();
        outputPlan.viewLayers.clear();
        outputPlan.renderDamagePx.clear();
        outputPlan.fbDamageClipsPx.clear();
        outputPlan.clearDamagePx.clear();
        compositor.buildOutputPlan(output, bufferKey, outputPlan);
    }
}

void Renderer::onOutputAdded(OutputId id, std::int32_t pixelWidth, std::int32_t pixelHeight)
{
    if (!m_initialized || !id.isValid() || pixelWidth <= 0 || pixelHeight <= 0) {
        return;
    }
    if (m_dmabufSwapchains.find(id) != m_dmabufSwapchains.end()) {
        // DmabufSwapchain resizes on the next renderFrame() with live backend format preferences.
        return;
    }
    auto& sc = m_swapchains[id];
    if (!sc) {
        sc = std::make_unique<HeadlessSwapchain>();
    }
    (void)sc->ensureSize(m_device->rhi(), QSize(pixelWidth, pixelHeight));
}

void Renderer::onOutputUpdated(OutputId id, std::int32_t pixelWidth, std::int32_t pixelHeight)
{
    if (auto it = m_dmabufFailedSizes.find(id);
        it != m_dmabufFailedSizes.end() && it->second != QSize(pixelWidth, pixelHeight)) {
        m_dmabufFailedSizes.erase(it);
    }
    onOutputAdded(id, pixelWidth, pixelHeight);
}

void Renderer::onOutputRemoved(OutputId id)
{
    if (const auto rit = m_recordings.find(id); rit != m_recordings.end()) {
        // The swapchain goes away with the output, so the stream ends with the frames it has.
        (void)readBackPendingRecording(rit->second);
        endRecording(id, m_attachedCompositor ? m_attachedCompositor->currentMonotonicNs() : 0,
                     QStringLiteral("the output went away"));
    }
    if (const auto git = m_outputGammaLuts.find(id); git != m_outputGammaLuts.end()) {
        if (m_device) {
            if (git->second.srb) {
                m_device->deferredDestroy().enqueue(std::move(git->second.srb), m_frameSerial);
            }
            if (git->second.texture) {
                m_device->deferredDestroy().enqueue(std::move(git->second.texture), m_frameSerial);
            }
        }
        m_outputGammaLuts.erase(git);
    }
    if (auto bit = m_staticBlurCaches.find(id); bit != m_staticBlurCaches.end()) {
        releaseStaticBlurCache(bit->second);
        m_staticBlurCaches.erase(bit);
    }
    m_dmabufFailedSizes.erase(id);
    std::erase_if(m_lastSceneFrames, [id](const RenderTargetPool::OutputSceneFrame& scene) {
        return scene.output == id;
    });
    m_lastPresentedWasDirectScanout.erase(id);
    m_lastPresentedUsedOverlay.erase(id);
    m_lastPresentedHadPointerTrail.erase(id);
    m_lastOverlayRectPx.erase(id);
    if (m_secondaryGpuOutputs.erase(id) > 0 || m_secondaryGpuBlitter.hasOutput(id)) {
        if (auto dit = m_dmabufSwapchains.find(id); dit != m_dmabufSwapchains.end()) {
            if (dit->second) {
                struct PrimaryRetireCtx
                {
                    SecondaryGpuBlitter* blitter = nullptr;
                    OutputId outputId;
                } pctx{&m_secondaryGpuBlitter, id};
                dit->second->reset(
                    [](void* ud, std::uint64_t key) {
                        auto* c = static_cast<PrimaryRetireCtx*>(ud);
                        if (c && c->blitter) {
                            c->blitter->retirePrimaryBuffer(c->outputId, key);
                        }
                    },
                    &pctx);
            }
            m_dmabufSwapchains.erase(dit);
        }
        if (IBackend* const backend = m_attachedCompositor ? m_attachedCompositor->backend() : nullptr) {
            struct BackendRetireCtx
            {
                IBackend* backend = nullptr;
                OutputId outputId;
            } bctx{backend, id};
            m_secondaryGpuBlitter.onOutputRemoved(
                id,
                [](void* ud, std::uint64_t key) {
                    auto* c = static_cast<BackendRetireCtx*>(ud);
                    if (c && c->backend) {
                        c->backend->retireDmabufBuffer(c->outputId, key);
                    }
                },
                &bctx);
        } else {
            m_secondaryGpuBlitter.onOutputRemoved(id);
        }
    } else {
        m_dmabufSwapchains.erase(id);
    }
    if (auto it = m_swapchains.find(id); it != m_swapchains.end()) {
        if (m_device && m_device->rhi()) {
            m_device->rhi()->finish();
        }
        m_swapchains.erase(it);
    }
}

void Renderer::onSurfaceDestroyed(SurfaceId id)
{
    for (const PendingSnapshotCopy& c : m_pendingSnapshotCopies) {
        if (c.sourceSurface == id) {
            updateExternalTexture(c.externalId, nullptr, false);
        }
    }
    m_pendingSnapshotCopies.erase(std::remove_if(m_pendingSnapshotCopies.begin(), m_pendingSnapshotCopies.end(),
                                                 [id](const PendingSnapshotCopy& c) {
                                                     return c.sourceSurface == id;
                                                 }),
                                  m_pendingSnapshotCopies.end());
    auto it = m_surfaceTextures.find(id);
    if (it == m_surfaceTextures.end()) {
        return;
    }
    if (it->second.texture) {
        m_customShaders.invalidateExternalTexture(it->second.texture.get());
    }
    if (m_device) {
        m_device->deferredDestroy().enqueue(std::move(it->second.srb), m_frameSerial);
        m_device->deferredDestroy().enqueue(std::move(it->second.texture), m_frameSerial);
    }
    m_surfaceTextures.erase(it);
}

std::uint64_t Renderer::registerExternalTexture(QRhiTexture* texture, bool yInverted,
                                                std::optional<ColorImageDescription> color)
{
    if (!m_initialized) {
        return 0;
    }
    const std::uint64_t id = m_nextExternalTextureId++;
    ExternalTextureEntry entry;
    entry.texture = texture;
    entry.yInverted = yInverted;
    entry.color = std::move(color);
    m_externalTextures.emplace(id, std::move(entry));
    return id;
}

void Renderer::addWidePicture(std::uint64_t id, std::unique_ptr<QRhiTexture> texture, bool yInverted,
                              const ColorImageDescription& color)
{
    if (!texture || !m_externalTextures.contains(id)) {
        return;
    }
    WidePicture& picture = m_widePictures[id].emplace_back();
    picture.texture = std::move(texture);
    picture.entry.texture = picture.texture.get();
    picture.entry.yInverted = yInverted;
    picture.entry.color = color;
}

bool Renderer::externalTextureHasWideColors(std::uint64_t id) const noexcept
{
    const auto it = m_externalTextures.find(id);
    return m_widePictures.contains(id) || (it != m_externalTextures.end() && it->second.color);
}

void Renderer::describeRawSnapshot(std::uint64_t id, const Compositor& compositor, SurfaceId surface)
{
    const SurfaceHot* const sh = compositor.surfaces().hot(surface);
    const auto it = m_externalTextures.find(id);
    if (!sh || it == m_externalTextures.end()) {
        return;
    }
    it->second.formatFlags = clientFormatFlags(sh->committed);
    if (sh->committed.hasColorDescription && !sh->committed.colorDescription.isDefaultSrgb()) {
        it->second.color = sh->committed.colorDescription;
    }
}

Renderer::ExternalPicture Renderer::externalPictureFor(std::uint64_t id, const TargetColors& target)
{
    const auto it = m_externalTextures.find(id);
    if (it == m_externalTextures.end()) {
        return {};
    }
    ExternalTextureEntry* entry = &it->second;
    if (const auto wide = m_widePictures.find(id); target.isWide() && wide != m_widePictures.end()) {
        // The output can get other settings after the capture. Then a conversion of the first picture is the closest.
        const auto exact = std::ranges::find_if(wide->second, [&](const WidePicture& picture) {
            return target.takesUnchanged(&*picture.entry.color);
        });
        const auto ofOutput =
            exact != wide->second.end() ? exact : std::ranges::find_if(wide->second, [&](const WidePicture& picture) {
                return target.isOfSameOutput(*picture.entry.color);
            });
        entry = &(ofOutput != wide->second.end() ? ofOutput : wide->second.begin())->entry;
    }
    return {entry, entry->color ? &*entry->color : nullptr};
}

bool Renderer::bindClientTexture(const Compositor& compositor, const QuadDrawItem& item, PreparedDraw& draw)
{
    if (ClientDmabufPool::ImportedEntry* const dmabuf =
            item.buffer.isValid() ? m_dmabufPool.entry(item.buffer) : nullptr) {
        if (!dmabuf->acquired || (dmabuf->isYuv ? !ensureDmabufYuvSrb(*dmabuf) : !ensureDmabufSrb(*dmabuf))) {
            return false;
        }
        draw.useYuvShader = dmabuf->isYuv;
        draw.dmabufTex = dmabuf;
        return true;
    }
    const BufferHot* const buffer = item.buffer.isValid() ? compositor.buffers().hot(item.buffer) : nullptr;
    if (buffer && buffer->isDmabuf) {
        // Never fall back to a stale SHM texture for a scanout-only or unimported dma-buf.
        return false;
    }
    const auto it = m_surfaceTextures.find(item.surface);
    if (it == m_surfaceTextures.end() || !ensureSurfaceSrb(it->second)) {
        return false;
    }
    draw.surfaceTex = &it->second;
    return true;
}

void Renderer::pushFlatDraw(QuadDrawItem item, const ColorImageDescription* source, const TargetColors& target,
                            const QSize& targetSize, PreparedDraw& draw, std::uint32_t& nextUboSlot)
{
    if (source) {
        item.hasColorDescription = true;
        item.colorDescription = *source;
    }
    draw.useColorShader = !draw.useYuvShader && item.op != DrawOpKind::SolidRect && item.op != DrawOpKind::BlurBackdrop
        && needsColorShader(item, source, target);
    draw.uboSlot = nextUboSlot++;
    std::byte* const ubo = m_uboStaging.data() + static_cast<std::size_t>(draw.uboSlot) * m_uboStride;
    if (draw.useYuvShader || draw.useColorShader) {
        ColorParamsStd140 params{};
        fillColorParams(item, target, targetSize.width(), targetSize.height(), draw.useYuvShader, params,
                        draw.dmabufTex ? draw.dmabufTex->width : 0, draw.dmabufTex ? draw.dmabufTex->height : 0);
        std::memcpy(ubo, &params, sizeof(params));
        return;
    }
    if (item.op == DrawOpKind::SolidRect
        && (target.isLinear() || item.hasColorDescription
            || item.colorRepresentation.alphaMode != AlphaMode::PremultipliedElectrical)) {
        item.colorRgba = convertSolidColorForOutput(item, target);
    }
    QuadParamsStd140 params{};
    fillQuadParams(item, targetSize.width(), targetSize.height(), params);
    std::memcpy(ubo, &params, sizeof(params));
}

void Renderer::updateExternalTexture(std::uint64_t id, QRhiTexture* texture, bool yInverted)
{
    auto it = m_externalTextures.find(id);
    if (it == m_externalTextures.end()) {
        return;
    }
    if (it->second.texture != texture) {
        if (it->second.texture) {
            m_customShaders.invalidateExternalTexture(it->second.texture);
        }
        if (m_device && it->second.srb) {
            m_device->deferredDestroy().enqueue(std::move(it->second.srb), m_frameSerial);
        } else {
            it->second.srb.reset();
        }
        it->second.texture = texture;
        it->second.srbUboGeneration = 0;
        m_externalTextureCopySerial.erase(id);
    }
    it->second.yInverted = yInverted;
}

void Renderer::unregisterExternalTexture(std::uint64_t id)
{
    m_externalTextureCopySerial.erase(id);
    if (const auto wide = m_widePictures.find(id); wide != m_widePictures.end()) {
        for (WidePicture& picture : wide->second) {
            m_customShaders.invalidateExternalTexture(picture.texture.get());
            if (m_device) {
                m_device->deferredDestroy().enqueue(std::move(picture.entry.srb), m_frameSerial);
                m_device->deferredDestroy().enqueue(std::move(picture.texture), m_frameSerial);
            }
        }
        m_widePictures.erase(wide);
    }
    auto it = m_externalTextures.find(id);
    if (it == m_externalTextures.end()) {
        return;
    }
    if (it->second.texture) {
        m_customShaders.invalidateExternalTexture(it->second.texture);
    }
    if (m_device && it->second.srb) {
        m_device->deferredDestroy().enqueue(std::move(it->second.srb), m_frameSerial);
    }
    m_externalTextures.erase(it);
}

QRhiTexture* Renderer::surfaceTextureForView(const Compositor& compositor, ViewId viewId) const noexcept
{
    const ViewHot* const vh = compositor.views().hot(viewId);
    if (!vh || !vh->mapped || !vh->surface.isValid()) {
        return nullptr;
    }
    const SurfaceHot* const sh = compositor.surfaces().hot(vh->surface);
    if (!sh || !sh->committed.mapped) {
        return nullptr;
    }
    if (sh->committed.isDmabuf) {
        if (!sh->committed.buffer.isValid()) {
            return nullptr;
        }
        const ClientDmabufPool::ImportedEntry* dmabuf = m_dmabufPool.entry(sh->committed.buffer);
        return (dmabuf && dmabuf->acquired) ? dmabuf->texture.get() : nullptr;
    }
    if (const auto it = m_surfaceTextures.find(vh->surface); it != m_surfaceTextures.end()) {
        return it->second.texture.get();
    }
    return nullptr;
}

bool Renderer::ensureExternalSrb(ExternalTextureEntry& entry)
{
    if (!entry.texture || !m_ubo || !m_sampler || !m_device || !m_device->rhi()) {
        return false;
    }
    if (entry.srb && entry.srbUboGeneration == m_uboGeneration) {
        return true;
    }
    if (entry.srb) {
        m_device->deferredDestroy().enqueue(std::move(entry.srb), m_frameSerial);
    }
    entry.srb.reset(m_device->rhi()->newShaderResourceBindings());
    const auto uboStages = QRhiShaderResourceBinding::VertexStage | QRhiShaderResourceBinding::FragmentStage;
    entry.srb->setBindings({
        QRhiShaderResourceBinding::uniformBufferWithDynamicOffset(0, uboStages, m_ubo.get(), sizeof(ColorParamsStd140)),
        QRhiShaderResourceBinding::sampledTexture(1, QRhiShaderResourceBinding::FragmentStage, entry.texture,
                                                  m_sampler.get()),
    });
    if (!entry.srb->create()) {
        entry.srb.reset();
        return false;
    }
    entry.srbUboGeneration = m_uboGeneration;
    return true;
}

bool Renderer::ensureUboCapacity(std::size_t requiredDraws)
{
    if (requiredDraws <= m_uboCapacityDraws && m_ubo && m_solidSrb && m_whiteFallbackSrb) {
        return true;
    }

    QRhi* rhi = m_device->rhi();
    std::size_t newCap = std::max<std::size_t>(256, m_uboCapacityDraws);
    while (newCap < requiredDraws) {
        newCap *= 2;
    }

    const std::size_t byteSize = newCap * m_uboStride;
    if (byteSize > static_cast<std::size_t>(std::numeric_limits<quint32>::max())) {
        return false;
    }

    auto newUbo = std::unique_ptr<QRhiBuffer>(
        rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, static_cast<quint32>(byteSize)));
    if (!newUbo || !newUbo->create()) {
        return false;
    }

    const auto uboStages = QRhiShaderResourceBinding::VertexStage | QRhiShaderResourceBinding::FragmentStage;
    auto newSolidSrb = std::unique_ptr<QRhiShaderResourceBindings>(rhi->newShaderResourceBindings());
    newSolidSrb->setBindings({
        QRhiShaderResourceBinding::uniformBufferWithDynamicOffset(0, uboStages, newUbo.get(), sizeof(QuadParamsStd140)),
    });
    if (!newSolidSrb->create()) {
        return false;
    }

    auto newWhiteSrb = std::unique_ptr<QRhiShaderResourceBindings>(rhi->newShaderResourceBindings());
    newWhiteSrb->setBindings({
        QRhiShaderResourceBinding::uniformBufferWithDynamicOffset(0, uboStages, newUbo.get(),
                                                                  sizeof(ColorParamsStd140)),
        QRhiShaderResourceBinding::sampledTexture(1, QRhiShaderResourceBinding::FragmentStage, m_whiteFallbackTex.get(),
                                                  m_sampler.get()),
    });
    if (!newWhiteSrb->create()) {
        return false;
    }

    if (m_whiteFallbackSrb) {
        m_device->deferredDestroy().enqueue(std::move(m_whiteFallbackSrb), m_frameSerial);
    }
    if (m_solidSrb) {
        m_device->deferredDestroy().enqueue(std::move(m_solidSrb), m_frameSerial);
    }
    if (m_ubo) {
        m_device->deferredDestroy().enqueue(std::move(m_ubo), m_frameSerial);
    }

    m_ubo = std::move(newUbo);
    m_solidSrb = std::move(newSolidSrb);
    m_whiteFallbackSrb = std::move(newWhiteSrb);
    m_uboCapacityDraws = newCap;
    ++m_uboGeneration;
    m_uboStaging.resize(byteSize);
    return true;
}

bool Renderer::ensureSurfaceSrb(SurfaceTextureEntry& entry)
{
    if (!entry.texture || !m_ubo) {
        return false;
    }
    if (entry.srb && entry.srbUboGeneration == m_uboGeneration) {
        return true;
    }

    QRhi* rhi = m_device->rhi();
    const auto uboStages = QRhiShaderResourceBinding::VertexStage | QRhiShaderResourceBinding::FragmentStage;
    auto newSrb = std::unique_ptr<QRhiShaderResourceBindings>(rhi->newShaderResourceBindings());
    newSrb->setBindings({
        QRhiShaderResourceBinding::uniformBufferWithDynamicOffset(0, uboStages, m_ubo.get(), sizeof(ColorParamsStd140)),
        QRhiShaderResourceBinding::sampledTexture(1, QRhiShaderResourceBinding::FragmentStage, entry.texture.get(),
                                                  m_sampler.get()),
    });
    if (!newSrb->create()) {
        return false;
    }

    if (entry.srb) {
        m_device->deferredDestroy().enqueue(std::move(entry.srb), m_frameSerial);
    }
    entry.srb = std::move(newSrb);
    entry.srbUboGeneration = m_uboGeneration;
    return true;
}

bool Renderer::ensureDmabufSrb(ClientDmabufPool::ImportedEntry& entry)
{
    if (!entry.texture || !m_ubo) {
        return false;
    }
    if (entry.srb && entry.srbUboGeneration == m_uboGeneration) {
        return true;
    }

    QRhi* rhi = m_device->rhi();
    const auto uboStages = QRhiShaderResourceBinding::VertexStage | QRhiShaderResourceBinding::FragmentStage;
    auto newSrb = std::unique_ptr<QRhiShaderResourceBindings>(rhi->newShaderResourceBindings());
    newSrb->setBindings({
        QRhiShaderResourceBinding::uniformBufferWithDynamicOffset(0, uboStages, m_ubo.get(), sizeof(ColorParamsStd140)),
        QRhiShaderResourceBinding::sampledTexture(1, QRhiShaderResourceBinding::FragmentStage, entry.texture.get(),
                                                  m_sampler.get()),
    });
    if (!newSrb->create()) {
        return false;
    }

    if (entry.srb) {
        m_device->deferredDestroy().enqueue(std::move(entry.srb), m_frameSerial);
    }
    entry.srb = std::move(newSrb);
    entry.srbUboGeneration = m_uboGeneration;
    return true;
}

bool Renderer::ensureDmabufYuvSrb(ClientDmabufPool::ImportedEntry& entry)
{
    if (!entry.isYuv || !entry.texture || !entry.yuvPlane1Tex || !m_ubo) {
        return false;
    }
    if (entry.yuvSrb && entry.yuvSrbUboGeneration == m_uboGeneration) {
        return true;
    }

    QRhi* rhi = m_device->rhi();
    QRhiTexture* const plane2 = entry.yuvPlane2Tex ? entry.yuvPlane2Tex.get() : m_whiteFallbackTex.get();
    const auto uboStages = QRhiShaderResourceBinding::VertexStage | QRhiShaderResourceBinding::FragmentStage;
    auto newSrb = std::unique_ptr<QRhiShaderResourceBindings>(rhi->newShaderResourceBindings());
    newSrb->setBindings({
        QRhiShaderResourceBinding::uniformBufferWithDynamicOffset(0, uboStages, m_ubo.get(), sizeof(ColorParamsStd140)),
        QRhiShaderResourceBinding::sampledTexture(1, QRhiShaderResourceBinding::FragmentStage, entry.texture.get(),
                                                  m_sampler.get()),
        QRhiShaderResourceBinding::sampledTexture(2, QRhiShaderResourceBinding::FragmentStage, entry.yuvPlane1Tex.get(),
                                                  m_sampler.get()),
        QRhiShaderResourceBinding::sampledTexture(3, QRhiShaderResourceBinding::FragmentStage, plane2, m_sampler.get()),
    });
    if (!newSrb->create()) {
        return false;
    }

    if (entry.yuvSrb) {
        m_device->deferredDestroy().enqueue(std::move(entry.yuvSrb), m_frameSerial);
    }
    entry.yuvSrb = std::move(newSrb);
    entry.yuvSrbUboGeneration = m_uboGeneration;
    return true;
}

Renderer::GammaLutEntry* Renderer::uploadOutputGammaLut(Compositor& compositor, OutputId outputId,
                                                        QRhiCommandBuffer* cb)
{
    if (compositor.backend() && compositor.backend()->supportsHardwareGamma(outputId)) {
        return nullptr;
    }
    const OutputHot* const oh = compositor.outputs().hot(outputId);
    const OutputCold* const oc = compositor.outputs().cold(outputId);
    const bool hasValidLut = oh && oc && oh->nightLightEnabled && oh->gammaGeneration != 0 && !oc->gammaRed.empty()
        && oc->gammaRed.size() == oc->gammaGreen.size() && oc->gammaRed.size() == oc->gammaBlue.size();
    if (!hasValidLut) {
        if (const auto git = m_outputGammaLuts.find(outputId); git != m_outputGammaLuts.end()) {
            if (m_device) {
                if (git->second.srb) {
                    m_device->deferredDestroy().enqueue(std::move(git->second.srb), m_frameSerial);
                }
                if (git->second.texture) {
                    m_device->deferredDestroy().enqueue(std::move(git->second.texture), m_frameSerial);
                }
            }
            m_outputGammaLuts.erase(git);
        }
        return nullptr;
    }
    // Keep DPMS-off outputs pure black without discarding the cached LUT entry.
    if (!oh->powerOn) {
        return nullptr;
    }

    const std::int32_t lutSize = static_cast<std::int32_t>(oc->gammaRed.size());
    GammaLutEntry& entry = m_outputGammaLuts[outputId];
    if (entry.texture && entry.lutSize == lutSize && entry.uploadedGeneration == oh->gammaGeneration) {
        return &entry;
    }

    QRhi* const rhi = m_device->rhi();
    if (!entry.texture || entry.lutSize != lutSize) {
        if (entry.srb) {
            m_device->deferredDestroy().enqueue(std::move(entry.srb), m_frameSerial);
        }
        if (entry.texture) {
            m_customShaders.invalidateExternalTexture(entry.texture.get());
            m_device->deferredDestroy().enqueue(std::move(entry.texture), m_frameSerial);
        }
        entry.srbSceneTargetId = 0;
        entry.srbSceneTexture = nullptr;
        entry.texture.reset(rhi->newTexture(QRhiTexture::RGBA32F, QSize(lutSize, 1), 1, {}));
        if (!entry.texture || !entry.texture->create()) {
            entry.texture.reset();
            entry.lutSize = 0;
            return nullptr;
        }
        entry.lutSize = lutSize;
    }

    QByteArray lutBytes(static_cast<qsizetype>(lutSize) * 4 * static_cast<qsizetype>(sizeof(float)), Qt::Uninitialized);
    auto* const dst = reinterpret_cast<float*>(lutBytes.data());
    constexpr float kInvMax16 = 1.0f / 65535.0f;
    for (std::int32_t i = 0; i < lutSize; ++i) {
        dst[i * 4 + 0] = static_cast<float>(oc->gammaRed[static_cast<std::size_t>(i)]) * kInvMax16;
        dst[i * 4 + 1] = static_cast<float>(oc->gammaGreen[static_cast<std::size_t>(i)]) * kInvMax16;
        dst[i * 4 + 2] = static_cast<float>(oc->gammaBlue[static_cast<std::size_t>(i)]) * kInvMax16;
        dst[i * 4 + 3] = 1.0f;
    }

    QRhiTextureSubresourceUploadDescription subDesc(lutBytes.constData(), static_cast<quint32>(lutBytes.size()));
    subDesc.setSourceSize(QSize(lutSize, 1));
    QRhiTextureUploadEntry uploadEntry(0, 0, subDesc);
    QRhiTextureUploadDescription uploadDesc({uploadEntry});
    QRhiResourceUpdateBatch* const batch = rhi->nextResourceUpdateBatch();
    batch->uploadTexture(entry.texture.get(), uploadDesc);
    cb->resourceUpdate(batch);
    entry.uploadedGeneration = oh->gammaGeneration;
    return &entry;
}

bool Renderer::ensureGammaSrb(GammaLutEntry& entry, const PooledRenderTarget& sceneRt, bool useLinearSampler)
{
    QRhiTexture* const sceneTexture = sceneRt.texture.get();
    if (!entry.texture || !sceneTexture || !m_ubo || sceneRt.id == 0) {
        return false;
    }
    if (entry.srb && entry.srbUboGeneration == m_uboGeneration && entry.srbSceneTargetId == sceneRt.id
        && entry.srbSceneTexture == sceneTexture && entry.srbLinearSampler == useLinearSampler) {
        return true;
    }
    QRhi* const rhi = m_device->rhi();
    const auto uboStages = QRhiShaderResourceBinding::VertexStage | QRhiShaderResourceBinding::FragmentStage;
    auto newSrb = std::unique_ptr<QRhiShaderResourceBindings>(rhi->newShaderResourceBindings());
    QRhiSampler* const sceneSampler = useLinearSampler ? m_sampler.get() : m_nearestSampler.get();
    newSrb->setBindings({
        QRhiShaderResourceBinding::uniformBufferWithDynamicOffset(0, uboStages, m_ubo.get(), sizeof(QuadParamsStd140)),
        QRhiShaderResourceBinding::sampledTexture(1, QRhiShaderResourceBinding::FragmentStage, sceneTexture,
                                                  sceneSampler),
        QRhiShaderResourceBinding::sampledTexture(2, QRhiShaderResourceBinding::FragmentStage, entry.texture.get(),
                                                  m_nearestSampler.get()),
    });
    if (!newSrb->create()) {
        return false;
    }
    if (entry.srb) {
        m_device->deferredDestroy().enqueue(std::move(entry.srb), m_frameSerial);
    }
    entry.srb = std::move(newSrb);
    entry.srbUboGeneration = m_uboGeneration;
    entry.srbSceneTargetId = sceneRt.id;
    entry.srbSceneTexture = sceneTexture;
    entry.srbLinearSampler = useLinearSampler;
    return true;
}

QRhiGraphicsPipeline* Renderer::pipelineFor(QRhiRenderPassDescriptor* rpDesc, PipelineKind kind, DrawBlend blend)
{
    if (!rpDesc) {
        return nullptr;
    }
    const QVector<quint32> rpFormat = rpDesc->serializedFormat();
    for (const auto& entry : m_pipelines) {
        if (entry.key.kind == kind && entry.key.blend == blend && entry.key.rpFormat == rpFormat) {
            return entry.pipeline.get();
        }
    }

    QRhi* rhi = m_device->rhi();
    auto pipe = std::unique_ptr<QRhiGraphicsPipeline>(rhi->newGraphicsPipeline());
    pipe->setTopology(kind == PipelineKind::Wobbly ? QRhiGraphicsPipeline::Triangles
                                                   : QRhiGraphicsPipeline::TriangleStrip);
    pipe->setCullMode(QRhiGraphicsPipeline::None);
    pipe->setFlags(QRhiGraphicsPipeline::UsesScissor);

    switch (kind) {
    case PipelineKind::GammaLut:
        pipe->setShaderStages({
            {QRhiShaderStage::Vertex, m_quadVert},
            {QRhiShaderStage::Fragment, m_gammaFrag},
        });
        pipe->setShaderResourceBindings(m_gammaLayoutSrb.get());
        break;
    case PipelineKind::BoxShadow:
        pipe->setShaderStages({
            {QRhiShaderStage::Vertex, m_solidVert},
            {QRhiShaderStage::Fragment, m_boxShadowFrag},
        });
        pipe->setShaderResourceBindings(m_solidLayoutSrb.get());
        break;
    case PipelineKind::KawaseDown:
        pipe->setShaderStages({
            {QRhiShaderStage::Vertex, m_quadVert},
            {QRhiShaderStage::Fragment, m_kawaseDownFrag},
        });
        pipe->setShaderResourceBindings(m_texturedLayoutSrb.get());
        break;
    case PipelineKind::KawaseUp:
        pipe->setShaderStages({
            {QRhiShaderStage::Vertex, m_quadVert},
            {QRhiShaderStage::Fragment, m_kawaseUpFrag},
        });
        pipe->setShaderResourceBindings(m_texturedLayoutSrb.get());
        break;
    case PipelineKind::BlurComposite:
        pipe->setShaderStages({
            {QRhiShaderStage::Vertex, m_quadVert},
            {QRhiShaderStage::Fragment, m_blurCompositeFrag},
        });
        pipe->setShaderResourceBindings(m_blurCompositeLayoutSrb.get());
        break;
    case PipelineKind::Wobbly:
        pipe->setShaderStages({
            {QRhiShaderStage::Vertex, m_wobblyVert},
            {QRhiShaderStage::Fragment, m_wobblyFrag},
        });
        pipe->setShaderResourceBindings(m_wobblyLayoutSrb.get());
        break;
    case PipelineKind::ColorTextured:
        pipe->setShaderStages({
            {QRhiShaderStage::Vertex, m_quadVert},
            {QRhiShaderStage::Fragment, m_colorQuadFrag},
        });
        pipe->setShaderResourceBindings(m_texturedLayoutSrb.get());
        break;
    case PipelineKind::YuvTextured:
        pipe->setShaderStages({
            {QRhiShaderStage::Vertex, m_quadVert},
            {QRhiShaderStage::Fragment, m_yuvQuadFrag},
        });
        pipe->setShaderResourceBindings(m_yuvLayoutSrb.get());
        break;
    case PipelineKind::HdrEncode:
        pipe->setShaderStages({
            {QRhiShaderStage::Vertex, m_quadVert},
            {QRhiShaderStage::Fragment, m_hdrEncodeFrag},
        });
        pipe->setShaderResourceBindings(m_texturedLayoutSrb.get());
        break;
    case PipelineKind::AccessibilityZoom:
        pipe->setShaderStages({
            {QRhiShaderStage::Vertex, m_quadVert},
            {QRhiShaderStage::Fragment, m_accessibilityZoomFrag},
        });
        pipe->setShaderResourceBindings(m_texturedLayoutSrb.get());
        break;
    case PipelineKind::Quad3DCullBack:
    case PipelineKind::Quad3DNoCull:
        pipe->setShaderStages({
            {QRhiShaderStage::Vertex, m_quad3dVert},
            {QRhiShaderStage::Fragment, m_quad3dFrag},
        });
        pipe->setShaderResourceBindings(m_texturedLayoutSrb.get());
        // Unit quad strip (TL, TR, BL, BR) winds clockwise on screen for front faces.
        pipe->setFrontFace(QRhiGraphicsPipeline::CW);
        pipe->setCullMode(kind == PipelineKind::Quad3DCullBack ? QRhiGraphicsPipeline::Back
                                                               : QRhiGraphicsPipeline::None);
        pipe->setDepthTest(true);
        pipe->setDepthWrite(blend == DrawBlend::DepthOnly);
        pipe->setDepthOp(QRhiGraphicsPipeline::LessOrEqual);
        if (blend == DrawBlend::DepthOnly) {
            // The parts of a window are in one plane. Each of them is in front of the depth of the parts below it.
            pipe->setDepthBias(16);
            pipe->setSlopeScaledDepthBias(1.0f);
        }
        break;
    case PipelineKind::Textured:
        pipe->setShaderStages({
            {QRhiShaderStage::Vertex, m_quadVert},
            {QRhiShaderStage::Fragment, m_quadFrag},
        });
        pipe->setShaderResourceBindings(m_texturedLayoutSrb.get());
        break;
    case PipelineKind::Solid:
    default:
        pipe->setShaderStages({
            {QRhiShaderStage::Vertex, m_solidVert},
            {QRhiShaderStage::Fragment, m_solidFrag},
        });
        pipe->setShaderResourceBindings(m_solidLayoutSrb.get());
        break;
    }

    QRhiVertexInputLayout inputLayout;
    inputLayout.setBindings({QRhiVertexInputBinding(2 * sizeof(float))});
    inputLayout.setAttributes({QRhiVertexInputAttribute(0, 0, QRhiVertexInputAttribute::Float2, 0)});
    pipe->setVertexInputLayout(inputLayout);

    QRhiGraphicsPipeline::TargetBlend targetBlend;
    targetBlend.enable = blend != DrawBlend::Replace;
    if (targetBlend.enable) {
        const auto source = blend == DrawBlend::Fade ? QRhiGraphicsPipeline::Zero : QRhiGraphicsPipeline::One;
        const auto below = blend == DrawBlend::Add ? QRhiGraphicsPipeline::One : QRhiGraphicsPipeline::OneMinusSrcAlpha;
        targetBlend.srcColor = source;
        targetBlend.dstColor = below;
        targetBlend.opColor = QRhiGraphicsPipeline::Add;
        targetBlend.srcAlpha = source;
        targetBlend.dstAlpha = below;
        targetBlend.opAlpha = QRhiGraphicsPipeline::Add;
    }
    if (blend == DrawBlend::DepthOnly) {
        targetBlend.colorWrite = {};
    }
    pipe->setTargetBlends({targetBlend});
    pipe->setRenderPassDescriptor(rpDesc);

    if (!pipe->create()) {
        qCWarning(lcPhosphorRenderer) << "Failed to create QRhiGraphicsPipeline (kind=" << static_cast<int>(kind)
                                      << "blend=" << static_cast<int>(blend) << ")";
        return nullptr;
    }

    QRhiGraphicsPipeline* raw = pipe.get();
    m_pipelines.push_back(PipelineEntry{PipelineKey{rpFormat, kind, blend}, std::move(pipe)});
    return raw;
}

void Renderer::releasePackCopy(StaticBlurCacheEntry::PackCopy& copy)
{
    if (copy.texture) {
        m_customShaders.invalidateExternalTexture(copy.texture.get());
    }
    if (m_device) {
        m_device->deferredDestroy().enqueue(std::move(copy.target), m_frameSerial);
        m_device->deferredDestroy().enqueue(std::move(copy.rpDesc), m_frameSerial);
        m_device->deferredDestroy().enqueue(std::move(copy.texture), m_frameSerial);
    }
    copy = {};
}

void Renderer::releaseStaticBlurCache(StaticBlurCacheEntry& cache)
{
    if (cache.noBlurTex) {
        m_customShaders.invalidateExternalTexture(cache.noBlurTex.get());
    }
    if (cache.blurTex) {
        m_customShaders.invalidateExternalTexture(cache.blurTex.get());
    }
    releasePackCopy(cache.noBlurForPacks);
    releasePackCopy(cache.blurForPacks);
    if (m_device) {
        if (cache.noBlurRt) {
            m_device->deferredDestroy().enqueue(std::move(cache.noBlurRt), m_frameSerial);
        }
        if (cache.noBlurRpDesc) {
            m_device->deferredDestroy().enqueue(std::move(cache.noBlurRpDesc), m_frameSerial);
        }
        if (cache.noBlurTex) {
            m_device->deferredDestroy().enqueue(std::move(cache.noBlurTex), m_frameSerial);
        }
        if (cache.blurRt) {
            m_device->deferredDestroy().enqueue(std::move(cache.blurRt), m_frameSerial);
        }
        if (cache.blurRpDesc) {
            m_device->deferredDestroy().enqueue(std::move(cache.blurRpDesc), m_frameSerial);
        }
        if (cache.blurTex) {
            m_device->deferredDestroy().enqueue(std::move(cache.blurTex), m_frameSerial);
        }
    } else {
        cache.noBlurRt.reset();
        cache.noBlurRpDesc.reset();
        cache.noBlurTex.reset();
        cache.blurRt.reset();
        cache.blurRpDesc.reset();
        cache.blurTex.reset();
    }
    cache.pixelSize = QSize();
    cache.cachedRevision = 0;
    cache.cachedRadiusPx = 0;
    cache.valid = false;
}

bool Renderer::ensurePackCopy(StaticBlurCacheEntry::PackCopy& copy, const QSize& size, QRhiTexture::Format format)
{
    if (copy.texture && copy.texture->pixelSize() == size && copy.texture->format() == format) {
        return true;
    }
    releasePackCopy(copy);
    QRhi* const rhi = m_device->rhi();
    copy.texture.reset(rhi->newTexture(format, size, 1, QRhiTexture::RenderTarget));
    if (!copy.texture || !copy.texture->create()) {
        copy = {};
        return false;
    }
    copy.target.reset(rhi->newTextureRenderTarget({copy.texture.get()}));
    copy.rpDesc.reset(copy.target->newCompatibleRenderPassDescriptor());
    copy.target->setRenderPassDescriptor(copy.rpDesc.get());
    if (!copy.target->create()) {
        copy = {};
        return false;
    }
    return true;
}

bool Renderer::ensureStaticBlurCacheTargets(StaticBlurCacheEntry& cache, const QSize& size, QRhiTexture::Format format)
{
    if (!m_device || !m_device->rhi() || size.width() <= 0 || size.height() <= 0) {
        return false;
    }
    if (cache.noBlurTex && cache.blurTex && cache.noBlurRt && cache.blurRt && cache.pixelSize == size
        && cache.format == format) {
        return true;
    }
    releaseStaticBlurCache(cache);

    QRhi* const rhi = m_device->rhi();
    auto makeTarget = [&](std::unique_ptr<QRhiTexture>& tex, std::unique_ptr<QRhiTextureRenderTarget>& rt,
                          std::unique_ptr<QRhiRenderPassDescriptor>& rpDesc) -> bool {
        tex.reset(rhi->newTexture(format, size, 1, QRhiTexture::RenderTarget | QRhiTexture::UsedAsTransferSource));
        if (!tex || !tex->create()) {
            return false;
        }
        QRhiTextureRenderTargetDescription desc{QRhiColorAttachment(tex.get())};
        rt.reset(rhi->newTextureRenderTarget(desc));
        rpDesc.reset(rt->newCompatibleRenderPassDescriptor());
        rt->setRenderPassDescriptor(rpDesc.get());
        return rt->create();
    };
    if (!makeTarget(cache.noBlurTex, cache.noBlurRt, cache.noBlurRpDesc)
        || !makeTarget(cache.blurTex, cache.blurRt, cache.blurRpDesc)) {
        releaseStaticBlurCache(cache);
        return false;
    }
    cache.pixelSize = size;
    cache.format = format;
    cache.valid = false;
    return true;
}

void Renderer::fillKawaseUboSlots(const QSize& fullSize, std::uint16_t radiusPx, std::uint32_t passCount,
                                  std::uint32_t& nextUboSlot)
{
    const std::uint32_t levels = std::clamp<std::uint32_t>(passCount, 1u, 4u);
    const float offset =
        std::max(0.5f, static_cast<float>(std::max<std::uint16_t>(1, radiusPx)) / static_cast<float>(1u << levels));
    const bool yUp = m_device->rhi()->isYUpInFramebuffer();

    auto levelSize = [&](std::uint32_t levelIdx) -> QSize {
        const int shift = static_cast<int>(levelIdx + 1);
        const int w = std::max(1, (fullSize.width() + (1 << shift) - 1) >> shift);
        const int h = std::max(1, (fullSize.height() + (1 << shift) - 1) >> shift);
        return QSize(w, h);
    };

    auto pushStep = [&](const QSize& srcSize, const QSize& dstSize) {
        QuadDrawItem q;
        q.op = DrawOpKind::OffscreenTexture;
        q.dstPixels = RectI{0, 0, dstSize.width(), dstSize.height()};
        q.srcUv = {0.0f, 0.0f, 1.0f, 1.0f};
        q.opacity = 1.0f;
        q.opaque = true;
        if (yUp) {
            q.formatFlags = QuadFormatFlags::YInvert;
        }
        QuadParamsStd140 params{};
        fillQuadParams(q, dstSize.width(), dstSize.height(), params);
        const float sw = static_cast<float>(std::max(1, srcSize.width()));
        const float sh = static_cast<float>(std::max(1, srcSize.height()));
        // Exact texel-center UV clamp [0.5/tex_w, (tex_w - 0.5)/tex_w] (workspace#32 section 7).
        params.cutoutRectPx[0] = 0.5f / sw;
        params.cutoutRectPx[1] = 0.5f / sh;
        params.cutoutRectPx[2] = std::max(0.5f / sw, (sw - 0.5f) / sw);
        params.cutoutRectPx[3] = std::max(0.5f / sh, (sh - 0.5f) / sh);
        params.shadowParams[0] = 0.5f * offset / sw;
        params.shadowParams[1] = 0.5f * offset / sh;
        const std::uint32_t slot = nextUboSlot++;
        std::memcpy(m_uboStaging.data() + static_cast<std::size_t>(slot) * m_uboStride, &params, sizeof(params));
    };

    // Downsample chain: fullSize -> lvl0 -> lvl1 -> ... -> lvl(levels-1)
    QSize prevSize = fullSize;
    for (std::uint32_t k = 0; k < levels; ++k) {
        const QSize dstSize = levelSize(k);
        pushStep(prevSize, dstSize);
        prevSize = dstSize;
    }
    // Upsample chain: lvl(levels-1) -> ... -> lvl0 -> fullSize
    for (std::uint32_t k = levels; k-- > 0;) {
        const QSize srcSize = levelSize(k);
        const QSize dstSize = (k == 0) ? fullSize : levelSize(k - 1);
        pushStep(srcSize, dstSize);
    }
}

bool Renderer::encodeKawaseChain(QRhiCommandBuffer* cb, QRhiTexture* srcTex, QRhiTextureRenderTarget* dstRt,
                                 QRhiRenderPassDescriptor* dstRpDesc, const QSize& fullSize, std::uint32_t passCount,
                                 std::uint32_t firstUboSlot)
{
    if (!cb || !srcTex || !dstRt || !dstRpDesc || fullSize.width() <= 0 || fullSize.height() <= 0) {
        return false;
    }
    QRhi* const rhi = m_device->rhi();
    const std::uint32_t levels = std::clamp<std::uint32_t>(passCount, 1u, 4u);

    const QRhiTexture::Format pyramidFmt = srcTex->format();
    std::array<PooledRenderTarget*, 4> pyramid{};
    for (std::uint32_t k = 0; k < levels; ++k) {
        const int shift = static_cast<int>(k + 1);
        const int w = std::max(1, (fullSize.width() + (1 << shift) - 1) >> shift);
        const int h = std::max(1, (fullSize.height() + (1 << shift) - 1) >> shift);
        pyramid[k] = m_rtPool.acquire(rhi, QSize(w, h), pyramidFmt, m_frameSerial);
        if (!pyramid[k]) {
            return false;
        }
    }

    const auto makeTexSrb = [&](QRhiTexture* tex) -> QRhiShaderResourceBindings* {
        const auto uboStages = QRhiShaderResourceBinding::VertexStage | QRhiShaderResourceBinding::FragmentStage;
        auto srb = std::unique_ptr<QRhiShaderResourceBindings>(rhi->newShaderResourceBindings());
        srb->setBindings({
            QRhiShaderResourceBinding::uniformBufferWithDynamicOffset(0, uboStages, m_ubo.get(),
                                                                      sizeof(ColorParamsStd140)),
            QRhiShaderResourceBinding::sampledTexture(1, QRhiShaderResourceBinding::FragmentStage, tex,
                                                      m_sampler.get()),
        });
        if (!srb->create()) {
            return nullptr;
        }
        QRhiShaderResourceBindings* raw = srb.get();
        m_transientOffscreenSrbs.push_back(std::move(srb));
        return raw;
    };

    const auto runStep = [&](QRhiTexture* inTex, QRhiTextureRenderTarget* outRt, QRhiRenderPassDescriptor* outRpDesc,
                             const QSize& outSize, PipelineKind kind, std::uint32_t uboSlot) -> bool {
        QRhiGraphicsPipeline* const pipe = pipelineFor(outRpDesc, kind, /*blendEnabled=*/false);
        QRhiShaderResourceBindings* const srb = makeTexSrb(inTex);
        if (!pipe || !srb) {
            return false;
        }
        cb->beginPass(outRt, QColor(0, 0, 0, 0), {1.0f, 0});
        cb->setGraphicsPipeline(pipe);
        cb->setViewport(
            QRhiViewport(0.0f, 0.0f, static_cast<float>(outSize.width()), static_cast<float>(outSize.height())));
        cb->setScissor(QRhiScissor(0, 0, outSize.width(), outSize.height()));
        const QRhiCommandBuffer::DynamicOffset dynOffset(0, static_cast<quint32>(uboSlot * m_uboStride));
        cb->setShaderResources(srb, 1, &dynOffset);
        const QRhiCommandBuffer::VertexInput vbufBinding(m_quadVbo.get(), 0);
        cb->setVertexInput(0, 1, &vbufBinding);
        cb->draw(4);
        cb->endPass();
        ++m_stats.drawsSubmitted;
        return true;
    };

    std::uint32_t slot = firstUboSlot;
    QRhiTexture* curIn = srcTex;
    for (std::uint32_t k = 0; k < levels; ++k) {
        if (!runStep(curIn, pyramid[k]->renderTarget.get(), pyramid[k]->renderPassDesc.get(), pyramid[k]->pixelSize,
                     PipelineKind::KawaseDown, slot++)) {
            return false;
        }
        curIn = pyramid[k]->texture.get();
    }
    for (std::uint32_t k = levels; k-- > 0;) {
        QRhiTextureRenderTarget* const targetRt = (k == 0) ? dstRt : pyramid[k - 1]->renderTarget.get();
        QRhiRenderPassDescriptor* const targetRpDesc = (k == 0) ? dstRpDesc : pyramid[k - 1]->renderPassDesc.get();
        const QSize targetSize = (k == 0) ? fullSize : pyramid[k - 1]->pixelSize;
        if (!runStep(pyramid[k]->texture.get(), targetRt, targetRpDesc, targetSize, PipelineKind::KawaseUp, slot++)) {
            return false;
        }
    }
    for (std::uint32_t k = 0; k < levels; ++k) {
        m_rtPool.release(pyramid[k]);
    }
    return true;
}

Renderer::SurfaceTextureEntry* Renderer::uploadCursorSprite(const Compositor& compositor, std::uint32_t shape,
                                                            double scale, QRhiCommandBuffer* cb)
{
    if (!m_initialized || !m_device || !m_device->rhi() || !cb || shape == 0) {
        return nullptr;
    }
    const CursorBitmap& bmp = compositor.resolveCursorSprite(shape, scale);
    if (!bmp.isValid() || bmp.contentSerial == 0) {
        return nullptr;
    }
    auto retireEntry = [this](SurfaceTextureEntry& stale) {
        if (stale.texture) {
            m_customShaders.invalidateExternalTexture(stale.texture.get());
        }
        m_device->deferredDestroy().enqueue(std::move(stale.srb), m_frameSerial);
        m_device->deferredDestroy().enqueue(std::move(stale.texture), m_frameSerial);
    };

    if (const auto it = m_cursorSpriteTextures.find(bmp.contentSerial); it != m_cursorSpriteTextures.end()) {
        if (it->second.texture && it->second.width == bmp.width && it->second.height == bmp.height
            && it->second.uploadedSerial == bmp.contentSerial) {
            it->second.lastUsedFrame = m_frameSerial;
            return &it->second;
        }
        retireEntry(it->second);
        m_cursorSpriteTextures.erase(it);
    }

    constexpr std::size_t kMaxCursorGpuTextures = 32;
    if (m_cursorSpriteTextures.size() >= kMaxCursorGpuTextures) {
        auto victim = m_cursorSpriteTextures.end();
        for (auto it = m_cursorSpriteTextures.begin(); it != m_cursorSpriteTextures.end(); ++it) {
            if (it->second.lastUsedFrame == m_frameSerial) {
                continue;
            }
            if (victim == m_cursorSpriteTextures.end() || it->second.lastUsedFrame < victim->second.lastUsedFrame) {
                victim = it;
            }
        }
        if (victim != m_cursorSpriteTextures.end()) {
            retireEntry(victim->second);
            m_cursorSpriteTextures.erase(victim);
        }
    }

    QRhi* const rhi = m_device->rhi();
    SurfaceTextureEntry entry;
    entry.format = QRhiTexture::RGBA8;
    entry.width = bmp.width;
    entry.height = bmp.height;
    entry.texture.reset(rhi->newTexture(QRhiTexture::RGBA8, QSize(bmp.width, bmp.height), 1, {}));
    if (!entry.texture || !entry.texture->create()) {
        return nullptr;
    }

    QRhiResourceUpdateBatch* const batch = rhi->nextResourceUpdateBatch();
    if (!batch) {
        return nullptr;
    }
    const QByteArray rawCopy(reinterpret_cast<const char*>(bmp.rgbaPixels.data()),
                             static_cast<qsizetype>(bmp.rgbaPixels.size()));
    QRhiTextureSubresourceUploadDescription sub(rawCopy);
    sub.setSourceSize(QSize(bmp.width, bmp.height));
    sub.setDataStride(static_cast<quint32>(bmp.width * 4));
    batch->uploadTexture(entry.texture.get(), QRhiTextureUploadDescription({QRhiTextureUploadEntry(0, 0, sub)}));
    cb->resourceUpdate(batch);
    entry.uploadedSerial = bmp.contentSerial;
    entry.lastUsedFrame = m_frameSerial;

    auto [inserted, _] = m_cursorSpriteTextures.insert_or_assign(bmp.contentSerial, std::move(entry));
    return &inserted->second;
}

void Renderer::fillBlurCompositeParams(const QuadDrawItem& item, std::int32_t rtWidth, std::int32_t rtHeight,
                                       bool hasMaskTex, QuadParamsStd140& outParams) const noexcept
{
    fillQuadParams(item, rtWidth, rtHeight, outParams);
    outParams.colorRgba[0] = std::clamp(item.blur.strength, 0.0f, 1.0f);
    outParams.colorRgba[1] = item.blur.noise;
    outParams.colorRgba[2] = item.blur.brightness;
    outParams.colorRgba[3] = item.blur.contrast;
    outParams.flags[2] = hasMaskTex ? 1 : 0;
    outParams.flags[3] = item.blur.hasGrading() ? 1 : 0;
    outParams.shadowParams[0] = item.blur.saturation;
    outParams.shadowParams[1] = item.blur.ignoreAlphaThreshold;
    outParams.shadowParams[2] = m_device->rhi()->isYUpInFramebuffer() ? 1.0f : 0.0f;
    outParams.shadowParams[3] = 0.0f;
}

void Renderer::fillWobblyParams(const QuadDrawItem& item, const WobblyMeshPixels& mesh, std::int32_t rtWidth,
                                std::int32_t rtHeight, WobblyParamsStd140& outParams) const noexcept
{
    const float yFlip = m_device->rhi()->isYUpInNDC() ? -1.0f : 1.0f;
    std::memcpy(outParams.ctrlX, mesh.posX.data(), sizeof(outParams.ctrlX));
    std::memcpy(outParams.ctrlY, mesh.posY.data(), sizeof(outParams.ctrlY));
    outParams.outputSizePx[0] = static_cast<float>(rtWidth);
    outParams.outputSizePx[1] = static_cast<float>(rtHeight);
    outParams.outputSizePx[2] = yFlip;
    outParams.outputSizePx[3] = std::clamp(item.opacity, 0.0f, 1.0f);
    outParams.srcUv[0] = item.srcUv[0];
    outParams.srcUv[1] = item.srcUv[1];
    outParams.srcUv[2] = item.srcUv[2];
    outParams.srcUv[3] = item.srcUv[3];
    outParams.flags[0] = item.bufferTransform;
    outParams.flags[1] = static_cast<std::int32_t>(static_cast<std::uint8_t>(item.formatFlags));
    outParams.flags[2] = 0;
    outParams.flags[3] = 0;
}

void Renderer::fillQuad3DParams(const QuadDrawItem& item, const Quad3DData& data, std::int32_t rtWidth,
                                std::int32_t rtHeight, Quad3DParamsStd140& outParams) const noexcept
{
    const float yFlip = m_device->rhi()->isYUpInNDC() ? -1.0f : 1.0f;

    std::memcpy(outParams.modelMatrix, data.modelMatrix.data(), sizeof(outParams.modelMatrix));

    outParams.dstRectPx[0] = static_cast<float>(item.dstPixels.x);
    outParams.dstRectPx[1] = static_cast<float>(item.dstPixels.y);
    outParams.dstRectPx[2] = static_cast<float>(item.dstPixels.width);
    outParams.dstRectPx[3] = static_cast<float>(item.dstPixels.height);

    outParams.outputSizePx[0] = static_cast<float>(rtWidth);
    outParams.outputSizePx[1] = static_cast<float>(rtHeight);
    outParams.outputSizePx[2] = yFlip;
    outParams.outputSizePx[3] = std::clamp(item.opacity, 0.0f, 1.0f);

    outParams.cameraParams[0] = data.cameraCenterPx[0];
    outParams.cameraParams[1] = data.cameraCenterPx[1];
    outParams.cameraParams[2] = data.cameraDistancePx;
    outParams.cameraParams[3] = std::clamp(data.shadingFactor, 0.0f, 1.0f);

    outParams.srcUv[0] = item.srcUv[0];
    outParams.srcUv[1] = item.srcUv[1];
    outParams.srcUv[2] = item.srcUv[2];
    outParams.srcUv[3] = item.srcUv[3];

    outParams.colorRgba[0] = item.colorRgba[0];
    outParams.colorRgba[1] = item.colorRgba[1];
    outParams.colorRgba[2] = item.colorRgba[2];
    outParams.colorRgba[3] = item.colorRgba[3];

    outParams.cornerRadiiPx[0] = static_cast<float>(item.cornerRadiiPx[0]);
    outParams.cornerRadiiPx[1] = static_cast<float>(item.cornerRadiiPx[1]);
    outParams.cornerRadiiPx[2] = static_cast<float>(item.cornerRadiiPx[2]);
    outParams.cornerRadiiPx[3] = static_cast<float>(item.cornerRadiiPx[3]);

    QuadFormatFlags effectiveFlags = item.formatFlags;
    if (item.opaque && !hasQuadFormatFlag(effectiveFlags, QuadFormatFlags::ZeroAlpha)) {
        effectiveFlags = effectiveFlags | QuadFormatFlags::IgnoreAlpha;
    }
    outParams.flags[0] = item.bufferTransform;
    outParams.flags[1] = static_cast<std::int32_t>(static_cast<std::uint8_t>(effectiveFlags));
    outParams.flags[2] = item.cornerReachPx;
    outParams.flags[3] = 0;
}

void Renderer::setQuad3DColors(const ColorImageDescription* source, const TargetColors& target,
                               Quad3DParamsStd140& params) const noexcept
{
    if (!target.isLinear()) {
        return;
    }
    if (source && source->transfer == TransferFunction::ExtLinear) {
        params.flags[1] |= 32;
        return;
    }
    params.flags[1] |= 16;
    std::array<float, 12> matrix =
        computePrimariesMatrixStd140(namedPrimariesCoords(ColorPrimaries::Srgb), target.output.primariesCoords);
    matrix[3] = source && source->transfer == TransferFunction::ExtSrgb ? 100.0f : 1.0f;
    static_assert(sizeof(params.primaries) == sizeof(matrix));
    std::memcpy(params.primaries, matrix.data(), sizeof(params.primaries));
}

Renderer::SurfaceTextureEntry* Renderer::uploadSurfaceShm(Compositor& compositor, SurfaceId surfaceId,
                                                          QRhiCommandBuffer* cb)
{
    SurfaceHot* const sh = compositor.surfaces().hot(surfaceId);
    SurfaceCold* const sc = compositor.surfaces().cold(surfaceId);
    if (!sh || !sc || !sh->committed.mapped) {
        return nullptr;
    }

    auto& entry = m_surfaceTextures[surfaceId];
    const bool needsUpload =
        !entry.texture || entry.uploadedSerial != sh->committed.contentSerial || sh->committed.shmUploadNeeded;
    if (!needsUpload) {
        return &entry;
    }

    const BufferId bufId = sh->committed.buffer;
    const BufferHot* const bh = compositor.buffers().hot(bufId);
    const BufferCold* const bc = compositor.buffers().cold(bufId);
    if (!bh || !bc || !bh->isShm || !bc->resource) {
        return entry.texture ? &entry : nullptr;
    }

    wl_shm_buffer* const shmBuf = wl_shm_buffer_get(bc->resource);
    if (!shmBuf) {
        return entry.texture ? &entry : nullptr;
    }

    const std::int32_t w = wl_shm_buffer_get_width(shmBuf);
    const std::int32_t h = wl_shm_buffer_get_height(shmBuf);
    const std::int32_t stride = wl_shm_buffer_get_stride(shmBuf);
    if (w <= 0 || h <= 0 || static_cast<std::int64_t>(stride) < static_cast<std::int64_t>(w) * 4) {
        return entry.texture ? &entry : nullptr;
    }

    const std::uint32_t shmFormat = wl_shm_buffer_get_format(shmBuf);
    const QRhiTexture::Format desiredFormat =
        (shmFormat == WL_SHM_FORMAT_ARGB8888 || shmFormat == WL_SHM_FORMAT_XRGB8888) ? QRhiTexture::BGRA8
                                                                                     : QRhiTexture::RGBA8;

    QRhi* rhi = m_device->rhi();
    bool recreated = false;
    if (!entry.texture || entry.width != w || entry.height != h || entry.format != desiredFormat) {
        auto newTex = std::unique_ptr<QRhiTexture>(
            rhi->newTexture(desiredFormat, QSize(w, h), 1, QRhiTexture::UsedAsTransferSource));
        if (!newTex || !newTex->create()) {
            return nullptr;
        }
        if (entry.srb) {
            m_device->deferredDestroy().enqueue(std::move(entry.srb), m_frameSerial);
        }
        if (entry.texture) {
            m_customShaders.invalidateExternalTexture(entry.texture.get());
            m_device->deferredDestroy().enqueue(std::move(entry.texture), m_frameSerial);
        }
        entry.texture = std::move(newTex);
        entry.format = desiredFormat;
        entry.width = w;
        entry.height = h;
        entry.srbUboGeneration = 0;
        recreated = true;
    }

    // Build clamped buffer-pixel upload rects: full upload on first/recreated texture,
    // else only the damaged buffer rects (workspace#32 section 2).
    const RectI fullRect{0, 0, w, h};
    std::vector<RectI> uploadRects;
    if (recreated || entry.uploadedSerial == 0 || sc->committedRegions.pendingUploadDamage.isEmpty()) {
        uploadRects.push_back(fullRect);
    } else {
        for (const RectI& r : sc->committedRegions.pendingUploadDamage.rects()) {
            const RectI clamped = r.intersected(fullRect);
            if (!clamped.isEmpty()) {
                uploadRects.push_back(clamped);
            }
        }
        if (uploadRects.empty()) {
            uploadRects.push_back(fullRect);
        }
    }

    // SIGBUS-guarded zero-copy view: cb->resourceUpdate(batch) MUST run before
    // wl_shm_buffer_end_access so QRhi copies bytes into its staging buffer while
    // the client's SHM pages are guarded.
    wl_shm_buffer_begin_access(shmBuf);
    const char* const basePtr = static_cast<const char*>(wl_shm_buffer_get_data(shmBuf));
    bool uploaded = false;
    if (basePtr) {
        QRhiResourceUpdateBatch* uploadBatch = rhi->nextResourceUpdateBatch();
        for (const RectI& r : uploadRects) {
            const char* const subPtr =
                basePtr + static_cast<std::ptrdiff_t>(r.y) * stride + static_cast<std::ptrdiff_t>(r.x) * 4;
            const qsizetype byteLen =
                static_cast<qsizetype>(r.height - 1) * stride + static_cast<qsizetype>(r.width) * 4;
            QRhiTextureSubresourceUploadDescription subDesc(QByteArray::fromRawData(subPtr, byteLen));
            subDesc.setDataStride(static_cast<quint32>(stride));
            subDesc.setSourceSize(QSize(r.width, r.height));
            subDesc.setDestinationTopLeft(QPoint(r.x, r.y));
            uploadBatch->uploadTexture(entry.texture.get(),
                                       QRhiTextureUploadDescription({QRhiTextureUploadEntry(0, 0, subDesc)}));
            ++m_stats.shmPartialRectsUploaded;
        }
        cb->resourceUpdate(uploadBatch);
        ++m_stats.shmUploads;
        uploaded = true;
    }
    wl_shm_buffer_end_access(shmBuf);

    if (!uploaded) {
        if (recreated) {
            m_device->deferredDestroy().enqueue(std::move(entry.texture), m_frameSerial);
            entry.width = 0;
            entry.height = 0;
        }
        return nullptr;
    }

    entry.uploadedSerial = sh->committed.contentSerial;
    compositor.markSurfaceShmUploaded(surfaceId);
    return &entry;
}

void Renderer::fillQuadParams(const QuadDrawItem& item, std::int32_t rtWidth, std::int32_t rtHeight,
                              QuadParamsStd140& outParams) const noexcept
{
    const float yFlip = m_device->rhi()->isYUpInNDC() ? -1.0f : 1.0f;

    outParams.dstRectPx[0] = static_cast<float>(item.dstPixels.x);
    outParams.dstRectPx[1] = static_cast<float>(item.dstPixels.y);
    outParams.dstRectPx[2] = static_cast<float>(item.dstPixels.width);
    outParams.dstRectPx[3] = static_cast<float>(item.dstPixels.height);

    outParams.outputSizePx[0] = static_cast<float>(rtWidth);
    outParams.outputSizePx[1] = static_cast<float>(rtHeight);
    outParams.outputSizePx[2] = yFlip;
    outParams.outputSizePx[3] = std::clamp(item.opacity, 0.0f, 1.0f);

    outParams.srcUv[0] = item.srcUv[0];
    outParams.srcUv[1] = item.srcUv[1];
    outParams.srcUv[2] = item.srcUv[2];
    outParams.srcUv[3] = item.srcUv[3];

    outParams.colorRgba[0] = item.colorRgba[0];
    outParams.colorRgba[1] = item.colorRgba[1];
    outParams.colorRgba[2] = item.colorRgba[2];
    outParams.colorRgba[3] = (item.op == DrawOpKind::SolidRect && item.opaque) ? 1.0f : item.colorRgba[3];

    outParams.cornerRadiiPx[0] = static_cast<float>(item.cornerRadiiPx[0]);
    outParams.cornerRadiiPx[1] = static_cast<float>(item.cornerRadiiPx[1]);
    outParams.cornerRadiiPx[2] = static_cast<float>(item.cornerRadiiPx[2]);
    outParams.cornerRadiiPx[3] = static_cast<float>(item.cornerRadiiPx[3]);

    QuadFormatFlags effectiveFlags = item.formatFlags;
    // Per Wayland wl_surface.set_opaque_region, opaque surfaces may hold arbitrary alpha bytes.
    // Force alpha to 1.0 on direct RGBA8 writes unless ZeroAlpha requests a zero-alpha backdrop base.
    if (item.opaque && item.op != DrawOpKind::SolidRect
        && !hasQuadFormatFlag(effectiveFlags, QuadFormatFlags::ZeroAlpha)) {
        effectiveFlags = effectiveFlags | QuadFormatFlags::IgnoreAlpha;
    }
    outParams.flags[0] = item.bufferTransform;
    outParams.flags[1] = static_cast<std::int32_t>(static_cast<std::uint8_t>(effectiveFlags));
    outParams.flags[2] = 0;
    outParams.flags[3] = 0;

    if (!item.cutoutPixels.isEmpty()) {
        outParams.cutoutRectPx[0] = static_cast<float>(item.cutoutPixels.x - item.dstPixels.x);
        outParams.cutoutRectPx[1] = static_cast<float>(item.cutoutPixels.y - item.dstPixels.y);
        outParams.cutoutRectPx[2] = static_cast<float>(item.cutoutPixels.width);
        outParams.cutoutRectPx[3] = static_cast<float>(item.cutoutPixels.height);
        outParams.cutoutRadiiPx[0] = static_cast<float>(item.cutoutCornerRadiiPx[0]);
        outParams.cutoutRadiiPx[1] = static_cast<float>(item.cutoutCornerRadiiPx[1]);
        outParams.cutoutRadiiPx[2] = static_cast<float>(item.cutoutCornerRadiiPx[2]);
        outParams.cutoutRadiiPx[3] = static_cast<float>(item.cutoutCornerRadiiPx[3]);
    } else {
        outParams.cutoutRectPx[0] = 0.0f;
        outParams.cutoutRectPx[1] = 0.0f;
        outParams.cutoutRectPx[2] = 0.0f;
        outParams.cutoutRectPx[3] = 0.0f;
        outParams.cutoutRadiiPx[0] = 0.0f;
        outParams.cutoutRadiiPx[1] = 0.0f;
        outParams.cutoutRadiiPx[2] = 0.0f;
        outParams.cutoutRadiiPx[3] = 0.0f;
    }
    outParams.shadowParams[0] = item.shadowSoftnessPx;
    outParams.shadowParams[1] = item.shadowOffsetPx[0];
    outParams.shadowParams[2] = item.shadowOffsetPx[1];
    outParams.shadowParams[3] = static_cast<float>(item.cornerReachPx);
}

void Renderer::fillColorParams(const QuadDrawItem& item, const TargetColors& target, std::int32_t rtWidth,
                               std::int32_t rtHeight, bool isYuv, ColorParamsStd140& outParams,
                               std::int32_t bufferWidth, std::int32_t bufferHeight) const noexcept
{
    const bool isWide = target.isWide();
    QuadParamsStd140 base{};
    fillQuadParams(item, rtWidth, rtHeight, base);
    std::memcpy(&outParams, &base, sizeof(base));
    outParams.flags[3] = static_cast<std::int32_t>(item.colorRepresentation.alphaMode);

    const ColorImageDescription srcDesc =
        item.hasColorDescription ? item.colorDescription : makeDefaultSdrImageDescription(80.0f, 1);
    const ColorPrimariesCoords dstPrim =
        isWide ? target.output.primariesCoords : namedPrimariesCoords(ColorPrimaries::Srgb);
    const bool adaptWhitePoint =
        (item.renderIntent != RenderIntent::Absolute && item.renderIntent != RenderIntent::AbsoluteNoAdaptation);
    const std::array<float, 12> mat = computePrimariesMatrixStd140(srcDesc.primariesCoords, dstPrim, adaptWhitePoint);
    std::memcpy(outParams.primariesCol0, &mat[0], sizeof(float) * 4);
    std::memcpy(outParams.primariesCol1, &mat[4], sizeof(float) * 4);
    std::memcpy(outParams.primariesCol2, &mat[8], sizeof(float) * 4);

    if (target.encoding == PassColors::ExtendedSrgb) {
        // The shader has no use for the color and the cutout of a solid draw.
        const std::array<float, 12> encode = computePrimariesMatrixStd140(dstPrim, srgbPrimariesCoords());
        std::memcpy(outParams.colorRgba, &encode[0], sizeof(float) * 4);
        std::memcpy(outParams.cutoutRectPx, &encode[4], sizeof(float) * 4);
        std::memcpy(outParams.cutoutRadiiPx, &encode[8], sizeof(float) * 4);
    }

    outParams.colorFlags[0] = static_cast<std::int32_t>(srcDesc.transfer);
    outParams.colorFlags[1] = target.isLinear() ? 1 : isWide ? 2 : 0;

    YuvCoefficients yuvCoeff = YuvCoefficients::Identity;
    std::int32_t yuvFlags = 0;
    float chromaOffU = 0.0f;
    float chromaOffV = 0.0f;
    if (isYuv) {
        yuvCoeff = item.colorRepresentation.hasExplicitCoefficients ? item.colorRepresentation.coefficients
                                                                    : YuvCoefficients::Bt709;
        const ColorRange range =
            item.colorRepresentation.hasExplicitCoefficients ? item.colorRepresentation.range : ColorRange::Limited;
        if (range == ColorRange::Limited) {
            yuvFlags |= 1;
        }
        if (item.drmFormat == DRM_FORMAT_NV12 || item.drmFormat == DRM_FORMAT_P010) {
            yuvFlags |= 2; // biplanar
        }
        if (item.drmFormat == DRM_FORMAT_YVU420) {
            yuvFlags |= 4; // swap U/V
        }
        if (item.drmFormat == DRM_FORMAT_P010) {
            yuvFlags |= 16; // 10-bit MSB-aligned P010
        }
        if (bufferWidth > 0 && bufferHeight > 0) {
            const float invW = 0.5f / static_cast<float>(bufferWidth);
            const float invH = 0.5f / static_cast<float>(bufferHeight);
            switch (item.colorRepresentation.chromaLocation) {
            case ChromaLocation::Type0: // left, mid
                chromaOffU = invW;
                chromaOffV = 0.0f;
                break;
            case ChromaLocation::Type1: // center, mid
                chromaOffU = 0.0f;
                chromaOffV = 0.0f;
                break;
            case ChromaLocation::Type2: // top-left
                chromaOffU = invW;
                chromaOffV = invH;
                break;
            case ChromaLocation::Type3: // top-center
                chromaOffU = 0.0f;
                chromaOffV = invH;
                break;
            case ChromaLocation::Type4: // bottom-left
                chromaOffU = invW;
                chromaOffV = -invH;
                break;
            case ChromaLocation::Type5: // bottom-center
                chromaOffU = 0.0f;
                chromaOffV = -invH;
                break;
            }
        }
    }
    const bool windowsAbsHdr = srcDesc.isWindowsScRgb || srcDesc.isWindowsBt2100;
    if (windowsAbsHdr) {
        yuvFlags |= 8;
    }
    outParams.colorFlags[2] = static_cast<std::int32_t>(yuvCoeff);
    outParams.colorFlags[3] = yuvFlags;

    const float srcRef = std::max(srcDesc.referenceLuminanceNits, 1.0f);
    const float srcPeakNits = (srcDesc.hasMasteringDisplay && srcDesc.masteringMaxLuminanceNits > 0.0f)
        ? srcDesc.masteringMaxLuminanceNits
        : srcDesc.maxLuminanceNits;
    const float dstRef = std::max(target.sdrBrightnessNits, 1.0f);
    const float dstMax = isWide ? std::max(target.output.maxLuminanceNits, dstRef) : dstRef;

    outParams.srcLuminance[0] = srcDesc.minLuminanceNits;
    outParams.srcLuminance[1] = std::max(srcDesc.maxLuminanceNits, 1.0f);
    outParams.srcLuminance[2] = srcRef;
    outParams.srcLuminance[3] = srcDesc.customPower;

    outParams.dstLuminance[0] = target.output.minLuminanceNits;
    outParams.dstLuminance[1] = dstMax;
    outParams.dstLuminance[2] = dstRef;
    outParams.dstLuminance[3] = isWide ? std::max(dstMax / dstRef, 1.0f) : 1.0f;

    const float srcPeakRel = (windowsAbsHdr && isWide)
        ? std::max(srcPeakNits / dstRef, 1.0f)
        : (srcDesc.isHdr() ? std::max(srcPeakNits / srcRef, 1.0f) : 1.0f);
    outParams.colorExtra[0] = static_cast<float>(item.renderIntent);
    outParams.colorExtra[1] = srcPeakRel;
    outParams.colorExtra[2] = chromaOffU;
    outParams.colorExtra[3] = chromaOffV;
}

void Renderer::fillHdrEncodeParams(const OutputFramePlan& outPlan, bool encodeToSrgbCapture, bool swizzleRb,
                                   ColorParamsStd140& outParams) const noexcept
{
    QuadDrawItem quad;
    quad.op = DrawOpKind::OffscreenTexture;
    quad.dstPixels = RectI{0, 0, outPlan.pixelWidth, outPlan.pixelHeight};
    const ZoomSrcUv uv =
        computeZoomSrcUv(outPlan.accessibilityZoom, outPlan.accessibilityCenterX, outPlan.accessibilityCenterY);
    quad.srcUv = {uv.u0, uv.v0, uv.u1, uv.v1};
    quad.opacity = 1.0f;
    quad.opaque = true;
    quad.formatFlags = QuadFormatFlags::IgnoreAlpha;
    if (swizzleRb) {
        quad.formatFlags = quad.formatFlags | QuadFormatFlags::SwizzleRB;
    }
    if (m_device->rhi()->isYUpInFramebuffer()) {
        quad.formatFlags = quad.formatFlags | QuadFormatFlags::YInvert;
    }

    QuadParamsStd140 base{};
    fillQuadParams(quad, outPlan.pixelWidth, outPlan.pixelHeight, base);
    base.flags[2] = static_cast<std::int32_t>(outPlan.accessibilityFilterFlags());
    std::memcpy(&outParams, &base, sizeof(base));

    const std::array<float, 12> mat = encodeToSrgbCapture
        ? computePrimariesMatrixStd140(outPlan.colorDescription.primariesCoords,
                                       namedPrimariesCoords(ColorPrimaries::Srgb))
        : computePrimariesMatrixStd140(outPlan.colorDescription.primariesCoords,
                                       outPlan.colorDescription.primariesCoords);
    std::memcpy(outParams.primariesCol0, &mat[0], sizeof(float) * 4);
    std::memcpy(outParams.primariesCol1, &mat[4], sizeof(float) * 4);
    std::memcpy(outParams.primariesCol2, &mat[8], sizeof(float) * 4);

    outParams.colorFlags[0] = 1; // linear RGBA16F input
    outParams.colorFlags[1] = encodeToSrgbCapture ? 0 : 5; // 0 = sRGB capture, 5 = ST.2084 PQ
    outParams.colorFlags[2] = 0;
    outParams.colorFlags[3] = 0;

    const float dstRef = std::max(outPlan.sdrBrightnessNits, 1.0f);
    const float dstMax = std::max(outPlan.colorDescription.maxLuminanceNits, dstRef);
    outParams.dstLuminance[0] = outPlan.colorDescription.minLuminanceNits;
    outParams.dstLuminance[1] = dstMax;
    outParams.dstLuminance[2] = dstRef;
    outParams.dstLuminance[3] = std::max(dstMax / dstRef, 1.0f);
}

void Renderer::emitDraw(QRhiCommandBuffer* cb, QRhiRenderPassDescriptor* rpDesc, std::int32_t rtWidth,
                        std::int32_t rtHeight, const PreparedDraw& draw, QRhiShaderResourceBindings* overrideSrb,
                        const RectI& scissorTopLeft, const LayerPlace* place)
{
    const QPoint offset = place ? place->offset : QPoint();
    const QSize passSize = place ? place->size : QSize(rtWidth, rtHeight);
    const RectI clipped = clampToTarget(croppedTo(*draw.item, scissorTopLeft).translated(offset.x(), offset.y()),
                                        passSize.width(), passSize.height());
    if (clipped.isEmpty()) {
        return;
    }

    const bool isQuad3D = (draw.item->op == DrawOpKind::Quad3D && !draw.useYuvShader && !draw.useColorShader);
    const bool isAnalyticShadow =
        (draw.item->op == DrawOpKind::SolidRect && draw.item->shadowSoftnessPx > 0.0f && draw.item->analyticShadow);
    const bool isWobbly = (draw.item->op == DrawOpKind::WobblySurface && !draw.useYuvShader && !draw.useColorShader);
    const bool isBlur = (draw.item->op == DrawOpKind::BlurBackdrop);

    PipelineKind kind = PipelineKind::Solid;
    if (isQuad3D) {
        kind = draw.quad3dBackfaceCull ? PipelineKind::Quad3DCullBack : PipelineKind::Quad3DNoCull;
    } else if (isBlur) {
        kind = PipelineKind::BlurComposite;
    } else if (isWobbly) {
        kind = PipelineKind::Wobbly;
    } else if (isAnalyticShadow) {
        kind = PipelineKind::BoxShadow;
    } else if (draw.useYuvShader) {
        kind = PipelineKind::YuvTextured;
    } else if (draw.useColorShader) {
        kind = PipelineKind::ColorTextured;
    } else if (draw.item->op != DrawOpKind::SolidRect) {
        kind = PipelineKind::Textured;
    }

    QRhiGraphicsPipeline* pipe = pipelineFor(rpDesc, kind, draw.blendEnabled ? draw.blend : DrawBlend::Replace);
    if (!pipe) {
        return;
    }

    QRhiShaderResourceBindings* srb = overrideSrb;
    if (!srb) {
        if (kind == PipelineKind::Quad3DCullBack || kind == PipelineKind::Quad3DNoCull) {
            if (draw.useWhiteFallback) {
                srb = m_whiteFallbackSrb.get();
            } else {
                srb = draw.dmabufTex ? draw.dmabufTex->srb.get()
                                     : (draw.surfaceTex ? draw.surfaceTex->srb.get()
                                                        : (draw.externalTex ? draw.externalTex->srb.get() : nullptr));
            }
        } else if (kind == PipelineKind::YuvTextured) {
            srb = draw.dmabufTex ? draw.dmabufTex->yuvSrb.get() : nullptr;
        } else if (kind == PipelineKind::Textured || kind == PipelineKind::ColorTextured) {
            srb = draw.dmabufTex ? draw.dmabufTex->srb.get()
                                 : (draw.surfaceTex ? draw.surfaceTex->srb.get()
                                                    : (draw.externalTex ? draw.externalTex->srb.get() : nullptr));
        } else if (kind == PipelineKind::Solid || kind == PipelineKind::BoxShadow) {
            srb = m_solidSrb.get();
        }
    }
    if (!srb) {
        return;
    }

    cb->setGraphicsPipeline(pipe);
    // The y of a viewport starts at the bottom.
    const QRhiViewport viewport(static_cast<float>(offset.x()),
                                static_cast<float>(passSize.height() - offset.y() - rtHeight),
                                static_cast<float>(rtWidth), static_cast<float>(rtHeight));
    const QRhiScissor scissor = toRhiScissor(clipped, passSize.height());
    cb->setViewport(viewport);
    cb->setScissor(scissor);

    const QRhiCommandBuffer::DynamicOffset dynOffset(0, static_cast<quint32>(draw.uboSlot * m_uboStride));
    cb->setShaderResources(srb, 1, &dynOffset);

    if (isWobbly) {
        const QRhiCommandBuffer::VertexInput vbufBinding(m_wobblyVbo.get(), 0);
        cb->setVertexInput(0, 1, &vbufBinding);
        cb->draw(m_wobblyVertexCount);
        ++m_stats.wobblyDraws;
    } else {
        const QRhiCommandBuffer::VertexInput vbufBinding(m_quadVbo.get(), 0);
        cb->setVertexInput(0, 1, &vbufBinding);
        cb->draw(4);
        if (draw.depthUboSlot) {
            if (QRhiGraphicsPipeline* const depthPipe = pipelineFor(rpDesc, kind, DrawBlend::DepthOnly)) {
                const QRhiCommandBuffer::DynamicOffset depthOffset(
                    0, static_cast<quint32>(*draw.depthUboSlot * m_uboStride));
                cb->setGraphicsPipeline(depthPipe);
                cb->setViewport(viewport);
                cb->setScissor(scissor);
                cb->setShaderResources(srb, 1, &depthOffset);
                cb->setVertexInput(0, 1, &vbufBinding);
                cb->draw(4);
            }
        }
        if (isAnalyticShadow) {
            ++m_stats.analyticShadowDraws;
        } else if (kind == PipelineKind::YuvTextured) {
            ++m_stats.yuvDraws;
        } else if (kind == PipelineKind::ColorTextured) {
            ++m_stats.colorManagedDraws;
        }
    }
    ++m_stats.drawsSubmitted;
}

QRhiShaderResourceBindings* Renderer::makeWobblySrb(const PreparedDraw& draw)
{
    QRhiTexture* const texture = draw.dmabufTex ? draw.dmabufTex->texture.get()
        : draw.surfaceTex                       ? draw.surfaceTex->texture.get()
        : draw.externalTex                      ? draw.externalTex->texture
        : draw.offscreenSrc                     ? draw.offscreenSrc->texture.get()
                                                : nullptr;
    if (!texture) {
        return nullptr;
    }
    const auto uboStages = QRhiShaderResourceBinding::VertexStage | QRhiShaderResourceBinding::FragmentStage;
    auto srb = std::unique_ptr<QRhiShaderResourceBindings>(m_device->rhi()->newShaderResourceBindings());
    srb->setBindings({
        QRhiShaderResourceBinding::uniformBufferWithDynamicOffset(0, uboStages, m_ubo.get(),
                                                                  sizeof(WobblyParamsStd140)),
        QRhiShaderResourceBinding::sampledTexture(1, QRhiShaderResourceBinding::FragmentStage, texture,
                                                  m_sampler.get()),
    });
    if (!srb->create()) {
        return nullptr;
    }
    return m_transientOffscreenSrbs.emplace_back(std::move(srb)).get();
}

namespace {

/// The first place in a layer of @p size where @p rect covers nothing of @p taken. Its own place comes first.
[[nodiscard]] std::optional<RectI> freePlace(const RectI& rect, const std::vector<RectI>& taken, const QSize& size)
{
    const auto isFree = [&](const RectI& at) {
        return at.x >= 0 && at.y >= 0 && at.right64() <= size.width() && at.bottom64() <= size.height()
            && std::ranges::none_of(taken, [&](const RectI& other) {
                   return other.intersects(at);
               });
    };
    if (isFree(rect)) {
        return rect;
    }
    std::vector<std::int32_t> lefts{0};
    std::vector<std::int32_t> tops{0};
    for (const RectI& other : taken) {
        lefts.push_back(other.right());
        tops.push_back(other.bottom());
    }
    for (const std::int32_t y : tops) {
        for (const std::int32_t x : lefts) {
            if (const RectI at{x, y, rect.width, rect.height}; isFree(at)) {
                return at;
            }
        }
    }
    return std::nullopt;
}

} // namespace

std::vector<Renderer::Crossfade> Renderer::planCrossfades(const Compositor& compositor,
                                                          std::span<const QuadDrawItem> draws,
                                                          std::span<const WobblyMeshPixels> meshes,
                                                          const QSize& targetSize, const RectI& clip, OutputId output,
                                                          const TargetColors& target, OffscreenCacheKey sharedKey)
{
    // An animation pack that took a draw over does the whole animation itself.
    const auto isIn = [](const QuadDrawItem& draw, ViewId view) {
        return draw.crossfadePart != CrossfadePart::None && draw.crossfadeView == view
            && !isCustomShaderDrawOp(draw.op);
    };
    // Two rounded shares of a color can miss it by one step in 8 bits.
    // A layer with a key replaces the one of the last frame, whose size a morph can change in each frame.
    const auto acquireLayer = [&](const QSize& size, OffscreenCacheKey key) -> PooledRenderTarget* {
        const int limit = m_device->rhi()->resourceLimit(QRhi::TextureSizeMax);
        return size.width() <= limit && size.height() <= limit
            ? m_rtPool.acquireKeyed(m_device->rhi(), key, size, QRhiTexture::RGBA16F, m_frameSerial,
                                    /*preserveContents=*/false, &m_device->deferredDestroy())
            : nullptr;
    };
    // The mesh shader draws one texture with square corners, and it converts no colors.
    const auto fitsMeshShader = [&](const QuadDrawItem& draw) {
        const ClientDmabufPool::ImportedEntry* const dmabuf =
            draw.buffer.isValid() ? m_dmabufPool.entry(draw.buffer) : nullptr;
        return draw.op == DrawOpKind::TexturedSurface && !hasRoundedCorners(draw.cornerRadiiPx)
            && !(dmabuf && dmabuf->isYuv) && !needsColorShader(draw, nullptr, target);
    };
    // The shaders that convert colors do not tilt. A layer gets the converted window, and the layer is tilted.
    const auto needsFlatLayer = [&](const QuadDrawItem& draw) {
        if (draw.op != DrawOpKind::Quad3D) {
            return false;
        }
        if (draw.externalTextureId != 0) {
            // The tilt shader reads sRGB values and the light of this output.
            const ColorImageDescription* const source = externalPictureFor(draw.externalTextureId, target).color;
            return !target.canTilt(source);
        }
        const SurfaceHot* const sh = compositor.surfaces().hot(draw.surface);
        if (draw.offscreenTargetId != 0 || !sh || sh->committed.isSinglePixel) {
            return false;
        }
        const ClientDmabufPool::ImportedEntry* const dmabuf =
            draw.buffer.isValid() ? m_dmabufPool.entry(draw.buffer) : nullptr;
        return (dmabuf && dmabuf->isYuv) || hasWideColors(draw)
            || draw.colorRepresentation.alphaMode != AlphaMode::PremultipliedElectrical;
    };
    const auto warpEachDraw = [&](Crossfade& fade, std::span<const QuadDrawItem> planned,
                                  const WobblyMeshPixels& mesh) {
        fade.ownLayer = false;
        for (const QuadDrawItem& draw : planned) {
            QuadDrawItem& warped = fade.flatDraws.emplace_back(draw);
            fade.drawMeshes.push_back(mesh.partOf(draw.dstPixels));
            if (draw.externalTextureId != 0 || fitsMeshShader(draw)) {
                warped.op = DrawOpKind::WobblySurface;
                warped.dstPixels = fade.drawMeshes.back().bounds();
            }
        }
    };
    struct SharedLayer
    {
        PooledRenderTarget* target = nullptr;
        std::vector<RectI> taken;
    };
    std::vector<SharedLayer> layers;
    std::vector<Crossfade> result;
    const RectI visible = clampToTarget(clip, targetSize.width(), targetSize.height());
    for (std::size_t i = 0; i < draws.size();) {
        const ViewId view = draws[i].crossfadeView;
        const bool isMorph = isIn(draws[i], view);
        bool isConverted = needsFlatLayer(draws[i]);
        if (!isMorph && !isConverted) {
            ++i;
            continue;
        }
        Crossfade fade;
        fade.begin = i;
        fade.progress = draws[i].crossfadeProgress;
        const bool isTilted = draws[i].op == DrawOpKind::Quad3D;
        // A pack that took over the main surface moves it without this mesh, and the rest of the window stays flat.
        const std::int32_t meshIndex = draws[i].op == DrawOpKind::WobblySurface ? -1 : draws[i].wobblyMeshIndex;
        const bool isWarped = meshIndex >= 0 && static_cast<std::size_t>(meshIndex) < meshes.size()
            && std::ranges::none_of(
                                  draws,
                                  [&](const QuadDrawItem& draw) {
                                      return draw.crossfadeView == view && isCustomShaderDrawOp(draw.op);
                                  });
        fade.ownLayer = isTilted || isWarped;
        bool hasOld = false;
        const QuadDrawItem* firstNew = nullptr;
        for (; i < draws.size() && (isMorph ? isIn(draws[i], view) : i == fade.begin); ++i) {
            const QuadDrawItem& draw = draws[i];
            isConverted |= needsFlatLayer(draw);
            fade.hidesFarther |= draw.hidesFarther;
            // The tilt and the mesh can move each pixel of the flat window into the clip.
            fade.rect =
                fade.rect.united(fade.ownLayer ? draw.dstPixels : croppedTo(draw, visible.intersected(draw.dstPixels)));
            if (draw.crossfadePart == CrossfadePart::Old) {
                hasOld = true;
            } else if (!firstNew) {
                firstNew = &draw;
            } else if (draw.node != firstNew->node) {
                fade.newIsOneTexture = false;
            }
        }
        fade.end = i;
        if (!firstNew && !isWarped && !isConverted) {
            continue; // The old picture alone has its share already.
        }
        const std::span<const QuadDrawItem> planned = draws.subspan(fade.begin, fade.end - fade.begin);
        if (isWarped && planned.size() == 1 && firstNew && fade.progress >= 1.0f && fitsMeshShader(*firstNew)) {
            warpEachDraw(fade, planned, meshes[static_cast<std::size_t>(meshIndex)]);
            result.push_back(std::move(fade));
            continue;
        }
        const bool needsLayer = hasOld || isWarped || isConverted || (!fade.newIsOneTexture && fade.progress < 1.0f);
        if (!needsLayer || fade.rect.isEmpty()) {
            fade.ownLayer = false;
            result.push_back(std::move(fade));
            continue;
        }
        const QSize rectSize(fade.rect.width, fade.rect.height);
        RectI at{0, 0, fade.rect.width, fade.rect.height};
        if (fade.ownLayer) {
            // At a fractional scale, a window that moves changes its size by one pixel and back. Each of these sizes
            // has a layer that stays.
            // A morph has a new size in each frame, so one layer is enough for it.
            const bool keepsSize = isWarped && fade.progress >= 1.0f;
            const auto variant =
                static_cast<std::uint8_t>(keepsSize ? (rectSize.width() & 1) | ((rectSize.height() & 1) << 1) : 0);
            fade.layer = acquireLayer(rectSize, OffscreenCacheKey{draws[fade.begin].node, output, variant});
            fade.place.size = rectSize;
        } else {
            for (SharedLayer& layer : layers) {
                if (const auto place = freePlace(fade.rect, layer.taken, targetSize)) {
                    at = *place;
                    layer.taken.push_back(at);
                    fade.layer = layer.target;
                    break;
                }
            }
            if (!fade.layer) {
                at = fade.rect;
                fade.layer = acquireLayer(targetSize, layers.empty() ? sharedKey : OffscreenCacheKey{});
                if (fade.layer) {
                    layers.push_back(SharedLayer{fade.layer, {at}});
                }
            }
            fade.place.size = targetSize;
        }
        if (!fade.layer) {
            // No memory is left for a layer. The old picture over the whole new one is the closest to the mix.
            if (isWarped) {
                fade.progress = 1.0f;
                warpEachDraw(fade, planned, meshes[static_cast<std::size_t>(meshIndex)]);
                result.push_back(std::move(fade));
            }
            continue;
        }
        if (!fade.ownLayer) {
            fade.place.offset = QPoint(at.x - fade.rect.x, at.y - fade.rect.y);
        }
        fade.mixItem.op = isTilted ? DrawOpKind::Quad3D
            : isWarped             ? DrawOpKind::WobblySurface
                                   : DrawOpKind::OffscreenTexture;
        fade.mixItem.dstPixels = fade.rect;
        const auto width = static_cast<float>(fade.place.size.width());
        const auto height = static_cast<float>(fade.place.size.height());
        fade.mixItem.srcUv = {static_cast<float>(at.x) / width, static_cast<float>(at.y) / height,
                              static_cast<float>(at.right()) / width, static_cast<float>(at.bottom()) / height};
        if (isWarped) {
            fade.mesh = meshes[static_cast<std::size_t>(meshIndex)].partOf(fade.rect);
            fade.mixItem.dstPixels = fade.mesh.bounds();
        }
        if (fade.ownLayer) {
            fade.mixItem.quad3DIndex = draws[fade.begin].quad3DIndex;
            fade.mixItem.cropPixels = draws[fade.begin].cropPixels;
            for (QuadDrawItem flat : planned) {
                if (isTilted) {
                    const SurfaceHot* const sh = compositor.surfaces().hot(flat.surface);
                    flat.op = flat.externalTextureId != 0   ? DrawOpKind::ExternalTexture
                        : sh && sh->committed.isSinglePixel ? DrawOpKind::SolidRect
                                                            : DrawOpKind::TexturedSurface;
                }
                flat.cropPixels =
                    isWarped && flat.crossfadePart == CrossfadePart::Old ? fade.mesh.oldPictureCrop : RectI{};
                if (!flat.cropPixels.isEmpty()) {
                    flat.cropPixels = flat.cropPixels.translated(-fade.rect.x, -fade.rect.y);
                }
                flat.dstPixels = flat.dstPixels.translated(-fade.rect.x, -fade.rect.y);
                fade.flatDraws.push_back(flat);
            }
        }
        result.push_back(std::move(fade));
    }
    return result;
}

void Renderer::planPackPictures(const Compositor& compositor, std::span<const QuadDrawItem> draws,
                                std::span<const CustomShaderDrawData> customDraws, const PackReader& reader,
                                const OffscreenTargets& offscreenTargets, PackPictures& pictures,
                                std::uint32_t& nextUboSlot)
{
    const auto isPlanned = [&](const PackPictureKey& key) {
        return std::ranges::contains(pictures, key, &PackPicture::key);
    };
    const auto keyFor = [&](PackSource source, std::uint64_t id, const TargetColors& colors) {
        return PackPictureKey{source, id, colors.isWide() ? reader.colorOutput : OutputId{}};
    };
    // Adds the picture when it has a target. The draw has its texture already.
    const auto add = [&](PackPicture&& planned, const ColorImageDescription* source, const TargetColors& colors,
                         const QSize& size) {
        if (!planned.target) {
            return;
        }
        PackPicture& picture = pictures.emplace_back(std::move(planned));
        picture.item.dstPixels = RectI{0, 0, size.width(), size.height()};
        picture.draw.item = &picture.item;
        pushFlatDraw(picture.item, source, colors, size, picture.draw, nextUboSlot);
    };
    const auto takePooled = [&](PackPicture& picture, const QSize& size, QRhiTexture::Format format) {
        if (PooledRenderTarget* const rt = m_rtPool.acquire(m_device->rhi(), size, format, m_frameSerial)) {
            picture.texture = rt->texture.get();
            picture.target = rt->renderTarget.get();
            picture.rpDesc = rt->renderPassDesc.get();
        }
    };

    const auto planSurface = [&](const QuadDrawItem& draw) {
        const SurfaceHot* const sh = compositor.surfaces().hot(draw.surface);
        if (!sh || !sh->committed.mapped || sh->committed.isSinglePixel) {
            return;
        }
        PackPicture picture;
        QuadDrawItem& item = picture.item;
        item.surface = draw.surface;
        item.buffer = draw.buffer;
        item.formatFlags = clientFormatFlags(sh->committed);
        item.drmFormat = sh->committed.drmFormat;
        item.hasColorDescription = sh->committed.hasColorDescription;
        item.colorDescription = sh->committed.colorDescription;
        item.renderIntent = sh->committed.renderIntent;
        item.colorRepresentation = sh->committed.colorRepresentation;
        const TargetColors colors = hasWideColors(item) ? reader.colors : TargetColors{};
        picture.key = keyFor(PackSource::Surface, draw.surface.raw, colors);
        if (isPlanned(picture.key) || !bindClientTexture(compositor, item, picture.draw)) {
            return;
        }
        if (!picture.draw.useYuvShader && item.formatFlags == QuadFormatFlags::None
            && !needsColorShader(item, nullptr, colors)) {
            return; // The pack can read the texture of the window.
        }
        const ClientDmabufPool::ImportedEntry* const dmabuf = picture.draw.dmabufTex;
        const QRhiTexture* const texture = dmabuf ? dmabuf->texture.get() : picture.draw.surfaceTex->texture.get();
        const QSize size = dmabuf ? QSize(dmabuf->width, dmabuf->height) : texture->pixelSize();
        takePooled(picture, size,
                   colors.isWide() || !hasEightBitChannels(texture->format()) ? QRhiTexture::RGBA16F
                                                                              : QRhiTexture::RGBA8);
        add(std::move(picture), nullptr, colors, size);
    };
    const auto planTexture = [&](PackSource kind, std::uint64_t id, QRhiTexture* texture,
                                 const ColorImageDescription* source, QuadFormatFlags formatFlags) {
        if (!texture || (reader.colors.takesUnchanged(source) && formatFlags == QuadFormatFlags::None)) {
            return;
        }
        PackPicture picture;
        const TargetColors colors = source ? reader.colors : TargetColors{};
        picture.key = keyFor(kind, id, colors);
        if (isPlanned(picture.key)) {
            return;
        }
        picture.item.op = DrawOpKind::OffscreenTexture;
        picture.item.formatFlags = formatFlags;
        picture.source = texture;
        takePooled(picture, texture->pixelSize(),
                   colors.isWide() || !hasEightBitChannels(texture->format()) ? QRhiTexture::RGBA16F
                                                                              : QRhiTexture::RGBA8);
        add(std::move(picture), source, colors, texture->pixelSize());
    };
    const auto planExternal = [&](std::uint64_t id) {
        if (const ExternalPicture picture = externalPictureFor(id, reader.colors); picture.entry) {
            planTexture(PackSource::External, id, picture.entry->texture, picture.color, picture.entry->formatFlags);
        }
    };
    const auto planOffscreen = [&](std::uint32_t id) {
        const auto it = offscreenTargets.find(id);
        if (it != offscreenTargets.end() && !reader.colors.takesUnchanged(it->second.source())) {
            planTexture(PackSource::Offscreen, id, it->second.rt->texture.get(), it->second.source(),
                        it->second.hasCoverageAlpha ? QuadFormatFlags::CoverageAlpha : QuadFormatFlags::None);
        }
    };
    const auto planStatic = [&](PackSource kind) {
        const auto it = m_staticBlurCaches.find(reader.backdropOutput);
        if (it == m_staticBlurCaches.end() || !it->second.colors.isLinear()) {
            return;
        }
        StaticBlurCacheEntry& cache = it->second;
        // SDR content needs no more than 8 bits, and white stays white.
        const TargetColors copyColors = cache.colorsForPacks();
        const bool takesCopy = cache.canServe(reader.colors);
        PackPicture picture;
        picture.key = takesCopy ? PackPictureKey{kind, reader.backdropOutput.raw, {}, true}
                                : keyFor(kind, reader.backdropOutput.raw, reader.colors);
        StaticBlurCacheEntry::PackCopy& copy = cache.copyForPacks(kind);
        const bool isCurrent = takesCopy && copy.texture && cache.valid && copy.contentSerial == cache.contentSerial;
        QRhiTexture* const texture = (kind == PackSource::StaticBlur ? cache.blurTex : cache.noBlurTex).get();
        if (isPlanned(picture.key) || isCurrent || !texture) {
            return;
        }
        const TargetColors colors = takesCopy ? copyColors : reader.colors;
        const QRhiTexture::Format format = colors.isWide() ? QRhiTexture::RGBA16F : QRhiTexture::RGBA8;
        ColorImageDescription source = *cache.colors.description();
        if (!cache.hasWideContent) {
            source.masteringMaxLuminanceNits = source.referenceLuminanceNits;
        }
        picture.staticCacheOutput = reader.backdropOutput;
        picture.item.op = DrawOpKind::OffscreenTexture;
        picture.source = texture;
        if (!takesCopy) {
            takePooled(picture, cache.pixelSize, format);
        } else if (ensurePackCopy(copy, cache.pixelSize, format)) {
            picture.texture = copy.texture.get();
            picture.target = copy.target.get();
            picture.rpDesc = copy.rpDesc.get();
        }
        add(std::move(picture), &source, colors, cache.pixelSize);
    };

    // The same order as in CustomShaderRenderer::resolveSlotTextures().
    for (const QuadDrawItem& draw : draws) {
        if (!isCustomShaderDrawOp(draw.op) || draw.customShaderIndex < 0
            || static_cast<std::size_t>(draw.customShaderIndex) >= customDraws.size()) {
            continue;
        }
        const CustomShaderDrawData& data = customDraws[static_cast<std::size_t>(draw.customShaderIndex)];
        if (draw.surface.isValid()) {
            planSurface(draw);
        } else if (draw.cursorShape == 0 && data.sourceOffscreenTargetId != 0) {
            planOffscreen(data.sourceOffscreenTargetId);
        } else if (draw.cursorShape == 0 && data.sourceTextureId != 0) {
            planExternal(data.sourceTextureId);
        }
        for (std::size_t i = 0; i < data.userTextureHandles.size(); ++i) {
            if (data.userTextureOffscreenTargets[i] != 0) {
                planOffscreen(data.userTextureOffscreenTargets[i]);
            } else if (data.userTextureHandles[i] != 0 && !data.userTextureIsCached[i]) {
                planExternal(data.userTextureHandles[i]);
            }
        }
        if (!data.needsBackdrop) {
            continue;
        }
        if (data.useSharedBlurredBackdrop) {
            planStatic(PackSource::StaticBlur);
        }
        if (data.backdropOffscreenTargetId != 0) {
            planOffscreen(data.backdropOffscreenTargetId);
        } else if (data.useStaticBackdrop) {
            planStatic(PackSource::StaticBackdrop);
        } else if (data.backdropTextureId != 0) {
            planExternal(data.backdropTextureId);
        }
    }
}

std::uint32_t Renderer::pushDepthUbo(Quad3DParamsStd140 params, std::uint32_t& nextUboSlot)
{
    const std::uint32_t slot = nextUboSlot++;
    params.flags[3] = 1;
    std::memcpy(m_uboStaging.data() + static_cast<std::size_t>(slot) * m_uboStride, &params, sizeof(params));
    return slot;
}

void Renderer::takeCrossfadeDraws(std::vector<Crossfade>& crossfades, std::vector<PreparedDraw>& draws,
                                  std::span<const Quad3DData> tilts, const QSize& targetSize,
                                  const TargetColors& target, std::uint32_t& nextUboSlot)
{
    // A layer holds the same kind of values as the target.
    const std::optional<ColorImageDescription> layerColors = target.description();
    if (std::ranges::none_of(crossfades, &Crossfade::layer)) {
        return;
    }
    const auto pushUbo = [&](const QuadDrawItem& item, const QSize& size, const WobblyMeshPixels& mesh,
                             std::optional<std::uint32_t>* depthSlot = nullptr) {
        const std::uint32_t slot = nextUboSlot++;
        const auto write = [&](const auto& params) {
            std::memcpy(m_uboStaging.data() + static_cast<std::size_t>(slot) * m_uboStride, &params, sizeof(params));
        };
        if (item.op == DrawOpKind::Quad3D) {
            Quad3DParamsStd140 params{};
            fillQuad3DParams(item, tilts[static_cast<std::size_t>(item.quad3DIndex)], size.width(), size.height(),
                             params);
            setQuad3DColors(layerColors ? &*layerColors : nullptr, target, params);
            write(params);
            if (depthSlot) {
                *depthSlot = pushDepthUbo(params, nextUboSlot);
            }
        } else if (item.op == DrawOpKind::WobblySurface) {
            WobblyParamsStd140 params{};
            fillWobblyParams(item, mesh, size.width(), size.height(), params);
            write(params);
        } else {
            QuadParamsStd140 params{};
            fillQuadParams(item, size.width(), size.height(), params);
            write(params);
        }
        return slot;
    };
    std::vector<PreparedDraw> kept;
    kept.reserve(draws.size());
    auto fade = crossfades.begin();
    for (PreparedDraw& draw : draws) {
        while (fade != crossfades.end() && draw.planDrawIndex >= fade->end) {
            ++fade;
        }
        if (fade == crossfades.end() || draw.planDrawIndex < fade->begin || !fade->layer) {
            kept.push_back(draw);
            continue;
        }
        if (fade->newDraws.empty() && fade->oldDraws.empty()) {
            PreparedDraw mix;
            mix.item = &fade->mixItem;
            mix.offscreenSrc = fade->layer;
            mix.blendEnabled = true;
            mix.quad3dBackfaceCull = fade->mixItem.op == DrawOpKind::Quad3D
                && tilts[static_cast<std::size_t>(fade->mixItem.quad3DIndex)].backfaceCull;
            mix.uboSlot =
                pushUbo(fade->mixItem, targetSize, fade->mesh, fade->hidesFarther ? &mix.depthUboSlot : nullptr);
            kept.push_back(mix);
            if (fade->fadesNewDraws()) {
                fade->fadeItem.op = DrawOpKind::SolidRect;
                fade->fadeItem.dstPixels = fade->drawRect();
                fade->fadeItem.colorRgba = {0.0f, 0.0f, 0.0f, 1.0f};
                fade->fadeItem.opacity = 1.0f - fade->progress;
                fade->fadeUboSlot = pushUbo(fade->fadeItem, fade->drawSize(targetSize), fade->mesh);
            }
        }
        if (draw.item->crossfadePart == CrossfadePart::Old) {
            draw.blendEnabled = true;
            draw.blend = DrawBlend::Add;
            fade->oldDraws.push_back(draw);
        } else {
            fade->newDraws.push_back(draw);
        }
    }
    draws = std::move(kept);
}

void Renderer::encodeCrossfades(QRhiCommandBuffer* cb, const std::vector<Crossfade>& crossfades,
                                const QSize& targetSize)
{
    std::vector<PooledRenderTarget*> done;
    for (const Crossfade& first : crossfades) {
        PooledRenderTarget* const layer = first.layer;
        if (!layer || std::ranges::contains(done, layer)) {
            continue;
        }
        done.push_back(layer);
        PHOSPHOR_GPU_ZONE(m_gpuTrace, cb, "Gpu::CrossfadePass");
        cb->beginPass(layer->renderTarget.get(), QColor(0, 0, 0, 0), {1.0f, 0});
        for (const Crossfade& fade : crossfades) {
            if (fade.layer != layer) {
                continue;
            }
            const QSize size = fade.drawSize(targetSize);
            const auto emit = [&](const PreparedDraw& draw) {
                emitDraw(cb, layer->renderPassDesc.get(), size.width(), size.height(), draw, nullptr, fade.drawRect(),
                         &fade.place);
            };
            std::ranges::for_each(fade.newDraws, emit);
            if (fade.fadesNewDraws()) {
                PreparedDraw share;
                share.item = &fade.fadeItem;
                share.uboSlot = fade.fadeUboSlot;
                share.blendEnabled = true;
                share.blend = DrawBlend::Fade;
                emit(share);
            }
            std::ranges::for_each(fade.oldDraws, emit);
        }
        cb->endPass();
        ++m_stats.crossfadeLayers;
    }
}

bool Renderer::executeFramePlan(Compositor& compositor, const FramePlan& plan, std::uint64_t presentTimeNs)
{
    bool submitted = false;
    const std::uint32_t presented = submitFramePlan(compositor, plan, {}, presentTimeNs, nullptr, &submitted);
    return plan.outputPasses.empty() ? submitted : (presented > 0);
}

std::uint32_t Renderer::submitFramePlan(Compositor& compositor, const FramePlan& plan,
                                        const std::vector<AcquiredTarget>& preAcquiredTargets,
                                        std::uint64_t presentTimeNs, std::vector<std::size_t>* presentedPassIndices,
                                        bool* outSubmitted)
{
    PHOSPHOR_ZONE_SCOPED_N("Renderer::submitFramePlan");
    if (outSubmitted) {
        *outSubmitted = false;
    }
    if (!m_initialized || !m_device || !m_device->rhi()) {
        return 0;
    }

    QRhi* rhi = m_device->rhi();
    if (rhi->isRecordingFrame()) {
        return 0;
    }
    m_frameCopiedExternalIds.clear();
    bool allOffscreenCopiesOk = true;
    ++m_frameSerial;

    // A layer has a draw of its own and one that fades the new picture. A tilted draw can need a layer too, and each
    // of the two also gives its depth.
    const auto crossfadeUboSlots = [](std::span<const QuadDrawItem> draws) {
        std::size_t slots = 0;
        for (const QuadDrawItem& item : draws) {
            slots += item.op == DrawOpKind::Quad3D ? 4 : item.crossfadePart != CrossfadePart::None ? 2 : 0;
        }
        return slots;
    };
    const auto isLiveBlurDraw = [](const QuadDrawItem& item) {
        return item.op == DrawOpKind::BlurBackdrop && !item.blur.optimizedStaticBackdrop && item.blur.isActive();
    };
    const auto hasLiveBlurDraw = [&](const OffscreenPassPlan& off) {
        return off.isDesktopPicture && std::ranges::any_of(off.draws, isLiveBlurDraw);
    };
    const auto liveBlurUboSlots = [&](std::span<const QuadDrawItem> draws) {
        std::size_t slots = 0;
        for (const QuadDrawItem& item : draws) {
            slots += isLiveBlurDraw(item) ? static_cast<std::size_t>(item.blur.passCount()) * 2 : 0;
        }
        return slots;
    };
    std::size_t totalUboSlots = 0;
    for (const auto& off : plan.offscreenPasses) {
        totalUboSlots += off.draws.size() + crossfadeUboSlots(off.draws)
            + (off.isDesktopPicture ? liveBlurUboSlots(off.draws) : 0) + (hasLiveBlurDraw(off) ? 1 : 0);
    }
    for (const auto& out : plan.outputPasses) {
        if (out.needsBackgroundClear) {
            totalUboSlots += 1;
        }
        // Reserve 3 extra UBO slots per output for optional gamma LUT, HDR encode, or 3D depth blit.
        totalUboSlots += out.draws.size() + crossfadeUboSlots(out.draws) + out.debugOverlays.size() + 3;
        if (out.hasStaticBlur) {
            totalUboSlots += out.staticBackdropDraws.size() + 16; // up to 4 Kawase levels (8 steps) + fallback
        }
        totalUboSlots += liveBlurUboSlots(out.draws);
    }
    // A pack reads its source, four textures, a backdrop and its blur. Each can need a conversion.
    const auto packPictureUboSlots = [](std::span<const CustomShaderDrawData> draws) {
        return draws.size() * 7;
    };
    for (const auto& off : plan.offscreenPasses) {
        totalUboSlots += packPictureUboSlots(off.customShaderDraws);
    }
    for (const auto& out : plan.outputPasses) {
        totalUboSlots += packPictureUboSlots(out.customShaderDraws);
    }
    if (!ensureUboCapacity(std::max<std::size_t>(1, totalUboSlots))) {
        return 0;
    }

    // Stage 0: Submit batched Vulkan acquire barriers for any client dma-bufs
    // sampled in this frame before starting QRhi's offscreen command buffer.
    if (m_dmabufPool.isInitialized()) {
        m_frameDmabufScratch.clear();
        for (const auto& off : plan.offscreenPasses) {
            for (const auto& item : off.draws) {
                if ((item.op == DrawOpKind::TexturedSurface || item.op == DrawOpKind::WobblySurface
                     || item.op == DrawOpKind::Quad3D || item.op == DrawOpKind::BlurBackdrop
                     || isCustomShaderDrawOp(item.op))
                    && item.buffer.isValid() && m_dmabufPool.entry(item.buffer)) {
                    m_frameDmabufScratch.push_back(item.buffer);
                }
            }
        }
        for (const auto& out : plan.outputPasses) {
            for (const auto& item : out.draws) {
                if ((item.op == DrawOpKind::TexturedSurface || item.op == DrawOpKind::WobblySurface
                     || item.op == DrawOpKind::Quad3D || item.op == DrawOpKind::BlurBackdrop
                     || isCustomShaderDrawOp(item.op))
                    && item.buffer.isValid() && m_dmabufPool.entry(item.buffer)) {
                    m_frameDmabufScratch.push_back(item.buffer);
                }
            }
            for (const auto& item : out.staticBackdropDraws) {
                if (item.op == DrawOpKind::TexturedSurface && item.buffer.isValid()
                    && m_dmabufPool.entry(item.buffer)) {
                    m_frameDmabufScratch.push_back(item.buffer);
                }
            }
        }
        if (!m_frameDmabufScratch.empty()) {
            if (!m_dmabufPool.acquireBuffersForFrame(m_frameDmabufScratch)) {
                qCWarning(lcPhosphorRenderer) << "Failed to submit client dma-buf acquire barriers";
            }
        }
    }

    (void)m_customShaders.beginFrame(plan, m_frameSerial);

    QRhiCommandBuffer* cb = nullptr;
    const QRhi::FrameOpResult beginRes = rhi->beginOffscreenFrame(&cb);
    if (beginRes != QRhi::FrameOpSuccess || !cb) {
        if (beginRes == QRhi::FrameOpDeviceLost) {
            m_pendingDeviceLost = true;
            ++m_stats.deviceLostCount;
        }
        return 0;
    }

    if (!m_staticUploaded) {
        QRhiResourceUpdateBatch* initBatch = rhi->nextResourceUpdateBatch();
        initBatch->uploadStaticBuffer(m_quadVbo.get(), kUnitQuadVertices);
        const std::vector<float> wobblyVerts = buildWobblyGridVertices();
        initBatch->uploadStaticBuffer(m_wobblyVbo.get(), wobblyVerts.data());
        constexpr std::uint8_t kWhitePixel[4] = {255, 255, 255, 255};
        QRhiTextureSubresourceUploadDescription whiteSub(kWhitePixel, sizeof(kWhitePixel));
        whiteSub.setSourceSize(QSize(1, 1));
        initBatch->uploadTexture(m_whiteFallbackTex.get(),
                                 QRhiTextureUploadDescription({QRhiTextureUploadEntry(0, 0, whiteSub)}));
        cb->resourceUpdate(initBatch);
        m_staticUploaded = true;
    }

    // Copy any pending layout-crossfade view snapshots BEFORE Stage 1 overwrites surface SHM textures.
    if (!m_pendingSnapshotCopies.empty()) {
        QRhiResourceUpdateBatch* snapBatch = rhi->nextResourceUpdateBatch();
        bool anyCopy = false;
        for (const PendingSnapshotCopy& sc : m_pendingSnapshotCopies) {
            if (sc.sourceTex && sc.dstTex) {
                snapBatch->copyTexture(sc.dstTex, sc.sourceTex);
                anyCopy = true;
            }
        }
        if (anyCopy) {
            cb->resourceUpdate(snapBatch);
        }
        m_pendingSnapshotCopies.clear();
    }

    // Stage 1: Upload dirty SHM surfaces before encoding any render pass.
    const auto samplesClientBuffer = [&](const QuadDrawItem& item) {
        if (item.op == DrawOpKind::Quad3D) {
            const SurfaceHot* const sh = compositor.surfaces().hot(item.surface);
            return !(sh && sh->committed.isSinglePixel);
        }
        return item.op == DrawOpKind::TexturedSurface || item.op == DrawOpKind::WobblySurface
            || item.op == DrawOpKind::BlurBackdrop || isCustomShaderDrawOp(item.op);
    };
    for (const auto& off : plan.offscreenPasses) {
        for (const auto& item : off.draws) {
            if (samplesClientBuffer(item) && item.surface.isValid()
                && !(item.buffer.isValid() && m_dmabufPool.entry(item.buffer))) {
                (void)uploadSurfaceShm(compositor, item.surface, cb);
            }
            if ((item.op == DrawOpKind::CursorSprite || isCustomShaderDrawOp(item.op)) && item.cursorShape != 0) {
                (void)uploadCursorSprite(compositor, item.cursorShape, off.scale, cb);
            }
        }
    }
    for (const auto& out : plan.outputPasses) {
        for (const auto& item : out.staticBackdropDraws) {
            if (item.op == DrawOpKind::TexturedSurface && item.surface.isValid()
                && !(item.buffer.isValid() && m_dmabufPool.entry(item.buffer))) {
                (void)uploadSurfaceShm(compositor, item.surface, cb);
            }
        }
        for (const auto& item : out.draws) {
            if (samplesClientBuffer(item) && item.surface.isValid()
                && !(item.buffer.isValid() && m_dmabufPool.entry(item.buffer))) {
                (void)uploadSurfaceShm(compositor, item.surface, cb);
            }
            if ((item.op == DrawOpKind::CursorSprite || isCustomShaderDrawOp(item.op)) && item.cursorShape != 0) {
                (void)uploadCursorSprite(compositor, item.cursorShape, out.scale, cb);
            }
        }
    }

    // Stage 2: Resolve offscreen pass dependency graph and acquire pooled targets.
    std::pmr::vector<std::size_t> offscreenOrder(compositor.frameArena().resource());
    const bool offscreenDagValid = resolveFramePlanPassOrder(plan, compositor.frameArena(), offscreenOrder);
    if (!offscreenDagValid) {
        qCWarning(lcPhosphorRenderer) << "Detected a cycle or duplicate target ID in the FramePlan offscreen pass "
                                         "dependency graph. Skipping offscreen passes.";
        if (!plan.offscreenPasses.empty()) {
            allOffscreenCopiesOk = false;
        }
    }

    const auto retirePoolTex = [](void* ud, QRhiTexture* tex) {
        if (auto* cs = static_cast<CustomShaderRenderer*>(ud)) {
            cs->invalidateExternalTexture(tex);
        }
    };

    OffscreenTargets offscreenTargets;
    for (const std::size_t p : offscreenOrder) {
        const auto& off = plan.offscreenPasses[p];
        if (off.targetId == 0 || off.pixelWidth <= 0 || off.pixelHeight <= 0) {
            continue;
        }
        const auto acquire = [&](QRhiTexture::Format format) {
            const OffscreenCacheKey cacheKey{off.cacheNode, off.output, off.cacheVariant};
            const QSize size(off.pixelWidth, off.pixelHeight);
            // A live blur reads the target in the middle of its pass.
            const bool isResumed = hasLiveBlurDraw(off);
            const bool withDepth = std::ranges::contains(off.draws, DrawOpKind::Quad3D, &QuadDrawItem::op);
            return cacheKey.isValid()
                ? m_rtPool.acquireKeyed(rhi, cacheKey, size, format, m_frameSerial, /*preserveContents=*/isResumed,
                                        &m_device->deferredDestroy(), retirePoolTex, &m_customShaders, withDepth)
                : m_rtPool.acquire(rhi, size, format, m_frameSerial, /*preserveContents=*/isResumed, withDepth);
        };
        OffscreenTarget target;
        target.colorOutput = off.colorOutput.isValid() ? off.colorOutput : off.output;
        target.colors = TargetColors::ofPass(compositor.outputs().hot(target.colorOutput), off.colors);
        target.hasCoverageAlpha = off.hasCoverageAlpha;
        target.rt = acquire(target.colors.isWide() ? QRhiTexture::RGBA16F : QRhiTexture::RGBA8);
        if (!target.rt && target.colors.isWide()) {
            // The picture without its highlights is better than none.
            target.colors = {};
            target.rt = acquire(QRhiTexture::RGBA8);
        }
        if (target.rt) {
            target.description = target.colors.description();
            offscreenTargets[off.targetId] = std::move(target);
        }
    }

    std::uint32_t nextUboSlot = 0;
    auto pushUbo = [&](const QuadDrawItem& item, std::int32_t rtW, std::int32_t rtH) -> std::uint32_t {
        const std::uint32_t slot = nextUboSlot++;
        QuadParamsStd140 params{};
        fillQuadParams(item, rtW, rtH, params);
        std::memcpy(m_uboStaging.data() + static_cast<std::size_t>(slot) * m_uboStride, &params, sizeof(params));
        return slot;
    };

    const auto prepareBlur = [&](const QuadDrawItem& item, const QSize& size, PreparedDraw& pd) {
        // Resolve optional linked surface texture for direct transparency masking.
        if (const SurfaceHot* const sh = item.surface.isValid() ? compositor.surfaces().hot(item.surface) : nullptr;
            sh && sh->committed.mapped) {
            if (sh->committed.isDmabuf && sh->committed.buffer.isValid()) {
                if (const auto* dm = m_dmabufPool.entry(sh->committed.buffer); dm && dm->acquired) {
                    pd.blurMaskTex = dm->texture.get();
                }
            } else if (sh->committed.isShm) {
                if (const auto sit = m_surfaceTextures.find(item.surface); sit != m_surfaceTextures.end()) {
                    pd.blurMaskTex = sit->second.texture.get();
                }
            }
        }
        pd.blendEnabled = true;
        pd.uboSlot = nextUboSlot++;
        QuadParamsStd140 params{};
        fillBlurCompositeParams(item, size.width(), size.height(), pd.blurMaskTex != nullptr, params);
        std::memcpy(m_uboStaging.data() + static_cast<std::size_t>(pd.uboSlot) * m_uboStride, &params, sizeof(params));
        if (!item.blur.optimizedStaticBackdrop) {
            pd.liveKawasePassCount = item.blur.passCount();
            pd.liveKawaseFirstSlot = nextUboSlot;
            fillKawaseUboSlots(size, item.blur.radiusPx, pd.liveKawasePassCount, nextUboSlot);
        }
    };

    // False when the draw has no picture.
    const auto prepareTilt = [&](const QuadDrawItem& item, std::span<const Quad3DData> tilts, const QSize& size,
                                 const TargetColors& colors, PreparedDraw& pd) {
        if (item.quad3DIndex < 0 || static_cast<std::size_t>(item.quad3DIndex) >= tilts.size()) {
            return false;
        }
        const ColorImageDescription* source = nullptr;
        if (item.offscreenTargetId != 0) {
            auto it = offscreenTargets.find(item.offscreenTargetId);
            if (it == offscreenTargets.end()) {
                return false;
            }
            pd.offscreenSrc = it->second.rt;
            source = it->second.source();
        } else if (item.externalTextureId != 0) {
            const ExternalPicture picture = externalPictureFor(item.externalTextureId, colors);
            if (!picture.entry || !ensureExternalSrb(*picture.entry)) {
                return false;
            }
            pd.externalTex = picture.entry;
            source = picture.color;
        } else if (item.surface.isValid()) {
            const SurfaceHot* const sh = compositor.surfaces().hot(item.surface);
            if (sh && sh->committed.isSinglePixel) {
                pd.useWhiteFallback = true;
            } else if (!bindClientTexture(compositor, item, pd)) {
                return false;
            }
        } else {
            pd.useWhiteFallback = true;
        }
        const Quad3DData& q3d = tilts[static_cast<std::size_t>(item.quad3DIndex)];
        pd.quad3dBackfaceCull = q3d.backfaceCull;
        pd.blendEnabled = !item.opaque || item.opacity < 0.999f || hasRoundedCorners(item.cornerRadiiPx);
        QuadDrawItem uboItem = item;
        if ((pd.externalTex && pd.externalTex->yInverted) || (pd.offscreenSrc && rhi->isYUpInFramebuffer())) {
            uboItem.formatFlags = uboItem.formatFlags | QuadFormatFlags::YInvert;
        }
        // Without memory for the layer, a window that needs a conversion stays flat.
        if (!pd.useWhiteFallback
            && (pd.useYuvShader || hasWideColors(item)
                || item.colorRepresentation.alphaMode != AlphaMode::PremultipliedElectrical
                || !colors.canTilt(source))) {
            pushFlatDraw(uboItem, source, colors, size, pd, nextUboSlot);
            return true;
        }
        if (pd.useWhiteFallback
            && (colors.isLinear() || uboItem.hasColorDescription
                || uboItem.colorRepresentation.alphaMode != AlphaMode::PremultipliedElectrical)) {
            uboItem.colorRgba = convertSolidColorForOutput(uboItem, colors);
        }
        const std::uint32_t slot = nextUboSlot++;
        Quad3DParamsStd140 q3dParams{};
        fillQuad3DParams(uboItem, q3d, size.width(), size.height(), q3dParams);
        if (pd.useWhiteFallback) {
            // The color of the draw has the light of the scene already.
            const std::optional<ColorImageDescription> own = colors.description();
            setQuad3DColors(own ? &*own : nullptr, colors, q3dParams);
        } else {
            setQuad3DColors(source, colors, q3dParams);
        }
        std::memcpy(m_uboStaging.data() + static_cast<std::size_t>(slot) * m_uboStride, &q3dParams, sizeof(q3dParams));
        pd.uboSlot = slot;
        if (item.opacity >= 0.999f && item.hidesFarther) {
            pd.depthUboSlot = pushDepthUbo(q3dParams, nextUboSlot);
        }
        return true;
    };

    // The background of a pass that keeps the contents of its target. Such a pass does not clear it.
    struct PassClear
    {
        QuadDrawItem item;
        PreparedDraw draw;
    };
    std::vector<std::unique_ptr<PassClear>> offscreenClears(plan.offscreenPasses.size());
    std::vector<std::vector<PreparedDraw>> offscreenPrepared(plan.offscreenPasses.size());
    std::vector<std::vector<Crossfade>> offscreenCrossfades(plan.offscreenPasses.size());
    // The draw with the share of the new picture in its opacity, when no layer gives it the share. @p shared holds it.
    const auto withShare = [](const QuadDrawItem& planned, std::size_t index, const std::vector<Crossfade>& crossfades,
                              QuadDrawItem& shared) -> const QuadDrawItem& {
        if (planned.crossfadePart != CrossfadePart::New) {
            return planned;
        }
        const auto fade = std::ranges::find_if(crossfades, [&](const Crossfade& candidate) {
            return index >= candidate.begin && index < candidate.end;
        });
        if (fade == crossfades.end() || fade->newDrawOpacity() >= 1.0f) {
            return planned;
        }
        shared = planned;
        shared.opacity *= fade->newDrawOpacity();
        shared.opaque = false;
        return shared;
    };
    // The crossfade that has a draw of its own for this draw of the plan.
    const auto replacedBy = [](std::size_t index, const std::vector<Crossfade>& crossfades) -> const Crossfade* {
        const auto fade = std::ranges::find_if(crossfades, [&](const Crossfade& candidate) {
            return !candidate.flatDraws.empty() && index >= candidate.begin && index < candidate.end;
        });
        return fade == crossfades.end() ? nullptr : &*fade;
    };
    for (std::size_t p = 0; p < plan.offscreenPasses.size(); ++p) {
        const auto& off = plan.offscreenPasses[p];
        auto& list = offscreenPrepared[p];
        list.reserve(off.draws.size());
        const auto ownTarget = offscreenTargets.find(off.targetId);
        const TargetColors colors = ownTarget != offscreenTargets.end() ? ownTarget->second.colors : TargetColors{};
        const QSize offSize(off.pixelWidth, off.pixelHeight);
        if (ownTarget != offscreenTargets.end() && ownTarget->second.rt->preserveContents) {
            auto clear = std::make_unique<PassClear>();
            clear->item.op = DrawOpKind::SolidRect;
            clear->item.dstPixels = RectI{0, 0, off.pixelWidth, off.pixelHeight};
            clear->item.colorRgba = colorInTarget(off.clearColor, colors);
            clear->item.opaque = true;
            clear->draw.item = &clear->item;
            clear->draw.uboSlot = pushUbo(clear->item, off.pixelWidth, off.pixelHeight);
            offscreenClears[p] = std::move(clear);
        }
        offscreenCrossfades[p] = planCrossfades(
            compositor, off.draws, off.wobblyMeshes, offSize, RectI{0, 0, off.pixelWidth, off.pixelHeight}, off.output,
            colors, OffscreenCacheKey{off.cacheNode, off.output, OffscreenPassPlan::kCrossfadeVariant});
        QuadDrawItem shared;
        for (std::size_t drawIdx = 0; drawIdx < off.draws.size(); ++drawIdx) {
            const Crossfade* const fade = replacedBy(drawIdx, offscreenCrossfades[p]);
            const QuadDrawItem& planned = fade ? fade->flatDraws[drawIdx - fade->begin] : off.draws[drawIdx];
            const QSize drawSize = fade ? fade->drawSize(offSize) : offSize;
            const QuadDrawItem& item = withShare(planned, drawIdx, offscreenCrossfades[p], shared);
            PreparedDraw pd;
            pd.item = &planned;
            pd.planDrawIndex = drawIdx;
            if (isCustomShaderDrawOp(item.op)) {
                pd.isCustomShader = true;
                list.push_back(pd);
                continue;
            }
            if (item.op == DrawOpKind::BlurBackdrop) {
                if (off.isDesktopPicture && item.blur.isActive()) {
                    prepareBlur(item, offSize, pd);
                    list.push_back(pd);
                }
                continue;
            }
            if (item.op == DrawOpKind::Quad3D) {
                if (prepareTilt(item, off.quad3Ds, offSize, colors, pd)) {
                    list.push_back(pd);
                }
                continue;
            }
            const bool solidMaskOrShadow =
                item.op == DrawOpKind::SolidRect && (!item.cutoutPixels.isEmpty() || item.shadowSoftnessPx > 0.0f);
            pd.blendEnabled = !item.opaque || item.opacity < 0.999f || hasRoundedCorners(item.cornerRadiiPx)
                || solidMaskOrShadow || item.op == DrawOpKind::WobblySurface;
            const bool isExternal = item.op == DrawOpKind::ExternalTexture
                || (item.op == DrawOpKind::WobblySurface && item.externalTextureId != 0);
            const ColorImageDescription* source = nullptr;
            if (!isExternal && (item.op == DrawOpKind::TexturedSurface || item.op == DrawOpKind::WobblySurface)) {
                if (!bindClientTexture(compositor, item, pd)) {
                    continue;
                }
            } else if (item.op == DrawOpKind::OffscreenTexture) {
                auto it = offscreenTargets.find(item.offscreenTargetId);
                if (it == offscreenTargets.end()) {
                    continue;
                }
                pd.offscreenSrc = it->second.rt;
                source = it->second.source();
            } else if (isExternal) {
                const ExternalPicture picture = externalPictureFor(item.externalTextureId, colors);
                if (!picture.entry || !ensureExternalSrb(*picture.entry)) {
                    continue;
                }
                pd.externalTex = picture.entry;
                source = picture.color;
            } else if (item.op == DrawOpKind::CursorSprite) {
                const CursorBitmap& bmp = compositor.resolveCursorSprite(item.cursorShape, off.scale);
                auto it = m_cursorSpriteTextures.find(bmp.contentSerial);
                if (it == m_cursorSpriteTextures.end() || !ensureSurfaceSrb(it->second)) {
                    continue;
                }
                pd.surfaceTex = &it->second;
            }
            QuadDrawItem uboItem = item;
            if (pd.externalTex && pd.externalTex->yInverted) {
                uboItem.formatFlags = uboItem.formatFlags | QuadFormatFlags::YInvert;
            }
            if (item.op == DrawOpKind::WobblySurface && !pd.useYuvShader && !needsColorShader(item, source, colors)) {
                if (!fade
                    && (item.wobblyMeshIndex < 0
                        || static_cast<std::size_t>(item.wobblyMeshIndex) >= off.wobblyMeshes.size())) {
                    continue;
                }
                pd.uboSlot = nextUboSlot++;
                WobblyParamsStd140 wParams{};
                fillWobblyParams(uboItem,
                                 fade ? fade->drawMeshes[drawIdx - fade->begin]
                                      : off.wobblyMeshes[static_cast<std::size_t>(item.wobblyMeshIndex)],
                                 off.pixelWidth, off.pixelHeight, wParams);
                std::memcpy(m_uboStaging.data() + static_cast<std::size_t>(pd.uboSlot) * m_uboStride, &wParams,
                            sizeof(wParams));
            } else {
                pushFlatDraw(uboItem, source, colors, drawSize, pd, nextUboSlot);
            }
            list.push_back(pd);
        }
        takeCrossfadeDraws(offscreenCrossfades[p], list, off.quad3Ds, offSize, colors, nextUboSlot);
    }

    struct PreparedOutput
    {
        std::size_t passIndex = 0;
        const OutputFramePlan* plan = nullptr;
        AcquiredTarget target{};
        QuadDrawItem clearItem;
        std::uint32_t clearUboSlot = 0;
        bool hasClear = false;
        PooledRenderTarget* gammaSceneRt = nullptr;
        GammaLutEntry* gammaLut = nullptr;
        std::uint32_t gammaUboSlot = 0;
        PooledRenderTarget* zoomSceneRt = nullptr;
        QRhiGraphicsPipeline* zoomPipe = nullptr;
        QRhiShaderResourceBindings* zoomSrb = nullptr;
        std::uint32_t zoomUboSlot = 0;
        PooledRenderTarget* hdrSceneRt = nullptr;
        QRhiGraphicsPipeline* hdrPipe = nullptr;
        QRhiShaderResourceBindings* hdrSrb = nullptr;
        bool effectiveHdr = false;
        TargetColors colors; ///< Of the scene
        std::uint32_t hdrEncodeUboSlot = 0;
        PooledRenderTarget* depthSceneRt = nullptr;
        QRhiGraphicsPipeline* depthBlitPipe = nullptr;
        QRhiShaderResourceBindings* depthBlitSrb = nullptr;
        std::uint32_t depthBlitUboSlot = 0;
        bool useHeadlessDepthTarget = false;
        std::vector<PreparedDraw> draws;
        std::vector<Crossfade> crossfades;
        std::vector<PreparedDraw> debugOverlays;
        bool rebuildStaticCache = false;
        bool reuseStaticNoBlur = false; ///< Only the blur of the static backdrop is new
        std::uint16_t staticBlurRadiusPx = 0;
        long staticSettingsRadiusPx = 0;
        std::uint32_t staticKawaseFirstSlot = 0;
        std::uint32_t staticKawasePassCount = 0;
        std::vector<PreparedDraw> staticBackdropPrepared;
    };

    std::vector<PreparedOutput> preparedOutputs;
    preparedOutputs.reserve(plan.outputPasses.size());

    for (std::size_t outIdx = 0; outIdx < plan.outputPasses.size(); ++outIdx) {
        const auto& out = plan.outputPasses[outIdx];
        if (!out.output.isValid() || out.pixelWidth <= 0 || out.pixelHeight <= 0 || out.renderDamagePx.isEmpty()) {
            continue;
        }
        AcquiredTarget target{};
        if (outIdx < preAcquiredTargets.size() && preAcquiredTargets[outIdx].isValid()) {
            target = preAcquiredTargets[outIdx];
        } else {
            auto& scPtr = m_swapchains[out.output];
            if (!scPtr) {
                scPtr = std::make_unique<HeadlessSwapchain>();
            }
            if (!scPtr->ensureSize(rhi, QSize(out.pixelWidth, out.pixelHeight))) {
                continue;
            }
            HeadlessSwapchain::Slot* slot = scPtr->acquireNext();
            if (!slot) {
                continue;
            }
            target.headlessSwapchain = scPtr.get();
            target.headlessSlot = slot;
        }
        if (!target.renderTarget() || !target.renderPassDesc()) {
            continue;
        }

        PreparedOutput po;
        po.passIndex = outIdx;
        po.plan = &out;
        po.target = target;

        bool passNeedsDepth = out.needsDepthBuffer;
        if (!passNeedsDepth) {
            for (const auto& item : out.draws) {
                if (item.op == DrawOpKind::Quad3D) {
                    passNeedsDepth = true;
                    break;
                }
            }
        }

        // Acquire HDR RGBA16F intermediate target and validate its encode pipeline + SRB BEFORE filling
        // any output UBOs so a fallback to SDR never emits unencoded linear BT.2020 into finalRt.
        if (out.hdrEnabled) {
            QRhiGraphicsPipeline* const hp =
                pipelineFor(target.renderPassDesc(), PipelineKind::HdrEncode, /*blendEnabled=*/false);
            PooledRenderTarget* const hdrRt = hp
                ? m_rtPool.acquire(rhi, QSize(out.pixelWidth, out.pixelHeight), QRhiTexture::RGBA16F, m_frameSerial,
                                   /*preserveContents=*/out.hasLiveBlur, /*withDepth=*/passNeedsDepth)
                : nullptr;
            if (hdrRt && hdrRt->texture && hp) {
                const auto uboStages =
                    QRhiShaderResourceBinding::VertexStage | QRhiShaderResourceBinding::FragmentStage;
                auto srb = std::unique_ptr<QRhiShaderResourceBindings>(rhi->newShaderResourceBindings());
                const OutputHot* const ohHdr = compositor.outputs().hot(out.output);
                const bool hdrA11yZoom = (!ohHdr || ohHdr->powerOn) && out.isAccessibilityZoomed();
                QRhiSampler* const hdrSampler = hdrA11yZoom ? m_sampler.get() : m_nearestSampler.get();
                srb->setBindings({
                    QRhiShaderResourceBinding::uniformBufferWithDynamicOffset(0, uboStages, m_ubo.get(),
                                                                              sizeof(ColorParamsStd140)),
                    QRhiShaderResourceBinding::sampledTexture(1, QRhiShaderResourceBinding::FragmentStage,
                                                              hdrRt->texture.get(), hdrSampler),
                });
                if (srb->create()) {
                    po.hdrSceneRt = hdrRt;
                    po.hdrPipe = hp;
                    po.hdrSrb = srb.get();
                    m_transientOffscreenSrbs.push_back(std::move(srb));
                    po.effectiveHdr = true;
                }
            }
        }
        po.colors = TargetColors::ofScene(out, po.effectiveHdr);
        const TargetColors& colors = po.colors;

        if (out.needsBackgroundClear && !out.clearDamagePx.isEmpty()) {
            po.clearItem.op = DrawOpKind::SolidRect;
            po.clearItem.dstPixels = RectI{0, 0, out.pixelWidth, out.pixelHeight};
            po.clearItem.colorRgba = colorInTarget(out.backgroundColor, colors);
            if (colors.isLinear()) {
                po.clearItem.colorRgba[3] = 1.0f;
            }
            po.clearItem.opacity = 1.0f;
            po.clearItem.opaque = true;
            po.clearUboSlot = pushUbo(po.clearItem, out.pixelWidth, out.pixelHeight);
            po.hasClear = true;
        }

        std::uint16_t maxStaticBlurRadius = 0;
        po.draws.reserve(out.draws.size());
        const QSize sceneSize(out.pixelWidth, out.pixelHeight);
        po.crossfades = planCrossfades(compositor, out.draws, out.wobblyMeshes, sceneSize, out.renderDamagePx.extents(),
                                       out.output, colors);
        QuadDrawItem shared;
        for (std::size_t drawIdx = 0; drawIdx < out.draws.size(); ++drawIdx) {
            const Crossfade* const fade = replacedBy(drawIdx, po.crossfades);
            const QuadDrawItem& planned = fade ? fade->flatDraws[drawIdx - fade->begin] : out.draws[drawIdx];
            const QSize drawSize = fade ? fade->drawSize(sceneSize) : sceneSize;
            const QuadDrawItem& item = withShare(planned, drawIdx, po.crossfades, shared);
            PreparedDraw pd;
            pd.item = &planned;
            pd.planDrawIndex = drawIdx;
            if (isCustomShaderDrawOp(item.op)) {
                pd.isCustomShader = true;
                po.draws.push_back(pd);
                continue;
            }
            if (item.op == DrawOpKind::Quad3D) {
                if (prepareTilt(item, out.quad3Ds, sceneSize, colors, pd)) {
                    po.draws.push_back(pd);
                }
                continue;
            }
            const ColorImageDescription* source = nullptr;
            const bool solidMaskOrShadow =
                item.op == DrawOpKind::SolidRect && (!item.cutoutPixels.isEmpty() || item.shadowSoftnessPx > 0.0f);
            pd.blendEnabled = !item.opaque || item.opacity < 0.999f || hasRoundedCorners(item.cornerRadiiPx)
                || solidMaskOrShadow || item.op == DrawOpKind::BlurBackdrop || item.op == DrawOpKind::WobblySurface;
            const bool isExternal = item.op == DrawOpKind::ExternalTexture
                || (item.op == DrawOpKind::WobblySurface && item.externalTextureId != 0);
            if (!isExternal && (item.op == DrawOpKind::TexturedSurface || item.op == DrawOpKind::WobblySurface)) {
                if (!bindClientTexture(compositor, item, pd)) {
                    continue;
                }
            } else if (item.op == DrawOpKind::BlurBackdrop) {
                if (!item.blur.isActive()) {
                    continue;
                }
                if (item.blur.optimizedStaticBackdrop) {
                    maxStaticBlurRadius = std::max(maxStaticBlurRadius, item.blur.radiusPx);
                }
                prepareBlur(item, sceneSize, pd);
                po.draws.push_back(pd);
                continue;
            } else if (item.op == DrawOpKind::OffscreenTexture) {
                auto it = offscreenTargets.find(item.offscreenTargetId);
                if (it == offscreenTargets.end()) {
                    continue;
                }
                pd.offscreenSrc = it->second.rt;
                source = it->second.source();
            } else if (isExternal) {
                const ExternalPicture picture = externalPictureFor(item.externalTextureId, colors);
                if (!picture.entry || !ensureExternalSrb(*picture.entry)) {
                    continue;
                }
                pd.externalTex = picture.entry;
                source = picture.color;
            } else if (item.op == DrawOpKind::CursorSprite) {
                const CursorBitmap& bmp = compositor.resolveCursorSprite(item.cursorShape, out.scale);
                auto it = m_cursorSpriteTextures.find(bmp.contentSerial);
                if (it == m_cursorSpriteTextures.end() || !ensureSurfaceSrb(it->second)) {
                    continue;
                }
                pd.surfaceTex = &it->second;
            }
            if (item.op == DrawOpKind::WobblySurface && !pd.useYuvShader && !needsColorShader(item, source, colors)) {
                if (!fade
                    && (item.wobblyMeshIndex < 0
                        || static_cast<std::size_t>(item.wobblyMeshIndex) >= out.wobblyMeshes.size())) {
                    continue;
                }
                const std::uint32_t slot = nextUboSlot++;
                WobblyParamsStd140 wParams{};
                fillWobblyParams(item,
                                 fade ? fade->drawMeshes[drawIdx - fade->begin]
                                      : out.wobblyMeshes[static_cast<std::size_t>(item.wobblyMeshIndex)],
                                 out.pixelWidth, out.pixelHeight, wParams);
                std::memcpy(m_uboStaging.data() + static_cast<std::size_t>(slot) * m_uboStride, &wParams,
                            sizeof(wParams));
                pd.uboSlot = slot;
                po.draws.push_back(pd);
                continue;
            }
            QuadDrawItem uboItem = item;
            if (pd.externalTex && pd.externalTex->yInverted) {
                uboItem.formatFlags = uboItem.formatFlags | QuadFormatFlags::YInvert;
            }
            pushFlatDraw(uboItem, source, colors, drawSize, pd, nextUboSlot);
            po.draws.push_back(pd);
        }
        takeCrossfadeDraws(po.crossfades, po.draws, out.quad3Ds, sceneSize, colors, nextUboSlot);

        // Check whether this output's cached static-background blur buffer needs a rebuild.
        std::uint16_t targetStaticRadius = std::max(maxStaticBlurRadius, out.maxStaticBlurRadiusPx);
        const QRhiTexture::Format staticCacheFmt = po.effectiveHdr ? QRhiTexture::RGBA16F : QRhiTexture::RGBA8;
        if (out.hasStaticBlur && (targetStaticRadius > 0 || out.rebuildStaticBlurCache)) {
            StaticBlurCacheEntry& cache = m_staticBlurCaches[out.output];
            const QSize outSz(out.pixelWidth, out.pixelHeight);
            // In pixels, so that a new scale of the output counts as a change of the settings.
            const OutputHot* const cacheOutput = compositor.outputs().hot(out.output);
            const long settingsRadius = std::lround(static_cast<double>(compositor.effectsConfig().blurRadiusPx)
                                                    * (cacheOutput ? cacheOutput->fractionalScale : 1.0));
            const bool stale = !cache.fits(outSz, staticCacheFmt, out.staticBlurCacheRevision, targetStaticRadius)
                || out.rebuildStaticBlurCache;
            if (cache.settingsRadiusPx == settingsRadius) {
                targetStaticRadius = std::max(targetStaticRadius, cache.cachedRadiusPx);
            }
            if (stale && ensureStaticBlurCacheTargets(cache, outSz, staticCacheFmt)) {
                po.rebuildStaticCache = true;
                po.staticBlurRadiusPx = targetStaticRadius;
                po.staticSettingsRadiusPx = settingsRadius;
                po.reuseStaticNoBlur = cache.valid && cache.cachedRevision == out.staticBlurCacheRevision
                    && out.staticBackdropDraws.empty();
                cache.colors = colors;
                ++cache.contentSerial;
                if (!po.reuseStaticNoBlur) {
                    cache.hasWideContent = std::ranges::any_of(out.staticBackdropDraws, hasWideColors);
                }
                po.staticBackdropPrepared.reserve(out.staticBackdropDraws.size());
                for (const auto& sItem : out.staticBackdropDraws) {
                    PreparedDraw spd;
                    spd.item = &sItem;
                    spd.blendEnabled =
                        !sItem.opaque || sItem.opacity < 0.999f || hasRoundedCorners(sItem.cornerRadiiPx);
                    if (sItem.op == DrawOpKind::TexturedSurface && !bindClientTexture(compositor, sItem, spd)) {
                        continue;
                    }
                    pushFlatDraw(sItem, nullptr, colors, outSz, spd, nextUboSlot);
                    po.staticBackdropPrepared.push_back(spd);
                }
                BlurParams tmpBp;
                tmpBp.strength = 1.0f;
                tmpBp.radiusPx = targetStaticRadius;
                po.staticKawasePassCount = tmpBp.passCount();
                po.staticKawaseFirstSlot = nextUboSlot;
                fillKawaseUboSlots(outSz, targetStaticRadius, po.staticKawasePassCount, nextUboSlot);
            }
        }

        po.debugOverlays.reserve(out.debugOverlays.size());
        for (const auto& item : out.debugOverlays) {
            PreparedDraw pd;
            pd.item = &item;
            pd.blendEnabled = true;
            QuadDrawItem dbgItem = item;
            if (colors.isLinear() && dbgItem.op == DrawOpKind::SolidRect) {
                dbgItem.colorRgba = convertSolidColorForOutput(dbgItem, colors);
            }
            pd.uboSlot = pushUbo(dbgItem, out.pixelWidth, out.pixelHeight);
            po.debugOverlays.push_back(pd);
        }

        const OutputHot* const ohPower = compositor.outputs().hot(out.output);
        const bool outputPowered = !ohPower || ohPower->powerOn;
        if (po.effectiveHdr && po.hdrSceneRt) {
            const bool isCapture = po.target.isCaptureTarget();
            const bool swizzle10Rb = !isCapture && po.target.dmabufSwapchain
                && isSwizzled10BitDrmFormat(po.target.dmabufSwapchain->drmFormat());
            const std::uint32_t hSlot = nextUboSlot++;
            ColorParamsStd140 hParams{};
            fillHdrEncodeParams(out, isCapture, swizzle10Rb, hParams);
            if (!outputPowered) {
                hParams.srcUv[0] = 0.0f;
                hParams.srcUv[1] = 0.0f;
                hParams.srcUv[2] = 1.0f;
                hParams.srcUv[3] = 1.0f;
                hParams.flags[2] = 0;
            }
            std::memcpy(m_uboStaging.data() + static_cast<std::size_t>(hSlot) * m_uboStride, &hParams, sizeof(hParams));
            po.hdrEncodeUboSlot = hSlot;
        } else if (!po.effectiveHdr) {
            const bool a11yActive = outputPowered && out.hasAccessibilityPostPass();
            const bool isZoomed = outputPowered && out.isAccessibilityZoomed();
            const ZoomSrcUv uv = a11yActive
                ? computeZoomSrcUv(out.accessibilityZoom, out.accessibilityCenterX, out.accessibilityCenterY)
                : ZoomSrcUv{};
            const std::int32_t a11yFlags = a11yActive ? static_cast<std::int32_t>(out.accessibilityFilterFlags()) : 0;
            if (GammaLutEntry* const lut = uploadOutputGammaLut(compositor, out.output, cb)) {
                if (PooledRenderTarget* const sceneRt =
                        m_rtPool.acquire(rhi, QSize(out.pixelWidth, out.pixelHeight), QRhiTexture::RGBA8, m_frameSerial,
                                         /*preserveContents=*/out.hasLiveBlur, /*withDepth=*/passNeedsDepth)) {
                    if (ensureGammaSrb(*lut, *sceneRt, isZoomed)) {
                        po.gammaSceneRt = sceneRt;
                        po.gammaLut = lut;
                        QuadDrawItem gammaQuad;
                        gammaQuad.op = DrawOpKind::OffscreenTexture;
                        gammaQuad.dstPixels = RectI{0, 0, out.pixelWidth, out.pixelHeight};
                        gammaQuad.srcUv = {uv.u0, uv.v0, uv.u1, uv.v1};
                        gammaQuad.colorRgba = {1.0f / static_cast<float>(lut->lutSize), 0.0f, 0.0f, 1.0f};
                        gammaQuad.opacity = 1.0f;
                        gammaQuad.opaque = true;
                        gammaQuad.formatFlags = QuadFormatFlags::IgnoreAlpha;
                        if (rhi->isYUpInFramebuffer()) {
                            gammaQuad.formatFlags = gammaQuad.formatFlags | QuadFormatFlags::YInvert;
                        }
                        const std::uint32_t gSlot = nextUboSlot++;
                        QuadParamsStd140 gParams{};
                        fillQuadParams(gammaQuad, out.pixelWidth, out.pixelHeight, gParams);
                        gParams.flags[2] = lut->lutSize;
                        gParams.flags[3] = a11yFlags;
                        std::memcpy(m_uboStaging.data() + static_cast<std::size_t>(gSlot) * m_uboStride, &gParams,
                                    sizeof(gParams));
                        po.gammaUboSlot = gSlot;
                    }
                }
            }
            if (!po.gammaSceneRt && a11yActive) {
                QRhiGraphicsPipeline* const zp =
                    pipelineFor(target.renderPassDesc(), PipelineKind::AccessibilityZoom, /*blendEnabled=*/false);
                PooledRenderTarget* const zRt = zp
                    ? m_rtPool.acquire(rhi, QSize(out.pixelWidth, out.pixelHeight), QRhiTexture::RGBA8, m_frameSerial,
                                       /*preserveContents=*/out.hasLiveBlur, /*withDepth=*/passNeedsDepth)
                    : nullptr;
                if (zRt && zRt->texture && zp) {
                    const auto uboStages =
                        QRhiShaderResourceBinding::VertexStage | QRhiShaderResourceBinding::FragmentStage;
                    QRhiSampler* const zoomSampler = isZoomed ? m_sampler.get() : m_nearestSampler.get();
                    auto srb = std::unique_ptr<QRhiShaderResourceBindings>(rhi->newShaderResourceBindings());
                    srb->setBindings({
                        QRhiShaderResourceBinding::uniformBufferWithDynamicOffset(0, uboStages, m_ubo.get(),
                                                                                  sizeof(QuadParamsStd140)),
                        QRhiShaderResourceBinding::sampledTexture(1, QRhiShaderResourceBinding::FragmentStage,
                                                                  zRt->texture.get(), zoomSampler),
                    });
                    if (srb->create()) {
                        po.zoomSceneRt = zRt;
                        po.zoomPipe = zp;
                        po.zoomSrb = srb.get();
                        m_transientOffscreenSrbs.push_back(std::move(srb));
                        QuadDrawItem zoomQuad;
                        zoomQuad.op = DrawOpKind::OffscreenTexture;
                        zoomQuad.dstPixels = RectI{0, 0, out.pixelWidth, out.pixelHeight};
                        zoomQuad.srcUv = {uv.u0, uv.v0, uv.u1, uv.v1};
                        zoomQuad.opacity = 1.0f;
                        zoomQuad.opaque = true;
                        zoomQuad.formatFlags = QuadFormatFlags::IgnoreAlpha;
                        if (rhi->isYUpInFramebuffer()) {
                            zoomQuad.formatFlags = zoomQuad.formatFlags | QuadFormatFlags::YInvert;
                        }
                        const std::uint32_t zSlot = nextUboSlot++;
                        QuadParamsStd140 zParams{};
                        fillQuadParams(zoomQuad, out.pixelWidth, out.pixelHeight, zParams);
                        zParams.flags[2] = a11yFlags;
                        std::memcpy(m_uboStaging.data() + static_cast<std::size_t>(zSlot) * m_uboStride, &zParams,
                                    sizeof(zParams));
                        po.zoomUboSlot = zSlot;
                    }
                }
            }
        }

        const bool hasPostIntermediate = (po.effectiveHdr && po.hdrSceneRt) || (po.gammaSceneRt && po.gammaLut)
            || (po.zoomSceneRt && po.zoomPipe && po.zoomSrb);
        if (target.headlessSwapchain && target.headlessSlot) {
            if (passNeedsDepth && !hasPostIntermediate) {
                if (target.headlessSwapchain->ensureSlotDepth(rhi, *target.headlessSlot, out.hasLiveBlur)) {
                    po.useHeadlessDepthTarget = true;
                }
            } else {
                // Drop depth attachments on return to 2D compositing or when an intermediate owns depth.
                target.headlessSwapchain->releaseAllDepth(&m_device->deferredDestroy(), m_frameSerial);
            }
        } else if (passNeedsDepth && !hasPostIntermediate && target.dmabufSwapchain && target.dmabufSlot) {
            // Render 3D scene into a pooled depth-attached target and blit onto the DRM swapchain.
            QRhiGraphicsPipeline* const dp =
                pipelineFor(target.renderPassDesc(), PipelineKind::Textured, /*blendEnabled=*/false);
            PooledRenderTarget* const dRt = dp
                ? m_rtPool.acquire(rhi, QSize(out.pixelWidth, out.pixelHeight), QRhiTexture::RGBA8, m_frameSerial,
                                   /*preserveContents=*/out.hasLiveBlur, /*withDepth=*/true)
                : nullptr;
            if (dRt && dRt->texture && dp) {
                const auto uboStages =
                    QRhiShaderResourceBinding::VertexStage | QRhiShaderResourceBinding::FragmentStage;
                auto srb = std::unique_ptr<QRhiShaderResourceBindings>(rhi->newShaderResourceBindings());
                srb->setBindings({
                    QRhiShaderResourceBinding::uniformBufferWithDynamicOffset(0, uboStages, m_ubo.get(),
                                                                              sizeof(ColorParamsStd140)),
                    QRhiShaderResourceBinding::sampledTexture(1, QRhiShaderResourceBinding::FragmentStage,
                                                              dRt->texture.get(), m_nearestSampler.get()),
                });
                if (srb->create()) {
                    po.depthSceneRt = dRt;
                    po.depthBlitPipe = dp;
                    po.depthBlitSrb = srb.get();
                    m_transientOffscreenSrbs.push_back(std::move(srb));
                    QuadDrawItem blitQuad;
                    blitQuad.op = DrawOpKind::OffscreenTexture;
                    blitQuad.dstPixels = RectI{0, 0, out.pixelWidth, out.pixelHeight};
                    blitQuad.srcUv = {0.0f, 0.0f, 1.0f, 1.0f};
                    blitQuad.opacity = 1.0f;
                    blitQuad.opaque = true;
                    blitQuad.formatFlags = QuadFormatFlags::IgnoreAlpha;
                    if (rhi->isYUpInFramebuffer()) {
                        blitQuad.formatFlags = blitQuad.formatFlags | QuadFormatFlags::YInvert;
                    }
                    po.depthBlitUboSlot = pushUbo(blitQuad, out.pixelWidth, out.pixelHeight);
                }
            }
        }

        preparedOutputs.push_back(std::move(po));
    }

    PackPictures packPictures;
    for (const std::size_t p : offscreenOrder) {
        const auto& off = plan.offscreenPasses[p];
        if (const auto it = offscreenTargets.find(off.targetId); it != offscreenTargets.end()) {
            const PackReader reader{it->second.colors.ofPackPictures(), it->second.colorOutput, off.output};
            planPackPictures(compositor, off.draws, off.customShaderDraws, reader, offscreenTargets, packPictures,
                             nextUboSlot);
        }
    }
    for (const PreparedOutput& po : preparedOutputs) {
        const PackReader reader{po.colors.ofPackPictures(), po.plan->output, po.plan->output};
        planPackPictures(compositor, po.plan->draws, po.plan->customShaderDraws, reader, offscreenTargets, packPictures,
                         nextUboSlot);
    }

    if (nextUboSlot > 0) {
        QRhiResourceUpdateBatch* uboBatch = rhi->nextResourceUpdateBatch();
        uboBatch->updateDynamicBuffer(m_ubo.get(), 0, static_cast<quint32>(nextUboSlot * m_uboStride),
                                      m_uboStaging.data());
        cb->resourceUpdate(uboBatch);
    }

    std::unordered_map<QRhiTexture*, QRhiShaderResourceBindings*> textureSrbs;
    auto srbForTexture = [&](QRhiTexture* texture) -> QRhiShaderResourceBindings* {
        if (!texture) {
            return nullptr;
        }
        auto it = textureSrbs.find(texture);
        if (it != textureSrbs.end()) {
            return it->second;
        }
        const auto uboStages = QRhiShaderResourceBinding::VertexStage | QRhiShaderResourceBinding::FragmentStage;
        auto srb = std::unique_ptr<QRhiShaderResourceBindings>(rhi->newShaderResourceBindings());
        srb->setBindings({
            QRhiShaderResourceBinding::uniformBufferWithDynamicOffset(0, uboStages, m_ubo.get(),
                                                                      sizeof(ColorParamsStd140)),
            QRhiShaderResourceBinding::sampledTexture(1, QRhiShaderResourceBinding::FragmentStage, texture,
                                                      m_sampler.get()),
        });
        if (!srb->create()) {
            return nullptr;
        }
        QRhiShaderResourceBindings* raw = srb.get();
        textureSrbs[texture] = raw;
        m_transientOffscreenSrbs.push_back(std::move(srb));
        return raw;
    };

    const auto encodePackPicture = [&](PackPicture& picture) {
        QRhiShaderResourceBindings* const srb = picture.source ? srbForTexture(picture.source) : nullptr;
        if (picture.source && !srb) {
            return;
        }
        PHOSPHOR_GPU_ZONE(m_gpuTrace, cb, "Gpu::PackPicture");
        const RectI& all = picture.item.dstPixels;
        cb->beginPass(picture.target, QColor(0, 0, 0, 0), {1.0f, 0});
        emitDraw(cb, picture.rpDesc, all.width, all.height, picture.draw, srb, all);
        cb->endPass();
        picture.isReady = true;
        ++m_stats.packPictures;
    };
    for (PackPicture& picture : packPictures) {
        if (picture.key.source == PackSource::Surface || picture.key.source == PackSource::External) {
            encodePackPicture(picture);
        }
    }

    // Stage 3a: Rebuild stale per-output static-background caches (BACKGROUND + BOTTOM) before
    // offscreen surface-chain passes so tiled/panel surface packs can bind noBlurTex immediately.
    for (auto& po : preparedOutputs) {
        if (!po.rebuildStaticCache) {
            continue;
        }
        const OutputFramePlan& out = *po.plan;
        auto cacheIt = m_staticBlurCaches.find(out.output);
        if (cacheIt == m_staticBlurCaches.end() || !cacheIt->second.noBlurRt || !cacheIt->second.blurRt) {
            continue;
        }
        StaticBlurCacheEntry& cache = cacheIt->second;
        const QSize outSz(out.pixelWidth, out.pixelHeight);
        if (!po.reuseStaticNoBlur) {
            PHOSPHOR_GPU_ZONE(m_gpuTrace, cb, "Gpu::StaticBackdrop");
            // The cache also serves later frames. Around the pictures of a moving desktop, the plan has another color.
            cb->beginPass(cache.noBlurRt.get(), backgroundIn(compositor.backgroundColor(), po.colors), {1.0f, 0});
            const RectI fullScissor{0, 0, out.pixelWidth, out.pixelHeight};
            for (const auto& spd : po.staticBackdropPrepared) {
                emitDraw(cb, cache.noBlurRpDesc.get(), out.pixelWidth, out.pixelHeight, spd, nullptr, fullScissor);
            }
            cb->endPass();
        }

        if (po.staticBlurRadiusPx > 0 && po.staticKawasePassCount > 0) {
            PHOSPHOR_GPU_ZONE(m_gpuTrace, cb, "Gpu::StaticBackdropKawase");
            if (encodeKawaseChain(cb, cache.noBlurTex.get(), cache.blurRt.get(), cache.blurRpDesc.get(), outSz,
                                  po.staticKawasePassCount, po.staticKawaseFirstSlot)) {
                cache.cachedRevision = out.staticBlurCacheRevision;
                cache.cachedRadiusPx = po.staticBlurRadiusPx;
                cache.settingsRadiusPx = po.staticSettingsRadiusPx;
                cache.valid = true;
                ++m_stats.staticBlurCacheRebuilds;
            } else {
                cache.valid = false;
            }
        } else {
            cache.cachedRevision = out.staticBlurCacheRevision;
            cache.cachedRadiusPx = 0;
            cache.valid = true;
            ++m_stats.staticBlurCacheRebuilds;
        }
    }

    for (PackPicture& picture : packPictures) {
        if (picture.key.source != PackSource::StaticBackdrop && picture.key.source != PackSource::StaticBlur) {
            continue;
        }
        const auto cache = m_staticBlurCaches.find(picture.staticCacheOutput);
        if (cache == m_staticBlurCaches.end() || !cache->second.valid) {
            continue;
        }
        encodePackPicture(picture);
        if (picture.isReady && picture.key.isStaticCopy) {
            cache->second.copyForPacks(picture.key.source).contentSerial = cache->second.contentSerial;
        }
    }

    auto makeCustomLookup = [&](const PackReader& packReader) {
        struct LookupCtx
        {
            Renderer* renderer = nullptr;
            const Compositor* compositor = nullptr;
            const OffscreenTargets* offscreenTargets = nullptr;
            const PackPictures* pictures = nullptr;
            PackReader reader;
            OutputId outputId; ///< Of the backdrop

            /// The converted picture, if the pack cannot read the texture itself.
            [[nodiscard]] bool findConverted(PackSource source, std::uint64_t id, QRhiTexture** outTex,
                                             QRhiSampler** outSampler) const
            {
                const auto find = [&](OutputId colors) {
                    return std::ranges::find_if(*pictures, [&](const PackPicture& picture) {
                        return picture.isReady && picture.key == PackPictureKey{source, id, colors};
                    });
                };
                auto it = reader.colors.isWide() ? find(reader.colorOutput) : pictures->end();
                if (it == pictures->end()) {
                    it = find(OutputId{}); // sRGB, which each reader can take
                }
                if (it == pictures->end()) {
                    return false;
                }
                *outTex = it->texture;
                *outSampler = renderer->m_sampler.get();
                return true;
            }

            /// The static backdrop or its blur. The cache of an HDR output has a copy for the packs.
            [[nodiscard]] bool findStatic(PackSource source, QRhiTexture** outTex, QRhiSampler** outSampler) const
            {
                const auto it = renderer->m_staticBlurCaches.find(outputId);
                if (!outputId.isValid() || it == renderer->m_staticBlurCaches.end() || !it->second.valid) {
                    return false;
                }
                StaticBlurCacheEntry& cache = it->second;
                const bool isBlur = source == PackSource::StaticBlur;
                if (isBlur && cache.cachedRadiusPx == 0) {
                    return false;
                }
                if (cache.colors.isLinear() && !cache.canServe(reader.colors)) {
                    return findConverted(source, outputId.raw, outTex, outSampler);
                }
                const StaticBlurCacheEntry::PackCopy& copy = cache.copyForPacks(source);
                *outTex = !cache.colors.isLinear()              ? (isBlur ? cache.blurTex : cache.noBlurTex).get()
                    : copy.contentSerial == cache.contentSerial ? copy.texture.get()
                                                                : nullptr;
                *outSampler = renderer->m_sampler.get();
                return *outTex != nullptr;
            }
        };
        return std::pair<LookupCtx, CustomTextureLookup>{
            LookupCtx{this, &compositor, &offscreenTargets, &packPictures, packReader, packReader.backdropOutput},
            CustomTextureLookup{
                nullptr,
                [](void* ud, SurfaceId surfId, BufferId bufId, QRhiTexture** outTex, QRhiSampler** outSampler) -> bool {
                    auto* ctx = static_cast<LookupCtx*>(ud);
                    Renderer* const self = ctx ? ctx->renderer : nullptr;
                    if (!self || !outTex || !outSampler) {
                        return false;
                    }
                    if (ctx->findConverted(PackSource::Surface, surfId.raw, outTex, outSampler)) {
                        return true;
                    }
                    if (bufId.isValid()) {
                        if (ClientDmabufPool::ImportedEntry* dm = self->m_dmabufPool.entry(bufId);
                            dm && dm->acquired && dm->texture) {
                            *outTex = dm->texture.get();
                            *outSampler = self->m_sampler.get();
                            return true;
                        }
                    }
                    if (surfId.isValid()) {
                        if (const auto sit = self->m_surfaceTextures.find(surfId);
                            sit != self->m_surfaceTextures.end() && sit->second.texture) {
                            *outTex = sit->second.texture.get();
                            *outSampler = self->m_sampler.get();
                            return true;
                        }
                    }
                    return false;
                },
                [](void* ud, std::uint64_t extId, QRhiTexture** outTex, QRhiSampler** outSampler) -> bool {
                    auto* ctx = static_cast<LookupCtx*>(ud);
                    Renderer* const self = ctx ? ctx->renderer : nullptr;
                    if (!self || !outTex || !outSampler) {
                        return false;
                    }
                    if (ctx->findConverted(PackSource::External, extId, outTex, outSampler)) {
                        return true;
                    }
                    if (const ExternalPicture picture = self->externalPictureFor(extId, ctx->reader.colors);
                        picture.entry && picture.entry->texture) {
                        *outTex = picture.entry->texture;
                        *outSampler = self->m_sampler.get();
                        return true;
                    }
                    return false;
                },
                [](void* ud, std::uint32_t targetId, QRhiTexture** outTex, QRhiSampler** outSampler) -> bool {
                    auto* ctx = static_cast<LookupCtx*>(ud);
                    if (!ctx || !ctx->renderer || !ctx->offscreenTargets || !outTex || !outSampler) {
                        return false;
                    }
                    if (ctx->findConverted(PackSource::Offscreen, targetId, outTex, outSampler)) {
                        return true;
                    }
                    if (const auto oit = ctx->offscreenTargets->find(targetId);
                        oit != ctx->offscreenTargets->end() && oit->second.rt->texture) {
                        *outTex = oit->second.rt->texture.get();
                        *outSampler = ctx->renderer->m_sampler.get();
                        return true;
                    }
                    return false;
                },
                [](void* ud, QRhiTexture** outTex, QRhiSampler** outSampler) -> bool {
                    auto* ctx = static_cast<LookupCtx*>(ud);
                    if (!ctx || !ctx->renderer || !outTex || !outSampler) {
                        return false;
                    }
                    return ctx->findStatic(PackSource::StaticBackdrop, outTex, outSampler);
                },
                [](void* ud, QRhiTexture** outTex, QRhiSampler** outSampler) -> bool {
                    auto* ctx = static_cast<LookupCtx*>(ud);
                    if (!ctx || !ctx->renderer || !outTex || !outSampler) {
                        return false;
                    }
                    return ctx->findStatic(PackSource::StaticBlur, outTex, outSampler);
                },
                [](void* ud, std::uint32_t shape, double scale, QRhiTexture** outTex,
                   QRhiSampler** outSampler) -> bool {
                    auto* ctx = static_cast<LookupCtx*>(ud);
                    if (!ctx || !ctx->renderer || !ctx->compositor || !outTex || !outSampler || shape == 0) {
                        return false;
                    }
                    const CursorBitmap& bmp = ctx->compositor->resolveCursorSprite(shape, scale);
                    if (!bmp.isValid() || bmp.contentSerial == 0) {
                        return false;
                    }
                    if (const auto it = ctx->renderer->m_cursorSpriteTextures.find(bmp.contentSerial);
                        it != ctx->renderer->m_cursorSpriteTextures.end() && it->second.texture) {
                        *outTex = it->second.texture.get();
                        *outSampler = ctx->renderer->m_sampler.get();
                        return true;
                    }
                    return false;
                },
            }};
    };

    auto makeBlurCompositeSrb = [&](QRhiTexture* blurTex, QRhiTexture* noBlurTex,
                                    QRhiTexture* maskTex) -> QRhiShaderResourceBindings* {
        if (!blurTex || !noBlurTex) {
            return nullptr;
        }
        QRhiTexture* const resolvedMask = maskTex ? maskTex : m_whiteFallbackTex.get();
        const auto uboStages = QRhiShaderResourceBinding::VertexStage | QRhiShaderResourceBinding::FragmentStage;
        auto srb = std::unique_ptr<QRhiShaderResourceBindings>(rhi->newShaderResourceBindings());
        srb->setBindings({
            QRhiShaderResourceBinding::uniformBufferWithDynamicOffset(0, uboStages, m_ubo.get(),
                                                                      sizeof(QuadParamsStd140)),
            QRhiShaderResourceBinding::sampledTexture(1, QRhiShaderResourceBinding::FragmentStage, blurTex,
                                                      m_sampler.get()),
            QRhiShaderResourceBinding::sampledTexture(2, QRhiShaderResourceBinding::FragmentStage, noBlurTex,
                                                      m_sampler.get()),
            QRhiShaderResourceBinding::sampledTexture(3, QRhiShaderResourceBinding::FragmentStage, resolvedMask,
                                                      m_sampler.get()),
        });
        if (!srb->create()) {
            return nullptr;
        }
        QRhiShaderResourceBindings* raw = srb.get();
        m_transientOffscreenSrbs.push_back(std::move(srb));
        return raw;
    };

    // A pass that a blur can interrupt.
    struct BlurTarget
    {
        QSize size;
        QRhiTexture* texture = nullptr;
        const TargetColors* colors = nullptr;
        OutputId output; ///< Of the static backdrop
        const OutputDamageRing::DamageList* clips = nullptr;
        std::span<const RectI> blurClipRects; ///< See QuadDrawItem::blurClipRectOffset
        QRhiTextureRenderTarget* rt = nullptr; ///< Of the pass that runs
        QRhiRenderPassDescriptor* rpDesc = nullptr;
        QRhiTextureRenderTarget* resumeRt = nullptr;
        QRhiRenderPassDescriptor* resumeRpDesc = nullptr;
        // Blur nodes with no other draw between them, such as the panels of one overlay, share one blur pass.
        bool isShared = false;
        std::uint16_t sharedRadiusPx = 0;
        PooledRenderTarget* noBlur = nullptr; ///< The next blur of the pass writes these two again.
        PooledRenderTarget* blur = nullptr;
    };
    // The passes run one after the other, so the next one can take the targets.
    const auto endBlurs = [&](const BlurTarget& target) {
        m_rtPool.release(target.noBlur);
        m_rtPool.release(target.blur);
    };
    const auto encodeBlur = [&](const PreparedDraw& pd, BlurTarget& target) {
        const QuadDrawItem& item = *pd.item;
        const auto& clips = *target.clips;
        const RectI whole = item.dstPixels;
        const std::span<const RectI> parts = item.blurClipRectCount == 0
            ? std::span(&whole, 1)
            : target.blurClipRects.subspan(
                  std::min<std::size_t>(item.blurClipRectOffset, target.blurClipRects.size()),
                  std::min<std::size_t>(
                      item.blurClipRectCount,
                      target.blurClipRects.size()
                          - std::min<std::size_t>(item.blurClipRectOffset, target.blurClipRects.size())));
        const auto forEachClip = [&](const auto& visit) {
            for (std::size_t r = 0; r < clips.size(); ++r) {
                for (const RectI& part : parts) {
                    const RectI clip = clips[r].intersected(part).intersected(whole);
                    if (!clip.isEmpty()) {
                        visit(clip);
                    }
                }
            }
        };
        bool isShown = false;
        forEachClip([&](const RectI&) {
            isShown = true;
        });
        if (!isShown) {
            return;
        }
        const auto composite = [&](QRhiTexture* blurTex, QRhiTexture* noBlurTex) {
            QRhiShaderResourceBindings* const srb = makeBlurCompositeSrb(blurTex, noBlurTex, pd.blurMaskTex);
            if (!srb) {
                return false;
            }
            forEachClip([&](const RectI& clip) {
                emitDraw(cb, target.rpDesc, target.size.width(), target.size.height(), pd, srb, clip);
            });
            return true;
        };
        if (item.blur.optimizedStaticBackdrop) {
            const auto cache = m_staticBlurCaches.find(target.output);
            if (cache != m_staticBlurCaches.end() && cache->second.valid
                && cache->second.colors.isLinear() == target.colors->isLinear()
                && composite(cache->second.blurTex.get(), cache->second.noBlurTex.get())) {
                ++m_stats.staticBlurFastDraws;
            }
            return;
        }
        // Close the active pass, copy its picture, and run Dual-Kawase once for this blur node. Then resume the pass.
        // On an output, the composite covers the padding too, because a blur above this one samples it there. The
        // padding is restored after the pass.
        if (!target.texture) {
            return;
        }
        if (target.isShared && target.sharedRadiusPx == item.blur.radiusPx) {
            (void)composite(target.blur->texture.get(), target.noBlur->texture.get());
            return;
        }
        for (PooledRenderTarget** const scratch : {&target.noBlur, &target.blur}) {
            if (!*scratch) {
                *scratch = m_rtPool.acquire(rhi, target.size, target.texture->format(), m_frameSerial);
            }
        }
        PooledRenderTarget* const noBlur = target.noBlur;
        PooledRenderTarget* const blur = target.blur;
        if (!noBlur || !blur) {
            return;
        }
        target.isShared = false;
        cb->endPass();
        bool isBlurred = false;
        {
            PHOSPHOR_GPU_ZONE(m_gpuTrace, cb, "Gpu::LiveBackdropBlur");
            QRhiResourceUpdateBatch* copyBatch = rhi->nextResourceUpdateBatch();
            copyBatch->copyTexture(noBlur->texture.get(), target.texture);
            cb->resourceUpdate(copyBatch);
            isBlurred =
                encodeKawaseChain(cb, noBlur->texture.get(), blur->renderTarget.get(), blur->renderPassDesc.get(),
                                  target.size, pd.liveKawasePassCount, pd.liveKawaseFirstSlot);
        }
        target.rt = target.resumeRt;
        target.rpDesc = target.resumeRpDesc;
        cb->beginPass(target.rt, QColor(0, 0, 0, 0), {1.0f, 0});
        if (isBlurred && composite(blur->texture.get(), noBlur->texture.get())) {
            ++m_stats.liveBlurDraws;
            target.isShared = true;
            target.sharedRadiusPx = item.blur.radiusPx;
        }
    };

    // Stage 3b: Execute offscreen passes in resolved topological dependency order (zero nested render passes).
    for (const std::size_t p : offscreenOrder) {
        const auto& off = plan.offscreenPasses[p];
        auto it = offscreenTargets.find(off.targetId);
        if (it == offscreenTargets.end() || !it->second.rt->renderTarget) {
            if (off.copyToExternalTextureId != 0) {
                allOffscreenCopiesOk = false;
            }
            continue;
        }
        PooledRenderTarget* rt = it->second.rt;
        const TargetColors& colors = it->second.colors;
        if (!off.customShaderDraws.empty()) {
            auto [offLookupCtx, offTexLookup] =
                makeCustomLookup(PackReader{colors.ofPackPictures(), it->second.colorOutput, off.output});
            offTexLookup.userData = &offLookupCtx;
            (void)m_customShaders.prepareOffscreenDraws(off, cb, rt->renderTarget.get(), rt->renderPassDesc.get(),
                                                        packOutputColor(colors), offTexLookup, m_frameSerial);
        }
        const std::array<float, 4> clear = colorInTarget(off.clearColor, colors);
        const QColor clearCol = QColor::fromRgbF(clear[0], clear[1], clear[2], clear[3]);
        {
            encodeCrossfades(cb, offscreenCrossfades[p], QSize(off.pixelWidth, off.pixelHeight));
            PHOSPHOR_GPU_ZONE(m_gpuTrace, cb, "Gpu::OffscreenPass");
            cb->beginPass(rt->renderTarget.get(), clearCol, {1.0f, 0});
            const RectI fullScissor{0, 0, off.pixelWidth, off.pixelHeight};
            OutputDamageRing::DamageList wholePass;
            wholePass.add(fullScissor);
            BlurTarget blurTarget;
            blurTarget.size = QSize(off.pixelWidth, off.pixelHeight);
            blurTarget.texture = rt->preserveContents ? rt->texture.get() : nullptr;
            blurTarget.colors = &colors;
            blurTarget.output = off.output;
            blurTarget.clips = &wholePass;
            blurTarget.blurClipRects = off.blurClipRectsPx;
            blurTarget.rt = rt->renderTarget.get();
            blurTarget.rpDesc = rt->renderPassDesc.get();
            // With a depth buffer, the pass goes on with the depth that it has.
            const bool hasDepthResume = rt->depthResumeRenderTarget && rt->depthResumeRenderPassDesc;
            blurTarget.resumeRt = hasDepthResume ? rt->depthResumeRenderTarget.get() : blurTarget.rt;
            blurTarget.resumeRpDesc = hasDepthResume ? rt->depthResumeRenderPassDesc.get() : blurTarget.rpDesc;
            if (offscreenClears[p]) {
                emitDraw(cb, rt->renderPassDesc.get(), off.pixelWidth, off.pixelHeight, offscreenClears[p]->draw,
                         nullptr, fullScissor);
            }
            for (const auto& pd : offscreenPrepared[p]) {
                if (!pd.isCustomShader && pd.item->op == DrawOpKind::BlurBackdrop) {
                    encodeBlur(pd, blurTarget);
                    continue;
                }
                blurTarget.isShared = false;
                if (pd.isCustomShader) {
                    (void)m_customShaders.emitCustomDraw(pd.planDrawIndex, cb, blurTarget.rt, blurTarget.rpDesc,
                                                         off.pixelWidth, off.pixelHeight,
                                                         croppedTo(*pd.item, fullScissor));
                    continue;
                }
                QRhiShaderResourceBindings* overrideSrb =
                    pd.offscreenSrc ? srbForTexture(pd.offscreenSrc->texture.get()) : nullptr;
                if (pd.item->op == DrawOpKind::WobblySurface && !pd.useYuvShader && !pd.useColorShader) {
                    overrideSrb = makeWobblySrb(pd);
                    if (!overrideSrb) {
                        continue;
                    }
                }
                emitDraw(cb, blurTarget.rpDesc, off.pixelWidth, off.pixelHeight, pd, overrideSrb, fullScissor);
            }
            cb->endPass();
            endBlurs(blurTarget);
        }
        for (PackPicture& picture : packPictures) {
            if (picture.key.source == PackSource::Offscreen && picture.key.id == off.targetId) {
                encodePackPicture(picture);
            }
        }

        if (off.copyToExternalTextureId != 0) {
            bool copiedThisPass = false;
            if (rt->texture) {
                if (const auto eit = m_externalTextures.find(off.copyToExternalTextureId);
                    eit != m_externalTextures.end() && eit->second.texture
                    && eit->second.texture->pixelSize() == rt->texture->pixelSize()
                    && eit->second.texture->format() == rt->texture->format()) {
                    if (QRhiResourceUpdateBatch* copyBatch = rhi->nextResourceUpdateBatch()) {
                        copyBatch->copyTexture(eit->second.texture, rt->texture.get());
                        cb->resourceUpdate(copyBatch);
                        m_frameCopiedExternalIds.push_back(off.copyToExternalTextureId);
                        copiedThisPass = true;
                    }
                }
            }
            if (!copiedThisPass) {
                allOffscreenCopiesOk = false;
            }
        }
    }

    // Stage 4: Execute output passes with PreserveColorContents + damage scissors.
    for (auto& po : preparedOutputs) {
        const OutputFramePlan& out = *po.plan;
        QRhiTextureRenderTarget* const finalRt = po.target.renderTarget();
        QRhiRenderPassDescriptor* const finalRpDesc = po.target.renderPassDesc();
        QRhiGraphicsPipeline* const hdrPipe = po.effectiveHdr ? po.hdrPipe : nullptr;
        QRhiShaderResourceBindings* const hdrSrb = po.effectiveHdr ? po.hdrSrb : nullptr;
        const bool useHdrEncodePass = (hdrPipe != nullptr && hdrSrb != nullptr);
        QRhiGraphicsPipeline* const gPipe = (!useHdrEncodePass && po.gammaSceneRt && po.gammaLut && po.gammaLut->srb)
            ? pipelineFor(finalRpDesc, PipelineKind::GammaLut, /*blendEnabled=*/false)
            : nullptr;
        const bool useGammaPass = (gPipe != nullptr);
        const bool useZoomPass = (!useHdrEncodePass && !useGammaPass && po.zoomSceneRt && po.zoomPipe && po.zoomSrb);
        const bool useDepthBlitPass = (!useHdrEncodePass && !useGammaPass && !useZoomPass && po.depthSceneRt
                                       && po.depthBlitPipe && po.depthBlitSrb);
        const bool useIntermediateScene = useHdrEncodePass || useGammaPass || useZoomPass || useDepthBlitPass;
        PooledRenderTarget* const intermediateRt = useHdrEncodePass
            ? po.hdrSceneRt
            : (useGammaPass ? po.gammaSceneRt : (useZoomPass ? po.zoomSceneRt : po.depthSceneRt));
        QRhiTextureRenderTarget* const directRt =
            (po.useHeadlessDepthTarget && po.target.headlessSlot && po.target.headlessSlot->depthRenderTarget)
            ? po.target.headlessSlot->depthRenderTarget.get()
            : finalRt;
        QRhiRenderPassDescriptor* const directRpDesc =
            (po.useHeadlessDepthTarget && po.target.headlessSlot && po.target.headlessSlot->depthRenderPassDesc)
            ? po.target.headlessSlot->depthRenderPassDesc.get()
            : finalRpDesc;
        QRhiTextureRenderTarget* const sceneRt = useIntermediateScene ? intermediateRt->renderTarget.get() : directRt;
        QRhiRenderPassDescriptor* const sceneRpDesc =
            useIntermediateScene ? intermediateRt->renderPassDesc.get() : directRpDesc;
        QRhiTextureRenderTarget* sceneResumeRt = sceneRt;
        QRhiRenderPassDescriptor* sceneResumeRpDesc = sceneRpDesc;
        if (useIntermediateScene) {
            if (intermediateRt->depthResumeRenderTarget && intermediateRt->depthResumeRenderPassDesc) {
                sceneResumeRt = intermediateRt->depthResumeRenderTarget.get();
                sceneResumeRpDesc = intermediateRt->depthResumeRenderPassDesc.get();
            }
        } else if (po.useHeadlessDepthTarget && po.target.headlessSlot
                   && po.target.headlessSlot->depthResumeRenderTarget
                   && po.target.headlessSlot->depthResumeRenderPassDesc) {
            sceneResumeRt = po.target.headlessSlot->depthResumeRenderTarget.get();
            sceneResumeRpDesc = po.target.headlessSlot->depthResumeRenderPassDesc.get();
        } else if (po.target.captureTarget && po.target.captureTarget->depthResumeRenderTarget
                   && po.target.captureTarget->depthResumeRenderPassDesc) {
            sceneResumeRt = po.target.captureTarget->depthResumeRenderTarget.get();
            sceneResumeRpDesc = po.target.captureTarget->depthResumeRenderPassDesc.get();
        }
        QRhiTexture* const sceneTex = useIntermediateScene ? intermediateRt->texture.get() : po.target.texture();
        QColor passClear(0, 0, 0, 0);
        if (useHdrEncodePass) {
            passClear = backgroundIn(out.backgroundColor, po.colors);
        } else if (useGammaPass || useZoomPass || useDepthBlitPass) {
            passClear = backgroundIn(out.backgroundColor, po.colors);
        }

        // Save blurPaddingPx before rendering expanded live-blur backdrop (skipped when full output is damaged
        // or when gamma/HDR pass redirects to an intermediate sceneRt and scissors finalRt to fbDamageClipsPx).
        PooledRenderTarget* paddingSaveRt = nullptr;
        if (out.hasLiveBlur && !useIntermediateScene && !out.blurPaddingPx.isEmpty() && sceneTex) {
            paddingSaveRt =
                m_rtPool.acquire(rhi, QSize(out.pixelWidth, out.pixelHeight), sceneTex->format(), m_frameSerial);
            if (paddingSaveRt && paddingSaveRt->texture) {
                QRhiResourceUpdateBatch* saveBatch = rhi->nextResourceUpdateBatch();
                saveBatch->copyTexture(paddingSaveRt->texture.get(), sceneTex);
                cb->resourceUpdate(saveBatch);
            }
        }

        if (!out.customShaderDraws.empty()) {
            auto [lookupCtx, texLookup] =
                makeCustomLookup(PackReader{po.colors.ofPackPictures(), out.output, out.output});
            texLookup.userData = &lookupCtx;
            (void)m_customShaders.prepareFrameDraws(out, cb, sceneRt, sceneRpDesc, packOutputColor(po.colors),
                                                    texLookup, m_frameSerial);
        }

        encodeCrossfades(cb, po.crossfades, QSize(out.pixelWidth, out.pixelHeight));

        QRhiTextureRenderTarget* activeSceneRt = sceneRt;
        QRhiRenderPassDescriptor* activeSceneRpDesc = sceneRpDesc;
        {
            PHOSPHOR_GPU_ZONE(m_gpuTrace, cb, "Gpu::MainPass");
            cb->beginPass(activeSceneRt, passClear, {1.0f, 0});

            if (po.hasClear) {
                PreparedDraw clearDraw;
                clearDraw.item = &po.clearItem;
                clearDraw.uboSlot = po.clearUboSlot;
                clearDraw.blendEnabled = false;
                for (std::size_t r = 0; r < out.clearDamagePx.size(); ++r) {
                    if (!useIntermediateScene || out.hasLiveBlur) {
                        emitDraw(cb, activeSceneRpDesc, out.pixelWidth, out.pixelHeight, clearDraw, nullptr,
                                 out.clearDamagePx[r]);
                    }
                    ++m_stats.backgroundClearsSubmitted;
                }
            } else {
                ++m_stats.backgroundClearsCulled;
            }

            // out.renderDamagePx is pairwise disjoint (FixedRectList invariant), so
            // iterating every rect clips accurately without double-blending overlaps.
            BlurTarget blurTarget;
            blurTarget.size = QSize(out.pixelWidth, out.pixelHeight);
            blurTarget.texture = sceneTex;
            blurTarget.colors = &po.colors;
            blurTarget.output = out.output;
            blurTarget.clips = &out.renderDamagePx;
            blurTarget.blurClipRects = out.blurClipRectsPx;
            blurTarget.rt = activeSceneRt;
            blurTarget.rpDesc = activeSceneRpDesc;
            blurTarget.resumeRt = sceneResumeRt;
            blurTarget.resumeRpDesc = sceneResumeRpDesc;
            for (const auto& pd : po.draws) {
                if (!pd.isCustomShader && pd.item->op == DrawOpKind::BlurBackdrop) {
                    encodeBlur(pd, blurTarget);
                    activeSceneRt = blurTarget.rt;
                    activeSceneRpDesc = blurTarget.rpDesc;
                    continue;
                }
                blurTarget.isShared = false;
                if (pd.isCustomShader) {
                    for (std::size_t r = 0; r < out.renderDamagePx.size(); ++r) {
                        if (m_customShaders.emitCustomDraw(pd.planDrawIndex, cb, activeSceneRt, activeSceneRpDesc,
                                                           out.pixelWidth, out.pixelHeight,
                                                           croppedTo(*pd.item, out.renderDamagePx[r]))) {
                            ++m_stats.drawsSubmitted;
                        }
                    }
                    continue;
                }
                QRhiShaderResourceBindings* overrideSrb =
                    pd.offscreenSrc ? srbForTexture(pd.offscreenSrc->texture.get()) : nullptr;
                if (pd.item->op == DrawOpKind::WobblySurface && !pd.useYuvShader && !pd.useColorShader) {
                    overrideSrb = makeWobblySrb(pd);
                    if (!overrideSrb) {
                        continue;
                    }
                }
                const RectI innerCutout = (pd.item->op == DrawOpKind::SolidRect && !pd.item->cutoutPixels.isEmpty())
                    ? inscribedCutoutInterior(pd.item->cutoutPixels, pd.item->cutoutCornerRadiiPx)
                    : RectI{};
                const bool isQuad3DDraw = (pd.item->op == DrawOpKind::Quad3D && !pd.useYuvShader && !pd.useColorShader);
                for (std::size_t r = 0; r < out.renderDamagePx.size(); ++r) {
                    const RectI& dmg = out.renderDamagePx[r];
                    // Quad3D dstPixels holds the untransformed quad. Scissor against full damage so tilted corners
                    // render.
                    const RectI clippedDmg = isQuad3DDraw ? dmg : dmg.intersected(pd.item->dstPixels);
                    if (clippedDmg.isEmpty()) {
                        continue;
                    }
                    if (!innerCutout.isEmpty() && clippedDmg.intersects(innerCutout)) {
                        OutputDamageRing::DamageList exteriorClips;
                        exteriorClips.add(clippedDmg);
                        exteriorClips.subtract(innerCutout);
                        for (std::size_t c = 0; c < exteriorClips.size(); ++c) {
                            emitDraw(cb, activeSceneRpDesc, out.pixelWidth, out.pixelHeight, pd, overrideSrb,
                                     exteriorClips[c]);
                        }
                    } else {
                        emitDraw(cb, activeSceneRpDesc, out.pixelWidth, out.pixelHeight, pd, overrideSrb, clippedDmg);
                    }
                }
            }

            for (const auto& pd : po.debugOverlays) {
                for (std::size_t r = 0; r < out.renderDamagePx.size(); ++r) {
                    const RectI& dmg = out.renderDamagePx[r];
                    if (dmg.intersects(pd.item->dstPixels)) {
                        emitDraw(cb, activeSceneRpDesc, out.pixelWidth, out.pixelHeight, pd, nullptr, dmg);
                    }
                }
            }

            cb->endPass();
            endBlurs(blurTarget);
        }

        // Restore saved blurPaddingPx rects so pixels outside fbDamageClipsPx remain untouched.
        if (paddingSaveRt && paddingSaveRt->texture && sceneTex && !out.blurPaddingPx.isEmpty()) {
            QRhiResourceUpdateBatch* restoreBatch = rhi->nextResourceUpdateBatch();
            bool anyRestore = false;
            for (std::size_t r = 0; r < out.blurPaddingPx.size(); ++r) {
                const RectI clamped = clampToTarget(out.blurPaddingPx[r], out.pixelWidth, out.pixelHeight);
                if (clamped.isEmpty()) {
                    continue;
                }
                QRhiTextureCopyDescription copyDesc;
                copyDesc.setSourceTopLeft(QPoint(clamped.x, clamped.y));
                copyDesc.setDestinationTopLeft(QPoint(clamped.x, clamped.y));
                copyDesc.setPixelSize(QSize(clamped.width, clamped.height));
                restoreBatch->copyTexture(sceneTex, paddingSaveRt->texture.get(), copyDesc);
                anyRestore = true;
            }
            if (anyRestore) {
                cb->resourceUpdate(restoreBatch);
            }
        }

        if (useHdrEncodePass) {
            PHOSPHOR_GPU_ZONE(m_gpuTrace, cb, "Gpu::HdrEncodePass");
            cb->beginPass(finalRt, QColor(0, 0, 0, 0), {1.0f, 0});
            cb->setGraphicsPipeline(hdrPipe);
            cb->setViewport(
                QRhiViewport(0.0f, 0.0f, static_cast<float>(out.pixelWidth), static_cast<float>(out.pixelHeight)));
            const QRhiCommandBuffer::DynamicOffset dynOffset(0,
                                                             static_cast<quint32>(po.hdrEncodeUboSlot * m_uboStride));
            cb->setShaderResources(hdrSrb, 1, &dynOffset);
            const QRhiCommandBuffer::VertexInput vbufBinding(m_quadVbo.get(), 0);
            cb->setVertexInput(0, 1, &vbufBinding);
            if (out.hasAccessibilityPostPass()) {
                cb->setScissor(toRhiScissor(RectI{0, 0, out.pixelWidth, out.pixelHeight}, out.pixelHeight));
                cb->draw(4);
                ++m_stats.drawsSubmitted;
            } else {
                const auto& hdrClips = !out.fbDamageClipsPx.isEmpty() ? out.fbDamageClipsPx : out.renderDamagePx;
                for (std::size_t r = 0; r < hdrClips.size(); ++r) {
                    const RectI clipped = clampToTarget(hdrClips[r], out.pixelWidth, out.pixelHeight);
                    if (clipped.isEmpty()) {
                        continue;
                    }
                    cb->setScissor(toRhiScissor(clipped, out.pixelHeight));
                    cb->draw(4);
                    ++m_stats.drawsSubmitted;
                }
            }
            cb->endPass();
            ++m_stats.hdrFramesRendered;
        } else if (useGammaPass) {
            // finalRt preserves undamaged swapchain pixels (PreserveColorContents), so
            // scissor the 1:1 gamma LUT blit to fbDamageClipsPx (or full output when zoomed/filtered).
            PHOSPHOR_GPU_ZONE(m_gpuTrace, cb, "Gpu::GammaPass");
            cb->beginPass(finalRt, QColor(0, 0, 0, 0), {1.0f, 0});
            cb->setGraphicsPipeline(gPipe);
            cb->setViewport(
                QRhiViewport(0.0f, 0.0f, static_cast<float>(out.pixelWidth), static_cast<float>(out.pixelHeight)));
            const QRhiCommandBuffer::DynamicOffset dynOffset(0, static_cast<quint32>(po.gammaUboSlot * m_uboStride));
            cb->setShaderResources(po.gammaLut->srb.get(), 1, &dynOffset);
            const QRhiCommandBuffer::VertexInput vbufBinding(m_quadVbo.get(), 0);
            cb->setVertexInput(0, 1, &vbufBinding);
            if (out.hasAccessibilityPostPass()) {
                cb->setScissor(toRhiScissor(RectI{0, 0, out.pixelWidth, out.pixelHeight}, out.pixelHeight));
                cb->draw(4);
                ++m_stats.drawsSubmitted;
            } else {
                const auto& gammaClips = !out.fbDamageClipsPx.isEmpty() ? out.fbDamageClipsPx : out.renderDamagePx;
                for (std::size_t r = 0; r < gammaClips.size(); ++r) {
                    const RectI clipped = clampToTarget(gammaClips[r], out.pixelWidth, out.pixelHeight);
                    if (clipped.isEmpty()) {
                        continue;
                    }
                    cb->setScissor(toRhiScissor(clipped, out.pixelHeight));
                    cb->draw(4);
                    ++m_stats.drawsSubmitted;
                }
            }
            cb->endPass();
        } else if (useZoomPass) {
            PHOSPHOR_GPU_ZONE(m_gpuTrace, cb, "Gpu::ZoomPass");
            cb->beginPass(finalRt, QColor(0, 0, 0, 0), {1.0f, 0});
            cb->setGraphicsPipeline(po.zoomPipe);
            cb->setViewport(
                QRhiViewport(0.0f, 0.0f, static_cast<float>(out.pixelWidth), static_cast<float>(out.pixelHeight)));
            const QRhiCommandBuffer::DynamicOffset dynOffset(0, static_cast<quint32>(po.zoomUboSlot * m_uboStride));
            cb->setShaderResources(po.zoomSrb, 1, &dynOffset);
            const QRhiCommandBuffer::VertexInput vbufBinding(m_quadVbo.get(), 0);
            cb->setVertexInput(0, 1, &vbufBinding);
            cb->setScissor(toRhiScissor(RectI{0, 0, out.pixelWidth, out.pixelHeight}, out.pixelHeight));
            cb->draw(4);
            ++m_stats.drawsSubmitted;
            cb->endPass();
        } else if (useDepthBlitPass) {
            PHOSPHOR_GPU_ZONE(m_gpuTrace, cb, "Gpu::DepthBlitPass");
            cb->beginPass(finalRt, QColor(0, 0, 0, 0), {1.0f, 0});
            cb->setGraphicsPipeline(po.depthBlitPipe);
            cb->setViewport(
                QRhiViewport(0.0f, 0.0f, static_cast<float>(out.pixelWidth), static_cast<float>(out.pixelHeight)));
            const QRhiCommandBuffer::DynamicOffset dynOffset(0,
                                                             static_cast<quint32>(po.depthBlitUboSlot * m_uboStride));
            cb->setShaderResources(po.depthBlitSrb, 1, &dynOffset);
            const QRhiCommandBuffer::VertexInput vbufBinding(m_quadVbo.get(), 0);
            cb->setVertexInput(0, 1, &vbufBinding);
            const auto& depthClips = !out.fbDamageClipsPx.isEmpty() ? out.fbDamageClipsPx : out.renderDamagePx;
            for (std::size_t r = 0; r < depthClips.size(); ++r) {
                const RectI clipped = clampToTarget(depthClips[r], out.pixelWidth, out.pixelHeight);
                if (clipped.isEmpty()) {
                    continue;
                }
                cb->setScissor(toRhiScissor(clipped, out.pixelHeight));
                cb->draw(4);
                ++m_stats.drawsSubmitted;
            }
            cb->endPass();
        }
        if (po.target.captureReadback && po.target.texture()) {
            QRhiResourceUpdateBatch* rbBatch = rhi->nextResourceUpdateBatch();
            rbBatch->readBackTexture(QRhiReadbackDescription(po.target.texture()), po.target.captureReadback);
            cb->resourceUpdate(rbBatch);
        }
        // An offscreen capture of a recorded output (screencopy, the portal, test.capture) renders its own frame,
        // which the output does not present. It must not replace the staged frame.
        if (stagesFrames(po.plan->output) && po.target.texture() && !po.target.isCaptureTarget()) {
            const bool swizzle10Rb =
                po.target.dmabufSwapchain && isSwizzled10BitDrmFormat(po.target.dmabufSwapchain->drmFormat());
            if (const auto rit = m_recordings.find(po.plan->output); rit != m_recordings.end()) {
                rit->second.staged = stageFrame(cb, po.target.texture(), swizzle10Rb, rit->second.staging);
                rit->second.stageFailed = rit->second.stageFailed || !rit->second.staged;
            }
            if (m_frameCapture && m_frameCapture->output == po.plan->output) {
                m_frameCapture->staged = stageFrame(cb, po.target.texture(), swizzle10Rb, m_frameCapture->staging);
            }
        }
    }

    m_gpuTrace.collect(cb);

    const QRhi::FrameOpResult endRes = rhi->endOffscreenFrame();

    bool anyCaptureReadback = false;
    for (const auto& po : preparedOutputs) {
        if (po.target.captureReadback) {
            anyCaptureReadback = true;
            break;
        }
    }
    if (anyCaptureReadback && endRes == QRhi::FrameOpSuccess) {
        rhi->finish();
        m_device->markGpuCompletedUpTo(m_frameSerial);
    } else if (endRes == QRhi::FrameOpSuccess) {
        if (!m_device->submitFrameDoneFence(m_frameSerial)) {
            if (m_device->consumeDeviceLost()) {
                m_pendingDeviceLost = true;
                ++m_stats.deviceLostCount;
            } else {
                rhi->finish();
                m_device->markGpuCompletedUpTo(m_frameSerial);
            }
        }
    }

    for (auto& srb : m_transientOffscreenSrbs) {
        m_device->deferredDestroy().enqueue(std::move(srb), m_frameSerial);
    }
    m_transientOffscreenSrbs.clear();

    std::uint32_t presented = 0;
    if (endRes == QRhi::FrameOpSuccess) {
        if (presentedPassIndices) {
            presentedPassIndices->reserve(preparedOutputs.size());
        }
        for (auto& po : preparedOutputs) {
            if (po.target.isCaptureTarget()) {
                ++presented;
                continue;
            }
            if (po.target.dmabufSwapchain && po.target.dmabufSlot) {
                po.target.dmabufSwapchain->markPresented(po.target.dmabufSlot->index);
            } else if (po.target.headlessSwapchain && po.target.headlessSlot) {
                po.target.headlessSwapchain->markPresented(po.target.headlessSlot->index);
            }
            m_lastPresentedWasDirectScanout.erase(po.plan->output);
            const std::uint64_t outputPresentNs = compositor.framePresentTimeNs(po.plan->output, presentTimeNs);
            compositor.commitOutputFrame(po.plan->output, po.target.bufferKey(), outputPresentNs);
            if (const auto rit = m_recordings.find(po.plan->output); rit != m_recordings.end() && rit->second.staged) {
                rit->second.staged = false;
                rit->second.pending = true;
                rit->second.pendingPresentNs = outputPresentNs;
            }
            if (presentedPassIndices) {
                presentedPassIndices->push_back(po.passIndex);
            }
            ++m_stats.outputsPresented;
            ++presented;
        }
        ++m_stats.framesRendered;
        for (const std::uint64_t copiedExtId : m_frameCopiedExternalIds) {
            m_externalTextureCopySerial[copiedExtId] = m_frameSerial;
        }
        if (outSubmitted) {
            *outSubmitted = allOffscreenCopiesOk;
        }
    } else {
        if (endRes == QRhi::FrameOpDeviceLost) {
            m_pendingDeviceLost = true;
            ++m_stats.deviceLostCount;
        }
        if (m_frameCapture) {
            m_frameCapture->staged = false;
        }
        for (auto& po : preparedOutputs) {
            if (!po.target.isCaptureTarget()) {
                if (OutputDamageRing* ring = compositor.outputDamageRing(po.plan->output)) {
                    ring->invalidateBuffer(po.target.bufferKey());
                }
            }
        }
    }

    // Stage 5: Flush any pending client dma-buf release barriers after QRhi's
    // render pass submit so clients receive their render-done fence and wl_buffer.release.
    m_dmabufPool.flushPendingReleases(compositor);

    const std::uint64_t completedSerial = m_device->pollCompletedFrameSerial();
    m_device->deferredDestroy().collectCompleted(completedSerial);
    m_dmabufPool.collectCompleted(completedSerial);
    m_rtPool.endFrame(m_frameSerial, 60, &m_device->deferredDestroy(), retirePoolTex, &m_customShaders);
    return presented;
}

std::uint32_t Renderer::renderFrame(Compositor& compositor, std::uint32_t timestampMs, bool forceRenderAll)
{
    PHOSPHOR_ZONE_SCOPED_N("Renderer::renderFrame");
    if (!m_initialized || !m_device || !m_device->rhi()) {
        for (const OutputId outId : compositor.outputs().ids()) {
            compositor.onOutputFrameFailed(outId);
        }
        return 0;
    }

    // Poll GPU render-done fences non-blockingly and retire completed resources.
    const std::uint64_t preCompletedSerial = m_device->pollCompletedFrameSerial();
    if (m_device->consumeDeviceLost()) {
        m_pendingDeviceLost = false;
        ++m_stats.deviceLostCount;
        (void)recoverFromDeviceLoss(compositor);
        return 0;
    }
    m_device->deferredDestroy().collectCompleted(preCompletedSerial);
    m_dmabufPool.collectCompleted(preCompletedSerial);

    // The frames that the last call presented on recorded outputs are still their swapchains' last buffers.
    readBackPendingRecordings(compositor);

    m_rtPool.setNowMs(timestampMs);

    // 1. Apply ready Wayland commits.
    compositor.applyCommits();

    // 1b. Sync in-process QQuickRenderControl overlays and step active Phase 12 effects
    // before visibility/damage planning. The overlays show parts of the overview, so its zoom and its scroll come
    // first.
    compositor.advanceOverview(compositor.currentMonotonicNs());
    if (m_preFrameCb) {
        m_preFrameCb(m_preFrameUserData, timestampMs);
    }
    const std::uint64_t presentNs = compositor.currentMonotonicNs();
    (void)compositor.advanceEffects(presentNs);
    if (m_surfacePreFrameCb) {
        m_surfacePreFrameCb(m_surfacePreFrameUserData, timestampMs);
    }
    if (m_pointerPreFrameCb) {
        m_pointerPreFrameCb(m_pointerPreFrameUserData, timestampMs);
    }

    // 2. Visibility + per-surface primary output + damage propagation + VRR sync.
    compositor.runVisibilityAndDamage();
    compositor.syncBackendHardwareCursor();
    compositor.syncOutputsAdaptiveSync();

    if (forceRenderAll) {
        compositor.damageAllOutputs();
    }

    // 3. Build per-output plans using each output's next swapchain buffer key,
    // attempting zero-copy primary-plane direct scanout first where eligible.
    FramePlan plan(compositor.frameArena().resource());
    m_acquiredTargetsScratch.clear();
    QRhi* rhi = m_device->rhi();
    IBackend* const backend = compositor.backend();
    const bool backendWantsDmabuf = backend && backend->supportsDmabufPresent() && m_device->canExportDmabuf();
    std::uint32_t directScanoutOutputs = 0;
    auto directScanoutFlipped = compositor.frameArena().makeVector<OutputId>(compositor.outputs().size());
    // The outputs that need a frame and get none in this call.
    auto failedOutputs = compositor.frameArena().makeVector<OutputId>(compositor.outputs().size());

    struct BackendOutputCtx
    {
        IBackend* backend = nullptr;
        OutputId outputId;
    };
    struct SecondaryBlitterCtx
    {
        SecondaryGpuBlitter* blitter = nullptr;
        OutputId outputId;
    };
    const auto retireFn = [](void* userData, std::uint64_t bufferKey) {
        auto* ctx = static_cast<BackendOutputCtx*>(userData);
        if (ctx && ctx->backend) {
            ctx->backend->retireDmabufBuffer(ctx->outputId, bufferKey);
        }
    };
    const auto isBusyFn = [](void* userData, std::uint64_t bufferKey) noexcept -> bool {
        auto* ctx = static_cast<BackendOutputCtx*>(userData);
        return ctx && ctx->backend && ctx->backend->isDmabufBufferBusy(ctx->outputId, bufferKey);
    };
    const auto waitReleaseFn = [](void* userData, std::uint64_t bufferKey) {
        auto* ctx = static_cast<BackendOutputCtx*>(userData);
        if (ctx && ctx->backend) {
            ctx->backend->waitForDmabufRelease(ctx->outputId, bufferKey);
        }
    };
    const auto retirePrimaryFn = [](void* userData, std::uint64_t bufferKey) {
        auto* ctx = static_cast<SecondaryBlitterCtx*>(userData);
        if (ctx && ctx->blitter) {
            ctx->blitter->retirePrimaryBuffer(ctx->outputId, bufferKey);
        }
    };
    const auto isPrimaryBusyFn = [](void* userData, std::uint64_t bufferKey) noexcept -> bool {
        auto* ctx = static_cast<SecondaryBlitterCtx*>(userData);
        return ctx && ctx->blitter && ctx->blitter->isPrimarySlotBusy(ctx->outputId, bufferKey);
    };

    // Check once before per-output composition slot acquisition so a busy GPU
    // defers cleanly without acquiring swapchain slots, staging overlays, or
    // submitting foreign-acquire barriers. Direct scanout still runs because it
    // does not enter QRhi::beginOffscreenFrame().
    const bool gpuBusy = !forceRenderAll && !m_device->canStartNextFrame();
    bool deferredAnyOutputForGpuBusy = false;

    const auto isDue = [&](OutputId outId, const OutputHot& oh) {
        if (!oh.enabled || oh.pixelWidth <= 0 || oh.pixelHeight <= 0) {
            return false;
        }
        if (backend && !backend->canPresentOutput(outId)) {
            if (!forceRenderAll || backend->deliversAsyncPresentation()) {
                return false;
            }
        }
        // Inside a tick of the frame clock, render the outputs that the tick is for. Each output keeps
        // its own rate and phase, and a virtual vblank shows one frame.
        return forceRenderAll || compositor.isOutputDueThisTick(outId);
    };
    const auto prepareOutput = [&](OutputId outId, const OutputHot& oh) {
        if (!isDue(outId, oh)) {
            return;
        }

        const OutputDamageRing* ring = compositor.outputDamageRing(outId);
        const bool forceRerender =
            forceRenderAll || hasDebugMode(compositor.debugRenderMode(), DebugRenderMode::DamageRerender);
        const bool isSecondaryOutput = backend && backend->isSecondaryGpuOutput(outId);
        const dev_t secondaryDev = isSecondaryOutput ? backend->outputDrmDeviceId(outId) : 0;

        // Evaluate direct scanout candidacy (updates debounced dmabuf_feedback and
        // preferred_buffer_transform) and attempt zero-copy primary-plane flip first
        // only on primary-GPU backends that support direct scanout.
        if (backend && !isSecondaryOutput && backend->supportsDirectScanout(outId)) {
            const DirectScanoutPlan scanoutPlan = compositor.evaluateOutputDirectScanout(outId);
            const bool hasDirectDamage = !ring || ring->hasCurrentDamage() || forceRerender;
            // A copy of a frame reads the swapchain buffer, so an output that stages frames composites them.
            if (hasDirectDamage && scanoutPlan.status == DirectScanoutStatus::Candidate && scanoutPlan.isDmabuf
                && scanoutPlan.transformMatchesOutput && !stagesFrames(outId)) {
                int scanoutSyncFd = -1;
                if (m_dmabufPool.releaseForDirectScanout(scanoutPlan.buffer, scanoutSyncFd)) {
                    if (compositor.trySubmitDirectScanout(outId, scanoutPlan, presentNs, scanoutSyncFd)) {
                        if (auto scIt = m_swapchains.find(outId); scIt != m_swapchains.end() && scIt->second) {
                            scIt->second->releaseAllDepth(&m_device->deferredDestroy(), m_frameSerial);
                        }
                        m_lastPresentedWasDirectScanout.insert(outId);
                        m_lastPresentedUsedOverlay.erase(outId);
                        m_lastPresentedHadPointerTrail.erase(outId);
                        m_lastOverlayRectPx.erase(outId);
                        ++m_stats.directScanoutFrames;
                        ++m_stats.outputsPresented;
                        ++directScanoutOutputs;
                        directScanoutFlipped.push_back(outId);
                        return;
                    }
                } else if (scanoutSyncFd >= 0) {
                    ::close(scanoutSyncFd);
                }
            }
        }

        if (gpuBusy) {
            const bool hasPendingDamage = !ring || ring->hasCurrentDamage() || forceRerender;
            if (hasPendingDamage) {
                deferredAnyOutputForGpuBusy = true;
                failedOutputs.push_back(outId);
            }
            return;
        }

        const QSize outSize(oh.pixelWidth, oh.pixelHeight);
        BackendOutputCtx cbCtx{backend, outId};
        SecondaryBlitterCtx secCtx{&m_secondaryGpuBlitter, outId};
        bool useDmabuf = false;
        bool useSecondaryBlit = false;
        if (backendWantsDmabuf) {
            auto failedIt = m_dmabufFailedSizes.find(outId);
            const bool skipDmabufRetry = (failedIt != m_dmabufFailedSizes.end() && failedIt->second == outSize);
            if (!skipDmabufRetry) {
                if (failedIt != m_dmabufFailedSizes.end()) {
                    m_dmabufFailedSizes.erase(failedIt);
                }
                if (isSecondaryOutput) {
                    const bool secValidation = m_device->capabilities().validationEnabled;
                    const bool secPreferSoftware = (m_device->capabilities().deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU);
                    const bool secReady = (secondaryDev != 0)
                        && m_secondaryGpuBlitter.ensureOutput(outId, secondaryDev, outSize,
                                                              backend->preferredDmabufFormats(outId), retireFn, &cbCtx,
                                                              oh.hdrEnabled, secValidation, secPreferSoftware);
                    if (secReady) {
                        const bool wasSecondary = m_secondaryGpuOutputs.contains(outId);
                        auto& dscPtr = m_dmabufSwapchains[outId];
                        if (!dscPtr) {
                            dscPtr = std::make_unique<DmabufSwapchain>();
                        }
                        if (!wasSecondary && dscPtr->isValid()) {
                            // Retire primary-GPU backend FBs before switching this output to linear staging.
                            dscPtr->reset(retireFn, &cbCtx);
                        }
                        const bool resized = !dscPtr->isValid() || dscPtr->pixelSize() != outSize
                            || dscPtr->prefer10Bit() != oh.hdrEnabled || dscPtr->drmModifier() != DRM_FORMAT_MOD_LINEAR
                            || !wasSecondary;
                        bool ready = true;
                        if (resized) {
                            const auto linearFormats = m_secondaryGpuBlitter.preferredPrimaryLinearFormats(outId);
                            ready = dscPtr->ensureSize(*m_device, outSize, linearFormats, retirePrimaryFn, &secCtx,
                                                       oh.hdrEnabled);
                        }
                        if (ready) {
                            m_secondaryGpuOutputs.insert(outId);
                            if (auto scIt = m_swapchains.find(outId); scIt != m_swapchains.end()) {
                                rhi->finish();
                                m_swapchains.erase(scIt);
                            }
                            if (resized) {
                                compositor.invalidateOutputBuffers(outId);
                            }
                            useDmabuf = true;
                            useSecondaryBlit = true;
                        } else {
                            if (dscPtr) {
                                dscPtr->reset(retirePrimaryFn, &secCtx);
                            }
                            m_dmabufSwapchains.erase(outId);
                            m_secondaryGpuOutputs.erase(outId);
                            m_secondaryGpuBlitter.onOutputRemoved(outId, retireFn, &cbCtx);
                            m_dmabufFailedSizes[outId] = outSize;
                        }
                    } else {
                        if (auto dit = m_dmabufSwapchains.find(outId); dit != m_dmabufSwapchains.end()) {
                            if (dit->second) {
                                dit->second->reset(m_secondaryGpuOutputs.contains(outId) ? retirePrimaryFn : retireFn,
                                                   m_secondaryGpuOutputs.contains(outId) ? static_cast<void*>(&secCtx)
                                                                                         : static_cast<void*>(&cbCtx));
                            }
                            m_dmabufSwapchains.erase(dit);
                        }
                        m_secondaryGpuOutputs.erase(outId);
                        m_dmabufFailedSizes[outId] = outSize;
                    }
                } else {
                    if (m_secondaryGpuOutputs.erase(outId) > 0 || m_secondaryGpuBlitter.hasOutput(outId)) {
                        if (auto dit = m_dmabufSwapchains.find(outId); dit != m_dmabufSwapchains.end()) {
                            if (dit->second) {
                                dit->second->reset(retirePrimaryFn, &secCtx);
                            }
                            m_dmabufSwapchains.erase(dit);
                        }
                        m_secondaryGpuBlitter.onOutputRemoved(outId, retireFn, &cbCtx);
                    }
                    auto& dscPtr = m_dmabufSwapchains[outId];
                    if (!dscPtr) {
                        dscPtr = std::make_unique<DmabufSwapchain>();
                    }
                    const bool resized =
                        !dscPtr->isValid() || dscPtr->pixelSize() != outSize || dscPtr->prefer10Bit() != oh.hdrEnabled;
                    bool ready = true;
                    if (resized) {
                        const auto preferred = backend->preferredDmabufFormats(outId);
                        ready = dscPtr->ensureSize(*m_device, outSize, preferred, retireFn, &cbCtx, oh.hdrEnabled);
                    }
                    if (ready) {
                        if (auto scIt = m_swapchains.find(outId); scIt != m_swapchains.end()) {
                            rhi->finish();
                            m_swapchains.erase(scIt);
                        }
                        if (resized) {
                            compositor.invalidateOutputBuffers(outId);
                        }
                        useDmabuf = true;
                    } else {
                        m_dmabufSwapchains.erase(outId);
                        m_dmabufFailedSizes[outId] = outSize;
                    }
                }
            }
        } else {
            m_dmabufFailedSizes.erase(outId);
            if (m_secondaryGpuOutputs.erase(outId) > 0 || m_secondaryGpuBlitter.hasOutput(outId)) {
                if (auto dit = m_dmabufSwapchains.find(outId); dit != m_dmabufSwapchains.end()) {
                    if (dit->second) {
                        dit->second->reset(retirePrimaryFn, &secCtx);
                    }
                    m_dmabufSwapchains.erase(dit);
                }
                m_secondaryGpuBlitter.onOutputRemoved(outId, retireFn, &cbCtx);
            } else if (auto it = m_dmabufSwapchains.find(outId); it != m_dmabufSwapchains.end()) {
                if (backend && it->second) {
                    it->second->reset(retireFn, &cbCtx);
                }
                m_dmabufSwapchains.erase(it);
            }
        }

        const bool useDmabufFinal = useDmabuf;
        if (useDmabufFinal) {
            DmabufSwapchain* const dsc = m_dmabufSwapchains[outId].get();
            const bool hasRingDamage = ring && (ring->hasCurrentDamage() || !dsc->lastPresented());
            if (!forceRerender && !hasRingDamage) {
                ++m_stats.outputsSkippedNoDamage;
                return;
            }
            if (useSecondaryBlit && !m_secondaryGpuBlitter.hasFreeScanoutSlot(outId, isBusyFn, &cbCtx)) {
                failedOutputs.push_back(outId);
                return;
            }
            DmabufSwapchain::Slot* slot =
                useSecondaryBlit ? dsc->acquireNext(isPrimaryBusyFn, &secCtx) : dsc->acquireNext(isBusyFn, &cbCtx);
            if (dsc->consumeDeviceLost()) {
                m_pendingDeviceLost = true;
                ++m_stats.deviceLostCount;
                failedOutputs.push_back(outId);
                return;
            }
            if (!slot) {
                failedOutputs.push_back(outId);
                return;
            }

            const std::size_t offscreenCountBefore = plan.offscreenPasses.size();
            if (isDesktopMoving(compositor, outId)) {
                compositor.clearStagedOverlayPlane(outId);
                m_lastPresentedUsedOverlay.erase(outId);
                if (m_lastOverlayRectPx.erase(outId) > 0) {
                    compositor.invalidateOutputBuffers(outId);
                }
                if (!planMovingDesktop(compositor, outId, plan)) {
                    return;
                }
            } else {
                plan.outputPasses.emplace_back(compositor.frameArena().resource());
                OutputFramePlan& outPlan = plan.outputPasses.back();
                planOutput(compositor, outId, plan, outPlan, slot->bufferKey);
                if (m_surfaceAugmentCb || m_planAugmentCb || m_pointerAugmentCb || !m_passStages.empty()) {
                    if (!outPlan.customShaderDraws.empty() || plan.offscreenPasses.size() > offscreenCountBefore) {
                        outPlan.directScanoutEligible = false;
                        outPlan.directScanout.status = DirectScanoutStatus::Ineligible;
                        outPlan.overlayPlane.eligible = false;
                    }
                }
                if (outPlan.renderDamagePx.isEmpty()) {
                    while (plan.offscreenPasses.size() > offscreenCountBefore) {
                        plan.offscreenPasses.pop_back();
                    }
                    plan.outputPasses.pop_back();
                    return;
                }
                bool overlayStagedForPass = false;
                if (!useSecondaryBlit && outPlan.overlayPlane.eligible && !stagesFrames(outId)
                    && compositor.tryStageOverlayPlane(outId, outPlan.overlayPlane)) {
                    overlayStagedForPass = true;
                    const auto prevIt = m_lastOverlayRectPx.find(outId);
                    if (prevIt != m_lastOverlayRectPx.end() && prevIt->second != outPlan.overlayPlane.dstPixels) {
                        // Overlay moved or resized: invalidate tracked swapchain buffers and rebuild so
                        // pixels behind the previous overlay rectangle are redrawn cleanly.
                        compositor.invalidateOutputBuffers(outId);
                        while (plan.offscreenPasses.size() > offscreenCountBefore) {
                            plan.offscreenPasses.pop_back();
                        }
                        outPlan.draws.clear();
                        outPlan.debugOverlays.clear();
                        outPlan.staticBackdropDraws.clear();
                        outPlan.wobblyMeshes.clear();
                        outPlan.quad3Ds.clear();
                        outPlan.needsDepthBuffer = false;
                        outPlan.customShaderDraws.clear();
                        outPlan.pointerTrailDraws.clear();
                        outPlan.viewLayers.clear();
                        compositor.buildOutputPlan(outId, slot->bufferKey, outPlan);
                        runRegisteredPassStages(compositor, plan, outPlan);
                    }
                    const SurfaceId ovSurf = outPlan.overlayPlane.surface;
                    outPlan.draws.erase(std::remove_if(outPlan.draws.begin(), outPlan.draws.end(),
                                                       [ovSurf](const QuadDrawItem& item) {
                                                           return item.op == DrawOpKind::TexturedSurface
                                                               && item.surface == ovSurf;
                                                       }),
                                        outPlan.draws.end());
                    m_lastOverlayRectPx[outId] = outPlan.overlayPlane.dstPixels;
                    ++m_stats.overlayPlaneFrames;
                } else {
                    compositor.clearStagedOverlayPlane(outId);
                    if (m_lastOverlayRectPx.erase(outId) > 0) {
                        // Exiting overlay promotion: invalidate swapchain buffers and rebuild so the
                        // previously erased overlay rectangle is fully redrawn into the primary swapchain.
                        compositor.invalidateOutputBuffers(outId);
                        while (plan.offscreenPasses.size() > offscreenCountBefore) {
                            plan.offscreenPasses.pop_back();
                        }
                        outPlan.draws.clear();
                        outPlan.debugOverlays.clear();
                        outPlan.staticBackdropDraws.clear();
                        outPlan.wobblyMeshes.clear();
                        outPlan.quad3Ds.clear();
                        outPlan.needsDepthBuffer = false;
                        outPlan.customShaderDraws.clear();
                        outPlan.pointerTrailDraws.clear();
                        outPlan.viewLayers.clear();
                        compositor.buildOutputPlan(outId, slot->bufferKey, outPlan);
                        runRegisteredPassStages(compositor, plan, outPlan);
                        if (!outPlan.customShaderDraws.empty() || plan.offscreenPasses.size() > offscreenCountBefore) {
                            outPlan.directScanoutEligible = false;
                            outPlan.directScanout.status = DirectScanoutStatus::Ineligible;
                            outPlan.overlayPlane.eligible = false;
                        }
                    }
                }
                requestStaticBlurCache(compositor, compositor.frameArena(), outPlan);
                if (overlayStagedForPass) {
                    m_lastPresentedUsedOverlay.insert(outId);
                } else {
                    m_lastPresentedUsedOverlay.erase(outId);
                }
            }

            if (useSecondaryBlit) {
                m_secondaryGpuBlitter.waitPrimarySlot(outId, slot->bufferKey);
            } else {
                backend->waitForDmabufRelease(outId, slot->bufferKey);
            }
            if (!dsc->prepareSlotForRender(*m_device, *slot)) {
                failedOutputs.push_back(outId);
                if (dsc->consumeDeviceLost()) {
                    m_pendingDeviceLost = true;
                    ++m_stats.deviceLostCount;
                }
                compositor.clearStagedOverlayPlane(outId);
                m_lastPresentedUsedOverlay.erase(outId);
                while (plan.offscreenPasses.size() > offscreenCountBefore) {
                    plan.offscreenPasses.pop_back();
                }
                plan.outputPasses.pop_back();
                return;
            }
            AcquiredTarget acq;
            acq.dmabufSwapchain = dsc;
            acq.dmabufSlot = slot;
            acq.isSecondaryGpu = useSecondaryBlit;
            m_acquiredTargetsScratch.push_back(acq);
            return;
        }

        compositor.clearStagedOverlayPlane(outId);
        m_lastPresentedUsedOverlay.erase(outId);
        if (m_lastOverlayRectPx.erase(outId) > 0) {
            compositor.invalidateOutputBuffers(outId);
        }
        auto& scPtr = m_swapchains[outId];
        if (!scPtr) {
            scPtr = std::make_unique<HeadlessSwapchain>();
        }
        const bool resized = !scPtr->isValid() || scPtr->pixelSize() != outSize;
        if (!scPtr->ensureSize(rhi, outSize)) {
            failedOutputs.push_back(outId);
            return;
        }
        if (resized) {
            compositor.invalidateOutputBuffers(outId);
        }

        const bool hasRingDamage = ring && (ring->hasCurrentDamage() || !scPtr->lastPresented());
        if (!forceRerender && !hasRingDamage) {
            ++m_stats.outputsSkippedNoDamage;
            return;
        }

        HeadlessSwapchain::Slot* slot = scPtr->acquireNext();
        if (!slot) {
            failedOutputs.push_back(outId);
            return;
        }

        if (isDesktopMoving(compositor, outId)) {
            if (!planMovingDesktop(compositor, outId, plan)) {
                return;
            }
        } else {
            plan.outputPasses.emplace_back(compositor.frameArena().resource());
            OutputFramePlan& outPlan = plan.outputPasses.back();
            const std::size_t offscreenCountBefore = plan.offscreenPasses.size();
            planOutput(compositor, outId, plan, outPlan, slot->bufferKey);
            if (m_surfaceAugmentCb || m_planAugmentCb || m_pointerAugmentCb || !m_passStages.empty()) {
                if (!outPlan.customShaderDraws.empty() || plan.offscreenPasses.size() > offscreenCountBefore) {
                    outPlan.directScanoutEligible = false;
                    outPlan.directScanout.status = DirectScanoutStatus::Ineligible;
                    outPlan.overlayPlane.eligible = false;
                }
            }
            if (outPlan.renderDamagePx.isEmpty()) {
                while (plan.offscreenPasses.size() > offscreenCountBefore) {
                    plan.offscreenPasses.pop_back();
                }
                plan.outputPasses.pop_back();
                return;
            }
            requestStaticBlurCache(compositor, compositor.frameArena(), outPlan);
        }
        m_acquiredTargetsScratch.push_back(AcquiredTarget{scPtr.get(), slot, nullptr, nullptr});
    };
    // An output that does not show the main surface of a wobbling window follows the outputs that do, so these come
    // first. Without a mesh, the order does not matter. A new mesh has no report. Then each output that the window
    // reaches can be the one to follow.
    const std::span<const WobblyMesh> meshes = compositor.activeWobblyMeshes();
    std::vector<std::uint64_t> reached(meshes.size()); // The outputs that show a part of the window of each mesh
    const auto bitOf = [&](OutputId outId) {
        const std::uint32_t index = compositor.outputs().hot(outId)->bitIndex;
        return index < 64 ? std::uint64_t{1} << index : std::uint64_t{0};
    };
    std::vector<OutputId> waiting;
    std::uint64_t waitingBits = 0;
    compositor.outputs().forEach([&](OutputId outId, const OutputHot& oh, const OutputCold&) {
        if (meshes.empty()) {
            prepareOutput(outId, oh);
            return;
        }
        if (!isDue(outId, oh)) {
            return;
        }
        waiting.push_back(outId);
        waitingBits |= bitOf(outId);
        for (std::size_t m = 0; m < meshes.size(); ++m) {
            const RectI shown = meshes[m].boundingBox().united(meshes[m].shownBounds);
            reached[m] |= shown.intersects(oh.logicalGeometry) ? bitOf(outId) : 0;
        }
    });
    const auto followsNoWaitingOutput = [&](OutputId outId) {
        const std::uint64_t bit = bitOf(outId);
        for (std::size_t m = 0; m < meshes.size(); ++m) {
            const std::uint64_t followed = meshes[m].mainOutputs != 0 ? meshes[m].mainOutputs : reached[m];
            if ((reached[m] & bit) != 0 && (meshes[m].mainOutputs & bit) == 0 && (followed & waitingBits & ~bit) != 0) {
                return false;
            }
        }
        return true;
    };
    std::vector<OutputId> order;
    bool isCircle = false;
    while (!waiting.empty()) {
        auto next = std::ranges::find_if(waiting, followsNoWaitingOutput);
        if (next == waiting.end()) {
            isCircle = true;
            next = waiting.begin();
        }
        waitingBits &= ~bitOf(*next);
        order.push_back(*next);
        waiting.erase(next);
    }
    // Two windows can each follow the output of the other one. No order is right for both, so a trial plan of each
    // output gives the reports first.
    if (isCircle && !gpuBusy) {
        for (const OutputId outId : order) {
            FramePlan trial(compositor.frameArena().resource());
            if (isDesktopMoving(compositor, outId)) {
                (void)planMovingDesktop(compositor, outId, trial);
                continue;
            }
            OutputFramePlan trialOutput(compositor.frameArena().resource());
            // No buffer has this key, so the trial plan repaints all.
            planOutput(compositor, outId, trial, trialOutput, std::numeric_limits<std::uint64_t>::max());
        }
    }
    for (const OutputId outId : order) {
        prepareOutput(outId, *compositor.outputs().hot(outId));
    }

    if (compositor.pointerNeedsCursorSprite() && !gpuBusy) {
        const SoftwareCursorState& cur = compositor.softwareCursor();
        if (cur.surface.isValid()) {
            const SurfaceHot* const csh = compositor.surfaces().hot(cur.surface);
            if (csh && csh->committed.mapped && csh->committed.isShm && csh->committed.shmUploadNeeded
                && !rhi->isRecordingFrame()) {
                QRhiCommandBuffer* cb = nullptr;
                const QRhi::FrameOpResult beginRes = rhi->beginOffscreenFrame(&cb);
                if (beginRes == QRhi::FrameOpSuccess && cb) {
                    (void)uploadSurfaceShm(compositor, cur.surface, cb);
                    if (rhi->endOffscreenFrame() == QRhi::FrameOpDeviceLost) {
                        m_pendingDeviceLost = true;
                        ++m_stats.deviceLostCount;
                    }
                } else if (beginRes == QRhi::FrameOpDeviceLost) {
                    m_pendingDeviceLost = true;
                    ++m_stats.deviceLostCount;
                }
            }
        }
    }

    if (deferredAnyOutputForGpuBusy) {
        ++m_stats.framesDeferredGpuBusy;
    }

    std::uint32_t renderedOutputs = 0;
    m_presentedPassIndicesScratch.clear();
    if (directScanoutOutputs > 0 && plan.outputPasses.empty()) {
        m_rtPool.evictUnusedDepthTargets(
            m_frameSerial, &m_device->deferredDestroy(),
            [](void* ud, QRhiTexture* tex) {
                if (auto* cs = static_cast<CustomShaderRenderer*>(ud)) {
                    cs->invalidateExternalTexture(tex);
                }
            },
            &m_customShaders);
    }
    if (!plan.outputPasses.empty()) {
        renderedOutputs =
            submitFramePlan(compositor, plan, m_acquiredTargetsScratch, presentNs, &m_presentedPassIndicesScratch);
        // Clear any staged overlay plane for passes that failed or were skipped inside submitFramePlan().
        for (std::size_t idx = 0; idx < plan.outputPasses.size(); ++idx) {
            if (std::find(m_presentedPassIndicesScratch.begin(), m_presentedPassIndicesScratch.end(), idx)
                == m_presentedPassIndicesScratch.end()) {
                const OutputId skippedOut = plan.outputPasses[idx].output;
                if (skippedOut.isValid()) {
                    compositor.clearStagedOverlayPlane(skippedOut);
                    m_lastPresentedUsedOverlay.erase(skippedOut);
                    failedOutputs.push_back(skippedOut);
                }
            }
        }
        // Record which scene frame each output rendered last, for the idle trim of the target pool.
        for (const std::size_t passIdx : m_presentedPassIndicesScratch) {
            if (passIdx >= plan.outputPasses.size()) {
                continue;
            }
            const OutputId presented = plan.outputPasses[passIdx].output;
            const auto known = std::find_if(m_lastSceneFrames.begin(), m_lastSceneFrames.end(),
                                            [presented](const RenderTargetPool::OutputSceneFrame& scene) {
                                                return scene.output == presented;
                                            });
            if (known != m_lastSceneFrames.end()) {
                known->frameSerial = m_frameSerial;
            } else {
                m_lastSceneFrames.push_back({presented, m_frameSerial});
            }
        }
        if (renderedOutputs > 0) {
            for (const std::size_t passIdx : m_presentedPassIndicesScratch) {
                if (passIdx >= plan.outputPasses.size()) {
                    continue;
                }
                const OutputFramePlan& outPlan = plan.outputPasses[passIdx];
                if (!outPlan.output.isValid()) {
                    continue;
                }
                const bool hadPointerTrail =
                    std::any_of(outPlan.draws.begin(), outPlan.draws.end(), [](const QuadDrawItem& item) noexcept {
                        return item.op == DrawOpKind::PointerTrailPass;
                    });
                if (hadPointerTrail) {
                    m_lastPresentedHadPointerTrail.insert(outPlan.output);
                } else {
                    m_lastPresentedHadPointerTrail.erase(outPlan.output);
                }
            }
        }
        if (renderedOutputs > 0 && backend) {
            for (const std::size_t passIdx : m_presentedPassIndicesScratch) {
                if (passIdx >= plan.outputPasses.size() || passIdx >= m_acquiredTargetsScratch.size()) {
                    continue;
                }
                const OutputFramePlan& outPlan = plan.outputPasses[passIdx];
                const AcquiredTarget& target = m_acquiredTargetsScratch[passIdx];
                if (!outPlan.output.isValid()) {
                    continue;
                }
                const auto& presentDamage =
                    !outPlan.fbDamageClipsPx.isEmpty() ? outPlan.fbDamageClipsPx : outPlan.renderDamagePx;
                if (target.dmabufSwapchain && target.dmabufSlot) {
                    int syncFd = -1;
                    const bool exported =
                        target.dmabufSwapchain->exportSlotAfterRender(*m_device, *target.dmabufSlot, syncFd);
                    if (!exported && target.dmabufSwapchain->consumeDeviceLost()) {
                        m_pendingDeviceLost = true;
                        ++m_stats.deviceLostCount;
                    }
                    bool presentOk = false;
                    if (exported) {
                        const bool allowAsync = compositor.shouldAllowAsyncFlip(outPlan.output);
                        if (target.isSecondaryGpu) {
                            BackendOutputCtx cbCtx{backend, outPlan.output};
                            DmabufExportInfo secondaryExport{};
                            int secondarySyncFd = -1;
                            const bool blitted = m_secondaryGpuBlitter.blitAndExport(
                                outPlan.output, target.dmabufSlot->exportInfo, syncFd, isBusyFn, &cbCtx, waitReleaseFn,
                                &cbCtx, secondaryExport, secondarySyncFd);
                            syncFd = -1; // blitAndExport took ownership
                            if (blitted) {
                                presentOk = backend->presentDmabufFrame(outPlan.output, secondaryExport,
                                                                        secondarySyncFd, presentDamage, allowAsync);
                                secondarySyncFd = -1; // presentDmabufFrame took ownership
                                if (presentOk) {
                                    ++m_stats.secondaryGpuBlitFrames;
                                }
                            }
                            if (secondarySyncFd >= 0) {
                                ::close(secondarySyncFd);
                            }
                        } else {
                            presentOk = backend->presentDmabufFrame(outPlan.output, target.dmabufSlot->exportInfo,
                                                                    syncFd, presentDamage, allowAsync);
                            syncFd = -1; // presentDmabufFrame took ownership
                        }
                    }
                    if (syncFd >= 0) {
                        ::close(syncFd);
                    }
                    if (!presentOk) {
                        compositor.clearStagedOverlayPlane(outPlan.output);
                        m_lastPresentedUsedOverlay.erase(outPlan.output);
                        compositor.onBackendPageFlipDiscarded(outPlan.output);
                        compositor.invalidateOutputBuffers(outPlan.output);
                    }
                } else if (target.headlessSwapchain
                           && (backend->needsReadbackPresent() || backend->supportsDmabufPresent())) {
                    QImage readback;
                    const bool readOk =
                        target.headlessSwapchain->readbackLastPresented(rhi, readback) && !readback.isNull();
                    const bool presentOk = readOk
                        && backend->presentShmFrame(outPlan.output, readback.constBits(), readback.width(),
                                                    readback.height(),
                                                    static_cast<std::int32_t>(readback.bytesPerLine()), presentDamage);
                    if (!presentOk) {
                        compositor.onBackendPageFlipDiscarded(outPlan.output);
                        compositor.invalidateOutputBuffers(outPlan.output);
                    }
                }
            }
        }
    }

    for (const OutputId failed : failedOutputs) {
        compositor.onOutputFrameFailed(failed);
    }

    // Flush standalone hardware cursor updates for outputs that did not submit a primary flip this tick.
    if (backend && backend->supportsHardwareCursor()) {
        compositor.outputs().forEach([&](OutputId outId, const OutputHot& oh, const OutputCold&) {
            if (!oh.enabled || !oh.powerOn) {
                return;
            }
            bool flippedThisTick = false;
            for (const OutputId dsOut : directScanoutFlipped) {
                if (dsOut == outId) {
                    flippedThisTick = true;
                    break;
                }
            }
            for (const std::size_t passIdx : m_presentedPassIndicesScratch) {
                if (passIdx < plan.outputPasses.size() && plan.outputPasses[passIdx].output == outId) {
                    flippedThisTick = true;
                    break;
                }
            }
            if (!flippedThisTick) {
                backend->flushHardwareCursor(outId);
            }
        });
    }

    // Even when no output rendered this tick (e.g. occluded/DPMS/no damage/direct scanout),
    // flush pending client dma-buf release barriers and poll deferred cleanup (workspace#32).
    if (renderedOutputs == 0) {
        if (m_dmabufPool.hasPendingReleases()) {
            m_dmabufPool.flushPendingReleases(compositor);
        }
        // endFrame() trims the pool by rendered frames, and this tick rendered none. Trim by time here,
        // or the targets of the last effect stay on the GPU for as long as the scene is still.
        (void)m_rtPool.expireIdle(
            timestampMs, kPoolIdleExpireMs, m_frameSerial, m_lastSceneFrames, &m_device->deferredDestroy(),
            [](void* ud, QRhiTexture* tex) {
                if (auto* cs = static_cast<CustomShaderRenderer*>(ud)) {
                    cs->invalidateExternalTexture(tex);
                }
            },
            &m_customShaders);
        const std::uint64_t idleCompletedSerial = m_device->pollCompletedFrameSerial();
        if (m_device->consumeDeviceLost()) {
            m_pendingDeviceLost = true;
            ++m_stats.deviceLostCount;
        }
        m_device->deferredDestroy().collectCompleted(idleCompletedSerial);
        m_dmabufPool.collectCompleted(idleCompletedSerial);
    }

    if (m_pendingDeviceLost) {
        m_pendingDeviceLost = false;
        (void)recoverFromDeviceLoss(compositor);
    }

    // 3b. Fulfill pending ext_image_copy_capture_v1 frames before flushing clients.
    if (compositor.hasPendingImageCaptures()) {
        compositor.fulfillPendingImageCaptures(presentNs);
    }

    // 4. Send frame callbacks for visible surfaces, flush Wayland clients, reset FrameArena.
    compositor.finishFrame(timestampMs);
    PHOSPHOR_FRAME_MARK;
    return renderedOutputs + directScanoutOutputs;
}

bool Renderer::recoverFromDeviceLoss(Compositor& compositor)
{
    GpuDevice* const dev = m_device;
    if (!dev) {
        return false;
    }
    const PreFrameCallback savedPreFrameCb = m_preFrameCb;
    void* const savedPreFrameUd = m_preFrameUserData;
    const BeforeDeviceResetCallback savedBeforeCb = m_beforeDeviceResetCb;
    const AfterDeviceResetCallback savedAfterCb = m_afterDeviceResetCb;
    void* const savedResetUd = m_deviceResetUserData;
    const PlanAugmentCallback savedPlanAugmentCb = m_planAugmentCb;
    void* const savedPlanAugmentUd = m_planAugmentUserData;
    const FramePlanAugmentCallback savedSurfaceAugmentCb = m_surfaceAugmentCb;
    void* const savedSurfaceAugmentUd = m_surfaceAugmentUserData;
    const SurfaceCompositeCaptureCallback savedSurfaceCaptureCb = m_surfaceCaptureCb;
    void* const savedSurfaceCaptureUd = m_surfaceCaptureUserData;
    const PreFrameCallback savedSurfacePreFrameCb = m_surfacePreFrameCb;
    void* const savedSurfacePreFrameUd = m_surfacePreFrameUserData;
    const BeforeDeviceResetCallback savedSurfaceBeforeCb = m_surfaceBeforeDeviceResetCb;
    const AfterDeviceResetCallback savedSurfaceAfterCb = m_surfaceAfterDeviceResetCb;
    void* const savedSurfaceResetUd = m_surfaceDeviceResetUserData;
    const PreFrameCallback savedPointerPreFrameCb = m_pointerPreFrameCb;
    void* const savedPointerPreFrameUd = m_pointerPreFrameUserData;
    const PlanAugmentCallback savedPointerAugmentCb = m_pointerAugmentCb;
    void* const savedPointerAugmentUd = m_pointerAugmentUserData;
    const BeforeDeviceResetCallback savedPointerBeforeCb = m_pointerBeforeDeviceResetCb;
    const AfterDeviceResetCallback savedPointerAfterCb = m_pointerAfterDeviceResetCb;
    void* const savedPointerResetUd = m_pointerDeviceResetUserData;
    const std::vector<RegisteredPassStage> savedPassStages = m_passStages;
    const std::uint64_t savedNextPassStageId = m_nextPassStageId;
    const std::uint64_t savedNextExtId = m_nextExternalTextureId;

    qCWarning(lcPhosphorRenderer) << "Starting GPU device-loss recovery";

    // The staging textures go away with the device. A recording cannot continue across the reset.
    while (!m_recordings.empty()) {
        endRecording(m_recordings.begin()->first, compositor.currentMonotonicNs(), deviceLostReason());
    }
    if (m_frameCapture) {
        releaseStagedFrame(m_frameCapture->staging);
        m_frameCapture->staged = false;
    }

    // Notify host subsystems (such as in-process QQuickRenderControl overlays and surface chrome caches)
    // to release all QRhi and Vulkan resources before destroying QRhi and VkDevice.
    if (savedPointerBeforeCb) {
        savedPointerBeforeCb(savedPointerResetUd);
    }
    if (savedSurfaceBeforeCb) {
        savedSurfaceBeforeCb(savedSurfaceResetUd);
    }
    if (savedBeforeCb) {
        savedBeforeCb(savedResetUd);
    }
    compositor.releaseAllGhostsAndSnapshots();

    // Retire backend-side dma-buf FBs/wl_buffers for all output swapchains before tearing down QRhi.
    if (IBackend* const backend = compositor.backend()) {
        for (auto& [outId, dsc] : m_dmabufSwapchains) {
            if (!dsc) {
                continue;
            }
            if (m_secondaryGpuOutputs.contains(outId)) {
                struct PrimaryRetireCtx
                {
                    SecondaryGpuBlitter* blitter = nullptr;
                    OutputId id;
                } pctx{&m_secondaryGpuBlitter, outId};
                dsc->reset(
                    [](void* ud, std::uint64_t key) {
                        auto* c = static_cast<PrimaryRetireCtx*>(ud);
                        if (c && c->blitter) {
                            c->blitter->retirePrimaryBuffer(c->id, key);
                        }
                    },
                    &pctx);
                struct SecRetireCtx
                {
                    IBackend* b = nullptr;
                    OutputId id;
                } sctx{backend, outId};
                m_secondaryGpuBlitter.onOutputRemoved(
                    outId,
                    [](void* ud, std::uint64_t key) {
                        auto* c = static_cast<SecRetireCtx*>(ud);
                        if (c && c->b) {
                            c->b->retireDmabufBuffer(c->id, key);
                        }
                    },
                    &sctx);
                continue;
            }
            struct Ctx
            {
                IBackend* b;
                OutputId id;
            } ctx{backend, outId};
            dsc->reset(
                [](void* ud, std::uint64_t key) {
                    auto* c = static_cast<Ctx*>(ud);
                    if (c && c->b) {
                        c->b->retireDmabufBuffer(c->id, key);
                    }
                },
                &ctx);
        }
        m_secondaryGpuOutputs.clear();
    }

    detachCompositor(compositor);
    shutdown();

    const bool devOk = dev->recreate();
    bool ok = devOk && init(dev);
    m_nextExternalTextureId = std::max(m_nextExternalTextureId, savedNextExtId);
    m_preFrameCb = savedPreFrameCb;
    m_preFrameUserData = savedPreFrameUd;
    m_beforeDeviceResetCb = savedBeforeCb;
    m_afterDeviceResetCb = savedAfterCb;
    m_deviceResetUserData = savedResetUd;
    m_planAugmentCb = savedPlanAugmentCb;
    m_planAugmentUserData = savedPlanAugmentUd;
    m_surfaceAugmentCb = savedSurfaceAugmentCb;
    m_surfaceAugmentUserData = savedSurfaceAugmentUd;
    m_surfaceCaptureCb = savedSurfaceCaptureCb;
    m_surfaceCaptureUserData = savedSurfaceCaptureUd;
    m_surfacePreFrameCb = savedSurfacePreFrameCb;
    m_surfacePreFrameUserData = savedSurfacePreFrameUd;
    m_surfaceBeforeDeviceResetCb = savedSurfaceBeforeCb;
    m_surfaceAfterDeviceResetCb = savedSurfaceAfterCb;
    m_surfaceDeviceResetUserData = savedSurfaceResetUd;
    m_pointerPreFrameCb = savedPointerPreFrameCb;
    m_pointerPreFrameUserData = savedPointerPreFrameUd;
    m_pointerAugmentCb = savedPointerAugmentCb;
    m_pointerAugmentUserData = savedPointerAugmentUd;
    m_pointerBeforeDeviceResetCb = savedPointerBeforeCb;
    m_pointerAfterDeviceResetCb = savedPointerAfterCb;
    m_pointerDeviceResetUserData = savedPointerResetUd;
    m_passStages = savedPassStages;
    m_nextPassStageId = std::max(m_nextPassStageId, savedNextPassStageId);

    if (ok) {
        attachCompositor(compositor);

        // Re-import every live client dma-buf cached on Compositor::buffers(),
        // clearing stale dmabufImported flags if the new device lacks dma-buf import.
        compositor.buffers().forEach([&](BufferId bufId, BufferHot& bh, const BufferCold& bc) {
            if (bh.isDmabuf && !bh.clientDestroyed) {
                bh.dmabufImported = m_dmabufPool.isInitialized() && bc.dmabuf.planeCount > 0
                    && m_dmabufPool.importBuffer(bufId, bc.dmabuf);
            }
        });

        // Recreate output swapchains for all live outputs.
        compositor.outputs().forEach([&](OutputId oid, const OutputHot& oh, const OutputCold&) {
            if (oh.pixelWidth > 0 && oh.pixelHeight > 0) {
                onOutputAdded(oid, oh.pixelWidth, oh.pixelHeight);
            }
        });

        // Mark held SHM surfaces lost, invalidate buffer ages, force full damage, and send configure.
        compositor.requestAllViewsReconfigure();
        ++m_stats.deviceRecoveries;
        qCInfo(lcPhosphorRenderer) << "GPU device-loss recovery succeeded (recoveries=" << m_stats.deviceRecoveries
                                   << ")";
    } else {
        qCCritical(lcPhosphorRenderer) << "GPU device-loss recovery failed:" << dev->lastError();
    }

    if (savedAfterCb) {
        savedAfterCb(savedResetUd, ok);
    }
    if (savedSurfaceAfterCb) {
        savedSurfaceAfterCb(savedSurfaceResetUd, ok);
    }
    if (savedPointerAfterCb) {
        savedPointerAfterCb(savedPointerResetUd, ok);
    }
    return ok;
}

bool Renderer::captureOutput(Compositor& compositor, OutputId outputId, QImage& outImage)
{
    if (!m_initialized || !m_device || !m_device->rhi() || !outputId.isValid()) {
        return false;
    }
    if (m_lastPresentedUsedOverlay.contains(outputId)) {
        const OutputHot* const oh = compositor.outputs().hot(outputId);
        if (!oh || oh->pixelWidth <= 0 || oh->pixelHeight <= 0) {
            return false;
        }
        QImage captured(oh->pixelWidth, oh->pixelHeight, QImage::Format_RGBA8888_Premultiplied);
        if (captured.isNull()) {
            return false;
        }
        if (!renderOutputOffscreenCapture(compositor, outputId, /*paintCursors=*/true, captured.bits(),
                                          captured.width(), captured.height(),
                                          static_cast<std::int32_t>(captured.bytesPerLine()))) {
            return false;
        }
        outImage = std::move(captured);
        return true;
    }
    if (!hostHoldsLastFrame(compositor, outputId) && readbackLastPresented(compositor, outputId, outImage)) {
        return true;
    }
    return captureNextFrame(compositor, outputId, outImage);
}

bool Renderer::captureNextFrame(Compositor& compositor, OutputId outputId, QImage& outImage)
{
    m_frameCapture.emplace().output = outputId;
    const auto present = [&]() {
        (void)renderFrame(compositor, static_cast<std::uint32_t>(compositor.currentMonotonicNs() / 1'000'000ULL),
                          /*forceRenderAll=*/true);
    };
    present();
    if (!m_frameCapture->staged && !m_pendingDeviceLost && hostHoldsLastFrame(compositor, outputId)) {
        // The host holds all buffers. It gives the oldest one back as soon as it takes a newer frame, but the last one
        // only after a frame that does not exist yet.
        if (const auto it = m_dmabufSwapchains.find(outputId); it != m_dmabufSwapchains.end() && it->second) {
            const std::uint64_t oldestKey = it->second->oldestBufferKey();
            compositor.backend()->waitForDmabufRelease(outputId, oldestKey);
            if (!compositor.backend()->isDmabufBufferBusy(outputId, oldestKey)) {
                // The host can still read it on the GPU.
                it->second->waitForOldestBuffer();
                present();
            }
        }
    }
    FrameCapture capture = std::move(*m_frameCapture);
    m_frameCapture.reset();
    const bool ok = capture.staged && !m_pendingDeviceLost
        && readBackTexture(capture.staging.texture.get(), capture.staging.swizzle10Rb, outImage);
    releaseStagedFrame(capture.staging);
    // Without a new frame, only the last one is left to read. The host keeps that one until it gets a newer frame, so
    // a wait for it would always take the whole time limit.
    return ok || readbackLastPresented(compositor, outputId, outImage, /*waitForHost=*/false);
}

void Renderer::releaseStagedFrame(StagedFrame& staging)
{
    if (staging.texture && m_device) {
        // A copy into it can still run on the GPU.
        m_device->deferredDestroy().enqueue(std::move(staging.texture), m_frameSerial);
    }
}

bool Renderer::hostHoldsLastFrame(const Compositor& compositor, OutputId outputId) const
{
    const IBackend* const backend = compositor.backend();
    if (!backend || backend->framePacing() != FramePacing::HostCallback) {
        return false;
    }
    std::uint64_t bufferKey = 0;
    if (m_secondaryGpuOutputs.contains(outputId) && m_secondaryGpuBlitter.hasOutput(outputId)) {
        bufferKey = m_secondaryGpuBlitter.lastPresentedBufferKey(outputId);
    }
    if (bufferKey == 0) {
        const auto swapchain = m_dmabufSwapchains.find(outputId);
        if (swapchain != m_dmabufSwapchains.end() && swapchain->second && swapchain->second->lastPresented()) {
            bufferKey = swapchain->second->lastPresented()->bufferKey;
        }
    }
    return bufferKey != 0 && backend->isDmabufBufferBusy(outputId, bufferKey);
}

bool Renderer::readbackLastPresented(Compositor& compositor, OutputId outputId, QImage& outImage, bool waitForHost)
{
    if (!m_initialized || !m_device || !m_device->rhi() || m_lastPresentedUsedOverlay.contains(outputId)) {
        return false;
    }
    if (m_secondaryGpuOutputs.contains(outputId) && m_secondaryGpuBlitter.hasOutput(outputId)) {
        const std::uint64_t secKey = m_secondaryGpuBlitter.lastPresentedBufferKey(outputId);
        if (secKey != 0) {
            if (IBackend* const backend = compositor.backend()) {
                backend->waitForDmabufRelease(outputId, secKey);
            }
            return m_secondaryGpuBlitter.readbackLastPresented(outputId, outImage);
        }
    }
    if (auto dit = m_dmabufSwapchains.find(outputId);
        dit != m_dmabufSwapchains.end() && dit->second && dit->second->lastPresented()) {
        if (IBackend* const backend = compositor.backend(); backend && waitForHost) {
            backend->waitForDmabufRelease(outputId, dit->second->lastPresented()->bufferKey);
        }
        return dit->second->readbackLastPresented(*m_device, outImage);
    }
    if (auto it = m_swapchains.find(outputId); it != m_swapchains.end() && it->second && it->second->lastPresented()) {
        return it->second->readbackLastPresented(m_device->rhi(), outImage);
    }
    return false;
}

Renderer::RecordingInfo Renderer::startRecording(Compositor& compositor, OutputId outputId, const QString& path)
{
    RecordingInfo info;
    const OutputHot* const oh = compositor.outputs().hot(outputId);
    const OutputCold* const oc = compositor.outputs().cold(outputId);
    if (!m_initialized || !oh || !oc || !oh->enabled || oh->pixelWidth <= 0 || oh->pixelHeight <= 0) {
        info.error = QStringLiteral("the output is not enabled");
        return info;
    }
    if (path.isEmpty()) {
        info.error = QStringLiteral("no path to record to");
        return info;
    }
    if (m_recordings.contains(outputId)) {
        info.error = QStringLiteral("the output is recording already");
        return info;
    }
    // A new recording replaces the totals of an earlier one that ended by itself.
    std::erase_if(m_endedRecordings, [&oc](const StoppedRecording& ended) {
        return ended.output == oc->name;
    });
    const std::uint32_t refreshMilliHz =
        oh->refreshMilliHz > 0 ? static_cast<std::uint32_t>(oh->refreshMilliHz) : 60000u;
    const std::uint64_t periodNs = 1'000'000'000'000ULL / refreshMilliHz;
    OutputRecording rec;
    rec.recorder = std::make_unique<OutputRecorder>(path, oh->pixelWidth, oh->pixelHeight, periodNs);
    rec.output = oc->name;
    rec.refreshMilliHz = oh->refreshMilliHz > 0 ? static_cast<std::uint32_t>(oh->refreshMilliHz) : 0u;
    rec.hdrEnabled = oh->hdrEnabled;
    rec.recorder->start();
    m_recordings.emplace(outputId, std::move(rec));
    // The stream starts with the next frame. Render it now, also when nothing changes, and through the swapchain,
    // since direct scanout or an overlay plane may show the current frame.
    compositor.damageAllOutputs();
    info.ok = true;
    info.width = oh->pixelWidth;
    info.height = oh->pixelHeight;
    info.refreshMilliHz = refreshMilliHz;
    return info;
}

std::optional<Renderer::StoppedRecording> Renderer::stopRecording(Compositor& compositor, const std::string& outputName)
{
    readBackPendingRecordings(compositor);
    const std::size_t total = m_recordings.size() + m_endedRecordings.size();
    for (auto it = m_recordings.begin(); it != m_recordings.end(); ++it) {
        if (it->second.output == outputName || (outputName.empty() && total == 1)) {
            endRecording(it->first, compositor.currentMonotonicNs(), {});
            break;
        }
    }
    for (auto it = m_endedRecordings.begin(); it != m_endedRecordings.end(); ++it) {
        if (it->output == outputName || (outputName.empty() && total == 1)) {
            StoppedRecording stopped = std::move(*it);
            m_endedRecordings.erase(it);
            return stopped;
        }
    }
    return std::nullopt;
}

void Renderer::endRecording(OutputId outputId, std::uint64_t endNs, const QString& reason)
{
    const auto it = m_recordings.find(outputId);
    if (it == m_recordings.end()) {
        return;
    }
    StoppedRecording stopped{std::move(it->second.output), {}};
    std::unique_ptr<OutputRecorder> recorder = std::move(it->second.recorder);
    releaseStagedFrame(it->second.staging);
    m_recordings.erase(it);
    stopped.stats = recorder->finish(endNs);
    if (stopped.stats.error.isEmpty() && !reason.isEmpty()) {
        stopped.stats.error = reason;
    }
    if (!stopped.stats.error.isEmpty()) {
        qCWarning(lcPhosphorRenderer).noquote()
            << "Recording of" << QString::fromStdString(stopped.output) << "ended:" << stopped.stats.error
            << "- frames written:" << stopped.stats.framesWritten << "dropped:" << stopped.stats.framesDropped;
    }
    m_endedRecordings.push_back(std::move(stopped));
}

bool Renderer::readBackPendingRecording(OutputRecording& rec)
{
    if (!rec.pending) {
        return true;
    }
    rec.pending = false;
    const auto started = std::chrono::steady_clock::now();
    QImage frame;
    const bool ok = rec.staging.texture && readBackTexture(rec.staging.texture.get(), rec.staging.swizzle10Rb, frame);
    rec.recorder->addReadbackTime(static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count()));
    if (ok) {
        rec.recorder->pushFrame(std::move(frame), rec.pendingPresentNs);
    }
    return ok;
}

bool Renderer::stageFrame(QRhiCommandBuffer* cb, QRhiTexture* source, bool swizzle10Rb, StagedFrame& staging)
{
    QRhi* const rhi = m_device ? m_device->rhi() : nullptr;
    if (!rhi || !cb || !source || !source->flags().testFlag(QRhiTexture::UsedAsTransferSource)) {
        return false;
    }
    if (!staging.texture || staging.texture->pixelSize() != source->pixelSize()
        || staging.texture->format() != source->format()) {
        releaseStagedFrame(staging);
        std::unique_ptr<QRhiTexture> texture(
            rhi->newTexture(source->format(), source->pixelSize(), 1, QRhiTexture::UsedAsTransferSource));
        if (!texture || !texture->create()) {
            return false;
        }
        staging.texture = std::move(texture);
    }
    QRhiResourceUpdateBatch* const batch = rhi->nextResourceUpdateBatch();
    batch->copyTexture(staging.texture.get(), source);
    cb->resourceUpdate(batch);
    staging.swizzle10Rb = swizzle10Rb;
    return true;
}

bool Renderer::readBackTexture(QRhiTexture* texture, bool swizzle10Rb, QImage& outImage)
{
    if (!texture) {
        return false;
    }
    QImage image(texture->pixelSize(), QImage::Format_RGBA8888_Premultiplied);
    if (image.isNull()
        || !readbackTextureToRgba(texture, image.bits(), image.width(), image.height(),
                                  static_cast<std::int32_t>(image.bytesPerLine()), swizzle10Rb)) {
        return false;
    }
    outImage = std::move(image);
    return true;
}

void Renderer::readBackPendingRecordings(Compositor& compositor)
{
    std::vector<std::pair<OutputId, QString>> ended;
    for (auto& [outputId, rec] : m_recordings) {
        // A lost device cannot read the staging texture, and the recovery that follows cannot keep the recording. The
        // loss is the true reason, also when the output changed its mode as well.
        if (m_pendingDeviceLost) {
            ended.emplace_back(outputId, deviceLostReason());
            continue;
        }
        const OutputHot* const oh = compositor.outputs().hot(outputId);
        if (!oh || oh->pixelWidth != rec.recorder->width() || oh->pixelHeight != rec.recorder->height()
            || oh->hdrEnabled != rec.hdrEnabled
            || (rec.refreshMilliHz != 0 && oh->refreshMilliHz > 0
                && static_cast<std::uint32_t>(oh->refreshMilliHz) != rec.refreshMilliHz)) {
            // The stream cannot change its frame size, rate or encoding, so it ends with the pending frame, which the
            // output presented in the old mode. A refresh rate that was unknown at the start keeps the rate that the
            // stream started with.
            (void)readBackPendingRecording(rec);
            ended.emplace_back(outputId, QStringLiteral("the output changed its mode"));
            continue;
        }
        if (rec.stageFailed) {
            ended.emplace_back(outputId, QStringLiteral("a frame could not be copied for the recording"));
            continue;
        }
        if (!readBackPendingRecording(rec)) {
            ended.emplace_back(outputId,
                               m_pendingDeviceLost ? deviceLostReason()
                                                   : QStringLiteral("the read-back of a recorded frame failed"));
            continue;
        }
        if (rec.recorder->failed()) {
            ended.emplace_back(outputId, QString());
        }
    }
    for (const auto& [outputId, reason] : ended) {
        endRecording(outputId, compositor.currentMonotonicNs(), reason);
    }
}

bool Renderer::readbackTextureToRgba(QRhiTexture* texture, std::uint8_t* dstRgba, std::int32_t width,
                                     std::int32_t height, std::int32_t dstStride, bool swizzle10Rb)
{
    if (!m_initialized || !m_device || !m_device->rhi() || !texture || !dstRgba || width <= 0 || height <= 0
        || static_cast<std::int64_t>(dstStride) < static_cast<std::int64_t>(width) * 4) {
        return false;
    }
    const QRhiTexture::Format fmt = texture->format();
    if (fmt != QRhiTexture::RGBA8 && fmt != QRhiTexture::BGRA8 && fmt != QRhiTexture::RGB10A2) {
        return false;
    }
    QRhi* const rhi = m_device->rhi();
    QRhiReadbackResult result;
    bool completed = false;
    result.completed = [&completed]() {
        completed = true;
    };

    QRhiCommandBuffer* cb = nullptr;
    const QRhi::FrameOpResult beginRes = rhi->beginOffscreenFrame(&cb);
    if (beginRes != QRhi::FrameOpSuccess || !cb) {
        if (beginRes == QRhi::FrameOpDeviceLost) {
            m_pendingDeviceLost = true;
            ++m_stats.deviceLostCount;
        }
        return false;
    }
    QRhiResourceUpdateBatch* batch = rhi->nextResourceUpdateBatch();
    batch->readBackTexture(QRhiReadbackDescription(texture), &result);
    cb->resourceUpdate(batch);
    m_gpuTrace.collect(cb);

    const QRhi::FrameOpResult endRes = rhi->endOffscreenFrame();
    if (endRes == QRhi::FrameOpDeviceLost) {
        m_pendingDeviceLost = true;
        ++m_stats.deviceLostCount;
        return false;
    }
    rhi->finish();

    if (!completed || result.pixelSize.width() != width || result.pixelSize.height() != height) {
        return false;
    }
    return convertReadbackToRgba(reinterpret_cast<const std::uint8_t*>(result.data.constData()),
                                 static_cast<std::size_t>(result.data.size()), fmt, swizzle10Rb,
                                 rhi->isYUpInFramebuffer(), width, height, dstRgba, dstStride);
}

bool Renderer::tryReadbackSwapchainToRgba(Compositor& compositor, OutputId outputId, std::uint8_t* dstRgba,
                                          std::int32_t width, std::int32_t height, std::int32_t dstStride)
{
    if (!m_initialized || !m_device || !m_device->rhi() || !outputId.isValid() || !dstRgba || width <= 0 || height <= 0
        || static_cast<std::int64_t>(dstStride) < static_cast<std::int64_t>(width) * 4) {
        return false;
    }
    if (m_lastPresentedWasDirectScanout.contains(outputId) || m_lastPresentedUsedOverlay.contains(outputId)
        || hostHoldsLastFrame(compositor, outputId)) {
        return false;
    }
    QImage img;
    bool readOk = false;
    if (m_secondaryGpuOutputs.contains(outputId) && m_secondaryGpuBlitter.hasOutput(outputId)) {
        const std::uint64_t secKey = m_secondaryGpuBlitter.lastPresentedBufferKey(outputId);
        if (secKey != 0) {
            if (IBackend* const backend = compositor.backend()) {
                backend->waitForDmabufRelease(outputId, secKey);
            }
            readOk = m_secondaryGpuBlitter.readbackLastPresented(outputId, img);
        }
    } else if (auto dit = m_dmabufSwapchains.find(outputId);
               dit != m_dmabufSwapchains.end() && dit->second && dit->second->lastPresented()) {
        if (IBackend* const backend = compositor.backend()) {
            backend->waitForDmabufRelease(outputId, dit->second->lastPresented()->bufferKey);
        }
        readOk = dit->second->readbackLastPresented(*m_device, img);
    } else if (auto it = m_swapchains.find(outputId);
               it != m_swapchains.end() && it->second && it->second->lastPresented()) {
        readOk = it->second->readbackLastPresented(m_device->rhi(), img);
    }
    if (!readOk || img.isNull() || img.width() != width || img.height() != height) {
        return false;
    }
    const QImage rgba = (img.format() == QImage::Format_RGBA8888_Premultiplied)
        ? img
        : img.convertToFormat(QImage::Format_RGBA8888_Premultiplied);
    const std::size_t rowBytes = static_cast<std::size_t>(width) * 4u;
    for (std::int32_t y = 0; y < height; ++y) {
        std::memcpy(dstRgba + static_cast<std::size_t>(y) * static_cast<std::size_t>(dstStride), rgba.constScanLine(y),
                    rowBytes);
    }
    return true;
}

PooledRenderTarget* Renderer::renderOutputOffscreenToTarget(Compositor& compositor, OutputId outputId,
                                                            bool paintCursors, std::int32_t width, std::int32_t height,
                                                            QRhiReadbackResult* optionalReadback)
{
    if (!m_initialized || !m_device || !m_device->rhi() || width <= 0 || height <= 0) {
        return nullptr;
    }
    const OutputHot* const oh = compositor.outputs().hot(outputId);
    if (!oh || !oh->enabled || !oh->powerOn || oh->pixelWidth != width || oh->pixelHeight != height) {
        return nullptr;
    }

    QRhi* const rhi = m_device->rhi();
    FrameArena captureArena;
    FramePlan capturePlan(captureArena.resource());
    if (isDesktopMoving(compositor, outputId)) {
        buildMovingDesktopPlan(compositor, outputId, captureArena, capturePlan);
        if (!capturePlan.outputPasses.empty()) {
            capturePlan.outputPasses.back().isOffscreenCapture = true;
            runMovingDesktopStages(compositor, captureArena, capturePlan, 0, paintCursors);
        }
    }
    if (capturePlan.outputPasses.empty()) {
        OutputDamageRing::DamageList fullDmg;
        fullDmg.add(oh->logicalGeometry);
        const SoftwareCursorState cursorState = paintCursors ? compositor.softwareCursor() : SoftwareCursorState{};
        capturePlan.outputPasses.emplace_back(captureArena.resource());
        OutputFramePlan& outPlan = capturePlan.outputPasses.back();
        outPlan.isOffscreenCapture = true;
        buildOutputFramePlan(compositor, outputId, fullDmg, cursorState, DebugRenderMode::None,
                             compositor.backgroundColor(), captureArena, outPlan);
        if (m_surfaceAugmentCb) {
            m_surfaceAugmentCb(m_surfaceAugmentUserData, compositor, capturePlan, outPlan);
        }
        if (m_planAugmentCb) {
            m_planAugmentCb(m_planAugmentUserData, compositor, outPlan);
        }
        const std::vector<RegisteredPassStage> stages = m_passStages;
        for (const RegisteredPassStage& stage : stages) {
            if (!stage.callback) {
                continue;
            }
            if (!paintCursors && stage.kind == PassStageKind::Pointer) {
                continue;
            }
            stage.callback(stage.userData, compositor, capturePlan, outPlan);
        }
        if (paintCursors && m_pointerAugmentCb) {
            m_pointerAugmentCb(m_pointerAugmentUserData, compositor, outPlan);
        }
        if (!outPlan.customShaderDraws.empty() || !capturePlan.offscreenPasses.empty()) {
            outPlan.directScanoutEligible = false;
            outPlan.directScanout.status = DirectScanoutStatus::Ineligible;
            outPlan.overlayPlane.eligible = false;
        }
        requestStaticBlurCache(compositor, captureArena, outPlan);
    }

    bool capNeedsDepth = false;
    if (!capturePlan.outputPasses.empty()) {
        const OutputFramePlan& capOut = capturePlan.outputPasses.back();
        capNeedsDepth = capOut.needsDepthBuffer
            || std::any_of(capOut.draws.begin(), capOut.draws.end(), [](const QuadDrawItem& item) noexcept {
                            return item.op == DrawOpKind::Quad3D;
                        });
    }
    PooledRenderTarget* const targetRt = m_rtPool.acquire(rhi, QSize(width, height), QRhiTexture::RGBA8,
                                                          m_frameSerial + 1, /*preserveContents=*/true, capNeedsDepth);
    if (!targetRt || !targetRt->renderTarget || !targetRt->renderPassDesc || !targetRt->texture) {
        return nullptr;
    }

    AcquiredTarget acq;
    acq.captureTarget = targetRt;
    acq.captureReadback = optionalReadback;
    const std::vector<AcquiredTarget> preAcquired{acq};

    if (submitFramePlan(compositor, capturePlan, preAcquired, /*presentTimeNs=*/0) == 0) {
        return nullptr;
    }
    return targetRt;
}

bool Renderer::renderOutputOffscreenCapture(Compositor& compositor, OutputId outputId, bool paintCursors,
                                            std::uint8_t* dstRgba, std::int32_t width, std::int32_t height,
                                            std::int32_t dstStride)
{
    if (!m_initialized || !m_device || !m_device->rhi() || !dstRgba || width <= 0 || height <= 0
        || static_cast<std::int64_t>(dstStride) < static_cast<std::int64_t>(width) * 4) {
        return false;
    }

    auto releasePoolGuard = qScopeGuard([this]() {
        const auto retireCb = [](void* ud, QRhiTexture* tex) {
            if (auto* cs = static_cast<CustomShaderRenderer*>(ud)) {
                cs->invalidateExternalTexture(tex);
            }
        };
        m_rtPool.endFrame(m_frameSerial, 60, m_device ? &m_device->deferredDestroy() : nullptr, retireCb,
                          &m_customShaders);
        m_rtPool.evictUnusedDepthTargets(m_frameSerial, m_device ? &m_device->deferredDestroy() : nullptr, retireCb,
                                         &m_customShaders);
    });

    QRhiReadbackResult rbResult;
    bool rbCompleted = false;
    rbResult.completed = [&rbCompleted]() {
        rbCompleted = true;
    };

    if (!renderOutputOffscreenToTarget(compositor, outputId, paintCursors, width, height, &rbResult)) {
        return false;
    }
    if (!rbCompleted || rbResult.pixelSize.width() != width || rbResult.pixelSize.height() != height) {
        return false;
    }
    const qsizetype rowBytes = static_cast<qsizetype>(width) * 4;
    if (rbResult.data.size() < rowBytes * height) {
        return false;
    }
    const auto* const src = reinterpret_cast<const std::uint8_t*>(rbResult.data.constData());
    const bool flipY = m_device->rhi()->isYUpInFramebuffer();
    for (std::int32_t y = 0; y < height; ++y) {
        const std::int32_t srcY = flipY ? (height - 1 - y) : y;
        const std::uint8_t* const sRow = src + static_cast<std::size_t>(srcY) * static_cast<std::size_t>(rowBytes);
        std::uint8_t* const dRow = dstRgba + static_cast<std::size_t>(y) * static_cast<std::size_t>(dstStride);
        std::memcpy(dRow, sRow, static_cast<std::size_t>(rowBytes));
    }
    return true;
}

PooledRenderTarget* Renderer::renderViewOffscreenToTarget(Compositor& compositor, ViewId viewId, std::int32_t width,
                                                          std::int32_t height, QRhiReadbackResult* optionalReadback)
{
    if (!m_initialized || !m_device || !m_device->rhi() || width <= 0 || height <= 0) {
        return nullptr;
    }
    const ViewHot* const vh = compositor.views().hot(viewId);
    if (!vh || !vh->mapped || !vh->surface.isValid()) {
        return nullptr;
    }
    const SurfaceHot* const rootSh = compositor.surfaces().hot(vh->surface);
    if (!rootSh || !rootSh->committed.mapped || !rootSh->containerNode.isValid()) {
        return nullptr;
    }

    // flatten() of the container gives view root coordinates. The frame of the view (its xdg window geometry)
    // is at the view root origin, so the capture holds the frame and crops the client-side shadows around it.
    FrameArena captureArena;
    auto entries = captureArena.makeVector<DrawListEntry>(32);
    const RectI sourceBounds{0, 0, width, height};
    compositor.scene().flatten(rootSh->containerNode, sourceBounds, entries);

    std::vector<QuadDrawItem> items;
    items.reserve(entries.size());
    for (const DrawListEntry& e : entries) {
        const RectI clipped = e.globalGeometry.intersected(sourceBounds);
        if (clipped.isEmpty()) {
            continue;
        }
        std::array<float, 4> uv = e.srcUv;
        if (clipped != e.globalGeometry && e.globalGeometry.width > 0 && e.globalGeometry.height > 0) {
            const float invW = 1.0f / static_cast<float>(e.globalGeometry.width);
            const float invH = 1.0f / static_cast<float>(e.globalGeometry.height);
            const float t0x = static_cast<float>(clipped.x - e.globalGeometry.x) * invW;
            const float t0y = static_cast<float>(clipped.y - e.globalGeometry.y) * invH;
            const float t1x = static_cast<float>(clipped.right64() - e.globalGeometry.x) * invW;
            const float t1y = static_cast<float>(clipped.bottom64() - e.globalGeometry.y) * invH;
            const float du = uv[2] - uv[0];
            const float dv = uv[3] - uv[1];
            uv = {
                uv[0] + t0x * du,
                uv[1] + t0y * dv,
                uv[0] + t1x * du,
                uv[1] + t1y * dv,
            };
        }
        QuadDrawItem item;
        item.dstPixels = clipped;
        item.srcUv = uv;
        item.opacity = e.opacity;
        item.opaque = hasNodeFlag(e.flags, NodeFlags::Opaque);
        item.cornerRadiiPx = e.cornerRadii;
        item.cornerReachPx = e.cornerReach;
        if (e.kind == NodeKind::Rect) {
            item.op = DrawOpKind::SolidRect;
            item.colorRgba = e.colorRgba;
            items.push_back(item);
        } else if (e.kind == NodeKind::Surface && e.surface.isValid()) {
            const SurfaceHot* const sh = compositor.surfaces().hot(e.surface);
            if (!sh || !sh->committed.mapped) {
                continue;
            }
            if (sh->committed.isSinglePixel) {
                item.op = DrawOpKind::SolidRect;
                item.colorRgba = sh->committed.singlePixelRgba;
                item.hasColorDescription = sh->committed.hasColorDescription;
                item.colorDescription = sh->committed.colorDescription;
                item.renderIntent = sh->committed.renderIntent;
                item.colorRepresentation = sh->committed.colorRepresentation;
                items.push_back(item);
            } else {
                item.op = DrawOpKind::TexturedSurface;
                item.surface = e.surface;
                item.buffer = sh->committed.buffer;
                item.bufferTransform = sh->committed.bufferTransform;
                if (sh->committed.hasViewportSource && sh->committed.bufferWidth > 0
                    && sh->committed.bufferHeight > 0) {
                    const double scale = static_cast<double>(std::max<std::int32_t>(1, sh->committed.bufferScale));
                    double baseW = static_cast<double>(sh->committed.bufferWidth) / scale;
                    double baseH = static_cast<double>(sh->committed.bufferHeight) / scale;
                    if (sh->committed.bufferTransform == WL_OUTPUT_TRANSFORM_90
                        || sh->committed.bufferTransform == WL_OUTPUT_TRANSFORM_270
                        || sh->committed.bufferTransform == WL_OUTPUT_TRANSFORM_FLIPPED_90
                        || sh->committed.bufferTransform == WL_OUTPUT_TRANSFORM_FLIPPED_270) {
                        std::swap(baseW, baseH);
                    }
                    if (baseW > 0.0 && baseH > 0.0) {
                        const float vu0 = static_cast<float>(sh->committed.viewportSrcX / baseW);
                        const float vv0 = static_cast<float>(sh->committed.viewportSrcY / baseH);
                        const float vu1 =
                            static_cast<float>((sh->committed.viewportSrcX + sh->committed.viewportSrcW) / baseW);
                        const float vv1 =
                            static_cast<float>((sh->committed.viewportSrcY + sh->committed.viewportSrcH) / baseH);
                        const float vw = vu1 - vu0;
                        const float vhh = vv1 - vv0;
                        item.srcUv = {
                            vu0 + uv[0] * vw,
                            vv0 + uv[1] * vhh,
                            vu0 + uv[2] * vw,
                            vv0 + uv[3] * vhh,
                        };
                    }
                }
                if (sh->committed.isShm) {
                    const std::uint32_t fmt = sh->committed.shmFormat;
                    if (fmt == WL_SHM_FORMAT_XRGB8888 || fmt == WL_SHM_FORMAT_XBGR8888) {
                        item.formatFlags = QuadFormatFlags::IgnoreAlpha;
                    }
                } else if (sh->committed.isDmabuf) {
                    if (isDrmFormatOpaque(sh->committed.drmFormat)) {
                        item.formatFlags = QuadFormatFlags::IgnoreAlpha;
                    }
                    if (isSwizzled10BitDrmFormat(sh->committed.drmFormat)) {
                        item.formatFlags = item.formatFlags | QuadFormatFlags::SwizzleRB;
                    }
                    if ((sh->committed.dmabufFlags & kDmabufFlagYInvert) != 0) {
                        item.formatFlags = item.formatFlags | QuadFormatFlags::YInvert;
                    }
                    item.drmFormat = sh->committed.drmFormat;
                }
                item.hasColorDescription = sh->committed.hasColorDescription;
                item.colorDescription = sh->committed.colorDescription;
                item.renderIntent = sh->committed.renderIntent;
                item.colorRepresentation = sh->committed.colorRepresentation;
                items.push_back(item);
            }
        }
    }

    QRhi* const rhi = m_device->rhi();
    ++m_frameSerial;
    if (!ensureUboCapacity(std::max<std::size_t>(1, items.size()))) {
        return nullptr;
    }

    if (m_dmabufPool.isInitialized()) {
        m_frameDmabufScratch.clear();
        for (const auto& item : items) {
            if (item.op == DrawOpKind::TexturedSurface && item.buffer.isValid() && m_dmabufPool.entry(item.buffer)) {
                m_frameDmabufScratch.push_back(item.buffer);
            }
        }
        if (!m_frameDmabufScratch.empty()) {
            (void)m_dmabufPool.acquireBuffersForFrame(m_frameDmabufScratch);
        }
    }

    PooledRenderTarget* const targetRt = m_rtPool.acquire(rhi, QSize(width, height), QRhiTexture::RGBA8, m_frameSerial);
    if (!targetRt || !targetRt->renderTarget || !targetRt->renderPassDesc || !targetRt->texture) {
        return nullptr;
    }

    QRhiCommandBuffer* cb = nullptr;
    const QRhi::FrameOpResult beginRes = rhi->beginOffscreenFrame(&cb);
    if (beginRes != QRhi::FrameOpSuccess || !cb) {
        if (beginRes == QRhi::FrameOpDeviceLost) {
            m_pendingDeviceLost = true;
            ++m_stats.deviceLostCount;
        }
        return nullptr;
    }

    if (!m_staticUploaded) {
        QRhiResourceUpdateBatch* initBatch = rhi->nextResourceUpdateBatch();
        initBatch->uploadStaticBuffer(m_quadVbo.get(), kUnitQuadVertices);
        const std::vector<float> wobblyVerts = buildWobblyGridVertices();
        initBatch->uploadStaticBuffer(m_wobblyVbo.get(), wobblyVerts.data());
        constexpr std::uint8_t kWhitePixel[4] = {255, 255, 255, 255};
        QRhiTextureSubresourceUploadDescription whiteSub(kWhitePixel, sizeof(kWhitePixel));
        whiteSub.setSourceSize(QSize(1, 1));
        initBatch->uploadTexture(m_whiteFallbackTex.get(),
                                 QRhiTextureUploadDescription({QRhiTextureUploadEntry(0, 0, whiteSub)}));
        cb->resourceUpdate(initBatch);
        m_staticUploaded = true;
    }

    for (const auto& item : items) {
        if (item.op == DrawOpKind::TexturedSurface && item.surface.isValid()
            && !(item.buffer.isValid() && m_dmabufPool.entry(item.buffer))) {
            (void)uploadSurfaceShm(compositor, item.surface, cb);
        }
    }

    std::uint32_t nextUboSlot = 0;
    std::vector<PreparedDraw> prepared;
    prepared.reserve(items.size());
    for (const auto& item : items) {
        PreparedDraw pd;
        pd.item = &item;
        pd.blendEnabled = !item.opaque || item.opacity < 0.999f || hasRoundedCorners(item.cornerRadiiPx);
        if (item.op == DrawOpKind::TexturedSurface && !bindClientTexture(compositor, item, pd)) {
            continue;
        }
        pushFlatDraw(item, nullptr, TargetColors{}, QSize(width, height), pd, nextUboSlot);
        prepared.push_back(pd);
    }

    if (nextUboSlot > 0) {
        QRhiResourceUpdateBatch* uboBatch = rhi->nextResourceUpdateBatch();
        uboBatch->updateDynamicBuffer(m_ubo.get(), 0, static_cast<quint32>(nextUboSlot * m_uboStride),
                                      m_uboStaging.data());
        cb->resourceUpdate(uboBatch);
    }

    const RectI fullScissor{0, 0, width, height};
    cb->beginPass(targetRt->renderTarget.get(), QColor(0, 0, 0, 0), {1.0f, 0});
    for (const auto& pd : prepared) {
        emitDraw(cb, targetRt->renderPassDesc.get(), width, height, pd, nullptr, fullScissor);
    }
    cb->endPass();

    if (optionalReadback) {
        QRhiResourceUpdateBatch* rbBatch = rhi->nextResourceUpdateBatch();
        rbBatch->readBackTexture(QRhiReadbackDescription(targetRt->texture.get()), optionalReadback);
        cb->resourceUpdate(rbBatch);
    }

    m_gpuTrace.collect(cb);

    const QRhi::FrameOpResult endRes = rhi->endOffscreenFrame();
    if (endRes != QRhi::FrameOpSuccess) {
        if (endRes == QRhi::FrameOpDeviceLost) {
            m_pendingDeviceLost = true;
            ++m_stats.deviceLostCount;
        }
        return nullptr;
    }
    if (optionalReadback) {
        rhi->finish();
        m_device->markGpuCompletedUpTo(m_frameSerial);
    } else {
        if (!m_device->submitFrameDoneFence(m_frameSerial)) {
            if (m_device->consumeDeviceLost()) {
                m_pendingDeviceLost = true;
                ++m_stats.deviceLostCount;
            } else {
                rhi->finish();
                m_device->markGpuCompletedUpTo(m_frameSerial);
            }
        }
    }
    return targetRt;
}

bool Renderer::renderViewOffscreenCapture(Compositor& compositor, ViewId viewId, std::uint8_t* dstRgba,
                                          std::int32_t width, std::int32_t height, std::int32_t dstStride)
{
    if (!m_initialized || !m_device || !m_device->rhi() || !dstRgba || width <= 0 || height <= 0
        || static_cast<std::int64_t>(dstStride) < static_cast<std::int64_t>(width) * 4) {
        return false;
    }

    auto releasePoolGuard = qScopeGuard([this]() {
        m_rtPool.endFrame(
            m_frameSerial, 60, m_device ? &m_device->deferredDestroy() : nullptr,
            [](void* ud, QRhiTexture* tex) {
                if (auto* cs = static_cast<CustomShaderRenderer*>(ud)) {
                    cs->invalidateExternalTexture(tex);
                }
            },
            &m_customShaders);
    });

    QRhiReadbackResult rbResult;
    bool rbCompleted = false;
    rbResult.completed = [&rbCompleted]() {
        rbCompleted = true;
    };

    if (!renderViewOffscreenToTarget(compositor, viewId, width, height, &rbResult)) {
        return false;
    }
    if (!rbCompleted || rbResult.pixelSize.width() != width || rbResult.pixelSize.height() != height) {
        return false;
    }
    const qsizetype rowBytes = static_cast<qsizetype>(width) * 4;
    if (rbResult.data.size() < rowBytes * height) {
        return false;
    }
    const auto* const src = reinterpret_cast<const std::uint8_t*>(rbResult.data.constData());
    const bool flipY = m_device->rhi()->isYUpInFramebuffer();
    for (std::int32_t y = 0; y < height; ++y) {
        const std::int32_t srcY = flipY ? (height - 1 - y) : y;
        const std::uint8_t* const sRow = src + static_cast<std::size_t>(srcY) * static_cast<std::size_t>(rowBytes);
        std::uint8_t* const dRow = dstRgba + static_cast<std::size_t>(y) * static_cast<std::size_t>(dstStride);
        std::memcpy(dRow, sRow, static_cast<std::size_t>(rowBytes));
    }
    return true;
}

bool Renderer::renderDmabufTextureToRgba(ClientDmabufPool::ImportedEntry& entry, QuadFormatFlags formatFlags,
                                         std::int32_t bufferTransform, std::uint8_t* dstRgba, std::int32_t width,
                                         std::int32_t height, std::int32_t dstStride,
                                         const ColorImageDescription* colorDesc, RenderIntent renderIntent,
                                         const ColorRepresentationState* colorRep)
{
    if (!m_initialized || !m_device || !m_device->rhi() || !entry.texture || !entry.acquired || !dstRgba || width <= 0
        || height <= 0 || static_cast<std::int64_t>(dstStride) < static_cast<std::int64_t>(width) * 4) {
        return false;
    }
    const bool needsColorShader = !entry.isYuv
        && ((colorDesc && !colorDesc->isDefaultSrgb())
            || (colorRep && colorRep->alphaMode != AlphaMode::PremultipliedElectrical));
    if (!entry.isYuv && !needsColorShader && formatFlags == QuadFormatFlags::None
        && bufferTransform == WL_OUTPUT_TRANSFORM_NORMAL
        && (entry.texture->format() == QRhiTexture::RGBA8 || entry.texture->format() == QRhiTexture::BGRA8)) {
        if (entry.texture->pixelSize() == QSize(width, height)) {
            return readbackTextureToRgba(entry.texture.get(), dstRgba, width, height, dstStride);
        }
    }
    if (entry.isYuv) {
        if (!ensureDmabufYuvSrb(entry)) {
            return false;
        }
    } else if (!ensureDmabufSrb(entry)) {
        return false;
    }
    QRhi* const rhi = m_device->rhi();
    ++m_frameSerial;
    if (!ensureUboCapacity(1)) {
        return false;
    }
    PooledRenderTarget* const targetRt = m_rtPool.acquire(rhi, QSize(width, height), QRhiTexture::RGBA8, m_frameSerial);
    if (!targetRt || !targetRt->renderTarget || !targetRt->renderPassDesc || !targetRt->texture) {
        return false;
    }
    auto releasePoolGuard = qScopeGuard([this]() {
        m_rtPool.endFrame(
            m_frameSerial, 60, m_device ? &m_device->deferredDestroy() : nullptr,
            [](void* ud, QRhiTexture* tex) {
                if (auto* cs = static_cast<CustomShaderRenderer*>(ud)) {
                    cs->invalidateExternalTexture(tex);
                }
            },
            &m_customShaders);
    });

    QRhiCommandBuffer* cb = nullptr;
    const QRhi::FrameOpResult beginRes = rhi->beginOffscreenFrame(&cb);
    if (beginRes != QRhi::FrameOpSuccess || !cb) {
        if (beginRes == QRhi::FrameOpDeviceLost) {
            m_pendingDeviceLost = true;
            ++m_stats.deviceLostCount;
        }
        return false;
    }

    if (!m_staticUploaded) {
        QRhiResourceUpdateBatch* initBatch = rhi->nextResourceUpdateBatch();
        initBatch->uploadStaticBuffer(m_quadVbo.get(), kUnitQuadVertices);
        const std::vector<float> wobblyVerts = buildWobblyGridVertices();
        initBatch->uploadStaticBuffer(m_wobblyVbo.get(), wobblyVerts.data());
        constexpr std::uint8_t kWhitePixel[4] = {255, 255, 255, 255};
        QRhiTextureSubresourceUploadDescription whiteSub(kWhitePixel, sizeof(kWhitePixel));
        whiteSub.setSourceSize(QSize(1, 1));
        initBatch->uploadTexture(m_whiteFallbackTex.get(),
                                 QRhiTextureUploadDescription({QRhiTextureUploadEntry(0, 0, whiteSub)}));
        cb->resourceUpdate(initBatch);
        m_staticUploaded = true;
    }

    QuadDrawItem item;
    item.op = DrawOpKind::TexturedSurface;
    item.dstPixels = RectI{0, 0, width, height};
    item.opacity = 1.0f;
    item.opaque = false;
    item.formatFlags = formatFlags;
    item.bufferTransform = bufferTransform;
    item.drmFormat = entry.drmFormat;
    if (colorDesc) {
        item.hasColorDescription = true;
        item.colorDescription = *colorDesc;
    }
    item.renderIntent = renderIntent;
    if (colorRep) {
        item.colorRepresentation = *colorRep;
    }

    PreparedDraw pd;
    pd.item = &item;
    pd.dmabufTex = &entry;
    pd.uboSlot = 0;
    pd.blendEnabled = false;
    if (entry.isYuv || needsColorShader) {
        pd.useYuvShader = entry.isYuv;
        pd.useColorShader = !entry.isYuv && needsColorShader;
        ColorParamsStd140 cParams{};
        fillColorParams(item, TargetColors{}, width, height, entry.isYuv, cParams, entry.width, entry.height);
        std::memcpy(m_uboStaging.data(), &cParams, sizeof(cParams));
    } else {
        QuadParamsStd140 qParams{};
        fillQuadParams(item, width, height, qParams);
        std::memcpy(m_uboStaging.data(), &qParams, sizeof(qParams));
    }
    QRhiResourceUpdateBatch* uboBatch = rhi->nextResourceUpdateBatch();
    uboBatch->updateDynamicBuffer(m_ubo.get(), 0, static_cast<quint32>(m_uboStride), m_uboStaging.data());
    cb->resourceUpdate(uboBatch);

    cb->beginPass(targetRt->renderTarget.get(), QColor(0, 0, 0, 0), {1.0f, 0});
    emitDraw(cb, targetRt->renderPassDesc.get(), width, height, pd, nullptr, RectI{0, 0, width, height});
    cb->endPass();

    QRhiReadbackResult rbResult;
    bool rbCompleted = false;
    rbResult.completed = [&rbCompleted]() {
        rbCompleted = true;
    };
    QRhiResourceUpdateBatch* rbBatch = rhi->nextResourceUpdateBatch();
    rbBatch->readBackTexture(QRhiReadbackDescription(targetRt->texture.get()), &rbResult);
    cb->resourceUpdate(rbBatch);

    m_gpuTrace.collect(cb);

    const QRhi::FrameOpResult endRes = rhi->endOffscreenFrame();
    if (endRes != QRhi::FrameOpSuccess) {
        if (endRes == QRhi::FrameOpDeviceLost) {
            m_pendingDeviceLost = true;
            ++m_stats.deviceLostCount;
        }
        return false;
    }
    rhi->finish();
    m_device->markGpuCompletedUpTo(m_frameSerial);
    if (!rbCompleted || rbResult.pixelSize.width() != width || rbResult.pixelSize.height() != height) {
        return false;
    }
    const qsizetype rowBytes = static_cast<qsizetype>(width) * 4;
    if (rbResult.data.size() < rowBytes * height) {
        return false;
    }
    const auto* const src = reinterpret_cast<const std::uint8_t*>(rbResult.data.constData());
    const bool flipY = rhi->isYUpInFramebuffer();
    for (std::int32_t y = 0; y < height; ++y) {
        const std::int32_t srcY = flipY ? (height - 1 - y) : y;
        const std::uint8_t* const sRow = src + static_cast<std::size_t>(srcY) * static_cast<std::size_t>(rowBytes);
        std::uint8_t* const dRow = dstRgba + static_cast<std::size_t>(y) * static_cast<std::size_t>(dstStride);
        std::memcpy(dRow, sRow, static_cast<std::size_t>(rowBytes));
    }
    return true;
}

bool Renderer::handleCaptureOutputRgba(void* userData, OutputId outputId, bool paintCursors, std::uint8_t* dstRgba,
                                       std::int32_t width, std::int32_t height, std::int32_t dstStride)
{
    auto* self = static_cast<Renderer*>(userData);
    if (!self || !self->m_initialized || !self->m_attachedCompositor || !dstRgba || width <= 0 || height <= 0
        || static_cast<std::int64_t>(dstStride) < static_cast<std::int64_t>(width) * 4) {
        return false;
    }
    Compositor& comp = *self->m_attachedCompositor;
    const OutputHot* const oh = comp.outputs().hot(outputId);
    if (!oh || !oh->enabled || !oh->powerOn || oh->pixelWidth != width || oh->pixelHeight != height) {
        return false;
    }

    const SoftwareCursorState& cur = comp.softwareCursor();
    const bool cursorOnOutput = cur.visible && cur.width > 0 && cur.height > 0
        && comp.scaledCursorLogicalRect(cur).intersects(oh->logicalGeometry);
    const bool hwCursor = !comp.isCursorEffectivelySoftwareForced(outputId) && comp.backend()
        && comp.backend()->usesHardwareCursor(outputId);
    const bool swapchainHasCursor = cursorOnOutput && !hwCursor;

    // Use the already-presented swapchain buffer when direct scanout, overlay promotion, and HDR
    // are inactive and its cursor composition matches paintCursors. Never invoke captureOutput()
    // (which can re-enter renderFrame()). HDR outputs always capture through renderOutputOffscreenCapture()
    // so hdr_encode.frag tone-maps linear BT.2020 to SDR sRGB.
    const bool swapchainMatchesTrails = paintCursors || !self->m_lastPresentedHadPointerTrail.contains(outputId);
    const bool omitPrivate = comp.isCapturingWithoutPrivateViews();
    if (!omitPrivate && !oh->hdrEnabled && swapchainMatchesTrails
        && (!cursorOnOutput || swapchainHasCursor == paintCursors)) {
        if (self->tryReadbackSwapchainToRgba(comp, outputId, dstRgba, width, height, dstStride)) {
            return true;
        }
    }
    return self->renderOutputOffscreenCapture(comp, outputId, paintCursors, dstRgba, width, height, dstStride);
}

bool Renderer::handleCaptureViewRgba(void* userData, ViewId viewId, std::uint8_t* dstRgba, std::int32_t width,
                                     std::int32_t height, std::int32_t dstStride)
{
    auto* self = static_cast<Renderer*>(userData);
    if (!self || !self->m_initialized || !self->m_attachedCompositor || !dstRgba || width <= 0 || height <= 0
        || static_cast<std::int64_t>(dstStride) < static_cast<std::int64_t>(width) * 4) {
        return false;
    }
    return self->renderViewOffscreenCapture(*self->m_attachedCompositor, viewId, dstRgba, width, height, dstStride);
}

bool Renderer::handleCaptureCursorRgba(void* userData, std::uint8_t* dstRgba, std::int32_t width, std::int32_t height,
                                       std::int32_t dstStride)
{
    auto* self = static_cast<Renderer*>(userData);
    if (!self || !self->m_initialized || !self->m_attachedCompositor || !dstRgba || width <= 0 || height <= 0
        || static_cast<std::int64_t>(dstStride) < static_cast<std::int64_t>(width) * 4) {
        return false;
    }
    Compositor& comp = *self->m_attachedCompositor;
    const SoftwareCursorState& cur = comp.softwareCursor();
    if (cur.surface.isValid()) {
        if (const SurfaceHot* const sh = comp.surfaces().hot(cur.surface); sh && sh->committed.mapped) {
            if (sh->committed.isDmabuf && sh->committed.buffer.isValid() && self->m_dmabufPool.isInitialized()) {
                if (auto* dm = self->m_dmabufPool.entry(sh->committed.buffer); dm && dm->texture) {
                    self->m_frameDmabufScratch.clear();
                    self->m_frameDmabufScratch.push_back(sh->committed.buffer);
                    (void)self->m_dmabufPool.acquireBuffersForFrame(self->m_frameDmabufScratch);
                    if (dm->acquired) {
                        QuadFormatFlags fmtFlags = QuadFormatFlags::None;
                        if (isDrmFormatOpaque(dm->drmFormat)) {
                            fmtFlags = fmtFlags | QuadFormatFlags::IgnoreAlpha;
                        }
                        if (isSwizzled10BitDrmFormat(dm->drmFormat)) {
                            fmtFlags = fmtFlags | QuadFormatFlags::SwizzleRB;
                        }
                        if ((sh->committed.dmabufFlags & kDmabufFlagYInvert) != 0) {
                            fmtFlags = fmtFlags | QuadFormatFlags::YInvert;
                        }
                        const ColorImageDescription* const cDesc =
                            sh->committed.hasColorDescription ? &sh->committed.colorDescription : nullptr;
                        if (self->renderDmabufTextureToRgba(*dm, fmtFlags, sh->committed.bufferTransform, dstRgba,
                                                            width, height, dstStride, cDesc, sh->committed.renderIntent,
                                                            &sh->committed.colorRepresentation)) {
                            return true;
                        }
                    }
                }
            } else if (sh->committed.isShm && sh->committed.buffer.isValid()) {
                const BufferCold* const bc = comp.buffers().cold(sh->committed.buffer);
                if (wl_shm_buffer* const shmBuf = (bc && bc->resource) ? wl_shm_buffer_get(bc->resource) : nullptr) {
                    const std::int32_t sw = wl_shm_buffer_get_width(shmBuf);
                    const std::int32_t shH = wl_shm_buffer_get_height(shmBuf);
                    const std::int32_t sStride = wl_shm_buffer_get_stride(shmBuf);
                    const std::uint32_t sFmt = wl_shm_buffer_get_format(shmBuf);
                    if (sw == width && shH == height
                        && static_cast<std::int64_t>(sStride) >= static_cast<std::int64_t>(width) * 4
                        && (sFmt == WL_SHM_FORMAT_ARGB8888 || sFmt == WL_SHM_FORMAT_XRGB8888)) {
                        wl_shm_buffer_begin_access(shmBuf);
                        const auto* const src = static_cast<const std::uint8_t*>(wl_shm_buffer_get_data(shmBuf));
                        if (src) {
                            for (std::int32_t y = 0; y < height; ++y) {
                                const std::uint8_t* const sRow =
                                    src + static_cast<std::size_t>(y) * static_cast<std::size_t>(sStride);
                                std::uint8_t* const dRow =
                                    dstRgba + static_cast<std::size_t>(y) * static_cast<std::size_t>(dstStride);
                                for (std::int32_t x = 0; x < width; ++x) {
                                    dRow[x * 4 + 0] = sRow[x * 4 + 2];
                                    dRow[x * 4 + 1] = sRow[x * 4 + 1];
                                    dRow[x * 4 + 2] = sRow[x * 4 + 0];
                                    dRow[x * 4 + 3] = (sFmt == WL_SHM_FORMAT_XRGB8888) ? 0xFFu : sRow[x * 4 + 3];
                                }
                            }
                        }
                        wl_shm_buffer_end_access(shmBuf);
                        if (src) {
                            return true;
                        }
                    }
                }
            }
        }
    }

    if (!cur.surface.isValid() && cur.shape != 0) {
        const double scale = (cur.width > 0) ? (static_cast<double>(width) / static_cast<double>(cur.width)) : 1.0;
        const CursorBitmap& bmp = comp.resolveCursorSprite(cur.shape, scale);
        if (bmp.isValid()) {
            copyOrScaleRgbaPremul(bmp.rgbaPixels.data(), bmp.width, bmp.height, dstRgba, width, height, dstStride);
            return true;
        }
    }

    const auto r = static_cast<std::uint8_t>(std::clamp(cur.fallbackColor[0], 0.0f, 1.0f) * 255.0f);
    const auto g = static_cast<std::uint8_t>(std::clamp(cur.fallbackColor[1], 0.0f, 1.0f) * 255.0f);
    const auto b = static_cast<std::uint8_t>(std::clamp(cur.fallbackColor[2], 0.0f, 1.0f) * 255.0f);
    const auto a = static_cast<std::uint8_t>(std::clamp(cur.fallbackColor[3], 0.0f, 1.0f) * 255.0f);
    for (std::int32_t y = 0; y < height; ++y) {
        std::uint8_t* const row = dstRgba + static_cast<std::size_t>(y) * static_cast<std::size_t>(dstStride);
        for (std::int32_t x = 0; x < width; ++x) {
            row[x * 4 + 0] = r;
            row[x * 4 + 1] = g;
            row[x * 4 + 2] = b;
            row[x * 4 + 3] = a;
        }
    }
    return true;
}

CaptureDmabufResult Renderer::blitTextureToCaptureDmabuf(QRhiTexture* srcTex, bool swizzleSrcRb, BufferId dstBuffer,
                                                         const ClientDmabufDesc& dstDesc,
                                                         const ImageCaptureDmabufRedaction& redaction,
                                                         QuadFormatFlags extraFormatFlags, std::int32_t bufferTransform,
                                                         const QColor* solidClearOverride, bool srcIsFramebuffer)
{
    if (!m_initialized || !m_device || !m_device->rhi() || !m_dmabufPool.isInitialized()) {
        return CaptureDmabufResult::Failed;
    }
    QRhi* const rhi = m_device->rhi();
    if (rhi->isRecordingFrame()) {
        return CaptureDmabufResult::Failed;
    }
    const std::int32_t width = dstDesc.width;
    const std::int32_t height = dstDesc.height;
    if (width <= 0 || height <= 0) {
        return CaptureDmabufResult::BufferConstraints;
    }
    const bool solidOnly = redaction.fullBlackout || solidClearOverride != nullptr;
    if (!solidOnly && !srcTex) {
        return CaptureDmabufResult::Failed;
    }

    ClientDmabufPool::CaptureTargetEntry* const target = m_dmabufPool.ensureCaptureTarget(dstBuffer, dstDesc);
    if (!target || !target->renderTarget || !target->renderPassDesc || !target->texture) {
        return CaptureDmabufResult::BufferConstraints;
    }

    if (!m_dmabufPool.acquireCaptureTarget(*target, dstDesc)) {
        return CaptureDmabufResult::Failed;
    }

    ++m_frameSerial;

    const bool opaqueDst = isDrmFormatOpaque(dstDesc.drmFormat);
    const bool hasRedactionRects = !solidOnly && redaction.rects != nullptr && redaction.rectCount > 0;
    const bool useBlurRedaction = hasRedactionRects && redaction.blur;
    constexpr std::uint32_t kBlurPasses = 3;

    // Reserve 1 slot for srcTex, +1 fullscreen opaque black SolidRect slot whenever
    // redaction rects exist (used for Blackout and fail-closed Blur fallback),
    // plus Kawase passes + blur quad when Blur is requested.
    std::size_t requiredUboSlots = 1;
    if (hasRedactionRects) {
        requiredUboSlots += 1u;
    }
    if (useBlurRedaction) {
        requiredUboSlots += static_cast<std::size_t>(kBlurPasses) * 2u + 1u;
    }
    if (!solidOnly && !ensureUboCapacity(requiredUboSlots)) {
        (void)m_dmabufPool.releaseCaptureTargetAndWait(*target, /*countBlit=*/false);
        return CaptureDmabufResult::Failed;
    }

    PooledRenderTarget* blurredRt = nullptr;
    if (useBlurRedaction) {
        blurredRt = m_rtPool.acquire(rhi, QSize(width, height), QRhiTexture::RGBA8, m_frameSerial);
    }

    auto releasePoolAndSrbsGuard = qScopeGuard([this, useBlurRedaction]() {
        if (!m_transientOffscreenSrbs.empty()) {
            if (m_device) {
                for (auto& srb : m_transientOffscreenSrbs) {
                    m_device->deferredDestroy().enqueue(std::move(srb), m_frameSerial);
                }
            }
            m_transientOffscreenSrbs.clear();
        }
        if (!useBlurRedaction) {
            return;
        }
        m_rtPool.endFrame(
            m_frameSerial, 60, m_device ? &m_device->deferredDestroy() : nullptr,
            [](void* ud, QRhiTexture* tex) {
                if (auto* cs = static_cast<CustomShaderRenderer*>(ud)) {
                    cs->invalidateExternalTexture(tex);
                }
            },
            &m_customShaders);
    });

    std::unique_ptr<QRhiShaderResourceBindings> srcSrb;
    std::unique_ptr<QRhiShaderResourceBindings> blurSrb;
    if (!solidOnly) {
        QRhiSampler* const sampler = (srcTex->pixelSize() == QSize(width, height) && bufferTransform == 0)
            ? m_nearestSampler.get()
            : m_sampler.get();
        const QRhiShaderResourceBinding::StageFlags uboStages =
            QRhiShaderResourceBinding::VertexStage | QRhiShaderResourceBinding::FragmentStage;
        srcSrb.reset(rhi->newShaderResourceBindings());
        srcSrb->setBindings({
            QRhiShaderResourceBinding::uniformBufferWithDynamicOffset(0, uboStages, m_ubo.get(),
                                                                      sizeof(QuadParamsStd140)),
            QRhiShaderResourceBinding::sampledTexture(1, QRhiShaderResourceBinding::FragmentStage, srcTex, sampler),
        });
        if (!srcSrb->create()) {
            (void)m_dmabufPool.releaseCaptureTargetAndWait(*target, /*countBlit=*/false);
            return CaptureDmabufResult::Failed;
        }
        if (blurredRt && blurredRt->texture) {
            blurSrb.reset(rhi->newShaderResourceBindings());
            blurSrb->setBindings({
                QRhiShaderResourceBinding::uniformBufferWithDynamicOffset(0, uboStages, m_ubo.get(),
                                                                          sizeof(QuadParamsStd140)),
                QRhiShaderResourceBinding::sampledTexture(1, QRhiShaderResourceBinding::FragmentStage,
                                                          blurredRt->texture.get(), m_nearestSampler.get()),
            });
            if (!blurSrb->create()) {
                blurSrb.reset();
                blurredRt = nullptr;
            }
        }
    }

    QRhiCommandBuffer* cb = nullptr;
    const QRhi::FrameOpResult beginRes = rhi->beginOffscreenFrame(&cb);
    if (beginRes != QRhi::FrameOpSuccess || !cb) {
        if (beginRes == QRhi::FrameOpDeviceLost) {
            m_pendingDeviceLost = true;
            ++m_stats.deviceLostCount;
        }
        (void)m_dmabufPool.releaseCaptureTargetAndWait(*target, /*countBlit=*/false);
        return CaptureDmabufResult::Failed;
    }

    if (!m_staticUploaded) {
        QRhiResourceUpdateBatch* initBatch = rhi->nextResourceUpdateBatch();
        initBatch->uploadStaticBuffer(m_quadVbo.get(), kUnitQuadVertices);
        const std::vector<float> wobblyVerts = buildWobblyGridVertices();
        initBatch->uploadStaticBuffer(m_wobblyVbo.get(), wobblyVerts.data());
        constexpr std::uint8_t kWhitePixel[4] = {255, 255, 255, 255};
        QRhiTextureSubresourceUploadDescription whiteSub(kWhitePixel, sizeof(kWhitePixel));
        whiteSub.setSourceSize(QSize(1, 1));
        initBatch->uploadTexture(m_whiteFallbackTex.get(),
                                 QRhiTextureUploadDescription({QRhiTextureUploadEntry(0, 0, whiteSub)}));
        cb->resourceUpdate(initBatch);
        m_staticUploaded = true;
    }

    if (solidOnly) {
        QColor clearColor(0, 0, 0, 255);
        if (!redaction.fullBlackout && solidClearOverride) {
            clearColor = *solidClearOverride;
            if (opaqueDst) {
                clearColor.setAlpha(255);
            }
        }
        cb->beginPass(target->renderTarget.get(), clearColor, {1.0f, 0});
        cb->endPass();
    } else {
        std::uint32_t nextUboSlot = 0;

        QuadDrawItem srcItem;
        srcItem.op = DrawOpKind::TexturedSurface;
        srcItem.dstPixels = RectI{0, 0, width, height};
        srcItem.srcUv = {0.0f, 0.0f, 1.0f, 1.0f};
        srcItem.opacity = 1.0f;
        srcItem.opaque = opaqueDst;
        srcItem.bufferTransform = bufferTransform;
        srcItem.formatFlags = extraFormatFlags;
        if (opaqueDst) {
            srcItem.formatFlags = srcItem.formatFlags | QuadFormatFlags::IgnoreAlpha;
        }
        if (swizzleSrcRb) {
            srcItem.formatFlags = srcItem.formatFlags | QuadFormatFlags::SwizzleRB;
        }
        if (srcIsFramebuffer && rhi->isYUpInFramebuffer()) {
            srcItem.formatFlags = static_cast<QuadFormatFlags>(static_cast<std::uint32_t>(srcItem.formatFlags)
                                                               ^ static_cast<std::uint32_t>(QuadFormatFlags::YInvert));
        }
        const std::uint32_t srcUboSlot = nextUboSlot++;
        QuadParamsStd140 srcParams{};
        fillQuadParams(srcItem, width, height, srcParams);
        std::memcpy(m_uboStaging.data() + static_cast<std::size_t>(srcUboSlot) * m_uboStride, &srcParams,
                    sizeof(srcParams));

        QuadDrawItem blackItem;
        std::uint32_t blackUboSlot = 0;
        if (hasRedactionRects) {
            blackItem.op = DrawOpKind::SolidRect;
            blackItem.dstPixels = RectI{0, 0, width, height};
            blackItem.colorRgba = {0.0f, 0.0f, 0.0f, 1.0f};
            blackItem.opacity = 1.0f;
            blackItem.opaque = true;
            blackUboSlot = nextUboSlot++;
            QuadParamsStd140 blkParams{};
            fillQuadParams(blackItem, width, height, blkParams);
            std::memcpy(m_uboStaging.data() + static_cast<std::size_t>(blackUboSlot) * m_uboStride, &blkParams,
                        sizeof(blkParams));
        }

        std::uint32_t kawaseFirstSlot = 0;
        std::uint32_t blurQuadSlot = 0;
        QuadDrawItem blurItem;
        if (blurredRt && blurSrb) {
            kawaseFirstSlot = nextUboSlot;
            fillKawaseUboSlots(QSize(width, height), /*radiusPx=*/16, kBlurPasses, nextUboSlot);

            blurItem.op = DrawOpKind::TexturedSurface;
            blurItem.dstPixels = RectI{0, 0, width, height};
            blurItem.srcUv = {0.0f, 0.0f, 1.0f, 1.0f};
            blurItem.opacity = 1.0f;
            blurItem.opaque = opaqueDst;
            if (opaqueDst || hasQuadFormatFlag(extraFormatFlags, QuadFormatFlags::IgnoreAlpha)) {
                blurItem.formatFlags = blurItem.formatFlags | QuadFormatFlags::IgnoreAlpha;
            }
            if (swizzleSrcRb) {
                blurItem.formatFlags = blurItem.formatFlags | QuadFormatFlags::SwizzleRB;
            }
            if (rhi->isYUpInFramebuffer()) {
                blurItem.formatFlags = blurItem.formatFlags | QuadFormatFlags::YInvert;
            }
            blurQuadSlot = nextUboSlot++;
            QuadParamsStd140 blurParams{};
            fillQuadParams(blurItem, width, height, blurParams);
            std::memcpy(m_uboStaging.data() + static_cast<std::size_t>(blurQuadSlot) * m_uboStride, &blurParams,
                        sizeof(blurParams));
        }

        QRhiResourceUpdateBatch* uboBatch = rhi->nextResourceUpdateBatch();
        uboBatch->updateDynamicBuffer(m_ubo.get(), 0, static_cast<quint32>(nextUboSlot * m_uboStride),
                                      m_uboStaging.data());
        cb->resourceUpdate(uboBatch);

        bool blurReady = false;
        if (blurredRt && blurSrb) {
            blurReady = encodeKawaseChain(cb, srcTex, blurredRt->renderTarget.get(), blurredRt->renderPassDesc.get(),
                                          QSize(width, height), kBlurPasses, kawaseFirstSlot);
        }

        const RectI fullScissor{0, 0, width, height};
        cb->beginPass(target->renderTarget.get(), QColor(0, 0, 0, opaqueDst ? 255 : 0), {1.0f, 0});

        PreparedDraw srcDraw;
        srcDraw.item = &srcItem;
        srcDraw.uboSlot = srcUboSlot;
        srcDraw.blendEnabled = false;
        emitDraw(cb, target->renderPassDesc.get(), width, height, srcDraw, srcSrb.get(), fullScissor);

        if (blurReady) {
            PreparedDraw blurDraw;
            blurDraw.item = &blurItem;
            blurDraw.uboSlot = blurQuadSlot;
            blurDraw.blendEnabled = false;
            for (std::size_t i = 0; i < redaction.rectCount; ++i) {
                if (!redaction.rects[i].isEmpty()) {
                    emitDraw(cb, target->renderPassDesc.get(), width, height, blurDraw, blurSrb.get(),
                             redaction.rects[i]);
                }
            }
        } else if (hasRedactionRects) {
            // Fail closed to opaque black for both Blackout mode and any Blur-pass allocation failure.
            PreparedDraw blkDraw;
            blkDraw.item = &blackItem;
            blkDraw.uboSlot = blackUboSlot;
            blkDraw.blendEnabled = false;
            for (std::size_t i = 0; i < redaction.rectCount; ++i) {
                if (!redaction.rects[i].isEmpty()) {
                    emitDraw(cb, target->renderPassDesc.get(), width, height, blkDraw, nullptr, redaction.rects[i]);
                }
            }
        }

        cb->endPass();
    }

    m_gpuTrace.collect(cb);

    const QRhi::FrameOpResult endRes = rhi->endOffscreenFrame();
    if (endRes != QRhi::FrameOpSuccess) {
        if (endRes == QRhi::FrameOpDeviceLost) {
            m_pendingDeviceLost = true;
            ++m_stats.deviceLostCount;
        }
        (void)m_dmabufPool.releaseCaptureTargetAndWait(*target, /*countBlit=*/false);
        rhi->finish();
        return CaptureDmabufResult::Failed;
    }

    const bool releaseOk = m_dmabufPool.releaseCaptureTargetAndWait(*target, /*countBlit=*/true);
    rhi->finish();
    m_device->markGpuCompletedUpTo(m_frameSerial);
    if (!releaseOk) {
        return CaptureDmabufResult::Failed;
    }
    ++m_stats.dmabufCaptures;
    return CaptureDmabufResult::Ok;
}

CaptureDmabufResult Renderer::handleCaptureOutputDmabuf(void* userData, OutputId outputId, bool paintCursors,
                                                        BufferId dstBuffer, const ClientDmabufDesc& dstDesc,
                                                        const ImageCaptureDmabufRedaction& redaction)
{
    auto* self = static_cast<Renderer*>(userData);
    if (!self || !self->m_initialized || !self->m_attachedCompositor || !self->m_device || !self->m_device->rhi()) {
        return CaptureDmabufResult::Failed;
    }
    Compositor& comp = *self->m_attachedCompositor;
    const OutputHot* const oh = comp.outputs().hot(outputId);
    if (!oh || !oh->enabled || !oh->powerOn) {
        return CaptureDmabufResult::Failed;
    }
    if (oh->pixelWidth != dstDesc.width || oh->pixelHeight != dstDesc.height) {
        return CaptureDmabufResult::BufferConstraints;
    }

    if (redaction.fullBlackout) {
        return self->blitTextureToCaptureDmabuf(nullptr, false, dstBuffer, dstDesc, redaction);
    }

    const SoftwareCursorState& cur = comp.softwareCursor();
    const bool cursorOnOutput = cur.visible && cur.width > 0 && cur.height > 0
        && comp.scaledCursorLogicalRect(cur).intersects(oh->logicalGeometry);
    const bool hwCursor = !comp.isCursorEffectivelySoftwareForced(outputId) && comp.backend()
        && comp.backend()->usesHardwareCursor(outputId);
    const bool swapchainHasCursor = cursorOnOutput && !hwCursor;
    const bool swapchainMatchesTrails = paintCursors || !self->m_lastPresentedHadPointerTrail.contains(outputId);
    const bool omitPrivate = comp.isCapturingWithoutPrivateViews();
    const bool canReuseSwapchain = !omitPrivate && !oh->hdrEnabled && swapchainMatchesTrails
        && (!cursorOnOutput || swapchainHasCursor == paintCursors)
        && !self->m_lastPresentedWasDirectScanout.contains(outputId)
        && !self->m_lastPresentedUsedOverlay.contains(outputId) && !self->m_secondaryGpuOutputs.contains(outputId);

    if (canReuseSwapchain) {
        if (const auto dit = self->m_dmabufSwapchains.find(outputId);
            dit != self->m_dmabufSwapchains.end() && dit->second && dit->second->lastPresented()) {
            const DmabufSwapchain::Slot* const lastSlot = dit->second->lastPresented();
            IBackend* const backend = comp.backend();
            if (lastSlot->texture && lastSlot->texture->pixelSize() == QSize(dstDesc.width, dstDesc.height)
                && (!backend || !backend->isDmabufBufferBusy(outputId, lastSlot->bufferKey))) {
                bool wasForeign = false;
                QRhiTexture* const srcTex = dit->second->acquireLastPresentedForSample(*self->m_device, wasForeign);
                if (dit->second->consumeDeviceLost()) {
                    self->m_pendingDeviceLost = true;
                    ++self->m_stats.deviceLostCount;
                }
                if (srcTex) {
                    const auto restoreGuard = qScopeGuard([&]() {
                        dit->second->releaseLastPresentedAfterSample(*self->m_device, wasForeign);
                        if (dit->second->consumeDeviceLost()) {
                            self->m_pendingDeviceLost = true;
                            ++self->m_stats.deviceLostCount;
                        }
                    });
                    const QuadFormatFlags srcFlags = isDrmFormatOpaque(dit->second->drmFormat())
                        ? QuadFormatFlags::IgnoreAlpha
                        : QuadFormatFlags::None;
                    return self->blitTextureToCaptureDmabuf(srcTex, isSwizzled10BitDrmFormat(dit->second->drmFormat()),
                                                            dstBuffer, dstDesc, redaction, srcFlags, 0, nullptr,
                                                            /*srcIsFramebuffer=*/true);
                }
            }
        } else if (const auto it = self->m_swapchains.find(outputId);
                   it != self->m_swapchains.end() && it->second && it->second->lastPresented()) {
            const HeadlessSwapchain::Slot* const lastSlot = it->second->lastPresented();
            if (lastSlot->texture && lastSlot->texture->pixelSize() == QSize(dstDesc.width, dstDesc.height)) {
                return self->blitTextureToCaptureDmabuf(lastSlot->texture.get(), false, dstBuffer, dstDesc, redaction,
                                                        QuadFormatFlags::None, 0, nullptr, /*srcIsFramebuffer=*/true);
            }
        }
    }

    auto releasePoolGuard = qScopeGuard([self]() {
        const auto retireCb = [](void* ud, QRhiTexture* tex) {
            if (auto* cs = static_cast<CustomShaderRenderer*>(ud)) {
                cs->invalidateExternalTexture(tex);
            }
        };
        self->m_rtPool.endFrame(self->m_frameSerial, 60, self->m_device ? &self->m_device->deferredDestroy() : nullptr,
                                retireCb, &self->m_customShaders);
        self->m_rtPool.evictUnusedDepthTargets(self->m_frameSerial,
                                               self->m_device ? &self->m_device->deferredDestroy() : nullptr, retireCb,
                                               &self->m_customShaders);
    });

    PooledRenderTarget* const targetRt =
        self->renderOutputOffscreenToTarget(comp, outputId, paintCursors, dstDesc.width, dstDesc.height, nullptr);
    if (!targetRt || !targetRt->texture) {
        return CaptureDmabufResult::Failed;
    }
    return self->blitTextureToCaptureDmabuf(targetRt->texture.get(), false, dstBuffer, dstDesc, redaction,
                                            QuadFormatFlags::None, 0, nullptr, /*srcIsFramebuffer=*/true);
}

CaptureDmabufResult Renderer::handleCaptureViewDmabuf(void* userData, ViewId viewId, BufferId dstBuffer,
                                                      const ClientDmabufDesc& dstDesc,
                                                      const ImageCaptureDmabufRedaction& redaction)
{
    auto* self = static_cast<Renderer*>(userData);
    if (!self || !self->m_initialized || !self->m_attachedCompositor || !self->m_device || !self->m_device->rhi()) {
        return CaptureDmabufResult::Failed;
    }
    if (redaction.fullBlackout) {
        return self->blitTextureToCaptureDmabuf(nullptr, false, dstBuffer, dstDesc, redaction);
    }

    auto releasePoolGuard = qScopeGuard([self]() {
        self->m_rtPool.endFrame(
            self->m_frameSerial, 60, self->m_device ? &self->m_device->deferredDestroy() : nullptr,
            [](void* ud, QRhiTexture* tex) {
                if (auto* cs = static_cast<CustomShaderRenderer*>(ud)) {
                    cs->invalidateExternalTexture(tex);
                }
            },
            &self->m_customShaders);
    });

    PooledRenderTarget* const targetRt =
        self->renderViewOffscreenToTarget(*self->m_attachedCompositor, viewId, dstDesc.width, dstDesc.height, nullptr);
    if (!targetRt || !targetRt->texture) {
        if (redaction.blur && redaction.rects != nullptr && redaction.rectCount > 0) {
            // Fail closed to solid black when offscreen capture fails for a blocked Blur toplevel.
            ImageCaptureDmabufRedaction fallbackBlackout{};
            fallbackBlackout.fullBlackout = true;
            return self->blitTextureToCaptureDmabuf(nullptr, false, dstBuffer, dstDesc, fallbackBlackout);
        }
        return CaptureDmabufResult::Failed;
    }
    return self->blitTextureToCaptureDmabuf(targetRt->texture.get(), false, dstBuffer, dstDesc, redaction,
                                            QuadFormatFlags::None, 0, nullptr, /*srcIsFramebuffer=*/true);
}

CaptureDmabufResult Renderer::handleCaptureCursorDmabuf(void* userData, BufferId dstBuffer,
                                                        const ClientDmabufDesc& dstDesc)
{
    auto* self = static_cast<Renderer*>(userData);
    if (!self || !self->m_initialized || !self->m_attachedCompositor || !self->m_device || !self->m_device->rhi()) {
        return CaptureDmabufResult::Failed;
    }
    Compositor& comp = *self->m_attachedCompositor;
    const SoftwareCursorState& cur = comp.softwareCursor();
    const ImageCaptureDmabufRedaction noRedaction{};

    if (cur.surface.isValid()) {
        if (const SurfaceHot* const sh = comp.surfaces().hot(cur.surface); sh && sh->committed.mapped) {
            if (sh->committed.isDmabuf && sh->committed.buffer.isValid() && self->m_dmabufPool.isInitialized()) {
                if (auto* const dm = self->m_dmabufPool.entry(sh->committed.buffer); dm && dm->texture && !dm->isYuv) {
                    self->m_frameDmabufScratch.clear();
                    self->m_frameDmabufScratch.push_back(sh->committed.buffer);
                    (void)self->m_dmabufPool.acquireBuffersForFrame(self->m_frameDmabufScratch);
                    if (dm->acquired) {
                        QuadFormatFlags fmtFlags = QuadFormatFlags::None;
                        if (isDrmFormatOpaque(dm->drmFormat)) {
                            fmtFlags = fmtFlags | QuadFormatFlags::IgnoreAlpha;
                        }
                        if ((sh->committed.dmabufFlags & kDmabufFlagYInvert) != 0) {
                            fmtFlags = fmtFlags | QuadFormatFlags::YInvert;
                        }
                        return self->blitTextureToCaptureDmabuf(
                            dm->texture.get(), isSwizzled10BitDrmFormat(dm->drmFormat), dstBuffer, dstDesc, noRedaction,
                            fmtFlags, sh->committed.bufferTransform, nullptr, /*srcIsFramebuffer=*/false);
                    }
                }
            } else if (sh->committed.isShm && sh->committed.buffer.isValid()) {
                QRhi* const rhi = self->m_device->rhi();
                if (rhi->isRecordingFrame()) {
                    return CaptureDmabufResult::Failed;
                }
                QRhiCommandBuffer* cb = nullptr;
                SurfaceTextureEntry* uploaded = nullptr;
                const QRhi::FrameOpResult beginRes = rhi->beginOffscreenFrame(&cb);
                if (beginRes == QRhi::FrameOpDeviceLost) {
                    self->m_pendingDeviceLost = true;
                    ++self->m_stats.deviceLostCount;
                    return CaptureDmabufResult::Failed;
                }
                if (beginRes == QRhi::FrameOpSuccess && cb) {
                    uploaded = self->uploadSurfaceShm(comp, cur.surface, cb);
                    const QRhi::FrameOpResult endRes = rhi->endOffscreenFrame();
                    if (endRes != QRhi::FrameOpSuccess) {
                        if (endRes == QRhi::FrameOpDeviceLost) {
                            self->m_pendingDeviceLost = true;
                            ++self->m_stats.deviceLostCount;
                        }
                        return CaptureDmabufResult::Failed;
                    }
                }
                if (uploaded && uploaded->texture) {
                    QuadFormatFlags fmtFlags = QuadFormatFlags::None;
                    if (sh->committed.shmFormat == WL_SHM_FORMAT_XRGB8888
                        || sh->committed.shmFormat == WL_SHM_FORMAT_XBGR8888) {
                        fmtFlags = QuadFormatFlags::IgnoreAlpha;
                    }
                    return self->blitTextureToCaptureDmabuf(uploaded->texture.get(), false, dstBuffer, dstDesc,
                                                            noRedaction, fmtFlags, sh->committed.bufferTransform,
                                                            nullptr, /*srcIsFramebuffer=*/false);
                }
            }
        }
    }

    if (!cur.surface.isValid() && cur.shape != 0) {
        const double scale =
            (cur.width > 0) ? (static_cast<double>(dstDesc.width) / static_cast<double>(cur.width)) : 1.0;
        QRhi* const rhi = self->m_device->rhi();
        if (rhi->isRecordingFrame()) {
            return CaptureDmabufResult::Failed;
        }
        QRhiCommandBuffer* cb = nullptr;
        SurfaceTextureEntry* sprite = nullptr;
        const QRhi::FrameOpResult beginRes = rhi->beginOffscreenFrame(&cb);
        if (beginRes == QRhi::FrameOpDeviceLost) {
            self->m_pendingDeviceLost = true;
            ++self->m_stats.deviceLostCount;
            return CaptureDmabufResult::Failed;
        }
        if (beginRes == QRhi::FrameOpSuccess && cb) {
            sprite = self->uploadCursorSprite(comp, cur.shape, scale, cb);
            const QRhi::FrameOpResult endRes = rhi->endOffscreenFrame();
            if (endRes != QRhi::FrameOpSuccess) {
                if (endRes == QRhi::FrameOpDeviceLost) {
                    self->m_pendingDeviceLost = true;
                    ++self->m_stats.deviceLostCount;
                }
                return CaptureDmabufResult::Failed;
            }
        }
        if (sprite && sprite->texture) {
            return self->blitTextureToCaptureDmabuf(sprite->texture.get(), false, dstBuffer, dstDesc, noRedaction,
                                                    QuadFormatFlags::None, 0, nullptr, /*srcIsFramebuffer=*/false);
        }
    }

    const QColor fallbackColor =
        QColor::fromRgbF(std::clamp(cur.fallbackColor[0], 0.0f, 1.0f), std::clamp(cur.fallbackColor[1], 0.0f, 1.0f),
                         std::clamp(cur.fallbackColor[2], 0.0f, 1.0f), std::clamp(cur.fallbackColor[3], 0.0f, 1.0f));
    return self->blitTextureToCaptureDmabuf(nullptr, false, dstBuffer, dstDesc, noRedaction, QuadFormatFlags::None, 0,
                                            &fallbackColor, /*srcIsFramebuffer=*/false);
}

} // namespace Phosphor
